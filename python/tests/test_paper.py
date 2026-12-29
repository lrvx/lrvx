"""Tests for ``lrvx.paper.PaperBroker``."""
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

import lrvx  # noqa: E402

from lrvx import paper  # noqa: E402


def _build_broker() -> tuple[paper.PaperBroker, int]:
    """Common scaffolding: a registered symbol and a fresh broker."""
    registry = lrvx.SymbolRegistry()
    sym = registry.add_symbol("paper", "BTCUSDT", tick_size=0.01)
    broker = paper.PaperBroker(registry=registry)
    return broker, int(sym)


class _MarketOrderStrategy(lrvx.Strategy):
    """Sends one market BUY when the first trade comes in."""

    def __init__(self, symbols, qty: float = 1.0):
        super().__init__(symbols)
        self.qty = qty
        self._fired = False

    def on_trade(self, ctx, trade):
        if self._fired:
            return
        self._fired = True
        self.market_buy(self.qty)


class PaperBrokerTests(unittest.TestCase):
    def test_market_buy_simulates_a_fill(self) -> None:
        broker, sym = _build_broker()
        strat = _MarketOrderStrategy([sym], qty=1.5)
        broker.runner.add_strategy(strat)

        broker.start()
        # First trade triggers the strategy's market_buy.
        broker.observe_trade(sym, 100.0, 1.0, True, ts_ns=1_000_000_000)
        # Subsequent trades let the simulator settle the fill.
        broker.observe_trade(sym, 101.0, 2.0, False, ts_ns=2_000_000_000)
        broker.stop()

        fills = broker.fills_list()
        self.assertEqual(len(fills), 1, f"expected 1 fill, got {fills}")
        f = fills[0]
        self.assertEqual(f["symbol"], sym)
        self.assertGreater(f["price"], 0.0)
        self.assertGreater(f["quantity"], 0.0)

        self.assertGreaterEqual(broker.stats.orders_simulated, 1)
        self.assertGreaterEqual(broker.stats.trades_observed, 2)
        self.assertIsNone(broker.stats.error)

    def test_user_on_signal_callback_fires_after_routing(self) -> None:
        registry = lrvx.SymbolRegistry()
        sym = int(registry.add_symbol("paper", "BTCUSDT", tick_size=0.01))
        seen = []

        broker = paper.PaperBroker(
            registry=registry,
            on_signal=lambda sig: seen.append(sig),
        )

        strat = _MarketOrderStrategy([sym], qty=0.5)
        broker.runner.add_strategy(strat)
        broker.start()
        broker.observe_trade(sym, 50.0, 1.0, True, ts_ns=1_000_000_000)
        broker.stop()

        self.assertEqual(len(seen), 1)
        # Routing must happen before the callback so the simulator
        # already accepted the order by the time the user sees it.
        self.assertGreaterEqual(broker.stats.orders_simulated, 1)

    def test_slippage_fixed_bps_applied(self) -> None:
        registry = lrvx.SymbolRegistry()
        sym = int(registry.add_symbol("paper", "BTCUSDT", tick_size=0.01))
        broker = paper.PaperBroker(
            registry=registry,
            default_slippage_model="fixed_bps",
            default_slippage_params={"bps": 10.0},  # 10 bps
        )

        strat = _MarketOrderStrategy([sym], qty=1.0)
        broker.runner.add_strategy(strat)
        broker.start()
        # First trade at 100.0 triggers the buy.
        broker.observe_trade(sym, 100.0, 1.0, True, ts_ns=1_000_000_000)
        broker.observe_trade(sym, 100.0, 1.0, False, ts_ns=2_000_000_000)
        broker.stop()

        fills = broker.fills_list()
        self.assertEqual(len(fills), 1)
        # 10 bps = 0.10% = 0.10 on a 100.0 price. Fill price should be
        # higher than 100.0 because slippage works against the taker
        # (a buy gets a worse — higher — price).
        fill_price = fills[0]["price"]
        self.assertGreater(
            fill_price, 100.0,
            f"buy fill should be slipped above 100.0, got {fill_price}",
        )

    def test_a_wrong_slippage_parameter_raises_where_it_is_given(self) -> None:
        registry = lrvx.SymbolRegistry()
        sym = int(registry.add_symbol("paper", "BTCUSDT", tick_size=0.5))
        wrong = [
            ("fixed_bps", {"bsp": 100.0}, TypeError),       # a typo
            ("fixed_bps", {}, lrvx.LrvxError),
            ("fixed_bps", {"ticks": 5}, lrvx.LrvxError),
            ("fixed_bps", {"bps": float("nan")}, lrvx.LrvxError),
            ("fixed_ticks", {"ticks": 5}, lrvx.LrvxError),
            ("bogus", {}, ValueError),
        ]
        for started in (False, True):
            broker = paper.PaperBroker(registry=registry)
            broker.set_strategy(_MarketOrderStrategy([sym], qty=1.0))
            broker.set_symbol_slippage(sym, "fixed_bps", bps=100.0)
            if started:
                broker.start()
            for model, params, error in wrong:
                with self.subTest(model=model, params=params, started=started):
                    with self.assertRaises(error):
                        broker.set_symbol_slippage(sym, model, **params)
                    if not started:
                        with self.assertRaises(error):
                            broker.set_default_slippage(model, **params)
                        with self.assertRaises(error):
                            paper.PaperBroker(registry=registry, default_slippage_model=model,
                                              default_slippage_params=params)
            if not started:
                broker.start()
            broker.observe_trade(sym, 100.0, 1.0, True, ts_ns=1_000_000_000)
            broker.observe_trade(sym, 100.0, 1.0, False, ts_ns=2_000_000_000)
            broker.stop()
            # The refused calls left the slippage that was set before them.
            self.assertEqual([f["price"] for f in broker.fills_list()], [101.0])

    def test_unknown_slippage_model_raises(self) -> None:
        registry = lrvx.SymbolRegistry()
        registry.add_symbol("paper", "BTCUSDT", tick_size=0.01)
        with self.assertRaises(ValueError):
            paper.PaperBroker(
                registry=registry,
                default_slippage_model="bogus",
            )


if __name__ == "__main__":
    unittest.main()
