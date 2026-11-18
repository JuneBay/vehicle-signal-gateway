"""Latency histogram identical to vsgw_hist in common/vsgw_proto.c.

Bucket 0 holds latencies under 1 us, bucket k holds [2^(k-1), 2^k) us and
the last bucket is open-ended. Percentiles return the upper bucket edge,
capped at the true maximum, exactly as vsgw_hist_percentile() does, so the
numbers on the dashboard match `cat /dev/vsgw/stats` on the target.
"""
from __future__ import annotations

import math
from dataclasses import dataclass, field

BUCKETS = 24


def bucket_of(us: int) -> int:
    if us <= 0:
        return 0
    b = 1
    while b < BUCKETS - 1 and us >= (1 << b):
        b += 1
    return b


@dataclass
class Hist:
    count: int = 0
    missed: int = 0
    max_us: int = 0
    bucket: list[int] = field(default_factory=lambda: [0] * BUCKETS)

    def add(self, latency_us: int, deadline_us: int = 0) -> None:
        self.count += 1
        if deadline_us and latency_us > deadline_us:
            self.missed += 1
        self.max_us = max(self.max_us, latency_us)
        self.bucket[bucket_of(latency_us)] += 1

    def merge_window(self, count: int, missed: int, max_us: int, buckets: list[int]) -> None:
        """Merge one 250 ms window as reported in gateway telemetry."""
        self.count += int(count)
        self.missed += int(missed)
        self.max_us = max(self.max_us, int(max_us))
        for i, v in enumerate(buckets[:BUCKETS]):
            self.bucket[i] += int(v)

    def percentile(self, pct: float) -> int:
        if self.count == 0:
            return 0
        target = max(1, math.ceil(self.count * pct / 100.0))
        acc = 0
        for i, n in enumerate(self.bucket):
            acc += n
            if acc >= target:
                if i == BUCKETS - 1:
                    return self.max_us
                edge = 1 if i == 0 else (1 << i)
                return edge if edge < self.max_us else self.max_us
        return self.max_us
