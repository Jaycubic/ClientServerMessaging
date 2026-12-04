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

//> The table of all connections, shared by every thread.
static session_t       table[MAX_CLIENTS];
//> Protects the table.
static pthread_mutex_t table_lock    = PTHREAD_MUTEX_INITIALIZER;
//> Signalled when the last slot becomes free (used at shutdown).
static pthread_cond_t  table_empty   = PTHREAD_COND_INITIALIZER;
//> Keeps "send a message" and "log in" from overlapping.
static pthread_mutex_t delivery_lock = PTHREAD_MUTEX_INITIALIZER;
//> Number of slots in use.
static int             used_slots;

/* ------------------------------------------------------------------ outbox */

//> Make a queue empty and open.
static void outbox_reset(outbox_t *q)
{
    q->head = q->len = 0;
    q->closing = q->dead = 0;
}

/* Free every queued line. Caller holds q->lock. */
//> Free all queued lines.
static void outbox_discard(outbox_t *q)
{
    //> While lines remain.
    while (q->len > 0) {
        //> Free the oldest.
        free(q->line[q->head]);
        //> Move head forward, wrapping around the ring.
        q->head = (q->head + 1) % OUTBOX_CAP;
        //> One fewer.
        q->len--;
    }
}

/* Mark the connection dead (caller holds q->lock): drop the backlog, release
 * every waiter and wake the reader thread so the session gets torn down. */
//> Declare a connection dead.
static void outbox_kill(session_t *s)
{
    outbox_t *q = &s->out;
    //> No more lines accepted.
    q->dead = 1;
    //> Drop the backlog.
    outbox_discard(q);
    //> Wake every waiting sender.
    pthread_cond_broadcast(&q->not_full);
    //> Wake the writer.
    pthread_cond_signal(&q->not_empty);
    //> Shut the socket so blocked reads and writes return.
    shutdown(s->fd, SHUT_RDWR);
}

/* Producer side of the bounded buffer. With `patient` set, a full outbox is
 * waited on for OUTBOX_WAIT_MS and a recipient still that far behind is
 * disconnected; otherwise a full outbox just refuses the line (used for
 * best-effort notices such as PRESENCE). 0 = queued, -1 = refused. */
//> PRODUCER: add a line to a client's queue.
static int outbox_put(session_t *s, const char *line, int patient)
{
    outbox_t *q = &s->out;
    //> Keep our own copy of the text.
    char *copy = strdup(line);
    if (!copy)
        return -1;

    //> Lock the queue.
    pthread_mutex_lock(&q->lock);
    //> Queue full and this sender is willing to wait.
    if (q->len == OUTBOX_CAP && patient && !q->closing && !q->dead) {
        struct timespec deadline;
        //> Current time.
        clock_gettime(CLOCK_REALTIME, &deadline);
        //> Add the waiting time to get a deadline (seconds part).
        deadline.tv_sec  += OUTBOX_WAIT_MS / 1000;
        //> Add the milliseconds part as nanoseconds.
        deadline.tv_nsec += (long)(OUTBOX_WAIT_MS % 1000) * 1000000L;
        //> Carry over if nanoseconds exceed one second.
        if (deadline.tv_nsec >= 1000000000L) {
            deadline.tv_sec++;
            deadline.tv_nsec -= 1000000000L;
        }
        //> Wait while still full (loop guards against false wake-ups).
        while (q->len == OUTBOX_CAP && !q->closing && !q->dead)
            //> Sleep until space appears or the deadline passes; the lock is released while asleep.
            if (pthread_cond_timedwait(&q->not_full, &q->lock, &deadline) == ETIMEDOUT)
                break;
        //> Still full after waiting: this client is too slow.
        if (q->len == OUTBOX_CAP && !q->closing && !q->dead) {
            //> Disconnect it.
            outbox_kill(s);
            //> Count it.
            stats_slow_consumer();
            log_event("%s (%s) disconnected: slow consumer, %d lines behind",
                      s->name[0] ? s->name : "client", s->addr, OUTBOX_CAP);
        }
    }
    //> Cannot queue: closing, dead or still full.
    if (q->closing || q->dead || q->len == OUTBOX_CAP) {
        pthread_mutex_unlock(&q->lock);
        free(copy);
        //> Report refusal.
        return -1;
    }
    //> Put the line at the tail of the ring.
    q->line[(q->head + q->len) % OUTBOX_CAP] = copy;
    //> One more line.
    q->len++;
    //> Wake the writer.
    pthread_cond_signal(&q->not_empty);
    //> Unlock.
    pthread_mutex_unlock(&q->lock);
    return 0;
}

