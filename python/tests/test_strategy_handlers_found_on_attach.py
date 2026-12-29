"""A runner looks for a strategy's handlers once per attachment.

Each handler is looked for at the first event of its kind after the strategy is
attached. What an object, a class or a run did not have then says nothing about
the next attachment. A handler that was found is looked up again for every
event, so a strategy may replace or delete it at any time.

Every case makes its own strategy class: a memory kept per class must not be
able to carry from one case to another.
"""

from __future__ import annotations

import gc
import sys
import tempfile
import unittest
import weakref
from collections.abc import Callable
from pathlib import Path
from unittest import mock

import numpy as np

REPO_ROOT = Path(__file__).resolve().parents[2]
for cand in ("build/python", "build-py312/python"):
    p = REPO_ROOT / cand
    if p.is_dir():
        sys.path.insert(0, str(p))
        break

import lrvx  # noqa: E402

SEC = 1_000_000_000
T0 = 1_767_225_600 * SEC

# The arguments of each handler, without self.
ARGS = {"on_start": 0, "on_trade": 2, "on_book_update": 1, "on_touch": 1, "on_bar": 2,
        "on_fill": 2, "on_order_update": 2, "on_queue_position_change": 2,
        "on_market_position_change": 2, "on_stop": 0}

# The events of each kind in one HandlerTest.run_backtest of a strategy that sends
# the two orders of place_orders.
BACKTEST = {"on_start": 1, "on_trade": 5, "on_book_update": 5, "on_touch": 5, "on_bar": 5,
            "on_fill": 2, "on_order_update": 4, "on_queue_position_change": 6,
            "on_market_position_change": 5, "on_stop": 1}

# The kinds a live runner delivers. feed() brings one of each, start() and
# stop() the other two.
FED = ("on_trade", "on_book_update", "on_touch", "on_bar", "on_fill", "on_order_update")
LIVE = ("on_start", *FED, "on_stop")


def place_orders(s: lrvx.Strategy) -> None:
    s.emit_limit_buy(1, 100.0, 1.0)
    s.emit_limit_buy(1, 99.0, 1.0)


def class_without(kind: str) -> type:
    """A new class with a new parent. It gets the events of `kind` and has no handler for them."""
    parent = type("Parent", (lrvx.Strategy,), {})
    return type("S", (parent,), {} if kind == "on_start" else {"on_start": place_orders})


def method(seen: list) -> Callable:
    return lambda self, *event: seen.append(len(event))


def function(seen: list) -> Callable:
    return lambda *event: seen.append(len(event))


def assign_to_object(s: lrvx.Strategy, kind: str, seen: list) -> None:
    setattr(s, kind, function(seen))


def assign_to_class(s: lrvx.Strategy, kind: str, seen: list) -> None:
    setattr(type(s), kind, method(seen))


def assign_to_parent_class(s: lrvx.Strategy, kind: str, seen: list) -> None:
    setattr(type(s).__base__, kind, method(seen))


ASSIGN = (assign_to_object, assign_to_class, assign_to_parent_class)


def registry() -> lrvx.SymbolRegistry:
    r = lrvx.SymbolRegistry()
    r.add_symbol("test", "AAA", tick_size=0.01)
    return r


def new_backtest(strategy: lrvx.Strategy) -> lrvx.BacktestRunner:
    bt = lrvx.BacktestRunner(registry(), 0.0, 10_000.0)
    bt.set_strategy(strategy)
    return bt


