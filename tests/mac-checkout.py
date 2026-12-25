"""Exercise ordinary checkouts on macOS, including case-folding APFS."""
from pathlib import Path
import subprocess as sp
import tempfile
from transactions import collab, git, processes, start, stop, wait


def exercise(root):
    # Both Git directory paths exceed sockaddr_un.sun_path.
    folder = root / ("deep-" * 24)
    folder.mkdir()
    a, b = folder / "Alice", folder / "Bob"
    git(folder, "init", "-qb", "main", a)
    name = "café/日本語.txt"
    (a / name).parent.mkdir()
    (a / name).write_text("seed")
    (a / ".gitignore").write_text("private\n")
    git(a, "add", ".")
    git(a, "commit", "-qm", "seed")
    git(folder, "clone", "-q", "--no-local", a, b)
    left = start(a, "--untracked")
    right = start(b, "--peer", a)
    (a / "private").write_text("local")
    (folder / "replacement").write_text("atomic")
    (folder / "replacement").replace(a / name)
    collab(a, "barrier")
    wait(lambda: (b / name).read_text() == "atomic")
    assert not (b / "private").exists()
    (b / name).chmod(0o755)
    wait(lambda: (a / name).stat().st_mode & 0o111)
    stop(b, right)
    stop(a, left)
    print("ok  long socket paths, Unicode, ignored files, atomic save and executable mode")
    # A differently spelled name must not silently become a private file.
    repo = root / "alias"
    git(root, "init", "-qb", "main", repo)
    (repo / "Note").write_text("seed")
    git(repo, "add", "Note")
    git(repo, "commit", "-qm", "seed")
    if (repo / "note").exists():
        (repo / "Note").rename(repo / "note")
        (repo / "note").write_text("private")
        result = sp.run(["git-collab", "daemon"], cwd=repo, capture_output=True, timeout=5)
        assert result.returncode and b"aliases" in result.stderr, result.stderr
        assert (repo / "note").read_text() == "private"
        print("ok  case alias refused without overwriting the local file")


with tempfile.TemporaryDirectory() as tmp:
    try:
        exercise(Path(tmp))
    finally:
        for proc in processes:
            if proc.poll() is None:
                proc.terminate()
                proc.wait(timeout=10)
