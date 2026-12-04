/* stats.h - lock-free server counters (C11 atomics), reported by STATS.
 *
 * Counters are bumped from many threads at once; atomic_fetch_add makes each
 * increment indivisible without a mutex, which is cheaper and cannot deadlock.
 */
#ifndef STATS_H
#define STATS_H

#include <stddef.h>

//> A snapshot of all counters.
typedef struct {
    long uptime;          /* seconds since stats_init()                    */
    long connections;     /* TCP connections accepted                      */
    long logins;          /* successful logins                             */
    long messages;        /* messages accepted by SEND                     */
    long live;            /*   ... of which pushed to an online recipient   */
    long stored;          /*   ... of which stored for an offline recipient */
    long slow_drops;      /* clients disconnected as slow consumers        */
    long peak_online;     /* most users logged in at the same time         */
} stats_t;

//> Reset.
void stats_init(void);
//> A connection was accepted.
void stats_connection(void);
//> A user logged in.
void stats_login(int online_now);
//> A message was accepted.
void stats_message(int delivered_live);
//> A slow client was dropped.
void stats_slow_consumer(void);
void stats_snapshot(stats_t *out);

/* "uptime=..;online=..;peak=..;..." - the payload of a STATS reply. */
void stats_format(char *out, size_t outsz, int online_now);

#endif