/* Consumer side: the only code that writes to this session's socket. */
//> CONSUMER: the writer thread of one client.
static void *writer_main(void *arg)
{
    session_t *s = arg;
    outbox_t *q = &s->out;

    //> Lock the queue.
    pthread_mutex_lock(&q->lock);
    for (;;) {
        //> Nothing to send: sleep.
        while (q->len == 0 && !q->closing && !q->dead)
            pthread_cond_wait(&q->not_empty, &q->lock);
        //> Stop if dead, or closing with nothing left.
        if (q->dead || q->len == 0)              /* dead, or closing and drained */
            break;

        //> Take the oldest line.
        char *line = q->line[q->head];
        //> Advance head.
        q->head = (q->head + 1) % OUTBOX_CAP;
        //> One fewer.
        q->len--;
        //> Tell senders there is room.
        pthread_cond_broadcast(&q->not_full);
        //> Unlock BEFORE the slow network send.
        pthread_mutex_unlock(&q->lock);          /* never hold a lock across I/O */

        //> Send it.
        int rc = net_write_line(s->fd, line);
        //> Free our copy.
        free(line);

        //> Lock again before the next check.
        pthread_mutex_lock(&q->lock);
        //> Send failed or timed out.
        if (rc != 0 && !q->dead)
            //> Drop this client.
            outbox_kill(s);                      /* peer gone or send timed out */
    }
    pthread_mutex_unlock(&q->lock);

    //> Wake the reader thread so it can clean up.
    shutdown(s->fd, SHUT_RDWR);                  /* wake a reader blocked in read() */
    return NULL;
}

/* ------------------------------------------------------------------ table */

//> Prepare the table at server start.
void session_table_init(void)
{
    pthread_mutex_lock(&table_lock);
    //> For every slot.
    for (int i = 0; i < MAX_CLIENTS; i++) {
        //> Zero it.
        memset(&table[i], 0, sizeof table[i]);
        //> No socket yet.
        table[i].fd = -1;
        //> Create its lock and condition variables.
        pthread_mutex_init(&table[i].out.lock, NULL);
        pthread_cond_init(&table[i].out.not_empty, NULL);
        pthread_cond_init(&table[i].out.not_full, NULL);
    }
    used_slots = 0;
    pthread_mutex_unlock(&table_lock);
}

/* Tell every watcher (except `self`) that `name` came online / went offline.
 * Caller holds table_lock. */
//> Tell watchers that a user came or went.
static void notify_presence(const session_t *self, const char *name, const char *what)
{
    char line[MAX_USERNAME + 32];
    //> Build PRESENCE|name|online or offline.
    snprintf(line, sizeof line, "%s|%s|%s", RSP_PRESENCE, name, what);
    for (int i = 0; i < MAX_CLIENTS; i++)
        //> Every other logged-in watcher.
        if (&table[i] != self && table[i].state == SLOT_LOGGED_IN && table[i].watch)
            //> Best effort: never wait (patient = 0).
            outbox_put(&table[i], line, 0);
}

//> Count logged-in users.
static int count_logged_in(void)
{
    int n = 0;
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (table[i].state == SLOT_LOGGED_IN)
            n++;
    return n;
}

//> Give a new connection a slot.
session_t *session_open(int fd, const char *addr)
{
    session_t *s = NULL;
    //> Lock the table.
    pthread_mutex_lock(&table_lock);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        //> Find a free slot.
        if (table[i].state == SLOT_FREE) {
            s = &table[i];
            //> Claim it.
            s->state = SLOT_CONNECTED;
            //> Remember the socket.
            s->fd = fd;
            s->watch = 0;
            s->name[0] = '\0';
            snprintf(s->addr, sizeof s->addr, "%s", addr ? addr : "?");
            //> Empty its queue.
            outbox_reset(&s->out);
            //> One more in use.
            used_slots++;
            break;
        }
    }
    //> Unlock.
    pthread_mutex_unlock(&table_lock);
    //> Table full.
    if (!s)
        return NULL;

    //> Start the writer thread.
    if (pthread_create(&s->writer, NULL, writer_main, s) != 0) {
        pthread_mutex_lock(&table_lock);
        //> It failed: give the slot back.
        s->state = SLOT_FREE;
        s->fd = -1;
        used_slots--;
        pthread_mutex_unlock(&table_lock);
        return NULL;
    }
    //> Count the connection.
    stats_connection();
    return s;
}

//> Claim a user name.
int session_login(session_t *s, const char *name)
{
    int rc = 0;
    //> Check and claim under ONE lock, so two logins cannot both succeed.
    pthread_mutex_lock(&table_lock);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        //> Is the name already online?
        if (table[i].state == SLOT_LOGGED_IN && strcmp(table[i].name, name) == 0) {
            rc = -1;                       /* duplicate session */
            break;
        }
    }
    //> Not taken and this slot is still waiting to log in.
    if (rc == 0 && s->state == SLOT_CONNECTED) {
        //> Store the name.
        snprintf(s->name, sizeof s->name, "%s", name);
        //> Now visible as online.
        s->state = SLOT_LOGGED_IN;
        //> Tell watchers.
        notify_presence(s, name, "online");
        //> Update login counters and peak.
        stats_login(count_logged_in());
    } else if (rc == 0) {
        //> The slot is closing.
        rc = -1;                           /* closing: too late to log in */
    }
    pthread_mutex_unlock(&table_lock);
    return rc;
}

