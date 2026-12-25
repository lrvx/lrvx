"""aggregate_time_bars refuses an interval it cannot divide by (#708)."""

from __future__ import annotations

import math
import sys
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
for cand in ("build/python", "build-audit/python", "build-py312/python"):
    p = REPO_ROOT / cand
    if p.is_dir():
        sys.path.insert(0, str(p))
        break

import numpy as np  # noqa: E402

import lrvx  # noqa: E402


class TimeBarIntervalTest(unittest.TestCase):
    def setUp(self) -> None:
        self.ts = np.array([0, 1_000, 2_000], dtype=np.int64)
        self.px = np.array([1.0, 2.0, 3.0])
        self.qty = np.array([1.0, 1.0, 1.0])
        self.is_buy = np.array([1, 1, 1], dtype=np.uint8)

    def test_interval_below_one_nanosecond_is_refused(self) -> None:
        for interval, got in (
            (0.0, "0"),
            (-60.0, "-60"),
            (1e-10, "1e-10"),
            (math.nan, "nan"),
            (math.inf, "inf"),
            (1e10, "1e\\+10"),
        ):
            with self.subTest(interval_seconds=interval):
                with self.assertRaisesRegex(ValueError, f"interval_seconds.*got {got}$"):
                    lrvx.aggregate_time_bars(self.ts, self.px, self.qty, self.is_buy, interval_seconds=interval)

    def test_interval_of_one_microsecond_is_taken(self) -> None:
        bars = lrvx.aggregate_time_bars(self.ts, self.px, self.qty, self.is_buy, interval_seconds=1e-6)
        self.assertEqual(list(bars["start_time_ns"]), [0, 1_000])


if __name__ == "__main__":
    unittest.main()
