"""Cross-release operation envelopes, crash cuts, checkpoints and selective undo."""
import os
from pathlib import Path
import shutil
import subprocess as sp
import tempfile
import time

os.environ.update(PATH=str(Path.cwd())+":"+os.environ["PATH"], GIT_CONFIG_GLOBAL="/dev/null",
                  GIT_CONFIG_NOSYSTEM="1", GIT_AUTHOR_NAME="Tester", GIT_AUTHOR_EMAIL="t@example.org",
                  GIT_COMMITTER_NAME="Tester", GIT_COMMITTER_EMAIL="t@example.org")
processes = []


def git(repo, *args):
    return sp.check_output(["git", "-C", repo, *args])


def collab(repo, *args, data=None, fail=False):
    r = sp.run(["git-collab", *args], cwd=repo, input=data, capture_output=True)
    assert bool(r.returncode) == fail, (args, r.stderr, r.stdout[:160])
    return r.stdout.strip()


def wait(test):
    for _ in range(240):
        if test():
            return
        time.sleep(.05)
    raise AssertionError(f"timeout at {test.__code__.co_firstlineno}")


def start(repo, *args, binary="git-collab"):
    with (repo.parent / (repo.name+".log")).open("ab") as log:
        p = sp.Popen([binary, "daemon", *args], cwd=repo, stdout=log, stderr=log)
    processes.append(p)
    def ready():
        assert p.poll() is None, (repo.parent / (repo.name+".log")).read_text()[-1200:]
        return sp.run([binary,"status"], cwd=repo, capture_output=True).returncode == 0
    wait(ready)
    return p


def stop(repo,p):
    collab(repo,"stop")
    assert p.wait(timeout=10) == 0


def last(repo):
    return collab(repo,"log","--limit","1").split()[0].decode()


