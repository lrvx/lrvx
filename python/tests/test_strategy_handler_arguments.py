"""What a strategy handler gets as its arguments.

An object that nobody kept may be given to the handler again for the next event.
The strategy must not be able to tell: an object it kept in any way never
changes, and every handler reads the values of its own event.

Most cases compare what a handler reads with a run in which every argument is
kept, so that each event has objects of its own. LiveValuesTests compares with
values written down here.
"""

from __future__ import annotations

import _thread
import functools
import gc
import sys
import tempfile
import threading
import time
import types
import unittest
import weakref
from collections import deque
from collections.abc import Callable, Iterable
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
TIMEOUT = 20.0

TYPES = (lrvx.SymbolContext, lrvx.TradeData, lrvx.BarData, lrvx.OrderEventData)
FIELDS = {t: [n for n, v in vars(t).items() if isinstance(v, property)] for t in TYPES}
OPTIONAL = ("best_bid", "best_ask", "mid_price", "entry_price")

FED = ("on_trade", "on_book_update", "on_touch", "on_bar", "on_fill", "on_order_update")
KINDS = (*FED, "on_queue_position_change", "on_market_position_change")

Copy = tuple[dict, ...]


def read(arg, name: str):
    """The value of a field. The profit of a position no price was seen for yet
    is NaN, which is not equal to itself, so it reads as text here."""
    value = getattr(arg, name)
    return value if value == value else "NaN"


def copies(args: Iterable) -> Copy:
    return tuple({n: read(a, n) for n in FIELDS[type(a)]} for a in args)


def nothing(args: Iterable) -> None:
    pass


def overwrite(args: Iterable) -> None:
    for a in args:
        for n in FIELDS[type(a)]:
            old = getattr(a, n)
            if n in OPTIONAL:
                new = 7.25
            elif isinstance(old, bool):
                new = not old
            else:
                new = {int: 77, float: -3.5, str: "overwritten by the strategy"}[type(old)]
            setattr(a, n, new)


def clear(args: Iterable) -> None:
    for a in args:
        for n in FIELDS[type(a)]:
            setattr(a, n, None if n in OPTIONAL else type(getattr(a, n))())


def alive() -> list[int]:
    """One more for every living object of each of TYPES: an object refers to its class."""
    return [sys.getrefcount(t) for t in TYPES]


def place_orders(s: lrvx.Strategy) -> None:
    s.ids = [s.emit_limit_buy(1, 100.0, 1.0), s.emit_limit_buy(1, 99.0, 1.0)]


def handlers(handle: Callable, kinds: Iterable[str] = KINDS) -> dict[str, Callable]:
    """Methods that call handle(strategy, kind, *arguments)."""
    def method(kind: str) -> Callable:
        def handler(self, *args):
            return handle(self, kind, *args)
        return handler
    return {kind: method(kind) for kind in kinds}


def make_strategy(handle: Callable, kinds: Iterable[str] = KINDS) -> lrvx.Strategy:
    return type("S", (lrvx.Strategy,),
                {"on_start": place_orders, **handlers(handle, kinds)})([1])


def registry() -> lrvx.SymbolRegistry:
    r = lrvx.SymbolRegistry()
    r.add_symbol("test", "AAA", tick_size=0.01)
    return r


def new_live(*strategies: lrvx.Strategy, threaded: bool = False) -> lrvx.Runner:
    runner = lrvx.Runner(registry(), lambda signal: None, threaded=threaded)
    for s in strategies:
        runner.add_strategy(s)
    runner.start()
    return runner


def new_backtest(strategy: lrvx.Strategy) -> lrvx.BacktestRunner:
    bt = lrvx.BacktestRunner(registry(), 0.0, 10_000.0)
    bt.set_strategy(strategy)
    return bt


