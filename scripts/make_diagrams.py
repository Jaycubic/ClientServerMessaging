#!/usr/bin/env python3
"""Generate the design-document figures into docs/images/ (needs matplotlib).

One visual system for every figure (Tailwind palette):
  slate   = neutral structure and text      indigo  = server / main thread
  emerald = per-connection threads, clients amber   = locks, critical sections
  rose    = shutdown / failure paths        sky     = storage
Rules: titles left-aligned with a one-line subtitle, text never sits on a line,
arrows are straight or orthogonal, every box is sized for its text.
"""
import os
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.patches import FancyBboxPatch, FancyArrowPatch, Rectangle

OUT = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "docs", "images")
os.makedirs(OUT, exist_ok=True)
plt.rcParams.update({"font.family": "DejaVu Sans", "font.size": 8})

INK, INK2, INK3, RULE, PAPER = "#0f172a", "#475569", "#94a3b8", "#cbd5e1", "#ffffff"
KIND = {  # fill, edge, title colour
    "neutral": ("#f8fafc", "#cbd5e1", INK),
    "server":  ("#eef2ff", "#818cf8", "#3730a3"),
    "thread":  ("#ecfdf5", "#34d399", "#065f46"),
    "lock":    ("#fffbeb", "#f59e0b", "#92400e"),
    "danger":  ("#fff1f2", "#fb7185", "#9f1239"),
    "store":   ("#f0f9ff", "#38bdf8", "#075985"),
    "white":   ("#ffffff", "#cbd5e1", INK),
    "ghost":   ("none", "#cbd5e1", INK2),
}
PT = 0.1389          # 1 pt in drawing units (1 unit = 0.1 inch)
FIG_SCALE = 0.66   # <1 makes all text relatively larger


def canvas(w, h, title, subtitle=None):
    fig = plt.figure(figsize=(w / 10 * FIG_SCALE, h / 10 * FIG_SCALE))
    ax = fig.add_axes([0, 0, 1, 1])
    ax.set_xlim(0, w)
    ax.set_ylim(0, h)
    ax.axis("off")
    ax.text(4, h - 4.2, title, fontsize=13, fontweight="bold", color=INK, va="top")
    if subtitle:
        ax.text(4, h - 8.2, subtitle, fontsize=8.5, color=INK2, va="top")
    return fig, ax


def save(fig, name):
    fig.savefig(os.path.join(OUT, name), dpi=int(200 / FIG_SCALE), facecolor=PAPER)
    plt.close(fig)
    print("wrote", name)


def box(ax, x, y, w, h, title=None, body=(), kind="neutral", fs=8, dashed=False, mono=False,
        align="center", radius=1.2, z=1):
    fill, edge, tcol = KIND[kind]
    ax.add_patch(FancyBboxPatch((x, y), w, h, boxstyle=f"round,pad=0,rounding_size={radius}",
                                fc=fill, ec=edge, lw=1.0, ls=(0, (3, 2)) if dashed else "-", zorder=z))
    lines = ([(title, True)] if title else []) + [(b, False) for b in body]
    if not lines:
        return
    lh = fs * PT * 1.55
    top = y + h / 2 + lh * (len(lines) - 1) / 2
    tx = x + w / 2 if align == "center" else x + 2
    for i, (t, bold) in enumerate(lines):
        ax.text(tx, top - i * lh, t, ha=align, va="center", zorder=z + 1,
                fontsize=fs + (0.5 if bold else 0), fontweight="bold" if bold else "normal",
                color=tcol if bold else INK2, family="DejaVu Sans Mono" if (mono and not bold) else None)


def group(ax, x, y, w, h, label, kind="neutral", fs=8.5):
    fill, edge, tcol = KIND[kind]
    ax.add_patch(FancyBboxPatch((x, y), w, h, boxstyle="round,pad=0,rounding_size=1.8",
                                fc=fill, ec=edge, lw=1.2, zorder=0))
    ax.text(x + 2, y + h - 2.2, label.upper(), fontsize=fs - 1, fontweight="bold", color=tcol,
            va="top", zorder=1)


