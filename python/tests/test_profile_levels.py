"""python/tests/test_profile_levels.py

VolumeProfile, FootprintBar and MarketProfile keep every price level and
every period of a session, however many there are.

Run from repo root:
    PYTHONPATH=build/python python3 -m pytest python/tests/test_profile_levels.py
"""
from __future__ import annotations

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

PERIOD_NS = 30 * 60 * 1_000_000_000

# A moment in 2026 that is not on a half-hour boundary.
NOW_NS = 1_770_000_000_000_000_000


def _tape(levels, trades, seed):
    """Random trades at whole prices from 1000 on, each price at least once."""
    rng = np.random.default_rng(seed)
    first = rng.permutation(levels)
    rest = rng.integers(0, levels, trades - levels)
    prices = 1000.0 + np.concatenate([first, rest])
    quantities = rng.integers(1, 50, trades).astype(np.float64)
    is_buy = rng.integers(0, 2, trades).astype(np.uint8)
    return prices, quantities, is_buy


def _first_seen(prices):
    return list(dict.fromkeys(prices.tolist()))


class VolumeProfileLevels(unittest.TestCase):
    def setUp(self):
        self.prices, self.quantities, self.is_buy = _tape(1000, 5000, seed=1)
        self.vp = lrvx.VolumeProfile(tick_size=1.0)
        self.vp.add_trades(self.prices, self.quantities, self.is_buy)

    def test_every_level_is_kept(self):
        notional = self.prices * self.quantities
        buys = self.is_buy == 1
        levels = self.vp.levels()

        self.assertEqual(self.vp.num_levels(), 1000)
        self.assertEqual([lvl["price"] for lvl in levels], _first_seen(self.prices))
        for lvl in levels:
            at = self.prices == lvl["price"]
            self.assertEqual(lvl["volume"], notional[at].sum())
            self.assertEqual(lvl["buy_volume"], notional[at & buys].sum())
            self.assertEqual(lvl["sell_volume"], notional[at & ~buys].sum())
            self.assertEqual(lvl["delta"], lvl["buy_volume"] - lvl["sell_volume"])
            self.assertEqual(self.vp.volume_at(lvl["price"]), lvl["volume"])

        self.assertEqual(self.vp.total_volume(), notional.sum())
        self.assertEqual(self.vp.total_volume(), sum(lvl["volume"] for lvl in levels))
        self.assertEqual(self.vp.total_delta(), sum(lvl["delta"] for lvl in levels))

    def test_add_trade_and_add_trades_agree(self):
        one_by_one = lrvx.VolumeProfile(tick_size=1.0)
        for price, quantity, is_buy in zip(self.prices, self.quantities, self.is_buy):
            one_by_one.add_trade(price, quantity, bool(is_buy))

        self.assertEqual(one_by_one.levels(), self.vp.levels())
        self.assertEqual(one_by_one.total_volume(), self.vp.total_volume())
        self.assertEqual(one_by_one.poc(), self.vp.poc())
        self.assertEqual(one_by_one.value_area_low(), self.vp.value_area_low())
        self.assertEqual(one_by_one.value_area_high(), self.vp.value_area_high())

    def test_value_area_holds_seventy_percent_around_the_poc(self):
        levels = self.vp.levels()
        low, high = self.vp.value_area_low(), self.vp.value_area_high()
        inside = sum(lvl["volume"] for lvl in levels if low <= lvl["price"] <= high)

        self.assertEqual(self.vp.poc(), max(levels, key=lambda lvl: lvl["volume"])["price"])
        self.assertLessEqual(low, self.vp.poc())
        self.assertGreaterEqual(high, self.vp.poc())
        self.assertGreaterEqual(inside, 0.7 * self.vp.total_volume())

    def test_clear(self):
        last = float(self.prices[-1])
        self.vp.clear()
        self.assertEqual(self.vp.num_levels(), 0)
        self.assertEqual(self.vp.levels(), [])
        self.assertEqual(self.vp.total_volume(), 0.0)
        self.assertEqual(self.vp.total_delta(), 0.0)
        self.assertEqual(self.vp.volume_at(last), 0.0)

        self.vp.add_trade(last, 2.0, True)
        self.assertEqual(self.vp.num_levels(), 1)
        self.assertEqual(self.vp.volume_at(last), 2.0 * last)
        self.assertEqual(self.vp.poc(), last)


