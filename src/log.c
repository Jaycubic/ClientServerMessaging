#include "log.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <time.h>

//> Keeps lines from different threads from mixing.
static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;
static int log_quiet = 0;

void log_set_quiet(int quiet)
{
    pthread_mutex_lock(&log_lock);
    log_quiet = quiet;
    pthread_mutex_unlock(&log_lock);
}

//> Print one log line.
void log_event(const char *fmt, ...)
{
    char stamp[16];
    time_t now = time(NULL);
    struct tm tmv;
    //> Thread-safe conversion to local time.
    localtime_r(&now, &tmv);
    //> Format as HH:MM:SS.
    strftime(stamp, sizeof stamp, "%H:%M:%S", &tmv);

    va_list ap;
    //> Collect the variable arguments.
    va_start(ap, fmt);
    //> Lock while printing the whole line.
    pthread_mutex_lock(&log_lock);
    if (!log_quiet) {
        printf("[%s] ", stamp);
        vprintf(fmt, ap);
        printf("\n");
        //> Show it immediately.
        fflush(stdout);
    }
    pthread_mutex_unlock(&log_lock);
    //> Finish with the argument list.
    va_end(ap);
}