def label(ax, x, y, text, color=INK2, fs=7.3, ha="center", va="center", bg=True, z=6, **kw):
    ax.text(x, y, text, ha=ha, va=va, fontsize=fs, color=color, zorder=z,
            bbox=dict(fc=PAPER, ec="none", pad=1.2) if bg else None, **kw)


def arrow(ax, pts, text=None, color=INK2, dashed=False, both=False, at=0.5, dy=1.6, fs=7.3, lw=1.1):
    """Polyline arrow through `pts` (orthogonal segments); label above segment `at`."""
    style = dict(color=color, lw=lw, ls=(0, (4, 2.5)) if dashed else "-", zorder=3)
    for (x1, y1), (x2, y2) in zip(pts[:-2], pts[1:-1]):
        ax.plot([x1, x2], [y1, y2], solid_capstyle="round", **style)
    ax.add_patch(FancyArrowPatch(pts[-2], pts[-1], arrowstyle="<|-|>" if both else "-|>",
                                 mutation_scale=9, shrinkA=0, shrinkB=0, **style))
    if text:
        seg = min(int(at * (len(pts) - 1)), len(pts) - 2)
        (x1, y1), (x2, y2) = pts[seg], pts[seg + 1]
        if y1 == y2:
            label(ax, (x1 + x2) / 2, y1 + dy, text, color=color, fs=fs, bg=False, va="bottom")
        else:
            label(ax, x1 + 1, (y1 + y2) / 2, text, color=color, fs=fs, ha="left", bg=True)


def legend(ax, x, y, items):
    for i, (kind, text) in enumerate(items):
        fill, edge, _ = KIND[kind]
        ax.add_patch(FancyBboxPatch((x, y - i * 3.2 - 1), 2.4, 2, boxstyle="round,pad=0,rounding_size=0.5",
                                    fc=fill, ec=edge, lw=1))
        ax.text(x + 3.6, y - i * 3.2, text, fontsize=7.3, color=INK2, va="center")


# ================================================================ architecture
def architecture():
    W, H = 178, 112
    fig, ax = canvas(W, H, "System architecture",
                     "One server process; every client talks to it over TCP. The server is the single authority for users, delivery and storage.")
    group(ax, 4, 8, 42, 92, "Clients", "thread")
    group(ax, 54, 8, 84, 92, "Server process  (build/server)", "server")
    group(ax, 146, 8, 28, 92, "Shared state", "neutral")

    box(ax, 58, 86, 76, 8, "main thread", ["poll(listen fd, signal wake-pipe, stdin) -> accept() -> session_open()"], "white", fs=7.2)

    clients = [("CLI client: alice", ["main + receiver thread"]), ("CLI client: bob", ["main + receiver thread"]), None]
    for i, base in enumerate([64, 42, 20]):
        if clients[i]:
            box(ax, 7, base + 2, 36, 16, clients[i][0], clients[i][1], "white", fs=7.3)
        else:
            box(ax, 7, base + 11, 36, 8, "Browser: Relay UI", ["HTTP + Server-Sent Events"], "white", fs=6.9)
            box(ax, 7, base + 1, 36, 8, "web/gateway.py", ["one TCP connection per user"], "neutral", fs=6.9)
            arrow(ax, [(25, base + 11), (25, base + 9)], both=True)
        box(ax, 58, base + 11, 30, 8, "reader thread", ["read line -> handle command"], "thread", fs=6.9)
        box(ax, 58, base + 1, 30, 8, "writer thread", ["drain outbox -> write()"], "thread", fs=6.9)
        box(ax, 100, base + 3, 22, 14, "outbox", ["bounded buffer", "256 lines"], "lock", fs=6.9)
        arrow(ax, [(43, base + 15), (58, base + 15)], "request" if i == 0 else None, color="#059669", fs=6.6, dy=0.8)
        arrow(ax, [(58, base + 5), (43, base + 5)], "reply / push" if i == 0 else None, color="#059669", fs=6.6, dy=0.8)
        arrow(ax, [(88, base + 15), (100, base + 15)], "enqueue" if i == 0 else None, color="#b45309", fs=6.6, dy=0.8)
        arrow(ax, [(100, base + 5), (88, base + 5)], "drain" if i == 0 else None, color="#b45309", fs=6.6, dy=0.8)
    ax.text(124, 75, "any reader may\nenqueue into any\noutbox (via the\nsession table)", fontsize=6.4, color=INK2, va="top", linespacing=1.4)

    mods = [("session table", ["64 slots", "table_lock"], "white", 76, 14),
            ("commands.c", ["dispatch table", "8 commands"], "white", 57, 14),
            ("stats.c", ["C11 atomics"], "white", 43, 10),
            ("db_sqlite.c", ["mutex + prepared", "statements"], "store", 24, 14)]
    for t, b, k, yy, hh in mods:
        box(ax, 149, yy, 22, hh, t, b, k, fs=6.8)
        arrow(ax, [(138, yy + hh / 2), (149, yy + hh / 2)], color=INK3)
    label(ax, 143.5, 84.6, "calls", color=INK3, fs=6.6, bg=False)
    box(ax, 149, 11, 10, 8, "messages.db", ["SQLite"], "store", fs=5.6, radius=0.8)
    box(ax, 161, 11, 10, 8, "users.txt", ["at start"], "neutral", fs=5.6, radius=0.8)
    arrow(ax, [(154, 24), (154, 19)], color="#0284c7")

    box(ax, 58, 11, 76, 6, None, (), "danger")
    ax.text(96, 14, "SIGINT / SIGTERM / 'shutdown' -> wake pipe -> broadcast SHUTDOWN, flush outboxes, exit",
            ha="center", va="center", fontsize=6.7, color="#9f1239")
    save(fig, "architecture.png")


