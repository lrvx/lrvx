"""Validate Heikin-Ashi intervals at the Python binding boundary."""
from __future__ import annotations

import math
import sys
import unittest
from pathlib import Path

import numpy as np

# Prefer the package built by CMake when running from the source tree.
root = Path(__file__).resolve().parents[2]
for candidate in ("build/python", "build-audit/python", "build-py312/python"):
    path = root / candidate
    if path.is_dir():
        sys.path.insert(0, str(path))
        break

import lrvx  # noqa: E402


class HeikinAshiIntervalTest(unittest.TestCase):
    def setUp(self) -> None:
        self.ts = np.array([0, 1_000_000_000], dtype=np.int64)
        self.px = np.array([100.0, 155.0], dtype=np.float64)
        self.qty = np.array([1.0, 1.0], dtype=np.float64)
        self.is_buy = np.array([1, 1], dtype=np.uint8)

    def test_invalid_intervals_are_refused(self) -> None:
        for interval in (0.0, -60.0, 1e-10, math.nextafter(1e-9, 0.0), 1e10,
                         2**63 / 1e9, float("nan"), float("inf"), -float("inf")):
            with self.subTest(interval=interval):
                with self.assertRaisesRegex(ValueError, r"interval_seconds.*got "):
                    lrvx.aggregate_heikin_ashi_bars(
                        self.ts, self.px, self.qty, self.is_buy, interval_seconds=interval
                    )

    def test_nanosecond_and_microsecond_are_accepted(self) -> None:
        for interval in (1e-9, 1e-6):
            with self.subTest(interval=interval):
                bars = lrvx.aggregate_heikin_ashi_bars(
                    self.ts, self.px, self.qty, self.is_buy, interval_seconds=interval
                )
                self.assertEqual(len(bars), 1)


if __name__ == "__main__":
    unittest.main()
