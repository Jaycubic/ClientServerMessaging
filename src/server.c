/* server.c - entry point: accept loop, thread-per-client, graceful shutdown.
 *
 * Usage: server [-p port] [-u users_file] [-d data_file]
 *
 * Threads: this main thread only accepts. Each connection then gets a reader
 * thread (client_handler.c: login + commands) and a writer thread
 * (session.c: drains the connection's bounded outbox onto the socket).
 *
 * Shutdown: SIGINT/SIGTERM (Ctrl+C) or typing "shutdown" on the server console.
 * The signal handler only writes a byte to a self-pipe (async-signal-safe);
 * the main loop poll()s the listening socket and that pipe together.
 */
//> Expose Linux/GNU features.
#define _GNU_SOURCE
//> inet_ntoa: turn an address into readable text.
#include <arpa/inet.h>
//> errno.
#include <errno.h>
//> poll: wait on several descriptors at once.
#include <poll.h>
//> Threads.
#include <pthread.h>
//> sigaction, signal.
#include <signal.h>
//> printing and fgets.
#include <stdio.h>
//> atoi.
#include <stdlib.h>
//> string functions.
#include <string.h>
//> pipe, write, close, getopt, isatty, usleep.
#include <unistd.h>

//> The per-client reader thread.
#include "client_handler.h"
//> Message storage.
#include "db.h"
//> Timestamped server log.
#include "log.h"
//> Our socket helpers.
#include "net.h"
//> Shared limits and protocol words.
#include "protocol.h"
//> The table of connected clients.
#include "session.h"
//> Server counters.
#include "stats.h"
//> The valid-user list.
#include "users.h"

//> Longest a send to a client may wait, in seconds.
#define SEND_TIMEOUT_SECS 3
//> Longest we wait for clients to leave at shutdown.
#define SHUTDOWN_WAIT_SECS 5

//> The self-pipe: [0] is the read end, [1] is the write end.
static int wake_pipe[2] = { -1, -1 };

//> Signal handler for Ctrl+C and kill. Only async-signal-safe work here.
static void on_signal(int sig)
{
    //> Save errno: we may have interrupted code that is about to read it.
    int saved = errno;
    //> Turn the signal number into one byte.
    unsigned char b = (unsigned char)sig;
    //> Write it into the pipe; this wakes poll() in main.
    ssize_t r = write(wake_pipe[1], &b, 1);
    //> Result deliberately ignored (silences a compiler warning).
    (void)r;
    //> Restore errno.
    errno = saved;
}

//> Print how to start the server.
static void usage(const char *prog)
{
    fprintf(stderr, "usage: %s [-p port] [-u users_file] [-d data_file]\n", prog);
}

/* Read one console line. Returns 1 if the operator asked to shut down,
 * -1 if stdin is closed, else 0. */
//> Handle one line typed on the server's own terminal.
static int handle_console(void)
{
    //> Buffer for the typed command.
    char cmd[128];
    //> Read a line; NULL means the input was closed.
    if (!fgets(cmd, sizeof cmd, stdin))
        return -1;
    //> Cut off the newline.
    cmd[strcspn(cmd, "\r\n")] = '\0';
    //> "shutdown" or "quit" stops the server.
    if (strcmp(cmd, "shutdown") == 0 || strcmp(cmd, "quit") == 0) {
        log_event("Shutdown requested from console");
        //> Tell main to shut down.
        return 1;
    }
    //> "users": print who is online.
    if (strcmp(cmd, "users") == 0) {
        char list[MAX_LINE];
        int n = session_list(list, sizeof list);
        log_event("%d online: %s", n, list);
    //> "stats": print the counters.
    } else if (strcmp(cmd, "stats") == 0) {
        char list[MAX_LINE], body[512];
        stats_format(body, sizeof body, session_list(list, sizeof list));
        log_event("stats: %s", body);
    //> Anything else that is not empty: show help.
    } else if (cmd[0] != '\0') {
        log_event("console commands: users, stats, shutdown");
    }
    //> Keep running.
    return 0;
}

