"""A limit order larger than the size a recorded book shows at its price or better.

It takes what is shown, and the rest waits at its own price for what later
books add and for trades against it.
"""
from __future__ import annotations

import pytest

import lrvx

SEC = 1_000_000_000
T0 = 1_788_220_800 * SEC

ASKS = [(103.0, 5.0)]


def _bids(at_the_touch):
    return [(100.0, at_the_touch), (98.0, 5.0)]


class SellsFourAt99(lrvx.Strategy):
    """Sends one order when it sees the first book."""

    def __init__(self, symbols):
        super().__init__(symbols)
        self._sent = False
        self.fills = []

    def on_book_update(self, ctx):
        if not self._sent:
            self._sent = True
            self.limit_sell(99.0, 4.0)

    def on_fill(self, ctx, ev):
        self.fills.append((ev.side, ev.fill_price, ev.fill_qty, ev.is_maker))


def _record_tape(path, records):
    """records, one a second: ("book", bids) or ("trade", price, qty, is_buy)."""
    registry = lrvx.SymbolRegistry()
    symbol = registry.add_symbol("test", "AAA", tick_size=0.01)
    recorder = lrvx.BinaryLogRecorderHook(str(path), exchange_name="test")
    recorder.add_symbol(symbol, "AAA")
    feed = lrvx.Runner(registry, on_signal=lambda _signal: None)
    feed.set_market_data_recorder(recorder)
    feed.start()
    for second, (kind, *record) in enumerate(records):
        ts = T0 + second * SEC
        if kind == "trade":
            price, qty, is_buy = record
            feed.on_trade(symbol, price=price, qty=qty, is_buy=is_buy, ts_ns=ts)
        else:
            (bid_prices, bid_sizes), (ask_prices, ask_sizes) = (
                zip(*side) for side in (record[0], ASKS))
            feed.on_book_snapshot(symbol, bid_prices, bid_sizes, ask_prices, ask_sizes, ts_ns=ts)
    feed.stop()
    return str(path)


def _fills(path, records):
    registry = lrvx.SymbolRegistry()
    symbol = registry.add_symbol("test", "AAA", tick_size=0.01)
    runner = lrvx.BacktestRunner(registry, fee_rate=0.0, initial_capital=100_000.0)
    strategy = SellsFourAt99([symbol])
    runner.set_strategy(strategy)
    runner.run_tape(_record_tape(path, records))
    return strategy.fills


TAKEN = ("sell", 100.0, 2.0, False)


@pytest.mark.parametrize("later, expected", [
    pytest.param([], [], id="nothing-follows"),
    pytest.param([("book", _bids(2.0))] * 5, [], id="the-same-book"),
    pytest.param([("book", _bids(2.0)), ("book", _bids(3.0)), ("book", _bids(3.0))],
                 [("sell", 99.0, 1.0, True)], id="a-book-that-adds-one"),
    pytest.param([("trade", 99.5, 1.0, True), ("trade", 99.0, 5.0, True)],
                 [("sell", 99.0, 1.0, True)] * 2, id="trades-of-buyers"),
    pytest.param([("trade", 100.0, 5.0, False), ("trade", 98.5, 5.0, True)], [],
                 id="trades-that-do-not-reach-it"),
    pytest.param([("book", [(98.0, 5.0)]), ("book", [(99.0, 0.5), (98.0, 5.0)])],
                 [("sell", 99.0, 2.0, True)], id="the-bid-leaves-and-comes-back"),
])
def test_the_rest_of_a_larger_order_waits(tmp_path, later, expected):
    assert _fills(tmp_path, [("book", _bids(2.0)), *later]) == [TAKEN, *expected]


def test_an_order_the_book_covers_trades_at_once(tmp_path):
    later = [("book", _bids(9.0)), ("trade", 99.0, 5.0, True)]
    assert _fills(tmp_path, [("book", _bids(4.0)), *later]) == [("sell", 100.0, 4.0, False)]
