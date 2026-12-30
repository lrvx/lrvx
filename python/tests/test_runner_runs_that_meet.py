"""``start()`` and ``stop()`` of a runner that meet: one is called while the
other is in progress, from a callback or on another thread. A start during a
stop is refused. A stop during a start is carried out by that start.
"""
from __future__ import annotations

import os
import subprocess
import sys
import threading

import pytest

import lrvx

BUILD_DIR = os.path.dirname(os.path.dirname(os.path.abspath(lrvx.__file__)))
LIMIT = 30.0


class Calls(lrvx.Strategy):
    """Writes down its callbacks and does, once, what a test puts in one."""

    def __init__(self, symbols, log, name, on_start=None, on_stop=None):
        super().__init__(symbols)
        self.log = log
        self.name = name
        self.once = {"start": on_start, "stop": on_stop}

    def heard(self, kind):
        self.log.append(f"{self.name} {kind}")
        then, self.once[kind] = self.once[kind], None
        if then:
            then()

    def on_start(self):
        self.heard("start")

    def on_stop(self):
        self.heard("stop")

    def on_trade(self, ctx, trade):
        self.log.append(f"{self.name} trade")


ONE_RUN = ["first start", "second start", "first stop", "second stop"]


def _runner(threaded, log, **hooks):
    registry = lrvx.SymbolRegistry()
    btc = registry.add_symbol("test", "BTC", 0.01)
    runner = lrvx.Runner(registry, None, threaded=threaded)
    runner.add_strategy(Calls([btc], log, "first", **hooks))
    runner.add_strategy(Calls([btc], log, "second"))
    return runner, btc


def _expect_a_refusal(runner):
    with pytest.raises(lrvx.LrvxError, match=r"Runner\.start") as refused:
        runner.start()
    assert refused.value.code == "E_VAL_002"


def _expect_a_whole_run(runner, btc, log):
    log.clear()
    runner.start()
    runner.on_trade(btc, 100.0, 1.0, True, 1)
    runner.drain()
    runner.stop()
    assert log[:2] == ONE_RUN[:2]
    assert sorted(log[2:4]) == ["first trade", "second trade"]
    assert log[4:] == ONE_RUN[2:]


@pytest.mark.parametrize("threaded", [False, True])
def test_a_start_in_on_stop_is_refused(threaded):
    log, refusals = [], []

    def start():
        _expect_a_refusal(runner)
        refusals.append(1)

    runner, btc = _runner(threaded, log, on_stop=start)
    runner.start()
    runner.stop()
    assert log == ONE_RUN
    assert refusals == [1]
    _expect_a_whole_run(runner, btc, log)


@pytest.mark.parametrize("threaded", [False, True])
def test_a_start_on_another_thread_during_a_stop_is_refused(threaded):
    log = []
    stopping, go_on = threading.Event(), threading.Event()

    def hold():
        stopping.set()
        go_on.wait(LIMIT)

    runner, btc = _runner(threaded, log, on_stop=hold)
    runner.start()
    stop = threading.Thread(target=runner.stop, daemon=True)
    stop.start()
    assert stopping.wait(LIMIT)
    try:
        runner.stop()
        _expect_a_refusal(runner)
    finally:
        go_on.set()
        stop.join(LIMIT)
    assert not stop.is_alive()
    assert log == ONE_RUN
    _expect_a_whole_run(runner, btc, log)


@pytest.mark.parametrize("threaded", [False, True])
def test_a_stop_in_on_start_ends_the_run_once_every_strategy_has_started(threaded):
    log = []
    runner, btc = _runner(threaded, log, on_start=lambda: runner.stop())
    runner.start()
    assert log == ONE_RUN
    _expect_a_whole_run(runner, btc, log)


def test_a_stop_in_on_start_waits_for_a_callback_of_another_thread():
    # The callback needs the GIL to return. A start() that kept it would never
    # end, and would take the whole interpreter with it.
    script = f"""
import sys, threading, time
sys.path.insert(0, {BUILD_DIR!r})
import lrvx

called = threading.Event()

class Stops(lrvx.Strategy):
    def on_start(self):
        runner.on_trade(btc, 100.0, 1.0, True, 1)
        called.wait({LIMIT})
        runner.stop()

    def on_trade(self, ctx, trade):
        called.set()
        time.sleep(0.2)
        print("trade")

    def on_stop(self):
        print("stop")

registry = lrvx.SymbolRegistry()
btc = registry.add_symbol("test", "BTC", 0.01)
runner = lrvx.Runner(registry, None, threaded=True)
runner.add_strategy(Stops([btc]))
runner.start()
print("started")
"""
    done = subprocess.run([sys.executable, "-c", script], capture_output=True, text=True,
                          timeout=2 * LIMIT)
    assert done.stdout.split() == ["trade", "stop", "started"], done.stderr
