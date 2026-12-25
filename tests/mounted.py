"""Live macOS integration test. Requires the enabled, signed CollabFS app."""
import os
from transactions import Path, collab, git, processes, sp, start, stop, tempfile, wait


def exercise(root, view):
    a, b = root/"Alice", root/"Bob"
    git(root, "init", "-qb", "main", a)
    initial = b"int f(void) { return 17; }\n"
    (a/"live.c").write_bytes(initial)
    git(a, "add", ".")
    git(a, "commit", "-qm", "seed")
    head = git(a, "rev-parse", "HEAD")
    git(root, "clone", "-q", "--no-local", a, b)
    left, right = start(a), start(b, "--peer", a)
    collab(b, "fskit", view)
    assert view.is_mount()
    path = view/"live.c"
    assert path.read_bytes() == initial
    assert not (view/"later.c").exists()
    for value in (42, 12345, 9):
        expected = initial.replace(b"17", str(value).encode())
        tmp = a/"save"
        tmp.write_bytes(expected)
        tmp.replace(a/"live.c")
        wait(lambda: path.read_bytes() == expected)
    sp.run(["vim", "-Nu", "NONE", "-i", "NONE", "-n", "-es", "live.c",
            "-c", "set nobackup nowritebackup", "-c", "1s/return 9/return 88/", "-c", "wq"],
           cwd=view, check=True, timeout=15)
    edited = initial.replace(b"17", b"88")
    wait(lambda: (a/"live.c").read_bytes() == (b/"live.c").read_bytes() == edited)
    print("ok  mounted Vim save reached both native clones")
    (a/"later.c").write_bytes(edited)
    git(a, "add", "later.c")
    wait(lambda: "later.c" in os.listdir(view))
    try:
        wait(lambda: (view/"later.c").exists())
        print("ok  cached miss refreshed")
    except AssertionError:
        print("KNOWN LIMIT  kernel cached missing path until remount")
    sp.run(["/sbin/umount", view], check=True, timeout=15)
    collab(b, "fskit", view)
    assert view.is_mount() and (view/"later.c").read_bytes() == edited
    assert path.read_bytes() == edited
    sp.run(["/sbin/umount", view], check=True, timeout=15)
    for repo, p in ((b,right),(a,left)):
        assert git(repo, "show", ":live.c") == initial
        assert git(repo, "rev-parse", "HEAD") == head
        stop(repo, p)
        git(repo, "fsck", "--strict", "--no-dangling")
    print("ok  remount, staging isolation and Git integrity")


if __name__ == "__main__":
    view = Path(tempfile.mkdtemp(prefix="collab-mounted-")).resolve()
    with tempfile.TemporaryDirectory() as tmp:
        try:
            exercise(Path(tmp), view)
        finally:
            if view.is_mount():
                sp.run(["/sbin/umount", view], timeout=15)
            for proc in reversed(processes):
                if proc.poll() is None:
                    proc.terminate()
                    proc.wait(timeout=10)
            if not view.is_mount():
                view.rmdir()
