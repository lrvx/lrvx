"""``Runner.replay_tape``: a recorded tape through a live runner's strategies,
with a ``SimulatedExecutor`` in the place of the venue.

The runner's executor hook is a ``lrvx.Executor``; ``ToSimulator`` below is the
smallest one that passes a strategy's orders on to the simulator.
"""
from __future__ import annotations

import threading
import time

import pytest

import lrvx
from lrvx import tape

T0 = 1_000_000_000
PRICES = [100.0, 101.0, 102.0, 103.0, 104.0, 105.0]


class ToSimulator(lrvx.Executor):
    def __init__(self, sim):
        super().__init__()
        self.sim = sim

    def submit(self, order):
        self.sim.submit_order(
            order.id, order.side, order.price, order.quantity, type=order.order_type,
            symbol=order.symbol, trigger=order.trigger_price,
            trailing_offset=order.trailing_offset, trailing_bps=order.trailing_bps)


def _registry():
    reg = lrvx.SymbolRegistry()
    return reg, reg.add_symbol("binance", "BTCUSDT", tick_size=0.01)


def _record(directory, feed):
    """A tape of what ``feed(runner, symbol)`` publishes; returns its symbol id."""
    directory.mkdir()
    reg, sym = _registry()
    recorder = tape.make_recorder_hook(directory)
    runner = lrvx.Runner(reg, on_signal=lambda _: None)
    runner.set_market_data_recorder(recorder)
    runner.start()
    feed(runner, sym)
    runner.stop()
    recorder.close()
    return int(sym)


def _trades(runner, sym):
    for i, price in enumerate(PRICES):
        runner.on_trade(sym, price, 1.0, True, (i + 1) * T0)


def _a_trade_then_two_books(runner, sym):
    runner.on_trade(sym, 100.0, 1.0, True, T0)
    runner.on_book_snapshot(sym, [99.5], [5.0], [100.0], [5.0], 2 * T0)
    runner.on_book_snapshot(sym, [98.0], [5.0], [98.5], [5.0], 3 * T0)


def test_a_simulator_is_not_an_executor_hook():
    reg, _ = _registry()
    with pytest.raises(TypeError):
        lrvx.Runner(reg, on_signal=lambda s: None).set_executor(lrvx.SimulatedExecutor())


def test_a_resting_limit_order_fills_from_the_tapes_books(tmp_path):
    tape_sym = _record(tmp_path / "tape", _a_trade_then_two_books)

    class LimitBuyOnFirstTrade(lrvx.Strategy):
        order_id = 0
        books = 0

        def on_trade(self, ctx, trade):
            if not self.order_id:
                self.order_id = self.limit_buy(99.0, 1.0)

        def on_book_update(self, ctx):
            self.books += 1

    reg, sym = _registry()
    sim = lrvx.SimulatedExecutor()
    executor = ToSimulator(sim)
    runner = lrvx.Runner(reg, on_signal=lambda s: None)
    runner.set_executor(executor)
    strategy = LimitBuyOnFirstTrade([sym])
    runner.add_strategy(strategy)
    runner.start()
    runner.replay_tape(str(tmp_path / "tape"), sim, tape_symbol_id=tape_sym, symbol=sym)
    runner.stop()

    assert strategy.books == 2, "the strategy sees the books as well"
    fills = sim.fills_list()
    assert [(f["order_id"], f["quantity"]) for f in fills] == [(strategy.order_id, 1.0)]
    assert fills[0]["price"] <= 99.0
    assert fills[0]["timestamp_ns"] == 3 * T0, "the book that crossed the limit"


def test_only_the_chosen_symbol_is_delivered_under_the_registered_id(tmp_path):
    tape_dir = tmp_path / "tape"
    tape_sym = _record(tape_dir, _a_trade_then_two_books)

    reg = lrvx.SymbolRegistry()
    reg.add_symbol("binance", "OTHER", tick_size=0.01)
    sym = reg.add_symbol("binance", "BTCUSDT", tick_size=0.01)
    assert int(sym) != tape_sym
    seen = []

    class Watch(lrvx.Strategy):
        def on_trade(self, ctx, trade):
            seen.append(("trade", trade.price))

        def on_book_update(self, ctx):
            seen.append(("book", None))

    runner = lrvx.Runner(reg, on_signal=lambda s: None)
    runner.add_strategy(Watch([sym]))
    runner.start()
    sim = lrvx.SimulatedExecutor()
    stats = runner.replay_tape(str(tape_dir), sim, tape_symbol_id=tape_sym, symbol=sym)
    none = runner.replay_tape(str(tape_dir), sim, tape_symbol_id=tape_sym + 7, symbol=sym)

    assert (stats["events"], stats["trades"], stats["books"]) == (3, 1, 2)
    assert seen == [("trade", 100.0), ("book", None), ("book", None)]
    assert none["events"] == 0

    with pytest.raises(ValueError, match="go together"):
        runner.replay_tape(str(tape_dir), sim, tape_symbol_id=tape_sym)
    with pytest.raises(ValueError, match="not a directory"):
        runner.replay_tape(str(tmp_path / "absent"), sim)
    runner.stop()


def test_on_start_runs_after_the_reset_and_before_the_first_event(tmp_path):
    tape_sym = _record(tmp_path / "tape", _trades)
    reg, sym = _registry()
    sim = lrvx.SimulatedExecutor()
    runner = lrvx.Runner(reg, on_signal=lambda s: None)
    runner.start()

    sim.on_best_levels(int(sym), 100.0, 5.0, 100.5, 5.0)
    sim.submit_order(5, "buy", 0.0, 1.0, type="market", symbol=int(sym))
    assert sim.fill_count == 1
    seen = []

    def on_start():
        seen.append(sim.fill_count)
        sim.submit_order(6, "buy", 0.0, 1.0, type="market", symbol=int(sym))

    runner.replay_tape(str(tmp_path / "tape"), sim, tape_symbol_id=tape_sym, symbol=sym,
                       on_start=on_start)
    runner.stop()

    assert seen == [0], "called once, with the simulator already reset"
    assert [(f["order_id"], f["timestamp_ns"]) for f in sim.fills_list()] == [(6, T0)]


