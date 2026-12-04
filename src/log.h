/* log.h - thread-safe timestamped console logging for server events. */
#ifndef LOG_H
#define LOG_H

//> printf-style server log with a timestamp.
void log_event(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
//> Silence output during tests.
void log_set_quiet(int quiet);   /* suppress output (used by unit tests) */

#endif
