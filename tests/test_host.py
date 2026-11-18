"""Host-side tests: wire format, signal packing and simulator frame rates.

    python -m unittest discover -s tests -p "test_*.py"
"""
from __future__ import annotations

import socket
import sys
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "host"))

from vsgw_host.sim import SimState, Simulator, drive_values  # noqa: E402
from vsgw_host.wire import Catalogue, Signal, build_batch, parse_batch  # noqa: E402

CAT = Catalogue.load(ROOT / "spec" / "vehicle.json")


class WireTests(unittest.TestCase):
    def test_batch_roundtrip(self):
        frames = [(0x100, bytes(range(8))), (0x310, b"\x01\x02")]
        seq, ns, back = parse_batch(build_batch(7, 99, frames))
        self.assertEqual((seq, ns), (7, 99))
        self.assertEqual(back[0], frames[0])
        self.assertEqual(back[1][1][:2], b"\x01\x02")

    def test_signal_roundtrip_all(self):
        values = drive_values(27.0)          # mid-braking, exercises most signals
        for msg in CAT.messages:
            data = bytearray(8)
            for sig in msg.signals:
                if sig.name in values:
                    sig.insert(data, values[sig.name])
            for sig in msg.signals:
                if sig.name in values:
                    self.assertAlmostEqual(sig.extract(bytes(data)), values[sig.name],
                                           delta=sig.factor * 0.51 + 1e-9, msg=sig.name)

    def test_signed_clamp_matches_c(self):
        s = Signal("x", 4, 12, True, 0.5, 0.0)
        d = bytearray(8)
        s.insert(d, -100.0)
        self.assertEqual(s.extract(bytes(d)), -100.0)
        s.insert(d, 1e9)
        self.assertEqual(s.extract(bytes(d)), 2047 * 0.5)
        self.assertEqual(d[0] & 0x0F, 0)


class SimulatorRateTest(unittest.TestCase):
    def test_rates_follow_periods(self):
        rx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        rx.bind(("127.0.0.1", 0))
        rx.settimeout(0.2)
        port = rx.getsockname()[1]
        state = SimState(speedup=1.0)
        sim = Simulator(CAT, "127.0.0.1", state)
        sim.target = ("127.0.0.1", port)
        sim.start()
        counts: dict[int, int] = {}
        t_end = time.time() + 2.0
        while time.time() < t_end:
            try:
                data = rx.recv(4096)
            except socket.timeout:
                continue
            for cid, _ in parse_batch(data)[2]:
                counts[cid] = counts.get(cid, 0) + 1
        state.running = False
        rx.close()
        sim._thread.join(1.0)
        sim.sock.close()
        for msg in CAT.messages:
            expected = 2000 / msg.period_ms
            got = counts.get(msg.can_id, 0)
            self.assertGreater(got, expected * 0.8, msg.name)
            self.assertLess(got, expected * 1.2 + 2, msg.name)


if __name__ == "__main__":
    unittest.main()
