"""Seeded, real-daemon partitions with transactions, cancellation and compaction."""
import argparse
import random
import tempfile
import time
from pathlib import Path
from transactions import collab, git, last, processes, start, stop, wait


def exercise(root, seed, steps, offline):
    rng = random.Random(seed)
    repos = [root / name for name in ("writer", "left", "right", "late", "fallback")]
    a, b, c, d, e = repos
    git(root, "init", "-qb", "main", a)
    (a / "src").mkdir()
    for f in ("x", "y"):
        (a / "src" / f).write_text("base")
    git(a, "add", ".")
    git(a, "commit", "-qm", "base")
    for repo in repos[1:]:
        git(root, "clone", "-q", "--no-local", a, repo)
    payload = root / "payload"
    writer = start(a)
    for i in range(66):
        collab(a, "splice", "/src/x", "0", "1", data=bytes([65 + i % 26]))
    collab(a, "compact")
    common = last(a)
    for repo in (b, c):
        p = start(repo, "--peer", a)
        wait(lambda: (repo / "src/x").read_bytes() == (a / "src/x").read_bytes())
        assert "installed checkpoint" in (root / (repo.name + ".log")).read_text()
        stop(repo, p)
    start_time = time.monotonic()
    peers = [writer, start(b), start(c)]
    # Concurrent cancellation of the same replacement.
    for repo in (b, c):
        collab(repo, "undo", common)
    for i in range(steps):
        repo = rng.choice(repos[:3])
        path = rng.choice(("src/x", "src/y"))
        size = (repo / path).stat().st_size
        offset = rng.randrange(size + 1)
        remove = rng.randrange(min(2, size - offset) + 1)
        data = rng.randbytes(rng.randint(1, 6))
        if rng.random() < .35:
            payload.write_bytes(data)
            collab(repo, "batch", "/" + path, str(offset), str(remove), payload,
                   "/src/y", "0", "0", payload)
        else:
            collab(repo, "splice", "/" + path, str(offset), str(remove), data=data)
        if rng.random() < .22:
            collab(repo, "undo", last(repo))
        if i % 9 == 0:
            collab(repo, "compact")
        if i % 27 == 10:
            idx = repos.index(repo)
            peers[idx].kill()
            peers[idx].wait(timeout=5)
            peers[idx] = start(repo)
    time.sleep(max(0, offline - (time.monotonic() - start_time)))
    for repo, p in zip(repos, peers):
        stop(repo, p)
    logs = [collab(r, "log").splitlines() for r in repos[:3]]
    ids = {row.split()[0] for log in logs for row in log}
    peers = [start(a), start(b, "--peer", a), start(c, "--peer", b)]
    wait(lambda: all(len(collab(r, "log").splitlines()) == len(ids) for r in repos[:3]))
    merged = collab(a, "log")
    assert all(collab(r, "log") == merged for r in (b, c))
    assert {row.split()[0] for row in merged.splitlines()} == ids
    collab(b, "compact")
    git(e, "config", "collab.bootstrap", "false")
    for repo in (d, e):
        peers.append(start(repo, "--peer", b))
        wait(lambda: collab(repo, "log") == merged)
    assert "installed checkpoint" in (root / "late.log").read_text()
    assert "installed checkpoint" not in (root / "fallback.log").read_text()
    # Native atomic save in a watched subdirectory after the merge.
    replacement = root / "new"
    replacement.write_bytes(b"editor-save")
    replacement.replace(d / "src/y")
    wait(lambda: all((r / "src/y").read_bytes() == b"editor-save" for r in repos))
    target = collab(d, "view")
    assert all(collab(r, "view") == target for r in repos)
    for repo, p in reversed(list(zip(repos, peers))):
        stop(repo, p)
    for repo in repos:
        for cache in (repo / ".git/collab").glob("*.git/state-*"):
            cache.write_bytes(b"force full replay")
    for path in ("/src/x", "/src/y"):
        expected = (d / path[1:]).read_bytes().strip()
        assert all(collab(r, "travel", "--live", "--cat", path) == expected for r in repos)
    print(f"ok  partition seed={seed} operations={len(ids)} peers=5 offline>={offline}s tree={target.decode()}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--seed", type=int, default=713)
    parser.add_argument("--steps", type=int, default=48)
    parser.add_argument("--offline", type=int, default=0)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        try:
            exercise(Path(tmp), args.seed, args.steps, args.offline)
        except BaseException:
            for log in Path(tmp).glob("*.log"):
                print(log.name, log.read_text(errors="replace")[-650:])
            raise
        finally:
            for p in processes:
                if p.poll() is None:
                    p.terminate()
                    p.wait(timeout=10)
