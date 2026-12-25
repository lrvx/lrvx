"""python/tests/test_bar_size_limits.py

A tick count, volume threshold or range size of zero (or a negative one) makes
the close test hold on every trade, so `lrvx.aggregate_*_bars` used to return
one bar per trade after the first. The sizes are refused before a trade is
read; test_renko_gap_bricks.py has the same case for Renko.

Run from repo root:
    PYTHONPATH=build/python python3 -m pytest python/tests/test_bar_size_limits.py
"""
from __future__ import annotations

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

TRADES = (
    np.array([0, 1_000_000_000, 2_000_000_000], dtype=np.int64),
    np.array([1.0, 1.00000001, 1.00000002], dtype=np.float64),
    np.array([1.0, 1.0, 1.0], dtype=np.float64),
    np.array([1, 1, 1], dtype=np.uint8),
)


class BarSizeLimitsTest(unittest.TestCase):
    def test_a_size_below_the_smallest_one_is_refused(self) -> None:
        cases = (
            (lrvx.aggregate_tick_bars, "tick_count", (0,)),
            (lrvx.aggregate_volume_bars, "volume_threshold", (0.0, -5.0, 4e-9)),
            (lrvx.aggregate_range_bars, "range_size", (0.0, -1.0, 4e-9)),
        )
        for aggregate, name, sizes in cases:
            for size in sizes:
                with self.subTest(name=name, size=size):
                    with self.assertRaisesRegex(ValueError, f"{name} .*got {size:g}$"):
                        aggregate(*TRADES, **{name: size})

    def test_the_smallest_size_is_accepted(self) -> None:
        self.assertEqual(len(lrvx.aggregate_tick_bars(*TRADES, tick_count=1)), 2)
        self.assertEqual(len(lrvx.aggregate_volume_bars(*TRADES, volume_threshold=1e-8)), 2)
        # The first bar needs its second trade to span one raw price unit.
        self.assertEqual(len(lrvx.aggregate_range_bars(*TRADES, range_size=1e-8)), 1)


if __name__ == "__main__":
    unittest.main()
