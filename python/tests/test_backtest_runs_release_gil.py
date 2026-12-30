"""BacktestRunner.run_* works without the GIL, and the run stays what it was.

One rule comes with it: during a run, orders from other threads are refused.
No test measures time. "Another thread ran during the run" is proved with a
switch interval of 1000 s: the interpreter then never takes the GIL from a
running thread, so another one gets it only if the engine lets it go. The tests
that can deadlock or crash run in a child process with a timeout.
"""

from __future__ import annotations

import os
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from collections.abc import Callable
from concurrent.futures import ThreadPoolExecutor
from contextlib import nullcontext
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

TIMEOUT = 60.0
SEC = 1_000_000_000
T0 = 1_767_225_600 * SEC
FILLER = 3  # a symbol no strategy listens to: engine work without callbacks


def write_tape(path: Path, prices, symbols=1) -> str:
    n = len(prices)
    ts = T0 + np.arange(n, dtype=np.int64) * SEC
    w = lrvx.DataWriter(str(path))
    w.write_trades(ts, ts, np.asarray(prices, np.float64), np.ones(n),
                   np.arange(1, n + 1, dtype=np.uint64),
                   np.full(n, symbols, np.uint32), np.ones(n, np.uint8))
    w.close()
    # run_tapes reads the symbols from here.
    (path / "metadata.json").write_text(
        '{"exchange": "test", "symbols": ['
        '{"symbol_id": 1, "name": "AAA"}, {"symbol_id": 2, "name": "BBB"}, '
        '{"symbol_id": 3, "name": "CCC"}]}')
    return str(path)


def make_runner(strategy: lrvx.Strategy | None = None, **settings) -> lrvx.BacktestRunner:
    registry = lrvx.SymbolRegistry()
    for name in ("AAA", "BBB", "CCC"):
        registry.add_symbol("test", name, tick_size=0.01)
    bt = lrvx.BacktestRunner(registry, 0.0, 10_000.0, **settings)
    if strategy is not None:
        bt.set_strategy(strategy)
    return bt


def run_methods(root: Path, prices) -> dict[str, Callable[[lrvx.BacktestRunner], dict]]:
    """Every run_* method over the same prices, one a second."""
    tape = write_tape(root / "tape", prices)
    px = np.asarray(prices, np.float64)
    ts = T0 + np.arange(len(px), dtype=np.int64) * SEC
    csv = root / "bars.csv"
    csv.write_text("timestamp,open,high,low,close,volume\n" + "".join(
        f"{t},{p},{p},{p},{p},1\n" for t, p in zip(ts.tolist(), px.tolist())))
    return {
        "run_tape": lambda bt: bt.run_tape(tape),
        "run_tapes": lambda bt: bt.run_tapes([tape]),
        "run_tape_bars": lambda bt: bt.run_tape_bars(
            tape, interval_seconds=2.0, symbol="AAA"),
        "run_tape_bars_on_ticks": lambda bt: bt.run_tape_bars_on_ticks(
            tape, interval_seconds=2.0, symbol="AAA"),
        "run_bars": lambda bt: bt.run_bars(ts, ts + SEC, px, px, px, px, px, symbol="AAA"),
        "run_csv": lambda bt: bt.run_csv(str(csv), "AAA"),
        "run_ohlcv": lambda bt: bt.run_ohlcv(ts, px, "AAA"),
    }


class Marked(lrvx.Strategy):
    """Shows other threads that its run is under way. No market data handler."""

    running = False

    def on_start(self) -> None:
        self.running = True

    def on_stop(self) -> None:
        self.running = False


def overlaps(strategy: Marked, run: Callable[[], dict], tape: str,
             runs: int | None = None) -> bool:
    """Whether another thread starts a run of its own in the middle of `run`.

    Tries until it does, or `runs` times.
    """
    seen, finished = threading.Event(), threading.Event()

    class Other(lrvx.Strategy):
        def on_start(self) -> None:
            if strategy.running:
                seen.set()

    def other() -> None:
        bt = make_runner(Other([1]))
        while not seen.is_set() and not finished.is_set():
            bt.run_tape(tape)
            time.sleep(0)

    thread = threading.Thread(target=other, daemon=True)
    interval = sys.getswitchinterval()
    sys.setswitchinterval(1000.0)
    try:
        thread.start()
        deadline = time.monotonic() + TIMEOUT
        while not seen.is_set() and runs != 0 and time.monotonic() < deadline:
            run()
            runs = None if runs is None else runs - 1
        finished.set()
        thread.join(TIMEOUT)
    finally:
        sys.setswitchinterval(interval)
    return seen.is_set()


def on_another_thread(call: Callable[[], object]) -> object:
    result: list = []
    thread = threading.Thread(target=lambda: result.append(call()), daemon=True)
    thread.start()
    thread.join(TIMEOUT / 2)
    return result[0]


def refusal(order: Callable[[], object]) -> str | None:
    """The code of the error, or None for an order that went through."""
    try:
        order()
    except lrvx.LrvxError as e:
        return e.code
    return None


def tables(bt: lrvx.BacktestRunner) -> list:
    return [bt.session_fills().tolist(),
            *({k: v.tolist() for k, v in t.items()}
              for t in (bt.equity_curve(), bt.trades(), bt.open_positions()))]


class TempDirTest(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)


class GilReleaseTests(TempDirTest):
    def setUp(self) -> None:
        super().setUp()
        self.small = write_tape(self.root / "small", [100.0] * 5)

    def test_every_run_method_overlaps_with_a_run_on_another_thread(self) -> None:
        for name, run in run_methods(self.root, [100.0] * 20_000).items():
            with self.subTest(name):
                s = Marked([1])
                bt = make_runner(s)
                self.assertTrue(overlaps(s, lambda: run(bt), self.small))

    def test_events_without_a_handler_do_not_make_the_run_keep_the_gil(self) -> None:
        # A run that enters Python for every trade takes the GIL back within a
        # few trades. This one still works without it after 20 000 of them.
        class FilledHalfway(Marked):
            def on_start(self) -> None:
                self.emit_limit_buy(1, 50.0, 1.0)

            def on_fill(self, ctx, event) -> None:
                self.running = True

        prices = [100.0] * 40_000
        prices[20_000] = 50.0
        tape = write_tape(self.root / "tape", prices)
        s = FilledHalfway([1])
        bt = make_runner(s)
        self.assertTrue(overlaps(s, lambda: bt.run_tape(tape), self.small))

    def test_venue_stack_and_latency_model_keep_the_gil(self) -> None:
        tape = write_tape(self.root / "tape", [100.0] * 20_000)
        stack = lrvx.VenueStack.binance_um_futures(account_id=42, equity=10_000.0)

        class Attaching(Marked):
            def on_start(self) -> None:
                bt.set_venue_stack(stack)
                super().on_start()

        def run() -> None:
            bt.set_venue_stack(attached)
            bt.run_tape(tape)

        latency = {"latency": lrvx.ConstantLatency(order_ns=1000)}
        for name, kind, attached, settings in (
                ("venue stack", Marked, stack, {}),
                ("venue stack attached in on_start", Attaching, None, {}),
                ("latency model", Marked, None, latency)):
            with self.subTest(name):
                s = kind([1])
                bt = make_runner(s, **settings)
                self.assertFalse(overlaps(s, run, self.small, runs=10))

        with self.subTest("venue stack detached again"):
            s = Attaching([1])
            bt, attached = make_runner(s), None
            run()
            s = Marked([1])
            bt.set_strategy(s)
            self.assertTrue(overlaps(s, run, self.small))


