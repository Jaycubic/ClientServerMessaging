#!/usr/bin/env python3
"""Web gateway for the messaging server (Python standard library only).

A browser cannot open raw TCP sockets, so this small bridge does it on the
browser's behalf: every logged-in browser tab gets its OWN TCP connection to the
C server and speaks the normal line protocol (docs/PROTOCOL.md). The C server
therefore stays the single authority for users, sessions, duplicate-login
rules, storage and shutdown - the gateway holds no state of its own.

    browser --HTTP/SSE--> gateway.py --TCP, one connection per user--> server

After login the gateway sends WATCH, so the server pushes PRESENCE lines and
the contact list updates the instant someone logs in or out (no polling).
Every raw protocol line in both directions is also forwarded to the browser
as a "wire" event, which the UI shows in its live protocol inspector.

usage: gateway.py [--http-port 8080] [--host 127.0.0.1]
                  [--server-host 127.0.0.1] [--server-port 5555]
                  [--spawn]   # also start ../build/server and show its log

    open http://127.0.0.1:8080        one user per tab
    open http://127.0.0.1:8080/demo   three users side by side (for a live demo)
"""
import argparse
import collections
import json
import os
import queue
import secrets
import socket
import subprocess
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlparse, parse_qs

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
CFG = {}
SESSIONS = {}
SESS_LOCK = threading.Lock()


def valid_users():
    try:
        with open(os.path.join(ROOT, CFG["users"]), encoding="utf-8") as f:
            return [l.strip() for l in f if l.strip() and not l.startswith("#")]
    except OSError:
        return []


class Hub:
    """Fan-out of server-console lines to any number of SSE listeners."""
    def __init__(self):
        self.lines = collections.deque(maxlen=300)
        self.subs = set()
        self.lock = threading.Lock()

    def push(self, line):
        with self.lock:
            self.lines.append(line)
            for q in list(self.subs):
                q.put(line)

    def subscribe(self):
        q = queue.Queue()
        with self.lock:
            self.subs.add(q)
            backlog = list(self.lines)
        return q, backlog

    def unsubscribe(self, q):
        with self.lock:
            self.subs.discard(q)


MONITOR = Hub()


class Session:
    """One browser login = one TCP connection to the C server."""

    def __init__(self, user, sock, rfile):
        self.user, self.sock, self.rfile = user, sock, rfile
        self.id = secrets.token_urlsafe(16)
        self.events = []                       # replayable event log
        self.cond = threading.Condition()
        self.pending = collections.deque()     # kinds of commands awaiting a reply
        self.hist = []
        self.wlock = threading.Lock()
        self.closed = False

    def emit(self, **ev):
        with self.cond:
            ev["id"] = len(self.events)
            self.events.append(ev)
            self.cond.notify_all()

    def send_line(self, line, kind):
        if self.closed:
            raise OSError("closed")
        with self.wlock:
            self.pending.append(kind)
            self.sock.sendall(line.encode("utf-8") + b"\n")
        self.emit(type="wire", dir="out", line=line)

    def reader(self):
        """Translate protocol lines into UI events (runs in its own thread)."""
        try:
            for raw in self.rfile:
                line = raw.rstrip("\r\n")
                self.emit(type="wire", dir="in", line=line)
                kind, _, rest = line.partition("|")
                if kind == "MSG":
                    sender, _, text = rest.partition("|")
                    self.emit(type="msg", **{"from": sender, "text": text, "ts": int(time.time())})
                elif kind == "HIST":
                    f, t, ts, text = (rest.split("|", 3) + ["", "", "", ""])[:4]
                    self.hist.append({"from": f, "to": t, "ts": int(ts or 0), "text": text})
                elif kind == "UNREAD":
                    f, ts, text = (rest.split("|", 2) + ["", "", ""])[:3]
                    self.emit(type="unread", **{"from": f, "ts": int(ts or 0), "text": text})
                elif kind == "SHUTDOWN":
                    self.emit(type="shutdown", text=rest)
                elif kind == "PRESENCE":           # unsolicited: no pending reply
                    who, _, state = rest.partition("|")
                    self.emit(type="presence", user=who, online=(state == "online"))
                elif kind == "USERLIST":
                    self.pending_pop()
                    self.emit(type="users", online=[u for u in rest.split(",") if u])
                elif kind == "STATS":
                    self.pending_pop()
                    stats = {}
                    for kv in rest.split(";"):
                        k, _, v = kv.partition("=")
                        if k:
                            stats[k] = int(v) if v.lstrip("-").isdigit() else v
                    self.emit(type="stats", stats=stats)
                elif kind in ("OK", "ERR"):
                    k = self.pending_pop()
                    if k == "hist" and kind == "OK":
                        self.emit(type="history", messages=self.hist)
                        self.hist = []
                    elif k == "watch":
                        pass                       # internal; nothing for the UI
                    else:
                        self.hist = []
                        self.emit(type="ok" if kind == "OK" else "err", cmd=k, text=rest)
        except (OSError, ValueError):
            pass
        finally:
            self.closed = True
            self.emit(type="closed")
            with SESS_LOCK:
                SESSIONS.pop(self.id, None)

    def pending_pop(self):
        with self.wlock:
            return self.pending.popleft() if self.pending else "?"

    def close(self):
        self.closed = True
        try:
            self.sock.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        self.sock.close()


