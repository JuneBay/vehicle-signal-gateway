"""Tests for the histogram mirror, scenario comparison, candump replay and
the generated files.

    python -m unittest discover -s tests -p "test_*.py"
"""
from __future__ import annotations

import json
import socket
import sys
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "host"))
sys.path.insert(0, str(ROOT / "tools"))

from vsgw_host import candump  # noqa: E402
from vsgw_host.compare import SETTLE_WINDOWS, Comparison  # noqa: E402
from vsgw_host.console import valid_target_cmd  # noqa: E402
from vsgw_host.hist import BUCKETS, Hist, bucket_of  # noqa: E402
from vsgw_host.sim import SimState  # noqa: E402
from vsgw_host.wire import Catalogue, parse_batch  # noqa: E402

CAT = Catalogue.load(ROOT / "spec" / "vehicle.json")


class HistTests(unittest.TestCase):
    """Same expectations as test_hist() in tests/test_proto.c."""

    def test_matches_c(self):
        h = Hist()
        for i in range(1, 1001):
            h.add(i, 900)
        self.assertEqual((h.count, h.missed, h.max_us), (1000, 100, 1000))
        self.assertEqual(h.percentile(50), 512)
        self.assertEqual(h.percentile(100), 1000)

    def test_overflow_bucket_reports_max(self):
        h = Hist()
        h.add(10)
        h.add(20_000_000)
        self.assertEqual(h.percentile(100), 20_000_000)
        self.assertEqual(h.bucket[BUCKETS - 1], 1)

    def test_bucket_edges(self):
        self.assertEqual(bucket_of(0), 0)
        self.assertEqual(bucket_of(1), 1)
        self.assertEqual(bucket_of(2), 2)
        self.assertEqual(bucket_of(3), 2)
        self.assertEqual(bucket_of(4), 3)
        self.assertEqual(bucket_of(1 << 30), BUCKETS - 1)


def packet(mode="priority", load="off", flood=1, source=None, w=None):
    w = w or {}
    sub = {"name": "brake_ecu", "cls": "SAFETY", "prio": 60 if mode == "priority" else 20,
           "deadline_us": 1000, "dropped": w.get("dropped", 0),
           "w_count": w.get("count", 4), "w_missed": w.get("missed", 0), "w_max": w.get("max", 40),
           "buckets": w.get("buckets", [0] * 5 + [4] + [0] * 18)}
    t = {"mode": mode, "load": load, "host": {"comfort_flood": flood}, "subs": [sub]}
    if source:
        t["source"] = source
    return t