class Recorder(lrvx.Strategy):
    """Buys 2 on event 2, offers 1 at 103 from inside that fill, sells 1 on event 4."""

    def __init__(self, symbols: list[int]) -> None:
        super().__init__(symbols)
        self.log: list[tuple] = []
        self.events = 0

    def on_start(self) -> None:
        self.log.append(("start", self.position(1)))

    def on_trade(self, ctx, trade) -> None:
        self.on_event(ctx, trade.price)

    def on_bar(self, ctx, bar) -> None:
        self.on_event(ctx, bar.close)

    def on_event(self, ctx, price: float) -> None:
        self.events += 1
        self.log.append(("event", price, ctx.position))
        if self.events == 2:
            self.emit_market_buy(1, 2.0)
        if self.events == 4:
            self.emit_market_sell(1, 1.0)
            self.log.append(("sent", self.position(1)))

    def on_order_update(self, ctx, event) -> None:
        self.log.append((event.status, event.side, ctx.position))

    def on_fill(self, ctx, event) -> None:
        self.log.append(("fill", event.side, event.fill_qty, event.fill_price, self.position(1)))
        if event.side == "buy":
            self.emit_limit_sell(1, 103.0, 1.0)

    def on_stop(self) -> None:
        self.log.append(("stop", self.position(1)))


def attach_hooks(bt: lrvx.BacktestRunner, log: list[tuple]) -> None:
    def hook(base: type, method: str, name: str, result=None) -> object:
        def call(self, signal):
            log.append((name, signal.side))
            return result
        return type(name, (base,), {method: call})()

    bt.set_risk_manager(hook(lrvx.RiskManager, "allow", "risk", True))
    bt.set_kill_switch(hook(lrvx.KillSwitch, "check", "kill", True))
    bt.set_order_validator(hook(lrvx.OrderValidator, "validate", "validate", True))
    bt.set_pnl_tracker(hook(lrvx.PnLTracker, "on_signal", "pnl"))
    bt.add_execution_listener(hook(lrvx.ExecutionListener, "on_filled", "filled"))


HOOKS = {"risk", "kill", "validate", "pnl", "filled"}


def order_calls(side: str, held: float) -> list[tuple]:
    return [("kill", side), ("validate", side), ("risk", side),
            ("SUBMITTED", side, held), ("ACCEPTED", side, held)]


def fill_calls(side: str, qty: float, price: float, left: float) -> list[tuple]:
    return [("pnl", side), ("filled", side), ("fill", side, qty, price, left)]


PRICES = [100.0, 101.0, 102.0, 103.0, 104.0]
CALLS = [
    ("start", 0.0),
    ("event", 100.0, 0.0),
    ("event", 101.0, 0.0),
    *order_calls("buy", 0.0), *fill_calls("buy", 2.0, 101.0, 2.0),
    *order_calls("sell", 2.0),
    ("event", 102.0, 2.0),
    # The offer at 103 fills on the print, before the strategy sees it.
    *fill_calls("sell", 1.0, 103.0, 1.0),
    ("event", 103.0, 1.0),
    *order_calls("sell", 1.0), *fill_calls("sell", 1.0, 103.0, 0.0),
    ("sent", 0.0),
    ("event", 104.0, 0.0),
    ("stop", 0.0),
]


