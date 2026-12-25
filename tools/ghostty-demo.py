"""Open two interactive Ghostty terminals running a disposable WebRTC pair."""
import os
from pathlib import Path
import select
import shutil
import signal
import subprocess as sp
import sys
import tempfile
import termios
import time
import tty

from demo import git, wait, ROOT

GHOST = "/Applications/Ghostty.app/Contents/MacOS/ghostty"
SCRIPT = Path(__file__).resolve()


def put(path, text):
    tmp = path.with_suffix(".new")
    tmp.write_text(text)
    tmp.replace(path)


def terminal(base, who):
    repo = base / who
    os.chdir(repo)
    accent = "\033[38;5;" + ("85" if who == "Alice" else "111") + "m"
    normal = "\033[0m"
    old = termios.tcgetattr(0)
    entry = ""
    previous = None
    try:
        tty.setcbreak(0)
        print("\033[?1049h\033[2J\033[?25l", end="", flush=True)
        (base / (who + ".ready")).touch()
        while base.is_dir() and not (base / "stop").exists():
            phase = (base / "step").read_text()
            live = phase == "Your turn"
            status = sp.run(["git-collab", "status"], capture_output=True,
                            text=True, timeout=4).stdout
            link = ("WebRTC  /  synced" if "links=1 sync=acked" in status else
                    "WebRTC  /  syncing" if "links=1" in status else "offline")
            width = max(10,shutil.get_terminal_size().columns - 5)
            def safe(s):
                return "".join(c for c in s if " " <= c <= "~")[:width]
            file = safe(Path("note").read_text())
            index = safe(git(repo,"show",":note"))
            head = git(repo,"rev-parse","--short=10","HEAD")
            rows = ["", accent+"  COLLAB FOR GIT     /     "+who.upper()+normal,
                    "  "+link+"    |    main @ "+head, "",
                    "  "+accent+safe(phase)+normal, "",
                    "  $ cat note", "  \033[1m"+file+normal, "",
                    "  $ git show :note", "  "+accent+index+normal, "",
                    "  $ git show HEAD:note","  "+safe(git(repo,"show","HEAD:note")), "",
                    "  "+"-"*min(50,width), "",
                    "  Type a line + Enter to replace note" if live else "  Watch both checkouts update live.",
                    "  /stage    /replay    /quit" if live else "  Direct connection  /  signaling stopped",
                    "", "  > "+entry[-width:]+"_" if live else ""]
            if rows != previous:
                print("\033[H"+"\033[K\r\n".join(rows)+"\033[J",end="",flush=True)
                previous = rows
            if select.select([0],[],[],.22)[0]:
                ch = os.read(0,1)
                if not ch or ch == b'\x04':
                    break
                if not live:
                    continue
                if ch in (b'\r',b'\n'):
                    if entry == "/quit":
                        break
                    if entry == "/stage":
                        git(repo,"add","note")
                    elif entry == "/replay":
                        (base / "again").touch()
                    elif entry:
                        put(Path("note"),entry+"\n")
                    entry = ""
                elif ch in (b'\x7f',b'\x08'):
                    entry = entry[:-1]
                elif 32 <= ch[0] <= 126 and len(entry)<width:
                    entry += ch.decode()
    finally:
        if base.exists():
            (base / "stop").touch()
        termios.tcsetattr(0,termios.TCSANOW,old)
        print("\033[?25h\033[?1049l",end="",flush=True)


