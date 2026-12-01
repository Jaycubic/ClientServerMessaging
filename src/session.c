/* session.c - connection table, per-connection writer threads and outboxes.
 * See session.h for the threading model and lock order. */
#define _GNU_SOURCE
#include "session.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "log.h"
#include "net.h"
#include "stats.h"

static session_t       table[MAX_CLIENTS];
static pthread_mutex_t table_lock    = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  table_empty   = PTHREAD_COND_INITIALIZER;
static pthread_mutex_t delivery_lock = PTHREAD_MUTEX_INITIALIZER;
static int             used_slots;

/* ------------------------------------------------------------------ outbox */

static void outbox_reset(outbox_t *q)
{
    q->head = q->len = 0;
    q->closing = q->dead = 0;
}

/* Free every queued line. Caller holds q->lock. */
static void outbox_discard(outbox_t *q)
{
    while (q->len > 0) {
        free(q->line[q->head]);
        q->head = (q->head + 1) % OUTBOX_CAP;
        q->len--;
    }
}

/* Mark the connection dead (caller holds q->lock): drop the backlog, release
 * every waiter and wake the reader thread so the session gets torn down. */
static void outbox_kill(session_t *s)
{
    outbox_t *q = &s->out;
    q->dead = 1;
    outbox_discard(q);
    pthread_cond_broadcast(&q->not_full);
    pthread_cond_signal(&q->not_empty);
    shutdown(s->fd, SHUT_RDWR);
}

/* Producer side of the bounded buffer. With `patient` set, a full outbox is
 * waited on for OUTBOX_WAIT_MS and a recipient still that far behind is
 * disconnected; otherwise a full outbox just refuses the line (used for
 * best-effort notices such as PRESENCE). 0 = queued, -1 = refused. */
static int outbox_put(session_t *s, const char *line, int patient)
{
    outbox_t *q = &s->out;
    char *copy = strdup(line);
    if (!copy)
        return -1;

    pthread_mutex_lock(&q->lock);
    if (q->len == OUTBOX_CAP && patient && !q->closing && !q->dead) {
        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_sec  += OUTBOX_WAIT_MS / 1000;
        deadline.tv_nsec += (long)(OUTBOX_WAIT_MS % 1000) * 1000000L;
        if (deadline.tv_nsec >= 1000000000L) {
            deadline.tv_sec++;
            deadline.tv_nsec -= 1000000000L;
        }
        while (q->len == OUTBOX_CAP && !q->closing && !q->dead)
            if (pthread_cond_timedwait(&q->not_full, &q->lock, &deadline) == ETIMEDOUT)
                break;
        if (q->len == OUTBOX_CAP && !q->closing && !q->dead) {
            outbox_kill(s);
            stats_slow_consumer();
            log_event("%s (%s) disconnected: slow consumer, %d lines behind",
                      s->name[0] ? s->name : "client", s->addr, OUTBOX_CAP);
        }
    }
    if (q->closing || q->dead || q->len == OUTBOX_CAP) {
        pthread_mutex_unlock(&q->lock);
        free(copy);
        return -1;
    }
    q->line[(q->head + q->len) % OUTBOX_CAP] = copy;
    q->len++;
    pthread_cond_signal(&q->not_empty);
    pthread_mutex_unlock(&q->lock);
    return 0;
}

/* Consumer side: the only code that writes to this session's socket. */
static void *writer_main(void *arg)
{
    session_t *s = arg;
    outbox_t *q = &s->out;

    pthread_mutex_lock(&q->lock);
    for (;;) {
        while (q->len == 0 && !q->closing && !q->dead)
            pthread_cond_wait(&q->not_empty, &q->lock);
        if (q->dead || q->len == 0)              /* dead, or closing and drained */
            break;

        char *line = q->line[q->head];
        q->head = (q->head + 1) % OUTBOX_CAP;
        q->len--;
        pthread_cond_broadcast(&q->not_full);
        pthread_mutex_unlock(&q->lock);          /* never hold a lock across I/O */

        int rc = net_write_line(s->fd, line);
        free(line);

        pthread_mutex_lock(&q->lock);
        if (rc != 0 && !q->dead)
            outbox_kill(s);                      /* peer gone or send timed out */
    }
    pthread_mutex_unlock(&q->lock);

    shutdown(s->fd, SHUT_RDWR);                  /* wake a reader blocked in read() */
    return NULL;
}

/* ------------------------------------------------------------------ table */

void session_table_init(void)
{
    pthread_mutex_lock(&table_lock);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        memset(&table[i], 0, sizeof table[i]);
        table[i].fd = -1;
        pthread_mutex_init(&table[i].out.lock, NULL);
        pthread_cond_init(&table[i].out.not_empty, NULL);
        pthread_cond_init(&table[i].out.not_full, NULL);
    }
    used_slots = 0;
    pthread_mutex_unlock(&table_lock);
}

/* Tell every watcher (except `self`) that `name` came online / went offline.
 * Caller holds table_lock. */
static void notify_presence(const session_t *self, const char *name, const char *what)
{
    char line[MAX_USERNAME + 32];
    snprintf(line, sizeof line, "%s|%s|%s", RSP_PRESENCE, name, what);
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (&table[i] != self && table[i].state == SLOT_LOGGED_IN && table[i].watch)
            outbox_put(&table[i], line, 0);
}

static int count_logged_in(void)
{
    int n = 0;
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (table[i].state == SLOT_LOGGED_IN)
            n++;
    return n;
}

