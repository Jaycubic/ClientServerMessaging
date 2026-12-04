//> Ask the C library to expose Linux/GNU features.
#define _GNU_SOURCE
//> Our own declarations.
#include "net.h"

//> errno and codes such as EINTR.
#include <errno.h>
//> struct sockaddr_in, htons, htonl, INADDR_ANY.
#include <netinet/in.h>
//> memset, memchr, memcpy, memmove.
#include <string.h>
//> socket, bind, listen, send, recv, setsockopt.
#include <sys/socket.h>
//> struct timeval, used for timeouts.
#include <sys/time.h>
//> close.
#include <unistd.h>

//> Open the server's door. Returns the listening socket or -1.
int net_listen(int port)
{
    //> Create a socket: IPv4 (AF_INET), TCP (SOCK_STREAM), default protocol (0).
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    //> A negative descriptor means creation failed.
    if (fd < 0)
        return -1;

    //> A variable holding 1, meaning "switch the option on".
    int one = 1;
    //> SO_REUSEADDR: allow restart while old connections are still in TIME_WAIT.
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);

    //> The address structure: which address and port to use.
    struct sockaddr_in addr;
    //> Clear it so no field contains random bytes.
    memset(&addr, 0, sizeof addr);
    //> The address is IPv4.
    addr.sin_family = AF_INET;
    //> INADDR_ANY (0.0.0.0): accept on every local interface.
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    //> Port in network byte order (htons = host to network, short).
    addr.sin_port = htons((unsigned short)port);

    //> bind claims the port. The cast gives the generic address type bind expects.
    if (bind(fd, (struct sockaddr *)&addr, sizeof addr) < 0 ||
        //> listen makes the socket passive; 64 is the queue of waiting clients.
        listen(fd, 64) < 0) {
        //> Remember why it failed, because close() may overwrite errno.
        int saved = errno;
        //> Release the socket.
        close(fd);
        //> Give the caller the original error.
        errno = saved;
        //> Report failure.
        return -1;
    }
    //> Success: nobody is connected yet, but clients may now connect.
    return fd;
}

//> Send all n bytes, however many send() calls it takes.
int net_write_all(int fd, const char *buf, size_t n)
{
    //> off = how many bytes have been sent so far.
    size_t off = 0;
    //> Loop while something is left.
    while (off < n) {
        //> Send from the first unsent byte. MSG_NOSIGNAL: no SIGPIPE on a closed peer.
        ssize_t w = send(fd, buf + off, n - off, MSG_NOSIGNAL);
        //> A negative result is an error.
        if (w < 0) {
            //> EINTR: a signal interrupted the call before anything was sent.
            if (errno == EINTR)
                //> So simply try again.
                continue;
            //> Any other error (EPIPE, ECONNRESET, timeout EAGAIN): give up.
            return -1;
        }
        //> Move forward by the number of bytes accepted (may be fewer than asked).
        off += (size_t)w;
    }
    //> Everything was accepted by the kernel (not proof the peer has read it).
    return 0;
}

//> Send one protocol line.
int net_write_line(int fd, const char *line)
{
    //> Room for MAX_LINE characters plus the newline.
    char out[MAX_LINE + 1];
    //> n = characters copied.
    size_t n = 0;
    //> Copy until the end of the text or the size limit (extra text is cut off).
    for (; line[n] != '\0' && n < MAX_LINE; n++)
        //> Replace newline or carriage return with a space, so one call is one line.
        out[n] = (line[n] == '\n' || line[n] == '\r') ? ' ' : line[n];
    //> Add the single newline that marks the end of the message.
    out[n++] = '\n';
    //> Send exactly n bytes.
    return net_write_all(fd, out, n);
}

//> Limit how long a send() may wait on this socket.
int net_set_send_timeout(int fd, int seconds)
{
    //> A time value: whole seconds, zero microseconds.
    struct timeval tv = { .tv_sec = seconds, .tv_usec = 0 };
    //> SO_SNDTIMEO: when it expires, send() fails or returns a partial count.
    return setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
}

//> Prepare a reader for one connection.
void lr_init(line_reader_t *lr, int fd)
{
    //> Remember the socket.
    lr->fd = fd;
    //> The bucket starts empty.
    lr->len = 0;
}

//> Return exactly one line, collecting more bytes when needed.
int lr_read(line_reader_t *lr, char *out, size_t outsz)
{
    //> Repeat until we can return something.
    for (;;) {
        //> Is there a newline among the bytes we already hold?
        char *nl = memchr(lr->buf, '\n', lr->len);
        //> Yes: we have a complete line.
        if (nl) {
            //> Length of the line before the newline.
            size_t linelen = (size_t)(nl - lr->buf);
            //> Bytes to remove from the bucket, including the newline.
            size_t consumed = linelen + 1;
            //> Drop a trailing carriage return (Windows-style line ending).
            if (linelen > 0 && lr->buf[linelen - 1] == '\r')
                linelen--;
            //> Too long for the caller's buffer or the protocol limit.
            if (linelen >= outsz || linelen > MAX_LINE)
                return LR_TOO_LONG;
            //> Copy the line out.
            memcpy(out, lr->buf, linelen);
            //> End it as a C string.
            out[linelen] = '\0';
            //> Slide leftover bytes to the front (memmove is safe for overlapping memory).
            memmove(lr->buf, lr->buf + consumed, lr->len - consumed);
            //> Fewer bytes remain.
            lr->len -= consumed;
            //> One line delivered.
            return LR_LINE;
        }
        //> Bucket is over the limit and still has no newline.
        if (lr->len > MAX_LINE)       /* no newline within the limit */
            return LR_TOO_LONG;

        //> Receive more bytes into the free space; sleeps until something arrives.
        ssize_t r = recv(lr->fd, lr->buf + lr->len, sizeof lr->buf - lr->len, 0);
        //> Receiving failed.
        if (r < 0) {
            //> Interrupted by a signal: try again.
            if (errno == EINTR)
                continue;
            //> Real error.
            return LR_ERROR;
        }
        //> 0 bytes means the other side closed the connection.
        if (r == 0)
            return LR_EOF;
        //> Count the new bytes, then check for a newline again.
        lr->len += (size_t)r;
    }
}