class SameRunTests(TempDirTest):
    def test_calls_and_results_on_one_thread_and_on_many(self) -> None:
        methods = run_methods(self.root, PRICES)

        def record(name: str) -> tuple:
            s = Recorder([1])
            bt = make_runner(s)
            attach_hooks(bt, s.log)
            stats = methods[name](bt)
            return (s.log, stats, tables(bt))

        alone = {name: record(name) for name in methods}
        self.assertEqual(alone["run_tape"][0], CALLS)
        # Bought 2 at 101, sold both at 103.
        self.assertEqual(alone["run_tape"][1]["net_pnl"], 4.0)
        self.assertEqual(alone["run_tapes"][:2], alone["run_tape"][:2])

        together: list[tuple[str, tuple]] = []

        def record_often(name: str) -> None:
            for _ in range(5):
                together.append((name, record(name)))

        threads = [threading.Thread(target=record_often, args=(name,), daemon=True)
                   for name in methods]
        self.addCleanup(sys.setswitchinterval, sys.getswitchinterval())
        sys.setswitchinterval(1e-6)
        for t in threads:
            t.start()
        for t in threads:
            t.join(TIMEOUT)
        self.assertEqual(len(together), 5 * len(methods))
        for name, result in together:
            self.assertEqual(result, alone[name], name)

    def test_which_handlers_count_as_defined(self) -> None:
        tape = write_tape(self.root / "tape", PRICES)

        def in_class(seen: list) -> lrvx.Strategy:
            return type("S", (lrvx.Strategy,), {"on_trade": lambda s, c, t: seen.append(t)})([1])

        def on_instance(seen: list) -> lrvx.Strategy:
            s = type("S", (lrvx.Strategy,), {})([1])
            s.on_trade = lambda ctx, trade: seen.append(trade)
            return s

        def in_on_start(seen: list) -> lrvx.Strategy:
            def on_start(s) -> None:
                s.on_trade = lambda ctx, trade: seen.append(trade)
            return type("S", (lrvx.Strategy,), {"on_start": on_start})([1])

        def deleted_by_its_second_call(seen: list) -> lrvx.Strategy:
            s = type("S", (lrvx.Strategy,), {})([1])

            def on_trade(ctx, trade) -> None:
                seen.append(trade)
                if len(seen) == 2:
                    del s.on_trade
            s.on_trade = on_trade
            return s

        def assigned_after_a_run_without_it(seen: list) -> lrvx.Strategy:
            s = type("S", (lrvx.Strategy,), {})([1])
            make_runner(s).run_tape(tape)
            s.on_trade = lambda ctx, trade: seen.append(trade)
            return s

        def none(seen: list) -> lrvx.Strategy:
            return type("S", (lrvx.Strategy,), {"on_trade": None})([1])

        for make, calls in ((in_class, 5), (on_instance, 5), (in_on_start, 5),
                            (deleted_by_its_second_call, 2),
                            (assigned_after_a_run_without_it, 5), (none, 0)):
            with self.subTest(make.__name__):
                seen: list = []
                make_runner(make(seen)).run_tape(tape)
                self.assertEqual(len(seen), calls)

    def test_a_handler_that_is_none_is_reported_for_every_event(self) -> None:
        log: list[str] = []
        self.addCleanup(lrvx.set_log_callback, None)
        lrvx.set_log_callback(lambda level, message: log.append(message))
        s = type("S", (lrvx.Strategy,), {"on_trade": None})([1])
        make_runner(s).run_tape(write_tape(self.root / "tape", PRICES))
        reports = [m for m in log if "Strategy.on_trade raised" in m]
        self.assertEqual(len(reports), len(PRICES), log)

    def test_a_strategy_with_one_handler_gets_every_event_of_that_kind(self) -> None:
        tape = write_tape(self.root / "tape",
                          [100.0, 99.0, 98.0, 97.0, 101.0, 102.0, 103.0, 100.0])

        def on_start(s) -> None:
            for i in (1, 2, 3):
                s.emit_limit_buy(1, 100.0 - i, 1.0)
                s.emit_limit_sell(1, 100.0 + i, 1.0)

        def run(names: list[str]) -> dict[str, int]:
            seen = dict.fromkeys(names, 0)

            def make(name: str) -> Callable:
                def handler(s, ctx, event) -> None:
                    seen[name] += 1
                return handler

            kind = type("S", (lrvx.Strategy,),
                        {"on_start": on_start, **{n: make(n) for n in names}})
            make_runner(kind([1])).run_tape(tape)
            return seen

        together = run(["on_trade", "on_fill", "on_order_update",
                        "on_queue_position_change", "on_market_position_change"])
        self.assertEqual((together["on_trade"], together["on_fill"]), (8, 6))
        for name, count in together.items():
            with self.subTest(name):
                self.assertEqual(run([name]), {name: count})

    def test_a_live_strategy_with_one_handler_gets_every_event_of_that_kind(self) -> None:
        for name in ("on_trade", "on_bar", "on_book_update", "on_touch"):
            with self.subTest(name):
                registry = lrvx.SymbolRegistry()
                registry.add_symbol("test", "AAA", tick_size=0.01)
                runner = lrvx.Runner(registry, on_signal=lambda _: None)
                seen: list = []
                runner.add_strategy(type("S", (lrvx.Strategy,), {
                    name: lambda s, *event: seen.append(event)})([1]))
                runner.start()
                for i in range(3):
                    price = 100.0 + i
                    runner.on_trade(1, price, 1.0, True, T0 + i)
                    runner.on_bar(1, price, price, price, price, 1.0, 1.0, T0, T0 + SEC)
                    runner.on_book_snapshot(1, [price], [1.0], [price + 1], [1.0], T0 + i)
                runner.stop()
                self.assertEqual(len(seen), 3)

    def test_order_sent_from_inside_an_order_update(self) -> None:
        log: list[str] = []

        class S(lrvx.Strategy):
            def on_trade(self, ctx, trade) -> None:
                if not log:
                    self.emit_market_buy(1, 1.0)

            def on_order_update(self, ctx, event) -> None:
                log.append(event.status)
                if len(log) == 1:
                    self.emit_market_buy(1, 1.0)

            def on_fill(self, ctx, event) -> None:
                log.append("fill")

        make_runner(S([1])).run_tape(write_tape(self.root / "tape", PRICES))
        # The events of the second order come while it is being sent.
        self.assertEqual(log, ["SUBMITTED",
                               "SUBMITTED", "ACCEPTED", "fill",
                               "ACCEPTED", "fill"])

    def test_replaced_live_strategy_brings_its_own_handlers(self) -> None:
        registry = lrvx.SymbolRegistry()
        registry.add_symbol("test", "AAA", tick_size=0.01)
        runner = lrvx.Runner(registry, on_signal=lambda _: None)
        log: list[tuple[int, str]] = []

        def make(index: int, handler: str) -> lrvx.Strategy:
            return type("S", (lrvx.Strategy,), {
                handler: lambda s, ctx, event: log.append((index, handler))})([1])

        handlers = ["on_trade", "on_bar", "on_trade"]
        runner.add_strategy(make(0, handlers[0]))
        runner.start()
        for i in range(len(handlers)):
            if i > 0:
                runner.replace_strategy(0, make(i, handlers[i]))
            for _ in range(2):
                runner.on_trade(1, 100.0, 1.0, True, T0)
                runner.on_bar(1, 100.0, 100.0, 100.0, 100.0, 1.0, 1.0, T0, T0 + SEC)
        runner.stop()
        self.assertEqual(log, [(i, h) for i, h in enumerate(handlers) for _ in range(2)])

    def test_replaced_live_strategy_brings_its_on_touch(self) -> None:
        registry = lrvx.SymbolRegistry()
        registry.add_symbol("test", "AAA", tick_size=0.01)
        runner = lrvx.Runner(registry, on_signal=lambda _: None)
        seen: list = []
        runner.add_strategy(lrvx.Strategy([1]))
        runner.start()
        runner.replace_strategy(0, type("S", (lrvx.Strategy,), {
            "on_touch": lambda s, ctx: seen.append(ctx)})([1]))
        for i in range(3):
            runner.on_book_snapshot(1, [100.0 + i], [1.0], [101.0 + i], [1.0], T0 + i)
        runner.stop()
        self.assertEqual(len(seen), 3)

    def test_a_run_started_from_a_callback(self) -> None:
        tape = write_tape(self.root / "tape", PRICES)

        class Outer(lrvx.Strategy):
            def on_start(self) -> None:
                log.append("start")

            def on_trade(self, ctx, trade) -> None:
                log.append(trade.price)
                if len(log) == 3:
                    inner()

            def on_stop(self) -> None:
                log.append("stop")

        whole = ["start", *PRICES, "stop"]
        for same_runner in (False, True):
            with self.subTest(same_runner=same_runner):
                log: list = []
                bt = make_runner(Outer([1]))
                recorder = Recorder([1])
                nested = make_runner(recorder)
                attach_hooks(nested, recorder.log)
                inner = (lambda: bt.run_tape(tape)) if same_runner else (
                    lambda: nested.run_tape(tape))
                bt.run_tape(tape)
                if same_runner:
                    self.assertEqual(log, whole[:3] + whole + whole[3:])
                else:
                    self.assertEqual(log, whole)
                    self.assertEqual(recorder.log, CALLS)

    def test_errors_leave_the_runner_and_the_thread_usable(self) -> None:
        good = run_methods(self.root, PRICES)["run_tape"]
        missing = str(self.root / "missing")
        ts = np.arange(3, dtype=np.int64)
        without_hooks = [c for c in CALLS if c[0] not in HOOKS]

        def fail(*_args) -> None:
            raise ValueError("from the test")

        def check_usable(bt: lrvx.BacktestRunner, s: Recorder) -> None:
            for on_thread in (False, True):
                s.log.clear()
                s.events = 0
                if on_thread:
                    t = threading.Thread(target=good, args=(bt,), daemon=True)
                    t.start()
                    t.join(TIMEOUT)
                else:
                    good(bt)
                self.assertEqual(s.log, without_hooks)

        for name, args, kwargs in (
                ("run_tape", (missing,), {}),
                ("run_tapes", ([missing],), {}),
                ("run_tape_bars", (missing,), {"interval_seconds": 1.0, "symbol": "AAA"}),
                ("run_tape_bars_on_ticks", (missing,),
                 {"interval_seconds": 1.0, "symbol": "AAA"}),
                ("run_csv", (missing, "AAA"), {}),
                ("run_bars", (ts, ts[:2], ts, ts, ts, ts, ts), {"symbol": "AAA"})):
            with self.subTest(name):
                s = Recorder([1])
                bt = make_runner(s)
                with self.assertRaises(Exception):
                    getattr(bt, name)(*args, **kwargs)
                check_usable(bt, s)

        # The engine logs these and goes on.
        for name, base, setter in (
                ("on_start", None, ""), ("on_trade", None, ""), ("on_stop", None, ""),
                ("allow", lrvx.RiskManager, "set_risk_manager"),
                ("on_signal", lrvx.PnLTracker, "set_pnl_tracker")):
            with self.subTest(name):
                s = Recorder([1])
                bt = make_runner(s)
                if base is None:
                    with mock.patch.object(s, name, fail):
                        good(bt)
                else:
                    getattr(bt, setter)(type("H", (base,), {name: fail})())
                    good(bt)
                    getattr(bt, setter)(None)
                check_usable(bt, s)


