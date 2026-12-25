"""M17 editor and Git transitions on disposable copies of Collab's own source."""
from pathlib import Path
import shutil
import subprocess as sp
import tempfile

from transactions import collab, git, processes, start, stop, wait


def guarded(repo, *args):
    return collab(repo, "git", *args)


def exercise(root):
    seed, a, b = [root / name for name in ("seed", "Alice", "Bob")]
    git(root, "init", "-qb", "main", seed)
    src = seed / "src"
    src.mkdir()
    for pattern in ("*.h", "*.c"):
        for f in Path("src").glob(pattern):
            shutil.copyfile(f, src / f.name)
    note = Path("src/main.c")
    base = (seed / note).read_bytes()
    (seed / "topic").write_text("original\n")
    git(seed, "add", ".")
    git(seed, "commit", "-qm", "base")
    git(seed, "checkout", "-qb", "feature")
    (seed / "topic").write_text("feature\n")
    git(seed, "commit", "-qam", "feature")
    git(seed, "checkout", "-qb", "side", "main")
    (seed / "merged").write_text("side branch\n")
    git(seed, "add", "merged")
    git(seed, "commit", "-qm", "side")
    git(seed, "checkout", "-qb", "conflict", "main")
    (seed / "topic").write_text("other\n")
    git(seed, "commit", "-qam", "other")
    git(seed, "checkout", "-q", "main")
    for repo in a, b:
        git(root, "clone", "-q", "--no-local", seed, repo)
    head = git(a, "rev-parse", "HEAD")
    left = start(a)
    right = start(b, "--peer", a)

    def synced(path, expected):
        wait(lambda: (b/path).read_bytes() == expected)
        assert (a/path).read_bytes() == expected

    if shutil.which("vim"):
        sp.run(["vim", "-Nu", "NONE", "-i", "NONE", "-n", "-es", str(note),
                "-c", "call append(0, '/* Vim */')", "-c", "wq"], cwd=a, check=True, timeout=15)
        synced(note, b"/* Vim */\n" + base)
        print("ok  Vim saved src/main.c")
    else:
        print("skip  vim unavailable")
    # Exercise atomic replacement, in-place overwrite and a burst of editor saves.
    tmp = (a/note).with_suffix(".tmp")
    for i in range(40):
        tmp.write_bytes(f"/* save {i:02} */\n".encode()+base)
        tmp.replace(a/note)
    synced(note, b"/* save 39 */\n"+base)
    git(a, "add", note)
    with (a/note).open("r+b") as f:
        f.write(b"/* save 40 */")
    synced(note, b"/* save 40 */\n"+base)
    formatter = shutil.which("clang-format")
    if not formatter and shutil.which("xcrun"):
        formatter = sp.run(["xcrun", "--find", "clang-format"], capture_output=True,
                           text=True).stdout.strip()
    if formatter:
        sp.run([formatter, "-style=LLVM", "-i", str(note)], cwd=a, check=True, timeout=15)
        formatted = (a/note).read_bytes()
        assert formatted != b"/* save 40 */\n"+base
        synced(note, formatted)
        print("ok  clang-format rewrote a tracked C file")
    else:
        print("skip  clang-format unavailable")
    assert git(a, "show", ":src/main.c") == b"/* save 39 */\n"+base
    assert git(b, "show", ":src/main.c") == base
    assert not (b/"src/main.tmp").exists()
    print("ok  rapid atomic saves, same-size write, temporary files and independent staging")

    # Hold Git across a temporary detached HEAD and a deliberately transient file.
    git(a, "config", "alias.intermediate",
        "!git checkout -q --detach HEAD && echo transient > topic && "
        "echo ready && read go && git checkout -q -- topic && git checkout -q main")
    child = sp.Popen(["git-collab", "git", "intermediate"], cwd=a, stdin=sp.PIPE, stdout=sp.PIPE)
    processes.append(child)
    assert child.stdout.readline() == b"ready\n"
    wait(lambda: b"busy=1" in collab(a, "status"))
    assert (b/"topic").read_text() == "original\n"
    collab(a, "barrier", fail=True)
    child.communicate(b"go\n", timeout=10)
    assert child.returncode == 0
    collab(a, "barrier")
    assert (b/"topic").read_text() == "original\n"
    print("ok  temporary detached HEAD and intermediate checkout held behind the guard")

    current = (a/note).read_bytes()
    guarded(a, "stash", "push", "-q")
    synced(note, base)
    assert not git(b,"stash","list")
    guarded(a,"stash","pop","--index","-q")
    synced(note, current)
    assert git(a,"show",":src/main.c") == b"/* save 39 */\n"+base
    guarded(a, "reset", "--hard", "-q", "HEAD")
    synced(note, base)
    tree = collab(a, "view")
    collab(a, "splice", "/missing", "end", "0", data=b"invalid", fail=True)
    collab(a, "splice", "/src/main.c", "end", "1", data=b"invalid", fail=True)
    assert not (a / "missing").exists()
    assert collab(a, "view") == tree
    (a/note).write_bytes(b"/* commit */\n"+base)
    guarded(a, "commit", "-qam", "local")
    synced(note, b"/* commit */\n"+base)
    collab(a, "splice", "/src/main.c", "end", "0", tree, data=b"stale", fail=True)
    guarded(a, "rebase", "origin/feature")
    synced("topic", b"feature\n")
    guarded(a, "merge", "--no-edit", "origin/side")
    wait(lambda: (b / "merged").exists())
    synced("merged", b"side branch\n")
    assert len(git(a, "rev-list", "--parents", "-1", "HEAD").split()) == 3
    # Conflicting merge must not publish conflict markers or advance the peer.
    collab(a, "git", "merge", "--no-edit", "origin/conflict", fail=True)
    assert b"<<<<<<<" in (a/"topic").read_bytes()
    wait(lambda: b"busy=1" in collab(a, "status"))
    collab(a, "barrier", fail=True)
    assert (b/"topic").read_bytes() == b"feature\n"
    git(a,"merge","--abort")
    collab(a,"barrier")
    assert git(b,"rev-parse","HEAD") == head
    assert git(b,"show",":topic") == b"original\n"
    assert collab(a,"view") == collab(b,"view")
    print("ok  stash/pop, reset, commit, rebase, merge conflict and abort")
    guarded(a, "checkout", "-qb", "elsewhere")
    assert left.wait(timeout=8) != 0
    (a/note).write_bytes(b"private branch\n")
    assert (b/note).read_bytes() == b"/* commit */\n"+base
    stop(b,right)
    for repo in a,b:
        git(repo, "fsck", "--strict", "--no-dangling")
    print("ok  branch switch stopped the pinned daemon, private edits stayed local")
    original = (b/note).read_bytes()
    (root/"link").hardlink_to(b/note)
    res = sp.run(["git-collab","daemon"], cwd=b, capture_output=True, timeout=10)
    assert res.returncode and (root/"link").read_bytes() == original
    print("ok  persistent hard links still refused")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder)
        try:
            exercise(root)
        except BaseException:
            for log in root.glob("*.log"):
                print(log.name, log.read_text(errors="replace")[-650:])
            raise
        finally:
            for p in reversed(processes):
                if p.poll() is None:
                    p.terminate()
                    p.wait(timeout=10)