# ============================================================ sequence diagrams
def sequence(name, title, subtitle, parts, msgs, step=6.0, width=None, kinds=None):
    n = len(parts)
    W = width or max(150, n * 34)
    rows = sum(1 for m in msgs if m[0] not in ("begin", "end"))
    bands = sum(1 for m in msgs if m[0] == "begin")
    H = 30 + rows * step + bands * step * 0.6
    fig, ax = canvas(W, H, title, subtitle)
    xs = [W * (i + 0.5) / n for i in range(n)]
    top = H - 16
    for i, (x, p) in enumerate(zip(xs, parts)):
        box(ax, x - 13, top - 6, 26, 6.5, p, (), (kinds or {}).get(i, "neutral"), fs=7.6)
    y = top - 6 - step * 0.9
    open_band = None
    for m in msgs:
        if m[0] == "begin":
            open_band = (y + step * 0.45, m[1], m[2] if len(m) > 2 else (0, n - 1))
            y -= step * 0.6                      # room for the band's label
            continue
        if m[0] == "end":
            y0, text, (a, b) = open_band
            y1 = y + step * 0.45
            ax.add_patch(Rectangle((xs[a] - 12, y1), xs[b] - xs[a] + 24, y0 - y1, fc="#fffbeb",
                                   ec="#f59e0b", lw=0.9, ls=(0, (3, 2)), zorder=0))
            ax.text(xs[a] - 11, y0 - 0.9, text, fontsize=6.8, color="#92400e", fontweight="bold", va="top", zorder=1)
            open_band = None
            continue
        if m[0] == "note":
            _, idx, text = m
            label(ax, xs[idx], y, text, color=INK2, fs=7, bg=True)
            ax.text(xs[idx], y, text, ha="center", va="center", fontsize=7, color=INK2, zorder=7,
                    bbox=dict(fc="#f8fafc", ec=RULE, boxstyle="round,pad=0.35"))
            y -= step
            continue
        a, b, text = m[:3]
        dashed = len(m) > 3 and m[3]
        col = m[4] if len(m) > 4 else INK
        if a == b:
            d = -4 if a == n - 1 else 4
            ax.plot([xs[a], xs[a] + d, xs[a] + d], [y + 1.2, y + 1.2, y - 1.2], color=col, lw=1, zorder=3)
            ax.add_patch(FancyArrowPatch((xs[a] + d, y - 1.2), (xs[a], y - 1.2), arrowstyle="-|>",
                                         mutation_scale=8, color=col, lw=1, shrinkA=0, shrinkB=0, zorder=3))
            ax.text(xs[a] + d + (-1.2 if d < 0 else 1.2), y, text, ha="right" if d < 0 else "left",
                    va="center", fontsize=7.2, color=INK2, zorder=4)
        else:
            ax.add_patch(FancyArrowPatch((xs[a], y), (xs[b], y), arrowstyle="-|>", mutation_scale=9,
                                         color=col, lw=1.1, ls=(0, (4, 2.5)) if dashed else "-",
                                         shrinkA=0, shrinkB=0.6, zorder=3))
            ax.text((xs[a] + xs[b]) / 2, y + 0.9, text, ha="center", va="bottom", fontsize=7.2,
                    color=INK if not dashed else INK2, zorder=4, family="DejaVu Sans Mono" if "|" in text else None,
                    bbox=dict(fc=PAPER, ec="none", pad=0.8, alpha=0.9))
        y -= step
    for x in xs:
        ax.plot([x, x], [y + step * 0.4, top - 6], color=RULE, lw=1, zorder=0)
    ax.text(W - 4, 2.5, "solid = call / request     dashed = reply / push", ha="right", fontsize=6.6, color=INK3)
    save(fig, name)


