"""``ctx.unrealized_pnl`` in a callback is the PnL of the open position.

It is measured at the mid price, or at the last trade while a side of the book
has no quote, and is NaN only when there has been no price at all.
"""
from __future__ import annotations

import math

import numpy as np
import pytest

import lrvx


class Watcher(lrvx.Strategy):
    def __init__(self, symbols):
        super().__init__(symbols)
        self.seen = []

    def on_trade(self, ctx, trade):
        self.seen.append(ctx.unrealized_pnl)

    def on_book_update(self, ctx):
        self.seen.append(ctx.unrealized_pnl)


@pytest.mark.parametrize("threaded", [False, True])
def test_live_runner(threaded):
    registry = lrvx.SymbolRegistry()
    sym = registry.add_symbol("test", "BTC", tick_size=0.01)
    strategy = Watcher([sym])
    runner = lrvx.Runner(registry, lambda signal: None, threaded=threaded)
    runner.add_strategy(strategy)
    runner.start()
    try:
        runner.on_trade(sym, 100.0, 1.0, True, 1)
        runner.drain()
        runner.seed_position(strategy, sym, 2.0, 100.0)
        # The threaded runner delivers trades and books on two threads.
        for push in (
            lambda: runner.on_trade(sym, 105.0, 1.0, True, 2),
            lambda: runner.on_book_snapshot(sym, [109.0], [1.0], [], [], 3),
            lambda: runner.on_book_snapshot(sym, [109.0], [1.0], [111.0], [1.0], 4),
            lambda: runner.on_trade(sym, 300.0, 1.0, True, 5),
        ):
            push()
            runner.drain()
    finally:
        runner.stop()
    assert strategy.seen == [0.0, 10.0, 10.0, 20.0, 20.0]


def test_backtest():
    class Buyer(lrvx.Strategy):
        def __init__(self, symbols):
            super().__init__(symbols)
            self.seen = []

        def on_bar(self, ctx, bar):
            self.seen.append((ctx.position, ctx.entry_price, bar.close, ctx.unrealized_pnl))
            if len(self.seen) == 1:
                self.market_buy(2.0)

    registry = lrvx.SymbolRegistry()
    sym = registry.add_symbol("test", "BTC", tick_size=0.01)
    strategy = Buyer([sym])
    runner = lrvx.BacktestRunner(registry, 0.0, 10_000.0)
    runner.set_strategy(strategy)
    close = np.array([100.0, 101.0, 104.0, 98.0])
    end = np.arange(1, 5, dtype=np.int64) * 60_000_000_000
    runner.run_bars(end - 60_000_000_000, end, close, close, close, close, np.ones(4), "BTC")

    assert strategy.seen[0][3] == 0.0
    held = [row for row in strategy.seen if row[0]]
    assert len(held) >= 2
    for position, entry, price, pnl in held:
        assert pnl == pytest.approx(position * (price - entry))
    assert any(row[3] != 0.0 for row in held)
    assert not any(math.isnan(row[3]) for row in strategy.seen)


@pytest.mark.parametrize("threaded", [False, True])
@pytest.mark.parametrize("sides, message", [
    (([1.0, 2.0], [1.0], [], []), "bid_prices has 2 levels and bid_qtys 1"),
    (([], [], [3.0], [1.0, 1.0]), "ask_prices has 1 levels and ask_qtys 2"),
])
def test_book_snapshot_refuses_a_price_without_a_quantity(threaded, sides, message):
    registry = lrvx.SymbolRegistry()
    sym = registry.add_symbol("test", "BTC", tick_size=0.01)
    strategy = Watcher([sym])
    runner = lrvx.Runner(registry, lambda signal: None, threaded=threaded)
    runner.add_strategy(strategy)
    runner.start()
    try:
        with pytest.raises(ValueError, match=message):
            runner.on_book_snapshot(sym, *sides, 1)
        runner.drain()
    finally:
        runner.stop()
    assert strategy.seen == []