def write_tape(path: Path, shift: float) -> str:
    """The bid goes 100, 100, 100, 99, 98, with a sale at the bid after every book.

    Quantities and times depend on `shift`.
    """
    hook = lrvx.BinaryLogRecorderHook(str(path), exchange_name="test")
    hook.add_symbol(1, "AAA")
    recorder = lrvx.Runner(registry(), lambda signal: None)
    recorder.set_market_data_recorder(hook)
    recorder.start()
    for i, bid in enumerate((100.0, 100.0, 100.0, 99.0, 98.0)):
        t = T0 + i * SEC + int(shift)
        recorder.on_book_snapshot(1, [bid, bid - 1], [30.0 - i + shift, 40.0],
                                  [bid + 1, bid + 2], [30.0, 40.0], t)
        recorder.on_trade(1, bid, 1.0 + shift, False, t + SEC // 2)
    recorder.stop()
    hook.close()
    return str(path)


TAPES: list[str] = []


def setUpModule() -> None:
    tmp = tempfile.TemporaryDirectory()
    unittest.addModuleCleanup(tmp.cleanup)
    unittest.addModuleCleanup(TAPES.clear)
    TAPES.extend(write_tape(Path(tmp.name) / str(i), float(i)) for i in range(4))


def new_tape_backtest(s: lrvx.Strategy) -> lrvx.BacktestRunner:
    bt = new_backtest(s)
    # The stack comes with a queue model, which the two position kinds need.
    bt.set_venue_stack(lrvx.VenueStack.binance_um_futures(account_id=1, equity=10_000.0))
    return bt


def run_tape(s: lrvx.Strategy, tape: int = 0) -> None:
    new_tape_backtest(s).run_tape(TAPES[tape])


def run_bars(s: lrvx.Strategy) -> None:
    ts = T0 + np.arange(4, dtype=np.int64) * SEC
    px = np.array([100.0, 98.0, 99.0, 97.0])
    new_backtest(s).run_bars(ts, ts + SEC, px, px + 2, px - 2, px + 1, px * 3, symbol="AAA")


def run_walk_forward(s: lrvx.Strategy) -> None:
    """Two folds of two runs each, all with the same strategy."""
    ts = T0 + np.arange(4, dtype=np.int64) * SEC
    px = np.array([100.0, 98.0, 99.0, 97.0])
    wf = lrvx.WalkForwardRunner(registry(), 0.0, 10_000.0, mode="sliding",
                                train_size=2, test_size=1, step=1)
    wf.set_strategy_factory(lambda fold: s)
    wf.run_bars(ts, ts + SEC, px, px + 2, px - 2, px + 1, px * 3, "AAA")


def feed(runner: lrvx.Runner, s: lrvx.Strategy) -> None:
    """The events of LIVE_VALUES. A field set by one event is empty in a later one."""
    s.ids.append(s.emit_limit_sell(1, 105.0, 2.0))
    buy, rejected, sell = s.ids
    for name, *args in (
            ("on_book_snapshot", 1, [100.0], [1.0], [102.0], [1.0], T0 + 1),
            ("on_trade", 1, 101.5, 3.0, True, T0 + 2),
            ("on_order_event", buy, 1, "buy", "PARTIALLY_FILLED", "limit", 2.0, 100.0, T0 + 3,
             "", True),
            ("on_bar", 1, 10.0, 14.0, 9.0, 12.0, 6.0, 5.0, T0, T0 + 4, 1, 60, 2),
            ("on_order_event", rejected, 1, "buy", "REJECTED", "stop_limit", 0.0, 0.0, T0 + 5,
             "no money"),
            ("on_book_snapshot", 1, [], [], [103.0], [1.0], T0 + 6),
            ("on_order_event", sell, 1, "sell", "FILLED", "market", 2.0, 104.0, T0 + 7),
            ("on_book_snapshot", 1, [], [], [], [], T0 + 8),
            ("on_order_event", sell, 1, "sell", "ACCEPTED", "limit", 0.0, 0.0, T0 + 9),
            ("on_bar", 1, 20.0, 20.0, 20.0, 20.0),
            ("on_trade", 1, 99.5, 4.0, False, T0 + 10)):
        getattr(runner, name)(*args)
        runner.drain()


def run_live(s: lrvx.Strategy, threaded: bool = False) -> None:
    runner = new_live(s, threaded=threaded)
    runner.drain()
    feed(runner, s)
    runner.stop()


def run_threaded(s: lrvx.Strategy) -> None:
    run_live(s, threaded=True)


# Every way to bring events to a strategy, with the kinds it brings.
SOURCES = {run_tape: {*KINDS} - {"on_bar"}, run_bars: {"on_bar", "on_fill", "on_order_update"},
           run_walk_forward: {"on_bar", "on_fill", "on_order_update"},
           run_live: {*FED}, run_threaded: {*FED}}


def values_of(run: Callable[[lrvx.Strategy], None]) -> list[tuple[str, Copy]]:
    """What the handlers read in this run when every argument is kept."""
    kept: list = []
    seen: list[tuple[str, Copy]] = []

    def handle(s, kind, *args) -> None:
        kept.append(args)
        seen.append((kind, copies(args)))

    run(make_strategy(handle))
    return seen


class HandlerTest(unittest.TestCase):
    maxDiff = 4000

    def setUp(self) -> None:
        # The engine reports an exception of a handler here and goes on.
        self.log: list[str] = []
        lrvx.set_log_callback(lambda level, message: self.log.append(message))
        self.addCleanup(lambda: self.assertEqual(self.log, []))
        self.addCleanup(lrvx.set_log_callback, None)

    def assert_all_different(self, objects: Iterable) -> None:
        objects = list(objects)
        self.assertEqual(len({id(o) for o in objects}), len(objects))


# The fields of every event of feed() that are not empty. An order_id is
# the place in s.ids, counted from 1.
_BOOK = {"symbol_id": 1, "symbol": "AAA", "best_bid": 100.0, "best_ask": 102.0, "mid_price": 101.0,
         "last_update_ns": T0 + 1, "last_touch_ns": T0 + 1}
_TRADED = {**_BOOK, "last_trade_price": 101.5, "last_update_ns": T0 + 2}
_LONG = {**_TRADED, "position": 2.0, "entry_price": 100.0, "unrealized_pnl": 2.0}
_BAR = {**_LONG, "last_trade_price": 12.0, "last_update_ns": T0 + 4, "bars_in_position": 1}
_NO_BID = {"symbol_id": 1, "symbol": "AAA",
           "best_ask": 103.0, "last_update_ns": T0 + 6, "last_touch_ns": T0 + 6,
           "last_trade_price": 12.0, "position": 2.0, "entry_price": 100.0,
           "unrealized_pnl": -176.0, "bars_in_position": 1}
_FLAT = {"symbol_id": 1, "symbol": "AAA",
         "best_ask": 103.0, "last_update_ns": T0 + 6, "last_touch_ns": T0 + 6,
         "last_trade_price": 12.0}
_EMPTY = {"symbol_id": 1, "symbol": "AAA", "last_update_ns": T0 + 8, "last_touch_ns": T0 + 8,
          "last_trade_price": 12.0}
LIVE_VALUES = [
    ("on_book_update", _BOOK),
    ("on_touch", _BOOK),
    ("on_trade", _TRADED, {"symbol": 1, "symbol_name": "AAA",
                           "price": 101.5, "quantity": 3.0, "is_buy": True,
                           "side": "buy", "timestamp_ns": T0 + 2, "exchange_ts_ns": T0 + 2}),
    ("on_fill", _LONG, {"order_id": 1, "symbol_id": 1, "side": "buy", "order_type": "limit",
                        "status": "PARTIALLY_FILLED", "fill_qty": 2.0, "fill_price": 100.0,
                        "exchange_ts_ns": T0 + 3, "last_fill_at_ns": T0 + 3, "is_maker": True,
                        "fill_role": "maker"}),
    ("on_bar", _BAR, {"symbol": 1, "symbol_name": "AAA",
                      "bar_type": 1, "bar_type_param": 60, "open": 10.0,
                      "high": 14.0, "low": 9.0, "close": 12.0, "volume": 6.0, "buy_volume": 5.0,
                      "start_time_ns": T0, "end_time_ns": T0 + 4, "close_reason": 2}),
    ("on_order_update", _BAR, {"order_id": 2, "symbol_id": 1, "side": "buy",
                               "order_type": "stop_limit", "status": "REJECTED",
                               "exchange_ts_ns": T0 + 5, "reject_reason": "no money"}),
    ("on_book_update", _NO_BID),
    ("on_touch", _NO_BID),
    ("on_fill", _FLAT, {"order_id": 3, "symbol_id": 1, "side": "sell",
                        "order_type": "market", "status": "FILLED", "fill_qty": 2.0,
                        "fill_price": 104.0, "exchange_ts_ns": T0 + 7,
                        "last_fill_at_ns": T0 + 7, "fill_role": "taker"}),
    ("on_book_update", _EMPTY),
    ("on_touch", _EMPTY),
    ("on_order_update", _EMPTY, {"order_id": 3, "symbol_id": 1, "side": "sell",
                                 "order_type": "limit", "status": "ACCEPTED",
                                 "exchange_ts_ns": T0 + 9}),
    ("on_bar", {**_EMPTY, "last_trade_price": 20.0, "last_update_ns": 0},
     {"symbol": 1, "symbol_name": "AAA", "open": 20.0, "high": 20.0, "low": 20.0, "close": 20.0}),
    ("on_trade", {**_EMPTY, "last_trade_price": 99.5, "last_update_ns": T0 + 10},
     {"symbol": 1, "symbol_name": "AAA",
      "price": 99.5, "quantity": 4.0, "side": "sell", "timestamp_ns": T0 + 10,
      "exchange_ts_ns": T0 + 10}),
]


def not_empty(fields: dict) -> dict:
    return {n: v for n, v in fields.items()
            if (v is not None if n in OPTIONAL else v not in (0, ""))}


class LiveValuesTests(HandlerTest):
    def test_every_field_of_every_event(self) -> None:
        for run in (run_live, run_threaded):
            for change in (None, overwrite, clear):
                with self.subTest(run.__name__, change=change):
                    seen: list = []

                    def handle(s, kind, *args) -> None:
                        read = [not_empty(c) for c in copies(args)]
                        if len(read) > 1 and "order_id" in read[1]:
                            read[1]["order_id"] = 1 + s.ids.index(read[1]["order_id"])
                        seen.append((kind, *read))
                        if change:
                            change(args)

                    run(make_strategy(handle))
                    self.assertEqual(seen, [(kind, *(not_empty(f) for f in fields))
                                            for kind, *fields in LIVE_VALUES])

    def test_position_kinds(self) -> None:
        """What the second order hears when the bid goes from 100 to its price."""
        now = T0 + 3 * SEC
        ctx = {"symbol_id": 1, "symbol": "AAA",
               "best_bid": 100.0, "best_ask": 101.0, "mid_price": 100.5,
               "last_trade_price": 100.0, "last_update_ns": now - SEC // 2,
               "last_touch_ns": now - SEC}
        event = {"symbol_id": 1, "side": "buy", "order_type": "limit", "exchange_ts_ns": now}
        seen: list = []

        def handle(s, kind, ctx, event) -> None:
            if event.exchange_ts_ns == now and event.order_id == s.ids[1]:
                event.order_id = 0
                seen.append((kind, *(not_empty(c) for c in copies((ctx, event)))))

        run_tape(make_strategy(handle, KINDS[len(FED):]))
        self.assertEqual(seen, [
            ("on_queue_position_change", ctx,
             {**event, "status": "QUEUE_POSITION_UPDATED", "queue_ahead": 27.0,
              "queue_total": 27.0}),
            ("on_market_position_change", ctx,
             {**event, "status": "MARKET_POSITION_CHANGED", "market_position": "best"})])


def call_init(args: Iterable) -> None:
    for a in args:
        if not isinstance(a, lrvx.OrderEventData):  # it has no constructor
            a.__init__()


def refer_weakly_and_forget(args: Iterable) -> None:
    for a in args:
        weakref.ref(a)


def fail(args: Iterable) -> None:
    overwrite(args)
    raise ValueError("handler failed")


class NextEventTests(HandlerTest):
    """What a handler did with its arguments does not reach the next handler."""

    def test_values_after_each_treatment(self) -> None:
        for run, kinds in SOURCES.items():
            expected = values_of(run)
            self.assertEqual({kind for kind, _ in expected}, kinds)
            for treat in (nothing, overwrite, clear, call_init, refer_weakly_and_forget, fail):
                with self.subTest(run.__name__, treat=treat.__name__):
                    seen: list[tuple[str, Copy]] = []

                    def handle(s, kind, *args) -> None:
                        seen.append((kind, copies(args)))
                        treat(args)

                    run(make_strategy(handle))
                    self.assertEqual(seen, expected)
                    self.assertEqual(len(self.log), len(expected) if treat is fail else 0)
                    self.log.clear()

    def test_values_when_an_argument_is_kept_for_a_few_events(self) -> None:
        for run in SOURCES:
            expected = values_of(run)
            for events in (1, 2, 3):
                for part in PARTS:
                    with self.subTest(run.__name__, events=events, part=part):
                        seen: list[tuple[str, Copy]] = []
                        window: deque = deque(maxlen=events)

                        def handle(s, kind, *args) -> None:
                            seen.append((kind, copies(args)))
                            for objects, copy in window:
                                self.assertEqual(copies(objects), copy)
                            kept = args[PARTS[part]]
                            window.append((kept, copies(kept)))

                        run(make_strategy(handle))
                        self.assertEqual(seen, expected)

    def test_writing_to_a_kept_argument(self) -> None:
        for run in SOURCES:
            with self.subTest(run.__name__):
                expected = values_of(run)
                seen: list[tuple[str, Copy]] = []
                kept: list = []
                written: list[Copy] = []

                def handle(s, kind, *args) -> None:
                    seen.append((kind, copies(args)))
                    if kept:
                        overwrite(kept[-1])
                        written.append(copies(kept[-1]))
                    self.assertEqual(copies(args), seen[-1][1])
                    kept.append(args)

                run(make_strategy(handle))
                self.assertEqual(seen, expected)
                self.assertEqual([copies(k) for k in kept[:-1]], written)


# Which of the arguments the strategy keeps.
PARTS = {"all": slice(None), "context": slice(0, 1), "event": slice(1, None)}


# Each way keeps the objects and returns a function that gives them back.

def in_a_list(*objects) -> Callable:
    kept = list(objects)
    return lambda: kept


def in_a_dict(*objects) -> Callable:
    return dict(enumerate(objects)).values


def as_keys_of_a_dict(*objects) -> Callable:
    kept = dict.fromkeys(objects)
    return lambda: kept


def as_attributes(*objects) -> Callable:
    kept = types.SimpleNamespace(**{f"a{i}": o for i, o in enumerate(objects)})
    return lambda: vars(kept).values()


def in_a_closure(*objects) -> Callable:
    return lambda: objects


def as_default_arguments(*objects) -> Callable:
    def give_back(kept=objects):
        return kept
    return give_back


def in_a_partial(*objects) -> Callable:
    kept = functools.partial(print, *objects)
    return lambda: kept.args


def by_a_bound_method(*objects) -> Callable:
    kept = [getattr(o, "is_long", o.__init__) for o in objects]
    return lambda: [m.__self__ for m in kept]


def in_a_generator_not_started(*objects) -> Callable:
    def hold(*held):
        yield held
    kept = hold(*objects)
    return lambda: next(kept)


def in_a_suspended_generator(*objects) -> Callable:
    def hold(*held):
        yield
        yield held
    kept = hold(*objects)
    next(kept)
    return lambda: next(kept)


def in_a_suspended_coroutine(*objects) -> Callable:
    @types.coroutine
    def pause():
        yield

    async def hold(*held):
        await pause()
        return held

    kept = hold(*objects)
    kept.send(None)

    def give_back():
        try:
            kept.send(None)
        except StopIteration as stop:
            return stop.value
    return give_back


def in_a_frame(*objects) -> Callable:
    kept = sys._getframe()
    return lambda: kept.f_locals["objects"]


def in_a_traceback(*objects) -> Callable:
    try:
        raise ValueError
    except ValueError as e:
        kept = e.__traceback__
    return lambda: kept.tb_frame.f_locals["objects"]


def in_another_thread(*objects) -> Callable:
    asked = threading.Event()
    returned: list = []

    def hold(*held) -> None:
        asked.wait(TIMEOUT)
        returned.extend(held)

    thread = threading.Thread(target=hold, args=objects, daemon=True)
    thread.start()

    def give_back():
        asked.set()
        thread.join(TIMEOUT)
        return returned
    return give_back


def by_references_of_both_kinds(*objects) -> Callable:
    kept = [(o, weakref.ref(o)) for o in objects]
    return lambda: [ref() for _, ref in kept]


WAYS = (in_a_list, in_a_dict, as_keys_of_a_dict, as_attributes, in_a_closure,
        as_default_arguments, in_a_partial, by_a_bound_method, in_a_generator_not_started,
        in_a_suspended_generator, in_a_suspended_coroutine, in_a_frame, in_a_traceback,
        in_another_thread, by_references_of_both_kinds)


class KeptTests(HandlerTest):
    """An object the strategy kept stays what it was."""

    def test_every_way_to_keep(self) -> None:
        for run in SOURCES:
            expected = values_of(run)
            for keep in WAYS:
                for part, chosen in PARTS.items():
                    with self.subTest(run.__name__, keep=keep.__name__, part=part):
                        seen: list[tuple[str, Copy]] = []
                        kept: list[Callable] = []

                        def handle(s, kind, *args) -> None:
                            seen.append((kind, copies(args)))
                            kept.append(keep(*args[chosen]))

                        run(make_strategy(handle))
                        self.assertEqual(seen, expected)
                        objects = [list(give_back()) for give_back in kept]
                        self.assertEqual([copies(o) for o in objects],
                                         [copy[chosen] for _, copy in expected])
                        self.assert_all_different(o for event in objects for o in event)

    def test_bound_method_answers_for_its_own_event(self) -> None:
        for run in SOURCES:
            with self.subTest(run.__name__):
                expected: list = []
                kept: list = []

                def handle(s, kind, ctx, *event) -> None:
                    expected.append((ctx.is_long(), ctx.is_flat(), ctx.book_spread()))
                    kept.append((ctx.is_long, ctx.is_flat, ctx.book_spread))

                run(make_strategy(handle))
                self.assertGreater(len(set(expected)), 1)
                self.assertEqual([tuple(m() for m in methods) for methods in kept], expected)

    def test_weak_reference_does_not_keep(self) -> None:
        """The object is gone before the next event and its callback has run once."""
        makers = {
            "ref": lambda o, gone: weakref.ref(o, lambda _: gone()),
            "proxy": lambda o, gone: weakref.proxy(o, lambda _: gone()),
            "finalize": lambda o, gone: weakref.finalize(o, gone),
        }
        for run in SOURCES:
            expected = values_of(run)
            for name, make in makers.items():
                with self.subTest(run.__name__, reference=name):
                    seen: list[tuple[str, Copy]] = []
                    gone: list[int] = []
                    made: list = []

                    def handle(s, kind, *args) -> None:
                        self.assertEqual(sorted(gone), list(range(len(made))))
                        seen.append((kind, copies(args)))
                        for a in args:
                            made.append(make(a, functools.partial(gone.append, len(made))))

                    run(make_strategy(handle))
                    self.assertEqual(seen, expected)
                    self.assertEqual(sorted(gone), list(range(len(made))))

    def test_weak_reference_without_a_callback(self) -> None:
        for run in SOURCES:
            expected = values_of(run)
            with self.subTest(run.__name__):
                seen: list[tuple[str, Copy]] = []
                refs: list[weakref.ref] = []

                def handle(s, kind, *args) -> None:
                    self.assertEqual([r() for r in refs], [None] * len(refs))
                    seen.append((kind, copies(args)))
                    refs.extend(map(weakref.ref, args))

                run(make_strategy(handle))
                self.assertEqual(seen, expected)

    def test_weak_reference_to_a_kept_object(self) -> None:
        """It leads to the object until the strategy drops the object itself."""
        for run in SOURCES:
            with self.subTest(run.__name__):
                gone: list[int] = []
                refs: list = []
                kept: deque = deque(maxlen=2)

                def handle(s, kind, *args) -> None:
                    refs.append(weakref.ref(args[-1], lambda _, i=len(refs): gone.append(i)))
                    kept.append(args[-1])
                    self.assertEqual(gone, list(range(len(refs) - len(kept))))
                    self.assertEqual([r() for r in refs[-len(kept):]], list(kept))

                run(make_strategy(handle))
                self.assertEqual(len(gone), len(refs) - 2)
                kept.clear()
                self.assertEqual(sorted(gone), list(range(len(refs))))

    def test_two_strategies_of_one_runner(self) -> None:
        """One leaves its arguments in the other one, which overwrites its own."""
        for threaded in (False, True):
            for keeper in (0, 1):
                with self.subTest(threaded=threaded, keeper=keeper):
                    seen: list[list[Copy]] = [[], []]

                    def handle(s, kind, *args) -> None:
                        i = both.index(s)
                        seen[i].append(copies(args))
                        if i == keeper:
                            both[1 - i].kept.append(args)
                        else:
                            self.assertFalse(any(a is o for a in args for k in s.kept for o in k))
                            overwrite(args)

                    both = [make_strategy(handle), make_strategy(handle)]
                    both[1 - keeper].kept = []
                    runner = new_live(*both, threaded=threaded)
                    runner.drain()
                    for price in range(100, 105):
                        for kind in FED:
                            send(runner, kind, float(price))
                            runner.drain()
                    runner.stop()
                    # A book brings on_book_update and on_touch once, then repeats the touch.
                    self.assertEqual(len(seen[0]), 5 * 7)
                    self.assertEqual(seen[0], seen[1])
                    self.assertEqual([copies(k) for k in both[1 - keeper].kept], seen[keeper])

    def test_strategy_is_replaced(self) -> None:
        for threaded in (False, True):
            with self.subTest(threaded=threaded):
                kept: list[tuple] = []
                seen: list[Copy] = []
                numbers: dict[str, list[float]] = {kind: [] for kind in FED}

                def keep(s, kind, *args) -> None:
                    kept.append(args)
                    seen.append(copies(args))

                def change(s, kind, *args) -> None:
                    numbers[kind].append(PRICE[kind](copies(args)))
                    overwrite(args)

                first, second = make_strategy(keep), make_strategy(change)
                runner = new_live(first, threaded=threaded)
                runner.drain()
                feed(runner, first)
                runner.replace_strategy(0, second)
                for kind in FED:
                    send(runner, kind, 50.0)
                    send(runner, kind, 60.0)
                runner.drain()
                runner.stop()
                self.assertEqual(len(kept), len(LIVE_VALUES))
                self.assertEqual([copies(k) for k in kept], seen)
                # The two book kinds come with the same event.
                self.assertEqual(numbers, {
                    kind: [50.0, 60.0] * (2 if kind in ("on_book_update", "on_touch") else 1)
                    for kind in FED})

    def test_events_sent_while_a_strategy_is_replaced(self) -> None:
        seen: list[tuple] = []

        def handle(s, kind, *args) -> None:
            seen.append((s, kind))
            if not args:
                runner.on_trade(1, 100.0, 1.0, True, T0)

        old, new = (type("S", (lrvx.Strategy,), handlers(handle, (kind, "on_trade")))([1])
                    for kind in ("on_stop", "on_start"))
        runner = new_live(old)
        runner.replace_strategy(0, new)
        runner.stop()
        self.assertEqual(seen, [(old, "on_stop"), (old, "on_trade"),
                                (new, "on_start"), (new, "on_trade")])


# An event of each kind with one number in it, and where the handler reads the number.
EVENT: dict[str, Callable[[float], tuple]] = {
    "on_trade": lambda x: ("on_trade", 1, x, 1.0, True, T0),
    "on_book_update": lambda x: ("on_book_snapshot", 1, [x], [1.0], [x + 1], [1.0], T0),
    "on_touch": lambda x: ("on_book_snapshot", 1, [x], [1.0], [x + 1], [1.0], T0),
    "on_bar": lambda x: ("on_bar", 1, x, x, x, x, 1.0, 1.0, T0, T0 + SEC),
    "on_fill": lambda x: ("on_order_event", 1, 1, "buy", "PARTIALLY_FILLED", "limit", 1.0, x),
    "on_order_update": lambda x: ("on_order_event", 1, 1, "buy", "REJECTED", "limit", 0.0, 0.0,
                                  T0, str(x)),
}
PRICE: dict[str, Callable[[Copy], float]] = {
    "on_trade": lambda c: c[1]["price"],
    "on_book_update": lambda c: c[0]["best_bid"],
    "on_touch": lambda c: c[0]["best_bid"],
    "on_bar": lambda c: c[1]["close"],
    "on_fill": lambda c: c[1]["fill_price"],
    "on_order_update": lambda c: float(c[1]["reject_reason"]),
}


def send(runner: lrvx.Runner, kind: str, number: float) -> None:
    name, *args = EVENT[kind](number)
    getattr(runner, name)(*args)


class NestedTests(HandlerTest):
    """A handler that causes other events before it returns."""

    def nested_events(self, outer: str, inner: str, treat: Callable) -> list[tuple[str, Copy]]:
        """Pushes `outer`, whose handler pushes `inner`, and so on, four deep."""
        seen: list[tuple[str, Copy]] = []
        running: list[tuple] = []
        sent: list[float] = []

        def push(kind: str) -> None:
            sent.append(100.0 + len(sent))
            send(runner, kind, sent[-1])

        def handle(s, kind, *args) -> None:
            seen.append((kind, copies(args)))
            if kind not in ("on_book_update", "on_touch"):  # they read the book of now
                self.assertEqual(PRICE[kind](seen[-1][1]), sent[-1])
            self.assertFalse(any(a is o for a in args for r in running for o in r))
            treat(args)
            before = copies(args)
            running.append(args)
            if len(running) < 4:
                push(inner if kind == outer else outer)
                push(inner)
            else:
                deepest.append(kind)
            running.pop()
            self.assertEqual(copies(args), before)

        deepest: list[str] = []
        runner = new_live(make_strategy(handle, {outer, inner}))
        push(outer)
        push(outer)
        runner.stop()
        self.assertTrue(deepest)
        return seen

    def test_events_of_the_same_runner(self) -> None:
        for outer in FED:
            for inner in FED:
                kept: list = []
                expected = self.nested_events(outer, inner, kept.append)
                for treat in (nothing, overwrite):
                    with self.subTest(outer=outer, inner=inner, treat=treat.__name__):
                        self.assertEqual(self.nested_events(outer, inner, treat), expected)

    def test_handler_named_like_the_event_it_causes(self) -> None:
        """The event reaches another strategy. The handler itself is not entered again."""
        for kind in FED:
            for own_runner in (False, True):
                with self.subTest(kind, own_runner=own_runner):
                    seen: list[tuple[str, float]] = []

                    def handler(self_, *args) -> None:
                        before = copies(args)
                        number = PRICE[kind](before)
                        seen.append(("a" if self_ is a else "b", number))
                        if self_ is a:
                            name, *event = EVENT[kind](number + 0.5)
                            getattr(target, name)(*event)
                        self.assertEqual(copies(args), before)
                        overwrite(args)

                    handler.__code__ = handler.__code__.replace(co_name=kind)
                    a, b = (type("S", (lrvx.Strategy,), {kind: handler})([1]) for _ in "ab")
                    first, second = new_live(a), new_live(b)
                    target = first if own_runner else second
                    for number in (1.0, 2.0, 3.0):
                        send(first, kind, number)
                    first.stop()
                    second.stop()
                    self.assertEqual(seen, [
                        entry for number in (1.0, 2.0, 3.0)
                        for entry in (("a", number), ("b", number + 0.5))
                        if entry[0] == "a" or not own_runner])

    def test_a_run_started_by_a_handler_of_the_same_name(self) -> None:
        expected = values_of(run_tape)
        for kind in sorted(SOURCES[run_tape]):
            with self.subTest(kind):
                seen: list[tuple[str, Copy]] = []

                def handler(self_, *args) -> None:
                    if not seen:
                        inside.run_tape(TAPES[0])

                handler.__code__ = handler.__code__.replace(co_name=kind)
                inside = new_tape_backtest(make_strategy(
                    lambda s, kind, *args: seen.append((kind, copies(args)))))
                s = make_strategy(None, ())
                setattr(type(s), kind, handler)
                run_tape(s)
                self.assertEqual(seen, expected)

    def test_strategies_that_compare_equal(self) -> None:
        """The second one gets the event that the handler of the first one sends."""
        seen: list[tuple[str, float]] = []

        class Equal(lrvx.Strategy):
            __hash__ = None

            def __eq__(self, other) -> bool:
                return True

            def on_trade(self, ctx, trade) -> None:
                seen.append((self.name, trade.price))
                if self.name == "first":
                    runners["second"].on_trade(1, trade.price + 1, 1.0, True, T0)

        runners: dict[str, lrvx.Runner] = {}
        for name in ("first", "second"):
            s = Equal([1])
            s.name = name
            runners[name] = new_live(s)
        send(runners["first"], "on_trade", 1.0)
        for runner in runners.values():
            runner.stop()
        self.assertEqual(seen, [("first", 1.0), ("second", 2.0)])

    def test_handler_name_that_is_not_interned(self) -> None:
        """A code object that was unpickled has a string of its own as its name."""
        numbers: list[float] = []

        def handler(self_, ctx, trade) -> None:
            numbers.append(trade.price)
            if trade.price < 3.0:
                runner.on_trade(1, trade.price + 1, 1.0, True, T0)

        handler.__code__ = handler.__code__.replace(co_name="".join(("on_", "trade")))
        runner = new_live(type("S", (lrvx.Strategy,), {"on_trade": handler})([1]))
        send(runner, "on_trade", 1.0)
        runner.stop()
        self.assertEqual(numbers, [1.0])

    def test_a_run_inside_a_handler(self) -> None:
        for run, kinds in SOURCES.items():
            expected = values_of(run)
            for inside in SOURCES:
                expected_inside = values_of(inside)
                for same_strategy_class in (False, True):
                    with self.subTest(run.__name__, inside=inside.__name__,
                                      same_strategy_class=same_strategy_class):
                        seen: list[tuple[str, Copy]] = []
                        seen_inside: list[tuple[str, Copy]] = []
                        done: set[str] = set()

                        def handle(s, kind, *args) -> None:
                            if s is not outer:
                                seen_inside.append((kind, copies(args)))
                                overwrite(args)
                                return
                            before = copies(args)
                            seen.append((kind, before))
                            if kind not in done:
                                done.add(kind)
                                seen_inside.clear()
                                inside(type(s)([1]) if same_strategy_class
                                       else make_strategy(handle))
                                self.assertEqual(seen_inside, expected_inside)
                            self.assertEqual(copies(args), before)
                            overwrite(args)

                        outer = make_strategy(handle)
                        run(outer)
                        self.assertEqual(done, kinds)
                        self.assertEqual(seen, expected)

    def test_orders_filled_before_the_handler_returns(self) -> None:
        def session(treat: Callable) -> list[tuple]:
            seen: list[tuple] = []
            ids: list[int] = []

            def handle(s, kind, ctx, event) -> None:
                args = (ctx, event)
                number = event.price if kind == "on_trade" else event.status
                seen.append((kind, number, ctx.position, ctx.entry_price, ctx.last_trade_price))
                if kind != "on_trade":
                    ids.append(event.order_id)
                treat(args)
                before = copies(args)
                if seen[-1][:2] == ("on_trade", 101.0):
                    order = s.emit_market_buy(1, 2.0)
                    self.assertEqual(set(ids[:3]), {order})
                elif seen[-1][:3] == ("on_fill", "FILLED", 2.0):
                    s.emit_market_sell(1, 2.0)
                self.assertEqual(copies(args), before)

            bt = new_backtest(type("S", (lrvx.Strategy,), handlers(
                handle, ("on_trade", "on_fill", "on_order_update")))([1]))
            bt.begin_session()
            bt.session_book_snapshot(1, [(100.0, 9.0)], [(102.0, 9.0)], T0)
            for i, price in enumerate((100.5, 101.0, 101.5)):
                bt.session_trade(1, price, 1.0, True, T0 + i)
            bt.end_session()
            return seen

        kept: list = []
        expected = [
            ("on_trade", 100.5, 0.0, None, 100.5),
            ("on_trade", 101.0, 0.0, None, 101.0),
            ("on_order_update", "SUBMITTED", 0.0, None, 101.0),
            ("on_order_update", "ACCEPTED", 0.0, None, 101.0),
            ("on_fill", "FILLED", 2.0, 102.0, 101.0),
            ("on_order_update", "SUBMITTED", 2.0, 102.0, 101.0),
            ("on_order_update", "ACCEPTED", 2.0, 102.0, 101.0),
            ("on_fill", "FILLED", 0.0, None, 101.0),
            ("on_trade", 101.5, 0.0, None, 101.5),
        ]
        for treat in (kept.append, nothing, overwrite):
            with self.subTest(treat=treat.__name__):
                self.assertEqual(session(treat), expected)


class ExceptionTests(HandlerTest):
    def test_report_and_objects_of_the_traceback(self) -> None:
        for run in SOURCES:
            expected = values_of(run)
            for keep in (False, True):
                with self.subTest(run.__name__, keep=keep):
                    seen: list[tuple[str, Copy]] = []
                    kept: list[ValueError] = []

                    def handle(s, kind, *args) -> None:
                        seen.append((kind, copies(args)))
                        error = ValueError(f"event {len(seen)}")
                        if keep:
                            kept.append(error)
                        raise error

                    run(make_strategy(handle))
                    line = handle.__code__.co_firstlineno + 5
                    self.assertEqual(seen, expected)
                    self.assertEqual(
                        [m[:m.index(": handle\n")] for m in self.log],
                        [f"lrvx: Strategy.{kind} raised: ValueError: event {i}\n\n"
                         f"At:\n  {__file__}({line})"
                         for i, (kind, _) in enumerate(expected, 1)])
                    self.log.clear()
                    if keep:
                        objects = []
                        for error in kept:
                            tb = error.__traceback__
                            while tb.tb_next:
                                tb = tb.tb_next
                            objects.append(tb.tb_frame.f_locals["args"])
                        self.assertEqual([copies(o) for o in objects], [c for _, c in expected])
                        self.assert_all_different(o for event in objects for o in event)

    def test_wrong_number_of_parameters(self) -> None:
        def no_parameters() -> None:
            self.fail("called")

        def too_many(self_, ctx, event, more, and_more) -> None:
            self.fail("called")

        for run, kinds in SOURCES.items():
            expected = values_of(run)
            for bad in kinds:
                for handler in (no_parameters, too_many):
                    with self.subTest(run.__name__, bad=bad, handler=handler.__name__):
                        seen: list[tuple[str, Copy]] = []
                        s = make_strategy(lambda s, kind, *args: seen.append((kind, copies(args))))
                        setattr(type(s), bad, handler)
                        run(s)
                        self.assertEqual(seen, [e for e in expected if e[0] != bad])
                        start = f"lrvx: Strategy.{bad} raised: TypeError: "
                        self.assertEqual([m[:len(start)] for m in self.log],
                                         [start] * (len(expected) - len(seen)))
                        self.assertTrue(all(handler.__name__ in m for m in self.log))
                        self.log.clear()

    def test_property_that_raises(self) -> None:
        for run, kinds in SOURCES.items():
            expected = values_of(run)
            for bad in kinds:
                for error in (AttributeError, ValueError):
                    with self.subTest(run.__name__, bad=bad, error=error.__name__):
                        seen: list[tuple[str, Copy]] = []

                        def getter(self_):
                            raise error("no handler today")

                        s = make_strategy(lambda s, kind, *args: seen.append((kind, copies(args))))
                        setattr(type(s), bad, property(getter))
                        run(s)
                        self.assertEqual(seen, [e for e in expected if e[0] != bad])
                        self.assertTrue(any(bad in m and error.__name__ in m
                                            and "no handler today" in m for m in self.log))
                        self.log.clear()

    def test_property_that_raises_at_the_ends_of_a_run(self) -> None:
        def getter(self_):
            raise ValueError("no handler today")

        def events(run: Callable[[lrvx.Strategy], None], name: str, handler) -> list:
            seen: list[tuple[str, Copy]] = []
            s = make_strategy(lambda s, kind, *args: seen.append((kind, copies(args))))
            s.ids = [7, 8]
            setattr(type(s), name, handler)
            run(s)
            return seen

        for run in SOURCES:
            for bad in ("on_start", "on_stop"):
                with self.subTest(run.__name__, bad=bad):
                    expected = events(run, bad, lambda self_: None)
                    self.assertEqual(self.log, [])
                    self.assertEqual(events(run, bad, property(getter)), expected)
                    start = f"lrvx: Strategy.{bad} raised: ValueError: no handler today"
                    self.assertEqual({m[:len(start)] for m in self.log}, {start})
                    self.log.clear()

    def test_property_that_raises_for_an_event_of_a_handler_with_its_name(self) -> None:
        for kind in FED:
            with self.subTest(kind):
                numbers: list[float] = []

                def handler(self_, *args) -> None:
                    numbers.append(PRICE[kind](copies(args)))
                    name, *event = EVENT[kind](5.0)
                    getattr(second, name)(*event)

                def getter(self_):
                    raise ValueError("no handler today")

                handler.__code__ = handler.__code__.replace(co_name=kind)
                first, second = (new_live(type("S", (lrvx.Strategy,), {kind: attribute})([1]))
                                 for attribute in (handler, property(getter)))
                for number in (1.0, 2.0):
                    send(first, kind, number)
                first.stop()
                second.stop()
                self.assertEqual(numbers, [1.0, 2.0])
                self.assertTrue(any(kind in m and "ValueError: no handler today" in m
                                    for m in self.log))
                self.log.clear()


class CallableObject:
    def __init__(self, record: Callable) -> None:
        self.record = record

    def __call__(self, *args) -> None:
        self.record(*args)

    def method(self, *args) -> None:
        self.record(*args)


def with_defaults(record: Callable) -> Callable:
    def handler(self, ctx, event=None, more="default", *, option=5) -> None:
        assert (more, option) == ("default", 5)
        record(*(a for a in (ctx, event) if a is not None))
    return handler


def class_with_slots(record: Callable) -> type:
    class Handler:
        __slots__ = ("args",)

        def __init__(self, *args) -> None:
            self.args = args
            record(*args)
    return Handler


def returns_its_arguments(record: Callable) -> Callable:
    def handler(*args) -> tuple:
        record(*args)
        return args
    return handler


# What a class has as its handler.
OF_CLASS = {
    "staticmethod": staticmethod,
    "classmethod": lambda record: classmethod(lambda cls, *args: record(*args)),
    "partialmethod": lambda record: functools.partialmethod(
        lambda self, first, *args: record(*args), "first"),
    "callable object": CallableObject,
    "defaults": with_defaults,
}
# What is assigned to the strategy object.
OF_OBJECT = {
    "partial": lambda record: functools.partial(lambda first, *args: record(*args), "first"),
    "callable object": CallableObject,
    "method of another object": lambda record: CallableObject(record).method,
    "class with slots": class_with_slots,
    "returns its arguments": returns_its_arguments,
}


class CallableTests(HandlerTest):
    """Handlers that are not plain methods."""

    def test_arguments(self) -> None:
        cases = [(name, make, True) for name, make in OF_CLASS.items()]
        cases += [(name, make, False) for name, make in OF_OBJECT.items()]
        for run in SOURCES:
            expected = values_of(run)
            for name, make, of_class in cases:
                with self.subTest(run.__name__, handler=name, of_class=of_class):
                    seen: list[tuple[str, Copy]] = []

                    def record(kind, *args) -> None:
                        seen.append((kind, copies(args)))
                        overwrite(args)

                    s = make_strategy(record, ())
                    for kind in KINDS:
                        setattr(type(s) if of_class else s, kind,
                                make(functools.partial(record, kind)))
                    run(s)
                    self.assertEqual(seen, expected)

    def test_built_in_function_is_not_called(self) -> None:
        for run in SOURCES:
            expected = values_of(run)
            for events_before in (0, 1):
                with self.subTest(run.__name__, events_before=events_before):
                    seen: list[tuple[str, Copy]] = []
                    kept = {kind: deque() for kind in KINDS}

                    def handle(s, kind, *args) -> None:
                        seen.append((kind, copies(args)))
                        setattr(s, kind, kept[kind].append)

                    s = make_strategy(handle)
                    if not events_before:
                        for kind in KINDS:
                            setattr(s, kind, kept[kind].append)
                    run(s)
                    first = [next(e for e in expected if e[0] == kind)
                             for kind in dict.fromkeys(kind for kind, _ in expected)]
                    self.assertEqual(seen, first if events_before else [])
                    self.assertEqual([k for k in KINDS if kept[k]], [])

    def test_not_callable(self) -> None:
        for bad in ("on_start", *FED, "on_stop"):
            for value in (None, 5):
                with self.subTest(bad=bad, value=value):
                    runner = new_live(type("S", (lrvx.Strategy,), {bad: value})([1]))
                    for kind in FED:
                        send(runner, kind, 1.0)
                    runner.stop()
                    self.assertEqual({m.split(" raised: ")[0] for m in self.log},
                                     {f"lrvx: Strategy.{bad}"})
                    self.log.clear()

    def test_called_on_a_thread_without_python_code(self) -> None:
        frames: list = []
        called = threading.Event()

        def on_trade(self_, ctx, trade) -> None:
            frames.append(sys._getframe().f_back)
            called.set()

        s = type("S", (lrvx.Strategy,), {"on_trade": on_trade})([1])
        _thread.start_new_thread(lrvx.Strategy.on_trade,
                                 (s, lrvx.SymbolContext(), lrvx.TradeData()))
        self.assertTrue(called.wait(TIMEOUT))
        self.assertEqual(frames, [None])

    def test_strategy_class_with_slots(self) -> None:
        for run in SOURCES:
            with self.subTest(run.__name__):
                expected = values_of(run)

                def handle(s, kind, *args) -> None:
                    s.kept.append((kind, args))

                s = type("S", (lrvx.Strategy,), {
                    "__slots__": ("ids", "kept"), "on_start": place_orders,
                    **handlers(handle)})([1])
                s.kept = []
                run(s)
                self.assertEqual([(kind, copies(args)) for kind, args in s.kept], expected)

    def test_mock_keeps_every_argument(self) -> None:
        for run, kinds in SOURCES.items():
            with self.subTest(run.__name__):
                expected = values_of(run)
                s = make_strategy(None, ())
                for kind in KINDS:
                    setattr(s, kind, mock.Mock())
                run(s)
                for kind in kinds:
                    calls = [c.args for c in getattr(s, kind).call_args_list]
                    self.assertEqual([copies(args) for args in calls],
                                     [copy for k, copy in expected if k == kind])
                    self.assert_all_different(a for args in calls for a in args)

    def test_cache_keeps_every_argument(self) -> None:
        """An object used for a second event would be found in the cache."""
        for run in SOURCES:
            with self.subTest(run.__name__):
                expected = values_of(run)
                seen: list[tuple[str, Copy]] = []
                s = make_strategy(None, ())
                for kind in KINDS:
                    setattr(s, kind, functools.lru_cache(maxsize=None)(
                        lambda *args, kind=kind: seen.append((kind, copies(args)))))
                run(s)
                self.assertEqual(seen, expected)


class MemoryTests(HandlerTest):
    def setUp(self) -> None:
        super().setUp()
        gc.collect()

    def test_long_run(self) -> None:
        last: dict[str, tuple] = {}
        treatments = {
            "nothing": lambda kind, args: None,
            "keeps the last of each kind": lambda kind, args: last.update({kind: args}),
            "overwrites": lambda kind, args: overwrite(args),
            "refers weakly": lambda kind, args: refer_weakly_and_forget(args),
        }
        for threaded, events in ((False, 21_000), (True, 2_100)):
            for name, treat in treatments.items():
                with self.subTest(name, threaded=threaded):
                    before = alive()
                    most = list(before)

                    def handle(s, kind, *args) -> None:
                        most[:] = map(max, most, alive())
                        treat(kind, args)

                    def bring(count: int) -> tuple[list[int], int]:
                        for i in range(count // len(FED)):
                            for kind in FED:
                                send(runner, kind, 100.0 + i % 50)
                        runner.drain()
                        return alive(), sys.getallocatedblocks()

                    runner = new_live(make_strategy(handle), threaded=threaded)
                    objects, blocks = bring(events // 10)
                    objects_now, blocks_now = bring(events)
                    runner.stop()
                    self.assertEqual(objects_now, objects)
                    self.assertLess(blocks_now - blocks, events // 10)
                    # A context for each kind that keeps one, and the one of this event.
                    allowed = (7, 2, 2, 3) if name.startswith("keeps") else (1, 1, 1, 1)
                    more = [m - b for m, b in zip(most, before)]
                    self.assertTrue(all(m <= a for m, a in zip(more, allowed)), more)
                    del runner
                    last.clear()
                    self.assertEqual(alive(), before)

    def test_an_object_nobody_kept_is_used_again(self) -> None:
        for threaded in (False, True):
            with self.subTest(threaded=threaded):
                ids: set[int] = set()
                runner = new_live(make_strategy(lambda s, kind, *args: ids.update(map(id, args))),
                                  threaded=threaded)
                before = alive()
                for number in (1.0, 2.0, 3.0):
                    for kind in FED:
                        send(runner, kind, number)
                        runner.drain()
                self.assertEqual(len(ids), len(TYPES))
                self.assertEqual(alive(), [n + 1 for n in before])
                runner.stop()

    def test_everything_is_freed_with_the_runner(self) -> None:
        treatments = (nothing, overwrite, refer_weakly_and_forget, fail)
        for run in SOURCES:
            for treat in treatments:
                with self.subTest(run.__name__, treat=treat.__name__):
                    def one_run() -> weakref.ref:
                        s = make_strategy(lambda s, kind, *args: treat(args))
                        run(s)
                        return weakref.ref(s)

                    before = alive()
                    strategies = [one_run() for _ in range(5)]
                    self.log.clear()
                    self.assertEqual(alive(), before)
                    gc.collect()
                    self.assertEqual([s() for s in strategies], [None] * 5)

    def test_memory_of_many_runners(self) -> None:
        """The interpreter's own tables grow in steps, a block lost in every run grows always."""
        def blocks_after(runs: int) -> int:
            for _ in range(runs):
                run(strategy_class([1]))
            gc.collect()
            return sys.getallocatedblocks()

        # One class for all runs: the interpreter keeps a table of the classes made.
        strategy_class = type(make_strategy(lambda s, kind, *args: None))
        for run in SOURCES:
            with self.subTest(run.__name__):
                growth: list[int] = []
                blocks = blocks_after(50)
                while not growth or (growth[-1] >= 50 and len(growth) < 8):
                    before, blocks = blocks, blocks_after(100)
                    growth.append(blocks - before)
                self.assertLess(growth[-1], 50, growth)

    def test_kept_argument_outlives_the_runner_and_the_strategy(self) -> None:
        for run in SOURCES:
            for part, chosen in PARTS.items():
                with self.subTest(run.__name__, part=part):
                    before = alive()
                    kept: list[tuple] = []
                    seen: list[Copy] = []

                    def handle(s, kind, *args) -> None:
                        kept.append(args[chosen])
                        seen.append(copies(args[chosen]))

                    run(make_strategy(handle))
                    gc.collect()
                    self.assertEqual([copies(k) for k in kept], seen)
                    counts = [sum(type(o) is t for k in kept for o in k) for t in TYPES]
                    self.assertEqual(alive(), [b + n for b, n in zip(before, counts)])
                    kept.clear()
                    self.assertEqual(alive(), before)

    def test_nested_events(self) -> None:
        depth: list[int] = []

        def handle(s, kind, *args) -> None:
            if len(depth) < 3:
                depth.append(1)
                for inner in FED:
                    send(runner, inner, 100.0 + len(depth))
                depth.pop()

        before = alive()
        runner = new_live(make_strategy(handle))
        counts = []
        for i in range(5):
            for kind in FED:
                send(runner, kind, 50.0 + i)
            counts.append(alive())
        self.assertEqual(counts, [counts[0]] * 5)
        self.assertLessEqual(max(n - b for n, b in zip(counts[0], before)), 1)
        runner.stop()
        del runner
        self.assertEqual(alive(), before)


class ThreadTests(HandlerTest):
    def setUp(self) -> None:
        super().setUp()
        self.addCleanup(sys.setswitchinterval, sys.getswitchinterval())
        sys.setswitchinterval(1e-6)

    def in_threads(self, *work: Callable[[], None]) -> None:
        """Runs them all at the same time and raises what one of them raised."""
        errors: list[BaseException] = []

        def body(one: Callable[[], None]) -> None:
            try:
                one()
            except BaseException as e:
                errors.append(e)

        threads = [threading.Thread(target=body, args=(w,), daemon=True) for w in work]
        for t in threads:
            t.start()
        for t in threads:
            t.join(TIMEOUT)
        self.assertFalse(any(t.is_alive() for t in threads))
        if errors:
            raise errors[0]

    def test_backtests_at_the_same_time(self) -> None:
        expected = [values_of(functools.partial(run_tape, tape=i)) for i in range(len(TAPES))]
        self.assertEqual(len({str(e) for e in expected}), len(TAPES))
        for keep in (False, True):
            with self.subTest(keep=keep):
                together = threading.Barrier(len(TAPES))

                def work(i: int) -> None:
                    for attempt in range(10):
                        seen: list[tuple[str, Copy]] = []
                        kept: list[tuple] = []

                        def handle(s, kind, *args) -> None:
                            seen.append((kind, copies(args)))
                            if attempt == 0 and len(seen) in (1, 20):
                                together.wait(TIMEOUT)  # each is inside a handler now
                            elif len(seen) % 4 == 0:
                                time.sleep(0)
                            self.assertEqual(copies(args), seen[-1][1])
                            if keep:
                                kept.append(args)
                            else:
                                overwrite(args)

                        run_tape(make_strategy(handle), tape=i)
                        self.assertEqual(seen, expected[i])
                        if keep:
                            self.assertEqual([copies(k) for k in kept], [c for _, c in seen])

                self.in_threads(*(functools.partial(work, i) for i in range(len(TAPES))))

    def test_threaded_runners_fed_at_the_same_time(self) -> None:
        """The kinds come on threads of their own. The order within a kind stays."""
        rounds = 100
        for keep in (False, True):
            with self.subTest(keep=keep):
                numbers = {k: [[], []] for k in ("on_trade", "on_bar", "on_fill",
                                                 "on_order_update", "on_book_update")}
                kept: list[tuple[tuple, Copy]] = []
                both: list[lrvx.Strategy] = []
                together = threading.Barrier(2)

                def handle(s, kind, *args) -> None:
                    before = copies(args)
                    ctx = before[0]
                    if ctx["best_bid"] is not None:
                        self.assertEqual(ctx["best_ask"], ctx["best_bid"] + 1)
                        self.assertEqual(ctx["mid_price"], ctx["best_bid"] + 0.5)
                    if kind in numbers:
                        numbers[kind][both.index(s)].append(PRICE[kind](before))
                    if kind == "on_bar" and PRICE[kind](before) % 1000 in (0, 50):
                        together.wait(TIMEOUT)  # each is inside a handler now
                    else:
                        time.sleep(0)
                    self.assertEqual(copies(args), before)
                    if keep:
                        kept.append((args, before))
                    else:
                        overwrite(args)

                both += [make_strategy(handle), make_strategy(handle)]

                def work(i: int) -> None:
                    runner = new_live(both[i], threaded=True)
                    for n in range(rounds):
                        for kind in FED:
                            if kind != "on_touch":  # on_book_update brings it
                                send(runner, kind, 1000.0 * (i + 1) + n)
                    runner.drain()
                    runner.stop()

                self.in_threads(*(functools.partial(work, i) for i in range(2)))
                expected = [[1000.0 * (i + 1) + n for n in range(rounds)] for i in range(2)]
                self.assertEqual(numbers, {kind: expected for kind in numbers})
                for objects, copy in kept:
                    self.assertEqual(copies(objects), copy)


if __name__ == "__main__":
    unittest.main()
