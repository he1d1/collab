"""Exercise the installed connector with an ephemeral loopback TURN server."""
import os
from pathlib import Path
import secrets
import subprocess as sp
import sys
import tempfile

sys.path.insert(0, str(Path.cwd() / "tools"))
from demo import demo

with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    config = root / "turn"
    password = secrets.token_hex(24)
    with sp.Popen(["tests/turn"], stdin=sp.PIPE, stdout=sp.PIPE, text=True) as server:
        server.stdin.write(password + "\n")
        server.stdin.flush()
        port = int(server.stdout.readline())
        assert port
        url = f"turn:test:{password}@127.0.0.1:{port}\n"
        config.write_text(url)
        os.environ.update(COLLAB_TURN_FILE=str(config), COLLAB_RELAY_ONLY="1")
        config.chmod(0o644)
        cmd = ["./git-collab-rtc", "connect", ".", "0"*64, "ws://127.0.0.1:1"]
        refusal = sp.run(cmd, capture_output=True, timeout=3)
        assert refusal.returncode == 2 and password.encode() not in refusal.stderr
        config.chmod(0o600)
        for invalid in ("", url + "extra\n", url.replace("turn:", "turns:"), url + "\0"):
            config.write_text(invalid)
            refusal = sp.run(cmd, capture_output=True, timeout=3)
            assert refusal.returncode == 2 and password.encode() not in refusal.stderr
        config.write_text(url)
        # Opting in to fallback should still permit a direct local connection.
        direct = root / "direct"
        direct.mkdir()
        os.environ["COLLAB_RELAY_ONLY"] = "0"
        demo(direct, None)
        for peer in ["Alice", "Bob"]:
            data = (direct / (peer+".log")).read_text()
            assert password not in data and "authenticated direct channel open" in data
        os.environ["COLLAB_RELAY_ONLY"] = "1"
        try:
            demo(root, None)
        finally:
            for log in root.glob("*.log"):
                data = log.read_text()
                assert password not in data
        for peer in ["Alice", "Bob"]:
            assert "authenticated relayed channel open" in (root / (peer+".log")).read_text()
        print("ok  signed invite and two-way edits over forced TURN, private credentials")
