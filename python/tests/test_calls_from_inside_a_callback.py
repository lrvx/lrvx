"""What a callback does can bring the next call of the same callback.

An on_fill that sends a market order in a backtest is called for the fill of
that order before it has returned, and a kill switch that sends an order is
asked about it. The engine makes every such call. The method of the base class,
which super() gets to, does nothing or gives the default answer.

The callbacks send their orders themselves, not through a helper method: the
engine must not take its own call for one through super().
"""

from __future__ import annotations

import os
import subprocess
import sys
import tempfile
import threading
import unittest
from collections.abc import Callable
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
for cand in ("build/python", "build-py312/python"):
    p = REPO_ROOT / cand
    if p.is_dir():
        sys.path.insert(0, str(p))
        break

import lrvx  # noqa: E402

SEC = 1_000_000_000
T0 = 1_767_225_600 * SEC
CALLS = 3

GATES = (("set_kill_switch", lrvx.KillSwitch, "check"),
         ("set_risk_manager", lrvx.RiskManager, "allow"),
         ("set_order_validator", lrvx.OrderValidator, "validate"))


def registry() -> lrvx.SymbolRegistry:
    r = lrvx.SymbolRegistry()
    r.add_symbol("test", "AAA", tick_size=0.01)
    return r


def subclass(base: type, **methods: Callable) -> type:
    """A subclass whose functions have the names they would have in a class body."""
    for name, function in methods.items():
        function.__code__ = function.__code__.replace(co_name=name)
    return type("Sub", (base,), methods)


class CallbackTest(unittest.TestCase):
    def setUp(self) -> None:
        # The engine reports an exception of a callback here and goes on.
        self.log: list[str] = []
        lrvx.set_log_callback(lambda level, message: self.log.append(message))
        self.addCleanup(lambda: self.assertEqual(self.log, []))
        self.addCleanup(lrvx.set_log_callback, None)

    def backtest(self, strategy: lrvx.Strategy, send: Callable, *listeners) -> None:
        """A session in which `send` sends the first order."""
        bt = lrvx.BacktestRunner(registry(), 0.0, 10_000.0)
        bt.set_strategy(strategy)
        for listener in listeners:
            bt.add_execution_listener(listener)
        bt.begin_session(None)
        bt.session_trade(1, 100.0, 1.0, True, T0)
        send()
        bt.session_trade(1, 100.0, 1.0, True, T0 + SEC)
        bt.end_session()


