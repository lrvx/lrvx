"""``FeeSchedule.current_tier_index`` answers for a time, not for the last fill."""
from __future__ import annotations

import os
import sys
import unittest

build_dir = os.path.join(os.path.dirname(__file__), "..", "..", "build", "python")
sys.path.insert(0, os.path.abspath(build_dir))

import lrvx  # noqa: E402

DAY = 86_400 * 10**9
START = 1_766_000_000 * 10**9


class FeeTierIndexTimeTests(unittest.TestCase):

    def setUp(self) -> None:
        self.fees = lrvx.FeeSchedule.binance_um_futures()
        self.fees.record_fill(START, 60_000_000.0)
        self.high = self.fees.current_tier_index()

    def test_around_the_window(self):
        self.assertGreater(self.high, 0)
        self.assertEqual(self.fees.current_tier_index(START + 29 * DAY), self.high)
        self.assertEqual(self.fees.current_tier_index(START + 31 * DAY), 0)
        self.assertEqual(self.fees.current_tier_index(now_ns=START - DAY), self.high)
        self.assertEqual(self.fees.current_tier_index(), self.high)

    def test_without_a_time_it_follows_fee_for(self):
        self.assertAlmostEqual(
            self.fees.fee_for(START + 31 * DAY, 1_000_000.0, False), 400.0)
        self.assertEqual(self.fees.current_tier_index(), 0)
        self.assertEqual(self.fees.current_tier_index(START + 29 * DAY), self.high)


if __name__ == "__main__":
    unittest.main()
