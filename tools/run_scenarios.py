#!/usr/bin/env python3
"""Drive a running host console through a fixed set of scenarios and save
the comparison table. Used for internal checks of the gateway's two
configurations; the output is not meant for publication.

    python tools/run_scenarios.py --seconds 60 --rounds 3   # writes results/ via the console

Between scenarios the console's comparison is paused while the new
settings take effect and the subscriber queues drain (--cooldown seconds),
so a backlog built up in one scenario is not filed under the next one.
At the end the console's comparison is exported as JSON and CSV.
"""
from __future__ import annotations

import argparse
import json
import time
import urllib.request
from pathlib import Path

SCENARIOS = [
    # (mode, load command, comfort flood)
    ("priority", "load off", 1),
    ("flat", "load off", 1),
    ("priority", "load 8 mix", 1),
    ("flat", "load 8 mix", 1),
    ("priority", "load 8 mix", 50),
    ("flat", "load 8 mix", 50),
]


def post(base: str, body: dict) -> bytes:
    req = urllib.request.Request(base + "/cmd", data=json.dumps(body).encode(), method="POST")
    with urllib.request.urlopen(req, timeout=10) as r:
        return r.read()


def get(base: str, path: str) -> dict:
    with urllib.request.urlopen(base + path, timeout=10) as r:
        return json.loads(r.read())


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--console", default="http://127.0.0.1:8080")
    ap.add_argument("--seconds", type=float, default=60.0, help="time per scenario")
    ap.add_argument("--rounds", type=int, default=1, help="repeat the whole set")
    ap.add_argument("--cooldown", type=float, default=5.0, help="unrecorded seconds after each change")
    args = ap.parse_args()
    base = args.console.rstrip("/")

    post(base, {"kind": "target", "text": "reset"})
    post(base, {"kind": "compare_reset"})
    total = len(SCENARIOS) * args.rounds
    n = 0
    for _ in range(args.rounds):
        for mode, load, flood in SCENARIOS:
            n += 1
            post(base, {"kind": "compare_pause"})
            post(base, {"kind": "target", "text": f"mode {mode}"})
            post(base, {"kind": "target", "text": load})
            post(base, {"kind": "flood", "value": flood})
            time.sleep(args.cooldown)
            post(base, {"kind": "compare_resume"})
            print(f"[{n}/{total}] mode={mode} {load} flood=x{flood} for {args.seconds:.0f}s", flush=True)
            time.sleep(args.seconds)
    post(base, {"kind": "compare_pause"})
    post(base, {"kind": "target", "text": "load off"})
    post(base, {"kind": "target", "text": "mode priority"})
    post(base, {"kind": "flood", "value": 1})
    saved = json.loads(post(base, {"kind": "export"}))
    snap = get(base, "/compare")
    print(f"saved {saved['json']} and {saved['csv']} ({len(snap['rows'])} rows, source={snap['source']})")


if __name__ == "__main__":
    main()