def sequences():
    sequence("seq_login.png", "Login",
             "Authentication, duplicate-login rejection and delivery of messages stored while offline.",
             ["client", "reader thread", "session table", "SQLite store", "watchers"],
             [(0, 1, "CONNECT|alice"),
              (1, 1, "well-formed + in users.txt?"),
              ("begin", "delivery_lock held: no SEND can slip between login and the unread fetch", (0, 4)),
              (1, 2, "session_login(alice)"),
              (2, 4, "PRESENCE|alice|online", True),
              (2, 1, "0 = ok,  -1 = already online", True),
              (1, 3, "db_take_unread(alice)"),
              (3, 3, "SELECT + UPDATE in one transaction"),
              (3, 1, "n stored messages", True),
              (1, 0, "OK|Welcome alice (n unread)", True),
              (1, 0, "UNREAD|bob|ts|text  (x n)", True),
              ("end",),
              ("note", 1, "command loop begins")],
             kinds={1: "thread", 2: "server", 3: "store"})

    sequence("seq_send.png", "Sending a message",
             "The sender only enqueues; bob's own writer thread does the network I/O. Offline? The row is stored for later.",
             ["alice", "alice's reader", "session table", "bob's outbox", "bob's writer", "bob"],
             [(0, 1, "SEND|bob|hello"),
              (1, 1, "validate recipient + length"),
              ("begin", "delivery_lock held  (no network I/O inside)", (1, 3)),
              (1, 2, "session_send_user(bob)"),
              (2, 3, "enqueue MSG|alice|hello"),
              (2, 1, "queued  /  -1 = offline", True),
              (1, 1, "db_save(..., delivered)"),
              ("end",),
              (1, 0, "OK|Delivered to bob", True),
              (3, 4, "not_empty signalled", True, "#b45309"),
              (4, 5, "MSG|alice|hello", True, "#059669")],
             step=6.0, kinds={1: "thread", 2: "server", 3: "lock", 4: "thread"})

    sequence("seq_shutdown.png", "Graceful shutdown",
             "Ctrl+C, SIGTERM or 'shutdown' on the console: every client is told, every outbox is flushed, then the server exits.",
             ["operator", "signal handler", "main thread", "writer threads", "reader threads", "clients"],
             [(0, 1, "SIGINT"),
              (1, 2, "write(wake_pipe)"),
              (2, 2, "poll() wakes; close(listen fd)"),
              (2, 3, "broadcast: enqueue SHUTDOWN"),
              (2, 3, "shutdown_all: closing = 1"),
              (3, 5, "SHUTDOWN|Server shutting down...", True, "#be123c"),
              (3, 4, "shutdown(fd): read() gets EOF", True),
              (4, 4, "session_close(): join writer"),
              (4, 2, "last slot freed: table_empty", True),
              (2, 2, "db_close(); exit(0)")],
             kinds={1: "danger", 2: "server", 3: "thread", 4: "thread"})

    sequence("seq_client_flow.png", "CLI client: two threads",
             "The main thread reads the keyboard; the receiver thread prints anything the server pushes, even mid-typing.",
             ["user (stdin)", "main thread", "receiver thread", "server"],
             [(0, 1, "connect 127.0.0.1 alice"),
              (1, 3, "CONNECT|alice"),
              (3, 1, "OK|Welcome + UNREAD lines", True),
              (1, 2, "pthread_create(receiver)"),
              (0, 1, "sendmessage bob hi"),
              (1, 3, "SEND|bob|hi"),
              (3, 2, "OK|Delivered to bob", True),
              (3, 2, "MSG|carol|ping", True),
              (2, 2, "print immediately"),
              (0, 1, "shutdown"),
              (1, 3, "QUIT"),
              (3, 2, "OK|Goodbye, then EOF", True),
              (1, 1, "join receiver; exit(0)")],
             step=5.6, kinds={1: "thread", 2: "thread", 3: "server"})


