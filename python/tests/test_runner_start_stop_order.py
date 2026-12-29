"""An executor and a market data recorder run for longer than the strategies:
orders placed in ``on_start`` and sent from ``on_stop`` find the executor
running.
"""
from __future__ import annotations

import gc

import pytest

import lrvx


class Places(lrvx.Strategy):
    def __init__(self, symbols, log):
        super().__init__(symbols)
        self.log = log

    def on_start(self):
        self.log.append("strategy start")
        self.limit_buy(99.0, 1.0)

    def on_stop(self):
        self.log.append("strategy stop")
        self.cancel_all_orders()


class Executor(lrvx.Executor):
    def __init__(self, log):
        super().__init__()
        self.log = log

    def on_start(self):
        self.log.append("executor start")

    def on_stop(self):
        self.log.append("executor stop")

    def submit(self, signal):
        self.log.append("submit")

    def cancel_all(self, symbol):
        self.log.append("cancel_all")


class Recorder(lrvx.MarketDataRecorderHook):
    def __init__(self, log):
        super().__init__()
        self.log = log

    def on_start(self):
        self.log.append("recorder start")

    def on_stop(self):
        self.log.append("recorder stop")


@pytest.mark.parametrize("threaded", [False, True])
def test_the_executor_starts_first_and_stops_last(threaded):
    log = []
    registry = lrvx.SymbolRegistry()
    btc = registry.add_symbol("test", "BTC", 0.01)
    runner = lrvx.Runner(registry, lambda signal: None, threaded=threaded)
    runner.add_strategy(Places([btc], log))
    runner.set_executor(Executor(log))
    runner.set_market_data_recorder(Recorder(log))

    one_run = ["executor start", "recorder start", "strategy start", "submit",
               "strategy stop", "cancel_all", "recorder stop", "executor stop"]
    for _ in range(2):
        runner.start()
        runner.stop()
    assert log == one_run * 2


@pytest.mark.parametrize("threaded", [False, True])
def test_a_runner_dropped_while_it_runs_stops_the_recorder_and_the_executor(threaded):
    log = []
    registry = lrvx.SymbolRegistry()
    btc = registry.add_symbol("test", "BTC", 0.01)
    runner = lrvx.Runner(registry, lambda signal: None, threaded=threaded)
    runner.add_strategy(Places([btc], log))
    runner.set_executor(Executor(log))
    runner.set_market_data_recorder(Recorder(log))
    runner.start()
    log.clear()

    del runner
    gc.collect()
    assert log == ["recorder stop", "executor stop"]