def exercise(root):
    a,b,headless=[root/n for n in ("a","b","archive.git")]
    git(root,"init","-qb","main",a)
    (a/"x").write_bytes(b"abc")
    (a/"y").write_bytes(b"def")
    git(a,"add",".")
    git(a,"commit","-qm","base")
    git(root,"clone","-q","--no-local",a,b)
    git(root,"clone","-q","--bare","--no-local",a,headless)
    git(a,"config","collab.author","Alice")
    git(b,"config","collab.author","Bob")
    payload=root/"payload"
    payload.write_bytes(b"XYZ")
    args=["batch","/x","0","3",payload,"/y","0","3",payload]
    # Only a full physical frame may become visible after recovery.
    p=start(headless)
    collab(headless,*args)
    p.kill()
    p.wait(timeout=10)
    wal=next((headless/"collab").glob("*.git/gitrope.wal"))
    raw=wal.read_bytes()
    assert raw[40:44]==b"GR04" and raw.count(b"GR01")==2
    for cut in (31, len(raw)//2,len(raw)-1,len(raw)):
        copy=root/f"crash-{cut}.git"
        shutil.copytree(headless,copy,ignore=shutil.ignore_patterns("*.sock"))
        (copy/wal.relative_to(headless)).write_bytes(raw[:cut])
        expect=(b"XYZ",b"XYZ") if cut==len(raw) else (b"abc",b"def")
        assert tuple(collab(copy,"travel","--live","--cat",f"/{f}") for f in "xy")==expect
    print("ok  SIGKILL and four journal boundaries show only complete transactions")
    p=start(a)
    original=collab(a,"log")
    collab(a,"batch","/x","0","3",payload,"/absent/no","0","0",payload,fail=True)
    assert original==collab(a,"log") and (a/"x").read_bytes()==b"abc"
    assert b"cached=4" in collab(a,"checkpoint")
    collab(a,*args)
    assert len(collab(a,"log").splitlines())==len(original.splitlines())+1
    batch=last(a)
    assert collab(a,"travel",batch,"--cat","/y")==b"XYZ"
    assert b"moves_released=2" in collab(a,"compact")
    collab(a,"undo",batch)
    assert (a/"x").read_bytes()==b"abc" and (a/"y").read_bytes()==b"def"
    collab(a,"undo",batch,fail=True)
    collab(a,"splice","/x","1","0",data=b"123")
    target=last(a)
    stop(a,p)
    trace=sp.run(["git-collab","travel",target,"--cat","/x"],cwd=a,
                 env=dict(os.environ,GIT_COLLAB_TRACE="1"),capture_output=True,check=True)
    assert trace.stdout==b"a123bc" and b"archive prefix=5" in trace.stderr and b"snapshot prefix=5" in trace.stderr,trace
    private=next((a/".git"/"collab").glob("*.git"))
    for f in private.glob("state-*"):
        f.write_bytes(b"broken cache")
    assert collab(a,"travel",target,"--cat","/x")==b"a123bc"
    p=start(a)
    assert collab(a,"read","/x")==b"a123bc"
    collab(a,"compact")
    print("ok  aborted batch, cold incremental replay, compacted undo and corrupt cache fallback")
    # A writer absent at compaction still refers to old tree and byte anchors.
    q=start(b)
    collab(b,"splice","/old","0","0",data=b"late")
    stop(b,q)
    q=start(b,"--peer",a)
    wait(lambda: (a/"old").exists() and (b/"x").read_bytes()==b"a123bc")
    collab(b,"splice","/x","2","0",data=b"*")
    wait(lambda:(a/"x").read_bytes()==b"a1*23bc")
    collab(a,"undo","--author","Alice")
    wait(lambda:(b/"x").read_bytes()==b"a*bc")
    assert (a/"old").read_bytes()==b"late"
    assert collab(a,"travel",target,"--cat","/x")==b"a123bc"
    collab(a,"splice","/y","1","1",data=b"")
    deleted=last(a)
    wait(lambda:(b/"y").read_bytes()==b"df")
    collab(b,"splice","/y","2","0",data=b"!")
    wait(lambda:(a/"y").read_bytes()==b"df!")
    collab(a,"compact")
    collab(a,"undo",deleted)
    wait(lambda:(b/"y").read_bytes()==b"def!")
    before=collab(a,"log")
    collab(a,"restore","HEAD")
    assert len(collab(a,"log").splitlines())==len(before.splitlines())+1
    wait(lambda: not (b/"old").exists() and (b/"x").read_bytes()==b"abc")
    collab(a,"restore","--undo")
    wait(lambda:(b/"old").exists() and (b/"x").read_bytes()==b"a*bc")
    stop(b,q)
    stop(a,p)
    assert collab(a,"log")==collab(b,"log")
    print("ok  late operations, insert and deletion undo preserve independent peer edits")
    # A limited peer receives ordinary records. A compound record must never
    # be silently converted to independent GR03 edits.
    new,old=root/"new",root/"old"
    for repo in (new,old):
        git(root,"clone","-q","--no-local",a,repo)
    git(old,"config","collab.recordVersion","3")
    binary=os.environ.get("GIT_COLLAB_OLD","git-collab")
    q=start(old,binary=binary)
    p=start(new,"--peer",old)
    collab(new,"splice","/x","0","3",data=b"normal")
    wait(lambda:(old/"x").read_bytes()==b"normal")
    if binary=="git-collab":
        collab(old,*args,fail=True)
    collab(new,*args)
    wait(lambda:b"incompatible record" in (root/"new.log").read_bytes())
    assert (old/"x").read_bytes()==b"normal" and (old/"y").read_bytes()==b"def"
    stop(old,q)
    git(old,"config","collab.recordVersion","4")
    q=start(old)
    wait(lambda:(old/"x").read_bytes()==b"XYZmal" and (old/"y").read_bytes()==b"XYZ")
    large=root/"large"
    large.write_bytes(b"T"*600000)
    prev=len(collab(new,"log").splitlines())
    collab(new,"batch","/x","0","6",large,"/y","0","3",large)
    wait(lambda: (old/"y").stat().st_size==600000)
    assert (old/"x").read_bytes()==large.read_bytes()
    assert len(collab(old,"log").splitlines())==prev+1
    collab(old,"restore","HEAD")
    wait(lambda: (new/"x").read_bytes()==b"abc" and (new/"y").read_bytes()==b"def")
    stop(new,p)
    stop(old,q)
    print("ok  GR03 negotiated, GR04 withheld, upgrade and large transactions replicate")
    fresh=root/"fresh"
    git(root,"clone","-q","--no-local",a,fresh)
    p=start(fresh)
    private=next((fresh/".git"/"collab").glob("*.git"))
    for _ in range(126):
        collab(fresh,"splice","/x","0","0",data=b"t")
    wait(lambda: any(private.glob("state-*")))
    # The initial two creates should already have been retired by ACK.
    assert b"moves_released=0" in collab(fresh,"compact")
    for _ in range(10):
        collab(fresh,"splice","/y","0","0",data=b"u")
        collab(fresh,"checkpoint")
    assert len(list(private.glob("state-*")))==8
    stop(fresh,p)
    assert collab(fresh,"travel","--live","--cat","/x")==b"t"*126+b"abc"
    print("ok  automatic checkpoint, bounded cache and cold restart")


def retention(root):
    a,b,c=[root/n for n in ("writer","offline","late")]
    git(root,"init","-qb","main",a)
    (a/"x").write_bytes(b"abc")
    (a/"y").write_bytes(b"def")
    git(a,"add",".")
    git(a,"commit","-qm","seed")
    for repo in (b,c):
        git(root,"clone","-q","--no-local",a,repo)
    p=start(a)
    private=next((a/".git"/"collab").glob("*.git"))
    collab(a,"splice","/x","1","0",data=b"123")
    inserted=last(a)
    r=start(c,"--peer",a)
    wait(lambda:(c/"x").read_bytes()==b"a123bc")
    stop(c,r)
    r=start(c)
    collab(c,"splice","/x","2","0",data=b"*")
    stop(c,r)
    collab(a,"splice","/x","1","3",data=b"")
    deleted=last(a)
    q=start(b,"--peer",a)
    wait(lambda:last(b)==deleted)
    stop(b,q)
    history=collab(a,"log")
    old=git(private,"rev-parse","HEAD").strip()
    collab(a,"compact")
    tip=git(private,"rev-parse","HEAD")
    for _ in range(2):
        collab(a,"compact")
    assert git(private,"rev-parse","HEAD")==tip
    assert not git(private,"for-each-ref","refs/heads/gitrope/")
    assert git(private,"rev-list","--count","HEAD").strip()==b"1"
    assert b".gitrope/archive-" in git(private,"ls-tree","-r","HEAD")
    assert sp.run(["git","-C",private,"cat-file","-e",old],capture_output=True).returncode!=0
    assert collab(a,"log")==history
    assert collab(a,"travel",inserted,"--cat","/x")==b"a123bc"
    assert b"retired 1 rope runs" in (root/"writer.log").read_bytes()
    r=start(c,"--peer",a)
    wait(lambda: (a/"x").read_bytes()==(c/"x").read_bytes()==b"a*bc")
    stop(c,r)
    collab(a,"compact")
    print("ok  private archive flattened, old loose tip reclaimed, late insertion below retired run")
    q=start(b)
    for repo in (a,b):
        collab(repo,"undo",deleted)
    assert (a/"x").read_bytes()==b"a1*23bc" and (b/"x").read_bytes()==b"a123bc"
    undo_b=last(b)
    collab(b,"splice","/x","3","0",data=b"!")
    stop(b,q)
    stop(a,p)
    p=start(a)
    q=start(b,"--peer",a)
    wait(lambda: (a/"x").read_bytes()==(b/"x").read_bytes()==b"a1*2!3bc")
    assert collab(a,"travel",undo_b,"--cat","/x")==b"a123bc"
    assert collab(a,"travel",deleted,"--cat","/x")==b"abc"
    collab(a,"undo",deleted,fail=True)
    assert collab(a,"log")==collab(b,"log")
    stop(b,q)
    collab(a,"compact")
    stop(a,p)
    for path in private.glob("state-*"):
        path.write_bytes(b"damaged")
    assert collab(a,"travel","--live","--cat","/x")==b"a1*2!3bc"
    git(private,"fsck","--no-dangling")
    print("ok  disconnected duplicate undo converges once, preserves later edits and both causal cuts")
    # A real GR04 peer, or the equivalent negotiated cap, must pause
    # before a cancellation. Upgrade without resetting the writer cursor.
    d,e=root/"gr04",root/"gr05"
    for repo in (d,e):
        git(root,"clone","-q","--no-local",a,repo)
    git(d,"config","collab.recordVersion","4")
    q=start(d,binary=os.environ.get("GIT_COLLAB_M11","git-collab"))
    p=start(e,"--peer",d)
    collab(e,"batch","/x","0","3",root/"payload")
    wait(lambda:(d/"x").read_bytes()==b"XYZ")
    collab(e,"undo",last(e))
    wait(lambda:b"incompatible record" in (root/"gr05.log").read_bytes())
    assert (d/"x").read_bytes()==b"XYZ"
    collab(e,"compact")
    stop(d,q)
    git(d,"config","--unset","collab.recordVersion")
    q=start(d)
    wait(lambda:(d/"x").read_bytes()==b"abc")
    stop(d,q)
    stop(e,p)
    assert collab(d,"log")==collab(e,"log")
    print("ok  GR04 transaction sync, GR05 refused, resumed from compact archive on upgrade")
    p=start(a)
    # A guarded reader excludes projection writers until its process exits.
    reader=sp.Popen(["git-collab","with-checkout","--","sh","-c",
                     'echo ready; read line; cat x y'],cwd=a,stdin=sp.PIPE,stdout=sp.PIPE)
    processes.append(reader)
    assert reader.stdout.readline()==b"ready\n"
    collab(a,"splice","/x","0","1",data=b"bad",fail=True)
    assert reader.communicate(b"go\n",timeout=5)[0]==b"a1*2!3bcdef" and reader.returncode==0
    projection=private/"projection"
    before=projection.read_bytes()
    payload=root/"payload"
    collab(a,"batch","/x","0","8",payload,"/y","0","3",payload)
    stop(a,p)
    # Recreate a crash after only x was installed and before index publication.
    projection.write_bytes(before)
    (private/"projection.pending").touch()
    (a/"y").write_bytes(b"def")
    p=start(a)
    assert not (private/"projection.pending").exists()
    assert (a/"x").read_bytes()==(a/"y").read_bytes()==b"XYZ"
    collab(a,"restore","HEAD")
    stop(a,p)
    # Simulate a crash after the committed frame but before receipt promotion.
    undo=git(private,"rev-parse","refs/collab/undo").strip()
    git(private,"update-ref","refs/collab/undo-pending",undo)
    git(private,"update-ref","-d","refs/collab/undo")
    assert collab(a,"travel","--undo","--cat","/x")==b"XYZ"
    p=start(a)
    collab(a,"compact")
    collab(a,"restore","--undo")
    assert (a/"x").read_bytes()==(a/"y").read_bytes()==b"XYZ"
    stop(a,p)
    print("ok  guarded checkout, interrupted projection and restore receipt recovery")


def main():
    with tempfile.TemporaryDirectory() as tmp:
        try:
            exercise(Path(tmp))
            retention(Path(tmp))
        except BaseException:
            for log in Path(tmp).glob("*.log"):
                print(log.name,log.read_text(errors="replace")[-850:])
            raise
        finally:
            for p in reversed(processes):
                if p.poll() is None:
                    p.terminate()
                    p.wait(timeout=10)


if __name__ == "__main__":
    main()
