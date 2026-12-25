"""Partition, edit the same C function, reconnect and recover both histories."""
import shutil
import signal
from transactions import Path, collab, git, last, processes, sp, start, stop, tempfile, wait


def save(path, data):
    tmp = path.with_suffix(".tmp")
    tmp.write_bytes(data)
    tmp.replace(path)


def exercise(root):
    a, b = root/"Alice", root/"Bob"
    git(root, "init", "-qb", "main", a)
    code = b"int add(int a,int b){return a+b;}\n"
    for name in ("math.c", "move.c", "delete.c"):
        (a/name).write_bytes(code)
    git(a, "add", ".")
    git(a, "commit", "-qm", "base")
    git(root, "clone", "-q", "--no-local", a, b)
    head = git(a, "rev-parse", "HEAD")
    left, right = start(a), start(b)
    formatter = shutil.which("clang-format")
    if not formatter and shutil.which("xcrun"):
        formatter = sp.run(["xcrun", "--find", "clang-format"], text=True,
                           capture_output=True).stdout.strip()
    formatted = (sp.check_output([formatter, "-style=LLVM"], input=code) if formatter else
                 b"int add(int a, int b) { return a + b; }\n")
    changed = code.replace(b"a+b", b"a+b+42")
    save(a/"math.c", formatted)
    save(b/"math.c", changed)
    versions = []
    for r, data in ((a, formatted), (b, changed)):
        collab(r, "barrier")
        versions.append((last(r), "/math.c", data))
    git(a, "add", "math.c")
    collab(a, "git", "mv", "move.c", "moved.c")
    (a/"delete.c").unlink()
    collab(a, "barrier")
    for name in ("move.c", "delete.c"):
        data = code + f"/* Bob {name} */\n".encode()
        save(b/name, data)
        collab(b, "barrier")
        versions.append((last(b), "/"+name, data))
    # Simulate abrupt power loss at both writers after their local barriers.
    for p in left, right:
        p.kill()
        p.wait(timeout=8)
    left, right = start(a), start(b, "--peer", a)
    wait(lambda: collab(a, "op-heads") == collab(b, "op-heads"))
    assert collab(a, "view") == collab(b, "view")
    for r in a, b:
        assert (r/"moved.c").read_bytes() == code
        assert (r/"math.c").read_bytes() == (a/"math.c").read_bytes()
        for op, name, data in versions:
            assert collab(r, "travel", op, "--cat", name) == data.strip(), (op, name)
        assert git(r, "rev-parse", "HEAD") == head
        assert git(r, "show", ":math.c") == (formatted if r == a else code)
    print("ok  concurrent formatter, function edit, rename and delete, both versions in history")
    right.send_signal(signal.SIGSTOP)
    try:
        save(a/"math.c", b"/* wake */\n"+formatted)
        collab(a, "barrier")
        assert (b/"math.c").read_bytes() != (a/"math.c").read_bytes()
    finally:
        right.send_signal(signal.SIGCONT)
    wait(lambda: (b/"math.c").read_bytes() == (a/"math.c").read_bytes())
    assert collab(a, "view") == collab(b, "view")
    for r, proc in ((b,right), (a,left)):
        stop(r, proc)
        git(r, "fsck", "--strict", "--no-dangling")
    print("ok  paused writer caught up after resume, private indexes intact")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        try:
            exercise(Path(tmp))
        finally:
            for p in processes:
                if p.poll() is None:
                    p.kill()
                    p.wait(timeout=5)
