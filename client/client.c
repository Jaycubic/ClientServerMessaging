/* client.c - command-line messaging client.
 *
 * Usage: client [-p port] [server_ip user]
 *
 * Two threads, as required by the brief:
 *   main thread     : reads what the user types (poll on stdin + wake pipe)
 *                     and sends protocol lines to the server
 *   receiver thread : blocks in recv(), prints everything the server sends
 *                     (real-time messages, replies, shutdown notice)
 * so an incoming message appears immediately even while the user is typing.
 *
 * The client stores nothing on disk; all state lives in the server.
 */
#define _GNU_SOURCE
//> errno.
#include <errno.h>
//> getaddrinfo: find the server's address.
#include <netdb.h>
//> poll.
#include <poll.h>
//> Threads.
#include <pthread.h>
//> Signals.
#include <signal.h>
//> Atomic flags shared between threads.
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
//> socket, connect, shutdown, setsockopt.
#include <sys/socket.h>
//> struct timeval.
#include <sys/time.h>
//> read, write, close, pipe.
#include <unistd.h>

#include "cli.h"
#include "net.h"

//> Prompt text.
#define PROMPT          "> "
//> Keyboard buffer size.
#define INBUF_SIZE      4096
//> Time limit for connecting and logging in.
#define HANDSHAKE_SECS  5
//> Time limit waiting for the server after QUIT.
#define QUIT_WAIT_MS    3000

//> Socket to the server, -1 when not connected.
static int             sock_fd = -1;
//> Rebuilds lines from the server.
static line_reader_t   reader;
//> The second thread.
static pthread_t       recv_thread;
//> Was it started?
static int             recv_started;
//> Receiver thread uses this pipe to wake the main loop.
static int             wake_pipe[2];            /* receiver / signals -> main loop */
//> Signal handler uses this one.
static int             sig_pipe[2];
//> Are we on a real terminal?
static int             is_tty;
//> Stops two threads printing at once.
static pthread_mutex_t ui_lock = PTHREAD_MUTEX_INITIALIZER;
//> We asked to leave.
static atomic_int      quitting;                /* we initiated the disconnect */
//> The server said it is stopping.
static atomic_int      got_shutdown_notice;     /* server told us it is stopping */
//> The connection broke unexpectedly.
static atomic_int      lost_connection;         /* connection died unexpectedly */
//> Port used by connect.
static int             default_port = DEFAULT_PORT;

/* ---------------- terminal output ---------------- */

//> Redraw the prompt (lock already held).
static void ui_prompt_locked(void)
{
    if (is_tty) {
        fputs(PROMPT, stdout);
        fflush(stdout);
    }
}

/* Print text that may arrive while the user is typing, then redraw prompt. */
//> Print a line without mixing with other output.
static void ui_print(const char *text)
{
    pthread_mutex_lock(&ui_lock);
    if (is_tty)
        //> Return to line start and clear it.
        fputs("\r\033[K", stdout);              /* clear the half-typed prompt line */
    fputs(text, stdout);
    fputc('\n', stdout);
    ui_prompt_locked();
    fflush(stdout);
    pthread_mutex_unlock(&ui_lock);
}

//> Draw the prompt safely.
static void ui_prompt(void)
{
    pthread_mutex_lock(&ui_lock);
    ui_prompt_locked();
    pthread_mutex_unlock(&ui_lock);
}

/* ---------------- receiver thread ---------------- */

//> Write one byte to wake the main loop.
static void wake_main(void)
{
    unsigned char b = 1;
    ssize_t r = write(wake_pipe[1], &b, 1);
    (void)r;
}

//> RECEIVER THREAD: prints whatever the server sends.
static void *receiver(void *arg)
{
    (void)arg;
    char line[MAX_LINE + 1], text[MAX_LINE + 64];
    int r;
    //> Wait for each complete line.
    while ((r = lr_read(&reader, line, sizeof line)) == LR_LINE) {
        //> Format it; note a shutdown notice.
        if (cli_format(line, text, sizeof text) == FMT_SHUTDOWN)
            atomic_store(&got_shutdown_notice, 1);
        //> Show it.
        ui_print(text);
    }
    //> Ended without our request or a notice: connection lost.
    if (!atomic_load(&quitting) && !atomic_load(&got_shutdown_notice))
        atomic_store(&lost_connection, 1);
    //> Wake the main thread.
    wake_main();
    return NULL;
}

/* ---------------- connection ---------------- */

//> Tear down the connection.
static void drop_connection(void)
{
    if (sock_fd >= 0)
        //> shutdown wakes the receiver blocked in recv().
        shutdown(sock_fd, SHUT_RDWR);           /* wakes the receiver's recv() */
    if (recv_started) {
        //> Wait for that thread to finish.
        pthread_join(recv_thread, NULL);
        recv_started = 0;
    }
    if (sock_fd >= 0) {
        //> Close the socket.
        close(sock_fd);
        sock_fd = -1;
    }
}

