/* stats.c - see stats.h. */
//COUNT TOTAL CONNECTIONS, LOGINS, MESSEGES, PEAK ONLINE USERS
#include "stats.h"

//> Atomic types: safe updates without a mutex.
#include <stdatomic.h>
#include <stdio.h>
#include <time.h>

//> Server start time.
static atomic_long started;
//> The counters.
static atomic_long connections, logins, messages, live, stored, slow_drops, peak_online;

//> Reset everything.
void stats_init(void)
{
    atomic_store(&started, (long)time(NULL));
    atomic_store(&connections, 0);
    atomic_store(&logins, 0);
    atomic_store(&messages, 0);
    atomic_store(&live, 0);
    atomic_store(&stored, 0);
    atomic_store(&slow_drops, 0);
    atomic_store(&peak_online, 0);
}

//> Atomically add one.
void stats_connection(void)   { atomic_fetch_add(&connections, 1); }
void stats_slow_consumer(void) { atomic_fetch_add(&slow_drops, 1); }

//> Count a login and update the peak.
void stats_login(int online_now)
{
    atomic_fetch_add(&logins, 1);
    /* Lock-free "max": retry the compare-and-swap until we either install the
     * new peak or see that another thread already stored a larger one. */
    //> Read the current peak.
    long seen = atomic_load(&peak_online);
    while (online_now > seen &&
           //> Compare-and-swap: store the new peak only if nobody changed it meanwhile, else retry.
           !atomic_compare_exchange_weak(&peak_online, &seen, (long)online_now)) //TRACK THE NUMBER OF USERS ONLINE AT ONCE AND UPDATE THE OLD RECORD
        ;
}

//> Count a message: live or stored.
void stats_message(int delivered_live)
{
    atomic_fetch_add(&messages, 1);
    atomic_fetch_add(delivered_live ? &live : &stored, 1);
}

//> Copy all counters.
void stats_snapshot(stats_t *o)
{
    long t0 = atomic_load(&started);
    o->uptime      = t0 ? (long)time(NULL) - t0 : 0;
    o->connections = atomic_load(&connections);
    o->logins      = atomic_load(&logins);
    o->messages    = atomic_load(&messages);
    o->live        = atomic_load(&live);
    o->stored      = atomic_load(&stored);
    o->slow_drops  = atomic_load(&slow_drops);
    o->peak_online = atomic_load(&peak_online);
}

//> Format them as one text line.
void stats_format(char *out, size_t outsz, int online_now)
{
    stats_t s;
    stats_snapshot(&s);
    snprintf(out, outsz,
             "uptime=%ld;online=%d;peak=%ld;connections=%ld;logins=%ld;"
             "messages=%ld;live=%ld;stored=%ld;slow_drops=%ld",
             s.uptime, online_now, s.peak_online, s.connections, s.logins,
             s.messages, s.live, s.stored, s.slow_drops);
}
