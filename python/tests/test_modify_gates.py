"""A Modify and the pre-trade gates, in both live runner modes and in a backtest.

A Modify passes unasked only when it surely takes risk away: the price stays
and the new quantity is not above what is left of the order. Every other one
is shown to the kill switch, the order validator and the risk manager as the
order it would become, and the first of them that refuses leaves the resting
order as it was. The executor is an in-process fake: nothing leaves the
process.
"""
from __future__ import annotations

import numpy as np
import pytest

import lrvx

T0 = 1_788_220_800_000_000_000
STEP = 60_000_000_000

HOSTS = pytest.mark.parametrize("host", ["sync", "threaded", "backtest"])
LIVE = pytest.mark.parametrize("host", ["sync", "threaded"])

# (gate, the name it goes by in the error text, its token)
GATES = [("kill", "kill switch", "kill_switch"),
         ("validator", "order validator", "order_validator"),
         ("risk", "risk manager", "risk_manager")]
EACH_GATE = pytest.mark.parametrize("gate,name,token", GATES, ids=[g[0] for g in GATES])

SEEN_FIELDS = ("order_id", "symbol", "side", "order_type", "price", "quantity", "trigger_price",
               "trailing_offset", "trailing_bps", "new_price", "new_quantity",
               "time_in_force", "reduce_only", "post_only")


class Gates:
    """The three gates. Each one answers by its `refuses[gate](signal)`."""

    def __init__(self):
        self.asked = []
        self.refuses = {"kill": lambda s: False, "validator": lambda s: False,
                        "risk": lambda s: False}
        gates = self

        def answer(gate, signal):
            gates.asked.append((gate, {f: getattr(signal, f) for f in SEEN_FIELDS}))
            return not gates.refuses[gate](signal)

        class Kill(lrvx.KillSwitch):
            def check(self, signal):
                return answer("kill", signal)

        class Validator(lrvx.OrderValidator):
            def validate(self, signal):
                return answer("validator", signal)

        class Risk(lrvx.RiskManager):
            def allow(self, signal):
                return answer("risk", signal)

        self.hooks = (Kill(), Validator(), Risk())

    def attach(self, runner):
        runner.set_kill_switch(self.hooks[0])
        runner.set_order_validator(self.hooks[1])
        runner.set_risk_manager(self.hooks[2])

    def take_asked(self):
        asked, self.asked = self.asked, []
        return asked


def _terms(order):
    """What a Modify sets: the limit price of an order, or its trigger when it
    has no limit price, and the quantity."""
    return order.price or order.trigger_price, order.quantity


class RecordingExecutor(lrvx.Executor):
    def __init__(self):
        super().__init__()
        self.submitted = []
        self.replaced = []

    def submit(self, order):
        self.submitted.append(order.id)

    def replace(self, old_id, order):
        self.replaced.append((old_id, *_terms(order)))


class SimulatorWatch(lrvx.ExecutionListener):
    def __init__(self):
        super().__init__()
        self.submitted = []
        self.replaced = []

    def on_submitted(self, order):
        self.submitted.append(order.id)

    def on_replaced(self, old_order, new_order):
        self.replaced.append((old_order.id, *_terms(new_order)))


class Scripted(lrvx.Strategy):
    """Runs one step per trade or bar and keeps lrvx.last_error() after it."""

    def __init__(self, symbols, steps):
        super().__init__(symbols)
        self._steps = list(steps)
        self.results = []
        self.errors = []
        self.fills = []
        self.position_now = 0.0

    def on_trade(self, ctx, trade):
        if len(self.results) == len(self._steps):
            return
        self.results.append(self._steps[len(self.results)](self))
        self.errors.append(lrvx.last_error())

    def on_bar(self, ctx, bar):
        self.on_trade(ctx, bar)

    def on_fill(self, ctx, event):
        self.fills.append((event.order_id, event.fill_price, event.fill_qty))
        self.position_now = ctx.position


