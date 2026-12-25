"""Exercise the real socket protocol and the production mount writer without FUSE."""
from pathlib import Path
from subprocess import Popen, check_output, run
import os
import sys
import signal
import socket
import tempfile
import time


def gitrope(*args, data=None):
    return check_output(["./gitrope", *args], input=data).decode().strip()


def eventually(predicate):
    for _ in range(250):
        if predicate():
            return
        time.sleep(.04)
    raise AssertionError("peer did not reach expected state")


def stop(proc):
    if proc.poll() is None:
        proc.kill()
        proc.wait()


def exercise(tmp):
    a, b, c = repos = [tmp / name for name in "abc"]
    writers, peers = {}, {}

    def serve(repo, suffix=""):
        writers[repo] = Popen(["./tests/suite", "serve" + suffix, repo])

        def running():
            assert writers[repo].poll() is None
            return run(["./gitrope", "status", repo], capture_output=True).returncode == 0

        eventually(running)

    def start(repo, *targets):
        with repo.with_suffix(".log").open("w") as out:
            peers[repo] = Popen(["./gitrope", "antimatter", repo, *targets], stdout=out)

    def state(repo):
        lines = repo.with_suffix(".log").read_text().splitlines()
        return lines[-1] if lines else ""

    def wait(repo, links, fissures, paired, events):
        expected = (f"links={links} fissures={fissures} paired={paired} "
                    f"component=acked events={events} heads=")
        try:
            eventually(lambda: expected in state(repo))
        except AssertionError:
            print("Expected", repo, expected, "got", state(repo))
            raise
        assert peers[repo].poll() is None
        assert state(repo).split("heads=")[1] == gitrope("op-heads", repo).replace("\n", ",")
        return state(repo).split()[0]

    try:
        gitrope("init", a)
        run(["./tests/suite", "base", a], check=True)
        for repo in [b, c]:
            run(["git", "clone", "-q", "--bare", "--no-local", a, repo], check=True)
        for repo in repos:
            serve(repo, repo.name.upper())
        start(a, b)
        start(b, c)
        start(c)
        ids = [wait(repo, degree, 0, 0, 15) for repo, degree in zip(repos, [1, 2, 1])]
        assert len(set(ids)) == 3
        assert len({gitrope("op-heads", r) for r in repos}) == 1
        assert all("pending=3 " in gitrope("status", r) for r in repos)
        assert run(["./gitrope", "antimatter", a], capture_output=True).returncode
        # Stop C's agent, leaving its socket open. Import another edit
        # into A. B can receive it but cannot acknowledge on C's behalf.
        d = tmp / "d"
        run(["git", "clone", "-q", "--bare", "--no-local", a, d], check=True)
        serve(d, "D")
        peers[c].send_signal(signal.SIGSTOP)
        gitrope("stream", a, d)
        eventually(lambda: "events=16 " in state(b))
        time.sleep(.4)
        for r in (a, b):
            assert "component=waiting events=16 " in state(r)
        assert "events=15 " in state(c)
        peers[c].send_signal(signal.SIGCONT)
        for repo, degree in zip(repos, [1, 2, 1]):
            wait(repo, degree, 0, 0, 16)
        # A partial frame must neither create a link nor stall the other peers.
        with socket.socket(socket.AF_UNIX) as bad:
            address = a / "gitrope.am.sock"
            if sys.platform == "darwin":
                st = a.stat()
                address = f"/private/tmp/git-collab-{os.geteuid()}/a6-{st.st_dev:x}-{st.st_ino:x}"
            bad.connect(str(address))
            bad.sendall(b"GAP")
            stop(peers[b])
            wait(a, 0, 1, 0, 16)
            wait(c, 0, 1, 0, 16)
        # Reopen the WAL and author changes in each partition. Two full
        # pages ensure the receiver asks for a continuation across commits.
        for repo in (a, c):
            stop(peers[repo])
            stop(writers[repo])
            gitrope("check", repo)
        for letter in (b"x", b"y"):
            gitrope("splice", a, "/note", "0", "0", data=letter * (1024 * 1024))
        gitrope("splice", c, "/note", "0", "0", data=b"z")
        serve(a)
        serve(c)
        start(a, c)
        start(c)
        for repo in (a, c):
            wait(repo, 1, 2, 0, 19)
        # B restarts with two live links in its durable ledger. It reaches A
        # via C as well as directly. Both fissure pairs must heal everywhere.
        start(b, c, a)
        for repo, identity in zip(repos, ids):
            assert wait(repo, 2, 0, 2, 19) == identity
        assert len({gitrope("op-heads", r) for r in repos}) == 1
        for proc in peers.values():
            proc.terminate()
        for proc in peers.values():
            assert proc.wait(timeout=5) == 0
        for proc in writers.values():
            stop(proc)
        assert len({gitrope("tree", r) for r in repos}) == 1
        # A damaged ledger must never silently mint a fresh identity.
        serve(a)
        ledger = a / "gitrope.am"
        ledger.write_bytes(ledger.read_bytes()[:-1])
        result = run(["./gitrope", "antimatter", a], capture_output=True, timeout=3)
        assert result.returncode and b"Bad message" in result.stderr
        print("ok  Antimatter chain, stalled leaf, bridge crash, offline pages, triangle heal and cold replay")
    finally:
        for proc in [*peers.values(), *writers.values()]:
            stop(proc)


with tempfile.TemporaryDirectory() as directory:
    exercise(Path(directory))
