"""Native worktrees, private journals and real peer processes, without FUSE."""
import os
from pathlib import Path
import subprocess as sp
import tempfile
import time
import sys

ROOT = Path.cwd()
os.environ.update(PATH=f"{ROOT}:" + os.environ["PATH"], GIT_AUTHOR_NAME="Test",
                  GIT_AUTHOR_EMAIL="test@example.net", GIT_COMMITTER_NAME="Test",
                  GIT_COMMITTER_EMAIL="test@example.net", GIT_CONFIG_GLOBAL="/dev/null")


def git(repo, *args, data=None):
    return sp.check_output(["git", "-C", repo, *args], input=data).decode().strip()


def collab(repo, *args, data=None):
    return git(repo, "collab", *args, data=data)


def wait_for(test, seconds=12):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        if test():
            return
        time.sleep(.05)
    raise AssertionError(f"timed out at line {test.__code__.co_firstlineno}")


def has_tip(repo, tip):
    return tip in git(repo, "for-each-ref", "--format=%(objectname)", "refs/remotes/collab-*/main").splitlines()


def exercise(root, rtc):
    procs = []
    log = root / "output"

    def start(repo, *args, server=False):
        with log.open("ab") as out:
            p = sp.Popen(args, cwd=repo, stdout=sp.PIPE if server else out, stderr=out)
        procs.append(p)
        return p

    def daemon(repo, *args):
        p = start(repo, "git-collab", "daemon", *args)
        def ready():
            assert p.poll() is None
            return sp.run(["git-collab", "status"], cwd=repo, capture_output=True).returncode == 0
        wait_for(ready)
        return p

    def stop(p, repo):
        collab(repo, "stop")
        assert p.wait(timeout=8) == 0

    a, b, c = [root / name for name in ("alice", "bob", "headless.git")]
    try:
        git(root, "init", "-qb", "main", a)
        (a / "note").write_text("abcdef")
        (a / "other").write_text("xyz")
        (a / ".gitignore").write_text("ignored\n")
        git(a, "add", ".")
        git(a, "commit", "-qm", "base")
        base = git(a, "rev-parse", "HEAD")
        git(root, "clone", "-q", "--no-local", a, b)
        git(root, "clone", "-q", "--no-local", "--bare", a, c)
        # Preexisting changes and indexes on the two sides must survive import.
        (a / "note").write_text("Abcdef")
        git(a, "add", "note")
        (a / "note").write_text("Abcdef!")
        (a / "ignored").write_text("secret")
        (a / "private").write_text("private")
        (b / "other").write_text("xyZ")
        git(b, "add", "other")
        pa = daemon(a)
        assert "api=6 branch=main" in collab(a, "status")
        assert sp.run(["git-collab", "daemon"], cwd=a, capture_output=True, timeout=3).returncode
        if rtc:
            pb = daemon(b)
            server = start(root, sys.executable, ROOT / "tools/rendezvous.py", "--port", "0", server=True)
            port = server.stdout.readline().split()[1].decode()
            url = f"ws://127.0.0.1:{port}"
            for repo, remote in ((a,b),(b,a)):
                git(repo,"config","collab.signaling",url)
                start(repo, "git-collab", "connect", collab(remote, "id"))
        else:
            pb = daemon(b, "--peer", a)
        wait_for(lambda: (b / "note").read_text() == "Abcdef!" and (a / "other").read_text() == "xyZ")
        assert not (b / "private").exists() and not (b / "ignored").exists()
        assert git(a, "show", ":note") == "Abcdef" and git(b, "show", ":note") == "abcdef"
        assert git(a, "show", ":other") == "xyz" and git(b, "show", ":other") == "xyZ"
        assert git(a, "rev-parse", "HEAD") == base == git(b, "rev-parse", "HEAD")
        if rtc:
            server.terminate()
            server.wait(timeout=5)
        tree = collab(a, "view")
        collab(a, "splice", "/note", "1", "1", tree, data=b"B")
        assert sp.run(["git-collab", "splice", "/note", "1", "1", tree], cwd=a,
                      capture_output=True, input=b"?").returncode
        wait_for(lambda: (b / "note").read_text() == "ABcdef!")
        git(a, "commit", "-qm", "Alice staged")
        git(b, "commit", "-qm", "Bob staged")
        ta, tb = (git(r, "rev-parse", "HEAD") for r in (a,b))
        assert ta != tb
        wait_for(lambda: has_tip(a,tb) and has_tip(b,ta))
        assert git(a, "show", tb + ":other") == "xyZ"
        assert git(b, "show", ta + ":note") == "Abcdef"
        assert git(a, "rev-parse", "HEAD") == ta and git(b, "rev-parse", "HEAD") == tb
        assert git(a, "rev-list", "--count", "HEAD") == "2"
        assert ".gitrope" not in git(b, "ls-tree", "-r", "--name-only", ta)
        git(a, "commit", "--amend", "-qm", "rewritten")
        newer = git(a, "rev-parse", "HEAD")
        wait_for(lambda: has_tip(b, newer))
        assert ta in git(b, "for-each-ref", "--format=%(objectname)", "refs/collab/history")
        print("ok  native indexes, concurrent commits, tracking refs and amend over",
              "WebRTC" if rtc else "Unix sockets")
        if rtc:
            return

        late = root / "late"
        git(root, "clone", "-q", "--no-local", a, late)
        pl = daemon(late, "--join", base)
        assert "joining=1" in collab(late, "status")
        assert sp.run(["git-collab", "barrier"], cwd=late, capture_output=True).returncode
        assert (late / "note").read_text() == "Abcdef"
        stop(pl, late)
        pl = daemon(late, "--peer", a)
        wait_for(lambda: "joining=0" in collab(late, "status"))
        assert (late / "note").read_text() == "ABcdef!"
        assert collab(a,"op-heads") == collab(late,"op-heads")
        assert git(late,"show",":note") == "Abcdef"
        stop(pl,late)
        print("ok  late join after commits, restart while waiting, no duplicate edits")

        pc = daemon(c, "--peer", a)
        assert "mode=headless" in collab(c, "status")
        wait_for(lambda: collab(c, "read", "/note") == "ABcdef!" and has_tip(c,newer))
        collab(c, "splice", "/note", "7", "0", data=b"C")
        wait_for(lambda: (b / "note").read_text() == "ABcdef!C")
        stop(pc,c)
        stop(pb,b)
        stop(pa,a)
        pa = daemon(a, "--untracked")
        assert collab(a, "read", "/private") == "private"
        assert sp.run(["git-collab", "read", "/ignored"], cwd=a, capture_output=True).returncode
        # Normal Git transitions update the live view, the real index stays Git's.
        git(a, "stash", "push", "-q")
        collab(a, "barrier")
        assert collab(a, "read", "/note") == "Abcdef"
        git(a, "stash", "pop", "-q")
        collab(a, "barrier")
        assert collab(a, "read", "/note") == "ABcdef!C"
        git(a, "reset", "--hard", "-q", "HEAD")
        collab(a, "barrier")
        assert collab(a, "read", "/note") == "Abcdef"
        git(a, "checkout", "-qb", "topic")
        assert pa.wait(timeout=6) != 0
        pa = daemon(a)
        (a / "note").write_text("topic only")
        collab(a, "barrier")
        git(a, "commit", "-qam", "topic")
        stop(pa,a)
        git(a, "checkout", "-q", "main")
        pa = daemon(a)
        assert collab(a,"read","/note") == "Abcdef"
        stop(pa,a)
        git(a,"rebase","--onto",tb,base,"main")
        pa = daemon(a)
        assert collab(a,"read","/other") == "xyZ"
        pa.kill()
        pa.wait(timeout=3)
        pa = daemon(a)
        assert collab(a,"read","/other") == "xyZ"
        stop(pa,a)
        for repo in (a,b,c):
            git(repo,"fsck","--strict","--no-dangling")
        print("ok  headless replica, tracked and ignored files, stash, reset, checkout, rebase, restart")
    except BaseException:
        if log.exists():
            print(log.read_text(errors="replace")[-3500:], file=sys.stderr)
        raise
    finally:
        for p in reversed(procs):
            if p.poll() is None:
                p.terminate()
                try:
                    p.wait(timeout=4)
                except sp.TimeoutExpired:
                    p.kill()
                    p.wait()


with tempfile.TemporaryDirectory() as folder:
    exercise(Path(folder), "--rtc" in sys.argv)