def live_terminal(base, who):
    """Edit the end of this clone's note. Only Collab syncs it to the peer."""
    import codecs
    import textwrap
    import unicodedata

    os.chdir(base / who)
    note = Path("note")
    accent = "\033[38;5;" + ("85" if who == "Alice" else "111") + "m"
    reset = "\033[0m"
    old = termios.tcgetattr(0)
    decode = codecs.getincrementaldecoder("utf-8")("replace")
    head = git(Path.cwd(), "rev-parse", "--short=10", "HEAD")
    index = git(Path.cwd(), "show", ":note")
    last, escape, link = None, "", "WebRTC"
    next_check = 0
    status = None

    notice = ""

    def publish(before, current):
        nonlocal notice
        notice = ""
        if current.startswith(before):
            args = ["end", "0"]
            payload = current[len(before):]
        else:
            # Destructive changes are valid only against the image we saw.
            tree = git(Path.cwd(), "collab", "view")
            if note.read_text() != before:
                notice = "Peer edited first. Check the note and retry."
                return
            keep = len(os.path.commonprefix((before, current)))
            args = [str(len(before[:keep].encode())), str(len(before[keep:].encode())), tree]
            payload = current[keep:]
        result = sp.run(["git-collab", "splice", "/note", *args], input=payload.encode(),
                        capture_output=True, timeout=10)
        if result.returncode:
            notice = "Edit failed. Check the note before retrying."

    def visible(s):
        return "".join(c for c in s if c.isprintable() or c == "\n")

    try:
        tty.setraw(0)
        print("\033[?1049h\033[2J\033[?25l", end="", flush=True)
        (base / (who + ".ready")).touch()
        while base.exists() and not (base / "stop").exists():
            # Keep Git and status subprocesses off the keystroke path.
            if status and status.poll() is not None:
                state = status.communicate()[0]
                link = "WebRTC connected" if "links=1" in state else "Disconnected"
                status = None
            if not status and time.monotonic() >= next_check:
                status = sp.Popen(["git-collab", "status"], stdout=sp.PIPE,
                                  stderr=sp.DEVNULL, text=True)
                next_check = time.monotonic() + 1
            size = shutil.get_terminal_size()
            text = note.read_text(errors="replace")
            key = (text, index, size, link, notice)
            if key != last:
                last = key
                width = max(10, size.columns - 6)
                height = max(2, min(10, size.lines - 13))
                contents = visible(text) + "▏"
                if any(unicodedata.east_asian_width(c) in "WF" for c in contents):
                    width //= 2
                lines = []
                for line in contents.split("\n"):
                    lines.extend(textwrap.wrap(line, width, replace_whitespace=False,
                                               drop_whitespace=False) or [""])
                rows = ["", accent + "  COLLAB FOR GIT    /    " + who.upper() + reset,
                        "  " + link + "    |    main @ " + head, "",
                        accent + "  note   /   live" + reset, ""]
                rows += ["  " + line for line in lines[-height:]]
                rows += [""] * max(0, height-len(lines))
                rows += ["", "  " + "─" * width,
                         "  Index   " + visible(index).replace("\n"," ")[:width-9],
                         "", "  " + (notice or "Type to sync   •   Enter for a new line"),
                         "  Ctrl-S stage    Ctrl-U clear    Ctrl-D quit"]
                print("\033[H" + "\033[K\r\n".join(rows) + "\033[J", end="", flush=True)
            if not select.select([0], [], [], .012)[0]:
                continue
            data = os.read(0, 4096)
            if not data:
                break
            # Re-read immediately before editing, including peer changes since redraw.
            before = current = note.read_text(errors="replace")
            for ch in decode.decode(data):
                if ch in ("\x03", "\x04"):
                    return
                if escape:
                    if escape == "\x1b" and ch in "[O":
                        escape += ch
                    elif "@" <= ch <= "~":
                        escape = ""
                    continue
                if ch == "\x1b":
                    escape = ch
                elif ch == "\x13":
                    if current != before:
                        publish(before, current)
                        before = current = note.read_text()
                    git(Path.cwd(), "add", "note")
                    index = git(Path.cwd(), "show", ":note")
                elif ch == "\x15":
                    current = ""
                elif ch in ("\x7f", "\b"):
                    current = current[:-1]
                elif ch in ("\r", "\n"):
                    current += "\n"
                elif ch.isprintable():
                    current += ch
            if current != before:
                publish(before, current)
    finally:
        if status:
            status.communicate(timeout=4)
        termios.tcsetattr(0, termios.TCSANOW, old)
        print("\033[?25h\033[?1049l", end="", flush=True)
        if base.exists():
            (base / "stop").touch()


