"""A resting limit order trades on data that has no order book.

A csv or an ohlcv replay is a sequence of prices, and a bar is four of them.
With the built-in executor a limit order fills when the price gets to it. A
venue stack has a queue model, and the place in the queue is unknown without a
book, so there the order fills once the price goes through it.
"""
from __future__ import annotations

import numpy as np
import pytest

import lrvx

STEP = 60_000_000_000
T0 = 1_788_220_800_000_000_000


class RestsAt(lrvx.Strategy):
    def __init__(self, symbols, side, price):
        super().__init__(symbols)
        self._order = (side, price)
        self.fills = []

    def _first(self):
        if self._order:
            side, price = self._order
            self._order = None
            (self.limit_buy if side == "buy" else self.limit_sell)(price, 1.0)

    def on_trade(self, ctx, trade):
        self._first()

    def on_bar(self, ctx, bar):
        self._first()

    def on_fill(self, ctx, ev):
        self.fills.append((ev.side, ev.fill_price, ev.fill_qty))


def _run_csv(runner, prices, tmp_path):
    path = tmp_path / "prices.csv"
    rows = [f"{T0 + i * STEP},{p},{p},{p},{p},1" for i, p in enumerate(prices)]
    path.write_text("\n".join(["timestamp,open,high,low,close,volume", *rows]) + "\n")
    runner.run_csv(str(path), "BTCUSDT")


def _run_ohlcv(runner, prices, tmp_path):
    ts = np.array([T0 + i * STEP for i in range(len(prices))], dtype=np.int64)
    runner.run_ohlcv(ts, np.array(prices), "BTCUSDT")


def _run_bars(runner, prices, tmp_path):
    start = np.array([T0 + i * STEP for i in range(len(prices))], dtype=np.int64)
    p = np.array(prices)
    runner.run_bars(start, start + STEP, p, p, p, p, np.ones(len(p)), "BTCUSDT")


def _fills(run, prices, tmp_path, side, price, venue=False):
    registry = lrvx.SymbolRegistry()
    symbol = registry.add_symbol("test", "BTCUSDT", tick_size=0.5)
    strategy = RestsAt([symbol], side, price)
    runner = lrvx.BacktestRunner(registry, 0.0, 10_000.0)
    runner.set_strategy(strategy)
    if venue:
        runner.set_venue_stack(lrvx.VenueStack.binance_um_futures(account_id=1, equity=10_000.0))
    run(runner, prices, tmp_path)
    return strategy.fills


RUNS = pytest.mark.parametrize("run", [_run_csv, _run_ohlcv, _run_bars])


@RUNS
def test_the_price_that_gets_to_the_order_fills_it(run, tmp_path):
    assert _fills(run, [100.0, 99.0, 98.0, 98.0], tmp_path, "buy", 98.0) == [("buy", 98.0, 1.0)]
    assert _fills(run, [100.0, 101.0, 102.0, 102.0], tmp_path, "sell", 102.0) == [
        ("sell", 102.0, 1.0)]


@RUNS
def test_a_price_short_of_the_order_does_not(run, tmp_path):
    assert _fills(run, [100.0, 99.0, 98.5, 99.0], tmp_path, "buy", 98.0) == []


@RUNS
def test_with_a_queue_the_price_has_to_go_through(run, tmp_path):
    # An order sent from on_bar arrives at the open of the next bar.
    assert _fills(run, [100.0, 99.0, 98.0, 98.0], tmp_path, "buy", 98.0, venue=True) == []
    assert _fills(run, [100.0, 99.0, 98.0, 97.0], tmp_path, "buy", 98.0, venue=True) == [
        ("buy", 98.0, 1.0)]