class CompareTests(unittest.TestCase):
    def feed_n(self, cmp, n, **kw):
        for _ in range(n):
            cmp.feed(packet(**kw))

    def test_settle_and_grouping(self):
        cmp = Comparison()
        self.feed_n(cmp, 1 + SETTLE_WINDOWS + 3, mode="priority")
        self.feed_n(cmp, 1 + SETTLE_WINDOWS + 5, mode="flat",
                    w={"count": 4, "missed": 1, "max": 3000, "buckets": [0] * 12 + [4] + [0] * 11})
        rows = {r["mode"]: r for r in cmp.rows()}
        self.assertEqual(rows["priority"]["samples"], 12)
        self.assertEqual(rows["priority"]["missed"], 0)
        self.assertEqual(rows["flat"]["samples"], 20)
        self.assertEqual(rows["flat"]["missed"], 5)
        self.assertEqual(rows["flat"]["max_us"], 3000)
        self.assertEqual(rows["flat"]["p99_us"], 3000)      # bucket 12 edge 4096 capped at max
        self.assertEqual(rows["priority"]["p99_us"], 32)
        self.assertEqual(rows["flat"]["seconds"], 1.25)

    def test_load_and_flood_are_separate_scenarios(self):
        cmp = Comparison()
        self.feed_n(cmp, 5, load="off")
        self.feed_n(cmp, 5, load="mix x8 @30")
        self.feed_n(cmp, 5, load="mix x8 @30", flood=50)
        self.assertEqual(len(cmp.rows()), 3)

    def test_dropped_is_a_delta(self):
        cmp = Comparison()
        # the first 1 + SETTLE_WINDOWS packets are skipped, counting starts at 104
        for d in (100, 100, 100, 104, 110):
            cmp.feed(packet(w={"dropped": d}))
        self.assertEqual(cmp.rows()[0]["dropped"], 6)

    def test_pause_and_separate_runs(self):
        # Every (re)entry into a scenario skips 1 + SETTLE_WINDOWS packets.
        # Drops are counted only between two filed packets of the same run.
        cmp = Comparison()
        for _ in range(1 + SETTLE_WINDOWS + 2):              # run A1: 2 windows filed
            cmp.feed(packet(w={"dropped": 0}))
        cmp.pause()
        for d in (500, 900):                                   # paused: nothing filed
            cmp.feed(packet(load="mix x8 @15", w={"dropped": d, "count": 4, "missed": 4}))
        cmp.resume()
        for d in (900, 900, 900, 910, 915):                    # run B: windows at 910, 915
            cmp.feed(packet(load="mix x8 @15", w={"dropped": d}))
        cmp.pause()
        cmp.resume()
        for d in (1000, 1000, 1000, 1003):                     # run A2: one window at 1003
            cmp.feed(packet(w={"dropped": d}))
        rows = {r["load"]: r for r in cmp.rows()}
        a, b = rows["off"], rows["mix x8 @15"]
        self.assertEqual(a["samples"], 4 * 3)
        self.assertEqual(a["dropped"], 0)                      # drops between runs are not A's
        self.assertEqual(b["samples"], 4 * 2)
        self.assertEqual(b["missed"], 0)
        self.assertEqual(b["dropped"], 915 - 910)

    def test_mock_never_mixes_with_target(self):
        cmp = Comparison()
        self.feed_n(cmp, 6)
        self.assertEqual(cmp.snapshot()["source"], "target")
        self.feed_n(cmp, 6, source="mock")
        snap = cmp.snapshot()
        self.assertEqual(snap["source"], "mock")
        self.assertTrue(all(r["source"] == "mock" for r in snap["rows"]))
        self.assertEqual(snap["rows"][0]["samples"], 4 * (6 - 1 - SETTLE_WINDOWS))
        with tempfile.TemporaryDirectory() as d:
            j, c = cmp.export(Path(d))
            self.assertTrue(j.name.startswith("MOCK-"))
            self.assertEqual(json.loads(j.read_text())["source"], "mock")
            self.assertIn("p99_us", c.read_text().splitlines()[0])


class ConsoleHttpTests(unittest.TestCase):
    def test_routes(self):
        import threading
        import urllib.error
        import urllib.request
        from http.server import ThreadingHTTPServer
        from vsgw_host.console import Hub, make_handler
        srv = ThreadingHTTPServer(("127.0.0.1", 0), make_handler(Hub(), Comparison(), SimState(), "127.0.0.1", {}))
        threading.Thread(target=srv.serve_forever, daemon=True).start()
        base = f"http://127.0.0.1:{srv.server_address[1]}"
        try:
            for path in ("/", "/index.html", "/?view=public"):
                with urllib.request.urlopen(base + path, timeout=5) as r:
                    self.assertEqual(r.status, 200, path)
                    self.assertIn(b"Signal Gateway Console", r.read())
            with urllib.request.urlopen(base + "/compare?x=1", timeout=5) as r:
                self.assertIn("rows", json.loads(r.read()))
            req = urllib.request.Request(base + "/cmd", data=b'{"kind":"target","text":"rm -rf /"}', method="POST")
            with self.assertRaises(urllib.error.HTTPError) as cm:
                urllib.request.urlopen(req, timeout=5)
            self.assertEqual(cm.exception.code, 400)
        finally:
            srv.shutdown()
            srv.server_close()


