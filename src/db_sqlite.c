/* db_sqlite.c - SQLite implementation of db.h (the default storage backend).
 *
 * One table:
 *     messages(id INTEGER PRIMARY KEY AUTOINCREMENT, sender, recipient,
 *              ts, text, delivered)
 * SQLite gives us atomic, crash-safe transactions: with journal_mode=WAL and
 * synchronous=FULL a message is on disk before db_save() returns, so an
 * acknowledged message survives a crash. SQLite itself is thread safe, but we
 * keep a single connection behind one mutex: simple, and obviously race-free.
 *
 * db_init(NULL) opens an in-memory database (used by unit tests).
 * The database file is created with mode 0600 (only the server's user).
 */
#define _GNU_SOURCE
#include "db.h"

//> Mutex.
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
//> umask.
#include <sys/stat.h>

#include "log.h"
//> The SQLite library.
#include "sqlite3.h"

//> One thread uses the database at a time.
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
//> The single database connection.
static sqlite3 *dbh;

//> Run SQL that returns no rows.
static int exec(const char *sql)
{
    char *err = NULL;
    //> Execute it; log any error.
    if (sqlite3_exec(dbh, sql, NULL, NULL, &err) != SQLITE_OK) {
        log_event("sqlite error: %s (%s)", err ? err : "?", sql);
        sqlite3_free(err);
        return -1;
    }
    return 0;
}

//> Open the database.
int db_init(const char *path)
{
    pthread_mutex_lock(&lock);
    //> Already open: close first.
    if (dbh) {                                    /* re-init = start afresh */
        sqlite3_close(dbh);
        dbh = NULL;
    }
    //> New files readable by the owner only.
    mode_t old = umask(077);                      /* new files: owner only */
    //> Open or create the file; NULL path means in memory.
    int rc = sqlite3_open_v2(path ? path : ":memory:", &dbh,
                             SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
                             SQLITE_OPEN_FULLMUTEX, NULL);
    //> Restore the previous mask.
    umask(old);
    //> Could not open.
    if (rc != SQLITE_OK) {
        sqlite3_close(dbh);
        dbh = NULL;
        pthread_mutex_unlock(&lock);
        return -1;
    }
    //> If the database is busy, wait up to 5 seconds.
    sqlite3_busy_timeout(dbh, 5000);
    if (path) {
        //> Write-ahead log: changes are logged first.
        exec("PRAGMA journal_mode=WAL;");
        //> Force data to disk on commit.
        exec("PRAGMA synchronous=FULL;");
    }
    //> Create the table and indexes if missing.
    if (exec("CREATE TABLE IF NOT EXISTS messages("
             " id INTEGER PRIMARY KEY AUTOINCREMENT,"
             " sender TEXT NOT NULL, recipient TEXT NOT NULL,"
             " ts INTEGER NOT NULL, text TEXT NOT NULL,"
             " delivered INTEGER NOT NULL DEFAULT 0);"
             "CREATE INDEX IF NOT EXISTS idx_unread ON messages(recipient, delivered);"
             "CREATE INDEX IF NOT EXISTS idx_pair ON messages(sender, recipient);") != 0) {
        sqlite3_close(dbh);
        dbh = NULL;
        pthread_mutex_unlock(&lock);
        return -1;
    }
    pthread_mutex_unlock(&lock);
    return 0;
}

//> Close the database.
void db_close(void)
{
    pthread_mutex_lock(&lock);
    if (dbh) {
        sqlite3_close(dbh);
        dbh = NULL;
    }
    pthread_mutex_unlock(&lock);
}

//> Save one message.
int db_save(const char *from, const char *to, const char *text, int delivered)
{
    //> Refuse text that is too long.
    if (strlen(text) > MAX_TEXT)
        return -1;
    int rc = -1;
    //> Lock.
    pthread_mutex_lock(&lock);
    sqlite3_stmt *st = NULL;
    //> Prepare SQL with ? placeholders (prevents SQL injection).
    if (dbh && sqlite3_prepare_v2(dbh,
            "INSERT INTO messages(sender,recipient,ts,text,delivered) VALUES(?,?,?,?,?)",
            -1, &st, NULL) == SQLITE_OK) {
        //> Fill placeholder 1: sender.
        sqlite3_bind_text(st, 1, from, -1, SQLITE_STATIC);
        //> 2: recipient.
        sqlite3_bind_text(st, 2, to, -1, SQLITE_STATIC);
        //> 3: current time.
        sqlite3_bind_int64(st, 3, (sqlite3_int64)time(NULL));
        //> 4: text.
        sqlite3_bind_text(st, 4, text, -1, SQLITE_STATIC);
        //> 5: delivered flag.
        sqlite3_bind_int(st, 5, delivered ? 1 : 0);
        //> Execute; DONE means success.
        if (sqlite3_step(st) == SQLITE_DONE)
            rc = 0;
        else
            log_event("sqlite save failed: %s", sqlite3_errmsg(dbh));
    }
    //> Release the statement.
    sqlite3_finalize(st);
    pthread_mutex_unlock(&lock);
    return rc;
}