class Run:
    """The outcome of a script: the strategy, what the executor got, the symbol."""

    def __init__(self, host, strategy, venue, symbol):
        self.host = host
        self.strategy = strategy
        self.submitted = venue.submitted
        self.replaced = venue.replaced
        self.symbol = symbol

    def expect_dropped(self, step, name, token):
        reached = "no executor" if self.host == "backtest" else \
            "neither on_signal nor the executor"
        assert self.strategy.errors[step] == (
            f"emit: modify signal for order {self.strategy.results[0]} on symbol {self.symbol} "
            f"was dropped by the {name}; it reached {reached} [{token}]")


def _registry():
    reg = lrvx.SymbolRegistry()
    reg.add_symbol("test", "ETHUSDT", tick_size=0.01)
    sym = reg.add_symbol("test", "BTCUSDT", tick_size=0.01)
    assert int(sym) != 0
    return reg, sym


def _run(host, steps, gates, lows=None, between=None):
    """Runs `steps`, one per event. `lows[i]` is the low of bar i in a backtest
    (99.5 when not named); `between[i](runner, strategy, sym)` runs on the
    host's thread of a live runner after step i."""
    reg, sym = _registry()
    strategy = Scripted([sym], steps)
    if host == "backtest":
        runner = lrvx.BacktestRunner(reg, fee_rate=0.0, initial_capital=100_000.0)
        watch = SimulatorWatch()
        gates.attach(runner)
        runner.set_strategy(strategy)
        runner.add_execution_listener(watch)
        n = len(steps) + 2
        at = T0 + STEP * np.arange(n, dtype=np.int64)
        low = np.full(n, 99.5)
        for i, value in (lows or {}).items():
            low[i] = value
        flat = np.full(n, 100.0)
        runner.run_bars(at, at + STEP - 1, flat, np.full(n, 100.5), low, flat,
                        np.full(n, 1000.0), "BTCUSDT")
        run = Run(host, strategy, watch, int(sym))
    else:
        runner = lrvx.Runner(reg, lambda s: None, threaded=(host == "threaded"))
        executor = RecordingExecutor()
        gates.attach(runner)
        runner.set_executor(executor)
        runner.add_strategy(strategy)
        runner.start()
        try:
            for i in range(len(steps)):
                runner.on_trade(sym, 100.0, 1.0, True, T0 + i)
                runner.drain()
                if between and i in between:
                    between[i](runner, strategy, sym)
                    runner.drain()
        finally:
            runner.stop()
        run = Run(host, strategy, executor, int(sym))
    assert len(strategy.results) == len(steps), "every step ran"
    return run


def _set(gates, **refuses):
    """A step that changes what the gates refuse and emits nothing."""
    def step(strategy):
        gates.refuses.update(refuses)
    return step


def _modify(price, qty):
    return lambda s: s.modify_order(s.results[0], price, qty)


def _always(signal):
    return True


@HOSTS
def test_an_order_does_not_outgrow_a_risk_limit_or_a_triggered_kill_switch(host):
    """The limit is 1.0 per order. The order rests at 1.0 and asks for 100."""
    gates = Gates()
    gates.refuses["risk"] = lambda signal: signal.quantity > 1.0
    halted = []
    gates.refuses["kill"] = lambda signal: bool(halted)

    run = _run(host, [
        lambda s: s.limit_buy(99.0, 1.0),
        lambda s: s.limit_buy(99.0, 100.0),
        _modify(99.0, 100.0),
        lambda s: halted.append(True),
        _modify(99.0, 100.0),
    ], gates, lows={5: 98.0})
    order_id = run.strategy.results[0]

    assert run.strategy.errors[0] == ""
    assert run.strategy.errors[1].endswith("[risk_manager]"), "a new order of 100 is refused"
    run.expect_dropped(2, "risk manager", "risk_manager")
    run.expect_dropped(4, "kill switch", "kill_switch")
    assert run.replaced == []
    assert run.submitted == [order_id]
    if host == "backtest":
        assert run.strategy.fills == [(order_id, 99.0, 1.0)]
        assert run.strategy.position_now == 1.0


