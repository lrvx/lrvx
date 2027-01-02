"""What Strategy.order_status() answers, in a backtest and on a Runner."""
from __future__ import annotations

import gc
import re
from pathlib import Path

import numpy as np
import pytest

import lrvx

MIN = 60_000_000_000
START = 1_700_000_000_000_000_000
STRATEGY_MD = Path(__file__).resolve().parents[2] / "docs/reference/python/strategy.md"
LEAVE_THE_STATUS = {
    12: "TRAILING_UPDATED",
    13: "QUEUE_POSITION_UPDATED",
    14: "MARKET_POSITION_CHANGED",
    15: "REPLACE_SUBMITTED",
    16: "REPLACE_ACCEPTED",
    17: "REPLACE_REJECTED",
}


def _documented_codes():
    section = STRATEGY_MD.read_text(encoding="utf-8").split("#### Order status codes", 1)[1]
    section = re.split(r"^#", section, maxsplit=1, flags=re.M)[0]
    return {name: int(code) for code, name in re.findall(r"\| (\d+) \| `(\w+)` ", section)}


CODES = _documented_codes()


class Asking(lrvx.Strategy):
    """Asks for the status of the order in every callback that names one."""

    def __init__(self, symbols, steps=None):
        super().__init__(symbols)
        self.steps = steps or {}
        self.heard = []

    def on_start(self):
        self.bars = 0

    def on_bar(self, ctx, bar):
        self.bars += 1
        if self.bars in self.steps:
            self.steps[self.bars](self)

    def on_fill(self, ctx, event):
        self.heard.append((event.order_id, event.status, self.order_status(event.order_id)))

    def on_order_update(self, ctx, event):
        self.heard.append((event.order_id, event.status, self.order_status(event.order_id)))


def _registry():
    registry = lrvx.SymbolRegistry()
    return registry, registry.add_symbol("test", "BTC", 0.5)


def _backtest(strategy, registry):
    runner = lrvx.BacktestRunner(registry, 0.0, 10_000.0)
    runner.set_strategy(strategy)
    return runner


def _run(runner, bars=6):
    start = START + np.arange(bars, dtype=np.int64) * MIN
    flat = np.full(bars, 100.0)
    runner.run_bars(start, start + MIN, flat, flat, flat, flat, flat, "BTC")


def test_every_documented_code_is_the_one_an_event_leaves():
    assert set(CODES.values()) | set(LEAVE_THE_STATUS) == set(range(22))
    assert not set(CODES.values()) & set(LEAVE_THE_STATUS)
    registry, btc = _registry()
    strategy = Asking([btc])
    runner = lrvx.Runner(registry, lambda signal: None)
    runner.add_strategy(strategy)
    runner.start()
    try:
        for name, code in CODES.items():
            if name == "REPLACED":
                continue  # needs a new order, which on_order_event cannot name
            order = strategy.limit_buy(100.0, 1.0)
            assert strategy.order_status(order) == -1
            if name == "PENDING_CANCEL":
                # It may be of an order that a replacement is still to bring.
                runner.on_order_event(order, btc, "buy", name)
                assert strategy.order_status(order) == -1
                runner.on_order_event(order, btc, "buy", "ACCEPTED")
            runner.on_order_event(order, btc, "buy", name)
            assert strategy.order_status(order) == code, name
            assert strategy.get_order_status(order) == code, name

        order = strategy.limit_buy(100.0, 1.0)
        for name in LEAVE_THE_STATUS.values():
            runner.on_order_event(order, btc, "buy", name)
            assert strategy.order_status(order) == -1, name
        runner.on_order_event(order, btc, "buy", "PARTIALLY_FILLED", fill_qty=0.5,
                              fill_price=100.0)
        for name in [*LEAVE_THE_STATUS.values(), "REPLACED"]:
            runner.on_order_event(order, btc, "buy", name)
            assert strategy.order_status(order) == CODES["PARTIALLY_FILLED"], name
    finally:
        runner.stop()


@pytest.mark.parametrize("threaded", [False, True])
def test_a_runner_tells_each_strategy_of_its_own_orders(threaded):
    registry, btc = _registry()
    first, second = Asking([btc]), Asking([btc])
    runner = lrvx.Runner(registry, lambda signal: None, threaded=threaded)
    runner.add_strategy(first)
    runner.add_strategy(second)
    runner.start()
    try:
        order = first.limit_buy(100.0, 2.0)
        other = second.limit_buy(100.0, 2.0)
        runner.on_order_event(order, btc, "buy", "ACCEPTED")
        runner.on_order_event(order, btc, "buy", "FILLED", fill_qty=2.0, fill_price=100.0)
        runner.on_order_event(order, btc, "buy", "REJECTED", reject_reason="too late")
        runner.on_order_event(other, btc, "buy", "CANCELED")
        runner.drain()
        assert first.heard == [(order, "ACCEPTED", 2), (order, "FILLED", 4),
                               (order, "REJECTED", 4)]
        assert (first.order_status(order), first.order_status(other)) == (4, -1)
        assert (second.order_status(order), second.order_status(other)) == (-1, 6)
    finally:
        runner.stop()


