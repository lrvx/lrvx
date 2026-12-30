"""Several Python threads feeding one synchronous runner.

A handler that lets go of the GIL (`time.sleep`, a lock, I/O) lets another
thread bring an event of the same symbol. That thread has to wait for the
handler without keeping the GIL from it. Threads that wait for each other while
one of them has the GIL stop the whole interpreter, so every case runs in a
process of its own, under a timeout.
"""
from __future__ import annotations

import os
import subprocess
import sys
import textwrap

import pytest

import lrvx

BUILD_DIR = os.path.dirname(os.path.dirname(os.path.abspath(lrvx.__file__)))
TIMEOUT = 60

PRELUDE = """
import sys, threading, time
sys.path.insert(0, sys.argv[1])
import lrvx

LIMIT = 30.0
registry = lrvx.SymbolRegistry()
btc = int(registry.add_symbol("test", "BTC", 0.01))
eth = int(registry.add_symbol("test", "ETH", 0.01))
active = set()
overlaps = []
heard = []

class Sleeps(lrvx.Strategy):
    \"\"\"Lets go of the GIL inside every handler.\"\"\"

    def handle(self, symbol, what):
        if symbol in active:
            overlaps.append((symbol, what))
        active.add(symbol)
        for _ in range(3):
            time.sleep(0.0005)
        active.discard(symbol)
        heard.append((symbol, what))

    def on_trade(self, ctx, trade):
        self.handle(trade.symbol, trade.price)

    def on_order_update(self, ctx, event):
        self.handle(event.symbol_id, -event.order_id)

    def on_bar(self, ctx, bar):
        self.handle(bar.symbol, bar.close)

def run(*feeds):
    runner = lrvx.Runner(registry, lambda signal: None)
    runner.add_strategy(Sleeps([btc, eth]))
    runner.start()
    together = threading.Barrier(len(feeds))

    def body(feed):
        together.wait(LIMIT)
        for i in range(1, 31):
            feed(runner, i)

    threads = [threading.Thread(target=body, args=(feed,)) for feed in feeds]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join()
    runner.stop()
    assert overlaps == [], overlaps

def of(symbol, wanted):
    return [what for s, what in heard if s == symbol and wanted(what)]
"""


def _run(body: str) -> None:
    script = PRELUDE + textwrap.dedent(body)
    try:
        done = subprocess.run([sys.executable, "-c", script, BUILD_DIR],
                              capture_output=True, text=True, timeout=TIMEOUT)
    except subprocess.TimeoutExpired:
        pytest.fail(f"the threads were still waiting for each other after {TIMEOUT} s")
    assert done.returncode == 0, done.stdout + done.stderr


def test_two_threads_bring_trades_of_one_symbol() -> None:
    _run("""
        run(lambda runner, i: runner.on_trade(btc, i, 1.0, True, i),
            lambda runner, i: runner.on_trade(btc, 1000 + i, 1.0, True, i))
        assert len(heard) == 60
        assert of(btc, lambda what: what < 1000) == list(range(1, 31))
        assert of(btc, lambda what: what > 1000) == list(range(1001, 1031))
    """)


def test_one_thread_brings_trades_and_another_reports_orders() -> None:
    _run("""
        run(lambda runner, i: runner.on_trade(btc, i, 1.0, True, i),
            lambda runner, i: runner.on_order_event(i, btc, "buy", "ACCEPTED"))
        assert len(heard) == 60
        assert of(btc, lambda what: what > 0) == list(range(1, 31))
        assert of(btc, lambda what: what < 0) == [-i for i in range(1, 31)]
    """)


def test_a_thread_for_each_symbol() -> None:
    """The handlers of two symbols may run side by side, those of one may not."""
    _run("""
        run(lambda runner, i: runner.on_trade(btc, i, 1.0, True, i),
            lambda runner, i: runner.on_trade(eth, i, 1.0, True, i),
            lambda runner, i: runner.on_bar(eth, 1000 + i, 1000 + i, 1000 + i, 1000 + i))
        assert len(heard) == 90
        assert of(btc, lambda what: True) == list(range(1, 31))
        assert of(eth, lambda what: what < 1000) == list(range(1, 31))
        assert of(eth, lambda what: what > 1000) == list(range(1001, 1031))
    """)


def test_a_handler_waits_for_another_thread_that_brings_an_event() -> None:
    """The first handler returns only once the other thread is on its way into the runner."""
    _run("""
        inside, coming = threading.Event(), threading.Event()

        class Waits(Sleeps):
            def on_trade(self, ctx, trade):
                if not inside.is_set():
                    inside.set()
                    assert coming.wait(LIMIT)
                super().on_trade(ctx, trade)

        runner = lrvx.Runner(registry, lambda signal: None)
        runner.add_strategy(Waits([btc]))
        runner.start()
        first = threading.Thread(target=runner.on_trade, args=(btc, 1.0, 1.0, True))
        first.start()
        assert inside.wait(LIMIT)
        coming.set()
        runner.on_trade(btc, 2.0, 1.0, True)
        first.join()
        runner.stop()
        assert [what for _, what in heard] == [1.0, 2.0]
        assert overlaps == []
    """)