class OrdersFromAnotherThreadTests(TempDirTest):
    """Orders that cannot hang even if the rule breaks. The others are in CHILDREN."""

    def setUp(self) -> None:
        super().setUp()
        self.tape = write_tape(self.root / "tape", PRICES)

    def test_accepted_while_the_runner_is_idle(self) -> None:
        def send(s: lrvx.Strategy) -> object:
            return on_another_thread(lambda: s.emit_market_buy(1, 1.0))

        class Raising(lrvx.Strategy):
            def on_trade(self, ctx, trade) -> None:
                raise ValueError("from the test")

            def on_stop(self) -> None:
                raise ValueError("from the test")

        with self.subTest("before a run"):
            s = lrvx.Strategy([1])
            bt = make_runner(s)
            self.assertTrue(send(s))
        with self.subTest("after a run that raised"):
            with self.assertRaises(Exception):
                bt.run_tape(str(self.root / "missing"))
            self.assertTrue(send(s))
        for kind in (lrvx.Strategy, Raising):
            with self.subTest("after a run", kind=kind.__name__):
                s = kind([1])
                bt = make_runner(s)
                bt.run_tape(self.tape)
                self.assertTrue(send(s))
                self.assertEqual(s.position(1), 1.0)
        with self.subTest("beside a run of another runner"):
            idle = lrvx.Strategy([1])
            idle_runner = make_runner(idle)
            idle_runner.run_tape(self.tape)

            class Running(lrvx.Strategy):
                def on_trade(self, ctx, trade) -> None:
                    if trade.price == 102.0:
                        send(idle)

            make_runner(Running([1])).run_tape(self.tape)
            self.assertEqual(idle.position(1), 1.0)
        with self.subTest("in a session"):
            s = lrvx.Strategy([1])
            bt = make_runner(s)
            bt.begin_session(lambda _: None)
            bt.session_trade(1, 100.0, 1.0, True, T0)
            self.assertTrue(send(s))
            self.assertEqual(s.position(1), 1.0)
            bt.end_session()

    def test_accepted_wherever_the_run_calls_python(self) -> None:
        answers: dict = {}

        def send(place: str) -> None:
            if place not in answers:
                answers[place] = "sending"
                answers[place] = refusal(lambda: s.emit_market_buy(FILLER, 1.0))

        class S(lrvx.Strategy):
            def on_start(self) -> None:
                send("on_start")

            def on_trade(self, ctx, trade) -> None:
                send("on_trade")
                self.emit_market_buy(1, 1.0)

            def on_order_update(self, ctx, event) -> None:
                send("on_order_update")

            def on_fill(self, ctx, event) -> None:
                send("on_fill")

            def on_stop(self) -> None:
                send("on_stop")

        class Hooks(list):
            def append(self, entry: tuple) -> None:
                send(entry[0])

        s = S([1, FILLER])
        bt = make_runner(s)
        attach_hooks(bt, Hooks())
        bt.run_tape(self.tape)
        places = HOOKS | {"on_start", "on_trade", "on_order_update", "on_fill", "on_stop"}
        self.assertEqual(answers, dict.fromkeys(places))

    def test_a_nested_run_refuses_and_accepts_the_same_orders(self) -> None:
        class S(lrvx.Strategy):
            trades = 0
            inner = None

            def on_trade(self, ctx, trade) -> None:
                self.trades += 1
                if self.trades == 3 and self.inner:
                    self.inner()
                answers.append((
                    refusal(lambda: self.emit_market_buy(1, 1.0)),
                    on_another_thread(
                        lambda: refusal(lambda: self.emit_market_buy(FILLER, 1.0)))))

        for same_runner in (False, True):
            with self.subTest(same_runner=same_runner):
                answers: list = []
                s = S([1])
                bt = make_runner(s)
                nested = bt if same_runner else make_runner(S([1]))
                s.inner = lambda: nested.run_tape(self.tape)
                bt.run_tape(self.tape)
                self.assertEqual(answers, [(None, "E_RUN_004")] * 2 * len(PRICES))


# Each of the functions in CHILDREN runs in a child process.


