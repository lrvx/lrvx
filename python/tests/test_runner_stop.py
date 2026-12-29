"""Stopping a threaded runner: ``on_stop`` is the last callback of a strategy's
run and never overlaps another one. ``drain()`` before ``stop()`` loses nothing.
"""
from __future__ import annotations

import threading

import pytest

import lrvx

# How long a wait may last before the test fails.
LIMIT = 30.0
# How long a callback that must not come is given to come.
GRACE = 0.1
# Fits in the runner's queue (4096), so publishing never waits for a held
# callback.
BACKLOG = 2000


class Listening(lrvx.Strategy):
    """Notes when each callback begins and ends. The first callback of the
    kind `held` waits for `gate`."""

    def __init__(self, symbols, gate, held=None):
        super().__init__(symbols)
        self.gate = gate
        self.held = held
        self.marks = []
        self.holding = threading.Event()
        self.stopped = threading.Event()

    def heard(self, kind):
        self.marks.append((kind, "begin"))
        if kind == self.held:
            self.holding.set()
            self.gate.wait(LIMIT)
        self.marks.append((kind, "end"))

    def count(self, kind):
        return self.marks.count((kind, "begin"))

    def on_trade(self, ctx, trade):
        self.heard("trade")

    def on_book_update(self, ctx):
        self.heard("book")

    def on_bar(self, ctx, bar):
        self.heard("bar")

    def on_fill(self, ctx, event):
        self.heard("fill")

    def on_stop(self):
        self.stopped.set()
        self.heard("stop")


def _runner(held=None):
    registry = lrvx.SymbolRegistry()
    btc = registry.add_symbol("test", "BTC", 0.01)
    runner = lrvx.Runner(registry, lambda signal: None, threaded=True)
    gate = threading.Event()
    strategies = [Listening([btc], gate, held), Listening([btc], gate, held)]
    for s in strategies:
        runner.add_strategy(s)
    return registry, btc, runner, strategies, gate


def _publish(runner, symbol, kind, i):
    ts = 1_000 + i
    if kind == "trade":
        runner.on_trade(symbol, 100.0, 1.0, True, ts)
    elif kind == "book":
        runner.on_book_snapshot(symbol, [100.0], [1.0], [101.0], [1.0], ts)
    elif kind == "bar":
        runner.on_bar(symbol, 100.0, 101.0, 99.0, 100.0, 1.0, 1.0, ts, ts + 1)
    else:
        # An order nobody issued: both strategies hear of it.
        runner.on_order_event(77, symbol, "buy", "PARTIALLY_FILLED", fill_qty=0.01,
                              fill_price=100.0)


def _in_thread(call):
    thread = threading.Thread(target=call, daemon=True)
    thread.start()
    return thread


def _assert_on_stop_is_last(strategy):
    assert strategy.count("stop") == 1
    assert strategy.marks[-2:] == [("stop", "begin"), ("stop", "end")]
    begun = sum(1 for _, phase in strategy.marks if phase == "begin")
    assert begun * 2 == len(strategy.marks), "every callback returned"


@pytest.mark.parametrize("kind", ["trade", "book", "bar", "fill"])
def test_on_stop_waits_for_the_callback_in_progress_and_is_the_last(kind):
    registry, btc, runner, strategies, gate = _runner(held=kind)
    runner.start()
    stopping = None
    try:
        for i in range(BACKLOG):
            _publish(runner, btc, kind, i)
        for s in strategies:
            assert s.holding.wait(LIMIT)
            assert s.count(kind) == 1, "the rest is queued"

        # While a callback is held, drain() can return for one reason only:
        # the runner no longer runs, so stop() is under way.
        stopping = _in_thread(runner.stop)
        not_running = _in_thread(runner.drain)
        not_running.join(LIMIT)
        assert not not_running.is_alive()
        assert not strategies[0].stopped.wait(GRACE), "a callback is in progress"
        assert not strategies[1].stopped.is_set(), "a callback is in progress"
    finally:
        gate.set()
        if stopping is None:
            runner.stop()
        else:
            stopping.join(LIMIT)
    assert not stopping.is_alive()

    for s in strategies:
        _assert_on_stop_is_last(s)
        if kind == "fill":
            assert s.count(kind) == BACKLOG, "order events are not dropped"


def test_drain_then_stop_loses_nothing():
    kinds = ["trade", "book", "bar", "fill"]
    registry, btc, runner, strategies, gate = _runner(held="trade")
    runner.start()
    try:
        for i in range(BACKLOG):
            for kind in kinds:
                _publish(runner, btc, kind, i)
        for s in strategies:
            assert s.holding.wait(LIMIT)
            assert s.count("trade") == 1, "the rest is queued"

        draining = _in_thread(runner.drain)
        draining.join(GRACE)
        assert draining.is_alive(), "events are queued"
        gate.set()
        draining.join(LIMIT)
        assert not draining.is_alive()
        for s in strategies:
            assert {kind: s.count(kind) for kind in kinds} == dict.fromkeys(kinds, BACKLOG)
    finally:
        gate.set()
        runner.stop()

    for s in strategies:
        _assert_on_stop_is_last(s)