class Live:
    """A started runner. A threaded one has delivered everything when feed returns."""

    def __init__(self, *strategies: lrvx.Strategy, threaded: bool = False) -> None:
        self.runner = lrvx.Runner(registry(), lambda signal: None, threaded=threaded)
        for s in strategies:
            self.runner.add_strategy(s)
        self.runner.start()
        self.fed = 0

    def feed(self, rounds: int = 1) -> None:
        """One event of every kind in FED each round."""
        for _ in range(rounds):
            self.fed += 1
            price = 100.0 + self.fed  # a touch that repeats the one before is no event
            self.runner.on_book_snapshot(1, [price], [1.0], [price + 1], [1.0], T0)
            self.runner.on_trade(1, price, 1.0, True, T0)
            self.runner.on_bar(1, price, price, price, price, 1.0, 1.0, T0, T0 + SEC)
            # No strategy issued order 1, so every strategy hears of it.
            self.runner.on_order_event(1, 1, "buy", "ACCEPTED")
            self.runner.on_order_event(1, 1, "buy", "PARTIALLY_FILLED", fill_qty=1.0,
                                       fill_price=price)
        self.runner.drain()

    def stop(self) -> None:
        self.runner.stop()


def run_live(*strategies: lrvx.Strategy, threaded: bool = False) -> None:
    """Brings live_events(kind) events of the kind."""
    live = Live(*strategies, threaded=threaded)
    live.feed(3)
    live.stop()


def live_events(kind: str, rounds: int = 3) -> int:
    return rounds if kind in FED else 1