class StrategyTests(CallbackTest):
    def test_on_fill_that_sends_a_market_order(self) -> None:
        seen: list[tuple[int, float]] = []

        def on_fill(s, ctx, event) -> None:
            seen.append((event.order_id, ctx.position))
            if len(seen) < CALLS:
                s.market_buy(1.0)

        s = subclass(lrvx.Strategy, on_fill=on_fill)([1])
        first: list[int] = []
        self.backtest(s, lambda: first.append(s.market_buy(1.0)))
        self.assertEqual(seen, [(first[0] + n, n + 1.0) for n in range(CALLS)])
        self.assertEqual(s.position(), CALLS)

    def test_on_order_update_that_sends_a_limit_order(self) -> None:
        sent: list[int] = []
        seen: list[tuple[int, str]] = []

        def on_order_update(s, ctx, event) -> None:
            seen.append((event.order_id, event.status))
            if event.status == "ACCEPTED" and len(sent) < CALLS:
                sent.append(0)
                s.limit_buy(90.0, 1.0)

        s = subclass(lrvx.Strategy, on_order_update=on_order_update)([1])

        def send() -> None:
            sent.append(0)
            sent[0] = s.limit_buy(90.0, 1.0)

        self.backtest(s, send)
        self.assertEqual([e for e in seen if e[1] in ("SUBMITTED", "ACCEPTED")],
                         [(sent[0] + n, status) for n in range(CALLS)
                          for status in ("SUBMITTED", "ACCEPTED")])

    def test_two_orders_from_one_on_fill(self) -> None:
        seen: list[int] = []

        def on_fill(s, ctx, event) -> None:
            seen.append(event.order_id)
            if len(seen) == 1:
                s.market_buy(1.0)
                s.market_buy(1.0)

        s = subclass(lrvx.Strategy, on_fill=on_fill)([1])
        first: list[int] = []
        self.backtest(s, lambda: first.append(s.market_buy(1.0)))
        self.assertEqual(seen, [first[0] + n for n in range(3)])
        self.assertEqual(s.position(), 3.0)

    def test_super_through_two_classes(self) -> None:
        for through_super in (True, False):
            with self.subTest(through_super=through_super):
                seen: list[tuple[str, int]] = []

                def of_parent(s, ctx, event) -> None:
                    seen.append(("parent", event.order_id))
                    if through_super:
                        super(parent, s).on_fill(ctx, event)
                    else:
                        lrvx.Strategy.on_fill(s, ctx, event)

                def of_child(s, ctx, event) -> None:
                    seen.append(("child", event.order_id))
                    if len(seen) == 1:
                        s.market_buy(1.0)
                    super(child, s).on_fill(ctx, event)

                parent = subclass(lrvx.Strategy, on_fill=of_parent)
                child = subclass(parent, on_fill=of_child)
                s = child([1])
                sent: list[int] = []
                self.backtest(s, lambda: sent.append(s.market_buy(1.0)))
                first, second = sent[0], sent[0] + 1
                self.assertEqual(seen, [("child", first), ("child", second),
                                        ("parent", second), ("parent", first)])

    def test_handler_that_feeds_its_own_runner(self) -> None:
        def feed(kind: str, price: float) -> None:
            if kind in ("on_book_update", "on_touch"):
                runner.on_book_snapshot(1, [price], [1.0], [price + 1], [1.0], T0)
            elif kind == "on_trade":
                runner.on_trade(1, price, 1.0, True, T0)
            elif kind == "on_bar":
                runner.on_bar(1, price, price, price, price, 1.0, 1.0, T0, T0 + SEC)
            elif kind == "on_order_update":
                runner.on_order_event(1, 1, "buy", "ACCEPTED")
            else:
                runner.on_order_event(1, 1, "buy", "PARTIALLY_FILLED", fill_qty=1.0,
                                      fill_price=price)

        for kind in ("on_trade", "on_book_update", "on_touch", "on_bar", "on_order_update",
                     "on_fill"):
            with self.subTest(kind):
                seen: list[str] = []

                def handler(s, ctx, *event) -> None:
                    number = len(seen)
                    seen.append(f"in {number}")
                    if number + 1 < CALLS:
                        feed(kind, 101.0 + number)
                        # The empty one of lrvx.Strategy, and no event is lost for it.
                        getattr(super(cls, s), kind)(ctx, *event)
                    seen.append(f"out {number}")

                cls = subclass(lrvx.Strategy, **{kind: handler})
                runner = lrvx.Runner(registry(), None)
                runner.add_strategy(cls([1]))
                runner.start()
                feed(kind, 100.0)
                runner.stop()
                self.assertEqual(seen, ["in 0", "in 1", "in 2", "out 2", "out 1", "out 0"])


