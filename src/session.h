/* session.h - table of client connections, logged-in users and their outboxes.
 *
 * Every accepted connection owns one slot from accept() until session_close().
 * A slot is CONNECTED until the client logs in, then LOGGED_IN (appears in the
 * online-user list), then CLOSING while its writer thread drains, then FREE.
 *
 * Two threads serve each connection:
 *
 *     reader thread (client_handler.c)        writer thread (this file)
 *     lr_read -> login / cmd_handle            waits on the outbox, write()s
 *               \                              /
 *                +--> session_send() --> [ bounded outbox: OUTBOX_CAP lines ]
 *
 * Anyone (its own reader, another user's reader, the main thread during
 * shutdown) may enqueue a line; only the session's writer touches the socket.
 * Enqueueing is O(1), so a sender never waits for a slow recipient's network
 * while holding a global lock. The outbox is the classic bounded buffer:
 * one mutex + two condition variables (not_empty for the consumer, not_full
 * for producers). A producer that finds the outbox full waits at most
 * OUTBOX_WAIT_MS; if the recipient is still that far behind it is
 * disconnected ("slow consumer"). Note the producer may be holding the
 * delivery and table locks while it waits, so a stalled client can delay
 * others once, for at most OUTBOX_WAIT_MS, and is then removed.
 *
 * Lock order (always acquire in this order):
 *     delivery lock  ->  table lock  ->  per-session outbox lock
 */
//> Include guard start.
#ifndef SESSION_H
#define SESSION_H

//> Thread types: mutex, condition variable, thread.
#include <pthread.h>
#include <stddef.h>
#include "protocol.h"

//> Maximum lines waiting for one client.
#define OUTBOX_CAP      256    /* queued lines per connection             */
//> How long a sender waits when that queue is full (milliseconds).
#define OUTBOX_WAIT_MS  2000   /* producer patience when an outbox is full */

//> Life of a slot: free, connected, logged in, closing.
typedef enum { SLOT_FREE = 0, SLOT_CONNECTED, SLOT_LOGGED_IN, SLOT_CLOSING } slot_state_t;

//> The outbox: a bounded queue of lines waiting to be sent.
typedef struct {
    //> Ring buffer of copied lines.
    char           *line[OUTBOX_CAP];  /* ring buffer of malloc'd lines   */
    //> head = oldest line, len = number of lines.
    int             head, len;
    //> Set when closing: send what is left, accept nothing new.
    int             closing;           /* no more input; drain then stop  */
    //> Set when the connection failed: throw everything away.
    int             dead;              /* write failed: drop everything   */
    //> Protects this queue.
    pthread_mutex_t lock;
    //> The writer sleeps on this until there is work.
    pthread_cond_t  not_empty;         /* signalled to the writer         */
    //> Senders sleep on this while the queue is full.
    pthread_cond_t  not_full;          /* signalled to waiting producers  */
} outbox_t;

//> Everything the server knows about one connection.
typedef struct session {
    //> Current life stage.
    slot_state_t    state;
    //> The client's socket.
    int             fd;
    //> Wants presence notices.
    int             watch;             /* receives PRESENCE pushes        */
    //> User name after login.
    char            name[MAX_USERNAME + 1];
    //> Readable "ip:port".
    char            addr[64];
    //> The writer thread.
    pthread_t       writer;
    //> Its outbox.
    outbox_t        out;
} session_t;

void session_table_init(void);

/* Claim a slot for a freshly accepted connection and start its writer thread.
 * NULL if the table is full (or the writer could not be started). */
session_t *session_open(int fd, const char *addr);

/* Atomically claim `name` for this session. 0 = ok, -1 = already online.
 * Watchers are told PRESENCE|name|online. */
int session_login(session_t *s, const char *name);

/* Flush the outbox, stop the writer, close the socket, release the slot.
 * Watchers are told PRESENCE|name|offline. Call once per session. */
void session_close(session_t *s);

/* Queue one protocol line for this session. 0 = queued, -1 = connection gone. */
int session_send(session_t *s, const char *line);

/* Queue a line for the logged-in user `name`. 0 = queued, -1 = not online
 * (or disconnected as a slow consumer). */
int session_send_user(const char *name, const char *line);

/* Opt this session in/out of PRESENCE|<user>|online|offline pushes. */
void session_set_watch(session_t *s, int on);

/* Fill `out` with comma-separated online names. Returns number of users. */
int session_list(char *out, size_t outsz);

/* True if `name` is logged in. */
int session_is_online(const char *name);

/* Number of occupied slots (connected, logged in or closing). */
int session_count(void);

/* Queue `line` for every logged-in user. Returns number of recipients. */
int session_broadcast(const char *line);

/* Ask every connection to finish: writers flush what is queued (e.g. the
 * shutdown notice) and then shutdown(2) the socket, waking blocked readers. */
void session_shutdown_all(void);

/* Block until all slots are free or `seconds` elapse. Returns 1 if empty. */
int session_wait_empty(int seconds);

/* Serialises "is user online? + store message" against "login + fetch unread"
 * so a message can never fall between the two and be missed. */
void session_delivery_lock(void);
void session_delivery_unlock(void);

#endif
