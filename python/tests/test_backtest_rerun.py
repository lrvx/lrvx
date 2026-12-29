"""A strategy object that has a run behind it plays the next one like a new one.

The object lives on between two runs of a BacktestRunner. The quotes, the last
trade, the position facts and the closed bars of the first run must not be
there when the second one starts.
"""
from __future__ import annotations

import os
import subprocess
import sys
import threading
from pathlib import Path

import numpy as np
import pytest

import lrvx

SEC = 1_000_000_000
MIN = 60 * SEC
TIME_BAR = 0
LEVEL = np.dtype([("price_raw", np.int64), ("qty_raw", np.int64), ("side", np.uint8)])

FIRST = [500.0, 480.0, 520.0, 470.0, 460.0]
SECOND = [100.0, 98.0, 97.0, 103.0, 101.0, 95.0, 104.0, 94.0]


def _registry():
    reg = lrvx.SymbolRegistry()
    assert reg.add_symbol("test", "AAA", tick_size=0.01).id == 1
    assert reg.add_symbol("test", "BBB", tick_size=0.01).id == 2
    return reg


def _level(price):
    return np.array([(round(price * 1e8), 5 * 10**8, 0)], dtype=LEVEL)


def _tape(path, prices, symbol=1):
    """A trade and then a book in every minute."""
    w = lrvx.DataWriter(str(path))
    for i, px in enumerate(prices):
        ts = i * MIN + 10 * SEC
        w.write_trade(ts, ts, px, 1.0, i + 1, symbol, 0)
        ts += 10 * SEC
        w.write_book(ts, ts, i + 1, symbol, True, _level(px - 1), _level(px + 1))
    w.close()
    return str(path)


class Notes(lrvx.Strategy):
    """Notes what it can read, and buys and sells in turn."""

    def on_start(self):
        self.at_start = (self.best_bid(), self.best_ask(), self.position(),
                         self.last_closed_bar(1, TIME_BAR, MIN),
                         self.last_n_closed_bars(1, TIME_BAR, MIN, 10))
        self.seen = []

    def _note(self, ctx):
        self.seen.append((ctx.best_bid, ctx.best_ask, ctx.last_trade_price, ctx.position,
                          ctx.entry_price, ctx.bars_in_position,
                          len(self.last_n_closed_bars(1, TIME_BAR, MIN, 10))))
        # Three buys to one sell, so a run ends with a position open.
        if len(self.seen) % 4 == 3:
            self.market_sell(1.0)
        else:
            self.market_buy(1.0)

    def on_trade(self, ctx, trade):
        self._note(ctx)

    def on_bar(self, ctx, bar):
        self._note(ctx)


RUNS = {
    "run_tape": lambda runner, tape: runner.run_tape(tape),
    "run_tape_bars": lambda runner, tape: runner.run_tape_bars(tape, interval_seconds=60.0),
    "run_tape_bars_on_ticks":
        lambda runner, tape: runner.run_tape_bars_on_ticks(tape, interval_seconds=60.0),
}


@pytest.mark.parametrize("method", RUNS)
def test_a_second_run_starts_with_no_market_seen(method, tmp_path):
    play = RUNS[method]
    first, second = _tape(tmp_path / "first", FIRST), _tape(tmp_path / "second", SECOND)

    new = Notes([1])
    runner = lrvx.BacktestRunner(_registry(), 0.0, 10_000.0)
    runner.set_strategy(new)
    expected = play(runner, second)

    used = Notes([1])
    runner = lrvx.BacktestRunner(_registry(), 0.0, 10_000.0)
    runner.set_strategy(used)
    play(runner, first)
    assert used.position() != 0.0
    assert used.seen[-1][2] > 400.0
    result = play(runner, second)

    assert used.at_start == (None, None, 0.0, None, [])
    bars_held = 0 if method == "run_tape" else 1
    assert used.seen[0] == (None, None, 100.0, 0.0, None, 0, bars_held)
    assert used.seen == new.seen
    assert result == expected


def _wait_in_a_handler_for_another_run(folder):
    first, second = _tape(folder / "first", FIRST), _tape(folder / "second", SECOND, 2)

    class Waits(lrvx.Strategy):
        def __init__(self):
            super().__init__([1, 2])
            self.thread = None
            self.prices = []

        def on_trade(self, ctx, trade):
            self.prices.append(trade.price)
            if self.thread is None:
                self.thread = threading.Thread(target=runner.run_tape, args=(second,))
                self.thread.start()
                self.thread.join()

    strategy = Waits()
    runner = lrvx.BacktestRunner(_registry(), 0.0, 10_000.0)
    runner.set_strategy(strategy)
    runner.run_tape(first)
    assert strategy.prices == FIRST[:1] + SECOND + FIRST[1:], strategy.prices


def test_a_handler_may_wait_for_a_run_on_another_thread(tmp_path):
    """The reset at the start of the second run does not wait for the handler.

    In a process of its own: a reset that waits stops the whole interpreter.
    """
    env = {**os.environ, "PYTHONPATH": os.pathsep.join(sys.path)}
    subprocess.run([sys.executable, __file__, str(tmp_path)], env=env, check=True, timeout=60)


if __name__ == "__main__":
    _wait_in_a_handler_for_another_run(Path(sys.argv[1]))
