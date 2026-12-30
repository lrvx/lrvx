"""The registered name on what strategies and recorders are handed:
``TradeData.symbol_name``, ``BarData.symbol_name`` and ``SymbolContext.symbol``.

test_strategy_handler_arguments.py has every field of every live event of one
symbol. Here are several symbols, the backtests, ``Strategy.ctx()`` and the
market data recorder.
"""
from __future__ import annotations

from collections.abc import Callable
from pathlib import Path

import numpy as np
import pytest

import lrvx

SEC = 1_000_000_000
T0 = 1_767_225_600 * SEC
NAMES = {1: "BTCUSDT", 2: "ETHUSDT", 3: "SOLUSDT"}


def _registry() -> lrvx.SymbolRegistry:
    registry = lrvx.SymbolRegistry()
    for symbol, name in NAMES.items():
        assert int(registry.add_symbol("test", name, tick_size=0.01)) == symbol
    return registry


class Reads(lrvx.Strategy):
    """The id and the name of every event and of its ctx."""

    def __init__(self, symbols) -> None:
        super().__init__(symbols)
        self.seen: list[tuple] = []

    def note(self, kind: str, ctx, event=None) -> None:
        self.seen.append((kind, ctx.symbol_id, ctx.symbol))
        if event is not None:
            self.seen.append((kind, event.symbol, event.symbol_name))

    def on_trade(self, ctx, trade) -> None:
        self.note("trade", ctx, trade)

    def on_bar(self, ctx, bar) -> None:
        self.note("bar", ctx, bar)

    def on_book_update(self, ctx) -> None:
        self.note("book", ctx)

    def on_order_update(self, ctx, event) -> None:
        self.note("order", ctx)


def _named(*kinds: str, symbols=(1, 2)) -> set:
    return {(kind, symbol, NAMES[symbol]) for kind in kinds for symbol in symbols}


def _feed(runner: lrvx.Runner, symbol: int) -> None:
    runner.on_book_snapshot(symbol, [100.0], [1.0], [101.0], [1.0], T0)
    runner.on_trade(symbol, 100.0, 1.0, True, T0 + 1)
    runner.on_bar(symbol, 100.0, 100.0, 100.0, 100.0)
    runner.on_order_event(7, symbol, "buy", "ACCEPTED")


@pytest.mark.parametrize("threaded", [False, True])
def test_live_events_of_two_symbols(threaded: bool) -> None:
    strategy = Reads([1, 2])
    runner = lrvx.Runner(_registry(), None, threaded=threaded)
    runner.add_strategy(strategy)
    runner.start()
    for symbol in (1, 2, 1):
        _feed(runner, symbol)
    runner.drain()
    runner.stop()
    assert set(strategy.seen) == _named("book", "trade", "bar", "order")


def _tape(path: Path) -> str:
    hook = lrvx.BinaryLogRecorderHook(str(path), exchange_name="test")
    for symbol in (1, 2):
        hook.add_symbol(symbol, NAMES[symbol])
    recorder = lrvx.Runner(_registry(), None)
    recorder.set_market_data_recorder(hook)
    recorder.start()
    for i in range(6):
        symbol = 1 + i % 2
        recorder.on_book_snapshot(symbol, [100.0], [1.0], [101.0], [1.0], T0 + i * SEC)
        recorder.on_trade(symbol, 100.0, 1.0, True, T0 + i * SEC + 1)
    recorder.stop()
    hook.close()
    return str(path)


def _backtest(symbols, run: Callable[[lrvx.BacktestRunner], None]) -> set:
    strategy = Reads(symbols)
    backtest = lrvx.BacktestRunner(_registry(), 0.0, 10_000.0)
    backtest.set_strategy(strategy)
    run(backtest)
    return set(strategy.seen)


def test_a_tape_of_two_symbols(tmp_path: Path) -> None:
    tape = _tape(tmp_path / "tape")
    assert _backtest([1, 2], lambda bt: bt.run_tape(tape)) == _named("book", "trade")


def test_the_bars_of_a_tape(tmp_path: Path) -> None:
    tape = _tape(tmp_path / "tape")

    def run(bt: lrvx.BacktestRunner) -> None:
        bt.run_tape_bars(tape, interval_seconds=1, symbol="ETHUSDT")

    assert _backtest([1, 2], run) == _named("bar", symbols=[2])


def test_arrays() -> None:
    ts = T0 + np.arange(4, dtype=np.int64) * SEC
    px = np.array([100.0, 98.0, 99.0, 97.0])

    assert _backtest([1, 2], lambda bt: bt.run_ohlcv(ts, px, symbol="ETHUSDT")) == \
        _named("trade", symbols=[2])
    assert _backtest([1, 2], lambda bt: bt.run_bars(ts, ts + SEC, px, px, px, px, px,
                                                    symbol="ETHUSDT")) == \
        _named("bar", symbols=[2])


def test_a_session() -> None:
    def run(bt: lrvx.BacktestRunner) -> None:
        bt.begin_session()
        for symbol in (1, 2):
            bt.session_book_snapshot(symbol, [(100.0, 1.0)], [(101.0, 1.0)], T0)
            bt.session_trade(symbol, 100.0, 1.0, True, T0)
        bt.end_session()

    assert _backtest([1, 2], run) == _named("book", "trade")


@pytest.mark.parametrize("threaded", [False, True])
def test_ctx_before_any_event_and_of_another_symbol(threaded: bool) -> None:
    """SOLUSDT is registered, and the strategy is not subscribed to it."""
    strategy = Reads([1, 2])
    runner = lrvx.Runner(_registry(), None, threaded=threaded)
    runner.add_strategy(strategy)
    runner.start()
    assert [strategy.ctx(symbol).symbol for symbol in (None, 1, 2, 3)] == \
        ["BTCUSDT", "BTCUSDT", "ETHUSDT", "SOLUSDT"]
    runner.stop()


class Hook(lrvx.MarketDataRecorderHook):
    def __init__(self) -> None:
        super().__init__()
        self.seen: list[tuple] = []

    def on_trade(self, trade) -> None:
        self.seen.append((trade.symbol, trade.symbol_name, trade.side, trade.is_buy,
                          trade.price, trade.quantity, trade.timestamp_ns, trade.exchange_ts_ns))


@pytest.mark.parametrize("threaded", [False, True])
def test_the_recorder_gets_a_whole_trade(threaded: bool) -> None:
    """Also of a symbol that is registered after the recorder was attached and has a trade
    already."""
    registry = lrvx.SymbolRegistry()
    btc = int(registry.add_symbol("test", "BTCUSDT", tick_size=0.01))
    hook = Hook()
    runner = lrvx.Runner(registry, None, threaded=threaded)
    runner.add_strategy(Reads([btc]))
    runner.set_market_data_recorder(hook)
    runner.start()
    runner.on_trade(btc, 100.0, 1.0, True, T0)
    runner.on_trade(btc + 1, 7.0, 2.0, False, T0 + 1)
    runner.drain()
    assert int(registry.add_symbol("test", "ETHUSDT", tick_size=0.01)) == btc + 1
    runner.on_trade(btc + 1, 8.0, 3.0, False, T0 + 2)
    runner.drain()
    runner.stop()
    assert hook.seen == [
        (1, "BTCUSDT", "buy", True, 100.0, 1.0, T0, T0),
        (2, "", "sell", False, 7.0, 2.0, T0 + 1, T0 + 1),
        (2, "ETHUSDT", "sell", False, 8.0, 3.0, T0 + 2, T0 + 2),
    ]
