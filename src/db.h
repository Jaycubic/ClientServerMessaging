/* db.h - server-side message storage interface.
 *
 //> NOTE: the comment above is out of date; the real versions are db_sqlite.c and db_file.c.
 * Implemented by db_stub.c (in-memory, used for development/tests) and to be
 * replaced by the persistent implementation (SQLite / flat file). Every
 * function must be thread safe: the server calls them from many threads.
 */
#ifndef DB_H
#define DB_H

#include <time.h>
#include "protocol.h"

//> One stored message.
typedef struct {
    //> Sender.
    char   from[MAX_USERNAME + 1];
    //> Recipient.
    char   to[MAX_USERNAME + 1];
    //> Time sent.
    time_t ts;
    //> Message text.
    char   text[MAX_TEXT + 1];
} db_msg_t;

//> Open storage.
int  db_init(const char *path);   /* 0 ok, -1 error */
//> Close storage.
void db_close(void);

/* Store a message. delivered=1 if it was already pushed to an online user. */
//> Save one message.
int  db_save(const char *from, const char *to, const char *text, int delivered);

/* Fetch (and mark delivered) all undelivered messages for `user`, oldest
 * first. On success *out is malloc'd (free with db_free), *n may be 0. */
//> Get waiting messages and mark them delivered.
int  db_take_unread(const char *user, db_msg_t **out, int *n);

/* All messages exchanged between a and b, in both directions, oldest first. */
//> Get the conversation between two users.
int  db_history(const char *a, const char *b, db_msg_t **out, int *n);

/* Delete every message between a and b. Returns number deleted, or -1. */
//> Delete that conversation.
int  db_delete(const char *a, const char *b);

//> Free a result list.
void db_free(db_msg_t *msgs);

#endif
