/* net.h - socket helpers: listening socket, safe writes, buffered line reader. */
//> Include guard: if NET_H is not defined yet, keep reading.
#ifndef NET_H
//> Define it, so a second include is skipped.
#define NET_H

//> Gives the type size_t.
#include <stddef.h>
//> Our limits such as MAX_LINE.
#include "protocol.h"

/* Create a TCP listening socket on all interfaces. Returns fd or -1. */
//> Declaration: open the server's listening socket.
int net_listen(int port);

/* Write exactly n bytes (retries on EINTR/short writes, never raises SIGPIPE).
 * Returns 0 on success, -1 on error. */
//> Declaration: send exactly n bytes.
int net_write_all(int fd, const char *buf, size_t n);

/* Write one protocol line (appends '\n'; embedded newlines become spaces;
 * truncated to MAX_LINE). Returns 0 on success, -1 on error. */
//> Declaration: send one newline-terminated line.
int net_write_line(int fd, const char *line);

/* Bound how long a send() to a stalled peer may block. */
//> Declaration: limit how long send() may wait.
int net_set_send_timeout(int fd, int seconds);

/* Buffered reader that turns a byte stream into lines. One per connection;
 * used by exactly one thread. */
//> The "bucket" that rebuilds lines from the TCP byte stream.
typedef struct {
    //> Which socket we read from.
    int    fd;
    //> How many bytes are waiting in the bucket.
    size_t len;
    //> The bucket itself: room for a full line plus CR and LF.
    char   buf[MAX_LINE + 2];
} line_reader_t;

//> lr_read result: the other side closed the connection.
#define LR_EOF       0
//> lr_read result: one complete line was returned.
#define LR_LINE      1
//> lr_read result: reading failed.
#define LR_ERROR    (-1)
//> lr_read result: line exceeded the limit.
#define LR_TOO_LONG (-2)

//> Prepare an empty reader for a socket.
void lr_init(line_reader_t *lr, int fd);

/* Read the next line into out (NUL-terminated, '\n'/'\r' stripped).
 * Returns LR_LINE, LR_EOF (peer closed), LR_ERROR, or LR_TOO_LONG. */
//> Get the next complete line.
int lr_read(line_reader_t *lr, char *out, size_t outsz);

//> End of the include guard.
#endif
