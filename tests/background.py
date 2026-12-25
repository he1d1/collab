"""Both launchers exit before approval. Exercise the background session lifecycle."""
import os
import re
import subprocess as sp
import sys
import tempfile
import time
from pathlib import Path
from transactions import git, wait

binpath = os.environ.get("TEST_COLLAB", "git-collab")


def run(repo, *args, data=None, fail=False):
    p = sp.run([binpath,*args], cwd=repo, capture_output=True, input=data,
               start_new_session=True, timeout=8)
    assert bool(p.returncode) == fail, (args, p.stderr[-400:])
    return p.stdout


def status(repo):
    return sp.run([binpath,"status"], cwd=repo, capture_output=True, timeout=4).stdout


def request(repo):
    wait(lambda: b"request=" in status(repo))
    return re.search(rb"request=([0-9a-f]{32}) ", status(repo))[1].decode()


def exercise(root):
    a,b = root/"host checkout",root/"guest"
    git(root,"init","-qb","main",a)
    (a/"file").write_bytes(b"base")
    git(a,"add",".")
    git(a,"commit","-qm","base")
    git(root,"clone","-q","--no-local",a,b)
    head = git(a,"rev-parse","HEAD")
    srv = sp.Popen([sys.executable,"tools/rendezvous.py","--port","0"], stdout=sp.PIPE)
    try:
        assert not run(b)
        assert b"background=local" in status(b)
        run(b,"stop")
        wait(lambda:not status(b))
        url = "ws://127.0.0.1:"+srv.stdout.readline().split()[1].decode()
        url = os.environ.get("TEST_SIGNAL", url)
        git(a,"config","collab.signaling",url)
        run(b, "join", "-", data=b"invalid\n", fail=True)
        link = run(a)
        assert link.startswith(b"http") and run(a,"invite")==link
        run(a, "start", fail=True)
        run(b,"join","-",data=link)
        guest = request(b)
        assert b"key=" + link.strip().rsplit(b".", 2)[1] + b" " in status(b)
        run(b, "approve", "0"*32, fail=True)
        run(b, "approve", guest)
        host = request(a)
        assert b"key=" + run(b, "id").strip() + b" " in status(a)
        run(a, "approve", host)
        wait(lambda: all(b"sync=acked" in status(r) for r in (a,b)))
        run(a,"invite",fail=True)
        run(a,"approve",host,fail=True)
        print("ok  detached start, join, two approvals, stale token refused")
        run(a,"pause")
        time.sleep(.5)
        (a/"file").write_bytes(b"paused")
        run(a,"barrier")
        time.sleep(.6)
        assert (b/"file").read_bytes()==b"base"
        run(a,"resume")
        wait(lambda:(b/"file").read_bytes()==b"paused")
        (b/"file").write_bytes(b"reply")
        wait(lambda:(a/"file").read_bytes()==b"reply")
        for r in b,a:
            assert git(r,"show",":file")==b"base" and git(r,"rev-parse","HEAD")==head
            run(r,"stop")
            wait(lambda:not status(r))
            git(r,"fsck","--strict","--no-dangling")
        print("ok  pause, resume, bidirectional edits, clean stop and fsck")
        git(b,"restore","file")
        git(a,"restore","file")
        link = run(a,"start")
        run(b,"join","-",data=link)
        run(b,"decline",request(b))
        wait(lambda:not status(b))
        run(a,"stop")
        wait(lambda:not status(a))
        print("ok  guest decline left checkout untouched")
        link = run(a,"start")
        run(b,"join","-",data=link)
        request(b)
        run(b,"stop")
        wait(lambda:not status(b))
        run(a,"stop")
        wait(lambda:not status(a))
        assert not git(b,"status","--porcelain")
        print("ok  local default and cancellation during guest approval")
    finally:
        for r in (a,b):
            if status(r):
                sp.run([binpath,"stop"], cwd=r, capture_output=True, timeout=5)
        srv.terminate()
        srv.wait(timeout=5)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        exercise(Path(tmp))
