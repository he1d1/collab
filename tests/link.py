"""Two real checkouts with a userspace datagram link between WebRTC peers."""
from concurrent.futures import ThreadPoolExecutor
import heapq
import os
from pathlib import Path
import random
import select
import socket
import subprocess as sp
import sys
import tempfile
import threading
import time

from transactions import collab, git, processes, start, stop

ROOT = Path.cwd()
CLOCK = time.monotonic


def udp():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("127.0.0.1", 0))
    return s


class Link(threading.Thread):
    def __init__(self):
        super().__init__(daemon=True)
        self.sock = udp()
        with udp() as a, udp() as b:
            left, right = a.getsockname(), b.getsockname()
        self.dest = {left: right, right: left}
        self.done = threading.Event()
        self.delay = .05
        self.offline = False
        self.sent = self.lost = self.blocked = 0
        self.failure = None

    def run(self):
        queue = []
        rand = random.Random(17)
        try:
            while not self.done.is_set():
                now = CLOCK()
                while queue and queue[0][0] <= now:
                    _, packet, dst = heapq.heappop(queue)
                    if not self.offline:
                        self.sock.sendto(packet, dst)
                timeout = max(0, min(.05, queue[0][0]-now)) if queue else .05
                if not select.select([self.sock], [], [], timeout)[0]:
                    continue
                packet, src = self.sock.recvfrom(65536)
                if src not in self.dest:
                    continue
                if self.offline:
                    self.blocked += 1
                    continue
                self.sent += 1
                if self.sent % 25 == 0:
                    self.lost += 1
                    continue
                due = CLOCK() + self.delay + rand.uniform(-.012, .012)
                heapq.heappush(queue, (due, packet, self.dest[src]))
        except Exception as exc:
            self.failure = exc
        finally:
            self.sock.close()


def save(repo, data):
    tmp = repo / ".editor-save"
    tmp.write_bytes(data)
    tmp.replace(repo / "note")


def exercise(root, link):
    a, b = root/"a", root/"b"
    git(root, "init", "-qb", "main", a)
    save(a, b"line:")
    git(a, "add", "note")
    git(a, "commit", "-qm", "seed")
    git(root, "clone", "-q", "--no-local", a, b)
    head = git(a, "rev-parse", "HEAD")
    daemons = [start(a), start(b)]
    ids = [collab(r, "id").decode() for r in (a,b)]
    clients = []

    def until(test, label):
        end = CLOCK() + 35
        while not test():
            if link.failure:
                raise link.failure
            if CLOCK() > end or any(p.poll() is not None for p in daemons+clients):
                raise AssertionError((label, link.sent, [(r/"note").read_bytes()[:150] for r in (a,b)]))
            time.sleep(.01)

    def connect(round_number):
        srv = sp.Popen([sys.executable, "tools/rendezvous.py", "--port", "0"], stdout=sp.PIPE)
        processes.append(srv)
        port = srv.stdout.readline().split()[1].decode()
        for repo, key, addr in zip((a,b), reversed(ids), link.dest):
            env = dict(os.environ, TEST_ICE_PORT=str(addr[1]),
                       TEST_LINK_PORT=str(link.sock.getsockname()[1]))
            with (root/"rtc.log").open("ab") as log:
                proc = sp.Popen([ROOT/"tests/rtc-link", "connect", repo/".git", key,
                                 "ws://127.0.0.1:"+port], env=env, stderr=log)
                processes.append(proc)
                clients.append(proc)
        until(lambda: (root/"rtc.log").read_bytes().count(b"authenticated direct channel open")
              >= 2 * round_number, "ICE connection")
        srv.terminate()
        srv.wait(timeout=5)

    def disconnect():
        for p in clients:
            p.terminate()
        for p in clients:
            p.wait(timeout=8)
        clients.clear()

    def equal(options):
        until(lambda: (a/"note").read_bytes() == (b/"note").read_bytes() in options, "convergence")
        assert collab(a,"view") == collab(b,"view")
        return (a/"note").read_bytes()

    connect(1)
    save(a, b"line:ready")
    data = equal([b"line:ready"])
    git(a, "add", "note")
    for i in range(8):
        link.delay = .05 if i < 4 else .1
        left, right = f"[a{i}]".encode(), f"[b{i}]".encode()
        save(a, data+left)
        save(b, data+right)
        data = equal([data+left+right, data+right+left])
    print("ok  8 concurrent same-position saves, 100/200 ms nominal RTT, ±12 ms jitter per hop")
    # Both typists keep sending characters before seeing a remote round trip.
    def type_line(repo, text):
        for ch in text:
            collab(repo, "splice", "/note", "end", "0", data=bytes([ch]))
            time.sleep(.015)

    l, r = b"abcdefghijklmnopqrstuvwxyz", b"ABCDEFGHIJKLMNOPQRSTUVWXYZ"
    with ThreadPoolExecutor(2) as pool:
        tasks = [pool.submit(type_line, repo, chars) for repo, chars in ((a,l), (b,r))]
        for task in tasks:
            task.result()
    until(lambda: len((a/"note").read_bytes()) == len(data)+len(l)+len(r) and
          (a/"note").read_bytes() == (b/"note").read_bytes(), "concurrent typing")
    both = (a/"note").read_bytes()
    assert both.startswith(data)
    suffix = both[len(data):]
    assert suffix.translate(None,r) == l and suffix.translate(None,l) == r, suffix
    data = both
    print("ok  52 overlapping keystrokes in per-author order, no missing or duplicate bytes")
    link.offline = True
    save(a, b"left-"+data)
    save(b, data+b"-right")
    # Force both edits through their local journal while no packet can pass.
    for repo in (a, b):
        collab(repo, "barrier")
    until(lambda: link.blocked >= 2, "partition")
    assert (a/"note").read_bytes() != (b/"note").read_bytes()
    link.offline = False
    data = equal([b"left-"+data+b"-right"])
    disconnect()
    save(a, b"offline-"+data)
    save(b, data+b"-other")
    for repo in (a,b):
        collab(repo,"barrier")
    connect(2)
    data = equal([b"offline-"+data+b"-other"])
    # Many datagrams force SCTP retransmissions during a non-text edit.
    before = link.lost
    payload = random.Random(17).randbytes(128*1024)
    save(b, data+payload)
    data = equal([data+payload])
    assert link.lost > before
    disconnect()
    for repo, proc, staged in zip((a,b), daemons, (b"line:ready", b"line:")):
        stop(repo,proc)
        proc = start(repo)
        assert sp.check_output(["git-collab", "read", "/note"], cwd=repo) == data
        assert (repo/"note").read_bytes() == data
        assert git(repo,"show",":note") == staged and git(repo,"rev-parse","HEAD") == head
        stop(repo,proc)
        git(repo,"fsck","--strict","--no-dangling")
    print(f"ok  dropped {link.lost}/{link.sent} packets, blocked {link.blocked}, reconnect, binary replay, private indexes")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder)
        link = Link()
        link.start()
        try:
            exercise(root, link)
        except BaseException:
            for log in root.glob("*.log"):
                print(log.name, log.read_text(errors="replace")[-700:], file=sys.stderr)
            raise
        finally:
            for p in reversed(processes):
                if p.poll() is None:
                    p.terminate()
                    p.wait(timeout=10)
            link.done.set()
            link.join()