class FootprintBarLevels(unittest.TestCase):
    def setUp(self):
        self.prices, self.quantities, self.is_buy = _tape(400, 3000, seed=2)
        self.fp = lrvx.FootprintBar(tick_size=1.0)
        self.fp.add_trades(self.prices, self.quantities, self.is_buy)

    def test_every_level_is_kept(self):
        buys = self.is_buy == 1
        levels = self.fp.levels()

        self.assertEqual(self.fp.num_levels(), 400)
        self.assertEqual([lvl["price"] for lvl in levels], _first_seen(self.prices))
        for lvl in levels:
            at = self.prices == lvl["price"]
            self.assertEqual(lvl["ask_volume"], self.quantities[at & buys].sum())
            self.assertEqual(lvl["bid_volume"], self.quantities[at & ~buys].sum())
            self.assertEqual(lvl["total_volume"], self.quantities[at].sum())

        self.assertEqual(self.fp.total_volume(), self.quantities.sum())
        self.assertEqual(
            self.fp.total_delta(),
            self.quantities[buys].sum() - self.quantities[~buys].sum(),
        )

    def test_add_trade_and_add_trades_agree(self):
        one_by_one = lrvx.FootprintBar(tick_size=1.0)
        for price, quantity, is_buy in zip(self.prices, self.quantities, self.is_buy):
            one_by_one.add_trade(price, quantity, bool(is_buy))

        self.assertEqual(one_by_one.levels(), self.fp.levels())
        self.assertEqual(one_by_one.total_delta(), self.fp.total_delta())

    def test_pressure_is_found_among_the_late_levels(self):
        self.fp.add_trade(5000.0, 100_000.0, True)
        self.fp.add_trade(5001.0, 100_000.0, False)
        self.assertEqual(self.fp.highest_buying_pressure(), 5000.0)
        self.assertEqual(self.fp.highest_selling_pressure(), 5001.0)

    def test_clear(self):
        last = float(self.prices[-1])
        self.fp.clear()
        self.assertEqual(self.fp.num_levels(), 0)
        self.assertEqual(self.fp.levels(), [])
        self.assertEqual(self.fp.total_volume(), 0.0)

        self.fp.add_trade(last, 2.0, False)
        self.assertEqual(self.fp.num_levels(), 1)
        self.assertEqual(self.fp.total_volume(), 2.0)
        self.assertEqual(self.fp.total_delta(), -2.0)