def call_during_a_run(call: Callable[[lrvx.BacktestRunner, lrvx.Strategy], object],
                      handler_lock=None, risk_manager=None) -> tuple:
    """Makes `call` on another thread while the engine works; the runner, strategy and result.

    The strategy sees 200 trades, with engine work between them, and buys 1 on
    the first. handler_lock is taken in on_trade. The run's last callback waits
    for the call to return.
    """
    go, returned = threading.Lock(), threading.Event()
    go.acquire()
    result: list = []

    class S(lrvx.Strategy):
        trades = 0
        second_run: list[float] = []
        in_time = False

        def on_trade(self, ctx, trade) -> None:
            if trade.symbol == 2:
                self.second_run.append(trade.price)
                return
            with handler_lock or nullcontext():
                self.trades += 1
            if self.trades == 1:
                self.emit_market_buy(1, 1.0)
            if self.trades == 10:
                go.release()

        def on_stop(self) -> None:
            if threading.get_ident() != thread.ident:
                self.in_time = returned.wait(TIMEOUT / 2)

    def other() -> None:
        go.acquire()
        result.append(call(bt, s))
        returned.set()

    with tempfile.TemporaryDirectory() as tmp:
        symbols = np.full(400_000, FILLER, np.uint32)
        symbols[::2_000] = 1
        tape = write_tape(Path(tmp) / "tape", [100.0] * len(symbols), symbols)
        s = S([1, 2])
        bt = make_runner(s)
        bt.set_risk_manager(risk_manager)
        thread = threading.Thread(target=other, daemon=True)
        thread.start()
        sys.setswitchinterval(1000.0)
        s.stats = bt.run_tape(tape)
    thread.join(TIMEOUT / 2)
    assert s.trades == 200 and s.in_time and result
    return bt, s, result[0]


def reads() -> None:
    _, _, result = call_during_a_run(
        lambda bt, s: (s.position(1), s.last_price(), len(bt.session_fills())))
    assert result == (1.0, 100.0, 1), result


def hooks() -> None:
    class Refuse(lrvx.RiskManager):
        def allow(self, signal) -> bool:
            return False

    class Quiet(lrvx.PnLTracker):
        def on_signal(self, signal) -> None:
            pass

    def call(bt, s) -> None:
        for _ in range(20):
            bt.set_pnl_tracker(Quiet())
            bt.set_pnl_tracker(None)
        bt.set_risk_manager(Refuse())

    bt, s, _ = call_during_a_run(call)
    s.emit_market_buy(1, 1.0)
    assert len(bt.session_fills()) == 1


def each_hook_replaced_by_another() -> None:
    def swap(setter: str, base: type, method: str) -> None:
        calls: list = []

        def hook() -> object:
            def called(self, order) -> bool:
                calls.append(order)
                return True
            return type("H", (base,), {method: called})()

        def call(bt, s) -> None:
            original = s.on_trade

            def on_trade(ctx, trade) -> None:
                s.emit_market_buy(1, 1.0)
                original(ctx, trade)
            s.on_trade = on_trade
            for _ in range(20):
                getattr(bt, setter)(hook())
                time.sleep(0.0001)  # The next one meets the run in the engine again.

        call_during_a_run(call)
        assert calls, setter

    swap("set_risk_manager", lrvx.RiskManager, "allow")
    swap("set_kill_switch", lrvx.KillSwitch, "check")
    swap("set_order_validator", lrvx.OrderValidator, "validate")
    swap("set_pnl_tracker", lrvx.PnLTracker, "on_signal")
    swap("set_executor", lrvx.Executor, "submit")


def each_read_waits_for_the_next_callback() -> None:
    for name, read in {
            "position": lambda bt, s: s.position(1),
            "last_price": lambda bt, s: s.last_price(),
            "ctx": lambda bt, s: s.ctx(1),
            "session_fills": lambda bt, s: bt.session_fills(),
            "set_symbol_slippage": lambda bt, s: bt.set_symbol_slippage(1, "none")}.items():
        def trades_around(bt, s) -> tuple[int, int]:
            before = s.trades
            read(bt, s)
            return before, s.trades

        _, _, (before, after) = call_during_a_run(trades_around)
        assert after > before, (name, before, after)


def read_that_waits_for_the_end() -> None:
    """A run without handlers lets the read in at its end, before it returns."""
    gate, result = threading.Lock(), []

    def read() -> None:
        gate.acquire()
        result.append(s.position(1))

    with tempfile.TemporaryDirectory() as tmp:
        tape = write_tape(Path(tmp) / "tape", [100.0] * 400_000)
        s = type("S", (lrvx.Strategy,), {})([1])
        bt = make_runner(s)
        bt.run_tape(tape)  # finds the handlers missing
        gate.acquire()
        thread = threading.Thread(target=read, daemon=True)
        thread.start()
        sys.setswitchinterval(1000.0)
        gate.release()
        bt.run_tape(tape)
        served = list(result)
    thread.join(TIMEOUT / 2)
    assert served == [0.0], served


def reads_that_a_callback_waits_for() -> None:
    answers: list = []

    class Asking(list):
        def append(self, entry: tuple) -> None:
            answers.append((entry[0], on_another_thread(lambda: s.position(1))))

    s = Recorder([1])
    s.log = Asking()
    bt = make_runner(s)
    attach_hooks(bt, s.log)
    with tempfile.TemporaryDirectory() as tmp:
        bt.run_tape(write_tape(Path(tmp) / "tape", PRICES))
    assert [place for place, _ in answers] == [c[0] for c in CALLS], answers


def read_after_a_nested_run_of_another_runner() -> None:
    class S(lrvx.Strategy):
        def on_trade(self, ctx, trade) -> None:
            if trade.price == 101.0:
                make_runner(Recorder([1])).run_tape(tape)
            if trade.price == 103.0:
                self.answer = on_another_thread(lambda: self.position(1))

    with tempfile.TemporaryDirectory() as tmp:
        tape = write_tape(Path(tmp) / "tape", PRICES)
        s = S([1])
        make_runner(s).run_tape(tape)
    assert s.answer == 0.0


def errors_with_a_log_callback_that_raises() -> None:
    def broken(level, message) -> None:
        raise ValueError("the log")

    class S(lrvx.Strategy):
        def on_trade(self, ctx, trade) -> None:
            if trade.price == 100.0:
                self.emit_limit_buy(1, 99.0, 1.0)
            raise ValueError("the handler")

    class Raising(lrvx.PnLTracker):
        def on_signal(self, signal) -> None:
            raise ValueError("the tracker")

    lrvx.set_log_callback(broken)
    with tempfile.TemporaryDirectory() as tmp:
        bt = make_runner(S([1]))
        bt.set_pnl_tracker(Raising())
        bt.run_tape(write_tape(Path(tmp) / "tape", [100.0, 101.0, 99.0, 101.0]))
    assert len(bt.session_fills()) == 1