@HOSTS
@EACH_GATE
def test_each_gate_refuses_a_growth_and_a_price_move(host, gate, name, token):
    gates = Gates()
    run = _run(host, [
        lambda s: s.limit_buy(90.0, 3.0),
        _set(gates, **{gate: _always}),
        _modify(90.0, 3.5),
        _modify(91.0, 3.0),
        _modify(89.0, 1.0),
    ], gates)
    order_id = run.strategy.results[0]

    for step in (2, 3, 4):
        run.expect_dropped(step, name, token)
    assert run.replaced == []
    # The gates after the one that refused are not asked.
    order = [g[0] for g in GATES]
    upto = order[:order.index(gate) + 1]
    assert [g for g, _ in gates.asked] == order + upto * 3


PLACED = [
    pytest.param(lambda s: s.limit_buy(90.0, 3.0), 91.0,
                 dict(side="buy", order_type="limit", price=90.0, trigger_price=0.0),
                 dict(price=91.0), id="limit"),
    pytest.param(lambda s: s.stop_market("sell", 90.0, 3.0), 91.0,
                 dict(side="sell", order_type="stop_market", price=0.0, trigger_price=90.0),
                 dict(trigger_price=91.0), id="stop-market"),
    pytest.param(lambda s: s.stop_limit("sell", 90.0, 89.0, 3.0), 88.5,
                 dict(side="sell", order_type="stop_limit", price=89.0, trigger_price=90.0),
                 dict(price=88.5), id="stop-limit"),
    pytest.param(lambda s: s.trailing_stop_percent("sell", 500, 3.0), 91.0,
                 dict(side="sell", order_type="trailing_stop", price=0.0, trigger_price=0.0,
                      trailing_bps=500),
                 dict(trigger_price=91.0), id="trailing-stop-percent"),
    pytest.param(lambda s: s.limit_buy(90.0, 3.0, tif="post_only"), 91.0,
                 dict(side="buy", order_type="limit", price=90.0, trigger_price=0.0,
                      time_in_force="post_only", post_only=True),
                 dict(price=91.0), id="post-only-limit"),
]


@HOSTS
@pytest.mark.parametrize("place,new_price,placed,moved", PLACED)
def test_the_gates_see_a_new_order_and_then_the_order_it_would_become(host, place, new_price,
                                                                      placed, moved):
    gates = Gates()
    shown = []
    run = _run(host, [
        place,
        lambda s: shown.append(gates.take_asked()),
        _modify(new_price, 4.0),
        lambda s: shown.append(gates.take_asked()),
    ], gates)

    want = dict(dict(order_id=run.strategy.results[0], symbol=run.symbol, quantity=3.0,
                     trailing_offset=0.0, trailing_bps=0, new_price=0.0, new_quantity=0.0,
                     time_in_force="gtc", reduce_only=False, post_only=False),
                **placed)
    assert shown[0] == [(g, want) for g in ("kill", "validator", "risk")]
    want = dict(want, quantity=4.0, **moved)
    assert shown[1] == [(g, want) for g in ("kill", "validator", "risk")]
    assert run.strategy.errors[2] == ""
    assert run.replaced == [(run.strategy.results[0], new_price, 4.0)]