class ConsoleTests(unittest.TestCase):
    def test_target_command_allowlist(self):
        for ok in ("mode flat", "mode priority", "load 8 mix", "load off", "kill infotainment", "reset"):
            self.assertTrue(valid_target_cmd(ok), ok)
        for bad in ("", "shutdown", "rm -rf /", "mode " + "x" * 200):
            self.assertFalse(valid_target_cmd(bad), bad)


class CandumpTests(unittest.TestCase):
    def test_parse_and_skip(self):
        st = candump.ParseStats()
        frames = candump.parse_lines([
            "(1700000000.002000) can0 110#0011",
            "(1700000000.001000) can0 100#0011223344556677",
            "(1700000000.003000) can0 18DAF110#01",
            "(1700000000.004000) can0 100##1001122",       # CAN FD: skipped
            "(1700000000.005000) can0 100#R",               # remote frame: skipped
            "(1700000000.006000) can0 20000080#0000000000000000",  # error frame: skipped
            "garbage",
            "",
        ], st)
        self.assertEqual((st.frames, st.skipped), (3, 4))
        self.assertEqual([f.can_id for f in frames], [0x100, 0x110, 0x18DAF110])
        self.assertTrue(frames[2].extended)
        self.assertEqual(frames[0].data, bytes.fromhex("0011223344556677"))

    def test_format_roundtrip(self):
        src = candump.make_sample(CAT, 1.0)
        back = candump.parse_lines([candump.format_frame(f) for f in src])
        self.assertEqual(len(back), len(src))
        for a, b in zip(src, back):
            self.assertEqual((a.can_id, a.data), (b.can_id, b.data))
            self.assertAlmostEqual(a.t, b.t, places=6)

    def test_sample_rates(self):
        frames = candump.make_sample(CAT, 2.0)
        for msg in CAT.messages:
            n = sum(1 for f in frames if f.can_id == msg.can_id)
            self.assertEqual(n, 2000 // msg.period_ms, msg.name)
        climate = next(f for f in frames if f.can_id == 0x300)
        self.assertEqual(len(climate.data), 4)          # dlc from the catalogue

    def test_replay_keeps_timing(self):
        frames = candump.make_sample(CAT, 1.0)
        rx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        rx.bind(("127.0.0.1", 0))
        rx.settimeout(0.3)
        rp = candump.Replayer(frames, "127.0.0.1", SimState(speedup=1.0))
        rp.target = ("127.0.0.1", rx.getsockname()[1])
        t0 = time.perf_counter()
        rp.start()
        got = []
        while True:
            try:
                got += parse_batch(rx.recv(4096))[2]
            except socket.timeout:
                break
        elapsed = time.perf_counter() - t0 - 0.3
        rp.join(1.0)
        rx.close()
        rp.sock.close()
        self.assertEqual(len(got), len(frames))
        self.assertEqual([c for c, _ in got], [f.can_id for f in frames])
        self.assertGreater(elapsed, 0.9)
        self.assertLess(elapsed, 1.5)


class GeneratedFilesTests(unittest.TestCase):
    def test_catalogue_c_is_current(self):
        import gen_catalogue
        spec = json.loads((ROOT / "spec" / "vehicle.json").read_text(encoding="utf-8"))
        self.assertEqual(gen_catalogue.generate(spec),
                         (ROOT / "common" / "catalogue_gen.c").read_text(encoding="utf-8"),
                         "run: python tools/gen_catalogue.py")

    def test_vectors_are_current(self):
        import make_vectors
        self.assertEqual(make_vectors.generate(CAT),
                         (ROOT / "tests" / "vectors" / "frames.txt").read_text(encoding="utf-8"),
                         "run: python tools/make_vectors.py")


if __name__ == "__main__":
    unittest.main()
