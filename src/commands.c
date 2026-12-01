/* commands.c - execute one protocol line from a logged-in client.
 *
 * Commands are looked up in a dispatch table instead of an if/else chain:
 * adding a command means writing one handler and one table row, and the
 * table doubles as the list of what the server understands.
 */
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

static void reply(session_t *s, const char *kind, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

static void reply(session_t *s, const char *kind, const char *fmt, ...)
{
    char body[MAX_LINE];
    char line[MAX_LINE + 16];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(body, sizeof body, fmt, ap);
    va_end(ap);
    snprintf(line, sizeof line, "%s|%s", kind, body);
    session_send(s, line);
}

/* Validate a target username argument. Returns 1 if usable, else replies. */
static int check_user_arg(session_t *s, const char *user, const char *usage)
{
    if (!user || *user == '\0') {
        reply(s, RSP_ERR, "Usage: %s", usage);
        return 0;
    }
    if (!users_name_wellformed(user) || !users_is_valid(user)) {
        reply(s, RSP_ERR, "Invalid user '%.*s'", MAX_USERNAME, user);
        return 0;
    }
    return 1;
}

/* SEND|<to>|<text> */
static int do_send(session_t *s, char *args)
{
    char *sep = args ? strchr(args, '|') : NULL;
    if (!sep) {
        reply(s, RSP_ERR, "Usage: sendmessage <user> <message>");
        return CMD_CONTINUE;
    }
    *sep = '\0';
    const char *to = args;
    const char *text = sep + 1;

    if (!check_user_arg(s, to, "sendmessage <user> <message>"))
        return CMD_CONTINUE;
    if (strcmp(to, s->name) == 0) {
        reply(s, RSP_ERR, "You cannot send a message to yourself");
        return CMD_CONTINUE;
    }
    if (*text == '\0') {
        reply(s, RSP_ERR, "Message is empty");
        return CMD_CONTINUE;
    }
    if (strlen(text) > MAX_TEXT) {
        reply(s, RSP_ERR, "Message too long (max %d characters)", MAX_TEXT);
        return CMD_CONTINUE;
    }

    char push[MAX_LINE];
    snprintf(push, sizeof push, "%s|%s|%s", RSP_MSG, s->name, text);

    /* Online-check + store is atomic w.r.t. login + fetch-unread. Queueing
     * the push is O(1), so this critical section never waits on the network. */
    session_delivery_lock();
    int delivered = (session_send_user(to, push) == 0);
    int rc = db_save(s->name, to, text, delivered);
    session_delivery_unlock();

    if (rc != 0) {
        reply(s, RSP_ERR, "Storage failure, message not saved");
        return CMD_CONTINUE;
    }
    stats_message(delivered);
    if (delivered)
        reply(s, RSP_OK, "Delivered to %s", to);
    else
        reply(s, RSP_OK, "%s is offline, message stored", to);
    log_event("%s -> %s: message (%s)", s->name, to, delivered ? "delivered" : "queued");
    return CMD_CONTINUE;
}

/* GETMSGS|<user> */
static int do_getmessages(session_t *s, char *user)
{
    if (!check_user_arg(s, user, "getmessages <user>"))
        return CMD_CONTINUE;
    db_msg_t *msgs;
    int n;
    if (db_history(s->name, user, &msgs, &n) != 0) {
        reply(s, RSP_ERR, "Storage failure");
        return CMD_CONTINUE;
    }
    for (int i = 0; i < n; i++) {
        char line[MAX_LINE];
        snprintf(line, sizeof line, "%s|%s|%s|%ld|%s", RSP_HIST,
                 msgs[i].from, msgs[i].to, (long)msgs[i].ts, msgs[i].text);
        session_send(s, line);
    }
    db_free(msgs);
    reply(s, RSP_OK, "%d message(s) with %s", n, user);
    return CMD_CONTINUE;
}

/* DELMSGS|<user> */
static int do_deletemessages(session_t *s, char *user)
{
    if (!check_user_arg(s, user, "deletemessages <user>"))
        return CMD_CONTINUE;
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
static int do_users(session_t *s, char *args)
{
    (void)args;
    char list[MAX_LINE - 16];
    session_list(list, sizeof list);
    reply(s, RSP_USERLIST, "%s", list);
    return CMD_CONTINUE;
}

/* WATCH - opt in to PRESENCE pushes (used by the web gateway). */
static int do_watch(session_t *s, char *args)
{
    (void)args;
    session_set_watch(s, 1);
    reply(s, RSP_OK, "Watching presence");
    return CMD_CONTINUE;
}

/* STATS - live server counters. */
static int do_stats(session_t *s, char *args)
{
    (void)args;
    char list[MAX_LINE - 16], body[512];
    stats_format(body, sizeof body, session_list(list, sizeof list));
    reply(s, RSP_STATS, "%s", body);
    return CMD_CONTINUE;
}

/* QUIT */
static int do_quit(session_t *s, char *args)
{
    (void)args;
    reply(s, RSP_OK, "Goodbye");
    return CMD_CLOSE;
}

/* CONNECT after login */
static int do_reconnect(session_t *s, char *args)
{
    (void)args;
    reply(s, RSP_ERR, "Already connected as %s", s->name);
    return CMD_CONTINUE;
}

typedef int (*handler_fn)(session_t *s, char *args);

static const struct {
    const char *name;
    handler_fn  fn;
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

int cmd_handle(session_t *s, const char *line)
{
    char buf[MAX_LINE + 1];
    snprintf(buf, sizeof buf, "%s", line);

    char *args = strchr(buf, '|');
    if (args)
        *args++ = '\0';

    for (size_t i = 0; i < sizeof COMMANDS / sizeof COMMANDS[0]; i++)
        if (strcasecmp(buf, COMMANDS[i].name) == 0)
            return COMMANDS[i].fn(s, args);

    reply(s, RSP_ERR, "Unknown command");
    return CMD_CONTINUE;
}