@HOSTS
def test_a_shrink_at_the_same_price_is_not_asked_about(host):
    gates = Gates()
    run = _run(host, [
        lambda s: s.limit_buy(90.0, 3.0),
        _set(gates, kill=_always, validator=_always, risk=_always),
        lambda s: gates.take_asked() and None,
        _modify(90.0, 3.0),
        _modify(90.0, 1.0),
        _modify(90.0, 2.0),
    ], gates)
    order_id = run.strategy.results[0]

    assert run.replaced == [(order_id, 90.0, 3.0), (order_id, 90.0, 1.0)]
    assert run.strategy.errors[3:5] == ["", ""]
    # 1.0 is what is left after the shrink, so going back up to 2.0 is a growth.
    run.expect_dropped(5, "kill switch", "kill_switch")
    assert [(g, s["quantity"]) for g, s in gates.asked] == [("kill", 2.0)]


@HOSTS
def test_a_refused_modify_is_no_ground_for_the_next_one(host):
    """The order is still 3.0 at 90.0 after a refusal, and an accepted growth
    is what the next one is judged against."""
    gates = Gates()
    gates.refuses["risk"] = lambda signal: signal.quantity > 5.0
    run = _run(host, [
        lambda s: s.limit_buy(90.0, 3.0),
        _modify(90.0, 8.0),
        _modify(90.0, 7.0),
        _modify(90.0, 5.0),
        _set(gates, risk=_always),
        _modify(90.0, 5.0),
        _modify(90.0, 5.5),
    ], gates)
    order_id = run.strategy.results[0]

    for step in (1, 2, 6):
        run.expect_dropped(step, "risk manager", "risk_manager")
    assert [run.strategy.errors[i] for i in (3, 5)] == ["", ""]
    assert run.replaced == [(order_id, 90.0, 5.0), (order_id, 90.0, 5.0)]
    assert [s["quantity"] for g, s in gates.asked if g == "risk"] == [3.0, 8.0, 7.0, 5.0, 5.5]


def test_the_simulator_fills_the_order_as_it_was_before_a_refused_modify():
    """At 100.2 the order would trade on the next open; at 99.0 only the low of
    the fifth bar reaches it."""
    gates = Gates()
    gates.refuses["validator"] = lambda signal: signal.price > 99.5
    run = _run("backtest", [
        lambda s: s.limit_buy(99.0, 2.0),
        _modify(100.2, 1.0),
        lambda s: list(s.fills),
        lambda s: None,
    ], gates, lows={4: 98.0})
    order_id = run.strategy.results[0]

    run.expect_dropped(1, "order validator", "order_validator")
    assert run.strategy.results[2] == [], "it did not move into the market"
    assert run.replaced == []
    assert run.strategy.fills == [(order_id, 99.0, 2.0)]
    assert run.strategy.position_now == 2.0


@LIVE
def test_reported_fills_lower_the_quantity_that_passes_unasked(host):
    """3.0 with 1.0 filled leaves 2.0. After an accepted Modify to 4.0 all of
    the 4.0 is left, and 0.5 of it filled leaves 3.5."""
    gates = Gates()

    def fill(qty):
        return lambda runner, strategy, sym: runner.on_order_event(
            strategy.results[0], sym, "buy", "PARTIALLY_FILLED", fill_qty=qty,
            fill_price=90.0, ts_ns=T0)

    run = _run(host, [
        lambda s: s.limit_buy(90.0, 3.0),
        _set(gates, risk=_always),
        _modify(90.0, 2.5),
        _modify(90.0, 2.0),
        _set(gates, risk=lambda signal: False),
        _modify(90.0, 4.0),
        _set(gates, risk=_always),
        _modify(90.0, 3.75),
        _modify(90.0, 3.5),
    ], gates, between={1: fill(1.0), 6: fill(0.5)})
    order_id = run.strategy.results[0]

    assert [f[2] for f in run.strategy.fills] == [1.0, 0.5]
    run.expect_dropped(2, "risk manager", "risk_manager")
    run.expect_dropped(7, "risk manager", "risk_manager")
    assert [run.strategy.errors[i] for i in (3, 5, 8)] == ["", "", ""]
    assert run.replaced == [(order_id, 90.0, 2.0), (order_id, 90.0, 4.0), (order_id, 90.0, 3.5)]