def test_the_lock_is_held_for_the_simulator_and_not_for_the_strategies(tmp_path):
    tape_sym = _record(tmp_path / "tape", _trades)

    class Counting:
        def __init__(self):
            self.inner = threading.Lock()
            self.taken = 0

        def acquire(self):
            self.inner.acquire()
            self.taken += 1

        def release(self):
            self.inner.release()

    lock = Counting()
    seen = []

    class Watch(lrvx.Strategy):
        def on_trade(self, ctx, trade):
            seen.append((lock.taken, lock.inner.locked()))

    reg, sym = _registry()
    runner = lrvx.Runner(reg, on_signal=lambda s: None)
    runner.add_strategy(Watch([sym]))
    runner.start()
    after = []
    runner.replay_tape(str(tmp_path / "tape"), lrvx.SimulatedExecutor(),
                       tape_symbol_id=tape_sym, symbol=sym, lock=lock,
                       after_event=lambda: after.append(lock.inner.locked()))
    runner.stop()

    counts = [taken for taken, _ in seen]
    assert len(counts) == len(PRICES)
    assert all(b > a for a, b in zip([0, *counts], counts)), "taken again for every event"
    assert not any(held for _, held in seen)
    assert after == [False] * len(PRICES)
    assert not lock.inner.locked()


class BuysThenSells(lrvx.Strategy):
    """Buys 2 at market on the first trade, sells 0.5 as soon as it hears of
    the fill, and writes down the fills it hears."""

    delay = 0.0

    def __init__(self, symbols):
        super().__init__(symbols)
        self.trades = 0
        self.fills = []

    def on_trade(self, ctx, trade):
        time.sleep(self.delay)
        self.trades += 1
        if self.trades == 1:
            self.market_buy(2.0)

    def on_fill(self, ctx, event):
        time.sleep(self.delay)
        if event.side == "buy":
            self.market_sell(0.5)
        self.fills.append((event.status, event.side, event.fill_qty, event.fill_price,
                           ctx.position))


def _replay_reporting_fills(tape_dir, tape_sym, *, threaded, delay):
    reg, sym = _registry()
    sim = lrvx.SimulatedExecutor()
    executor = ToSimulator(sim)
    runner = lrvx.Runner(reg, on_signal=lambda s: None, threaded=threaded)
    runner.set_executor(executor)
    strategy = BuysThenSells([sym])
    strategy.delay = delay
    runner.add_strategy(strategy)
    reported = []

    def report():
        for fill in sim.fills_list()[len(reported):]:
            reported.append(fill)
            runner.on_order_event(
                fill["order_id"], sym, fill["side"], "FILLED", order_type="market",
                fill_qty=fill["quantity"], fill_price=fill["price"], ts_ns=fill["timestamp_ns"])

    runner.start()
    try:
        runner.replay_tape(str(tape_dir), sim, tape_symbol_id=tape_sym, symbol=sym,
                           after_event=report)
        heard = list(strategy.fills)
    finally:
        runner.stop()
    fills = [(f["side"], f["quantity"], f["price"], f["timestamp_ns"]) for f in reported]
    return strategy.trades, heard, fills


def test_a_threaded_replay_fills_where_the_synchronous_one_does(tmp_path):
    """The strategy thread is slow: without a barrier after the event and
    another after the fills are reported, its orders would meet the tape
    several events late, or after it had ended."""
    tape_dir = tmp_path / "tape"
    tape_sym = _record(tape_dir, _trades)
    trades, heard, fills = _replay_reporting_fills(tape_dir, tape_sym, threaded=False, delay=0.0)

    assert trades == len(PRICES)
    assert [(side, qty) for side, qty, _, _ in fills] == [("buy", 2.0), ("sell", 0.5)]
    assert [(status, side, qty, position) for status, side, qty, _, position in heard] == [
        ("FILLED", "buy", 2.0, 2.0), ("FILLED", "sell", 0.5, 1.5)]
    assert _replay_reporting_fills(tape_dir, tape_sym, threaded=True, delay=0.01) == (
        trades, heard, fills)


def test_a_percent_trailing_stop_reaches_the_executor_with_its_rate():
    class Trails(lrvx.Strategy):
        order_id = None

        def on_trade(self, ctx, trade):
            if self.order_id is None:
                self.order_id = self.trailing_stop_percent("sell", 200, 1.0)

    class Noting(ToSimulator):
        orders = ()

        def submit(self, order):
            self.orders += ((order.order_type, order.trailing_offset, order.trailing_bps),)
            super().submit(order)

    reg, sym = _registry()
    sim = lrvx.SimulatedExecutor()
    executor = Noting(sim)
    runner = lrvx.Runner(reg, on_signal=lambda s: None)
    runner.set_executor(executor)
    runner.add_strategy(Trails([sym]))
    runner.start()
    sim.on_best_levels(int(sym), 100.0, 5.0, 100.5, 5.0)
    runner.on_trade(sym, 100.0, 1.0, True, T0)
    assert executor.orders == (("trailing_stop", 0.0, 200),)

    sim.on_trade(int(sym), 110.0, True)
    assert sim.fill_count == 0, "the stop trails 2% under the high"
    sim.on_trade(int(sym), 107.0, False)
    assert sim.fill_count == 1, "110 less 2% is 107.8"
    runner.stop()