session_t *session_open(int fd, const char *addr)
{
    session_t *s = NULL;
    pthread_mutex_lock(&table_lock);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (table[i].state == SLOT_FREE) {
            s = &table[i];
            s->state = SLOT_CONNECTED;
            s->fd = fd;
            s->watch = 0;
            s->name[0] = '\0';
            snprintf(s->addr, sizeof s->addr, "%s", addr ? addr : "?");
            outbox_reset(&s->out);
            used_slots++;
            break;
        }
    }
    pthread_mutex_unlock(&table_lock);
    if (!s)
        return NULL;

    if (pthread_create(&s->writer, NULL, writer_main, s) != 0) {
        pthread_mutex_lock(&table_lock);
        s->state = SLOT_FREE;
        s->fd = -1;
        used_slots--;
        pthread_mutex_unlock(&table_lock);
        return NULL;
    }
    stats_connection();
    return s;
}

int session_login(session_t *s, const char *name)
{
    int rc = 0;
    pthread_mutex_lock(&table_lock);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (table[i].state == SLOT_LOGGED_IN && strcmp(table[i].name, name) == 0) {
            rc = -1;                       /* duplicate session */
            break;
        }
    }
    if (rc == 0 && s->state == SLOT_CONNECTED) {
        snprintf(s->name, sizeof s->name, "%s", name);
        s->state = SLOT_LOGGED_IN;
        notify_presence(s, name, "online");
        stats_login(count_logged_in());
    } else if (rc == 0) {
        rc = -1;                           /* closing: too late to log in */
    }
    pthread_mutex_unlock(&table_lock);
    return rc;
}

void session_close(session_t *s)
{
    pthread_mutex_lock(&table_lock);
    if (s->state == SLOT_FREE || s->state == SLOT_CLOSING) {
        pthread_mutex_unlock(&table_lock);
        return;
    }
    if (s->state == SLOT_LOGGED_IN)
        notify_presence(s, s->name, "offline");
    s->state = SLOT_CLOSING;               /* invisible to lookups, slot not reusable */
    pthread_mutex_unlock(&table_lock);

    /* Let the writer flush what is queued (e.g. "OK|Goodbye"), then join it. */
    pthread_mutex_lock(&s->out.lock);
    s->out.closing = 1;
    pthread_cond_signal(&s->out.not_empty);
    pthread_cond_broadcast(&s->out.not_full);
    pthread_mutex_unlock(&s->out.lock);
    pthread_join(s->writer, NULL);

    pthread_mutex_lock(&table_lock);
    pthread_mutex_lock(&s->out.lock);
    outbox_discard(&s->out);
    pthread_mutex_unlock(&s->out.lock);
    if (s->fd >= 0)
        close(s->fd);
    s->fd = -1;
    s->name[0] = '\0';
    s->watch = 0;
    s->state = SLOT_FREE;
    used_slots--;
    if (used_slots == 0)
        pthread_cond_broadcast(&table_empty);
    pthread_mutex_unlock(&table_lock);
}

int session_send(session_t *s, const char *line)
{
    return outbox_put(s, line, 1);
}

int session_send_user(const char *name, const char *line)
{
    int rc = -1;
    pthread_mutex_lock(&table_lock);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (table[i].state == SLOT_LOGGED_IN && strcmp(table[i].name, name) == 0) {
            rc = outbox_put(&table[i], line, 1);
            break;
        }
    }
    pthread_mutex_unlock(&table_lock);
    return rc;
}

void session_set_watch(session_t *s, int on)
{
    pthread_mutex_lock(&table_lock);
    s->watch = on ? 1 : 0;
    pthread_mutex_unlock(&table_lock);
}

int session_list(char *out, size_t outsz)
{
    int n = 0;
    size_t len = 0;
    if (outsz == 0)
        return 0;
    out[0] = '\0';
    pthread_mutex_lock(&table_lock);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (table[i].state != SLOT_LOGGED_IN)
            continue;
        size_t nl = strlen(table[i].name);
        if (len + nl + 2 > outsz)
            break;
        if (n > 0)
            out[len++] = ',';
        memcpy(out + len, table[i].name, nl);
        len += nl;
        out[len] = '\0';
        n++;
    }
    pthread_mutex_unlock(&table_lock);
    return n;
}

int session_is_online(const char *name)
{
    int online = 0;
    pthread_mutex_lock(&table_lock);
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (table[i].state == SLOT_LOGGED_IN && strcmp(table[i].name, name) == 0)
            online = 1;
    pthread_mutex_unlock(&table_lock);
    return online;
}

int session_count(void)
{
    pthread_mutex_lock(&table_lock);
    int n = used_slots;
    pthread_mutex_unlock(&table_lock);
    return n;
}

int session_broadcast(const char *line)
{
    int n = 0;
    pthread_mutex_lock(&table_lock);
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (table[i].state == SLOT_LOGGED_IN && outbox_put(&table[i], line, 1) == 0)
            n++;
    pthread_mutex_unlock(&table_lock);
    return n;
}

void session_shutdown_all(void)
{
    pthread_mutex_lock(&table_lock);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (table[i].state == SLOT_FREE)
            continue;
        outbox_t *q = &table[i].out;
        pthread_mutex_lock(&q->lock);
        q->closing = 1;                    /* writer drains, then shutdown(2)s */
        pthread_cond_signal(&q->not_empty);
        pthread_cond_broadcast(&q->not_full);
        pthread_mutex_unlock(&q->lock);
    }
    pthread_mutex_unlock(&table_lock);
}

int session_wait_empty(int seconds)
{
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += seconds;

    pthread_mutex_lock(&table_lock);
    while (used_slots > 0) {
        if (pthread_cond_timedwait(&table_empty, &table_lock, &deadline) == ETIMEDOUT)
            break;
    }
    int empty = (used_slots == 0);
    pthread_mutex_unlock(&table_lock);
    return empty;
}

void session_delivery_lock(void)   { pthread_mutex_lock(&delivery_lock); }
void session_delivery_unlock(void) { pthread_mutex_unlock(&delivery_lock); }