def login(user):
    """Returns (session, None) or (None, error text)."""
    try:
        s = socket.create_connection((CFG["server_host"], CFG["server_port"]), timeout=5)
    except OSError as e:
        return None, "Cannot reach the messaging server (%s)" % e.strerror
    s.settimeout(None)
    rfile = s.makefile("r", encoding="utf-8", errors="replace", newline="\n")
    s.sendall(("CONNECT|%s\n" % user).encode())
    first = rfile.readline().rstrip("\r\n")
    if not first.startswith("OK|"):
        s.close()
        return None, first.partition("|")[2] or "Login failed"
    sess = Session(user, s, rfile)
    sess.emit(type="wire", dir="out", line="CONNECT|%s" % user)
    sess.emit(type="wire", dir="in", line=first)
    sess.emit(type="welcome", text=first.partition("|")[2])
    threading.Thread(target=sess.reader, daemon=True).start()
    try:
        sess.send_line("WATCH", "watch")       # live PRESENCE pushes
        sess.send_line("USERS", "users")       # initial online list
    except OSError:
        pass
    with SESS_LOCK:
        SESSIONS[sess.id] = sess
    return sess, None


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    server_version = "RelayGateway/2.0"

    def log_message(self, *a):
        pass

    # ---- helpers
    def _json(self, obj, code=200):
        body = json.dumps(obj).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    def _body(self):
        n = int(self.headers.get("Content-Length") or 0)
        if n > 8192:
            return {}
        try:
            return json.loads(self.rfile.read(n) or b"{}")
        except ValueError:
            return {}

    def _sse_headers(self):
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Cache-Control", "no-store")
        self.send_header("Connection", "close")
        self.end_headers()
        self.close_connection = True

    # ---- GET
    def do_GET(self):
        u = urlparse(self.path)
        qs = parse_qs(u.query)
        if u.path in ("/", "/index.html", "/demo"):
            page = "demo.html" if u.path == "/demo" else "index.html"
            with open(os.path.join(HERE, page), "rb") as f:
                body = f.read()
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        elif u.path == "/api/config":
            self._json({"users": valid_users(), "spawned": CFG["spawn"]})
        elif u.path == "/api/events":
            self.events(qs.get("sid", [""])[0], int(qs.get("last", ["-1"])[0]))
        elif u.path == "/api/monitor":
            self.monitor()
        else:
            self.send_error(404)

    def events(self, sid, last):
        with SESS_LOCK:
            sess = SESSIONS.get(sid)
        if not sess:
            return self.send_error(404)
        self._sse_headers()
        idx = last + 1
        try:
            while True:
                with sess.cond:
                    while idx >= len(sess.events):
                        if not sess.cond.wait(15):
                            break
                    batch = sess.events[idx:]
                if not batch:
                    self.wfile.write(b": keepalive\n\n")
                    self.wfile.flush()
                    continue
                for ev in batch:
                    self.wfile.write(("id: %d\ndata: %s\n\n" % (ev["id"], json.dumps(ev))).encode())
                    idx = ev["id"] + 1
                    if ev["type"] == "closed":
                        self.wfile.flush()
                        return
                self.wfile.flush()
        except OSError:
            pass

    def monitor(self):
        q, backlog = MONITOR.subscribe()
        self._sse_headers()
        try:
            for l in backlog:
                self.wfile.write(("data: %s\n\n" % json.dumps(l)).encode())
            self.wfile.flush()
            while True:
                try:
                    l = q.get(timeout=15)
                    self.wfile.write(("data: %s\n\n" % json.dumps(l)).encode())
                except queue.Empty:
                    self.wfile.write(b": keepalive\n\n")
                self.wfile.flush()
        except OSError:
            pass
        finally:
            MONITOR.unsubscribe(q)

    # ---- POST
    def do_POST(self):
        path = urlparse(self.path).path
        d = self._body()
        if path == "/api/login":
            sess, err = login(str(d.get("user", "")))
            if err:
                return self._json({"error": err}, 400)
            return self._json({"sid": sess.id, "user": sess.user})
        with SESS_LOCK:
            sess = SESSIONS.get(str(d.get("sid", "")))
        if not sess:
            return self._json({"error": "session expired"}, 410)
        clean = lambda s: " ".join(str(s).split())[:1024]
        try:
            if path == "/api/send":
                sess.send_line("SEND|%s|%s" % (clean(d.get("to", "")).replace("|", ""), clean(d.get("text", ""))), "send")
            elif path == "/api/history":
                sess.send_line("GETMSGS|%s" % clean(d.get("with", "")).replace("|", ""), "hist")
            elif path == "/api/delete":
                sess.send_line("DELMSGS|%s" % clean(d.get("with", "")).replace("|", ""), "del")
            elif path == "/api/users":
                sess.send_line("USERS", "users")
            elif path == "/api/stats":
                sess.send_line("STATS", "stats")
            elif path == "/api/logout":
                try:
                    sess.send_line("QUIT", "quit")
                    time.sleep(0.1)
                except OSError:
                    pass
                sess.close()
            else:
                return self.send_error(404)
        except OSError:
            return self._json({"error": "connection closed"}, 410)
        self._json({"ok": True})


