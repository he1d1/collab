"""Manual GUI test. Open the two printed paths and follow the prompts."""
import subprocess as sp
import sys
import tempfile
import time
from pathlib import Path

from transactions import collab, git, processes, start, stop

ROOT = Path.cwd()


def wait(test):
    until = time.monotonic()+1200
    while not test():
        if time.monotonic() > until:
            raise TimeoutError("editor smoke test timed out")
        if any(p.poll() is not None for p in processes[-2:]):
            raise RuntimeError("connector stopped")
        time.sleep(.05)


def exercise(root):
    a, b = root/"Alice", root/"Bob"
    git(root,"init","-qb","main",a)
    original = b"int answer(void) { return 0; }\n"
    (a/"live.c").write_bytes(original)
    git(a,"add","live.c")
    git(a,"commit","-qm","seed")
    git(root,"clone","-q","--no-local",a,b)
    head = git(a,"rev-parse","HEAD")
    daemons = [start(a),start(b)]
    srv = sp.Popen([sys.executable, "tools/rendezvous.py", "--port", "0"], stdout=sp.PIPE)
    processes.append(srv)
    url = "ws://127.0.0.1:"+srv.stdout.readline().split()[1].decode()
    with (root/"rtc.log").open("ab") as log:
        for repo, peer in ((a,b),(b,a)):
            processes.append(sp.Popen(["git-collab","connect",collab(peer,"id"),url],
                                      cwd=repo, stdout=log, stderr=log))
    wait(lambda:(root/"rtc.log").read_bytes().count(b"authenticated direct channel open") >= 2)
    srv.terminate()
    srv.wait(timeout=5)
    print("WebRTC connected, signaling stopped.",flush=True)
    for editor, repo in (("VS Code",a),("Zed",b)):
        print(editor,repo/"live.c",flush=True)
    for repo, value in ((a,17),(b,42),(a,99)):
        expected = original.replace(b"0",str(value).encode())
        print(f"{repo.name}: change return to {value}, save",flush=True)
        wait(lambda: (repo/"live.c").read_bytes().strip() == expected.strip())
        wait(lambda: (a/"live.c").read_bytes() == (b/"live.c").read_bytes())
        assert (b/"live.c").read_bytes().strip() == expected.strip()
        assert collab(a,"view") == collab(b,"view")
        for r in a,b:
            assert git(r,"rev-parse","HEAD") == head
            assert git(r,"show",":live.c") == original
        print(f"ok  both files return {value}, both indexes and HEADs unchanged",flush=True)
    print("Close both test files, then press Enter to clean up.",flush=True)
    input()
    for p in processes[-2:]:
        p.terminate()
        p.wait(timeout=10)
    for r, p in zip((a,b),daemons):
        stop(r,p)
        git(r,"fsck","--strict","--no-dangling")
    print("ok  both Git repositories passed fsck")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="collab-editors-",dir="/tmp") as tmp:
        try:
            exercise(Path(tmp).resolve())
        finally:
            for child in reversed(processes):
                if child.poll() is None:
                    child.terminate()
                    child.wait(timeout=10)