# ======================================================================= locks
def locks():
    W, H = 170, 76
    fig, ax = canvas(W, H, "Synchronisation", "Three ordered mutexes, two leaf mutexes, three condition variables and lock-free counters.")
    ax.text(4, 59, "LOCK ORDER  (always acquired left to right: no circular wait, so no deadlock)",
            fontsize=7.5, fontweight="bold", color="#92400e")
    specs = [("delivery_lock", ["1 global mutex", "'is bob online? + store'", "vs 'login + fetch unread'"]),
             ("table_lock", ["1 global mutex", "slot state, names, fds,", "watch flags, used_slots"]),
             ("outbox lock", ["1 per connection", "ring buffer head / len,", "closing / dead flags"])]
    for i, (t, b) in enumerate(specs):
        box(ax, 4 + i * 56, 38, 46, 16, t, b, "lock", fs=7.6)
        if i < 2:
            arrow(ax, [(50 + i * 56, 46), (60 + i * 56, 46)], "then", color="#b45309")

    ax.text(4, 34, "LEAF LOCKS  (never held while taking another)", fontsize=7.5, fontweight="bold", color=INK2)
    box(ax, 4, 14, 46, 17, "db mutex", ["serialises the one SQLite connection", "+ BEGIN IMMEDIATE transactions"], "store", fs=7.4)
    box(ax, 60, 14, 46, 17, "log_lock", ["keeps each console line whole", "users list: read-only, no lock"], "neutral", fs=7.4)

    ax.text(116, 34, "CONDITION VARIABLES", fontsize=7.5, fontweight="bold", color=INK2)
    box(ax, 116, 14, 46, 17, None, (), "thread")
    for i, (cv, what) in enumerate([("not_empty", "writer sleeps until a line is queued"),
                                    ("not_full", "full: waits 2 s, then drops client"),
                                    ("table_empty", "shutdown waits for the last slot")]):
        ax.text(118, 27.5 - i * 5, cv, fontsize=7.2, fontweight="bold", color="#065f46", family="DejaVu Sans Mono", va="center")
        ax.text(133, 27.5 - i * 5, what, fontsize=6.6, color=INK2, va="center")
    ax.text(4, 6, "stats.c uses C11 atomics (atomic_fetch_add, compare-and-swap for the peak): counters need no lock at all.",
            fontsize=7.2, color=INK2)
    save(fig, "locks.png")