class StartAndStopTests(CallbackTest):
    """on_start may call start() and on_stop stop(): neither starts over."""

    def parts(self) -> list[tuple[type, Callable]]:
        return [(lrvx.Strategy, lambda runner, part: runner.add_strategy(part)),
                (lrvx.Executor, lambda runner, part: runner.set_executor(part)),
                (lrvx.MarketDataRecorderHook,
                 lambda runner, part: runner.set_market_data_recorder(part))]

    def test_on_start_that_starts_the_runner_and_on_stop_that_stops_it(self) -> None:
        for base, attach in self.parts():
            for threaded in (False, True):
                with self.subTest(base.__name__, threaded=threaded):
                    seen: list[str] = []

                    def on_start(part) -> None:
                        seen.append("start")
                        runner.start()

                    def on_stop(part) -> None:
                        seen.append("stop")
                        runner.stop()

                    methods = {"on_start": on_start, "on_stop": on_stop}
                    if base is lrvx.Executor:
                        methods["submit"] = lambda part, order: None
                    cls = subclass(base, **methods)
                    runner = lrvx.Runner(registry(), None, threaded=threaded)
                    attach(runner, cls([1]) if base is lrvx.Strategy else cls())
                    for _ in range(2):
                        runner.start()
                        runner.stop()
                    self.assertEqual(seen, ["start", "stop"] * 2)

    def test_on_start_of_one_strategy_in_two_runners_at_once(self) -> None:
        both = threading.Barrier(2, timeout=30)

        def on_start(s) -> None:
            both.wait()

        s = subclass(lrvx.Strategy, on_start=on_start)([1])
        runners = [lrvx.Runner(registry(), None) for _ in range(2)]
        for runner in runners:
            runner.add_strategy(s)
        threads = [threading.Thread(target=runner.start) for runner in runners]
        for thread in threads:
            thread.start()
        for thread in threads:
            thread.join()
        self.assertFalse(both.broken)
        for runner in runners:
            runner.stop()


class HookTests(CallbackTest):
    def live(self, setter: str, hook, passed: list) -> tuple[lrvx.Runner, lrvx.Strategy]:
        runner = lrvx.Runner(registry(), lambda signal: passed.append(signal.quantity))
        s = lrvx.Strategy([1])
        runner.add_strategy(s)
        getattr(runner, setter)(hook)
        runner.start()
        self.addCleanup(runner.stop)
        return runner, s

    def test_gate_that_sends_an_order(self) -> None:
        for setter, base, name in GATES:
            for answer in (False, True):
                with self.subTest(name, answer=answer):
                    asked: list[float] = []
                    passed: list[float] = []

                    def gate(hook, signal) -> bool:
                        asked.append(signal.quantity)
                        if len(asked) < CALLS:
                            s.market_buy(len(asked) + 1.0)
                        return answer and getattr(super(cls, hook), name)(signal)

                    cls = subclass(base, **{name: gate})
                    _, s = self.live(setter, cls(), passed)
                    s.market_buy(1.0)
                    self.assertEqual(asked, [1.0, 2.0, 3.0])
                    self.assertEqual(passed, [3.0, 2.0, 1.0] if answer else [])

    def test_gate_that_sends_an_order_in_a_backtest(self) -> None:
        for setter, base, name in GATES:
            with self.subTest(name):
                asked: list[float] = []

                def gate(hook, signal) -> bool:
                    asked.append(signal.quantity)
                    if len(asked) < CALLS:
                        s.market_buy(len(asked) + 1.0)
                    return False

                s = lrvx.Strategy([1])
                bt = lrvx.BacktestRunner(registry(), 0.0, 10_000.0)
                bt.set_strategy(s)
                getattr(bt, setter)(subclass(base, **{name: gate})())
                bt.begin_session(None)
                bt.session_trade(1, 100.0, 1.0, True, T0)
                s.market_buy(1.0)
                bt.session_trade(1, 100.0, 1.0, True, T0 + SEC)
                bt.end_session()
                self.assertEqual(asked, [1.0, 2.0, 3.0])
                self.assertEqual(s.position(), 0.0)

    def test_observer_that_sends_an_order(self) -> None:
        for setter, base, name in (("set_pnl_tracker", lrvx.PnLTracker, "on_signal"),
                                   ("set_storage_sink", lrvx.StorageSink, "store")):
            with self.subTest(name):
                seen: list[float] = []

                def observer(hook, signal) -> None:
                    seen.append(signal.quantity)
                    if len(seen) < CALLS:
                        s.market_buy(len(seen) + 1.0)
                    getattr(super(cls, hook), name)(signal)

                cls = subclass(base, **{name: observer})
                _, s = self.live(setter, cls(), [])
                s.market_buy(1.0)
                self.assertEqual(seen, [1.0, 2.0, 3.0])

    def test_execution_listener_that_sends_an_order(self) -> None:
        filled: list[int] = []

        def on_filled(listener, order) -> None:
            filled.append(order.id)
            if len(filled) < CALLS:
                s.market_buy(1.0)

        s = lrvx.Strategy([1])
        first: list[int] = []
        self.backtest(s, lambda: first.append(s.market_buy(1.0)),
                      subclass(lrvx.ExecutionListener, on_filled=on_filled)())
        self.assertEqual(filled, [first[0] + n for n in range(CALLS)])

    def test_executor_that_sends_an_order(self) -> None:
        submitted: list[float] = []

        def submit(executor, order) -> None:
            submitted.append(order.quantity)
            if len(submitted) < CALLS:
                s.market_buy(len(submitted) + 1.0)

        _, s = self.live("set_executor", subclass(lrvx.Executor, submit=submit)(), [])
        s.market_buy(1.0)
        self.assertEqual(submitted, [1.0, 2.0, 3.0])

    def test_recorder_that_feeds_its_own_runner(self) -> None:
        recorded: list[float] = []

        def on_trade(recorder, trade) -> None:
            recorded.append(trade.price)
            if len(recorded) < CALLS:
                runner.on_trade(1, trade.price + 1.0, 1.0, True, T0)

        runner, _ = self.live("set_market_data_recorder",
                              subclass(lrvx.MarketDataRecorderHook, on_trade=on_trade)(), [])
        runner.on_trade(1, 100.0, 1.0, True, T0)
        self.assertEqual(recorded, [100.0, 101.0, 102.0])