def run(base):
    seed, a, b = (base/n for n in ("seed","Alice","Bob"))
    git(base,"init","-qb","main",seed)
    guided = "--guided" in sys.argv
    if not guided:
        (base/"live").touch()
    (seed/"note").write_text("hello\n" if guided else "")
    git(seed,"add","note")
    git(seed,"commit","-qm","initial")
    for repo in (a,b):
        git(base,"clone","-q","--no-local",seed,repo)
    children, windows = [], []
    def start(repo,*args):
        with (base/(repo.name+".log")).open("wb") as log:
            p=sp.Popen(["git-collab","--foreground",*args],cwd=repo,stdin=sp.PIPE,stdout=log,stderr=log)
        children.append(p)
        return p
    def connected():
        return all("links=1 sync=acked" in git(repo,"collab","status") for repo in (a,b))
    def step(text):
        put(base/"step",text)
        print(text,flush=True)
    def sleep(seconds):
        until = time.monotonic()+seconds
        while time.monotonic()<until:
            if (base/"stop").exists() or any(w.poll() is not None for w in windows):
                raise SystemExit
            time.sleep(.1)
    server=sp.Popen([sys.executable,ROOT/"tools/rendezvous.py","--port","0"],stdout=sp.PIPE)
    try:
        port=server.stdout.readline().split()[1].decode()
        git(a,"config","collab.signaling","ws://127.0.0.1:"+port)
        start(a,"start","--yes")
        wait(lambda: b"/join#c1." in (base/"Alice.log").read_bytes())
        invite=next(line for line in (base/"Alice.log").read_bytes().splitlines() if b"/join#c1." in line)
        guest=start(b,"join","-","--yes")
        guest.stdin.write(invite+b"\n")
        guest.stdin.close()
        wait(connected)
        server.terminate()
        server.wait(5)
        step("Connected  /  two independent clones")
        for repo,x in ((a,10),(b,638)):
            windows.append(sp.Popen([GHOST,"--config-default-files=false","--window-save-state=never",
                "--quit-after-last-window-closed=true","--window-width=61","--window-height=25",
                "--window-padding-x=10","--window-padding-y=8","--window-position-y=50",
                "--window-position-x="+str(x),"--font-size=14","--background=101722",
                "--foreground=e5eaff","--title=Collab  /  "+repo.name,"--shell-integration=none",
                "-e",sys.executable,str(SCRIPT),str(base),repo.name],cwd=repo,
                stdout=sp.DEVNULL,stderr=sp.DEVNULL))
            wait(lambda:(base/(repo.name+".ready")).exists())
        if not guided:
            print("Live typing enabled", flush=True)
            while True:
                sleep(.25)
        sleep(4)
        while True:
            step("1 / 3   Alice saves note")
            put(a/"note","hello from Alice\n")
            wait(lambda:(b/"note").read_text()=="hello from Alice\n")
            print("Bob received Alice's edit",flush=True)
            sleep(5)
            step("2 / 3   Alice runs git add note")
            git(a,"add","note")
            sleep(5)
            step("3 / 3   Bob saves a reply")
            put(b/"note","reply from Bob\n")
            wait(lambda:(a/"note").read_text()=="reply from Bob\n")
            wait(connected)
            print("Both files:",[(r/"note").read_text().strip() for r in (a,b)],
                  "Indexes:",[git(r,"show",":note") for r in (a,b)],flush=True)
            sleep(5)
            step("Your turn")
            while not (base/"again").exists():
                sleep(.5)
            (base/"again").unlink()
            step("Restarting example in disposable clones")
            put(a/"note","hello\n")
            wait(lambda:(b/"note").read_text()=="hello\n")
            for r in (a,b):
                git(r,"add","note")
            sleep(3)
    finally:
        (base/"stop").touch()
        for child in [*children,server]:
            if child.poll() is None:
                child.terminate()
        for child in [*children,server]:
            child.wait(timeout=12)


if __name__ == "__main__":
    if len(sys.argv)==3:
        base = Path(sys.argv[1])
        editor = live_terminal if (base/"live").exists() else terminal
        editor(base,sys.argv[2])
    else:
        def stop(*_):
            raise SystemExit
        signal.signal(signal.SIGTERM,stop)
        with tempfile.TemporaryDirectory(prefix="collab-live-") as folder:
            run(Path(folder).resolve())
