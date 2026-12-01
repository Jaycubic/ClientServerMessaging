# Multi-User Client-Server Messaging Application

OS group project (C, Linux): a multi-threaded messaging server, a CLI client and a
browser UI. It demonstrates processes, threads, mutexes and condition variables
(a bounded-buffer producer-consumer per connection), lock-free atomics, socket IPC,
`poll()` I/O multiplexing, SQLite persistent storage and signal handling.

```
CLI clients ──TCP──┐
                   ├──> server: main thread (poll/accept)
browser ─SSE─ gateway.py ──TCP──┘   + per connection: reader thread ─> outbox ─> writer thread
                                    + session table · commands · stats · SQLite (messages.db)
```

| Member | Part |
|---|---|
| Jofrey | Server core & concurrency (`server.c`, `net.c`, `session.c`, `client_handler.c`) |
| Ibrahim | Storage & message logic (`db.h`, `db_sqlite.c`, `users.c`, `commands.c`, `stats.c`) |
| Krishang | Client, protocol, web UI & tests (`client/`, `web/`, `docs/PROTOCOL.md`, `tests/`) |

## Quick start

```bash
make                          # builds build/server and build/client (gcc, make only)
./build/server -p 5555        # terminal 1
./build/client                # terminals 2..n
> connect 127.0.0.1 alice
> sendmessage bob hello
> getmessages bob
> deletemessages bob
> getuserlist
> stats
> shutdown
```

Valid users are listed in `users.txt`. Stop the server with Ctrl+C (all clients are
told "Server shutting down..." and exit cleanly).

## Web UI (optional, "Relay")

```bash
python3 web/gateway.py --spawn          # starts the C server + the web UI
# http://127.0.0.1:8080        one user per tab
# http://127.0.0.1:8080/demo   three users side by side + the server console
```

Each tab chats live through the C server. Under every message you see whether it
was delivered live or stored in SQLite for an offline user. The System panel shows
live server stats and every raw protocol line on your connection. The gateway
needs only Python 3 (no packages) and uses the same TCP protocol as the CLI.

### Using it on the LAN

Our team server is `192.168.8.10`. Start the gateway on all interfaces and pick a
free port (8080 is taken there):

```bash
python3 web/gateway.py --spawn --host 0.0.0.0 --http-port 8090
# http://192.168.8.10:8090        single user
# http://192.168.8.10:8090/demo   three-user demo
```

The CLI works over the LAN too: `connect 192.168.8.10 <user>` (server port 5555).
Run it detached with `setsid nohup python3 web/gateway.py ... > relay.log &` and
stop it with `pkill -INT -f "[g]ateway.py --spawn"`, which lets the server tell
connected clients it is shutting down.

**Security:** the gateway has no login. Anyone who can reach the port can sign in as
any user listed in `users.txt`, so use `--host 0.0.0.0` only on a trusted network.
Without `--host` it listens on 127.0.0.1 only.

## Tests

```bash
make test     # C unit checks + end-to-end tests (CLI) + web gateway tests (real server and real clients)
make tsan     # everything under ThreadSanitizer
make asan     # everything under AddressSanitizer + UBSan
```

## Documentation

| Document | Contents |
|---|---|
| [docs/Design_Document.docx](docs/Design_Document.docx) ([.md](docs/Design_Document.md)) | The submitted design document: architecture diagrams, protocol, concurrency design, storage, testing strategy |
| [docs/Complete_Documentation.docx](docs/Complete_Documentation.docx) ([.md](docs/DOCUMENTATION.md)) | User guide, file-by-file and function-by-function walkthrough, decision log, viva question bank |
| [docs/PROTOCOL.md](docs/PROTOCOL.md) | Wire protocol specification |

Regenerate the Word files and diagrams (needs `pip install python-docx matplotlib`):

```bash
python3 scripts/make_diagrams.py
python3 scripts/md2docx.py docs/Design_Document.md docs/Design_Document.docx \
    --title-page "Multi-User Client-Server Messaging Application|Design Document|Operating Systems Group Project (CSIT203)|Jofrey  -  Ibrahim  -  Krishang"
python3 scripts/md2docx.py docs/DOCUMENTATION.md docs/Complete_Documentation.docx \
    --title-page "Complete Documentation|Multi-User Client-Server Messaging Application|User guide, code walkthrough, decision log and viva preparation|Jofrey  -  Ibrahim  -  Krishang"
```

## Shared team account

`scripts/setup_csit203_user.sh` (run once as root) creates an unprivileged account
with the toolchain, this repo cloned, built and tested:

```bash
sudo CSIT203_PASSWORD='<password>' bash scripts/setup_csit203_user.sh
```

The password is intentionally not stored in the repository. The account has no
sudo rights, cannot install packages, has a private home directory and cannot use
SSH port-forwarding.

## Layout

```
src/        server sources            client/   client sources
tests/      unit + end-to-end tests   docs/     documents and diagrams
scripts/    account setup, diagrams, md -> docx      users.txt   valid users
```