ENDLESS = """
import sys
import threading

import lrvx

kind, where, most, limit = sys.argv[1:]
sys.setrecursionlimit(int(limit))
calls = []
registry = lrvx.SymbolRegistry()
registry.add_symbol("test", "AAA", tick_size=0.01)


class Buyer(lrvx.Strategy):
    def on_fill(self, ctx, event):
        calls.append(event.order_id)
        if len(calls) < int(most):
            self.market_buy(1.0)


class Gate(lrvx.KillSwitch):
    def check(self, signal):
        calls.append(signal.order_id)
        if len(calls) < int(most):
            s.market_buy(1.0)
        return True


def fills():
    bt = lrvx.BacktestRunner(registry, 0.0, 1e9)
    buyer = Buyer([1])
    bt.set_strategy(buyer)
    bt.begin_session(None)
    bt.session_trade(1, 100.0, 1.0, True, 1)
    buyer.market_buy(1.0)
    bt.end_session()


def gate():
    global s
    s = lrvx.Strategy([1])
    runner = lrvx.Runner(registry, None)
    runner.add_strategy(s)
    runner.set_kill_switch(Gate())
    runner.start()
    s.market_buy(1.0)
    runner.stop()


run = {"on_fill": fills, "check": gate}[kind]
if where != "main":
    if where != "thread":
        threading.stack_size(int(where))
    thread = threading.Thread(target=run)
    thread.start()
    thread.join()
else:
    run()
print("calls", len(calls))
"""