def log_callback_replaced_beside_runs(replace: Callable[[], object]) -> None:
    """Another thread runs a tape with a segment that cannot be read, and each run logs it."""
    lines: list[str] = []

    def log(level, message) -> None:
        lines.append(message)

    def runs() -> None:
        for _ in range(100):
            make_runner(lrvx.Strategy([1])).run_tape(tape)

    with tempfile.TemporaryDirectory() as tmp:
        tape = write_tape(Path(tmp) / "tape", [100.0] * 20_000, FILLER)
        (Path(tape) / "zz_unreadable.lrvx").write_bytes(b"x" * 10)
        lrvx.set_log_callback(log)
        thread = threading.Thread(target=runs, daemon=True)
        thread.start()
        while thread.is_alive():
            replace()
            lrvx.set_log_callback(log)
            time.sleep(0)
        lines.clear()
        make_runner(lrvx.Strategy([1])).run_tape(tape)
    assert len(lines) == 1, lines


def log_callback_set_beside_runs() -> None:
    log_callback_replaced_beside_runs(lambda: None)


def log_callback_removed_beside_runs() -> None:
    log_callback_replaced_beside_runs(lambda: lrvx.set_log_callback(None))


def refused_during_engine_work(symbol: int, risk_manager=None) -> None:
    def run(call: Callable) -> tuple:
        bt, s, result = call_during_a_run(call, risk_manager=risk_manager)
        return result, [s.stats, s.position(1), s.position(FILLER), tables(bt)]

    def send(bt, s) -> tuple:
        before = s.trades
        codes = {refusal(lambda: s.emit_market_buy(symbol, 1.0)) for _ in range(20)}
        return codes, s.trades - before

    # No handler ran meanwhile, so the orders did not wait for one.
    refused, outcome = run(send)
    assert refused == ({"E_RUN_004"}, 0), refused
    _, undisturbed = run(lambda bt, s: None)
    assert outcome == undisturbed, (outcome, undisturbed)


def orders_for_another_symbol() -> None:
    refused_during_engine_work(FILLER)


def orders_for_the_symbol_of_the_handler() -> None:
    refused_during_engine_work(1)


def lock_shared_with_a_hook() -> None:
    lock = threading.RLock()

    class Locked(lrvx.RiskManager):
        def allow(self, signal) -> bool:
            with lock:
                return True

    with lock:
        refused_during_engine_work(FILLER, Locked())


def every_order_method(resting: int) -> dict[str, tuple]:
    """Arguments for each method that sends, changes or cancels an order for FILLER."""
    calls = {
        "emit_limit_buy_tif": (FILLER, 90.0, 1.0, "ioc"),
        "emit_limit_sell_tif": (FILLER, 110.0, 1.0, "ioc"),
        "emit_provide_liquidity": (FILLER, 90.0, 110.0, 1.0),
        "emit_withdraw_liquidity": (FILLER, 1.0),
        "emit_cancel": (resting,),
        "cancel_order": (resting,),
        "emit_cancel_all": (FILLER,),
        "cancel_all_orders": ("CCC",),
        "emit_modify": (resting, 91.0, 2.0),
        "modify_order": (resting, 91.0, 2.0),
    }
    for name, args in {
            "market_buy": (1.0,),
            "market_sell": (1.0,),
            "limit_buy": (90.0, 1.0),
            "limit_sell": (110.0, 1.0),
            "stop_market": ("sell", 90.0, 1.0),
            "stop_limit": ("sell", 90.0, 89.0, 1.0),
            "take_profit_market": ("sell", 110.0, 1.0),
            "take_profit_limit": ("sell", 110.0, 109.0, 1.0),
            "trailing_stop": ("sell", 1.0, 1.0),
            "trailing_stop_percent": ("sell", 100, 1.0),
            "close_position": ()}.items():
        calls[f"emit_{name}"] = (FILLER, *args)
        calls[name] = (*args, "CCC")
    missing = {n for n in dir(lrvx.Strategy) if n.startswith("emit_")} - set(calls)
    assert not missing, missing
    return calls


def refused_beside_a_handler(make_stack=lambda: None, **settings) -> None:
    class S(lrvx.Strategy):
        def __init__(self, beside: Callable) -> None:
            super().__init__([1, FILLER])
            self.beside = beside
            self.ids: list[int] = []
            self.log: list[tuple] = []

        def on_trade(self, ctx, trade) -> None:
            if trade.price == 100.0:
                self.ids.append(self.emit_limit_buy(FILLER, 90.0, 1.0))
            if trade.price == 101.0:
                self.ids.append(self.emit_market_buy(1, 1.0))
            if trade.price == 102.0:
                self.answers = on_another_thread(lambda: self.beside(self))
            if trade.price == 103.0:
                self.ids.append(self.emit_market_sell(1, 1.0))

        def on_order_update(self, ctx, event) -> None:
            self.log.append((event.status, event.order_id, ctx.position))

    def run(beside: Callable) -> tuple:
        s = S(beside)
        bt = make_runner(s, **settings)
        bt.set_venue_stack(make_stack())
        stats = bt.run_tape(tape)
        assert [i - s.ids[0] for i in s.ids] == [0, 1, 2], s.ids
        assert s.position(1) == 0.0
        return s.answers, [s.ids, s.log, s.position(FILLER), stats, tables(bt)]

    def send(s) -> dict:
        return {name: refusal(lambda: getattr(s, name)(*args))
                for name, args in every_order_method(s.ids[0]).items()}

    with tempfile.TemporaryDirectory() as tmp:
        tape = write_tape(Path(tmp) / "tape", PRICES)
        answers, outcome = run(send)
        assert answers == dict.fromkeys(answers, "E_RUN_004"), answers
        _, undisturbed = run(lambda s: None)
        assert outcome == undisturbed, (outcome, undisturbed)


def every_method_beside_a_handler() -> None:
    refused_beside_a_handler()


def every_method_with_a_venue_stack() -> None:
    refused_beside_a_handler(lambda: lrvx.VenueStack.binance_um_futures(
        account_id=42, equity=10_000.0))


def every_method_with_a_latency_model() -> None:
    refused_beside_a_handler(latency=lrvx.ConstantLatency(order_ns=1000))


