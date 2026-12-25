"""Exercise the live demo's terminal input and output without opening GUI windows."""
import os
from pathlib import Path
import pty
import select
import subprocess as sp
import sys
import tempfile
import time

from transactions import git, processes, start, stop, wait


def exercise(base, fds):
    a, b = base/"Alice", base/"Bob"
    git(base, "init", "-qb", "main", a)
    (a/"note").touch()
    git(a, "add", "note")
    git(a, "commit", "-qm", "seed")
    git(base, "clone", "-q", "--no-local", a, b)
    daemons = [start(a), start(b, "--peer", a)]
    (base/"live").touch()
    terminals = []
    for repo in (a, b):
        master, slave = pty.openpty()
        fds.append(master)
        try:
            child = sp.Popen([sys.executable, "tools/ghostty-demo.py", base, repo.name],
                             stdin=slave, stdout=slave, stderr=slave)
        finally:
            os.close(slave)
        processes.append(child)
        terminals.append(child)
        wait(lambda: (base/(repo.name+".ready")).exists())

    def send(src, data, expected):
        os.write(fds[src], data)
        peer = fds[1-src]
        output = b""
        deadline = time.monotonic() + 8
        while time.monotonic() < deadline:
            for fd in select.select(fds, [], [], .1)[0]:
                chunk = os.read(fd, 8192)
                assert chunk, "editor exited"
                if fd == peer:
                    output += chunk
            if ("  "+expected+"▏").encode() in output and all(
                    (r/"note").read_bytes() == expected.encode() for r in (a, b)):
                return
        raise AssertionError(f"missing peer redraw after {data!r}")

    send(0, b"h", "h")
    send(0, b"i", "hi")
    send(1, "é".encode(), "hié")
    os.write(fds[0], b"\x13")
    wait(lambda: git(a, "show", ":note") == "hié".encode())
    send(1, b"\x7f", "hi")
    send(0, b"\x15", "")
    assert git(a, "show", ":note") == "hié".encode()
    assert git(b, "show", ":note") == b""
    os.write(fds[0], b"\x04")
    for child in terminals:
        assert child.wait(timeout=8) == 0
    for repo, proc in zip((a,b), daemons):
        stop(repo,proc)
    print("ok  live terminal input, peer redraw, Unicode backspace, local staging, clear and quit")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        fds = []
        try:
            exercise(Path(tmp), fds)
        finally:
            for p in reversed(processes):
                if p.poll() is None:
                    p.terminate()
                    p.wait(timeout=10)
            for fd in fds:
                os.close(fd)
