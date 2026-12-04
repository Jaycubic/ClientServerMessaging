/* protocol.h - shared constants and wire-format definitions.
 *
 * The wire protocol is line based: every message is one UTF-8/ASCII line
 * terminated by '\n' ('\r' is tolerated and stripped). Fields are separated by
 * '|'. The LAST field of a message may itself contain '|'.
 * See docs/PROTOCOL.md for the full specification.
 */
//> Include guard: if PROTOCOL_H is not defined yet, keep reading.
#ifndef PROTOCOL_H
//> Define it, so a second include of this file is skipped.
#define PROTOCOL_H

//> Port used when none is given.
#define DEFAULT_PORT   5555
//> Longest user name.
#define MAX_USERNAME   32      /* characters, excluding NUL */
//> Longest protocol line, not counting the newline.
#define MAX_LINE       2048    /* max bytes in one protocol line, excluding '\n' */
//> Longest chat message text.
#define MAX_TEXT       1024    /* max bytes in one chat message body */
//> Size of the server's table of connections.
#define MAX_CLIENTS    64      /* connection slots (>= 5 required by the brief) */

/* Client -> server */
//> Log in. Must be the first line a client sends.
#define CMD_CONNECT    "CONNECT"   /* CONNECT|<user>              */
//> Send a chat message to a user.
#define CMD_SEND       "SEND"      /* SEND|<to>|<text>            */
//> Ask for the history with a user.
#define CMD_GETMSGS    "GETMSGS"   /* GETMSGS|<user>              */
//> Delete the history with a user.
#define CMD_DELMSGS    "DELMSGS"   /* DELMSGS|<user>              */
//> Ask who is online.
#define CMD_USERS      "USERS"     /* USERS                       */
//> Leave politely.
#define CMD_QUIT       "QUIT"      /* QUIT                        */
//> Ask to be told when users go online or offline (web gateway).
#define CMD_WATCH      "WATCH"     /* WATCH  (opt in to PRESENCE pushes) */
//> Ask for server counters.
#define CMD_STATS      "STATS"     /* STATS                       */

/* Server -> client */
//> Success reply.
#define RSP_OK         "OK"        /* OK|<info>                   */
//> Failure reply with a reason.
#define RSP_ERR        "ERR"       /* ERR|<reason>                */
//> A live message pushed to an online user.
#define RSP_MSG        "MSG"       /* MSG|<from>|<text>           (live)   */
//> A stored message shown at login.
#define RSP_UNREAD     "UNREAD"    /* UNREAD|<from>|<ts>|<text>   (login)  */
//> One line of chat history.
#define RSP_HIST       "HIST"      /* HIST|<from>|<to>|<ts>|<text>         */
//> The online user list.
#define RSP_USERLIST   "USERLIST"  /* USERLIST|<u1>,<u2>,...               */
//> The server is stopping.
#define RSP_SHUTDOWN   "SHUTDOWN"  /* SHUTDOWN|<text>                      */
//> Someone went online or offline.
#define RSP_PRESENCE   "PRESENCE"  /* PRESENCE|<user>|online|offline (after WATCH) */
//> Reply carrying the counters.
#define RSP_STATS      "STATS"     /* STATS|uptime=..;online=..;...         */

//> Text sent with the shutdown notice.
#define SHUTDOWN_TEXT  "Server shutting down..."

//> End of the include guard.
#endif