class Steps(lrvx.Strategy):
    """Calls steps[symbol, price] on that trade. `answers` has the refusals of its orders."""

    def __init__(self, steps: dict[tuple, Callable]) -> None:
        super().__init__([1, 2])
        self.steps = steps
        self.answers: dict = {}
        # Started here, so that it cannot get the id of a thread that has made a run.
        self.third_thread = ThreadPoolExecutor(1)
        self.third_thread.submit(int).result()

    def on_trade(self, ctx, trade) -> None:
        self.steps.get((trade.symbol, trade.price), lambda: None)()

    def send(self, name: str, symbol: int = FILLER) -> None:
        self.answers[name] = refusal(lambda: self.emit_market_buy(symbol, 1.0))

    def send_from_a_third_thread(self, name: str) -> None:
        self.third_thread.submit(self.send, name).result(TIMEOUT / 2)

    def check(self, accepted: set[str], refused: set[str]) -> None:
        self.send("idle")
        self.send_from_a_third_thread("idle, third thread")
        accepted = accepted | {"idle", "idle, third thread"}
        assert self.answers == {**dict.fromkeys(accepted),
                                **dict.fromkeys(refused, "E_RUN_004")}, self.answers


def orders_around_a_second_run() -> None:
    """A handler waits for a run of its runner on another thread."""

    def second_run() -> None:
        bt.run_tape(tapes[2])
        s.send("thread of the second run, after it")

    def in_second_run() -> None:
        s.send("second run", 2)
        s.send_from_a_third_thread("third thread")

    s = Steps({(1, 101.0): lambda: on_another_thread(second_run),
               (2, 101.0): in_second_run,
               (1, 103.0): lambda: s.send("first run, after the second", 1)})
    bt = make_runner(s)
    with tempfile.TemporaryDirectory() as tmp:
        tapes = {i: write_tape(Path(tmp) / str(i), PRICES, i) for i in (1, 2)}
        bt.run_tape(tapes[1])
    s.check({"second run", "first run, after the second"},
            {"third thread", "thread of the second run, after it"})
    assert bt.session_fills()["symbol"].tolist() == [2, 1]


def runs_that_end_in_the_order_they_began() -> None:
    """A nested run starts a run on another thread and ends before it."""
    began, nested_ended = threading.Event(), threading.Event()

    def in_first_run() -> None:
        bt.run_tape(nested)
        s.send_from_a_third_thread("third thread")
        nested_ended.set()
        thread.join(TIMEOUT / 2)
        s.send("first run", 1)

    def in_nested_run() -> None:
        thread.start()
        began.wait(TIMEOUT / 2)

    def in_second_run() -> None:
        began.set()
        nested_ended.wait(TIMEOUT / 2)
        s.send("second run", 2)

    s = Steps({(1, 101.0): in_first_run, (1, 90.0): in_nested_run, (2, 101.0): in_second_run})
    bt = make_runner(s)
    with tempfile.TemporaryDirectory() as tmp:
        first, second = (write_tape(Path(tmp) / str(i), PRICES, i) for i in (1, 2))
        nested = write_tape(Path(tmp) / "nested", [90.0])
        thread = threading.Thread(target=lambda: bt.run_tape(second), daemon=True)
        bt.run_tape(first)
    s.check({"second run", "first run"}, {"third thread"})
    assert bt.session_fills()["symbol"].tolist() == [2, 1]


def run_that_begins_during_an_order() -> None:
    """The run starts while an order from another thread is still in a hook."""
    in_hook, leave_hook, refused, ended = (threading.Event() for _ in range(4))

    class Slow(lrvx.RiskManager):
        def allow(self, signal) -> bool:
            if not in_hook.is_set():
                in_hook.set()
                leave_hook.wait(TIMEOUT / 2)
            return True

    def other() -> None:
        s.send("before the run")
        s.send("during the run")
        refused.set()
        ended.wait(TIMEOUT / 2)
        s.send("after the run")

    def in_run() -> None:
        s.send_from_a_third_thread("third thread, first order in its hook")
        leave_hook.set()
        refused.wait(TIMEOUT / 2)
        s.send_from_a_third_thread("third thread")
        s.send("run", 1)

    s = Steps({(1, 101.0): in_run})
    bt = make_runner(s)
    bt.set_risk_manager(Slow())
    thread = threading.Thread(target=other, daemon=True)
    with tempfile.TemporaryDirectory() as tmp:
        tape = write_tape(Path(tmp) / "tape", PRICES)
        thread.start()
        assert in_hook.wait(TIMEOUT / 2)
        bt.run_tape(tape)
    ended.set()
    thread.join(TIMEOUT / 2)
    s.check({"before the run", "run", "after the run"},
            {"during the run", "third thread", "third thread, first order in its hook"})
    assert bt.session_fills()["symbol"].tolist() == [1]


def runs_that_fail_during_a_run() -> None:
    def fail(name: str) -> None:
        try:
            bt.run_tape(missing)
        except Exception:
            s.send(name)

    s = Steps({(1, 101.0): lambda: on_another_thread(lambda: fail("thread of the failed run")),
               (1, 102.0): lambda: fail("nested")})
    bt = make_runner(s)
    with tempfile.TemporaryDirectory() as tmp:
        missing = str(Path(tmp) / "missing")
        bt.run_tape(write_tape(Path(tmp) / "tape", PRICES))
    s.check({"nested"}, {"thread of the failed run"})


def order_in_progress_when_a_run_begins() -> None:
    """The run holds the GIL, so the order goes on only where the run lets Python go."""
    in_hook, leave_hook = threading.Event(), threading.Lock()
    leave_hook.acquire()
    left_during_the_run: list[bool] = []

    class Slow(lrvx.RiskManager):
        def allow(self, signal) -> bool:
            in_hook.set()
            leave_hook.acquire()
            left_during_the_run.append(s.running)
            return True

    class S(Marked):
        def on_start(self) -> None:
            super().on_start()
            leave_hook.release()

    s = S([1])
    bt = make_runner(s)
    bt.set_risk_manager(Slow())
    thread = threading.Thread(target=lambda: s.emit_market_buy(1, 1.0), daemon=True)
    with tempfile.TemporaryDirectory() as tmp:
        tape = write_tape(Path(tmp) / "tape", [100.0] * 400_000)
        thread.start()
        assert in_hook.wait(TIMEOUT / 2)
        sys.setswitchinterval(1000.0)
        bt.run_tape(tape)
    thread.join(TIMEOUT / 2)
    assert left_during_the_run == [False], left_during_the_run


def strategy_replaced_while_its_handler_is_looked_up() -> None:
    registry = lrvx.SymbolRegistry()
    registry.add_symbol("test", "AAA", tick_size=0.01)
    runner = lrvx.Runner(registry, on_signal=lambda _: None)
    seen: list[float] = []

    class New(lrvx.Strategy):
        def on_trade(self, ctx, trade) -> None:
            seen.append(trade.price)

    new = New([1])

    class Old(lrvx.Strategy):
        @property
        def on_trade(self):
            runner.replace_strategy(0, new)
            return super().on_trade

    runner.add_strategy(Old([1]))
    runner.start()
    for price in PRICES:
        runner.on_trade(1, price, 1.0, True, T0)
    runner.stop()
    assert seen[-4:] == PRICES[-4:], seen


