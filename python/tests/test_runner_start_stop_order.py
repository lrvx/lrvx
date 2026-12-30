"""An executor and a market data recorder run for longer than the strategies:
orders placed in ``on_start`` and sent from ``on_stop`` find the executor
running. Attaching the one that is there already does not restart it.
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


@pytest.mark.parametrize("threaded", [False, True])
def test_a_strategy_is_not_added_to_a_runner_that_runs(threaded):
    log, late = [], []
    registry = lrvx.SymbolRegistry()
    btc = registry.add_symbol("test", "BTC", 0.01)
    runner = lrvx.Runner(registry, None, threaded=threaded)
    runner.add_strategy(Places([btc], log))
    runner.start()
    with pytest.raises(lrvx.LrvxError, match="add_strategy") as refused:
        runner.add_strategy(Places([btc], late))
    assert refused.value.code == "E_VAL_002"

    runner.on_trade(btc, 100.0, 1.0, True, 1)
    runner.stop()
    assert log == ["strategy start", "strategy stop"]
    assert late == []


@pytest.mark.parametrize("threaded", [False, True])
def test_a_strategy_added_after_stop_starts_with_the_next_run(threaded):
    first, second = [], []
    registry = lrvx.SymbolRegistry()
    btc = registry.add_symbol("test", "BTC", 0.01)
    runner = lrvx.Runner(registry, None, threaded=threaded)
    runner.add_strategy(Places([btc], first))
    runner.start()
    runner.stop()
    runner.add_strategy(Places([btc], second))
    assert second == []
    runner.start()
    runner.stop()
    assert first == ["strategy start", "strategy stop"] * 2
    assert second == ["strategy start", "strategy stop"]


@pytest.mark.parametrize("threaded", [False, True])
def test_attaching_the_part_that_is_there_does_not_restart_it(threaded):
    log = []
    runner = lrvx.Runner(lrvx.SymbolRegistry(), lambda signal: None, threaded=threaded)
    executor, recorder = Executor(log), Recorder(log)
    runner.set_executor(executor)
    runner.set_market_data_recorder(recorder)
    runner.start()
    runner.set_executor(executor)
    runner.set_market_data_recorder(recorder)
    assert log == ["executor start", "recorder start"]

    log.clear()
    runner.set_executor(Executor(log))
    runner.set_market_data_recorder(Recorder(log))
    assert log == ["executor stop", "executor start", "recorder stop", "recorder start"]
    runner.set_executor(None)
    runner.set_executor(executor)
    runner.stop()
    assert log[4:] == ["executor stop", "executor start", "recorder stop", "executor stop"]


@pytest.mark.parametrize("threaded", [False, True])
def test_attaching_the_binary_log_recorder_again_goes_on_with_its_segment(threaded, tmp_path):
    registry = lrvx.SymbolRegistry()
    btc = registry.add_symbol("test", "BTC", 0.01)
    runner = lrvx.Runner(registry, lambda signal: None, threaded=threaded)
    recorder = lrvx.BinaryLogRecorderHook(str(tmp_path))
    runner.set_market_data_recorder(recorder)
    runner.start()
    for n in range(3):
        runner.set_market_data_recorder(recorder)
        runner.on_trade(btc, 100.0 + n, 1.0, True, 1_000 + n)
    runner.stop()
    assert len(list(tmp_path.glob("*.lrvx"))) == 1
    assert recorder.stats()["trades_written"] == 3


def test_attaching_the_executor_again_keeps_its_orders_on_record():
    class Replaces(Executor):
        def replace(self, order_id, order):
            self.log.append(("replace", order.price))

    log = []
    registry = lrvx.SymbolRegistry()
    btc = registry.add_symbol("test", "BTC", 0.01)
    strategy = lrvx.Strategy([btc])
    runner = lrvx.Runner(registry, lambda signal: None)
    runner.add_strategy(strategy)
    executor = Replaces(log)
    runner.set_executor(executor)
    runner.start()
    order_id = strategy.limit_buy(99.0, 1.0)
    runner.set_executor(executor)
    strategy.modify_order(order_id, 98.0, 1.0)
    runner.stop()
    assert log == ["executor start", "submit", ("replace", 98.0), "executor stop"]
