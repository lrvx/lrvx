"""Regression tests for ``lrvx.correlation`` precision and edge cases.

Run from repo root:
    PYTHONPATH=build/python python3 -m pytest python/tests/test_correlation.py
"""
from __future__ import annotations

import math
import sys
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
for cand in ("build/python", "build-py312/python"):
    p = REPO_ROOT / cand
    if p.is_dir():
        sys.path.insert(0, str(p))
        break

import numpy as np  # noqa: E402

import lrvx  # noqa: E402


class CorrelationPrecisionTests(unittest.TestCase):
    def test_large_timestamps_straight_line_is_one(self) -> None:
        seconds = 1_700_000_000.0 + np.arange(100)
        price = np.arange(100.0)
        for scale in (1.0, 1e3, 1e9):
            value = lrvx.correlation(seconds * scale, price)
            self.assertLessEqual(value, 1.0)
            self.assertGreaterEqual(value, -1.0)
            self.assertAlmostEqual(value, 1.0, places=10)

    def test_falling_line_is_minus_one(self) -> None:
        x = 1_700_000_000.0 + np.arange(50)
        y = 100.0 - np.arange(50)
        self.assertAlmostEqual(lrvx.correlation(x, y), -1.0, places=12)

    def test_constant_series_is_zero(self) -> None:
        x = 1_700_000_000.0 + np.arange(20)
        y = np.full(20, 7.5)
        self.assertEqual(lrvx.correlation(x, y), 0.0)
        self.assertEqual(lrvx.correlation(y, x), 0.0)
        self.assertEqual(lrvx.correlation(np.full(10, 0.1), np.full(10, 0.7)), 0.0)
        self.assertEqual(lrvx.correlation(np.full(10, 0.1), np.full(10, 0.1)), 0.0)

    def test_fewer_than_two_points_is_zero(self) -> None:
        self.assertEqual(lrvx.correlation(np.array([]), np.array([])), 0.0)
        self.assertEqual(lrvx.correlation(np.array([1.0]), np.array([2.0])), 0.0)

    def test_random_matches_numpy_corrcoef(self) -> None:
        rng = np.random.default_rng(123)
        for offset in (0.0, 1e6):
            x = offset + rng.normal(size=500)
            y = 3.0 * rng.normal(size=500) - 0.5 * x
            self.assertAlmostEqual(
                lrvx.correlation(x, y),
                float(np.corrcoef(x, y)[0, 1]),
                places=10,
            )

    def test_large_magnitude_does_not_overflow(self) -> None:
        i = np.arange(100, dtype=np.float64)
        x = 1e100 + i * 1e90
        y = 2e100 + i * 2e90
        self.assertAlmostEqual(lrvx.correlation(x, y), 1.0, places=10)

    def test_nan_in_data_is_nan(self) -> None:
        x = np.arange(10.0)
        y = np.arange(10.0)
        x[3] = np.nan
        self.assertTrue(math.isnan(lrvx.correlation(x, y)))
