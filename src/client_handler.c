#define _GNU_SOURCE
#include "client_handler.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "commands.h"
#include "db.h"
#include "log.h"
#include "net.h"
#include "session.h"
#include "users.h"

/* Expect "CONNECT|<user>". On success the session is logged in, the welcome
 * and any unread messages have been sent. Returns 0 on success, -1 on failure
 * (an ERR line has been sent; the caller closes the connection). */
//> Log a client in using its first line. 0 = success, -1 = refused.
static int do_login(session_t *s, const char *line)
{
    //> Private copy that we may modify.
    char buf[MAX_LINE + 1];
    //> Copy the line safely.
    snprintf(buf, sizeof buf, "%s", line);

    //> Find the separator before the user name.
    char *name = strchr(buf, '|');
    //> No separator: wrong format.
    if (!name) {
        session_send(s, "ERR|Expected CONNECT|<user>");
        return -1;
    }
    //> Cut the string there: buf = command, name = user.
    *name++ = '\0';
    //> The first command must be CONNECT (any letter case).
    if (strcasecmp(buf, CMD_CONNECT) != 0) {
        session_send(s, "ERR|Not connected: send CONNECT|<user> first");
        return -1;
    }
    //> The name must have legal characters AND be in users.txt.
    if (!users_name_wellformed(name) || !users_is_valid(name)) {
        session_send(s, "ERR|Invalid username");
        log_event("rejected login from %s: invalid user", s->addr);
        return -1;
    }

    /* Login + unread fetch must not interleave with a concurrent SEND. */
    //> Take the delivery lock so no SEND can slip in during login.
    session_delivery_lock();
    //> Atomically claim the name; fails if that user is already online.
    if (session_login(s, name) != 0) {
        //> Always release the lock before returning.
        session_delivery_unlock();
        session_send(s, "ERR|User already connected");
        log_event("rejected login from %s: '%s' already connected", s->addr, name);
        return -1;
    }

    //> Will point to the waiting messages.
    db_msg_t *unread = NULL;
    //> How many there are.
    int n = 0;
    //> Fetch undelivered messages and mark them delivered.
    if (db_take_unread(name, &unread, &n) != 0)
        n = 0;

    char out[MAX_LINE];
    //> Welcome line with the unread count.
    snprintf(out, sizeof out, "OK|Welcome %s (%d unread)", name, n);
    //> Queue it for this client.
    session_send(s, out);
    //> Queue each stored message in order.
    for (int i = 0; i < n; i++) {
        snprintf(out, sizeof out, "%s|%s|%ld|%s", RSP_UNREAD,
                 unread[i].from, (long)unread[i].ts, unread[i].text);
        session_send(s, out);
    }
    //> Login is complete: let sends continue.
    session_delivery_unlock();
    //> Free the message list.
    db_free(unread);

    log_event("user %s connected from %s", name, s->addr);
    return 0;
}

//> Reader thread: one per connected client.
void *client_thread(void *arg)
{
    //> The argument is this client's session.
    session_t *s = arg;
    //> Its line reader.
    line_reader_t lr;
    //> One received line.
    char line[MAX_LINE + 1];
    //> Not logged in yet.
    int logged_in = 0;

    //> Attach the reader to the client's socket.
    lr_init(&lr, s->fd);
    //> Read lines until the connection ends.
    for (;;) {
        //> Get one complete line.
        int r = lr_read(&lr, line, sizeof line);
        //> Over the limit: tell the client and disconnect.
        if (r == LR_TOO_LONG) {
            session_send(s, "ERR|Line too long");
            break;
        }
        //> Connection closed or failed.
        if (r != LR_LINE)          /* EOF or error: peer gone / server shutdown */
            break;

        //> The first line must be the login.
        if (!logged_in) {
            //> Login refused: disconnect.
            if (do_login(s, line) != 0)
                break;
            logged_in = 1;
            continue;
        }
        //> Run the command; CMD_CLOSE means the client sent QUIT.
        if (cmd_handle(s, line) == CMD_CLOSE)
            break;
    }

    //> Only logged-in users are announced as disconnected.
    if (logged_in)
        log_event("user %s disconnected", s->name);
    //> Flush the outbox, close the socket, free the slot.
    session_close(s);
    //> The thread ends.
    return NULL;
}
