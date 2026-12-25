"""History, pinned snapshots, causal cuts, recovery and multi-replica restores."""
import os
from pathlib import Path
import shutil
import subprocess as sp
import tempfile
import time

os.environ.update(PATH=str(Path.cwd()) + ":" + os.environ["PATH"],
                  GIT_CONFIG_GLOBAL="/dev/null", GIT_CONFIG_NOSYSTEM="1")
processes = []


def git(repo, *args, data=None, fail=False):
    result = sp.run(["git", "-C", repo, *args], input=data, capture_output=True)
    assert (result.returncode != 0) == fail, (args, result)
    return result.stdout


def collab(repo, *args, **kw):
    return git(repo, "collab", *args, **kw)


def wait_for(test):
    for _ in range(200):
        if test():
            return
        time.sleep(.05)
    raise AssertionError(f"timeout at {test.__code__.co_firstlineno}")


def start(repo, *args):
    p = sp.Popen(["git-collab", "daemon", *args], cwd=repo, stdout=sp.DEVNULL)
    processes.append(p)
    def ready():
        assert p.poll() is None
        return not sp.run(["git-collab", "status"], cwd=repo, capture_output=True).returncode
    wait_for(ready)
    return p


def stop(p, repo):
    collab(repo, "stop")
    assert p.wait(timeout=8) == 0


def exercise(root):
    a, b, c = [root / n for n in ("alice", "bob", "archive.git")]
    git(root, "init", "-qb", "main", a)
    git(a, "config", "user.name", "Alice")
    git(a, "config", "user.email", "private@example.org")
    (a / "note").write_bytes(b"one")
    (a / "second").write_bytes(b"two")
    (a / "sub").mkdir()
    (a / "sub" / "tool").write_bytes(b"\x00raw\xff")
    (a / "sub" / "tool").chmod(0o755)
    git(a, "add", ".")
    git(a, "commit", "-qm", "first")
    first = git(a, "rev-parse", "HEAD")
    git(root, "clone", "--no-local", "-q", a, b)
    git(root, "clone", "--bare", "--no-local", "-q", a, c)
    git(b, "config", "collab.author", "Bob B")
    pa, pb = start(a), start(b)
    collab(a, "splice", "/note", "0", "3", data=b"Alice")
    collab(b, "splice", "/second", "0", "3", data=b"Bob")
    aid = collab(a, "log", "--author", "Alice").split()[0].decode()
    bid = collab(b, "log", "--author", "Bob B").split()[0].decode()
    assert len(aid) == len(bid) == 32 and aid != bid
    assert collab(a, "log", "--author", aid[16:]) == collab(a, "log", "--limit", "1")
    assert b"private@example.org" not in collab(a, "log")
    assert collab(a, "travel", "--before", "10m", "--cat", "/note") == b"one"
    # Force cold replay before receiving the other writer's concurrent operation.
    stop(pb, b)
    pb = start(b, "--peer", a)
    wait_for(lambda: (a / "second").read_bytes() == b"Bob" and (b / "note").read_bytes() == b"Alice")
    for r in (a,b):
        assert collab(r, "travel", aid, "--cat", "/second") == b"two"
        assert collab(r, "travel", bid, "--cat", "/note") == b"one"
        assert collab(r, "travel", "--live", "--cat", "/second") == b"Bob"
    assert collab(a, "log") == collab(b, "log")
    print("ok  concurrent operation snapshots exclude unobserved siblings on both peers")
    git(a, "add", "note")
    (a / "note").write_bytes(b"more")
    collab(a, "barrier")
    both = collab(a, "log", "--limit", "1").split()[0].decode()
    assert collab(a, "travel", both, "--cat", "/second") == b"Bob"
    (a / "sub" / "tool").unlink()
    collab(a, "splice", "/extra", "0", "0", data=b"\x00z\xff")
    shared = collab(a, "view").strip().decode()
    wait_for(lambda: collab(b, "view").strip().decode() == shared)
    prior_log = collab(a, "log")
    preview = Path(collab(a, "travel", "HEAD").strip().decode())
    try:
        assert (preview / "sub" / "tool").read_bytes() == b"\x00raw\xff"
        assert os.access(preview / "sub" / "tool", os.X_OK)
        assert (preview / "note").read_bytes() == b"one" and not (preview / ".git").exists()
        assert not (preview / "note").stat().st_mode & 0o222
    finally:
        shutil.rmtree(preview)
    assert collab(a, "log") == prior_log
    for value in ("0"*32, "snapshot:"+"f"*40, "no-such-commit"):
        collab(a, "restore", value, fail=True)
    collab(a, "restore", "--before", "-1m", fail=True)
    collab(a, "restore", "HEAD", "--if-tree", "1"*40, fail=True)
    assert collab(a, "log") == prior_log
    result = collab(a, "restore", "HEAD", "--if-tree", shared)
    assert ("previous=snapshot:"+shared).encode() in result
    assert git(a, "show", ":note") == b"Alice" and git(a, "rev-parse", "HEAD") == first
    base_tree = git(a, "rev-parse", "HEAD^{tree}").strip()
    wait_for(lambda: collab(b, "view").strip() == base_tree)
    assert not (b / "extra").exists() and (b / "sub" / "tool").read_bytes() == b"\x00raw\xff"
    assert b"restore=" in collab(b, "log", "--author", "Alice")
    assert collab(a, "travel", "--undo", "--cat", "/extra") == b"\x00z\xff"
    stop(pa,a)
    assert collab(a, "travel", both, "--cat", "/note") == b"more"
    assert b"Bob B" in collab(a, "log")
    collab(a, "restore", "--undo", fail=True)
    pa=start(a)
    collab(a, "restore", "--undo")
    wait_for(lambda: collab(b, "view").strip().decode() == shared)
    assert (a / "extra").read_bytes() == b"\x00z\xff"
    assert git(a, "show", ":note") == b"Alice"
    assert collab(a, "log").endswith(prior_log)
    print("ok  private preview, binary restore, staged index, cold undo and peer convergence")
    collab(a, "restore", aid)
    assert (a / "note").read_bytes() == b"Alice" and (a / "second").read_bytes() == b"two"
    collab(a, "splice", "/note", "0", "0", data=b"later")
    collab(a, "restore", "--undo", fail=True)
    assert (a / "note").read_bytes() == b"laterAlice"
    # An unshared file collides with an addition. Check before any operations.
    (a / "extra").write_bytes(b"private")
    current = collab(a, "log")
    collab(a, "restore", "snapshot:"+shared, fail=True)
    assert collab(a, "log") == current and (a / "extra").read_bytes() == b"private"
    (a / "extra").unlink()
    collab(a, "restore", "snapshot:"+shared)
    pc = start(c, "--peer", a)
    wait_for(lambda: collab(c, "view").strip().decode() == shared)
    assert collab(c, "travel", aid, "--cat", "/second") == b"two"
    collab(c, "restore", "--before", "1h")
    wait_for(lambda: collab(a, "view").strip() == collab(b, "view").strip() == base_tree)
    stop(pc,c)
    stop(pb,b)
    stop(pa,a)
    for repo in (a,b,c):
        git(repo, "fsck", "--strict", "--no-dangling")
        private = next((repo / (".git" if repo != c else "") / "collab").glob("*.git"))
        git(private, "fsck", "--strict", "--no-dangling")
    print("ok  stale undo, unshared path protection, pinned recovery, headless restore and fsck")


with tempfile.TemporaryDirectory() as folder:
    try:
        exercise(Path(folder))
    finally:
        for p in reversed(processes):
            if p.poll() is None:
                p.terminate()
                p.wait(timeout=8)
