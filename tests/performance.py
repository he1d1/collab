"""Run in an isolated repository. Print portable JSON timings, no speed assertions."""
import argparse
import json
import math
import os
import sys
from pathlib import Path
import subprocess as sp
import tempfile
import time

os.environ.update(GIT_CONFIG_GLOBAL="/dev/null", GIT_CONFIG_NOSYSTEM="1",
                  GIT_AUTHOR_NAME="Bench", GIT_AUTHOR_EMAIL="bench@example.org",
                  GIT_COMMITTER_NAME="Bench", GIT_COMMITTER_EMAIL="bench@example.org")
clock = time.perf_counter


def git(repo, *args):
    return sp.check_output(["git", "-C", repo, *args])


def command(repo, *args, data=None):
    return sp.check_output([binary, *args], cwd=repo, input=data)


def wait(predicate, timeout=180, delay=.001):
    end = clock() + timeout
    while not predicate():
        assert clock() < end, "operation timed out"
        time.sleep(delay)


def launch(repo, *args):
    with (repo.parent / (repo.name + ".log")).open("ab") as log:
        p = sp.Popen([binary, "daemon", *args], cwd=repo, stderr=log, stdout=log)
    procs.append((repo, p))
    def ready():
        assert p.poll() is None, "daemon exited"
        return not sp.run([binary, "status"], cwd=repo, capture_output=True).returncode
    wait(ready, delay=.02)
    return p


def rss(p, key="VmHWM:"):
    if sys.platform == "darwin":
        return None  # no /proc high-water mark
    for line in Path(f"/proc/{p.pid}/status").read_text().splitlines():
        if line.startswith(key):
            return int(line.split()[1])


def stats(values):
    def q(t):
        return round(sorted(values)[math.ceil(len(values) * t) - 1] * 1000, 2)
    return {"median_ms": q(.5), "p95_ms": q(.95), "max_ms": q(1)}


def bench(root):
    a, b = root / "a", root / "b"
    git(root, "init", "-qb", "main", a)
    for i in range(args.files):
        folder = a / str(i // 100)
        folder.mkdir(exist_ok=True)
        (folder / str(i)).write_bytes(b"x" * 256)
    git(a, "add", ".")
    git(a, "commit", "-qm", "base")
    git(root, "clone", "-q", "--no-local", a, b)
    start = clock()
    writer = launch(a)
    startup = clock() - start
    receiver = launch(b, "--peer", a)
    local, remote = [], []
    for i in range(args.samples + 1):
        if i and args.pause_ms:
            time.sleep(args.pause_ms / 1000)
        byte = bytes([65 + i % 26])
        start = clock()
        if args.native:
            # An editor typically writes a sibling and renames it over the target.
            # Rotate through the tree and alternate authors on every save.
            src, dst = (a, b) if i % 2 == 0 else (b, a)
            j = (i * 97) % args.files
            path = Path(str(j // 100)) / str(j)
            payload = f"{i:016d}".encode() + b"x" * 240
            tmp = (src/path).with_suffix(".tmp")
            tmp.write_bytes(payload)
            tmp.replace(src/path)
        else:
            command(a, "splice", "/0/0", "0", "1", data=byte)
        ack = clock()
        if args.native:
            wait(lambda: (dst/path).read_bytes() == payload, timeout=30)
        else:
            wait(lambda: (b / "0/0").read_bytes()[:1] == byte)
        if i:
            remote.append(clock() - start)
            local.append(ack - start)
    assert command(a, "view") == command(b, "view")
    start = clock()
    command(a, "compact")
    pause = clock() - start
    return dict(workload="alternating-atomic-save" if args.native else "splice",
                files=args.files, samples=args.samples, pause_ms=args.pause_ms,
                seed_ms=round(startup * 1000, 2),
                local=stats(local), peer=stats(remote), compact_ms=round(pause * 1000, 2),
                writer_peak_kib=rss(writer), reader_peak_kib=rss(receiver))


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--native", action="store_true")
    parser.add_argument("--pause-ms", type=int, default=0,
                        help="idle time between edits, excluded from timings")
    parser.add_argument("--files", type=int, default=1000)
    parser.add_argument("--samples", type=int, default=30)
    parser.add_argument("--binary", type=Path, default=Path("git-collab"))
    args = parser.parse_args()
    if args.files < 1 or args.samples < 1 or args.pause_ms < 0:
        parser.error("files and samples must be positive, pause must be non-negative")
    binary = args.binary.resolve()
    procs = []
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        try:
            print(json.dumps(bench(root)))
        except BaseException:
            for log in root.glob("*.log"):
                print(log.name, log.read_text()[-800:])
            raise
        finally:
            for repo, p in reversed(procs):
                if p.poll() is None:
                    try:
                        sp.run([binary, "stop"], cwd=repo, capture_output=True, check=True)
                    except (OSError, sp.CalledProcessError):
                        p.terminate()
                    p.wait(timeout=30)