/* Run a SELECT that yields (sender, recipient, ts, text) rows into *out. */
//> Copy result rows into a growing array.
static int collect(sqlite3_stmt *st, db_msg_t **out, int *n)
{
    //> Start with room for 16.
    size_t cap = 16, cnt = 0;
    db_msg_t *v = malloc(cap * sizeof *v);
    if (!v)
        return -1;
    int rc;
    //> Take rows one at a time.
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        //> Full: double the size.
        if (cnt == cap) {
            cap *= 2;
            db_msg_t *nv = realloc(v, cap * sizeof *v);
            if (!nv) {
                free(v);
                return -1;
            }
            v = nv;
        }
        //> Next free element.
        db_msg_t *m = &v[cnt++];
        //> Copy the four columns.
        snprintf(m->from, sizeof m->from, "%s", (const char *)sqlite3_column_text(st, 0));
        snprintf(m->to,   sizeof m->to,   "%s", (const char *)sqlite3_column_text(st, 1));
        m->ts = (time_t)sqlite3_column_int64(st, 2);
        snprintf(m->text, sizeof m->text, "%s", (const char *)sqlite3_column_text(st, 3));
    }
    //> Any ending other than DONE is an error.
    if (rc != SQLITE_DONE) {
        free(v);
        return -1;
    }
    *out = v;
    *n = (int)cnt;
    return 0;
}

//> Fetch unread messages and mark them delivered.
int db_take_unread(const char *user, db_msg_t **out, int *n)
{
    int rc = -1;
    *out = NULL;
    *n = 0;
    pthread_mutex_lock(&lock);
    sqlite3_stmt *st = NULL;
    //> Start a transaction and take the write lock now.
    if (dbh && exec("BEGIN IMMEDIATE") == 0) {
        if (sqlite3_prepare_v2(dbh,
                //> Select this user's undelivered messages, oldest first.
                "SELECT sender,recipient,ts,text FROM messages"
                " WHERE recipient=? AND delivered=0 ORDER BY id",
                -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_text(st, 1, user, -1, SQLITE_STATIC);
            if (collect(st, out, n) == 0) {
                sqlite3_stmt *up = NULL;
                if (sqlite3_prepare_v2(dbh,
                        //> Mark those same messages delivered.
                        "UPDATE messages SET delivered=1 WHERE recipient=? AND delivered=0",
                        -1, &up, NULL) == SQLITE_OK) {
                    sqlite3_bind_text(up, 1, user, -1, SQLITE_STATIC);
                    if (sqlite3_step(up) == SQLITE_DONE)
                        rc = 0;
                }
                sqlite3_finalize(up);
            }
        }
        sqlite3_finalize(st);
        //> Make both steps permanent together.
        if (rc == 0 && exec("COMMIT") != 0)
            rc = -1;
        if (rc != 0) {
            //> Something failed: undo everything.
            exec("ROLLBACK");
            free(*out);
            *out = NULL;
            *n = 0;
        }
    }
    pthread_mutex_unlock(&lock);
    return rc;
}

//> Conversation between a and b.
int db_history(const char *a, const char *b, db_msg_t **out, int *n)
{
    int rc = -1;
    *out = NULL;
    *n = 0;
    pthread_mutex_lock(&lock);
    sqlite3_stmt *st = NULL;
    if (dbh && sqlite3_prepare_v2(dbh,
            "SELECT sender,recipient,ts,text FROM messages"
            //> ?1 and ?2 are reused for both directions.
            " WHERE (sender=?1 AND recipient=?2) OR (sender=?2 AND recipient=?1)"
            " ORDER BY id", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, a, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, b, -1, SQLITE_STATIC);
        rc = collect(st, out, n);
    }
    sqlite3_finalize(st);
    pthread_mutex_unlock(&lock);
    return rc;
}

//> Delete the conversation.
int db_delete(const char *a, const char *b)
{
    int rc = -1;
    pthread_mutex_lock(&lock);
    sqlite3_stmt *st = NULL;
    if (dbh && sqlite3_prepare_v2(dbh,
            "DELETE FROM messages"
            " WHERE (sender=?1 AND recipient=?2) OR (sender=?2 AND recipient=?1)",
            -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, a, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, b, -1, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_DONE)
            //> Number of rows removed.
            rc = sqlite3_changes(dbh);
    }
    sqlite3_finalize(st);
    pthread_mutex_unlock(&lock);
    return rc;
}

//> Free a list returned above.
void db_free(db_msg_t *msgs)
{
    free(msgs);
}
