"""Kill the actual writer at deterministic boundaries in a two-file projection."""
import os
import signal
import sys
from transactions import Path, collab, git, processes, sp, start, stop, tempfile

CRASH = Path.cwd() / "tests/crash-daemon"


def exercise(root, cut, conflict=False):
    a = root / "work"
    git(root, "init", "-qb", "main", a)
    for name in ("x", "y"):
        (a/name).write_bytes(b"old")
    git(a, "add", ".")
    git(a, "commit", "-qm", "base")
    head = git(a, "rev-parse", "HEAD")
    # Leave a private staged version that differs from both old and incoming.
    (a/"x").write_bytes(b"private")
    git(a, "add", "x")
    (a/"x").write_bytes(b"old")
    payload = root/"payload"
    payload.write_bytes(b"new")
    os.environ["TEST_PROJECTION_CUT"] = cut
    proc = start(a, binary=CRASH)
    del os.environ["TEST_PROJECTION_CUT"]
    sp.run(["git-collab", "batch", "/x", "0", "3", payload, "/y", "0", "3", payload],
           cwd=a, capture_output=True, timeout=12)
    assert proc.wait(timeout=8) == -signal.SIGKILL
    store = next((a/".git/collab").glob("*.git"))
    assert (store/"projection.pending").exists()
    if conflict:
        (a/"y").write_bytes(b"editor after crash")
        refused = sp.run(["git-collab", "daemon"], cwd=a, capture_output=True, timeout=6)
        assert refused.returncode and b"refusing to overwrite" in refused.stderr, refused.stderr
        assert (a/"y").read_bytes() == b"editor after crash"
        assert (store/"projection.pending").exists()
        (a/"y").write_bytes(b"old")
    # Simulate a process dying inside libgit2 before publishing the new index.
    if cut == "before-index":
        (store/"projection.lock").write_bytes(b"interrupted")
    for _ in range(2):
        proc = start(a)
        assert not (store/"projection.pending").exists()
        for name in ("x", "y"):
            assert (a/name).read_bytes() == collab(a, "read", "/"+name) == b"new"
        assert git(a, "show", ":x") == b"private" and git(a, "show", ":y") == b"old"
        assert git(a, "rev-parse", "HEAD") == head
        stop(a, proc)
    git(a, "fsck", "--strict", "--no-dangling")
    git(store, "fsck", "--strict", "--no-dangling")
    print("ok ", cut, "conflict retained" if conflict else "recovered twice")


def audit(root):
    a = root/"audit"
    git(root, "init", "-qb", "main", a)
    for i in range(360):
        (a/f"file-{i:03}").write_bytes(b"000")
    git(a, "add", ".")
    git(a, "commit", "-qm", "seed")
    os.environ["TEST_MISSED_HINTS"] = "1"
    p = start(a, binary=CRASH)
    del os.environ["TEST_MISSED_HINTS"]
    try:
        collab(a, "barrier")
        (a/"file-359").write_bytes(b"999")
        (a/"new").write_bytes(b"new")
        git(a, "add", "new")
        # Read the engine directly. A local view/barrier would force a full scan.
        from transactions import wait
        wait(lambda: collab(a, "read", "/file-359") == b"999")
        wait(lambda: sp.run(["git-collab", "read", "/new"], cwd=a,
                            capture_output=True).stdout.strip() == b"new")
        assert git(a, "show", ":file-359") == b"000"
        print("ok  missed filesystem hints recovered in later audit slices")
    finally:
        stop(a, p)


if __name__ == "__main__":
    if sys.platform == "darwin":
        with tempfile.TemporaryDirectory() as tmp:
            audit(Path(tmp))
    for cut in ("marked", "prepared", "exchanged", "before-index", "after-index", "conflict"):
        with tempfile.TemporaryDirectory() as tmp:
            try:
                exercise(Path(tmp), "exchanged" if cut == "conflict" else cut, cut == "conflict")
            finally:
                for p in processes:
                    if p.poll() is None:
                        p.kill()
                        p.wait(timeout=5)
