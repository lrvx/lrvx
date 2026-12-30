"""Conditional orders through the Python SimulatedExecutor binding.

submit_order accepts stop_market / stop_limit / tp_market / tp_limit /
trailing_stop -- the names order_type_names.h defines -- and the
trigger must actually reach
Order::triggerPrice (respectively trailingOffset / trailingCallbackRate)
on the C++ side. Before the fix the binding dropped the trigger: a BUY
stop fired on the first trade at any price and a SELL stop never fired.
Each test drives the simulated clock + trade feed directly.
"""
from __future__ import annotations

import sys
import unittest
from pathlib import Path

import numpy as np

REPO_ROOT = Path(__file__).resolve().parents[2]
for cand in ("build/python", "build-py312/python"):
    p = REPO_ROOT / cand
    if p.is_dir():
        sys.path.insert(0, str(p))
        break

import lrvx  # noqa: E402

NS = 1_000_000_000


class _Sim:
    """Tiny driver: seed trades with advancing timestamps."""

    def __init__(self) -> None:
        self.sim = lrvx.SimulatedExecutor()
        self._t = 0

    def trade(self, price: float, qty: float = 1.0, is_buy: bool = True) -> None:
        self._t += NS
        self.sim.advance_clock(self._t)
        self.sim.on_trade_qty(1, price, qty, is_buy)

    def fills(self):
        return self.sim.fills_list()


class StopMarketTests(unittest.TestCase):
    def test_sell_stop_fires_only_at_or_below_trigger(self) -> None:
        d = _Sim()
        d.sim.submit_order(1, "sell", 95.0, 1.0, type="stop_market", symbol=1)
        d.trade(100.0)
        self.assertEqual(d.fills(), [], "price above trigger must not fire")
        d.trade(94.0)
        fills = d.fills()
        self.assertEqual(len(fills), 1)
        self.assertEqual(fills[0]["price"], 94.0)
        self.assertEqual(fills[0]["side"], "sell")

    def test_buy_stop_fires_only_at_or_above_trigger(self) -> None:
        d = _Sim()
        d.sim.submit_order(2, "buy", 105.0, 1.0, type="stop_market", symbol=1)
        d.trade(100.0)
        self.assertEqual(d.fills(), [], "price below trigger must not fire")
        d.trade(106.0)
        fills = d.fills()
        self.assertEqual(len(fills), 1)
        self.assertEqual(fills[0]["price"], 106.0)

    def test_explicit_trigger_wins_over_price(self) -> None:
        d = _Sim()
        # price param carries a (nonsense) limit value; trigger is explicit
        d.sim.submit_order(3, "sell", 1.0, 1.0, type="stop_market",
                           trigger=95.0, symbol=1)
        d.trade(96.0)
        self.assertEqual(d.fills(), [])
        d.trade(95.0)
        self.assertEqual(len(d.fills()), 1)


class StopLimitTests(unittest.TestCase):
    def test_trigger_converts_to_resting_limit(self) -> None:
        d = _Sim()
        d.sim.submit_order(4, "sell", 94.5, 1.0, type="stop_limit",
                           trigger=95.0, symbol=1)
        d.trade(100.0)
        self.assertEqual(d.fills(), [])
        d.trade(94.0)  # trigger fires (94 <= 95); limit 94.5 goes live
        self.assertEqual(d.fills(), [], "the market is below the limit")
        d.trade(94.5)
        fills = d.fills()
        self.assertEqual(len(fills), 1, fills)
        self.assertEqual(fills[0]["price"], 94.5)
        self.assertTrue(fills[0]["is_maker"])

    def test_a_limit_the_market_is_past_trades_at_once(self) -> None:
        d = _Sim()
        d.sim.submit_order(4, "sell", 93.5, 1.0, type="stop_limit",
                           trigger=95.0, symbol=1)
        d.trade(94.0)
        fills = d.fills()
        self.assertEqual(len(fills), 1, fills)
        self.assertEqual(fills[0]["price"], 94.0)
        self.assertFalse(fills[0]["is_maker"])