//> Make a TCP connection. Returns the socket or -1.
static int tcp_connect(const char *host, int port)
{
    char portstr[16];
    //> getaddrinfo wants the port as text.
    snprintf(portstr, sizeof portstr, "%d", port);
    //> hints = what we want; res = list of answers.
    struct addrinfo hints, *res, *ai;
    memset(&hints, 0, sizeof hints);
    //> IPv4 or IPv6.
    hints.ai_family = AF_UNSPEC;
    //> TCP.
    hints.ai_socktype = SOCK_STREAM;
    //> Translate name or IP into addresses.
    if (getaddrinfo(host, portstr, &hints, &res) != 0)
        return -1;
    int fd = -1;
    //> Try each address.
    for (ai = res; ai; ai = ai->ai_next) {
        //> Create a matching socket.
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0)
            continue;
        //> 5 second limit.
        struct timeval tv = { .tv_sec = HANDSHAKE_SECS };
        //> On Linux the send timeout also limits connect().
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);   /* bounds connect() */
        //> connect performs the TCP handshake with the server.
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0)
            break;
        //> Failed: close and try the next.
        close(fd);
        fd = -1;
    }
    //> Free the address list.
    freeaddrinfo(res);
    return fd;
}

/* Log in. On success the welcome and unread messages are printed and the
 * receiver thread is running. Returns 0 on success, -1 on failure. */
//> Connect and log in.
static int do_connect(const cli_result_t *c)
{
    //> Use the typed port or the default.
    int port = c->port ? c->port : default_port;
    //> Open the TCP connection.
    int fd = tcp_connect(c->host, port);
    if (fd < 0) {
        char msg[400];
        snprintf(msg, sizeof msg, "Error: cannot connect to %s:%d", c->host, port);
        ui_print(msg);
        return -1;
    }

    struct timeval tv = { .tv_sec = HANDSHAKE_SECS };
    //> Do not wait forever for the login reply.
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    //> Prepare the line reader.
    lr_init(&reader, fd);

    char line[MAX_LINE + 1], text[MAX_LINE + 64], req[MAX_USERNAME + 16];
    //> Build CONNECT|user.
    snprintf(req, sizeof req, "%s|%s", CMD_CONNECT, c->user);
    //> Send it and read the answer.
    if (net_write_line(fd, req) != 0 || lr_read(&reader, line, sizeof line) != LR_LINE) {
        ui_print("Error: no response from server");
        close(fd);
        return -1;
    }
    cli_format(line, text, sizeof text);
    //> Anything other than OK means refused.
    if (strncmp(line, RSP_OK "|", 3) != 0) {         /* ERR|... : refused */
        ui_print(text);
        close(fd);
        return -1;
    }
    ui_print(text);

    /* "OK|Welcome <user> (<n> unread)" is followed by exactly n UNREAD lines. */
    //> Read the unread count from "(n unread)".
    int unread = 0;
    const char *p = strrchr(line, '(');
    if (p)
        sscanf(p, "(%d unread)", &unread);
    //> Receive and show exactly that many stored messages.
    for (int i = 0; i < unread; i++) {
        if (lr_read(&reader, line, sizeof line) != LR_LINE)
            break;
        cli_format(line, text, sizeof text);
        ui_print(text);
    }

    //> Zero = no time limit: the receiver may wait indefinitely.
    tv.tv_sec = 0;                                   /* receiver blocks indefinitely */
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    //> Reset the flags.
    atomic_store(&quitting, 0);
    atomic_store(&got_shutdown_notice, 0);
    atomic_store(&lost_connection, 0);
    //> Remember the socket.
    sock_fd = fd;
    //> Start the receiver thread.
    if (pthread_create(&recv_thread, NULL, receiver, NULL) != 0) {
        ui_print("Error: cannot start receiver thread");
        close(fd);
        sock_fd = -1;
        return -1;
    }
    recv_started = 1;
    return 0;
}

/* ---------------- main loop ---------------- */

//> Signal handler: only write one byte.
static void on_signal(int sig)
{
    unsigned char b = (unsigned char)sig;
    int saved = errno;
    ssize_t r = write(sig_pipe[1], &b, 1);
    (void)r;
    errno = saved;
}

//> Empty a pipe.
static void drain(int fd)
{
    unsigned char buf[64];
    ssize_t r = read(fd, buf, sizeof buf);
    (void)r;
}

/* Ask the server to close, wait briefly for it, then tear down. */
//> Leave politely.
static void graceful_disconnect(void)
{
    if (sock_fd < 0)
        return;
    //> Mark that this is our choice.
    atomic_store(&quitting, 1);
    //> Send QUIT.
    net_write_line(sock_fd, CMD_QUIT);
    struct pollfd p = { .fd = wake_pipe[0], .events = POLLIN };
    //> Wait up to 3 s for the receiver to see the connection close.
    poll(&p, 1, QUIT_WAIT_MS);                       /* receiver wakes us on EOF */
    //> Clean up.
    drop_connection();
}

