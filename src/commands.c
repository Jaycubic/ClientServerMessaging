/* commands.c - execute one protocol line from a logged-in client.
 *
 * Commands are looked up in a dispatch table instead of an if/else chain:
 * adding a command means writing one handler and one table row, and the
 * table doubles as the list of what the server understands.
 */
//TAKES A TEXT COMMAND FROM CLIENT READER AND DECIDES WHICH FUNCTION WILL HANDLE IT
#define _GNU_SOURCE
#include "commands.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "db.h"
#include "log.h"
#include "stats.h"
#include "users.h"

//> Ask the compiler to check the format arguments like printf.
static void reply(session_t *s, const char *kind, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

//> Send "KIND|formatted text" to the client.
static void reply(session_t *s, const char *kind, const char *fmt, ...)
{
    char body[MAX_LINE];
    char line[MAX_LINE + 16];
    //> Variable argument list.
    va_list ap;
    va_start(ap, fmt);
    //> Format the body without overflowing.
    vsnprintf(body, sizeof body, fmt, ap);
    va_end(ap);
    snprintf(line, sizeof line, "%s|%s", kind, body);
    //> Queue it in the client's outbox.
    session_send(s, line);
}

/* Validate a target username argument. Returns 1 if usable, else replies. */
//> Check a target user name given in a command.
static int check_user_arg(session_t *s, const char *user, const char *usage)
{
    //> Missing.
    if (!user || *user == '\0') {
        reply(s, RSP_ERR, "Usage: %s", usage);
        return 0;
    }
    //> Illegal characters or not in users.txt.
    if (!users_name_wellformed(user) || !users_is_valid(user)) {
        reply(s, RSP_ERR, "Invalid user '%.*s'", MAX_USERNAME, user);
        return 0;
    }
    return 1;
}

/* SEND|<to>|<text> */
//> SEND: deliver or store a message.
static int do_send(session_t *s, char *args)  //CHECKS USERS EXITS, MESSEG NOT EMPTY, LOCKS DELIVERY LOCK, SAVES IN OUTBOX THE UNLOCKS
{
    //> Find the separator between recipient and text.
    char *sep = args ? strchr(args, '|') : NULL;
    if (!sep) {
        reply(s, RSP_ERR, "Usage: sendmessage <user> <message>");
        return CMD_CONTINUE;
    }
    //> Split in place.
    *sep = '\0';
    const char *to = args;
    const char *text = sep + 1;

    //> Recipient must be valid.
    if (!check_user_arg(s, to, "sendmessage <user> <message>"))
        return CMD_CONTINUE;
    //> No messages to yourself.
    if (strcmp(to, s->name) == 0) {
        reply(s, RSP_ERR, "You cannot send a message to yourself");
        return CMD_CONTINUE;
    }
    //> No empty messages.
    if (*text == '\0') {
        reply(s, RSP_ERR, "Message is empty");
        return CMD_CONTINUE;
    }
    //> Respect the length limit.
    if (strlen(text) > MAX_TEXT) {
        reply(s, RSP_ERR, "Message too long (max %d characters)", MAX_TEXT);
        return CMD_CONTINUE;
    }

    char push[MAX_LINE];
    //> Build the line the recipient will see.
    snprintf(push, sizeof push, "%s|%s|%s", RSP_MSG, s->name, text);

    /* Online-check + store is atomic w.r.t. login + fetch-unread. Queueing
     * the push is O(1), so this critical section never waits on the network. */
    //> Online check and save must not overlap with a login.
    session_delivery_lock();
    //> Try to queue it for the recipient; 0 means they are online.
    int delivered = (session_send_user(to, push) == 0);
    //> Save it with the delivered flag.
    int rc = db_save(s->name, to, text, delivered);
    //> Release.
    session_delivery_unlock();

    //> Saving failed.
    if (rc != 0) {
        reply(s, RSP_ERR, "Storage failure, message not saved");
        return CMD_CONTINUE;
    }
    //> Count it.
    stats_message(delivered);
    if (delivered)
        //> Tell the sender what happened.
        reply(s, RSP_OK, "Delivered to %s", to);
    else
        reply(s, RSP_OK, "%s is offline, message stored", to);
    log_event("%s -> %s: message (%s)", s->name, to, delivered ? "delivered" : "queued");
    return CMD_CONTINUE;
}

/* GETMSGS|<user> */
//> GETMSGS: show the history with a user.
static int do_getmessages(session_t *s, char *user)
{
    if (!check_user_arg(s, user, "getmessages <user>"))
        return CMD_CONTINUE;
    db_msg_t *msgs;
    int n;
    //> Load messages in both directions.
    if (db_history(s->name, user, &msgs, &n) != 0) {
        reply(s, RSP_ERR, "Storage failure");
        return CMD_CONTINUE;
    }
    //> Send each as a HIST line.
    for (int i = 0; i < n; i++) {
        char line[MAX_LINE];
        snprintf(line, sizeof line, "%s|%s|%s|%ld|%s", RSP_HIST,
                 msgs[i].from, msgs[i].to, (long)msgs[i].ts, msgs[i].text);
        session_send(s, line);
    }
    //> Free the list.
    db_free(msgs);
    //> Finish with the count.
    reply(s, RSP_OK, "%d message(s) with %s", n, user);
    return CMD_CONTINUE;
}

/* DELMSGS|<user> */
//> DELMSGS: delete the history with a user.
static int do_deletemessages(session_t *s, char *user)
{
    if (!check_user_arg(s, user, "deletemessages <user>"))
        return CMD_CONTINUE;
    //> Returns how many were removed.
    int n = db_delete(s->name, user);
    if (n < 0) {
        reply(s, RSP_ERR, "Storage failure");
        return CMD_CONTINUE;
    }
    reply(s, RSP_OK, "Deleted %d message(s) with %s", n, user);
    log_event("%s deleted history with %s (%d)", s->name, user, n);
    return CMD_CONTINUE;
}

/* USERS */
//> USERS: send the online list.
static int do_users(session_t *s, char *args)
{
    //> No arguments used.
    (void)args;
    char list[MAX_LINE - 16];
    session_list(list, sizeof list);
    reply(s, RSP_USERLIST, "%s", list);
    return CMD_CONTINUE;
}

/* WATCH - opt in to PRESENCE pushes (used by the web gateway). */
//> WATCH: subscribe to presence notices.
static int do_watch(session_t *s, char *args)  //ENABLE ONLINE/OFFLINE ALERTS
{
    (void)args;
    session_set_watch(s, 1);
    reply(s, RSP_OK, "Watching presence");
    return CMD_CONTINUE;
}

/* STATS - live server counters. */
//> STATS: send counters.
static int do_stats(session_t *s, char *args)
{
    (void)args;
    char list[MAX_LINE - 16], body[512];
    stats_format(body, sizeof body, session_list(list, sizeof list));
    reply(s, RSP_STATS, "%s", body);
    return CMD_CONTINUE;
}

/* QUIT */
//> QUIT: say goodbye.
static int do_quit(session_t *s, char *args)
{
    (void)args;
    reply(s, RSP_OK, "Goodbye");
    //> Tell the caller to close.
    return CMD_CLOSE;
}

/* CONNECT after login */
//> CONNECT after login is refused.
static int do_reconnect(session_t *s, char *args)
{
    (void)args;
    reply(s, RSP_ERR, "Already connected as %s", s->name);
    return CMD_CONTINUE;
}

//> Type: pointer to a command handler function.
typedef int (*handler_fn)(session_t *s, char *args);

static const struct {
    const char *name;
    handler_fn  fn;
//> Dispatch table: command word -> function. Add a command by adding a row.
} COMMANDS[] = {
    { CMD_SEND,    do_send },
    { CMD_GETMSGS, do_getmessages },
    { CMD_DELMSGS, do_deletemessages },
    { CMD_USERS,   do_users },
    { CMD_WATCH,   do_watch },
    { CMD_STATS,   do_stats },
    { CMD_QUIT,    do_quit },
    { CMD_CONNECT, do_reconnect },
};

//> Run one command line.
int cmd_handle(session_t *s, const char *line) //SPLITS USING | AND LOOKS UP THE COMMANDS
{
    //> Private copy we may cut.
    char buf[MAX_LINE + 1];
    snprintf(buf, sizeof buf, "%s", line);

    //> Find the first separator.
    char *args = strchr(buf, '|');
    if (args)
        //> Split: buf = command, args = the rest.
        *args++ = '\0';

    //> Search the table.
    for (size_t i = 0; i < sizeof COMMANDS / sizeof COMMANDS[0]; i++)
        //> Match ignoring letter case.
        if (strcasecmp(buf, COMMANDS[i].name) == 0)
            //> Call the handler.
            return COMMANDS[i].fn(s, args);

    //> Nothing matched.
    reply(s, RSP_ERR, "Unknown command");
    return CMD_CONTINUE;
}