class EndlessChainTests(unittest.TestCase):
    """A callback that never stops calling itself is an error in Python, not a crash."""

    def run_chains(self, wheres: tuple[str, ...], most: int, limit: int) -> list[tuple[str, int]]:
        """What each chain printed, and how many calls it made."""
        cases = [(kind, where) for kind in ("on_fill", "check") for where in wheres]
        children = [subprocess.Popen(
            [sys.executable, "-c", ENDLESS, *case, str(most), str(limit)], text=True,
            env={**os.environ, "PYTHONPATH": os.pathsep.join(sys.path)},
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT) for case in cases]
        answers = []
        for case, child in zip(cases, children):
            out, _ = child.communicate(timeout=120)
            with self.subTest(case):
                self.assertEqual(child.returncode, 0, out[-2000:])
                answers.append((out, int(out.split()[-1])))
        return answers

    def test_ends_with_a_recursion_error(self) -> None:
        for out, calls in self.run_chains(("main", "thread"), 10**9, 1000):
            self.assertIn(" raised: RecursionError", out)
            self.assertGreater(calls, 100)

    def test_the_stack_is_full_before_python_stops_it(self) -> None:
        """A thread with a small stack, or a higher sys.setrecursionlimit()."""
        for out, calls in self.run_chains(("main", "thread", "524288"), 10**9, 10**6):
            self.assertIn(" raised: RecursionError", out)
            self.assertGreater(calls, 10)

    def test_a_chain_that_ends_is_not_cut(self) -> None:
        # python.exe gives its threads 2 MB, which is not enough for 500 calls.
        wheres = (str(16 << 20),) if sys.platform == "win32" else ("main", "thread")
        for out, calls in self.run_chains(wheres, 500, 1000):
            self.assertNotIn("raised", out)
            self.assertEqual(calls, 500)


class AssignedToAHookTests(CallbackTest):
    """A hook may get its methods later than its class was first used."""

    def test_after_a_run_without_the_method(self) -> None:
        cls = type("Sub", (lrvx.ExecutionListener,), {})
        for to_class in (True, False):
            with self.subTest(to_class=to_class):
                listener = cls()
                s = lrvx.Strategy([1])
                self.backtest(s, lambda: s.market_buy(1.0), listener)
                filled: list[float] = []
                if to_class:
                    cls.on_filled = lambda self, order: filled.append(order.quantity)
                else:
                    listener.on_filled = lambda order: filled.append(order.quantity)
                self.backtest(s, lambda: s.market_buy(2.0), listener)
                self.assertEqual(filled, [2.0])
                if to_class:
                    del cls.on_filled

    def test_builtin_function(self) -> None:
        orders: list[lrvx.Order] = []
        listener = lrvx.ExecutionListener()
        with self.assertRaises(AttributeError):
            listener.on_filled = orders.append  # only a subclass has a __dict__
        listener = type("Sub", (lrvx.ExecutionListener,), {})()
        listener.on_filled = orders.append
        s = type("Sub", (lrvx.Strategy,), {})([1])
        stopped = [1]
        s.on_stop = stopped.clear
        self.backtest(s, lambda: s.market_buy(2.0), listener)
        self.assertEqual([order.quantity for order in orders], [2.0])
        self.assertEqual(stopped, [])

    def test_method_of_another_lrvx_object(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            traces = [lrvx.TraceRecorder(f"{directory}/{i}") for i in range(2)]
            s = type("Sub", (lrvx.Strategy,), {})([1])
            s.on_stop = traces[0].close
            recorder = type("Sub", (lrvx.MarketDataRecorderHook,), {})()
            recorder.on_stop = traces[1].close
            runner = lrvx.Runner(registry(), None)
            runner.add_strategy(s)
            runner.set_market_data_recorder(recorder)
            runner.start()
            runner.stop()
            self.assertEqual([Path(directory, str(i), "manifest.json").exists() for i in range(2)],
                             [True, True])

    def test_only_what_the_base_class_answers(self) -> None:
        for setter, base, _ in GATES:
            with self.subTest(base.__name__):
                passed: list[float] = []
                runner = lrvx.Runner(registry(), lambda signal: passed.append(signal.quantity))
                s = lrvx.Strategy([1])
                runner.add_strategy(s)
                getattr(runner, setter)(base())
                runner.start()
                s.market_buy(1.0)
                runner.stop()
                self.assertEqual(passed, [1.0])


if __name__ == "__main__":
    unittest.main()
