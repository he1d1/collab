"""Two local clones, a private loopback invitation and real WebRTC edits."""
import argparse
import os
from pathlib import Path
import subprocess as sp
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
os.environ.update(PATH=f"{ROOT}:" + os.environ["PATH"], GIT_CONFIG_GLOBAL="/dev/null",
                  GIT_CONFIG_NOSYSTEM="1", GIT_AUTHOR_NAME="Demo", GIT_AUTHOR_EMAIL="demo@example.org",
                  GIT_COMMITTER_NAME="Demo", GIT_COMMITTER_EMAIL="demo@example.org")


def git(repo, *args):
    return sp.check_output(["git", "-C", repo, *args], timeout=15).decode().strip()


def wait(predicate):
    for _ in range(240):
        if predicate():
            return
        time.sleep(.05)
    raise TimeoutError(f"demo condition on line {predicate.__code__.co_firstlineno}")


def demo(tmp, mount):
    seed, a, b = (tmp / n for n in ("seed", "Alice", "Bob"))
    view = None
    git(tmp, "init", "-qb", "main", seed)
    (seed / "note").write_text("hello\n")
    git(seed, "add", "note")
    git(seed, "commit", "-qm", "seed")
    for repo in (a, b):
        git(tmp, "clone", "-q", "--no-local", seed, repo)
    head = git(seed, "rev-parse", "HEAD")
    print("Two independent clones at", head[:12])
    server = sp.Popen([sys.executable, ROOT / "tools/rendezvous.py", "--port", "0"],
                      stdout=sp.PIPE)
    daemons = {}

    def start(repo, *args):
        log = (tmp / (repo.name + ".log")).open("ab")
        with log:
            p = sp.Popen(["git-collab", "--foreground", *args], cwd=repo, stdout=log, stderr=log, stdin=sp.PIPE)
        daemons[repo] = p
        return p

    def stop(repo):
        git(repo, "collab", "stop")
        if daemons[repo].wait(timeout=12):
            raise RuntimeError("daemon shutdown failed")

    def status(repo):
        return sp.run(["git-collab", "status"], cwd=repo, capture_output=True,
                      text=True, timeout=5).stdout

    def both():
        return all("links=1 sync=acked" in status(r) for r in (a, b))

    try:
        port = server.stdout.readline().split()[1].decode()
        git(a, "config", "collab.signaling", "ws://127.0.0.1:" + port)
        start(a, "start", "--yes")
        wait(lambda: "/join#c1." in (tmp / "Alice.log").read_text())
        ticket = next(line for line in (tmp / "Alice.log").read_bytes().splitlines()
                      if b"/join#c1." in line)
        guest = start(b, "join", "-", "--yes")
        guest.stdin.write(ticket + b"\n")
        guest.stdin.close()
        wait(both)
        server.terminate()
        server.wait(5)
        print("WebRTC connected. Signaling server stopped.")
        if mount:
            # Keep the mount outside the recursively cleaned clone directory.
            view = Path(tempfile.mkdtemp(prefix="collab-view-")).resolve()
            git(b, "collab", mount, view)
            wait(lambda: (view / "note").exists())
        target = view if mount else b
        (a / "save").write_text("hello from Alice\n")
        (a / "save").replace(a / "note")
        wait(lambda: (target / "note").read_text() == "hello from Alice\n")
        print("Bob reads", (target / "note").read_text().strip())
        if mount == "fskit":
            assert target.is_mount() and not (target / ".git").exists()
            for message in ("HELLO FROM ALICE\n", "short\n", "hello from Alice\n"):
                (a / "note").write_text(message)
                wait(lambda: (target / "note").read_text() == message)
            print("Mounted reads track same-size changes, shrink and growth")
            binary = bytes(range(256)) * 512
            (target / "payload").write_bytes(binary)
            wait(lambda: (a / "payload").exists() and (a / "payload").read_bytes() == binary)
            assert (target / "payload").read_bytes() == binary
            # The new name must be tracked for native discovery.
            git(a, "add", "payload")
            git(a, "collab", "git", "mv", "payload", "renamed")
            # Discover the new name by enumeration. On macOS 27 beta,
            # looking up a missing name first can cache a negative result.
            wait(lambda: "renamed" in os.listdir(target))
            wait(lambda: not (target / "payload").exists())
            assert (target / "renamed").read_bytes() == binary
            (target / "renamed").unlink()
            wait(lambda: not (a / "renamed").exists())
            git(a, "reset", "-q", "--", "renamed")
            assert {f.name for f in target.iterdir()} == {"note"}
            print("128 KiB binary write, peer rename and mounted deletion passed")
        git(a, "add", "note")
        (target / "note").write_text("reply from Bob\n")
        wait(lambda: all((r / "note").read_text() == "reply from Bob\n" for r in (a, b)))
        wait(both)
        print("Alice reads", (a / "note").read_text().strip())
        for repo, staged in ((a, "hello from Alice"), (b, "hello")):
            assert git(repo, "show", ":note") == staged
            assert git(repo, "rev-parse", "HEAD") == head
            print(repo.name, "index =", repr(staged), " HEAD unchanged")
            print(status(repo).splitlines()[-1])
        assert git(a, "collab", "view") == git(b, "collab", "view")
        if mount == "fskit":
            sp.run(["/sbin/umount", view], check=True, timeout=15)
        stop(b)
        stop(a)
        for repo in (a, b):
            start(repo, "daemon")
            wait(lambda: "api=6" in status(repo))
            assert git(repo, "collab", "read", "/note") == "reply from Bob"
            stop(repo)
            git(repo, "fsck", "--strict", "--no-dangling")
        print("Both daemons restarted, recovered the reply and stopped. Git fsck passed.")
    finally:
        if mount == "fskit" and view is not None and view.is_mount():
            sp.run(["/sbin/umount", view], timeout=15)
        for p in [*daemons.values(), server]:
            if p.poll() is None:
                p.terminate()
                p.wait(timeout=12)
        if view is not None:
            if view.is_mount():
                raise RuntimeError(f"view still mounted at {view}")
            view.rmdir()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    views = parser.add_mutually_exclusive_group()
    views.add_argument("--mount", action="store_const", const="mount", help="edit through Bob's FUSE view")
    views.add_argument("--fskit", dest="mount", action="store_const", const="fskit",
                       help="edit through the signed native CollabFS extension")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="collab-demo-") as folder:
        demo(Path(folder).resolve(), args.mount)