/* Handle one complete line of user input. Returns 1 if the client should exit. */
//> Act on one typed line.
static int handle_input(const char *input)
{
    cli_result_t res;
    //> Understand it.
    cli_parse(input, sock_fd >= 0, &res);

    switch (res.kind) {
    case CLI_EMPTY:
        break;
    case CLI_HELP:
        ui_print(cli_help_text());
        break;
    case CLI_ERROR:
        {
            char msg[sizeof res.error + 8];
            snprintf(msg, sizeof msg, "Error: %s", res.error);
            ui_print(msg);
        }
        break;
    //> connect.
    case CLI_CONNECT:
        do_connect(&res);
        break;
    //> Send the protocol line.
    case CLI_SEND:
        if (net_write_line(sock_fd, res.line) != 0)
            ui_print("Error: connection to server lost");
        break;
    //> shutdown: disconnect and exit.
    case CLI_SHUTDOWN:
        graceful_disconnect();
        return 1;
    }
    return 0;
}

static void usage(const char *prog)
{
    fprintf(stderr, "usage: %s [-p port] [server_ip user]\n", prog);
}

//> Client program starts here.
int main(int argc, char **argv)
{
    int opt;
    //> Option -p sets the port.
    while ((opt = getopt(argc, argv, "p:h")) != -1) {
        if (opt == 'p') {
            default_port = atoi(optarg);
        } else {
            usage(argv[0]);
            return 2;
        }
    }
    //> Check the port and the number of arguments.
    if (default_port < 1 || default_port > 65535 ||
        (argc - optind != 0 && argc - optind != 2)) {
        usage(argv[0]);
        return 2;
    }

    //> Terminal or piped input?
    is_tty = isatty(STDIN_FILENO);
    //> Line-buffered output.
    setvbuf(stdout, NULL, _IOLBF, 0);
    //> A dead server must not kill the client.
    signal(SIGPIPE, SIG_IGN);
    //> Create both pipes.
    if (pipe(wake_pipe) != 0 || pipe(sig_pipe) != 0) {
        perror("pipe");
        return 1;
    }
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    //> Ctrl+C.
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    ui_print("Messaging client. Type 'help' for commands.");
    //> Allow: client <ip> <user>
    if (argc - optind == 2) {                        /* convenience: client <ip> <user> */
        char cmd[512];
        snprintf(cmd, sizeof cmd, "connect %s %s", argv[optind], argv[optind + 1]);
        handle_input(cmd);
    }

    char inbuf[INBUF_SIZE];
    size_t inlen = 0;
    int exit_code = 0, running = 1, stdin_open = 1;

    ui_prompt();
    //> MAIN LOOP: keyboard, signals and receiver.
    while (running) {
        struct pollfd fds[3];
        int n = 0;
        //> Receiver ended.
        fds[n++] = (struct pollfd){ .fd = wake_pipe[0], .events = POLLIN };
        //> Signal arrived.
        fds[n++] = (struct pollfd){ .fd = sig_pipe[0],  .events = POLLIN };
        if (stdin_open)
            //> Keyboard input.
            fds[n++] = (struct pollfd){ .fd = STDIN_FILENO, .events = POLLIN };

        //> Sleep until one of them is ready.
        if (poll(fds, (nfds_t)n, -1) < 0) {
            if (errno == EINTR)
                continue;
            break;
        }

        //> Ctrl+C: leave politely.
        if (fds[1].revents & POLLIN) {               /* Ctrl+C / SIGTERM */
            drain(sig_pipe[0]);
            graceful_disconnect();
            break;
        }
        //> The connection ended.
        if (fds[0].revents & POLLIN) {               /* receiver thread ended */
            drain(wake_pipe[0]);
            if (sock_fd >= 0) {
                //> Was it announced?
                int notice = atomic_load(&got_shutdown_notice);
                drop_connection();
                if (notice) {
                    ui_print("Disconnected: server has shut down.");
                } else {
                    ui_print("Disconnected: connection to server lost.");
                    exit_code = 1;
                }
                break;                               /* nothing left to talk to */
            }
        }
        //> The user typed something, or input closed.
        if (stdin_open && (fds[n - 1].revents & (POLLIN | POLLHUP))) {
            //> Read what is available.
            ssize_t r = read(STDIN_FILENO, inbuf + inlen, sizeof inbuf - inlen - 1);
            //> End of input (Ctrl+D).
            if (r <= 0) {                            /* EOF (Ctrl+D or end of pipe) */
                stdin_open = 0;
                graceful_disconnect();
                break;
            }
            inlen += (size_t)r;
            char *nl;
            //> Handle every complete line in the buffer.
            while (running && (nl = memchr(inbuf, '\n', inlen)) != NULL) {
                *nl = '\0';
                if (handle_input(inbuf))
                    running = 0;
                size_t used = (size_t)(nl - inbuf) + 1;
                //> Keep the unfinished part.
                memmove(inbuf, inbuf + used, inlen - used);
                inlen -= used;
            }
            //> A line too long for the buffer is thrown away.
            if (running && inlen >= sizeof inbuf - 1) {
                ui_print("Error: input line too long, discarded");
                inlen = 0;
            }
            if (running)
                ui_prompt();
        }
    }

    //> Final cleanup.
    drop_connection();
    if (is_tty)
        fputc('\n', stdout);
    //> Exit code 1 if the connection was lost.
    return exit_code;
}
