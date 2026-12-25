#!/usr/bin/env python3
"""Generate, replay, and reduce deterministic schedules for tests/sim."""
import argparse
import json
import os
from pathlib import Path
import random
import subprocess
import tempfile

BACKEND = Path(__file__).resolve().with_name("sim")


def generate(seed, peers, steps):
    rng = random.Random(seed)
    actions = []
    def emit(op, peer, x=0, y=0, z=0):
        actions.append(f"{op} {peer} {x} {y} {z}")

    # Stream two successive prefixes before independently editing both
    # copies. The source may keep appending after a receiver checkpoints.
    for k in range(2):
        emit("edit", 0, 1, k, 27+k)
        emit("stream", 1, 0)
    # A partition with opposing moves, an unlink concurrent with editing
    # the same inode, and two packets received newest first.
    emit("cycle", 0)
    emit("cycle", 1, 1)
    emit("remove", 0, 2)
    emit("edit", 1, 1, 2, 21)
    emit("send", 1, 0)
    emit("edit", 1, 1, 0, 17)
    emit("send", 1, 1)
    for packet in (1, 0, 1):
        emit("recv", 0, packet)
    emit("crash", 0)
    pending = []
    serial = 2
    nodes = list(range(peers))
    mutations = ["edit"] * 10 + ["file"] * 3 + ["dir"] * 2 + ["move"] * 5 + ["remove"] * 2 + ["mode"]
    for step in range(steps):
        if step % 64 == 0:
            # Alternate arbitrary partitions and fully connected intervals.
            groups = [rng.randrange(peers) for _ in nodes] if step % 128 == 0 else [0] * peers
        src = rng.choice(nodes)
        emit(rng.choice(mutations), src, *(rng.getrandbits(32) for _ in range(3)))
        if rng.randrange(100) < 8:
            dest = (src + rng.randrange(1, peers)) % peers
            if groups[dest] == groups[src]:
                emit("stream", dest, src)
            emit("send", src, serial)
            pending.append((src, dest, serial))
            serial += 1
        if pending and rng.randrange(100) < 14:
            j = rng.randrange(len(pending))
            sender, dest, packet = pending[j]
            if groups[sender] == groups[dest]:
                emit("recv", dest, packet)
                if rng.randrange(4) == 0:
                    emit("recv", dest, packet)
                pending.pop(j)
        if rng.randrange(100) < 2:
            emit("flush", src)
        if rng.randrange(100) == 0:
            emit("crash", src)
    rng.shuffle(pending)
    for _, dest, packet in pending:
        emit("recv", dest, packet)
    return dict(seed=seed, replicas=peers, order=rng.randrange(peers), actions=actions)


def run(case, actions):
    with tempfile.TemporaryDirectory(prefix="gitrope-sim-") as temp:
        env = dict(os.environ, HOME=temp, GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL=os.devnull)
        try:
            proc = subprocess.run([BACKEND, str(case["replicas"]), str(case["order"])],
                                  input="\n".join(actions)+"\n", cwd=temp, env=env, text=True,
                                  capture_output=True, timeout=600)
        except subprocess.TimeoutExpired:
            return "timeout", "exceeded 600 seconds"
    if proc.returncode == 0:
        return None, proc.stdout.strip()
    for row in proc.stderr.splitlines():
        if row.startswith("FAIL "):
            return row.split(", line")[0] + ")", proc.stderr
        if "ERROR: AddressSanitizer:" in row or "runtime error:" in row:
            return row.split(" on address")[0].split("==")[-1], proc.stderr
    return f"exit {proc.returncode}", proc.stderr


def minimize(actions, reproduces):
    """Delta debugging. Missing packet sends turn their receives into no-ops."""
    width = 2
    while actions:
        chunk = (len(actions)+width-1)//width
        for start in range(0, len(actions), chunk):
            candidate = actions[:start]+actions[start+chunk:]
            if reproduces(candidate):
                actions = candidate
                width = max(2, width-1)
                break
        else:
            if chunk == 1:
                return actions
            width = min(len(actions), width*2)
    return actions


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--seed", type=int, default=1729)
    ap.add_argument("--replicas", type=int, choices=range(2, 11), default=5)
    ap.add_argument("--steps", type=int, default=2000)
    ap.add_argument("--runs", type=int, default=1)
    ap.add_argument("--replay", type=Path)
    ap.add_argument("--save", type=Path, help="also save a passing schedule")
    ap.add_argument("--no-reduce", action="store_true")
    args = ap.parse_args()
    if args.steps < 0 or args.runs < 1 or (args.runs > 1 and (args.replay or args.save)):
        ap.error("require nonnegative steps, positive runs and a single run for replay/save")
    for offset in range(args.runs):
        case = (json.loads(args.replay.read_text()) if args.replay else
                generate(args.seed+offset, args.replicas, args.steps))
        print(f"seed={case['seed']} replicas={case['replicas']} actions={len(case['actions'])}", flush=True)
        if args.save:
            args.save.write_text(json.dumps(case, indent=2)+"\n")
        signature, detail = run(case, case["actions"])
        print(detail, flush=True)
        if signature is None:
            continue
        root = Path(tempfile.mkdtemp(prefix="sim-failure-", dir="."))
        def save(name, actions):
            (root/name).write_text(json.dumps(dict(case, actions=actions), indent=2)+"\n")
        save("full.json", case["actions"])
        print(f"{signature}, trace at {root}/full.json", flush=True)
        if not args.no_reduce:
            def reproduces(candidate):
                if run(case, candidate)[0] != signature:
                    return False
                save("minimal.json", candidate)
                return True
            if reproduces(case["actions"]):
                minimal = minimize(case["actions"], reproduces)
                print(f"reduced to {len(minimal)} steps. Replay with python3 tests/simulate.py --replay {root}/minimal.json")
            else:
                print("failure did not reproduce on retry")
        raise SystemExit(1)


if __name__ == "__main__":
    main()