def second_run_stops_the_first() -> None:
    during: list[int] = []

    def call(bt, s) -> int:
        original = s.on_trade

        def on_trade(ctx, trade) -> None:
            if trade.symbol == 2:
                during.append(s.trades)
                time.sleep(0.005)
            else:
                original(ctx, trade)

        s.on_trade = on_trade
        before = s.trades
        s.position(1)
        # Lets the first run see that the read is over and ask for the GIL.
        until = time.monotonic() + 0.05
        while time.monotonic() < until:
            pass
        bt.run_tape(tape)
        return before

    with tempfile.TemporaryDirectory() as tmp:
        tape = write_tape(Path(tmp) / "second", PRICES, 2)
        _, _, before = call_during_a_run(call)
    assert len(during) == len(PRICES) and len(set(during)) == 1, during
    assert during[0] > before, (before, during)


def second_run_on_the_runner() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        tape = write_tape(Path(tmp) / "second", PRICES, 2)
        _, s, _ = call_during_a_run(lambda bt, s: bt.run_tape(tape))
    assert s.second_run == PRICES, s.second_run


def lock_shared_with_a_handler() -> None:
    lock = threading.Lock()

    def call(bt, s) -> float:
        for _ in range(100):
            with lock:
                position = s.position(1)
        return position

    _, _, result = call_during_a_run(call, handler_lock=lock)
    assert result == 1.0, result


def strategy_attached_again_beside_reads() -> None:
    s = Marked([1])
    bt = make_runner(s)

    def attach() -> None:
        bt.set_strategy(s)
        # Reuses the memory that set_strategy has just freed.
        junk.append([np.full(size, 255, np.uint8) for size in range(256, 8192, 16)])

    junk: list = []
    with tempfile.TemporaryDirectory() as tmp:
        tape = write_tape(Path(tmp) / "tape", [100.0] * 20_000)
        sys.setswitchinterval(1000.0)
        for _ in range(20):
            gates = [threading.Lock() for _ in range(5)]
            calls = [s.last_price, attach, s.last_price, s.last_price, s.last_price]

            def other(gate: threading.Lock, call: Callable) -> None:
                gate.acquire()
                call()

            threads = [threading.Thread(target=other, args=a, daemon=True)
                       for a in zip(gates, calls)]
            for gate in gates:
                gate.acquire()
            for t in threads:
                t.start()
            for gate in gates:
                gate.release()
            bt.run_tape(tape)
            for t in threads:
                t.join(TIMEOUT / 2)
                assert not t.is_alive()


def strategy_moved_to_another_runner() -> None:
    """A read waits on the first runner while the strategy moves to a second one and runs there."""

    class S(lrvx.Strategy):
        trades = 0
        state = "on the first"
        state_at_first_stop = ""

        # The first run sees two trades, then the second run the same two.
        # Neither calls Python again before its on_stop.
        def on_trade(self, ctx, trade) -> None:
            self.trades += 1
            if self.trades == 1:
                self.emit_market_buy(1, 1.0)
            if self.trades == 2:
                go.release()
            if self.trades == 4:
                self.state = "second works"

        def on_stop(self) -> None:
            if threading.get_ident() == mover.ident:
                self.state = "second stopped"
            else:
                self.state_at_first_stop = self.state

    def read() -> None:
        go.acquire()
        reading.release()
        result.append((s.position(1), s.state))

    def move() -> None:
        reading.acquire()
        second.set_strategy(s)
        s.state = "moved"
        second.run_tape(long)

    with tempfile.TemporaryDirectory() as tmp:
        symbols = np.full(800_000, FILLER, np.uint32)
        symbols[:2] = 1
        short, long = (write_tape(Path(tmp) / str(n), [100.0] * n, symbols[:n])
                       for n in (200_000, 800_000))
        sys.setswitchinterval(1000.0)
        deadline = time.monotonic() + TIMEOUT / 2
        # Until the first run ends while the second works in the engine.
        while time.monotonic() < deadline:
            go, reading = threading.Lock(), threading.Lock()
            go.acquire()
            reading.acquire()
            result: list = []
            s = S([1])
            first, second = make_runner(s), make_runner()
            reader = threading.Thread(target=read, daemon=True)
            mover = threading.Thread(target=move, daemon=True)
            reader.start()
            mover.start()
            first.run_tape(short)
            for t in (reader, mover):
                t.join(TIMEOUT / 2)
                assert not t.is_alive()
            [(position, state)] = result
            assert position == (1.0 if state == "on the first" else 0.0), result
            if s.state_at_first_stop == "second works":
                assert state == "second stopped", result
                return
    raise AssertionError("the runs never overlapped")


CHILDREN = {f.__name__: f for f in (
    reads, hooks, each_hook_replaced_by_another, each_read_waits_for_the_next_callback,
    read_that_waits_for_the_end, reads_that_a_callback_waits_for,
    read_after_a_nested_run_of_another_runner, errors_with_a_log_callback_that_raises,
    log_callback_set_beside_runs, log_callback_removed_beside_runs,
    orders_for_another_symbol, orders_for_the_symbol_of_the_handler,
    every_method_beside_a_handler, every_method_with_a_venue_stack,
    every_method_with_a_latency_model, order_in_progress_when_a_run_begins,
    second_run_on_the_runner, second_run_stops_the_first,
    lock_shared_with_a_handler, lock_shared_with_a_hook,
    orders_around_a_second_run, runs_that_end_in_the_order_they_began,
    run_that_begins_during_an_order, runs_that_fail_during_a_run,
    strategy_replaced_while_its_handler_is_looked_up,
    strategy_attached_again_beside_reads, strategy_moved_to_another_runner)}


class CallsFromAnotherThreadTests(unittest.TestCase):
    def test_reads_are_served_and_orders_are_refused(self) -> None:
        env = {**os.environ, "PYTHONPATH": os.pathsep.join(sys.path)}
        for name in CHILDREN:
            with self.subTest(name):
                try:
                    child = subprocess.run([sys.executable, __file__, name], env=env,
                                           capture_output=True, text=True, timeout=TIMEOUT)
                except subprocess.TimeoutExpired:
                    self.fail("deadlock")
                self.assertEqual(child.returncode, 0, child.stderr[-2000:])


if __name__ == "__main__":
    if sys.argv[1:] and sys.argv[1] in CHILDREN:
        CHILDREN[sys.argv[1]]()
    else:
        unittest.main()