def test_a_backtest_answers_in_the_callbacks_and_after_the_run():
    registry, btc = _registry()
    ids = {}
    asked = {}

    def send(s):
        ids["market"] = s.market_buy(1.0)
        ids["off_tick"] = s.limit_buy(90.2, 1.0)
        ids["resting"] = s.limit_buy(90.0, 1.0)
        ids["canceled"] = s.limit_buy(80.0, 1.0)
        asked["sent"] = [s.order_status(i) for i in ids.values()]

    def modify(s):
        s.modify_order(ids["resting"], 91.0, 2.0)

    def cancel(s):
        asked["modified"] = s.order_status(ids["resting"])
        s.cancel_order(ids["canceled"])

    strategy = Asking([btc], {1: send, 3: modify, 5: cancel})
    runner = _backtest(strategy, registry)
    _run(runner)

    assert asked == {"sent": [-1, -1, -1, -1], "modified": CODES["ACCEPTED"]}
    assert {name: strategy.order_status(i) for name, i in ids.items()} == {
        "market": CODES["FILLED"],
        "off_tick": CODES["REJECTED"],
        "resting": CODES["ACCEPTED"],
        "canceled": CODES["CANCELED"],
    }
    assert strategy.order_status(max(ids.values()) + 1) == -1
    assert [(name, code) for i, name, code in strategy.heard if i == ids["resting"]] == [
        ("SUBMITTED", 1), ("ACCEPTED", 2), ("REPLACED", 2)]
    assert [(name, code) for i, name, code in strategy.heard if i != ids["resting"]
            if code != CODES[name]] == []


def test_a_second_run_starts_with_no_orders():
    registry, btc = _registry()
    ids = []
    at_start = []

    def send(s):
        at_start.append([s.order_status(i) for i in ids])
        ids.extend([s.market_buy(1.0), s.limit_buy(90.0, 1.0)])

    strategy = Asking([btc], {1: send})
    runner = _backtest(strategy, registry)
    _run(runner)
    assert [strategy.order_status(i) for i in ids] == [4, 2]
    _run(runner)
    assert at_start == [[], [-1, -1]]
    assert [strategy.order_status(i) for i in ids] == [-1, -1, 4, 2]


def test_a_refused_cancel_leaves_the_order_working():
    registry, btc = _registry()
    strategy = Asking([btc])
    runner = lrvx.Runner(registry, lambda signal: None)
    runner.add_strategy(strategy)
    runner.start()
    try:
        order = strategy.limit_buy(100.0, 1.0)
        runner.on_order_event(order, btc, "buy", "ACCEPTED")
        runner.on_order_event(order, btc, "buy", "PENDING_CANCEL")
        runner.on_order_event(order, btc, "buy", "REJECTED",
                              reject_reason="cancel rejected: too many requests")
        assert strategy.order_status(order) == CODES["ACCEPTED"]
        runner.on_order_event(order, btc, "buy", "FILLED", fill_qty=1.0, fill_price=100.0)
        assert strategy.order_status(order) == CODES["FILLED"]
    finally:
        runner.stop()


def test_a_strategy_that_replaces_another_trades_in_its_place():
    registry, btc = _registry()
    first, second = Asking([btc]), Asking([btc])
    signals = []
    runner = lrvx.Runner(registry, lambda signal: signals.append(signal.order_id))
    runner.add_strategy(first)
    runner.start()
    try:
        taken_over = first.limit_buy(100.0, 1.0)
        runner.on_order_event(taken_over, btc, "buy", "ACCEPTED")
        runner.replace_strategy(0, second)
        assert second.order_status(taken_over) == CODES["ACCEPTED"]

        order = second.limit_buy(100.0, 1.0)
        assert signals == [taken_over, order]
        runner.on_order_event(order, btc, "buy", "CANCELED")
        assert second.heard == [(order, "CANCELED", CODES["CANCELED"])]
    finally:
        runner.stop()


def test_the_statuses_stay_after_the_runner_is_gone():
    registry, btc = _registry()
    ids = []
    strategy = Asking([btc], {1: lambda s: ids.append(s.market_buy(1.0))})
    _run(_backtest(strategy, registry))
    gc.collect()
    assert strategy.order_status(ids[0]) == CODES["FILLED"]

    # The orders of the next runner take their place.
    second = _backtest(strategy, registry)
    _run(second)
    first_order, order = ids
    del second
    gc.collect()
    assert strategy.order_status(order) == CODES["FILLED"]
    assert first_order == order or strategy.order_status(first_order) == -1


def test_a_replaced_strategy_keeps_the_statuses_too():
    registry, btc = _registry()
    replaced, strategy, never = Asking([btc]), Asking([btc]), Asking([btc])
    runner = lrvx.Runner(registry, lambda signal: None)
    runner.add_strategy(replaced)
    runner.start()
    runner.replace_strategy(0, strategy)
    order = strategy.limit_buy(100.0, 1.0)
    runner.on_order_event(order, btc, "buy", "ACCEPTED")
    runner.stop()
    del runner
    gc.collect()
    assert [s.order_status(order) for s in (replaced, strategy, never)] == [2, 2, -1]
