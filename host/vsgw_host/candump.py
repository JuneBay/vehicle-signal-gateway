"""Read, write and replay candump log files (``candump -l`` format).

A line looks like ``(1700000000.123456) can0 100#0011223344556677``.
Classic CAN frames with 11-bit (3 hex digits) or 29-bit (8 hex digits)
identifiers are supported. CAN FD (``##``), remote frames (``R``) and
error frames are skipped and counted.

    python -m vsgw_host.candump --make-sample drive.log --seconds 20
    python -m vsgw_host.console --target 192.168.7.2 --replay drive.log --loop
"""
from __future__ import annotations

import argparse
import re
import socket
import threading
import time
from dataclasses import dataclass
from pathlib import Path

from .sim import SimState, drive_values
from .wire import MAX_BATCH, PORT_FRAMES, Catalogue, build_batch

_LINE = re.compile(r"^\((\d+(?:\.\d+)?)\)\s+(\S+)\s+([0-9A-Fa-f]{1,8})#([0-9A-Fa-f]*)\s*$")
CAN_EFF_FLAG = 0x80000000
CAN_ERR_FLAG = 0x20000000


@dataclass
class LogFrame:
    t: float
    can_id: int
    data: bytes
    extended: bool = False


@dataclass
class ParseStats:
    frames: int = 0
    skipped: int = 0


def parse_lines(lines, stats: ParseStats | None = None) -> list[LogFrame]:
    stats = stats if stats is not None else ParseStats()
    out = []
    for raw in lines:
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        m = _LINE.match(line)
        if not m:
            stats.skipped += 1             # CAN FD, RTR, malformed
            continue
        ts, _iface, ident, payload = m.groups()
        if len(payload) % 2 or len(payload) > 16:
            stats.skipped += 1
            continue
        can_id = int(ident, 16)
        extended = len(ident) > 3
        if can_id & CAN_ERR_FLAG and extended:
            stats.skipped += 1
            continue
        can_id &= 0x1FFFFFFF if extended else 0x7FF
        out.append(LogFrame(float(ts), can_id, bytes.fromhex(payload), extended))
        stats.frames += 1
    out.sort(key=lambda f: f.t)
    return out


def load(path: str | Path, stats: ParseStats | None = None) -> list[LogFrame]:
    with open(path, encoding="ascii", errors="replace") as f:
        return parse_lines(f, stats)


def format_frame(f: LogFrame, iface: str = "vcan0") -> str:
    ident = f"{f.can_id:08X}" if f.extended else f"{f.can_id:03X}"
    return f"({f.t:.6f}) {iface} {ident}#{f.data.hex().upper()}"


def make_sample(cat: Catalogue, seconds: float, t0: float = 1_700_000_000.0) -> list[LogFrame]:
    """A synthetic drive recorded as if from a bus: every message at its own
    period, values from the simulator's drive cycle."""
    frames = []
    counters: dict[int, int] = {}
    for msg in cat.messages:
        n = int(seconds * 1000 // msg.period_ms)
        for i in range(n):
            t = i * msg.period_ms / 1000.0
            values = drive_values(t)
            data = bytearray(8)
            for sig in msg.signals:
                if sig.name.endswith("Counter"):
                    c = counters.get(msg.can_id, 0)
                    counters[msg.can_id] = (c + 1) & 0xFF
                    sig.insert(data, c)
                else:
                    sig.insert(data, values[sig.name])
            frames.append(LogFrame(t0 + t, msg.can_id, bytes(data[:msg.dlc])))
    frames.sort(key=lambda f: (f.t, f.can_id))
    return frames


class Replayer:
    """Sends logged frames with their original spacing (divided by
    ``state.speedup``), batching frames that fall due in the same tick."""

    def __init__(self, frames: list[LogFrame], target: str, state: SimState | None = None,
                 loop: bool = False):
        if not frames:
            raise ValueError("no frames to replay")
        self.frames = frames
        self.target = (target, PORT_FRAMES)
        self.state = state or SimState()
        self.loop = loop
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.passes = 0
        self._thread: threading.Thread | None = None

    def start(self) -> None:
        self._thread = threading.Thread(target=self.run, name="replay", daemon=True)
        self._thread.start()

    def join(self, timeout: float | None = None) -> None:
        if self._thread:
            self._thread.join(timeout)

    def run(self) -> None:
        span = self.frames[-1].t - self.frames[0].t
        gap = span / max(1, len(self.frames) - 1)      # spacing between passes
        seq = 0
        tick = 0.0005
        base_log = self.frames[0].t
        while self.state.running:
            wall0 = time.perf_counter()
            i = 0
            while i < len(self.frames) and self.state.running:
                now_log = (time.perf_counter() - wall0) * max(self.state.speedup, 0.01)
                batch = []
                while i < len(self.frames) and len(batch) < MAX_BATCH \
                        and self.frames[i].t - base_log <= now_log:
                    f = self.frames[i]
                    batch.append((f.can_id, f.data))
                    i += 1
                if batch:
                    seq += 1
                    try:
                        self.sock.sendto(build_batch(seq, time.time_ns(), batch), self.target)
                        self.state.frames_sent += len(batch)
                        self.state.datagrams_sent += 1
                    except OSError:
                        pass
                else:
                    time.sleep(tick)
            self.passes += 1
            if not self.loop:
                break
            time.sleep(gap / max(self.state.speedup, 0.01))
        self.state.running = False


def main() -> None:
    root = Path(__file__).resolve().parent.parent.parent
    ap = argparse.ArgumentParser(description="candump log tools")
    ap.add_argument("--make-sample", metavar="OUT", help="write a synthetic drive log")
    ap.add_argument("--seconds", type=float, default=20.0)
    ap.add_argument("--spec", default=str(root / "spec" / "vehicle.json"))
    ap.add_argument("--check", metavar="LOG", help="parse a log and print a summary")
    args = ap.parse_args()
    if args.make_sample:
        frames = make_sample(Catalogue.load(args.spec), args.seconds)
        Path(args.make_sample).write_text("\n".join(format_frame(f) for f in frames) + "\n",
                                          encoding="ascii", newline="\n")
        print(f"wrote {args.make_sample}: {len(frames)} frames, {args.seconds} s")
    elif args.check:
        st = ParseStats()
        frames = load(args.check, st)
        ids = sorted({f.can_id for f in frames})
        span = frames[-1].t - frames[0].t if frames else 0.0
        print(f"{st.frames} frames, {st.skipped} skipped, {span:.3f} s, ids: "
              + " ".join(f"{i:x}" for i in ids))
    else:
        ap.print_help()


if __name__ == "__main__":
    main()
