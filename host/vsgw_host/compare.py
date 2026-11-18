"""Side-by-side comparison of scheduling modes.

Every telemetry packet carries one 250 ms latency window per subscriber.
The comparison groups those windows by *scenario* - scheduling mode, CPU
load and comfort-flood factor - so the same subscriber can be compared
under per-class priorities and under flat priorities with everything else
equal. Windows that straddle a scenario change are discarded.

The result can be written to JSON and CSV for the write-up. Telemetry that
came from tools/dev_mock_target.py is tagged ``source: mock`` and is kept
apart so invented numbers can never end up in a results file unmarked.
"""
from __future__ import annotations

import csv
import json
import threading
import time
from dataclasses import dataclass, field
from pathlib import Path

from .hist import Hist

SETTLE_WINDOWS = 2          # telemetry packets ignored after a scenario change
CLASS_ORDER = {"SAFETY": 0, "CONTROL": 1, "COMFORT": 2}


@dataclass
class Cell:
    cls: str
    deadline_us: int
    prio: int
    hist: Hist = field(default_factory=Hist)
    dropped_start: int | None = None
    dropped_end: int = 0
    windows: int = 0


def scenario_key(t: dict) -> tuple[str, str, int]:
    flood = int((t.get("host") or {}).get("comfort_flood", 1))
    return (str(t.get("mode", "?")), str(t.get("load", "?")), flood)


class Comparison:
    def __init__(self) -> None:
        self.lock = threading.Lock()
        self.cells: dict[tuple[tuple[str, str, int], str], Cell] = {}
        self.source = "target"
        self.started = time.time()
        self._last_key: tuple[str, str, int] | None = None
        self._settle = 0

    def reset(self) -> None:
        with self.lock:
            self.cells.clear()
            self.started = time.time()
            self._last_key = None
            self._settle = 0

    def feed(self, t: dict) -> None:
        key = scenario_key(t)
        src = str(t.get("source", "target"))
        with self.lock:
            if src != self.source:            # never mix real and mock data
                self.cells.clear()
                self.source = src
                self._last_key = None
            if key != self._last_key:
                self._last_key = key
                self._settle = SETTLE_WINDOWS
                return
            if self._settle > 0:
                self._settle -= 1
                return
            for s in t.get("subs") or []:
                name = str(s.get("name"))
                cell = self.cells.get((key, name))
                if cell is None:
                    cell = Cell(str(s.get("cls")), int(s.get("deadline_us", 0)), int(s.get("prio", 0)))
                    self.cells[(key, name)] = cell
                if cell.dropped_start is None:
                    cell.dropped_start = int(s.get("dropped", 0))
                cell.dropped_end = int(s.get("dropped", 0))
                if int(s.get("w_count", 0)) <= 0:
                    continue
                cell.windows += 1
                cell.hist.merge_window(s.get("w_count", 0), s.get("w_missed", 0),
                                       s.get("w_max", 0), s.get("buckets") or [])

    def rows(self) -> list[dict]:
        with self.lock:
            items = list(self.cells.items())
            source = self.source
        out = []
        for ((mode, load, flood), name), c in items:
            h = c.hist
            out.append({
                "source": source,
                "mode": mode, "load": load, "comfort_flood": flood,
                "subscriber": name, "cls": c.cls, "prio": c.prio, "deadline_us": c.deadline_us,
                "seconds": round(c.windows * 0.25, 2),
                "samples": h.count, "missed": h.missed,
                "miss_pct": round(100.0 * h.missed / h.count, 4) if h.count else 0.0,
                "dropped": max(0, c.dropped_end - (c.dropped_start or 0)),
                "p50_us": h.percentile(50), "p99_us": h.percentile(99),
                "p999_us": h.percentile(99.9), "max_us": h.max_us,
            })
        out.sort(key=lambda r: (r["load"], r["comfort_flood"], CLASS_ORDER.get(r["cls"], 9),
                                r["subscriber"], r["mode"] != "priority"))
        return out

    def snapshot(self) -> dict:
        return {"source": self.source, "started": self.started, "rows": self.rows()}

    def export(self, directory: Path, meta: dict | None = None) -> tuple[Path, Path]:
        snap = self.snapshot()
        snap["meta"] = meta or {}
        directory.mkdir(parents=True, exist_ok=True)
        stamp = time.strftime("%Y%m%d-%H%M%S")
        prefix = "MOCK-" if snap["source"] != "target" else ""
        jpath = directory / f"{prefix}run-{stamp}.json"
        cpath = directory / f"{prefix}run-{stamp}.csv"
        jpath.write_text(json.dumps(snap, indent=2), encoding="utf-8")
        rows = snap["rows"]
        with cpath.open("w", newline="", encoding="utf-8") as f:
            if rows:
                w = csv.DictWriter(f, fieldnames=list(rows[0].keys()))
                w.writeheader()
                w.writerows(rows)
        return jpath, cpath
