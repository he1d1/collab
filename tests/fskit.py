"""Drive the native FSKit adapter directly without registering an extension."""
from transactions import Path, sp, tempfile, git, collab, start, stop, wait

with tempfile.TemporaryDirectory() as tmp:
    base = Path(tmp)
    a, b = base/"a", base/"b"
    git(base, "init", "-qb", "main", "seed")
    seed = base/"seed"
    for i in range(70):
        (seed/str(i)).write_bytes(b"base")
    git(seed, "add", ".")
    git(seed, "commit", "-qm", "initial")
    for repo in (a, b):
        git(base, "clone", "-q", "--no-local", seed, repo)
    head = git(seed, "rev-parse", "HEAD")
    running = []
    try:
        running.append((a, start(a)))
        running.append((b, start(b, "--peer", a)))
        blocked = base/"nonempty"
        blocked.mkdir()
        (blocked/"keep").write_text("keep")
        collab(a, "fskit", blocked, fail=True)
        assert (blocked/"keep").read_text() == "keep"
        collab(a, "fskit", a, fail=True)
        (b/"0").write_bytes(b"peer")
        wait(lambda: (a/"0").read_bytes() == b"peer")
        resource = Path(collab(a, "fskit").decode())
        sp.run(["tests/fskit", resource], check=True, timeout=30)
        for repo in (a, b):
            result = repo/"folder/result"
            wait(lambda: result.is_file() and result.read_bytes() == b"Mac\0FS")
            wait(lambda: not (repo/"0").exists() and not (repo/"temp").exists())
            assert git(repo, "rev-parse", "HEAD") == head
            assert not git(repo, "diff", "--cached")
            print("ok ", repo.name, "folder/result", result.read_bytes(), "HEAD and index unchanged")
    finally:
        for repo, proc in reversed(running):
            stop(repo, proc)
    assert not resource.exists()