class TakeProfitTests(unittest.TestCase):
    def test_sell_tp_fires_at_or_above_trigger(self) -> None:
        d = _Sim()
        d.sim.submit_order(5, "sell", 101.3, 1.0,
                           type="tp_market", symbol=1)
        d.trade(101.25)
        self.assertEqual(d.fills(), [], "below trigger must not fire")
        d.trade(101.5)
        fills = d.fills()
        self.assertEqual(len(fills), 1)
        # The print at 101.5 is what fired the order, not what the order was
        # entitled to: a triggered take-profit may fill worse than the price
        # that armed it, never better. It books its own 101.3.
        self.assertNotEqual(fills[0]["price"], 101.5,
                            "a take-profit collected the favourable print")
        self.assertEqual(fills[0]["price"], 101.3)


class TakeProfitLimitTests(unittest.TestCase):
    def test_trigger_converts_to_resting_limit(self) -> None:
        # The limit-style half of the pair: firing is not filling. A
        # take-profit limit that fires posts its own limit and waits for
        # the market to reach it, and a fill before that means the order
        # took the market-style path instead.
        d = _Sim()
        d.sim.submit_order(8, "sell", 102.0, 1.0, type="tp_limit",
                           trigger=101.3, symbol=1)
        d.trade(101.25)
        self.assertEqual(d.fills(), [], "below trigger must not fire")
        d.trade(101.5)  # trigger fires (101.5 >= 101.3); limit 102.0 goes live
        self.assertEqual(d.fills(), [], "the market is below the limit")

        d.trade(102.0)
        fills = d.fills()
        self.assertEqual(len(fills), 1, fills)
        self.assertEqual(fills[0]["price"], 102.0)
        self.assertEqual(fills[0]["side"], "sell")

    def test_it_does_not_fill_at_the_print_that_armed_it(self) -> None:
        # Same order, book already in place: the print that crosses the
        # trigger is what fires it, not what it is entitled to.
        d = _Sim()
        d.sim.on_book_snapshot(1, [(101.2, 5.0)], [(101.4, 5.0)])
        d.sim.submit_order(9, "sell", 101.0, 1.0, type="tp_limit",
                           trigger=101.3, symbol=1)
        d.trade(101.0)
        self.assertEqual(d.fills(), [], "fired below its trigger")


class TrailingStopTests(unittest.TestCase):
    def test_fixed_offset_ratchets_and_fires_on_pullback(self) -> None:
        d = _Sim()
        d.trade(100.0)  # seed market so activation price is known
        d.sim.submit_order(6, "sell", 0.0, 1.0, type="trailing_stop",
                           trailing_offset=0.3, symbol=1)
        for px in (100.5, 101.0, 101.5):
            d.trade(px)
        self.assertEqual(d.fills(), [], "no fire while ratcheting up")
        d.trade(101.1)  # 101.1 <= 101.5 - 0.3
        fills = d.fills()
        self.assertEqual(len(fills), 1)
        self.assertEqual(fills[0]["price"], 101.1)

    def test_bps_offset_variant(self) -> None:
        d = _Sim()
        d.trade(100.0)
        # 100 bps = 1%: trigger trails 1% under the high-water mark
        d.sim.submit_order(7, "sell", 0.0, 1.0, type="trailing_stop",
                           trailing_bps=100, symbol=1)
        d.trade(102.0)   # trigger ratchets to ~100.98
        self.assertEqual(d.fills(), [])
        d.trade(100.9)   # below the trailed trigger
        self.assertEqual(len(d.fills()), 1)

    def test_sent_before_the_first_bar_it_waits_for_the_pullback(self) -> None:
        class SendsOnStart(lrvx.Strategy):
            def __init__(self, symbols, side):
                super().__init__(symbols)
                self.side = side
                self.fills = []

            def on_start(self):
                self.emit_trailing_stop(1, self.side, 5.0, 1.0)

            def on_fill(self, ctx, event):
                self.fills.append(event.fill_price)

        for side, away in (("sell", -1.0), ("buy", 1.0)):
            for moves, fills in (([0, 4, 0], []), ([0, 4, 6], [100 + 6 * away])):
                with self.subTest(side=side, moves=moves):
                    registry = lrvx.SymbolRegistry()
                    registry.add_symbol("x", "A", 0.01)
                    runner = lrvx.BacktestRunner(registry, 0.0, 1e5)
                    strategy = SendsOnStart([1], side)
                    runner.set_strategy(strategy)
                    close = np.array([100 + away * m for m in moves])
                    start = np.arange(1, 4) * 60_000_000_000
                    runner.run_bars(start, start + 60_000_000_000, close, close,
                                    close, close, np.ones(3), symbol="A")
                    self.assertEqual(strategy.fills, fills)


if __name__ == "__main__":
    unittest.main()
