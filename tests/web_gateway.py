#!/usr/bin/env python3
"""Tests for web/gateway.py: starts a real server + gateway, drives it over HTTP/SSE."""
import json
import os
import signal
import subprocess
import sys
import tempfile
import time
import unittest
import urllib.error
import urllib.request as ur

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def free_port():
    import socket
    s = socket.socket(); s.bind(("127.0.0.1", 0)); p = s.getsockname()[1]; s.close(); return p


class GatewayTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.http = free_port()
        cls.proc = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "web", "gateway.py"), "--spawn",
             "--http-port", str(cls.http), "--server-port", str(free_port()),
             "--data", os.path.join(cls.tmp.name, "w.db")],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, cwd=ROOT)
        cls.H = "http://127.0.0.1:%d" % cls.http
        for _ in range(50):
            try:
                ur.urlopen(cls.H + "/api/config", timeout=1); break
            except OSError:
                time.sleep(0.1)

    @classmethod
    def tearDownClass(cls):
        cls.proc.send_signal(signal.SIGINT)
        try: cls.proc.wait(10)
        except subprocess.TimeoutExpired: cls.proc.kill()
        cls.proc.stdout.close(); cls.tmp.cleanup()

    def post(self, path, d):
        r = ur.Request(self.H + path, json.dumps(d).encode(), {"Content-Type": "application/json"})
        try:
            with ur.urlopen(r, timeout=5) as f: return f.status, json.load(f)
        except urllib.error.HTTPError as e:
            return e.code, json.load(e)

    def login(self, u):
        c, j = self.post("/api/login", {"user": u}); self.assertEqual(c, 200, j); return j["sid"]

    def events(self, sid, want, timeout=4, nth=1):
        """Read the SSE stream until an event of type `want` appears."""
        seen = []
        r = ur.urlopen(self.H + "/api/events?sid=" + sid, timeout=timeout)
        end = time.time() + timeout
        try:
            while time.time() < end:
                l = r.readline().decode().strip()
                if l.startswith("data: "):
                    ev = json.loads(l[6:]); seen.append(ev)
                    if ev["type"] == want and sum(e["type"] == want for e in seen) >= nth: return seen
        finally:
            r.close()
        self.fail("no %r event, saw %r" % (want, seen))

    def test_index_and_config(self):
        html = ur.urlopen(self.H + "/").read().decode()
        self.assertIn("Relay", html)
        cfg = json.load(ur.urlopen(self.H + "/api/config"))
        self.assertIn("alice", cfg["users"])

    def test_login_rules(self):
        c, j = self.post("/api/login", {"user": "zed"})
        self.assertEqual(c, 400); self.assertIn("Invalid user", j["error"])
        sid = self.login("carol")
        c, j = self.post("/api/login", {"user": "carol"})
        self.assertEqual(c, 400); self.assertIn("already connected", j["error"])
        self.post("/api/logout", {"sid": sid})
        time.sleep(0.3)
        self.post("/api/logout", {"sid": self.login("carol")})     # can log in again

    def test_live_message_history_delete_and_xss_text(self):
        a, b = self.login("dave"), self.login("eve")
        txt = "hi <script>x</script> | pipe"
        self.post("/api/send", {"sid": a, "to": "eve", "text": txt})
        ev = self.events(b, "msg")[-1]
        self.assertEqual((ev["from"], ev["text"]), ("dave", txt))
        self.post("/api/history", {"sid": b, "with": "dave"})
        h = self.events(b, "history")[-1]
        self.assertEqual([m["text"] for m in h["messages"]], [txt])
        self.post("/api/delete", {"sid": b, "with": "dave"})
        self.post("/api/history", {"sid": b, "with": "dave"})
        evs = self.events(b, "history", nth=2)
        self.assertEqual(evs[-1]["messages"], [])
        self.post("/api/logout", {"sid": a}); self.post("/api/logout", {"sid": b})

    def test_offline_then_unread_on_login_and_userlist(self):
        a = self.login("frank")
        self.post("/api/send", {"sid": a, "to": "grace", "text": "while you were out"})
        self.post("/api/users", {"sid": a})
        u = self.events(a, "users")[-1]
        self.assertIn("frank", u["online"]); self.assertNotIn("grace", u["online"])
        g = self.login("grace")
        evs = self.events(g, "unread")
        welcome = next(e for e in evs if e["type"] == "welcome")
        self.assertIn("(1 unread)", welcome["text"])
        self.assertEqual(evs[-1]["text"], "while you were out")
        self.post("/api/logout", {"sid": a}); self.post("/api/logout", {"sid": g})

    def test_presence_push_stats_and_wire_trace(self):
        a = self.login("ivan")
        self.events(a, "users")                     # WATCH + initial USERS done
        j = self.login("judy")
        p = self.events(a, "presence")[-1]
        self.assertEqual((p["user"], p["online"]), ("judy", True))
        self.post("/api/logout", {"sid": j})
        p = self.events(a, "presence", nth=2)[-1]
        self.assertEqual((p["user"], p["online"]), ("judy", False))

        self.post("/api/stats", {"sid": a})
        st = self.events(a, "stats")[-1]["stats"]
        for k in ("uptime", "online", "peak", "messages", "live", "stored"):
            self.assertIsInstance(st[k], int, k)
        self.assertGreaterEqual(st["online"], 1)

        evs = self.events(a, "stats")
        wire = [(e["dir"], e["line"]) for e in evs if e["type"] == "wire"]
        self.assertIn(("out", "CONNECT|ivan"), wire)
        self.assertIn(("out", "WATCH"), wire)
        self.assertIn(("in", "PRESENCE|judy|online"), wire)
        self.assertTrue(any(d == "in" and l.startswith("STATS|uptime=") for d, l in wire))
        self.post("/api/logout", {"sid": a})

    def test_demo_page(self):
        html = ur.urlopen(self.H + "/demo").read().decode()
        self.assertIn("embed=1", html)

    def test_invalid_recipient_error_and_bad_session(self):
        a = self.login("heidi")
        self.post("/api/send", {"sid": a, "to": "nobody", "text": "x"})
        e = self.events(a, "err")[-1]
        self.assertIn("Invalid user", e["text"])
        c, _ = self.post("/api/send", {"sid": "bogus", "to": "bob", "text": "x"})
        self.assertEqual(c, 410)
        self.post("/api/logout", {"sid": a})


if __name__ == "__main__":
    unittest.main(verbosity=2)
