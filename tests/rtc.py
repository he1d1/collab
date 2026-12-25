"""Real libdatachannel processes and a signaling-only server, no outside network."""
import os
import subprocess as sp
import sys
import tempfile
import time
from pathlib import Path


def wait_for(predicate, seconds=15):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        if predicate():
            return
        time.sleep(.05)
    raise AssertionError("timed out waiting for WebRTC peer")


def run(*args, data=None):
    return sp.check_output(args, input=data).decode().strip()


def exercise(tmp):
    children = []
    a, b, source = (tmp / n for n in ["a", "b", "source"])
    logs = {}

    def start(name, *args, listen=False):
        log = tmp / (name + ".log")
        logs[name] = log
        with log.open("ab") as out:
            proc = sp.Popen(args, stdout=sp.PIPE if listen else out, stderr=out)
        children.append(proc)
        return proc

    def rendezvous(port=0):
        server = start("server", sys.executable, "tools/rendezvous.py",
                       "--port", str(port), listen=True)
        banner = server.stdout.readline().split()
        assert banner[0] == b"listening"
        return server, int(banner[1])

    def mount(repo, suffix):
        start("serve-" + repo.name, "./tests/suite", "serve" + suffix, repo)
        wait_for(lambda: sp.run(["./gitrope", "status", repo], capture_output=True).returncode == 0)

    def acked(events, paired):
        for repo in (a, b):
            lines = logs[repo.name].read_text().splitlines()
            if not lines or (f"links=1 fissures=0 paired={paired} component=acked "
                             f"events={events} ") not in lines[-1]:
                return False
        return run("./gitrope", "op-heads", a) == run("./gitrope", "op-heads", b)

    try:
        run("./gitrope", "init", a)
        run("./tests/suite", "base", a)
        for repo in (b, source):
            run("git", "clone", "--bare", "--no-local", "-q", a, repo)
        ka, kb = [run("./gitrope-rtc", "id", r) for r in (a, b)]
        assert len(ka) == len(kb) == 64 and ka != kb
        sp.run(["./tests/identity", a, b], check=True)
        assert sp.run(["./gitrope-rtc", "id", tmp], capture_output=True).returncode
        assert not (tmp / "gitrope.rtc.key").exists()
        assert run("./gitrope-rtc", "id", a) == ka
        key = a / "gitrope.rtc.key"
        assert key.stat().st_mode & 0o777 == 0o600
        key.chmod(0o644)
        assert sp.run(["./gitrope-rtc", "id", a], capture_output=True).returncode
        key.chmod(0o600)
        for peer, url, options in [
            (ka, "ws://127.0.0.1:1", []),
            (kb, "ws://example.org:80", []),
            (kb, "ws://127.0.0.1:1", ["turn:example.org:3478"]),
        ]:
            assert sp.run(["./gitrope-rtc", "connect", a, peer, url, *options],
                          capture_output=True, timeout=2).returncode

        for repo in (a, b):
            mount(repo, repo.name.upper())
            start(repo.name, "./gitrope", "antimatter", repo)
        server, port = rendezvous()
        url = f"ws://127.0.0.1:{port}"
        left = start("left", "./gitrope-rtc", "connect", a, kb, url)
        right = start("right", "./gitrope-rtc", "connect", b, ka, url)
        wait_for(lambda: acked(14, 0))

        # No signaling server exists during a multi-page binary transfer.
        server.terminate()
        server.wait(timeout=4)
        for _ in range(2):
            run("./gitrope", "splice", source, "/note", "0", "0", data=os.urandom(1200000))
        mount(source, "")
        run("./gitrope", "stream", a, source)
        wait_for(lambda: acked(16, 0))
        assert "pending=4 " in run("./gitrope", "status", b)

        right.terminate()
        assert right.wait(timeout=8) == 0
        wait_for(lambda: all("fissures=1" in logs[r].read_text() for r in ("a", "b")))
        server, _ = rendezvous(port)
        right = start("right", "./gitrope-rtc", "connect", b, ka, url)
        wait_for(lambda: acked(16, 1), 30)
        for proc in (left, right):
            proc.terminate()
            assert proc.wait(timeout=8) == 0
        for proc in children:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
        assert run("./gitrope", "tree", a) == run("./gitrope", "tree", b)
        print("ok  direct WebRTC, 2.4 MB after signaling shutdown, retry, fissure and cold replay")
    except BaseException:
        for name, log in logs.items():
            print(name, log.read_text(errors="replace")[-1000:], file=sys.stderr)
        raise
    finally:
        for proc in children:
            if proc.poll() is None:
                proc.kill()
                proc.wait()


with tempfile.TemporaryDirectory() as folder:
    exercise(Path(folder))