//> End a connection and free its slot.
void session_close(session_t *s)
{
    pthread_mutex_lock(&table_lock);
    //> Already free or closing: do nothing.
    if (s->state == SLOT_FREE || s->state == SLOT_CLOSING) {
        pthread_mutex_unlock(&table_lock);
        return;
    }
    //> Announce offline if it had logged in.
    if (s->state == SLOT_LOGGED_IN)
        notify_presence(s, s->name, "offline");
    //> CLOSING: not found by lookups, not reusable yet.
    s->state = SLOT_CLOSING;               /* invisible to lookups, slot not reusable */
    //> Unlock before waiting for the writer.
    pthread_mutex_unlock(&table_lock);

    /* Let the writer flush what is queued (e.g. "OK|Goodbye"), then join it. */
    pthread_mutex_lock(&s->out.lock);
    //> Ask the writer to finish.
    s->out.closing = 1;
    //> Wake it.
    pthread_cond_signal(&s->out.not_empty);
    pthread_cond_broadcast(&s->out.not_full);
    pthread_mutex_unlock(&s->out.lock);
    //> Wait until it has sent what was queued and ended.
    pthread_join(s->writer, NULL);

    pthread_mutex_lock(&table_lock);
    pthread_mutex_lock(&s->out.lock);
    //> Free anything left.
    outbox_discard(&s->out);
    pthread_mutex_unlock(&s->out.lock);
    if (s->fd >= 0)
        //> Close the socket (the only place).
        close(s->fd);
    s->fd = -1;
    s->name[0] = '\0';
    s->watch = 0;
    //> The slot can be reused.
    s->state = SLOT_FREE;
    used_slots--;
    //> Last one gone.
    if (used_slots == 0)
        //> Wake the shutdown waiter.
        pthread_cond_broadcast(&table_empty);
    pthread_mutex_unlock(&table_lock);
}

//> Queue a line for this session, willing to wait.
int session_send(session_t *s, const char *line)
{
    return outbox_put(s, line, 1);
}

//> Queue a line for a user by name.
int session_send_user(const char *name, const char *line)
{
    int rc = -1;
    pthread_mutex_lock(&table_lock);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        //> Find that logged-in user.
        if (table[i].state == SLOT_LOGGED_IN && strcmp(table[i].name, name) == 0) {
            //> Queue it; -1 if refused.
            rc = outbox_put(&table[i], line, 1);
            break;
        }
    }
    pthread_mutex_unlock(&table_lock);
    return rc;
}

//> Switch presence notices on or off.
void session_set_watch(session_t *s, int on)
{
    pthread_mutex_lock(&table_lock);
    s->watch = on ? 1 : 0;
    pthread_mutex_unlock(&table_lock);
}

//> Build "alice,bob,..." of online users.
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
        //> Stop if the next name would not fit.
        if (len + nl + 2 > outsz)
            break;
        //> Comma between names.
        if (n > 0)
            out[len++] = ',';
        //> Append the name.
        memcpy(out + len, table[i].name, nl);
        len += nl;
        out[len] = '\0';
        n++;
    }
    pthread_mutex_unlock(&table_lock);
    return n;
}

//> Is this user logged in?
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

//> Number of slots in use.
int session_count(void)
{
    pthread_mutex_lock(&table_lock);
    int n = used_slots;
    pthread_mutex_unlock(&table_lock);
    return n;
}

//> Send a line to every logged-in user (shutdown notice).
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

//> Ask every connection to finish.
void session_shutdown_all(void)
{
    pthread_mutex_lock(&table_lock);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (table[i].state == SLOT_FREE)
            continue;
        outbox_t *q = &table[i].out;
        pthread_mutex_lock(&q->lock);
        //> Writer drains the queue, then shuts the socket.
        q->closing = 1;                    /* writer drains, then shutdown(2)s */
        pthread_cond_signal(&q->not_empty);
        pthread_cond_broadcast(&q->not_full);
        pthread_mutex_unlock(&q->lock);
    }
    pthread_mutex_unlock(&table_lock);
}

//> Wait until all slots are free.
int session_wait_empty(int seconds)
{
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    //> Deadline = now + seconds.
    deadline.tv_sec += seconds;

    pthread_mutex_lock(&table_lock);
    //> While connections remain.
    while (used_slots > 0) {
        //> Sleep until signalled or time runs out.
        if (pthread_cond_timedwait(&table_empty, &table_lock, &deadline) == ETIMEDOUT)
            break;
    }
    //> Did everyone leave?
    int empty = (used_slots == 0);
    pthread_mutex_unlock(&table_lock);
    return empty;
}

//> Helpers so other files can use the delivery lock.
void session_delivery_lock(void)   { pthread_mutex_lock(&delivery_lock); }
void session_delivery_unlock(void) { pthread_mutex_unlock(&delivery_lock); }