class MarketProfileLevels(unittest.TestCase):
    def _profile(self, session_start_ns=NOW_NS):
        return lrvx.MarketProfile(
            tick_size=1.0, period_minutes=30, session_start_ns=session_start_ns
        )

    def test_every_level_is_kept(self):
        prices = _tape(700, 700, seed=3)[0]
        n = len(prices)
        mp = self._profile()
        mp.add_trades(
            np.full(n, NOW_NS, dtype=np.int64), prices, np.ones(n), np.ones(n, dtype=np.uint8)
        )
        self.assertEqual(mp.num_levels(), 700)
        self.assertEqual([lvl["price"] for lvl in mp.levels()], prices.tolist())
        self.assertEqual(sorted(mp.single_prints()), sorted(prices.tolist()))

    def test_round_the_clock_session(self):
        mp = self._profile()
        for period in range(48):
            mp.add_trade(NOW_NS + period * PERIOD_NS, 100.0, 1.0, True)
            mp.add_trade(NOW_NS + period * PERIOD_NS, 200.0 + period, 1.0, True)
            self.assertEqual(mp.current_period(), period)

        counts = {lvl["price"]: lvl["tpo_count"] for lvl in mp.levels()}
        self.assertEqual(counts.pop(100.0), 48)
        self.assertEqual(counts, {200.0 + period: 1 for period in range(48)})
        self.assertEqual(sorted(mp.single_prints()), sorted(counts))
        self.assertEqual(mp.poc(), 100.0)
        self.assertTrue(mp.is_poor_high())
        self.assertFalse(mp.is_poor_low())

    def test_add_trade_and_add_trades_agree(self):
        prices, quantities, is_buy = _tape(500, 6000, seed=4)
        offsets = np.random.default_rng(5).integers(-PERIOD_NS, 100 * PERIOD_NS, len(prices))
        timestamps = NOW_NS + offsets

        for start_ns in (NOW_NS, 0):
            with self.subTest(session_start_ns=start_ns):
                at_once = self._profile(start_ns)
                at_once.add_trades(timestamps, prices, quantities, is_buy)
                one_by_one = self._profile(start_ns)
                for trade in zip(timestamps, prices, quantities, is_buy):
                    one_by_one.add_trade(int(trade[0]), trade[1], trade[2], bool(trade[3]))

                self.assertEqual(one_by_one.levels(), at_once.levels())
                self.assertEqual(one_by_one.current_period(), at_once.current_period())
                for name in (
                    "poc",
                    "value_area_low",
                    "value_area_high",
                    "initial_balance_low",
                    "initial_balance_high",
                    "single_prints",
                    "is_poor_high",
                    "is_poor_low",
                ):
                    self.assertEqual(getattr(one_by_one, name)(), getattr(at_once, name)(), name)

    def test_trades_before_the_session_start_are_left_out(self):
        mp = self._profile()
        mp.add_trade(NOW_NS - 1, 50.0, 1.0, True)
        self.assertEqual(mp.num_levels(), 0)

        mp.add_trade(NOW_NS + PERIOD_NS, 100.0, 1.0, True)
        mp.add_trade(NOW_NS - 1, 50.0, 1.0, True)
        mp.add_trade(NOW_NS - 1, 100.0, 1.0, True)
        self.assertEqual(
            mp.levels(), [{"price": 100.0, "tpo_count": 1, "is_single_print": True}]
        )
        self.assertEqual(mp.current_period(), 1)

    def test_without_a_start_the_first_trade_is_in_period_zero(self):
        boundary = NOW_NS - NOW_NS % PERIOD_NS
        mp = self._profile(session_start_ns=0)
        mp.add_trade(NOW_NS, 100.0, 1.0, True)
        mp.add_trade(boundary + PERIOD_NS - 1, 101.0, 1.0, True)
        self.assertEqual(mp.current_period(), 0)
        mp.add_trade(boundary + PERIOD_NS, 102.0, 1.0, True)
        self.assertEqual(mp.current_period(), 1)
        mp.add_trade(boundary + 47 * PERIOD_NS, 103.0, 1.0, True)
        self.assertEqual(mp.current_period(), 47)
        self.assertEqual(mp.num_levels(), 4)

    def test_initial_balance_is_the_range_of_the_first_two_periods(self):
        mp = self._profile()
        for period, price in ((0, 100.0), (0, 104.0), (1, 97.0), (1, 108.0), (2, 90.0), (40, 120.0)):
            mp.add_trade(NOW_NS + period * PERIOD_NS, price, 1.0, True)
        self.assertEqual(mp.initial_balance_low(), 97.0)
        self.assertEqual(mp.initial_balance_high(), 108.0)

    def test_clear_keeps_the_session_start(self):
        mp = self._profile()
        mp.add_trade(NOW_NS + 30 * PERIOD_NS, 100.0, 1.0, True)
        mp.clear()
        self.assertEqual(mp.num_levels(), 0)
        self.assertEqual(mp.levels(), [])
        self.assertEqual(mp.single_prints(), [])
        self.assertEqual(mp.current_period(), 0)

        mp.add_trade(NOW_NS - 1, 100.0, 1.0, True)
        self.assertEqual(mp.num_levels(), 0)
        mp.add_trade(NOW_NS + 48 * PERIOD_NS, 100.0, 1.0, True)
        self.assertEqual(mp.current_period(), 48)

    def test_clear_without_a_start_begins_the_session_again(self):
        mp = self._profile(session_start_ns=0)
        for day in range(3):
            first = NOW_NS + day * 48 * PERIOD_NS
            mp.add_trade(first, 100.0, 1.0, True)
            self.assertEqual(mp.current_period(), 0)
            mp.add_trade(first + PERIOD_NS, 101.0, 1.0, True)
            self.assertEqual(mp.current_period(), 1)
            self.assertEqual(mp.initial_balance_high(), 101.0)
            mp.clear()


if __name__ == "__main__":
    unittest.main(verbosity=2)