@LIVE
def test_an_order_that_closed_is_unknown_and_no_gate_is_asked(host):
    gates = Gates()
    run = _run(host, [
        lambda s: s.limit_buy(90.0, 3.0),
        lambda s: gates.take_asked() and None,
        _modify(90.0, 100.0),
        lambda s: s.modify_order(424242, 90.0, 1.0),
    ], gates, between={1: lambda runner, s, sym: runner.order_closed(s.results[0])})

    assert gates.asked == []
    assert run.replaced == []
    assert run.strategy.errors[2].endswith("[unknown_order]")
    assert run.strategy.errors[3].endswith("[unknown_order]")


@LIVE
def test_without_an_executor_the_gates_decide_what_on_signal_sees(host):
    """A runner that hands its signals to a callback keeps the same record as
    soon as a gate is attached."""
    reg, sym = _registry()
    gates = Gates()
    delivered = []
    runner = lrvx.Runner(
        reg, lambda s: delivered.append((s.order_type, s.order_id, s.new_price, s.new_quantity)),
        threaded=(host == "threaded"))
    gates.attach(runner)
    strategy = Scripted([sym], [
        lambda s: s.limit_buy(90.0, 3.0),
        _modify(90.5, 4.0),
        _set(gates, kill=_always),
        _modify(90.5, 100.0),
        _modify(90.5, 2.0),
        lambda s: s.modify_order(424242, 90.0, 1.0),
    ])
    runner.add_strategy(strategy)
    runner.start()
    for i in range(6):
        runner.on_trade(sym, 100.0, 1.0, True, T0 + i)
        runner.drain()
    runner.stop()
    order_id = strategy.results[0]

    assert delivered == [("limit", order_id, 0.0, 0.0),
                         ("modify", order_id, 90.5, 4.0),
                         ("modify", order_id, 90.5, 2.0)]
    assert strategy.errors[1] == ""
    Run(host, strategy, RecordingExecutor(), int(sym)).expect_dropped(
        3, "kill switch", "kill_switch")
    assert strategy.errors[4] == ""
    assert "424242" in strategy.errors[5]
    assert strategy.errors[5].endswith("[unknown_order]")


@LIVE
def test_with_neither_a_gate_nor_an_executor_on_signal_sees_every_modify(host):
    reg, sym = _registry()
    delivered = []
    runner = lrvx.Runner(reg, lambda s: delivered.append((s.order_type, s.order_id)),
                         threaded=(host == "threaded"))
    strategy = Scripted([sym], [lambda s: s.modify_order(424242, 90.0, 1.0)])
    runner.add_strategy(strategy)
    runner.start()
    runner.on_trade(sym, 100.0, 1.0, True, T0)
    runner.drain()
    runner.stop()

    assert delivered == [("modify", 424242)]
    assert strategy.errors == [""]


@pytest.mark.parametrize("host", ["sync", "backtest"])
@EACH_GATE
def test_a_gate_that_raises_refuses_the_modify(host, gate, name, token):
    gates = Gates()

    def broken(signal):
        raise RuntimeError("the gate is broken")

    run = _run(host, [
        lambda s: s.limit_buy(90.0, 3.0),
        _set(gates, **{gate: broken}),
        _modify(90.0, 100.0),
    ], gates)

    assert run.replaced == []
    run.expect_dropped(2, name, token)


MS = 1_000_000


def _simulator_with_an_outage():
    """A simulator whose venue is down from 2 ms until 4 ms; its orders stay."""
    sim = lrvx.SimulatedExecutor()
    venue = lrvx.VenueAvailability()
    venue.schedule_outage(2 * MS, 2 * MS, "hold")
    sim.set_venue_availability(venue)
    sim.on_bar(1, 100.0)
    return sim


def _bar_at(sim, ms, symbol=1):
    sim.advance_clock(ms * MS)
    sim.on_bar(symbol, 100.0)


