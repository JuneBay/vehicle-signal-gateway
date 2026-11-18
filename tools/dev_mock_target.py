#!/usr/bin/env python3
"""DEVELOPMENT ONLY - stands in for the QNX target so the host console can
be exercised without QEMU. It decodes incoming frames with the Python
catalogue and emits telemetry in the gateway's JSON shape. Latencies it
reports are invented (random) and must never be shown as results.

    python tools/dev_mock_target.py   # then: python -m vsgw_host.console --target 127.0.0.1
"""
from __future__ import annotations

import json
import random
import socket
import sys
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "host"))
from vsgw_host.hist import bucket_of  # noqa: E402
from vsgw_host.wire import PORT_CTRL, PORT_FRAMES, PORT_STATS, Catalogue, parse_batch  # noqa: E402

cat = Catalogue.load(ROOT / "spec" / "vehicle.json")
by_id = {m.can_id: m for m in cat.messages}
state = {"mode": "priority", "load": "off", "rx": 0, "host": None, "per_cls": {"SAFETY": 0, "CONTROL": 0, "COMFORT": 0}}
subs = [("brake_ecu", "SAFETY"), ("dashboard", "CONTROL"), ("infotainment", "COMFORT")]
alive = {n: True for n, _ in subs}
missed = {n: 0 for n, _ in subs}


def rx() -> None:
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("0.0.0.0", PORT_FRAMES))
    while True:
        data, addr = s.recvfrom(4096)
        _, _, frames = parse_batch(data)
        state["host"] = addr[0]
        for cid, payload in frames:
            m = by_id.get(cid)
            if m:
                state["rx"] += 1
                state["per_cls"][m.cls] += len(m.signals)


def ctrl() -> None:
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("0.0.0.0", PORT_CTRL))
    while True:
        cmd = s.recv(256).decode().split()
        if cmd[:1] == ["mode"]:
            state["mode"] = cmd[1]
        elif cmd[:1] == ["load"]:
            state["load"] = "off" if cmd[1] == "off" else f"{cmd[2]} x{cmd[1]} @mock"
        elif cmd[:1] == ["kill"]:
            alive[cmd[1]] = False
        print("ctrl:", cmd)


threading.Thread(target=rx, daemon=True).start()
threading.Thread(target=ctrl, daemon=True).start()
out = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
counts = {n: 0 for n, _ in subs}
deadline = {c: v["deadline_us"] for c, v in cat.classes.items()}
while True:
    time.sleep(0.25)
    if not state["host"]:
        continue
    loaded = state["load"] != "off"
    lst = []
    for name, cls in subs:
        if not alive[name]:
            continue
        base = {"SAFETY": 20, "CONTROL": 60, "COMFORT": 300}[cls]
        if loaded and (state["mode"] == "flat" or cls == "COMFORT"):
            base *= 40
        p99 = int(base * random.uniform(1.5, 3))
        mx = int(p99 * random.uniform(1.1, 2))
        w_missed = 1 if mx > deadline[cls] else 0
        buckets = [0] * 24
        buckets[bucket_of(base)] += 98
        buckets[bucket_of(p99)] += 1
        buckets[bucket_of(mx)] += 1
        missed[name] += w_missed
        n = state["per_cls"][cls] // 1
        counts[name] = n
        lst.append({"name": name, "cls": cls, "prio": cat.classes[cls]["priority"] if state["mode"] == "priority" else 20,
                    "deadline_us": deadline[cls], "count": n, "missed": missed[name], "dropped": 0,
                    "max_us": mx, "w_reports": 1, "w_count": 100, "w_missed": w_missed, "w_p50": base, "w_p99": p99,
                    "w_max": mx, "buckets": buckets})
    msg = {"source": "mock", "t": time.monotonic(), "mode": state["mode"], "load": state["load"], "rx_frames": state["rx"], "bad": 0, "subs": lst}
    out.sendto(json.dumps(msg).encode(), (state["host"], PORT_STATS))
