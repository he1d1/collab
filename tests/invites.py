"""Two real WebRTC pairs, a signaling-only server and disposable Git clones."""
import os
from pathlib import Path
import re
import signal
import subprocess as sp
import sys
import tempfile
import time

ROOT = Path.cwd()
os.environ.update(PATH=f"{ROOT}:" + os.environ["PATH"], GIT_AUTHOR_NAME="Test",
                  GIT_AUTHOR_EMAIL="test@example.net", GIT_COMMITTER_NAME="Test",
                  GIT_COMMITTER_EMAIL="test@example.net", GIT_CONFIG_GLOBAL="/dev/null")


def git(repo, *args):
    return sp.check_output(["git", "-C", repo, *args], timeout=12).decode().strip()


def wait(predicate, seconds=12):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        if predicate():
            return
        time.sleep(.06)
    raise AssertionError(f"timeout at line {predicate.__code__.co_firstlineno}")


def status(repo):
    p = sp.run(["git-collab", "status"], cwd=repo, capture_output=True, timeout=4)
    return dict(re.findall(r"(\w+)=([^\s]*)", p.stdout.decode()))


def exercise(root, procs):
    server = sp.Popen([sys.executable, "tools/rendezvous.py", "--port", "0"], stdout=sp.PIPE)
    procs.append(server)
    endpoint = "ws://127.0.0.1:" + server.stdout.readline().split()[1].decode()
    a, b, c, d, e, f = [root / name for name in "abcdef"]
    git(root, "init", "-q", "-b", "main", "a")
    (a / "note").write_text("base\n")
    git(a, "add", "note")
    git(a, "commit", "-qm", "start")
    for repo in (b, c, d, e, f):
        git(root, "clone", "-q", "--no-local", a, repo)

    def log(repo):
        return root / (repo.name + ".log")

    def start(repo, *args):
        with log(repo).open("wb") as out:
            p = sp.Popen(["git", "collab", "--foreground", *args], cwd=repo, stdin=sp.PIPE,
                         stderr=out, stdout=out, start_new_session=True)
        procs.append(p)
        return p

    def host(repo, *args, ttl=30):
        git(repo, "config", "collab.signaling", endpoint)
        git(repo, "config", "collab.inviteTTL", str(ttl))
        p = start(repo, *args)
        wait(lambda: b"/join#c1." in log(repo).read_bytes())
        link = next(line for line in log(repo).read_text().splitlines() if line.startswith("http"))
        assert "main" not in link and git(repo, "rev-parse", "HEAD") not in link
        return p, link

    def stop(repo, proc):
        git(repo, "collab", "stop")
        assert proc.wait(10) == 0

    def refuse(repo, link, reason, seconds=8):
        p = sp.run(["git", "collab", "--foreground", "join", link, "--yes"], cwd=repo,
                   capture_output=True, timeout=seconds)
        assert p.returncode and reason in p.stderr, p.stderr
        assert not status(repo)

    def connected(x, y):
        sx, sy = status(x), status(y)
        return (sx.get("sync") == sy.get("sync") == "acked" and
                sx["session"] == sy["session"] and sx["peers"] == sy["self"] and
                sy["peers"] == sx["self"] and sx["operations"] == sy["operations"])

    pa, link = host(a)
    refuse(b, link + "?", b"Invalid argument")
    refuse(b, link.replace("127.0.0.1", "example.org"), b"Invalid argument")
    refuse(b, re.sub(r"c1\.\d+", "c1.1", link), b"expired")
    (b / "local").write_text("secret")
    refuse(b, link, b"clean checkout")
    git(b, "add", "local")
    refuse(b, link, b"clean checkout")
    assert git(b, "show", ":local") == "secret"
    git(b, "rm", "-qf", "local")
    (b / "note").write_text("mine\n")
    refuse(b, link, b"clean checkout")
    assert (b / "note").read_text() == "mine\n"
    git(b, "restore", "note")
    git(b, "switch", "-qc", "other")
    refuse(b, link, b"same branch")
    assert git(b, "branch", "--show-current") == "other"
    assert not (b / ".git/collab").exists()
    git(b, "switch", "-q", "main")
    git(e, "commit", "--allow-empty", "-qm", "different base")
    refuse(e, link, b"same branch")
    assert git(e, "log", "-1", "--format=%s") == "different base"
    print("ok  malformed, expired, dirty, staged, wrong branch and wrong base refused")

    (a / "note").write_text("alice\n")
    pb = start(b, "join", "-")
    pb.stdin.write(link.encode() + b"\n")
    pb.stdin.flush()
    wait(lambda: b"Share this checkout" in log(b).read_bytes())
    pb.stdin.write(b"yes\n")
    pb.stdin.flush()
    wait(lambda: b"Allow this guest" in log(a).read_bytes())
    assert git(b, "collab", "id") in log(a).read_text()
    assert not status(b) and (b / "note").read_text() == "base\n"
    pa.stdin.write(b"y\n")
    pa.stdin.flush()
    wait(lambda: connected(a, b))
    wait(lambda: (b / "note").read_text() == "alice\n")
    assert git(b, "show", ":note") == "base"
    (b / "note").write_text("bob\n")
    wait(lambda: (a / "note").read_text() == "bob\n")
    assert git(a, "collab", "with-checkout", "--", "cat", "note") == "bob"
    git(a, "collab", "compact")
    assert git(a, "collab", "travel", "--live", "--cat", "/note") == "bob"
    print("ok  mutual approval, key proof, bidirectional edits and private staging")

    pc, denied = host(c)
    busy = sp.run(["git","collab","--foreground","join",denied,"--yes"],cwd=b,capture_output=True,timeout=4)
    assert busy.returncode and b"existing daemon" in busy.stderr
    invitee = start(d, "join", denied, "--yes")
    wait(lambda: b"Allow this guest" in log(c).read_bytes())
    pc.stdin.write(b"n\n")
    pc.stdin.flush()
    assert invitee.wait(8) and not status(d)
    assert not (d / ".git/collab").exists()
    wait(lambda: status(c).get("connector") == "stopped")
    old_session = status(c)["session"]
    stop(c, pc)
    pending = c / f".git/collab/{old_session}.git/projection.pending"
    pending.touch()
    recovery = sp.run(["git", "collab", "start", "--yes"], cwd=c, capture_output=True, timeout=4)
    assert recovery.returncode and b"interrupted checkout" in recovery.stderr
    recovered = start(c, "daemon")
    wait(lambda: status(c).get("session") == old_session)
    stop(c, recovered)
    assert not pending.exists()
    pc, second = host(c, "start", "--yes", ttl=7)
    pd = start(d, "join", second, "--yes")
    wait(lambda: connected(c, d))
    assert status(c)["session"] != status(a)["session"]
    assert (c / "note").read_text() == (d / "note").read_text() == "base\n"
    assert status(c)["session"] != old_session
    assert (c / f".git/collab/{old_session}.git").is_dir()
    replay = start(f, "join", second, "--yes")
    assert replay.wait(11) != 0 and b"same branch" not in log(f).read_bytes()
    assert not status(f)
    refuse(f, second, b"expired")
    print("ok  consumed link cannot introduce a third peer before expiry")
    if "--reconnect" in sys.argv:
        # Simulate a silent transport failure until AM's actual idle timeout.
        os.killpg(pd.pid, signal.SIGSTOP)
        try:
            wait(lambda: status(c).get("sync") == "offline", 38)
            (c / "note").write_text("offline\n")
        finally:
            os.killpg(pd.pid, signal.SIGCONT)
        wait(lambda: connected(c,d), 22)
        wait(lambda: (d / "note").read_text() == "offline\n")
        print("ok  pinned identity reconnected after expiry and a transport timeout")
    server.terminate()
    server.wait(5)
    (d / "note").write_text("second\n")
    wait(lambda: (c / "note").read_text() == "second\n")
    assert (a / "note").read_text() == (b / "note").read_text() == "bob\n"
    stop(b, pb)
    wait(lambda: status(a).get("sync") == "offline")
    stop(a, pa)
    stop(c, pc)
    stop(d, pd)
    assert git(a, "collab", "travel", "--live", "--cat", "/note") == "bob"
    print("ok  independent sessions, live edits after expiry and signaling shutdown, offline history")


with tempfile.TemporaryDirectory(prefix="invite-") as tmp:
    processes = []
    try:
        exercise(Path(tmp), processes)
    except Exception:
        for path in Path(tmp).glob("*.log"):
            print(path.name, re.sub(r"http\S+/join#\S+", "<link>", path.read_text())[-1200:])
        raise
    finally:
        for p in processes:
            if p.poll() is None:
                if p == processes[0]:
                    p.terminate()
                else:
                    os.killpg(p.pid, 15)
                p.wait(8)