# ============================================================ data structures
def datastructs():
    W, H = 170, 104
    fig, ax = canvas(W, H, "Data structures", "In memory: the session table and each connection's outbox. On disk: one SQLite table.")
    group(ax, 4, 46, 162, 44, "session_t table[64]   (memory, guarded by table_lock)", "server")
    slots = [("LOGGED_IN", "alice", "thread"), ("CONNECTED", "-", "white"), ("LOGGED_IN", "bob", "thread"), ("FREE", "", "ghost")]
    for i, (st, nm, k) in enumerate(slots):
        x = 8 + i * 30
        box(ax, x, 54, 26, 24, f"slot {i}", [b for b in (st, f"name = {nm}" if nm else "", "fd, addr, watch", "writer, outbox") if b],
            k, fs=6.8, dashed=(k == "ghost"))
    # outbox ring
    ox, oy = 128, 52
    ax.text(ox, 84, "outbox of slot 2  (OUTBOX_CAP = 256)", fontsize=7, color="#92400e", fontweight="bold")
    for j in range(8):
        filled = 2 <= j <= 4
        ax.add_patch(Rectangle((ox + j * 4.4, 72), 4.4, 6, fc="#fde68a" if filled else "#ffffff", ec="#f59e0b", lw=0.8))
    ax.text(ox + 2 * 4.4 + 2.2, 70.5, "head", ha="center", va="top", fontsize=6.4, color="#92400e")
    ax.text(ox + 5 * 4.4 + 2.2, 70.5, "head + len", ha="center", va="top", fontsize=6.4, color="#92400e")
    ax.text(ox, 63, "producers append at head + len\nwriter pops at head\nfull -> wait on not_full", fontsize=6.6, color=INK2, va="top", linespacing=1.5)

    group(ax, 4, 6, 162, 34, "messages.db   (SQLite, WAL journal, file mode 0600)", "store")
    cols = ["id", "sender", "recipient", "ts", "text", "delivered"]
    rows = [("1", "alice", "bob", "1764600101", "hi", "1"), ("2", "bob", "alice", "1764600104", "hello", "1"),
            ("3", "carol", "bob", "1764600230", "call me", "0")]
    cx = [8, 22, 42, 62, 84, 112]
    for c, x in zip(cols, cx):
        ax.text(x, 29, c, fontsize=7, fontweight="bold", color="#075985", family="DejaVu Sans Mono")
    ax.plot([7, 126], [27.3, 27.3], color="#7dd3fc", lw=0.8)
    for r, row in enumerate(rows):
        for v, x in zip(row, cx):
            ax.text(x, 24 - r * 4.4, v, fontsize=7, color=INK if row[5] == "1" else "#b45309", family="DejaVu Sans Mono", va="center")
    ax.text(8, 9.5, "row 3 waits for bob: delivered = 0 until bob logs in", fontsize=6.6, color="#b45309")
    box(ax, 130, 10, 32, 20, "indexes", ["idx_unread", "(recipient, delivered)", "idx_pair", "(sender, recipient)"], "white", fs=6.8)
    save(fig, "datastructures.png")


# ===================================================================== threads
def threads():
    W, H = 170, 76
    fig, ax = canvas(W, H, "Threading model", "1 + 2N threads for N connections. Each thread has one job and blocks in one place.")
    box(ax, 4, 30, 38, 22, "main thread", ["blocks in poll()", "listen fd, wake pipe, stdin", "accepts, starts threads"], "server", fs=7.6)
    for i in range(3):
        y = 50 - i * 18
        box(ax, 58, y, 44, 13, f"reader thread #{i + 1}", ["blocks in read(): one line at a time"], "thread", fs=7.2)
        box(ax, 112, y, 54, 13, f"writer thread #{i + 1}", ["blocks on not_empty; writes queued lines"], "thread", fs=7.2)
        arrow(ax, [(102, y + 6.5), (112, y + 6.5)], "outbox", color="#b45309", fs=6.6)
        arrow(ax, [(42, 41), (50, 41), (50, y + 6.5), (58, y + 6.5)], None)
    label(ax, 46, 55, "pthread_create", fs=6.8, color=INK2, bg=True)
    ax.text(4, 9, "Why a writer per connection? A slow or stalled client only ever blocks its own writer. Senders never wait on someone\n"
                  "else's socket while holding a lock, and a client that stays 256 lines behind is disconnected instead of slowing the server.",
            fontsize=7.2, color=INK2, va="center", linespacing=1.5)
    save(fig, "threads.png")


if __name__ == "__main__":
    architecture()
    sequences()
    locks()
    datastructs()
    threads()