def write_tape(path: Path) -> str:
    """The bid goes 100, 100, 100, 99, 98, with a sale of 1 at the bid after every book."""
    hook = lrvx.BinaryLogRecorderHook(str(path), exchange_name="test")
    hook.add_symbol(1, "AAA")
    recorder = lrvx.Runner(registry(), lambda signal: None)
    recorder.set_market_data_recorder(hook)
    recorder.start()
    for i, bid in enumerate((100.0, 100.0, 100.0, 99.0, 98.0)):
        t = T0 + i * SEC
        recorder.on_book_snapshot(1, [bid, bid - 1], [30.0 - i, 40.0],
                                  [bid + 1, bid + 2], [30.0, 40.0], t)
        recorder.on_trade(1, bid, 1.0, False, t + SEC // 2)
    recorder.stop()
    hook.close()
    return str(path)


class HandlerTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.root = Path(tmp.name)
        cls.tape = write_tape(cls.root / "tape")

    def setUp(self) -> None:
        # The engine reports an exception of a handler here and goes on.
        self.log: list[str] = []
        lrvx.set_log_callback(lambda level, message: self.log.append(message))
        self.addCleanup(lambda: self.assertEqual(self.log, []))
        self.addCleanup(lrvx.set_log_callback, None)

    def run_backtest(self, bt: lrvx.BacktestRunner, kind: str = "on_trade") -> None:
        """A run that brings BACKTEST[kind] events of the kind."""
        if kind == "on_bar":
            ts = T0 + np.arange(5, dtype=np.int64) * SEC
            px = np.full(5, 100.0)
            bt.run_bars(ts, ts + SEC, px, px, px, px, px, symbol="AAA")
        else:
            # The stack comes with a queue model, and a run uses its account up.
            bt.set_venue_stack(lrvx.VenueStack.binance_um_futures(account_id=1, equity=10_000.0))
            bt.run_tape(self.tape)

    def assert_all_seen(self, seen: list[int], kind: str, events: int | None = None) -> None:
        self.assertEqual(seen, [ARGS[kind]] * (BACKTEST[kind] if events is None else events))


class AttachmentTests(HandlerTest):
    def test_handler_the_class_has_from_the_start(self) -> None:
        for kind in BACKTEST:
            with self.subTest(kind):
                seen: list[int] = []
                cls = class_without(kind)
                setattr(cls, kind, method(seen))
                self.run_backtest(new_backtest(cls([1])), kind)
                self.assert_all_seen(seen, kind)

    def test_assigned_after_a_run_without_it_and_attached_to_a_new_runner(self) -> None:
        for kind in BACKTEST:
            for assign in ASSIGN:
                with self.subTest(kind, assign=assign.__name__):
                    seen: list[int] = []
                    s = class_without(kind)([1])
                    self.run_backtest(new_backtest(s), kind)
                    assign(s, kind, seen)
                    self.run_backtest(new_backtest(s), kind)
                    self.assert_all_seen(seen, kind)

    def test_assigned_after_a_run_without_it_and_attached_to_the_same_runner_again(self) -> None:
        for kind in BACKTEST:
            for assign in ASSIGN:
                with self.subTest(kind, assign=assign.__name__):
                    seen: list[int] = []
                    s = class_without(kind)([1])
                    bt = new_backtest(s)
                    self.run_backtest(bt, kind)
                    assign(s, kind, seen)
                    self.run_backtest(bt, kind)
                    self.assertEqual(seen, [])
                    bt.set_strategy(s)
                    self.run_backtest(bt, kind)
                    self.assert_all_seen(seen, kind)

    def test_assigned_between_the_attachment_and_the_first_event(self) -> None:
        for kind in BACKTEST:
            for assign in ASSIGN:
                with self.subTest(kind, assign=assign.__name__):
                    seen: list[int] = []
                    s = class_without(kind)([1])
                    bt = new_backtest(s)
                    assign(s, kind, seen)
                    self.run_backtest(bt, kind)
                    self.assert_all_seen(seen, kind)

    def test_assigned_by_on_start(self) -> None:
        for kind in BACKTEST:
            if kind == "on_start":
                continue
            for assign in ASSIGN:
                with self.subTest(kind, assign=assign.__name__):
                    seen: list[int] = []

                    def on_start(s) -> None:
                        assign(s, kind, seen)
                        place_orders(s)

                    cls = class_without(kind)
                    cls.on_start = on_start
                    self.run_backtest(new_backtest(cls([1])), kind)
                    self.assert_all_seen(seen, kind)

    def test_class_patched_after_a_run_without_the_handler(self) -> None:
        for kind in BACKTEST:
            with self.subTest(kind):
                cls = class_without(kind)
                self.run_backtest(new_backtest(cls([1])), kind)
                for _ in range(2):
                    with mock.patch.object(cls, kind) as patched:
                        self.run_backtest(new_backtest(cls([1])), kind)
                    self.assertEqual([len(c.args) for c in patched.call_args_list],
                                     [ARGS[kind]] * BACKTEST[kind])
                    self.run_backtest(new_backtest(cls([1])), kind)
                    self.assertEqual(patched.call_count, BACKTEST[kind])

    def test_deleted_and_assigned_again_before_a_new_attachment(self) -> None:
        for kind in BACKTEST:
            for run_without_it in (False, True):
                with self.subTest(kind, run_without_it=run_without_it):
                    first: list[int] = []
                    second: list[int] = []
                    s = class_without(kind)([1])
                    assign_to_object(s, kind, first)
                    self.run_backtest(new_backtest(s), kind)
                    delattr(s, kind)
                    if run_without_it:
                        self.run_backtest(new_backtest(s), kind)
                    assign_to_object(s, kind, second)
                    self.run_backtest(new_backtest(s), kind)
                    self.assert_all_seen(first, kind)
                    self.assert_all_seen(second, kind)

    def test_one_of_two_objects_of_a_class_has_the_handler(self) -> None:
        for kind in BACKTEST:
            for order in ((0, 1), (1, 0), (0, 1, 0, 1)):
                with self.subTest(kind, order=order):
                    seen: list[int] = []
                    cls = class_without(kind)
                    objects = [cls([1]), cls([1])]
                    assign_to_object(objects[0], kind, seen)
                    for i in order:
                        self.run_backtest(new_backtest(objects[i]), kind)
                    self.assert_all_seen(seen, kind, BACKTEST[kind] * order.count(0))

    def test_an_object_without_the_handler_runs_in_the_middle_of_one_with_it(self) -> None:
        for where in ("on_start", "on_book_update"):
            with self.subTest(where):
                seen: list[int] = []
                cls = class_without("on_trade")
                other = cls([1])

                def run_the_other(*event) -> None:
                    self.run_backtest(new_backtest(other))

                s = cls([1])
                assign_to_object(s, "on_trade", seen)
                setattr(s, where, run_the_other)
                self.run_backtest(new_backtest(s))
                self.assert_all_seen(seen, "on_trade")

    def test_session(self) -> None:
        for assign in ASSIGN:
            with self.subTest(assign.__name__):
                seen: list[int] = []
                s = class_without("on_trade")([1])

                def session() -> None:
                    bt = new_backtest(s)
                    bt.begin_session()
                    for i in range(3):
                        bt.session_trade(1, 100.0, 1.0, True, T0 + i)
                    bt.end_session()

                session()
                assign(s, "on_trade", seen)
                session()
                self.assert_all_seen(seen, "on_trade", 3)

    def test_strategy_without_handlers(self) -> None:
        for make in (lambda: lrvx.Strategy([1]),
                     lambda: type("S", (lrvx.Strategy,), {})([1]),
                     lambda: class_without("on_trade")([1])):
            s = make()
            bt = new_backtest(s)
            for kind in ("on_trade", "on_bar"):
                self.run_backtest(bt, kind)
            run_live(s)
            run_live(s, threaded=True)
            self.assertEqual(self.log, [])


class CurrentHandlerTests(HandlerTest):
    """The handler was there at the first event and changes while the run goes on."""

    # on_start and on_stop come once a run, so these cases run twice without
    # attaching the strategy again.
    def run_twice(self, s: lrvx.Strategy, kind: str) -> None:
        bt = new_backtest(s)
        for _ in range(2):
            self.run_backtest(bt, kind)

    def test_replaced_by_its_first_call(self) -> None:
        for kind in BACKTEST:
            for assign in ASSIGN:
                with self.subTest(kind, assign=assign.__name__):
                    before: list[int] = []
                    after: list[int] = []
                    s = class_without(kind)([1])

                    def first(self, *event) -> None:
                        before.append(len(event))
                        assign(s, kind, after)

                    setattr(type(s).__base__, kind, first)
                    self.run_twice(s, kind)
                    self.assert_all_seen(before, kind, 1)
                    self.assert_all_seen(after, kind, 2 * BACKTEST[kind] - 1)

    def test_deleted_by_its_first_call(self) -> None:
        for kind in BACKTEST:
            for owner in ("object", "class"):
                with self.subTest(kind, owner=owner):
                    seen: list[int] = []
                    s = class_without(kind)([1])
                    target = s if owner == "object" else type(s)

                    def handler(*event) -> None:
                        seen.append(len(event) - (owner == "class"))
                        delattr(target, kind)

                    setattr(target, kind, handler)
                    self.run_twice(s, kind)
                    self.assert_all_seen(seen, kind, 1)

    def test_deleted_from_the_object_leaves_the_one_of_the_class(self) -> None:
        for kind in BACKTEST:
            with self.subTest(kind):
                of_object: list[int] = []
                of_class: list[int] = []
                s = class_without(kind)([1])

                def handler(*event) -> None:
                    of_object.append(len(event))
                    delattr(s, kind)

                assign_to_class(s, kind, of_class)
                setattr(s, kind, handler)
                self.run_twice(s, kind)
                self.assert_all_seen(of_object, kind, 1)
                self.assert_all_seen(of_class, kind, 2 * BACKTEST[kind] - 1)

    def test_deleted_by_its_first_call_and_assigned_again(self) -> None:
        """It was there at the first event, so its absence later is not remembered."""
        for kind in FED:
            for threaded in (False, True):
                with self.subTest(kind, threaded=threaded):
                    seen: list[str] = []
                    s = class_without(kind)([1])

                    def first(*event) -> None:
                        seen.append("first")
                        delattr(s, kind)

                    setattr(s, kind, first)
                    live = Live(s, threaded=threaded)
                    live.feed(2)
                    setattr(s, kind, lambda *event: seen.append("second"))
                    live.feed(2)
                    live.stop()
                    self.assertEqual(seen, ["first", "second", "second"])

    def test_one_handler_changes_and_the_others_stay(self) -> None:
        for kind in FED:
            for threaded in (False, True):
                with self.subTest(kind, threaded=threaded):
                    seen: dict[str, list[int]] = {k: [] for k in FED}
                    s = class_without("on_start")([1])
                    for k in FED:
                        assign_to_object(s, k, seen[k])
                    live = Live(s, threaded=threaded)
                    live.feed()
                    delattr(s, kind)
                    live.feed()
                    assign_to_object(s, kind, seen[kind])
                    live.feed()
                    live.stop()
                    self.assertEqual(seen, {k: [ARGS[k]] * (2 if k == kind else 3) for k in FED})

    def test_getter_that_raises(self) -> None:
        """Whether that is reported is not checked here: the run and the other handlers go on."""
        for error in (AttributeError, ValueError):
            for kind in BACKTEST:
                with self.subTest(kind, error=error.__name__):
                    asked: list[int] = []

                    def getter(self):
                        asked.append(1)
                        raise error("no")

                    cls = class_without(kind)
                    setattr(cls, kind, property(getter))
                    other = "on_start" if kind == "on_stop" else "on_stop"
                    seen: list[int] = []
                    s = cls([1])
                    assign_to_object(s, other, seen)
                    self.run_backtest(new_backtest(s), kind)
                    self.assertGreaterEqual(len(asked), BACKTEST[kind])
                    self.assertEqual(seen, [0])
                    self.log.clear()


class SuperTests(HandlerTest):
    """A handler calls the one of lrvx.Strategy, which does nothing."""

    def check(self, kind: str, owner: str, run_without_it: bool) -> None:
        seen: list[int] = []
        returned: list = []
        cls = class_without(kind)
        s = cls([1])

        def handler(s, *event) -> None:
            seen.append(len(event))
            # Without the condition a recursion would go on to the stack limit.
            if len(seen) <= BACKTEST[kind]:
                returned.append(getattr(super(cls, s), kind)(*event))

        handler.__code__ = handler.__code__.replace(co_name=kind)
        if run_without_it:
            self.run_backtest(new_backtest(s), kind)
        if owner == "class":
            setattr(cls, kind, handler)
        else:
            setattr(s, kind, handler.__get__(s))
        self.run_backtest(new_backtest(s), kind)
        self.assert_all_seen(seen, kind)
        self.assertEqual(returned, [None] * BACKTEST[kind])

    def test_every_handler(self) -> None:
        for kind in BACKTEST:
            for owner in ("class", "object"):
                for run_without_it in (False, True):
                    with self.subTest(kind, owner=owner, run_without_it=run_without_it):
                        self.check(kind, owner, run_without_it)

    def test_through_a_parent_class(self) -> None:
        log: list[tuple[str, float]] = []

        class Parent(lrvx.Strategy):
            def on_trade(self, ctx, trade) -> None:
                log.append(("parent", trade.price))
                if len(log) <= 10:
                    super().on_trade(ctx, trade)

        class Child(Parent):
            def on_trade(self, ctx, trade) -> None:
                log.append(("child", trade.price))
                super().on_trade(ctx, trade)

        self.run_backtest(new_backtest(Child([1])))
        self.assertEqual(log, [(who, price) for price in (100.0, 100.0, 100.0, 99.0, 98.0)
                               for who in ("child", "parent")])

    def test_class_patched_after_a_run_without_the_handler(self) -> None:
        seen: list[float] = []
        cls = class_without("on_trade")

        def on_trade(s, ctx, trade) -> None:
            seen.append(trade.price)
            if len(seen) <= 5:
                super(cls, s).on_trade(ctx, trade)

        s = cls([1])
        self.run_backtest(new_backtest(s))
        with mock.patch.object(cls, "on_trade", on_trade):
            self.run_backtest(new_backtest(s))
        self.assertEqual(seen, [100.0, 100.0, 100.0, 99.0, 98.0])


class NestedTests(HandlerTest):
    """The handler of one strategy brings events to another one."""

    def test_backtest_inside_a_handler_of_the_same_name(self) -> None:
        for kind in BACKTEST:
            for assign in ASSIGN:
                with self.subTest(kind, assign=assign.__name__):
                    outer: list[int] = []
                    inner: list[int] = []
                    b = class_without(kind)([1])
                    self.run_backtest(new_backtest(b), kind)
                    assign(b, kind, inner)

                    def handler(s, *event) -> None:
                        outer.append(len(event))
                        self.run_backtest(new_backtest(b), kind)

                    cls = class_without(kind)
                    setattr(cls, kind, handler)
                    self.run_backtest(new_backtest(cls([1])), kind)
                    self.assert_all_seen(outer, kind)
                    self.assert_all_seen(inner, kind, BACKTEST[kind] ** 2)

    def test_trade_pushed_into_a_second_live_runner(self) -> None:
        for same_class in (False, True):
            with self.subTest(same_class=same_class):
                log: list[tuple[str, float]] = []
                a_class = class_without("on_trade")
                b_class = a_class if same_class else class_without("on_trade")
                a, b = a_class([1]), b_class([1])

                def on_trade(s, ctx, trade) -> None:
                    name = "a" if s is a else "b"
                    log.append((name, trade.price))
                    if s is a:
                        second.runner.on_trade(1, trade.price + 0.5, 1.0, True, T0)
                    if len(log) <= 12:
                        lrvx.Strategy.on_trade(s, ctx, trade)
                    log.append((name + " done", trade.price))

                run_live(b)
                a_class.on_trade = b_class.on_trade = on_trade
                first, second = Live(a), Live(b)
                first.feed(3)
                first.stop()
                second.stop()
                self.assertEqual(log, [
                    entry for price in (101.0, 102.0, 103.0)
                    for entry in (("a", price), ("b", price + 0.5),
                                  ("b done", price + 0.5), ("a done", price))])

    def test_function_without_parameters_named_like_the_handler(self) -> None:
        """Its first local variable is the other strategy, but that is no self."""
        for kind in ("on_start", "on_stop"):
            for with_local in (False, True):
                with self.subTest(kind, with_local=with_local):
                    seen: list[int] = []
                    inner = class_without(kind)([1])
                    assign_to_object(inner, kind, seen)
                    outer = class_without(kind)([1])
                    calls: list[int] = []
                    runner = new_backtest(inner)
                    if with_local:
                        def handler() -> None:
                            strategy = inner
                            calls.append(1)
                            runner.set_strategy(strategy)
                            runner.begin_session()
                            runner.end_session()
                    else:
                        def handler() -> None:
                            calls.append(1)
                            runner.begin_session()
                            runner.end_session()
                    handler.__code__ = handler.__code__.replace(co_name=kind)
                    setattr(outer, kind, handler)
                    bt = new_backtest(outer)
                    bt.begin_session()
                    bt.end_session()
                    self.assertEqual((calls, seen), ([1], [0]))


class LiveTests(HandlerTest):
    def test_assigned_after_a_run_without_it(self) -> None:
        for threaded in (False, True):
            for kind in LIVE:
                for assign in ASSIGN:
                    with self.subTest(kind, assign=assign.__name__, threaded=threaded):
                        seen: list[int] = []
                        s = class_without(kind)([1])
                        run_live(s, threaded=threaded)
                        assign(s, kind, seen)
                        run_live(s, threaded=threaded)
                        self.assert_all_seen(seen, kind, live_events(kind))

    def test_assigned_by_on_start(self) -> None:
        for threaded in (False, True):
            for kind in LIVE:
                if kind == "on_start":
                    continue
                with self.subTest(kind, threaded=threaded):
                    seen: list[int] = []
                    cls = class_without(kind)
                    cls.on_start = lambda s: assign_to_object(s, kind, seen)
                    run_live(cls([1]), threaded=threaded)
                    self.assert_all_seen(seen, kind, live_events(kind))

    def test_replacing_a_strategy_by_one_that_ran_without_the_handler(self) -> None:
        for threaded in (False, True):
            for kind in LIVE:
                for assign in ASSIGN:
                    with self.subTest(kind, assign=assign.__name__, threaded=threaded):
                        seen: list[int] = []
                        s = class_without(kind)([1])
                        run_live(s, threaded=threaded)
                        live = Live(class_without(kind)([1]), threaded=threaded)
                        live.feed()
                        assign(s, kind, seen)
                        live.runner.replace_strategy(0, s)
                        live.feed(2)
                        live.stop()
                        self.assert_all_seen(seen, kind, live_events(kind, 2))

    def test_replacing_a_strategy_by_itself(self) -> None:
        for threaded in (False, True):
            for kind in LIVE:
                with self.subTest(kind, threaded=threaded):
                    seen: list[int] = []
                    s = class_without(kind)([1])
                    live = Live(s, threaded=threaded)
                    live.feed()
                    assign_to_object(s, kind, seen)
                    live.feed()
                    self.assertEqual(seen, [])
                    live.runner.replace_strategy(0, s)
                    live.feed(2)
                    live.stop()
                    # The strategy that is replaced gets an on_stop too, its first.
                    events = 2 if kind == "on_stop" else live_events(kind, 2)
                    self.assert_all_seen(seen, kind, events)

    def test_one_of_two_strategies_of_a_class_on_one_runner_has_the_handler(self) -> None:
        for threaded in (False, True):
            for kind in LIVE:
                for with_it in (0, 1):
                    with self.subTest(kind, with_it=with_it, threaded=threaded):
                        seen: list[int] = []
                        cls = class_without(kind)
                        both = [cls([1]), cls([1])]
                        assign_to_object(both[with_it], kind, seen)
                        run_live(*both, threaded=threaded)
                        self.assert_all_seen(seen, kind, live_events(kind))

    def test_handler_changes_between_events(self) -> None:
        for threaded in (False, True):
            for kind in FED:
                with self.subTest(kind, threaded=threaded):
                    calls: list[str] = []
                    s = class_without(kind)([1])
                    setattr(type(s), kind, lambda self, *event: calls.append("class"))
                    live = Live(s, threaded=threaded)
                    live.feed()
                    setattr(s, kind, lambda *event: calls.append("object"))
                    live.feed(2)
                    delattr(s, kind)
                    live.feed()
                    with mock.patch.object(type(s), kind,
                                           lambda self, *event: calls.append("patch")):
                        live.feed(2)
                    live.feed()
                    delattr(type(s), kind)
                    live.feed(2)
                    setattr(s, kind, lambda *event: calls.append("again"))
                    live.feed()
                    live.stop()
                    self.assertEqual(calls, ["class", "object", "object", "class",
                                             "patch", "patch", "class", "again"])

    def test_the_new_strategy_has_no_handler_until_it_is_attached_again(self) -> None:
        """What was found in the strategy before says nothing about the new one."""
        for kind in FED:
            for threaded in (False, True):
                with self.subTest(kind, threaded=threaded):
                    before: list[int] = []
                    after: list[int] = []
                    first = class_without(kind)([1])
                    assign_to_object(first, kind, before)
                    second = class_without(kind)([1])
                    live = Live(first, threaded=threaded)
                    live.feed()
                    live.runner.replace_strategy(0, second)
                    live.feed()
                    assign_to_object(second, kind, after)
                    live.feed()
                    self.assertEqual(after, [])
                    live.runner.replace_strategy(0, second)
                    live.feed()
                    live.stop()
                    self.assertEqual((before, after), ([ARGS[kind]], [ARGS[kind]]))

    def test_replaced_while_its_handler_is_looked_up(self) -> None:
        for has_it in (True, False):
            with self.subTest(has_it=has_it):
                seen: list[int] = []
                second = class_without("on_trade")([1])
                if has_it:
                    assign_to_object(second, "on_trade", seen)

                class First(lrvx.Strategy):
                    @property
                    def on_trade(self):
                        if not replaced:
                            replaced.append(True)
                            live.runner.replace_strategy(0, second)
                        return super().on_trade

                replaced: list[bool] = []
                live = Live(First([1]))
                live.feed(2)
                if not has_it:
                    assign_to_object(second, "on_trade", seen)
                live.feed(2)
                live.stop()
                self.assertEqual(seen, [2] * 4 if has_it else [])


class WalkForwardTests(HandlerTest):
    BARS = 8

    def walk(self, kind: str, factory: Callable[[int], lrvx.Strategy]) -> None:
        """Two folds, each a run over 4 bars and a run over the 2 after them."""
        wf = lrvx.WalkForwardRunner(registry(), 0.0, 10_000.0, mode="sliding",
                                    train_size=4, test_size=2, step=2)
        wf.set_strategy_factory(factory)
        ts = T0 + np.arange(self.BARS, dtype=np.int64) * SEC
        px = np.full(self.BARS, 100.0)
        if kind == "on_bar":
            folds = wf.run_bars(ts, ts + SEC, px, px, px, px, px, "AAA")
        else:
            csv = self.root / "bars.csv"
            csv.write_text("timestamp,open,high,low,close,volume\n" + "".join(
                f"{t},100,100,100,100,1\n" for t in ts.tolist()))
            folds = wf.run_csv(str(csv), "AAA")
        self.assertEqual(len(folds), 2)

    def test_handler_assigned_after_the_first_runs(self) -> None:
        for kind in ("on_bar", "on_trade"):
            for same_object in (False, True):
                for assign in ASSIGN:
                    if assign is assign_to_object and not same_object:
                        continue
                    with self.subTest(kind, assign=assign.__name__, same_object=same_object):
                        seen: list[int] = []
                        made: list[lrvx.Strategy] = []
                        cls = class_without(kind)

                        def factory(fold: int) -> lrvx.Strategy:
                            made.append(made[0] if made and same_object else cls([1]))
                            if len(made) == 2:
                                assign(made[-1], kind, seen)
                            return made[-1]

                        self.walk(kind, factory)
                        self.assertEqual(len(made), 4)
                        self.assert_all_seen(seen, kind, 2 + 4 + 2)

    def test_only_some_of_the_strategies_have_the_handler(self) -> None:
        for kind in ("on_bar", "on_trade"):
            with self.subTest(kind):
                seen: list[tuple[int, int]] = []
                made: list[lrvx.Strategy] = []
                cls = class_without(kind)

                def factory(fold: int) -> lrvx.Strategy:
                    s = cls([1])
                    i = len(made)
                    if i % 2 == 1:
                        setattr(s, kind, lambda *event: seen.append((i, len(event))))
                    made.append(s)
                    return s

                self.walk(kind, factory)
                self.assertEqual(seen, [(1, 2)] * 2 + [(3, 2)] * 2)


class ReferenceTests(HandlerTest):
    def test_nothing_is_kept_after_a_run(self) -> None:
        for kind in BACKTEST:
            for owner in ("class", "object"):
                with self.subTest(kind, owner=owner):
                    result = object()
                    cls = class_without(kind)
                    seen: list[int] = []

                    def handler(s, *event) -> object:
                        seen.append(1)
                        getattr(super(cls, s), kind)(*event)
                        return result

                    handler.__code__ = handler.__code__.replace(co_name=kind)

                    def plain(*event) -> object:
                        seen.append(1)
                        return result

                    if owner == "class":
                        setattr(cls, kind, handler)
                    counted = (result, plain, handler, handler.__code__, plain.__code__,
                               HandlerTest.run_backtest.__code__)

                    def run() -> weakref.ref:
                        s = cls([1])
                        if owner == "object":
                            setattr(s, kind, plain)
                        before = sys.getrefcount(s)
                        bt = lrvx.BacktestRunner(registry(), 0.0, 10_000.0)
                        bt.set_strategy(s)
                        self.run_backtest(bt, kind)
                        del bt
                        gc.collect()
                        self.assertEqual(sys.getrefcount(s), before)
                        return weakref.ref(s)

                    run()  # the first call fills the caches of the interpreter
                    before = [sys.getrefcount(x) for x in counted]
                    alive = run()
                    gc.collect()
                    self.assertEqual([sys.getrefcount(x) for x in counted], before)
                    self.assertIsNone(alive())
                    self.assertEqual(len(seen), 2 * BACKTEST[kind])


if __name__ == "__main__":
    unittest.main()