def _fills(sim):
    return [(f["order_id"], f["symbol"], f["side"], f["quantity"]) for f in sim.fills_list()]


def test_the_simulator_keeps_side_and_type_of_an_order_modified_twice_in_an_outage():
    sim = _simulator_with_an_outage()
    sim.submit_order(1, "sell", 90.0, 3.0, type="stop_market")
    sim.submit_order(2, "sell", 110.0, 3.0, type="limit")
    _bar_at(sim, 2)
    for order_id, first, second in ((1, 92.0, 94.0), (2, 108.0, 106.0)):
        assert sim.modify_order(order_id, first, 2.0, symbol=1) == "pending"
        assert sim.modify_order(order_id, second, 1.0, symbol=1) == "pending"

    _bar_at(sim, 4)
    assert _fills(sim) == []
    sim.on_bar(1, 94.5)
    assert _fills(sim) == [], "the stop is at 94"
    sim.on_bar(1, 93.5)
    assert _fills(sim) == [(1, 1, "sell", 1.0)]
    sim.on_bar(1, 105.5)
    assert _fills(sim) == [(1, 1, "sell", 1.0)], "the limit is at 106"
    sim.on_bar(1, 106.5)
    assert _fills(sim) == [(1, 1, "sell", 1.0), (2, 1, "sell", 1.0)]


def test_the_simulator_modifies_an_order_that_it_got_in_the_same_outage():
    sim = _simulator_with_an_outage()
    _bar_at(sim, 2, symbol=5)
    sim.submit_order(1, "sell", 90.0, 3.0, type="stop_market", symbol=5)
    assert not sim.order_is_live(1)
    # The symbol of the order counts, not the one named in the call.
    assert sim.modify_order(1, 94.0, 2.0, symbol=1) == "pending"

    _bar_at(sim, 4, symbol=5)
    assert sim.order_is_live(1)
    assert _fills(sim) == []
    sim.on_bar(5, 93.5)
    assert _fills(sim) == [(1, 5, "sell", 2.0)]


def test_the_simulator_leaves_a_trigger_where_a_modify_on_its_way_puts_it():
    """A trailing stop keeps its trigger when the new one is 0, and the one it
    keeps is the one asked for before."""
    sim = lrvx.SimulatedExecutor()
    sim.on_bar(1, 100.0)
    sim.set_replace_ack_latency(5 * MS)
    sim.submit_order(1, "sell", 0.0, 3.0, type="trailing_stop", trailing_offset=10.0)
    assert sim.modify_order(1, 95.0, 3.0, symbol=1) == "pending"
    assert sim.modify_order(1, 0.0, 2.0, symbol=1) == "pending"

    sim.advance_clock(5 * MS)
    sim.on_bar(1, 96.0)
    assert _fills(sim) == []
    sim.on_bar(1, 94.5)
    assert _fills(sim) == [(1, 1, "sell", 2.0)]


@pytest.mark.parametrize("kind, at, to", [("limit", 110.0, 108.0), ("stop_market", 90.0, 92.0)])
def test_the_simulator_refuses_to_modify_an_order_cancelled_beside_its_replacement(kind, at, to):
    sim = lrvx.SimulatedExecutor()
    sim.on_bar(1, 100.0)
    sim.set_replace_ack_latency(5 * MS)
    sim.submit_order(1, "sell", at, 3.0, type=kind)
    assert sim.modify_order(1, to, 2.0, symbol=1) == "pending"
    sim.cancel_order(1)
    assert not sim.order_is_live(1)
    assert sim.modify_order(1, to, 2.0, symbol=1) == "refused"

    # Neither replacement brings it back.
    _bar_at(sim, 5)
    assert not sim.order_is_live(1)
    assert sim.modify_order(1, to, 2.0, symbol=1) == "refused"
    sim.on_bar(1, 120.0)
    sim.on_bar(1, 80.0)
    assert _fills(sim) == []
