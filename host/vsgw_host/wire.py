"""Wire format and signal packing, mirroring common/vsgw_proto.c."""
from __future__ import annotations

import json
import math
import struct
from dataclasses import dataclass, field
from pathlib import Path

BATCH_MAGIC = 0x31475356
MAX_BATCH = 64
PORT_FRAMES = 29500
PORT_STATS = 29501
PORT_CTRL = 29502

_HDR = struct.Struct("<IHHIQ")       # 20 bytes
_FRAME = struct.Struct("<IBBxx8s")   # 16 bytes
assert _HDR.size == 20 and _FRAME.size == 16


@dataclass
class Signal:
    name: str
    start: int
    length: int
    signed: bool
    factor: float
    offset: float
    unit: str = ""

    def insert(self, data: bytearray, phys: float) -> None:
        raw = (phys - self.offset) / self.factor
        raw = math.floor(raw + 0.5) if raw >= 0 else math.ceil(raw - 0.5)
        if self.signed:
            lo, hi = -(1 << (self.length - 1)), (1 << (self.length - 1)) - 1
        else:
            lo, hi = 0, (1 << self.length) - 1
        raw = max(lo, min(hi, int(raw)))
        mask = ((1 << self.length) - 1) << self.start
        word = int.from_bytes(data, "little")
        word = (word & ~mask) | ((raw << self.start) & mask)
        data[:] = word.to_bytes(8, "little")

    def extract(self, data: bytes) -> float:
        word = int.from_bytes(data, "little")
        raw = (word >> self.start) & ((1 << self.length) - 1)
        if self.signed and raw & (1 << (self.length - 1)):
            raw -= 1 << self.length
        return raw * self.factor + self.offset


@dataclass
class Message:
    can_id: int
    name: str
    cls: str
    period_ms: int
    dlc: int
    signals: list[Signal] = field(default_factory=list)


@dataclass
class Catalogue:
    classes: dict
    messages: list[Message]

    @classmethod
    def load(cls, path: str | Path) -> "Catalogue":
        spec = json.loads(Path(path).read_text(encoding="utf-8"))
        msgs = []
        for m in spec["messages"]:
            sigs = [Signal(s["name"], int(s["start"]), int(s["length"]), bool(s.get("signed")),
                           float(s["factor"]), float(s["offset"]), s.get("unit", ""))
                    for s in m["signals"]]
            msgs.append(Message(int(m["id"], 0), m["name"], m["class"], int(m["period_ms"]),
                                int(m["dlc"]), sigs))
        return cls(spec["classes"], msgs)


def build_batch(seq: int, host_ns: int, frames: list[tuple[int, bytes]]) -> bytes:
    if len(frames) > MAX_BATCH:
        raise ValueError("too many frames in one batch")
    out = bytearray(_HDR.pack(BATCH_MAGIC, len(frames), 0, seq & 0xFFFFFFFF, host_ns))
    for can_id, data in frames:
        out += _FRAME.pack(can_id, min(len(data), 8), 0, bytes(data).ljust(8, b"\0"))
    return bytes(out)


def parse_batch(buf: bytes) -> tuple[int, int, list[tuple[int, bytes]]]:
    magic, count, _r, seq, host_ns = _HDR.unpack_from(buf, 0)
    if magic != BATCH_MAGIC or count > MAX_BATCH or len(buf) < 20 + 16 * count:
        raise ValueError("malformed batch")
    frames = []
    for i in range(count):
        can_id, dlc, _flags, data = _FRAME.unpack_from(buf, 20 + 16 * i)
        frames.append((can_id, data[:8]))
    return seq, host_ns, frames
