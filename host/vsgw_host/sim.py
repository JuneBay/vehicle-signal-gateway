"""Synthetic drive-cycle generator that streams CAN frames to the gateway.

Each message in the catalogue is sent at its own period divided by
``speedup``. ``comfort_flood`` multiplies the rate of COMFORT messages to
emulate a misbehaving infotainment domain.
"""
from __future__ import annotations

import math
import socket
import threading
import time
from dataclasses import dataclass

from .wire import MAX_BATCH, PORT_FRAMES, Catalogue, build_batch


@dataclass
class SimState:
    speedup: float = 1.0
    comfort_flood: int = 1
    running: bool = True
    frames_sent: int = 0
    datagrams_sent: int = 0


def drive_values(t: float) -> dict[str, float]:
    """Physically plausible values for a looping 40-second drive."""
    cycle = t % 40.0
    if cycle < 12:
        speed = 100.0 * (cycle / 12.0)
    elif cycle < 26:
        speed = 100.0 + 5.0 * math.sin(cycle)
    elif cycle < 30:
        speed = max(0.0, 100.0 - 25.0 * (cycle - 26.0))   # braking
    else:
        speed = 0.0
    braking = 26 <= cycle < 30
    gear = 0 if speed < 1 else min(6, 1 + int(speed // 20))
    rpm = 800 if gear == 0 else 1200 + (speed % 20) * 150
    steer = 25.0 * math.sin(t * 0.7)
    return {
        "BrakePedalPct": 60.0 if braking else 0.0,
        "BrakePressure": 80.0 if braking else 0.0,
        "AbsActive": 1.0 if braking and speed > 40 else 0.0,
        "SteeringAngle": steer,
        "SteeringRate": 25.0 * 0.7 * math.cos(t * 0.7),
        "WheelFL": speed, "WheelFR": speed * 1.002, "WheelRL": speed * 0.998, "WheelRR": speed,
        "EngineRpm": rpm, "ThrottlePct": 0.0 if braking else min(100.0, speed * 0.6),
        "Gear": float(gear), "CoolantTemp": min(90.0, 40.0 + t * 0.5),
        "CabinTemp": 21.5, "FanLevel": 3.0, "AcOn": 1.0,
        "Volume": 12.0, "MediaSource": 2.0, "TrackId": float(int(t // 180) + 1),
    }


class Simulator:
    def __init__(self, catalogue: Catalogue, target: str, state: SimState | None = None):
        self.cat = catalogue
        self.target = (target, PORT_FRAMES)
        self.state = state or SimState()
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.counters: dict[int, int] = {}
        self._thread: threading.Thread | None = None

    def start(self) -> None:
        self._thread = threading.Thread(target=self.run, name="sim", daemon=True)
        self._thread.start()

    def _encode(self, msg, values) -> bytes:
        data = bytearray(8)
        for sig in msg.signals:
            if sig.name.endswith("Counter"):
                c = self.counters.get(msg.can_id, 0)
                self.counters[msg.can_id] = (c + 1) & 0xFF
                sig.insert(data, c)
            else:
                sig.insert(data, values.get(sig.name, 0.0))
        return bytes(data)

    def run(self) -> None:
        t0 = time.perf_counter()
        next_due = {m.can_id: t0 for m in self.cat.messages}
        seq = 0
        tick = 0.0005
        while self.state.running:
            now = time.perf_counter()
            sim_t = (now - t0) * self.state.speedup
            values = None
            batch: list[tuple[int, bytes]] = []
            for msg in self.cat.messages:
                period = msg.period_ms / 1000.0 / max(self.state.speedup, 0.01)
                if msg.cls == "COMFORT":
                    period /= max(1, self.state.comfort_flood)
                while next_due[msg.can_id] <= now and len(batch) < MAX_BATCH:
                    if values is None:
                        values = drive_values(sim_t)
                    batch.append((msg.can_id, self._encode(msg, values)))
                    next_due[msg.can_id] += period
                if next_due[msg.can_id] < now - 0.5:      # fell far behind: resync
                    next_due[msg.can_id] = now
            if batch:
                seq += 1
                pkt = build_batch(seq, time.time_ns(), batch)
                try:
                    self.sock.sendto(pkt, self.target)
                    self.state.frames_sent += len(batch)
                    self.state.datagrams_sent += 1
                except OSError:
                    pass
            time.sleep(tick)
