"""Tests for ``lrvx.OrderBook`` tick handling and delta-fed window tracking.

Mirrors tests/test_nlevel_order_book_window.cpp through the Python binding,
which reads the same book the engine does.

Run from repo root:
    PYTHONPATH=build/python python3 python/tests/test_order_book_window.py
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


def _arr(values) -> np.ndarray:
    return np.array(values, dtype=np.float64)


class TickSizeValidationTests(unittest.TestCase):
    def test_zero_tick_size_is_rejected(self) -> None:
        with self.assertRaises(ValueError):
            lrvx.OrderBook(0.0)

    def test_negative_tick_size_is_rejected(self) -> None:
        with self.assertRaises(ValueError):
            lrvx.OrderBook(-0.01)

    def test_positive_tick_size_is_accepted(self) -> None:
        book = lrvx.OrderBook(0.01)
        self.assertIsNone(book.best_bid())


class TinyTickSizeTests(unittest.TestCase):
    """A 1e-8 tick is a raw divisor of 1 at a price scale of 1e8, which is what
    the sub-cent pairs quote in. Every level used to collapse onto one index."""

    def test_levels_stay_apart_at_one_satoshi(self) -> None:
        book = lrvx.OrderBook(1e-8)
        book.apply_snapshot(_arr([1e-5]), _arr([1.0]),
                            _arr([1.002e-5]), _arr([1.0]))

        self.assertAlmostEqual(book.best_bid(), 1e-5, places=12)
        self.assertAlmostEqual(book.best_ask(), 1.002e-5, places=12)
        self.assertFalse(book.is_crossed())
        self.assertAlmostEqual(book.spread(), 2e-8, places=12)
        self.assertAlmostEqual(book.mid(), 1.001e-5, places=12)

    def test_levels_stay_apart_at_two_satoshi(self) -> None:
        book = lrvx.OrderBook(2e-8)
        book.apply_snapshot(_arr([1e-5]), _arr([1.0]),
                            _arr([1.002e-5]), _arr([1.0]))

        self.assertAlmostEqual(book.best_bid(), 1e-5, places=12)
        self.assertAlmostEqual(book.best_ask(), 1.002e-5, places=12)
        self.assertFalse(book.is_crossed())


class MidTests(unittest.TestCase):
    def test_mid_is_the_average_of_both_sides(self) -> None:
        book = lrvx.OrderBook(5e-8)
        book.apply_snapshot(_arr([1e-5]), _arr([1.0]),
                            _arr([1.01e-5]), _arr([1.0]))

        expected = (book.best_bid() + book.best_ask()) / 2
        self.assertAlmostEqual(book.mid(), expected, places=12)


class DeltaDriftTests(unittest.TestCase):
    """A delta feed re-sends a snapshot only on connect and on a sequence gap,
    so the tick window has to follow the market between the two."""

    def test_book_survives_a_long_delta_only_drift(self) -> None:
        tick = 0.1
        book = lrvx.OrderBook(tick)

        bid_top, ask_top = 59999.9, 60000.1
        depth = 10
        book.apply_snapshot(
            _arr([round(bid_top - k * tick, 8) for k in range(depth)]),
            _arr([1.0] * depth),
            _arr([round(ask_top + k * tick, 8) for k in range(depth)]),
            _arr([1.0] * depth))

        for step in range(1, 601):
            new_bid = round(bid_top + step * tick, 8)
            new_ask = round(ask_top + step * tick, 8)
            book.apply_delta(
                _arr([new_bid, round(new_bid - depth * tick, 8)]), _arr([1.0, 0.0]),
                _arr([round(new_ask + (depth - 1) * tick, 8), round(new_ask - tick, 8)]),
                _arr([1.0, 0.0]))

            self.assertIsNotNone(book.best_bid(), f"bid side went dark at step {step}")
            self.assertIsNotNone(book.best_ask(), f"ask side went dark at step {step}")
            self.assertAlmostEqual(book.best_bid(), new_bid, places=6,
                                   msg=f"at step {step}")
            self.assertAlmostEqual(book.best_ask(), new_ask, places=6,
                                   msg=f"at step {step}")


class WiderThanTheWindowTests(unittest.TestCase):
    """The book of the binding keeps 8192 ticks around the touch at hand. These
    books are several times as wide."""

    TICK = 0.01

    def _prices(self, ticks) -> np.ndarray:
        return np.round(np.asarray(ticks, dtype=np.float64) * self.TICK, 8)

    def _deep_book(self, best_first: bool = True):
        # 300 levels of a side, 100 ticks apart: 30000 ticks of depth on each.
        bid_ticks = 1_000_000 - 100 * np.arange(300)
        ask_ticks = 1_000_001 + 100 * np.arange(300)
        qty = np.arange(1.0, 301.0)
        order = slice(None) if best_first else slice(None, None, -1)
        book = lrvx.OrderBook(self.TICK)
        book.apply_snapshot(self._prices(bid_ticks)[order], qty[order],
                            self._prices(ask_ticks)[order], qty[order])
        return book, bid_ticks, ask_ticks, qty

    def test_a_deep_snapshot_shows_the_touch_and_every_level(self) -> None:
        for best_first in (True, False):
            with self.subTest(best_first=best_first):
                book, bid_ticks, ask_ticks, qty = self._deep_book(best_first)
                self.assertAlmostEqual(book.best_bid(), 10000.00, places=6)
                self.assertAlmostEqual(book.best_ask(), 10000.01, places=6)
                self.assertAlmostEqual(book.spread(), 0.01, places=6)
                self.assertFalse(book.is_crossed())
                for levels, ticks in ((book.get_bids(1000), bid_ticks),
                                      (book.get_asks(1000), ask_ticks)):
                    self.assertEqual(levels.shape, (300, 2))
                    np.testing.assert_allclose(levels[:, 0], self._prices(ticks), atol=1e-6)
                    np.testing.assert_allclose(levels[:, 1], qty)
                self.assertAlmostEqual(book.bid_at_price(self._prices([bid_ticks[-1]])[0]), 300.0)
                self.assertAlmostEqual(book.ask_at_price(self._prices([ask_ticks[-1]])[0]), 300.0)
                filled, _ = book.consume_bids(1e6)
                self.assertAlmostEqual(filled, float(qty.sum()), places=6)
                filled, _ = book.consume_asks(1e6)
                self.assertAlmostEqual(filled, float(qty.sum()), places=6)

    def test_a_delta_feed_jumps_past_the_window_and_comes_back(self) -> None:
        book, bid_ticks, ask_ticks, _ = self._deep_book()
        none = _arr([])

        # 20000 ticks up. The bids stay behind, the asks on the way are taken.
        taken = ask_ticks[ask_ticks <= 1_020_000]
        book.apply_delta(self._prices([1_020_000]), _arr([7.0]),
                         self._prices([*taken, 1_020_001]),
                         _arr([0.0] * len(taken) + [8.0]))
        self.assertAlmostEqual(book.best_bid(), 10200.00, places=6)
        self.assertAlmostEqual(book.best_ask(), 10200.01, places=6)
        self.assertAlmostEqual(book.bid_at_price(10000.00), 1.0)
        self.assertEqual(len(book.get_bids(1000)), 301)

        # And back: the bids that nobody removed are the touch again.
        book.apply_delta(self._prices([1_020_000]), _arr([0.0]), none, none)
        self.assertAlmostEqual(book.best_bid(), 10000.00, places=6)
        self.assertAlmostEqual(book.best_ask(), 10200.01, places=6)
        self.assertAlmostEqual(book.spread(), 200.01, places=6)
        self.assertEqual(len(book.get_bids(1000)), 300)

        book.clear()
        self.assertIsNone(book.best_bid())
        self.assertIsNone(book.best_ask())
        self.assertEqual(len(book.get_bids(1000)), 0)
        self.assertAlmostEqual(book.bid_at_price(self._prices([bid_ticks[-1]])[0]), 0.0)


if __name__ == "__main__":
    unittest.main()
