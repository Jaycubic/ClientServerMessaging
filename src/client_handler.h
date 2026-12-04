/* client_handler.h - per-connection thread: login, then command loop. */
//> Include guard start.
#ifndef CLIENT_HANDLER_H
//> Include guard.
#define CLIENT_HANDLER_H

/* Thread entry point. `arg` is the session_t* opened for this connection.
 * The thread closes the session before returning. */
//> The function each reader thread runs.
void *client_thread(void *arg);

#endif
