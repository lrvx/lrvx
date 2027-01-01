"""A strategy hears of an order that a pre-trade gate refused.

`on_order_update` gets `REJECTED`, or `REPLACE_REJECTED` for a modify, with the
name of the gate in `reject_reason`. It is called after the callback that sent
the order has returned, whatever runs the strategy.
"""
from __future__ import annotations

import numpy as np
import pytest

import lrvx
from lrvx.paper import PaperBroker

T0 = 1_788_220_800_000_000_000
SECOND = 1_000_000_000


class Risk(lrvx.RiskManager):
    """Refuses an order of more than 1."""

    def allow(self, signal):
        return signal.quantity <= 1.0


class NoOrders(lrvx.OrderValidator):
    def validate(self, signal):
        return False


class Pulled(lrvx.KillSwitch):
    def check(self, signal):
        return False


class Scripted(lrvx.Strategy):
    """Runs `steps[n]` on trade n and `answer` on every refusal."""

    def __init__(self, symbols, steps, answer=None):
        super().__init__(symbols)
        self.steps = list(steps)
        self.answer = answer
        self.trades = 0
        self.ids = []
        self.log = []
        self.events = []

    def send(self, step):
        self.ids.append(step(self))

    def on_trade(self, ctx, trade):
        self.log.append(f"trade {self.trades}")
        self.trades += 1
        if self.trades <= len(self.steps):
            self.send(self.steps[self.trades - 1])
            self.log.append("sent")

    def on_order_update(self, ctx, event):
        if event.status not in ("REJECTED", "REPLACE_REJECTED"):
            return
        self.events.append(event)
        self.log.append(f"{event.status} {self.ids.index(event.order_id)} {event.reject_reason}")
        if self.answer:
            self.send(self.answer)


def registry():
    reg = lrvx.SymbolRegistry()
    return reg, reg.add_symbol("test", "BTCUSDT", tick_size=0.01)


def on_runner(strategy_of, trades, attach, *, threaded=False):
    reg, sym = registry()
    runner = lrvx.Runner(reg, lambda signal: None, threaded=threaded)
    strategy = strategy_of([sym])
    runner.add_strategy(strategy)
    attach(runner)
    runner.start()
    for i in range(trades):
        runner.on_trade(sym, 100.0, 1.0, True, T0 + i * SECOND)
        if threaded:
            runner.drain()
    runner.stop()
    return strategy


def on_live_engine(strategy_of, trades, attach):
    return on_runner(strategy_of, trades, attach, threaded=True)


def in_backtest(strategy_of, trades, attach):
    reg, sym = registry()
    runner = lrvx.BacktestRunner(reg, 0.0, 10_000.0)
    strategy = strategy_of([sym])
    runner.set_strategy(strategy)
    attach(runner)
    ts = np.arange(trades, dtype=np.int64) * SECOND + T0
    runner.run_ohlcv(ts, np.full(trades, 100.0), "BTCUSDT")
    return strategy


def on_paper(strategy_of, trades, attach):
    reg, sym = registry()
    broker = PaperBroker(registry=reg)
    strategy = strategy_of([sym])
    broker.set_strategy(strategy)
    broker.start()
    attach(broker.backtest_runner)
    for i in range(trades):
        broker.observe_trade(sym, 100.0, 1.0, True, ts_ns=T0 + i * SECOND)
    broker.stop()
    return strategy


HOSTS = [on_runner, on_live_engine, in_backtest, on_paper]
every_host = pytest.mark.parametrize("host", HOSTS, ids=lambda host: host.__name__)


def too_large(s):
    return s.limit_buy(90.0, 5.0)


@every_host
@pytest.mark.parametrize("setter, gate, token", [
    ("set_kill_switch", Pulled, "kill_switch"),
    ("set_order_validator", NoOrders, "order_validator"),
    ("set_risk_manager", Risk, "risk_manager"),
])
def test_the_event_names_the_gate_and_comes_after_the_callback(host, setter, gate, token):
    kept = gate()
    s = host(lambda symbols: Scripted(symbols, [too_large]), 2,
             lambda runner: getattr(runner, setter)(kept))

    assert s.log == ["trade 0", "sent", f"REJECTED 0 {token}", "trade 1"]
    [event] = s.events
    assert (event.symbol_id, event.side, event.order_type) == (s.symbols[0], "buy", "limit")
    assert s.position(s.symbols[0]) == 0.0


@every_host
def test_a_refused_modify_leaves_an_order_that_can_be_modified_again(host):
    risk = Risk()

    def modify(qty):
        return lambda s: s.modify_order(s.ids[0], 91.0, qty) or s.ids[0]

    s = host(lambda symbols: Scripted(
        symbols, [lambda s: s.limit_buy(90.0, 1.0), modify(5.0), modify(0.5), modify(6.0)]), 5,
        lambda runner: runner.set_risk_manager(risk))

    assert [line for line in s.log if line.startswith("RE")] == [
        "REPLACE_REJECTED 0 risk_manager", "REPLACE_REJECTED 0 risk_manager"]


@every_host
def test_a_strategy_that_sends_a_refused_order_again_does_not_loop(host):
    risk = Risk()
    s = host(lambda symbols: Scripted(symbols, [too_large], answer=too_large), 3,
             lambda runner: runner.set_risk_manager(risk))

    # One for each trade and one as the run ends.
    assert [e.status for e in s.events] == ["REJECTED"] * 4
    assert [e.order_id for e in s.events] == s.ids[:4]


def test_an_exception_in_the_callback_keeps_the_event():
    def fails(s):
        s.ids.append(too_large(s))
        raise RuntimeError("after the order")

    risk = Risk()
    s = on_runner(lambda symbols: Scripted(symbols, [fails]), 2,
                  lambda runner: runner.set_risk_manager(risk))
    assert s.log == ["trade 0", "REJECTED 0 risk_manager", "trade 1"]


def test_an_executor_that_cannot_modify_is_told_of_the_same_way():
    class SubmitOnly(lrvx.Executor):
        def submit(self, order):
            pass

    executor = SubmitOnly()
    s = on_runner(
        lambda symbols: Scripted(symbols, [
            lambda s: s.limit_buy(90.0, 1.0),
            lambda s: s.modify_order(s.ids[0], 91.0, 2.0) or s.ids[0],
            lambda s: s.cancel_order(s.ids[0]),
        ]), 4,
        lambda runner: runner.set_executor(executor))
    assert [line for line in s.log if line.startswith("RE")] == [
        "REPLACE_REJECTED 0 unsupported_by_executor"]
