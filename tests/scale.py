"""Synthetic history, real checkpoint transport, return edit and cold restart."""
import argparse
import json
import os
import sys
import re
import subprocess as sp
import tempfile
from pathlib import Path
from time import monotonic, sleep
from transactions import collab, git, processes, start, stop


def rss(proc, key="VmRSS"):
    if sys.platform == "darwin":
        # ps reports current RSS in KiB. No /proc high-water mark on macOS.
        if key == "VmHWM":
            return None
        return int(sp.check_output(["ps", "-o", "rss=", "-p", str(proc.pid)]))
    for line in Path(f"/proc/{proc.pid}/status").read_text().splitlines():
        if line.startswith(key + ":"):
            return int(line.split()[1])
    raise AssertionError(key)


def verify_cache(repo, count, expected):
    cache = next((repo / "collab").glob(f"*.git/state-{count}-*"))
    data = cache.read_bytes()
    assert data.startswith(b"GCS4")

    def check(prefix):
        read = sp.run(["git-collab", "travel", "--live", "--cat", "/note"], cwd=repo,
                      capture_output=True, check=True, env=dict(os.environ, GIT_COLLAB_TRACE="1"))
        assert read.stdout == expected and f"archive prefix={prefix} ".encode() in read.stderr, read

    check(count)
    for bad in (data[:-5], data[:-1] + bytes([data[-1] ^ 1]), data + b"trailing"):
        cache.write_bytes(bad)
        check(0)
    cache.write_bytes(data)
    check(count)


def run(root, count):
    a, b = root / "source.git", root / "receiver.git"
    for repo in a, b:
        git(root, "init", "-q", "--bare", "-b", "main", repo)
    values = json.loads(sp.check_output(["tests/scale", a, str(count)], timeout=600))
    writer = start(a, binary=args.source_binary)
    if args.compact_source:
        # Isolate the checkpoint transfer from the earlier undo replay.
        collab(a, "compact")
        stop(a, writer)
        writer = start(a, binary=args.source_binary)
        values["compacted_source"] = True
    expected = collab(a, "view")
    values.update(source_before_join_kib=rss(writer), source_prejoin_peak_kib=rss(writer, "VmHWM"))
    begin = monotonic()
    reader = start(b, "--peer", a, binary=args.receiver_binary)
    log = root / "receiver.git.log"
    until = begin + 180
    while True:
        received = re.search(r"installed checkpoint operations=(\d+) bytes=(\d+) replayed=0",
                             log.read_text())
        if received:
            break
        assert reader.poll() is None and monotonic() < until, log.read_text()[-1000:]
        sleep(.01)
    assert int(received[1]) == count + 1 and collab(b, "view") == expected
    values.update(join_s=round(monotonic() - begin, 4), checkpoint_bytes=int(received[2]))
    collab(b, "splice", "/note", "0", "0", data=b"!")
    expected = collab(b, "view")
    while collab(a, "view") != expected:
        assert monotonic() < until
        sleep(.01)
    values.update(source_peak_kib=rss(writer, "VmHWM"), receiver_peak_kib=rss(reader, "VmHWM"),
                  source_after_join_kib=rss(writer), receiver_after_join_kib=rss(reader))
    stop(b, reader)
    stop(a, writer)
    final = b"!" + bytes([97+(count-2)%26])
    assert collab(b, "travel", "--live", "--cat", "/note") == final
    if args.check_cache:
        verify_cache(b, count+1, final)
    git(next((b/"collab").glob("*.git")), "fsck", "--no-dangling")
    print(json.dumps(values))


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--operations", type=int, default=1000000)
    parser.add_argument("--check-cache", action="store_true")
    parser.add_argument("--compact-source", action="store_true",
                        help="compact after undo and restart before measuring the join")
    parser.add_argument("--source-binary", default="git-collab")
    parser.add_argument("--receiver-binary", default="git-collab")
    args = parser.parse_args()
    if args.check_cache and args.operations < 16384:
        parser.error("block cache checks require at least 16384 operations")
    if args.operations < 64:
        parser.error("the checkpoint path requires 64 or more records")
    with tempfile.TemporaryDirectory() as tmp:
        try:
            run(Path(tmp), args.operations)
        finally:
            for p in reversed(processes):
                if p.poll() is None:
                    p.terminate()
                    p.wait(timeout=60)