def pump_server_log(proc):
    for raw in proc.stdout:
        line = raw.rstrip("\n")
        print(line, flush=True)
        MONITOR.push(line)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--http-port", type=int, default=8080)
    ap.add_argument("--host", default="127.0.0.1", help="interface for the web UI (0.0.0.0 = all)")
    ap.add_argument("--server-host", default="127.0.0.1")
    ap.add_argument("--server-port", type=int, default=5555)
    ap.add_argument("--users", default="users.txt")
    ap.add_argument("--spawn", action="store_true", help="start build/server and show its console in the UI")
    ap.add_argument("--data", default="messages.db")
    a = ap.parse_args()
    CFG.update(server_host=a.server_host, server_port=a.server_port, users=a.users, spawn=a.spawn)

    proc = None
    if a.spawn:
        exe = os.path.join(ROOT, "build", "server")
        if not os.path.exists(exe):
            sys.exit("build first: make")
        proc = subprocess.Popen([exe, "-p", str(a.server_port), "-u", os.path.join(ROOT, a.users),
                                 "-d", os.path.join(ROOT, a.data)], stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, text=True, cwd=ROOT)
        threading.Thread(target=pump_server_log, args=(proc,), daemon=True).start()
        time.sleep(0.5)

    httpd = ThreadingHTTPServer((a.host, a.http_port), Handler)
    httpd.daemon_threads = True
    print("Web UI on http://%s:%d  (messaging server %s:%d)" % (a.host, a.http_port, a.server_host, a.server_port), flush=True)
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        if proc:
            proc.send_signal(2)         # SIGINT: server notifies clients and exits cleanly
            try:
                proc.wait(8)
            except subprocess.TimeoutExpired:
                proc.kill()


if __name__ == "__main__":
    main()