//> Program entry point.
int main(int argc, char **argv)
{
    //> Default port.
    int port = DEFAULT_PORT;
    //> Default valid-user file.
    const char *users_file = "users.txt";
    //> Default database file.
    const char *data_file = "messages.db";

    int opt;
    //> Read the options one by one; ':' means the letter takes a value.
    while ((opt = getopt(argc, argv, "p:u:d:h")) != -1) {
        switch (opt) {
        //> -p: convert the text to a number (non-numbers become 0).
        case 'p': port = atoi(optarg); break;
        //> -u: user list file.
        case 'u': users_file = optarg; break;
        //> -d: database file.
        case 'd': data_file = optarg; break;
        //> -h or unknown option: show help and exit.
        default:  usage(argv[0]); return 2;
        }
    }
    //> A port must fit in 16 bits.
    if (port < 0 || port > 65535) {
        usage(argv[0]);
        return 2;
    }

    //> Load the valid users into memory.
    int nusers = users_load(users_file);
    if (nusers < 0) {
        fprintf(stderr, "cannot read user list '%s': %s\n", users_file, strerror(errno));
        return 1;
    }
    //> Open or create the message storage.
    if (db_init(data_file) != 0) {
        fprintf(stderr, "cannot initialise message storage '%s': %s\n", data_file, strerror(errno));
        return 1;
    }
    //> Mark every client slot free and create its locks.
    session_table_init();
    //> Zero the counters.
    stats_init();

    //> Create the self-pipe before installing the handler.
    if (pipe(wake_pipe) != 0) {
        perror("pipe");
        return 1;
    }
    //> Describes how a signal should be handled.
    struct sigaction sa;
    //> Clear it.
    memset(&sa, 0, sizeof sa);
    //> Function to run when the signal arrives.
    sa.sa_handler = on_signal;
    //> Block no extra signals while the handler runs.
    sigemptyset(&sa.sa_mask);
    //> Ctrl+C.
    sigaction(SIGINT, &sa, NULL);
    //> The normal kill signal.
    sigaction(SIGTERM, &sa, NULL);
    //> Ignore SIGPIPE so a dead connection can never kill the server.
    signal(SIGPIPE, SIG_IGN);

    //> socket + SO_REUSEADDR + bind + listen (see net.c).
    int lfd = net_listen(port);
    //> Failure: print the reason and exit.
    if (lfd < 0) {
        perror("listen");
        return 1;
    }
    //> Port 0 asks the operating system to choose a free port.
    if (port == 0) {                       /* report the ephemeral port chosen */
        struct sockaddr_in a;
        socklen_t alen = sizeof a;
        //> Ask which port was chosen.
        getsockname(lfd, (struct sockaddr *)&a, &alen);
        //> Convert it back to normal byte order.
        port = ntohs(a.sin_port);
    }
    //> Report that we are ready.
    log_event("Listening on port %d (%d valid users). Ctrl+C or 'shutdown' to stop.",
              port, nusers);

    //> Watch the keyboard only if there is a real terminal.
    int console = isatty(STDIN_FILENO);
    //> Main loop flag.
    int running = 1;
    //> Wait for events until told to stop.
    while (running) {
        //> List of things poll will watch.
        struct pollfd fds[3];
        int nfds = 0;
        //> 1) the listening socket: a new client is waiting.
        fds[nfds++] = (struct pollfd){ .fd = lfd,          .events = POLLIN };
        //> 2) the pipe: a signal arrived.
        fds[nfds++] = (struct pollfd){ .fd = wake_pipe[0], .events = POLLIN };
        if (console)
            //> 3) the keyboard: the operator typed something.
            fds[nfds++] = (struct pollfd){ .fd = STDIN_FILENO, .events = POLLIN };

        //> Sleep until one of them is ready (-1 = no time limit).
        if (poll(fds, (nfds_t)nfds, -1) < 0) {
            //> Interrupted by a signal: just poll again; the pipe will show it.
            if (errno == EINTR)
                continue;
            perror("poll");
            break;
        }
        //> The signal pipe has data.
        if (fds[1].revents & POLLIN) {
            log_event("Signal received");
            //> Leave the loop and shut down.
            running = 0;
            break;
        }
        //> The operator typed, or the keyboard closed.
        if (console && (fds[2].revents & (POLLIN | POLLHUP))) {
            //> Handle the command.
            int c = handle_console();
            //> It asked for shutdown.
            if (c == 1) {
                running = 0;
                break;
            }
            //> Keyboard closed: stop watching it.
            if (c < 0)
                console = 0;               /* stdin closed: ignore the console */
        }
        //> A client is waiting to be accepted.
        if (fds[0].revents & POLLIN) {
            //> Will receive the client's address.
            struct sockaddr_in ca;
            //> Size of that structure.
            socklen_t clen = sizeof ca;
            //> accept returns a NEW socket for this client; lfd keeps listening.
            int cfd = accept(lfd, (struct sockaddr *)&ca, &clen);
            //> accept failed.
            if (cfd < 0) {
                if (errno != EINTR && errno != ECONNABORTED)
                    //> For lasting errors (for example too many open files) pause 10 ms to avoid spinning.
                    usleep(10000);         /* e.g. EMFILE: avoid a busy loop */
                continue;
            }
            //> Buffer for "ip:port".
            char addr[64];
            //> Build readable text from the client's address.
            snprintf(addr, sizeof addr, "%s:%d", inet_ntoa(ca.sin_addr), ntohs(ca.sin_port));
            //> A frozen client may not block a send for more than 3 seconds.
            net_set_send_timeout(cfd, SEND_TIMEOUT_SECS);

            //> Claim a slot and start this client's writer thread.
            session_t *s = session_open(cfd, addr);
            //> No slot available.
            if (!s) {
                //> Tell the client why.
                net_write_line(cfd, "ERR|Server full");
                //> Close its socket.
                close(cfd);
                log_event("rejected %s: server full", addr);
                continue;
            }
            //> Handle for the reader thread.
            pthread_t tid;
            //> Thread settings.
            pthread_attr_t attr;
            //> Start with default settings.
            pthread_attr_init(&attr);
            //> Detached: nobody joins it; its resources free themselves when it ends.
            pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
            //> Start the reader thread, running client_thread with this session.
            if (pthread_create(&tid, &attr, client_thread, s) != 0) {
                //> Thread could not start.
                net_write_line(cfd, "ERR|Server error");
                //> Clean up the slot.
                session_close(s);
                log_event("thread creation failed for %s", addr);
            }
            //> Settings object no longer needed.
            pthread_attr_destroy(&attr);
        }
    }

    /* ---- graceful shutdown ---- */
    log_event("Server shutting down...");
    //> 1) Stop accepting new clients.
    close(lfd);                                    /* stop accepting */
    //> 2) Queue the shutdown notice for every logged-in user.
    int n = session_broadcast(RSP_SHUTDOWN "|" SHUTDOWN_TEXT);
    log_event("Shutdown notice sent to %d client(s)", n);
    //> 3) Writers send what is queued, then close their connections.
    session_shutdown_all();                        /* flush outboxes, wake readers */
    //> 4) Wait until every slot is free, but not forever.
    if (!session_wait_empty(SHUTDOWN_WAIT_SECS))
        log_event("Warning: %d connection(s) did not close in time", session_count());
    //> 5) Close the storage.
    db_close();
    log_event("Shutdown complete");
    //> Normal exit.
    return 0;
}
