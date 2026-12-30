"""Tests for live strategy hot-reload via runner.replace_strategy.

docs/how-to/strategy-hot-reload.md is the contract: market data that other
threads bring during a swap is kept for the new strategy, order events are
delivered at once, and nobody waits for the swap itself.
"""
from __future__ import annotations

import sys
import threading
import time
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

# How long a wait may last before the test fails.
LIMIT = 30.0
# How long a callback that must not come is given to come.
GRACE = 0.1

BTC, ETH = 1, 2


class _RecordingStrategy(lrvx.Strategy):
    """Marks each lifecycle event so a test can assert who saw what."""

    def __init__(self, symbols, label: str) -> None:
        super().__init__(symbols)
        self.label = label
        self.starts = 0
        self.stops = 0
        self.trades: list[tuple[str, float]] = []

    def on_start(self) -> None:
        self.starts += 1

    def on_stop(self) -> None:
        self.stops += 1

    def on_trade(self, ctx, trade) -> None:
        self.trades.append((self.label, trade.price))


class HotReloadTests(unittest.TestCase):
    def test_replace_strategy_swaps_callbacks(self) -> None:
        registry = lrvx.SymbolRegistry()
        sym = int(registry.add_symbol("test", "BTCUSDT", tick_size=0.01))

        runner = lrvx.Runner(registry, on_signal=lambda _: None)
        a = _RecordingStrategy([sym], "A")
        runner.add_strategy(a)
        runner.start()

        runner.on_trade(sym, 100.0, 1.0, True, 1_000_000)
        self.assertEqual(len(a.trades), 1)
        self.assertEqual(a.trades[0], ("A", 100.0))

        b = _RecordingStrategy([sym], "B")
        runner.replace_strategy(0, b)

        runner.on_trade(sym, 101.0, 1.0, False, 2_000_000)
        runner.stop()

        # Old strategy received its first trade; the second goes to B.
        self.assertEqual([t[0] for t in a.trades], ["A"])
        self.assertEqual([t[0] for t in b.trades], ["B"])
        self.assertEqual(b.trades[0][1], 101.0)

        # Lifecycle: A.start fired on add, A.stop on replace, B.start
        # on replace, B.stop on runner.stop.
        self.assertEqual(a.starts, 1)
        self.assertEqual(a.stops, 1)
        self.assertEqual(b.starts, 1)
        self.assertEqual(b.stops, 1)

    def test_replace_strategy_rejects_bad_index(self) -> None:
        registry = lrvx.SymbolRegistry()
        sym = int(registry.add_symbol("test", "BTCUSDT", tick_size=0.01))
        runner = lrvx.Runner(registry, on_signal=lambda _: None)
        a = _RecordingStrategy([sym], "A")
        runner.add_strategy(a)

        b = _RecordingStrategy([sym], "B")
        with self.assertRaises(Exception):
            runner.replace_strategy(99, b)


class OtherSymbolsTests(unittest.TestCase):
    """A slot hears the symbols of its first strategy, so a strategy with others is refused."""

    def setUp(self) -> None:
        self.registry = lrvx.SymbolRegistry()
        for name in ("BTCUSDT", "ETHUSDT", "SOLUSDT"):
            self.registry.add_symbol("test", name, tick_size=0.01)

    def refused(self, runner: lrvx.Runner, symbols: list) -> str:
        new = _RecordingStrategy(symbols, "B")
        with self.assertRaises(lrvx.LrvxError) as caught:
            runner.replace_strategy(0, new)
        self.assertEqual(caught.exception.code, "E_VAL_002")
        self.assertEqual((new.starts, new.stops), (0, 0))
        self.assertEqual(new.market_buy(1.0, symbol=BTC), 0, "it took the slot")
        return str(caught.exception)

    def test_other_symbols_are_refused_and_the_old_strategy_goes_on(self) -> None:
        for threaded in (False, True):
            for symbols in ([BTC, ETH, 3], [BTC], [BTC, 3], [3], [], [BTC, ETH, 77]):
                with self.subTest(threaded=threaded, symbols=symbols):
                    runner = lrvx.Runner(self.registry, lambda _: None, threaded=threaded)
                    old = _RecordingStrategy([BTC, ETH], "A")
                    runner.add_strategy(old)
                    self.refused(runner, symbols)
                    runner.start()
                    self.addCleanup(runner.stop)
                    self.refused(runner, symbols)
                    self.assertEqual((old.starts, old.stops), (1, 0))

                    runner.on_trade(BTC, 100.0, 1.0, True, 1)
                    runner.on_trade(ETH, 10.0, 1.0, True, 2)
                    runner.drain()
                    self.assertEqual(old.trades, [("A", 100.0), ("A", 10.0)])

                    # The refusal leaves nothing behind that stands in the way of the next one.
                    new = _RecordingStrategy([BTC, ETH], "C")
                    runner.replace_strategy(0, new)
                    runner.on_trade(ETH, 11.0, 1.0, True, 3)
                    runner.drain()
                    self.assertEqual((old.stops, new.starts, new.trades), (1, 1, [("C", 11.0)]))

    def test_the_message_names_both_lists(self) -> None:
        other = int(self.registry.add_symbol("other", "BTCUSDT", tick_size=0.01))
        runner = lrvx.Runner(self.registry, lambda _: None)
        runner.add_strategy(_RecordingStrategy([ETH, BTC], "A"))
        self.assertIn("the new strategy has the symbols [test:BTCUSDT, other:BTCUSDT, 77], and "
                      "the one it replaces [test:BTCUSDT, test:ETHUSDT].",
                      self.refused(runner, [77, other, BTC]))

    def test_the_order_and_repeats_do_not_matter(self) -> None:
        runner = lrvx.Runner(self.registry, lambda _: None)
        runner.add_strategy(_RecordingStrategy([BTC, ETH], "A"))
        runner.start()
        self.addCleanup(runner.stop)
        new = _RecordingStrategy([ETH, BTC, ETH], "B")
        runner.replace_strategy(0, new)
        runner.on_trade(BTC, 100.0, 1.0, True, 1)
        runner.on_trade(ETH, 10.0, 1.0, True, 2)
        self.assertEqual(new.trades, [("B", 100.0), ("B", 10.0)])


def nothing(strategy: lrvx.Strategy) -> None:
    pass


class Orders(lrvx.Strategy):
    """Writes into `log` what it is handed. Has no handler for market data.

    `at_start` and `at_stop` run once each: a swap out of on_stop that is not refused calls on_stop
    again, and a hook that swaps on a new thread would start threads without end."""

    def __init__(self, name: str, log: list, at_start: Callable = nothing,
                 at_stop: Callable = nothing) -> None:
        super().__init__([BTC, ETH])
        self.name = name
        self.log = log
        self.at_start = at_start
        self.at_stop = at_stop

    def on_start(self) -> None:
        self.log.append((self.name, "start"))
        self.once("at_start")
        self.log.append((self.name, "started"))

    def on_stop(self) -> None:
        self.log.append((self.name, "stop"))
        self.once("at_stop")
        self.log.append((self.name, "stopped"))

    def once(self, hook: str) -> None:
        body = getattr(self, hook)
        setattr(self, hook, nothing)
        body(self)

    def on_order_update(self, ctx, event) -> None:
        self.log.append((self.name, "order", event.order_id))

    def on_fill(self, ctx, event) -> None:
        self.log.append((self.name, "fill", event.order_id))


class Trades(Orders):
    """`at_trade` runs after the trade is in the log."""

    def __init__(self, *args, at_trade: Callable = lambda strategy, price: None,
                 **kwargs) -> None:
        super().__init__(*args, **kwargs)
        self.at_trade = at_trade

    def on_trade(self, ctx, trade) -> None:
        self.log.append((self.name, "trade", trade.price))
        self.at_trade(self, trade.price)


class Everything(Trades):
    def on_book_update(self, ctx) -> None:
        self.log.append((self.name, "book", ctx.best_bid))

    def on_touch(self, ctx) -> None:
        self.log.append((self.name, "touch", ctx.best_bid))

    def on_bar(self, ctx, bar) -> None:
        self.log.append((self.name, "bar", bar.close))


class SwapEvents:
    """What other threads bring while a strategy is replaced."""

    threaded = False

    def setUp(self) -> None:
        registry = lrvx.SymbolRegistry()
        self.assertEqual(int(registry.add_symbol("test", "BTCUSDT", tick_size=0.01)), BTC)
        self.assertEqual(int(registry.add_symbol("test", "ETHUSDT", tick_size=0.01)), ETH)
        self.log: list = []
        self.signals: list = []
        self.runner = lrvx.Runner(registry, self.signals.append, threaded=self.threaded)
        self.reports = 0
        # Set at the end of a test, so that a failed one leaves no thread behind.
        self.over = threading.Event()
        self.addCleanup(self.over.set)

    def begin(self, strategy: lrvx.Strategy) -> lrvx.Strategy:
        self.runner.add_strategy(strategy)
        self.runner.start()
        self.addCleanup(self.runner.stop)
        return strategy

    def spawn(self, body: Callable, *args) -> threading.Thread:
        thread = threading.Thread(target=body, args=args, daemon=True)
        thread.start()
        return thread

    def finish(self, thread: threading.Thread) -> None:
        thread.join(LIMIT)
        self.assertFalse(thread.is_alive(), "a thread is stuck")

    def wait(self, event: threading.Event) -> None:
        self.assertTrue(event.wait(LIMIT), "an event did not come")

    def swap(self, strategy: lrvx.Strategy) -> None:
        self.finish(self.spawn(self.runner.replace_strategy, 0, strategy))

    def trade(self, price: float, symbol: int = BTC) -> None:
        self.runner.on_trade(symbol, price, 1.0, True, int(price))

    def report(self) -> None:
        """An order event. A threaded runner delivers it after the market data before it."""
        self.reports += 1
        self.runner.on_order_event(self.reports, BTC, "buy", "ACCEPTED")

    def bring(self, *events: Callable) -> None:
        """Brings the events from other threads, each once the runner has handed the one before to
        the strategy that is there, or kept it. That strategy has to be an Orders."""
        def feed(event: Callable) -> None:
            event()
            self.report()

        for event in events:
            self.finish(self.spawn(feed, event))
            self.until(lambda: self.count("order") == self.reports)

    def until(self, done: Callable) -> None:
        limit = threading.Event()
        timer = threading.Timer(LIMIT, limit.set)
        timer.daemon = True
        timer.start()
        while not done() and not limit.wait(0.001):
            pass
        timer.cancel()
        self.assertTrue(done(), f"never came true, the log is {self.log}")

    def trades(self, *prices: float) -> list[Callable]:
        return [lambda price=price: self.trade(price) for price in prices]

    def count(self, kind: str) -> int:
        return sum(entry[1] == kind for entry in list(self.log))

    def heard(self, *kinds: str) -> list:
        return [entry for entry in list(self.log) if entry[1] in kinds]

    def test_market_data_is_kept_for_the_new_strategy(self) -> None:
        runner = self.runner

        def one_of_each(i: int) -> list[Callable]:
            price = 100.0 + 10 * i
            return [
                lambda: self.trade(price),
                lambda: runner.on_book_snapshot(BTC, [price], [1.0], [price + 1], [1.0], i),
                lambda: self.trade(price + 1, ETH),
                lambda: runner.on_bar(BTC, price, price, price, price + 2),
                lambda: runner.on_book_top(ETH, (price + 3, 1.0), (price + 4, 1.0), i),
                lambda: self.trade(price + 5),
            ]

        def of_each(i: int) -> list:
            price = 100.0 + 10 * i
            return [("B", "trade", price), ("B", "book", price), ("B", "touch", price),
                    ("B", "trade", price + 1), ("B", "bar", price + 2),
                    ("B", "touch", price + 3), ("B", "trade", price + 5)]

        self.begin(Everything("A", self.log, at_stop=lambda s: self.bring(*one_of_each(1))))
        self.swap(Everything("B", self.log, at_start=lambda s: self.bring(*one_of_each(2))))
        self.assertEqual(self.log[:self.log.index(("B", "started")) + 1], [
            ("A", "start"), ("A", "started"),
            ("A", "stop"), *(("A", "order", i) for i in range(1, 7)), ("A", "stopped"),
            ("B", "start"), *(("B", "order", i) for i in range(7, 13)), ("B", "started")])
        self.bring(*one_of_each(3))
        runner.drain()

        self.assertEqual(self.heard("trade", "book", "touch", "bar"),
                         of_each(1) + of_each(2) + of_each(3))

    def test_a_later_event_waits_for_the_kept_ones(self) -> None:
        overtaken = threading.Event()

        def at_trade(strategy: Trades, price: float) -> None:
            if price == 101.0:
                self.later = self.spawn(self.trade, 103.0, ETH)
                # Longer than the second a feeding thread waits for the delivery.
                overtaken.wait(1.0 + GRACE)
            elif price == 103.0:
                overtaken.set()

        kept = [lambda: self.trade(101.0), lambda: self.trade(102.0, ETH)]
        self.begin(Trades("A", self.log, at_stop=lambda s: self.bring(*kept)))
        self.swap(Trades("B", self.log, at_trade=at_trade))
        self.until(lambda: self.count("trade") == 3)

        self.finish(self.later)
        self.assertEqual(self.heard("trade"),
                         [("B", "trade", 101.0), ("B", "trade", 102.0), ("B", "trade", 103.0)])

    def test_on_stop_waits_for_the_fill_of_its_closing_order(self) -> None:
        """The thread that brings the trades is the one that reports the fill."""
        filled = threading.Event()
        seen = []

        def close(strategy: Orders) -> None:
            seen.append(strategy.position())
            order = strategy.market_sell(2.0)

            def feed() -> None:
                self.trade(101.0)
                self.runner.on_order_event(order, BTC, "sell", "FILLED", "market", 2.0, 101.0)

            feeding = self.spawn(feed)
            self.wait(filled)
            self.finish(feeding)
            seen.append(strategy.position())

        class Closes(Trades):
            def on_fill(self, ctx, event) -> None:
                super().on_fill(ctx, event)
                filled.set()

        old = Closes("A", self.log, at_stop=close)
        self.runner.add_strategy(old)
        self.runner.seed_position(old, BTC, 2.0, 100.0)
        self.runner.start()
        self.addCleanup(self.runner.stop)
        new = Trades("B", self.log, at_start=lambda s: seen.append(s.position()))
        self.swap(new)
        self.runner.drain()

        self.assertEqual(seen, [2.0, 0.0, 0.0])
        self.assertEqual([entry[:2] for entry in self.log],
                         [("A", "start"), ("A", "started"), ("A", "stop"), ("A", "fill"),
                          ("A", "stopped"), ("B", "start"), ("B", "started"), ("B", "trade")])

    def test_a_kept_event_has_the_ctx_of_its_moment(self) -> None:
        seen = []

        class Reads(Trades):
            def on_trade(self, ctx, trade) -> None:
                seen.append((trade.price, ctx.last_trade_price, ctx.position))
                now.append((self.last_price(), self.position()))

        now: list = []
        orders = []

        def buy_and_fill(strategy: Orders) -> None:
            order = strategy.limit_buy(100.0, 1.0)
            orders.append(order)
            self.bring(lambda: self.trade(101.0),
                       lambda: self.runner.on_order_event(order, BTC, "buy", "FILLED", "limit",
                                                          1.0, 100.0),
                       lambda: self.trade(102.0))

        self.begin(Trades("A", self.log, at_stop=buy_and_fill))
        self.swap(Reads("B", self.log))
        self.runner.drain()

        self.assertEqual(self.heard("fill"), [("A", "fill", orders[0])])
        self.assertEqual(seen, [(101.0, 101.0, 0.0), (102.0, 102.0, 1.0)])
        self.assertEqual(now, [(102.0, 1.0)] * 2, "self.last_price() is the current one")

    def test_drain_waits_for_the_kept_events(self) -> None:
        drained = threading.Event()

        def drain() -> None:
            self.runner.drain()
            self.log.append(("", "drained"))
            drained.set()

        def at_start(strategy: Orders) -> None:
            self.bring(*self.trades(101.0, 102.0, 103.0))
            self.draining = self.spawn(drain)
            drained.wait(GRACE)

        self.begin(Trades("A", self.log))
        self.swap(Trades("B", self.log, at_start=at_start,
                         at_trade=lambda strategy, price: drained.wait(GRACE)))
        self.finish(self.draining)

        self.assertEqual(self.heard("started", "trade", "drained"),
                         [("A", "started"), ("B", "started"), ("B", "trade", 101.0),
                          ("B", "trade", 102.0), ("B", "trade", 103.0), ("", "drained")])

    def stop(self) -> None:
        self.runner.stop()
        self.log.append(("", "returned"))

    def test_stop_drops_what_is_kept(self) -> None:
        def at_start(strategy: Orders) -> None:
            self.bring(lambda: [self.trade(100.0 + i) for i in range(300)])
            self.stopping = self.spawn(self.stop)
            self.over.wait(GRACE)

        self.runner.add_strategy(Trades("A", self.log))
        self.runner.start()
        self.swap(Trades("B", self.log, at_start=at_start,
                         at_trade=lambda strategy, price: self.over.wait(0.01)))
        self.finish(self.stopping)
        self.over.wait(GRACE)
        self.assertLess(self.count("trade"), 300)
        self.assertEqual(self.log[-3:], [("B", "stop"), ("B", "stopped"), ("", "returned")])

    def stop_during_a_swap(self, **hooks: str) -> None:
        """on_stop is the last callback, and nobody is started after it."""
        stopping: list[threading.Thread] = []

        def stop_meanwhile(strategy: Orders) -> None:
            if not stopping:
                stopping.append(self.spawn(self.stop))
                stopping[0].join(GRACE)

        a, b = (Trades(name, self.log, **({hooks[name]: stop_meanwhile} if name in hooks else {}))
                for name in "AB")
        self.runner.add_strategy(a)
        self.runner.start()
        self.swap(b)
        self.finish(stopping[0])
        self.assertEqual(self.log, [
            ("A", "start"), ("A", "started"), ("A", "stop"), ("A", "stopped"),
            ("B", "start"), ("B", "started"), ("B", "stop"), ("B", "stopped"), ("", "returned")])

    def test_stop_waits_for_the_on_stop_of_a_swap(self) -> None:
        self.stop_during_a_swap(A="at_stop")

    def test_stop_waits_for_the_on_start_of_a_swap(self) -> None:
        self.stop_during_a_swap(B="at_start")

    def test_stop_waits_for_the_swap_that_follows_at_once(self) -> None:
        stopping: list[threading.Thread] = []

        def stop_meanwhile(strategy: Orders) -> None:
            stopping.append(self.spawn(self.stop))
            stopping[0].join(GRACE)

        b = Trades("B", self.log, at_start=stop_meanwhile, at_stop=lambda s: self.over.wait(GRACE))
        c = Trades("C", self.log)

        def swap_twice() -> None:
            self.runner.replace_strategy(0, b)
            # stop() finds the first swap over, and this thread still has the GIL.
            begun = time.perf_counter()
            while time.perf_counter() < begun + 0.01:
                pass
            self.runner.replace_strategy(0, c)

        self.addCleanup(sys.setswitchinterval, sys.getswitchinterval())
        sys.setswitchinterval(LIMIT)
        self.runner.add_strategy(Trades("A", self.log))
        self.runner.start()
        self.finish(self.spawn(swap_twice))
        self.finish(stopping[0])
        self.assertEqual(self.log, [
            *((name, what) for name in "ABC" for what in ("start", "started", "stop", "stopped")),
            ("", "returned")])

    def test_a_swap_during_the_last_on_stop(self) -> None:
        self.runner.add_strategy(Trades("A", self.log,
                                        at_stop=lambda s: self.swap(Trades("B", self.log))))
        self.runner.start()
        self.finish(self.spawn(self.stop))
        self.assertEqual(self.log, [("A", "start"), ("A", "started"), ("A", "stop"),
                                    ("A", "stopped"), ("", "returned")])
        self.runner.start()
        self.runner.stop()
        self.assertEqual(self.heard("start", "stop")[2:], [("B", "start"), ("B", "stop")])

    def test_a_swap_outside_a_run_starts_nobody(self) -> None:
        """start() does, once."""
        self.runner.add_strategy(Trades("A", self.log))
        self.swap(Trades("B", self.log))
        self.assertEqual(self.log, [])
        self.begin_again("B", 101.0)
        self.swap(Trades("C", self.log))
        self.assertEqual(self.log, [])
        self.begin_again("C", 102.0)

    def begin_again(self, name: str, price: float) -> None:
        self.runner.start()
        self.trade(price)
        self.runner.drain()
        self.runner.stop()
        self.assertEqual(self.heard("start", "trade", "stop"),
                         [(name, "start"), (name, "trade", price), (name, "stop")])
        self.log.clear()

    def test_the_new_strategy_stops_the_runner_as_it_starts(self) -> None:
        self.runner.add_strategy(Trades("A", self.log))
        self.runner.start()
        self.swap(Trades("B", self.log, at_start=lambda strategy: self.runner.stop()))
        self.assertEqual(self.heard("start", "started", "stop"),
                         [("A", "start"), ("A", "started"), ("A", "stop"), ("B", "start"),
                          ("B", "stop"), ("B", "started")])
        self.log.clear()
        self.swap(Trades("C", self.log))
        self.assertEqual(self.log, [])

    def test_a_stop_and_a_swap_at_once(self) -> None:
        """Whichever comes first, everyone who is started is stopped once, and nobody after stop()."""
        self.runner.add_strategy(Trades("A", self.log))
        for i in range(100):
            self.runner.start()
            both = threading.Barrier(2)

            def swap() -> None:
                both.wait(LIMIT)
                self.runner.replace_strategy(0, Trades(str(i), self.log))

            def stop() -> None:
                both.wait(LIMIT)
                self.stop()

            for thread in (self.spawn(swap), self.spawn(stop)):
                self.finish(thread)
            names = [entry[0] for entry in self.log if entry[1] == "start"]
            self.assertEqual(self.log, [
                *((name, what) for name in names
                  for what in ("start", "started", "stop", "stopped")), ("", "returned")])
            self.assertIn(len(names), (1, 2))
            self.log.clear()

    def test_stop_during_the_delivery_lets_nothing_come_later(self) -> None:
        stopping = threading.Event()
        kept = [100.0 + i for i in range(300)]

        def at_trade(strategy: Trades, price: float) -> None:
            self.wait(stopping)
            self.over.wait(0.001)

        def bring(strategy: Orders) -> None:
            self.bring(lambda: [self.trade(price) for price in kept])

        self.runner.add_strategy(Trades("A", self.log, at_stop=bring))
        self.runner.start()
        self.swap(Trades("B", self.log, at_trade=at_trade))
        self.until(lambda: self.count("trade") > 0)

        def stop() -> None:
            stopping.set()
            self.runner.stop()
            self.log.append(("", "returned"))

        self.finish(self.spawn(stop))
        threading.Event().wait(GRACE)
        seen = self.heard("trade")
        self.assertEqual(seen, [("B", "trade", price) for price in kept[:len(seen)]])
        self.assertEqual(self.log[-3:], [("B", "stop"), ("B", "stopped"), ("", "returned")])

    def test_a_swap_from_another_thread_is_refused_until_the_first_is_over(self) -> None:
        errors = []

        def second() -> None:
            try:
                self.runner.replace_strategy(0, Trades("C", self.log))
            except lrvx.LrvxError as error:
                errors.append(error)

        def during(strategy: Orders) -> None:
            self.finish(self.spawn(second))

        def at_stop(strategy: Orders) -> None:
            during(strategy)
            self.bring(lambda: self.trade(101.0))

        self.begin(Trades("A", self.log, at_stop=at_stop))
        self.swap(Trades("B", self.log, at_start=during))
        self.assertEqual([error.code for error in errors], ["E_VAL_002"] * 2)
        self.assertIn("replace_strategy", str(errors[0]))
        self.runner.drain()
        self.swap(Trades("D", self.log))
        self.bring(lambda: self.trade(102.0))

        self.assertEqual(self.heard("start", "stop", "trade"),
                         [("A", "start"), ("A", "stop"), ("B", "start"), ("B", "trade", 101.0),
                          ("B", "stop"), ("D", "start"), ("D", "trade", 102.0)])

    def test_a_swap_inside_on_start(self) -> None:
        def again(strategy: Orders) -> None:
            self.bring(lambda: self.trade(102.0))
            self.runner.replace_strategy(0, Trades("C", self.log, at_start=third))
            self.bring(lambda: self.trade(104.0))
            self.runner.replace_strategy(0, Trades("D", self.log))
            self.bring(lambda: self.trade(105.0))

        def third(strategy: Orders) -> None:
            self.bring(lambda: self.trade(103.0))

        self.begin(Trades("A", self.log, at_stop=lambda s: self.bring(*self.trades(101.0))))
        self.swap(Trades("B", self.log, at_start=again))
        self.runner.drain()

        self.assertEqual(self.heard("start", "started", "stop", "stopped", "trade"),
                         [("A", "start"), ("A", "started"), ("A", "stop"), ("A", "stopped"),
                          ("B", "start"), ("B", "stop"), ("B", "stopped"),
                          ("C", "start"), ("C", "started"), ("C", "stop"), ("C", "stopped"),
                          ("D", "start"), ("D", "started"), ("B", "started"),
                          *(("D", "trade", 100.0 + i) for i in range(1, 6))])

    def test_a_swap_inside_the_on_stop_of_a_swap_is_refused(self) -> None:
        errors = []

        def at_stop(strategy: Orders) -> None:
            try:
                self.runner.replace_strategy(0, Trades("C", self.log))
            except lrvx.LrvxError as error:
                errors.append((error.code, "on_stop" in str(error)))

        self.begin(Trades("A", self.log, at_stop=at_stop))
        self.swap(Trades("B", self.log))
        self.bring(*self.trades(101.0))
        self.swap(Trades("D", self.log))

        self.assertEqual(errors, [("E_VAL_002", True)])
        self.assertEqual(self.heard("start", "started", "stop", "stopped", "trade"),
                         [("A", "start"), ("A", "started"), ("A", "stop"), ("A", "stopped"),
                          ("B", "start"), ("B", "started"), ("B", "trade", 101.0),
                          ("B", "stop"), ("B", "stopped"), ("D", "start"), ("D", "started")])

    def test_a_swap_inside_the_on_start_of_the_run(self) -> None:
        def swap(strategy: Orders) -> None:
            self.runner.replace_strategy(0, Trades("B", self.log))

        self.begin(Trades("A", self.log, at_start=swap))
        self.assertEqual(self.log, [("A", "start"), ("A", "stop"), ("A", "stopped"),
                                    ("B", "start"), ("B", "started"), ("A", "started")])

    def test_a_swap_inside_a_handler(self) -> None:
        def swap(strategy: Trades, price: float) -> None:
            self.runner.replace_strategy(0, Trades("B", self.log))
            self.log.append(("A", "handler over"))

        self.begin(Trades("A", self.log, at_trade=swap))
        self.bring(*self.trades(101.0, 102.0, 103.0))

        self.assertEqual(self.heard("start", "stop", "trade", "handler over"),
                         [("A", "start"), ("A", "trade", 101.0), ("A", "stop"), ("B", "start"),
                          ("A", "handler over"), ("B", "trade", 102.0), ("B", "trade", 103.0)])

    def test_the_old_strategy_finishes_a_handler_that_was_running(self) -> None:
        running, over = threading.Event(), threading.Event()

        def hold(strategy: Trades, price: float) -> None:
            running.set()
            self.wait(over)
            self.log.append(("A", "handler over"))

        self.begin(Trades("A", self.log, at_trade=hold))
        feeding = self.spawn(self.trade, 101.0)
        self.wait(running)
        self.swap(Trades("B", self.log))
        over.set()
        self.finish(feeding)
        self.bring(lambda: self.trade(102.0))

        self.assertEqual(self.log, [
            ("A", "start"), ("A", "started"), ("A", "trade", 101.0), ("A", "stop"),
            ("A", "stopped"), ("B", "start"), ("B", "started"), ("A", "handler over"),
            ("B", "trade", 102.0), ("B", "order", 1)])

    def test_a_second_swap_during_the_delivery(self) -> None:
        """The strategy that is replaced again has one kept event in hand. It is let go before
        the second swap is over, or after it."""
        for early in (True, False):
            with self.subTest(early=early):
                self.log.clear()
                self.reports = 0
                holding, over = threading.Event(), threading.Event()

                def hold(strategy: Trades, price: float) -> None:
                    holding.set()
                    self.wait(over)
                    self.log.append(("B", "handler over"))

                def at_start(strategy: Orders) -> None:
                    if early:
                        over.set()
                        self.until(lambda: self.count("handler over") == 1)

                kept = [101.0, 102.0, 103.0, 104.0]
                old = Trades("A", self.log, at_stop=lambda s: self.bring(*self.trades(*kept)))
                if early:
                    self.begin(old)
                else:
                    self.swap(old)
                self.swap(Trades("B", self.log, at_trade=hold))
                self.wait(holding)
                self.swap(Trades("C", self.log, at_start=at_start))
                over.set()
                self.runner.drain()

                self.assertEqual(self.heard("trade"), [
                    ("B", "trade", 101.0), *(("C", "trade", price) for price in kept[1:])])
                self.assertLess(self.log.index(("C", "started")),
                                self.log.index(("C", "trade", 102.0)))

    def test_a_second_swap_before_the_first_kept_event_is_handed_over(self) -> None:
        """An order event in progress holds the symbol, so the delivery cannot begin."""
        holding, over = threading.Event(), threading.Event()

        class Holds(Trades):
            def on_fill(self, ctx, event) -> None:
                holding.set()
                over.wait(LIMIT)

        def at_start(strategy: Orders) -> None:
            self.bring(*self.trades(101.0, 102.0, 103.0))
            self.reporting = self.spawn(self.runner.on_order_event, 9, BTC, "buy", "FILLED",
                                        "limit", 1.0, 100.0)
            self.wait(holding)

        def release(strategy: Orders) -> None:
            over.set()
            self.finish(self.reporting)
            self.bring(lambda: self.trade(104.0))

        self.begin(Trades("A", self.log))
        self.swap(Holds("B", self.log, at_start=at_start))
        self.swap(Trades("C", self.log, at_start=release))
        self.runner.drain()

        self.assertEqual(self.heard("started", "trade"), [
            ("A", "started"), ("B", "started"), ("C", "started"),
            *(("C", "trade", 100.0 + i) for i in range(1, 5))])

    def test_the_caller_may_hold_a_lock_that_the_handlers_take(self) -> None:
        lock = threading.Lock()

        def locked(strategy: Trades, price: float) -> None:
            with lock:
                self.log.append(("B", "locked"))

        def swap() -> None:
            with lock:
                self.runner.replace_strategy(0, Trades("B", self.log, at_trade=locked))
                self.log.append(("", "returned"))

        self.begin(Trades("A", self.log, at_stop=lambda s: self.bring(*self.trades(101.0, 102.0))))
        self.finish(self.spawn(swap))
        self.runner.drain()

        self.assertEqual(self.heard("trade", "locked"),
                         [("B", "trade", 101.0), ("B", "locked"),
                          ("B", "trade", 102.0), ("B", "locked")])
        self.assertLess(self.log.index(("", "returned")), self.log.index(("B", "locked")))

    def test_a_handler_assigned_in_on_start(self) -> None:
        """Events of its kind came before the assignment."""
        def assign(strategy: Orders) -> None:
            self.bring(lambda: self.trade(102.0),
                       lambda: self.runner.on_order_event(9, BTC, "buy", "FILLED", "limit",
                                                          1.0, 100.0))
            strategy.on_trade = lambda ctx, trade: self.log.append(("B", "trade", trade.price))
            strategy.on_fill = lambda ctx, event: self.log.append(("B", "fill", event.order_id))

        class NoFill(Orders):
            on_fill = lrvx.Strategy.on_fill

        self.begin(Trades("A", self.log, at_stop=lambda s: self.bring(*self.trades(101.0))))
        self.swap(NoFill("B", self.log, at_start=assign))
        self.bring(lambda: self.trade(103.0),
                   lambda: self.runner.on_order_event(10, BTC, "buy", "FILLED", "limit",
                                                      1.0, 100.0))
        self.runner.drain()

        self.assertEqual(self.heard("trade"), [("B", "trade", 100.0 + i) for i in range(1, 4)])
        self.assertEqual(self.heard("fill"), [("B", "fill", 10)])

    def test_strategies_with_and_without_a_handler(self) -> None:
        """What the runner knows of one strategy's handlers says nothing of the next one's."""
        def bar(close: float) -> Callable:
            return lambda: self.runner.on_bar(BTC, close, close, close, close)

        def during(first: float) -> Callable:
            return lambda s: self.bring(bar(first), *self.trades(first + 1))

        self.begin(Trades("A", self.log, at_stop=during(110.0)))
        self.bring(bar(100.0))
        self.swap(Everything("B", self.log, at_stop=during(120.0)))
        self.runner.drain()
        self.swap(Trades("C", self.log, at_stop=during(130.0)))
        self.runner.drain()
        self.swap(Everything("D", self.log))
        self.bring(bar(140.0))

        self.assertEqual(self.heard("bar", "trade"), [
            ("B", "bar", 110.0), ("B", "trade", 111.0), ("C", "trade", 121.0),
            ("D", "bar", 130.0), ("D", "trade", 131.0), ("D", "bar", 140.0)])

    def test_nothing_is_lost_over_many_swaps(self) -> None:
        """Two threads bring trades of a symbol each while the strategy is replaced."""
        per_symbol = 300
        halfway = threading.Event()

        def feed(symbol: int) -> None:
            for i in range(per_symbol):
                self.trade(symbol * 1000.0 + i, symbol)
                if i == per_symbol // 2:
                    halfway.set()

        self.begin(Trades("0", self.log))
        feeding = [self.spawn(feed, symbol) for symbol in (BTC, ETH)]
        swaps = 0
        while swaps < 20 or not halfway.is_set():
            swaps += 1
            self.swap(Trades(str(swaps), self.log))
        for thread in feeding:
            self.finish(thread)
        self.runner.drain()

        for symbol in (BTC, ETH):
            prices = [entry[2] for entry in self.heard("trade") if entry[2] // 1000 == symbol]
            self.assertEqual(prices, [symbol * 1000.0 + i for i in range(per_symbol)])
        started = set()
        for name, what, *_ in self.log:
            if what == "started":
                started.add(name)
            elif what == "trade":
                self.assertIn(name, started)


class SynchronousSwapTests(SwapEvents, unittest.TestCase):
    def test_a_feeding_thread_waits_for_the_delivery(self) -> None:
        """For a second, so that a fast feed does not outrun a slow handler for good."""
        took = []
        brought = threading.Event()

        def feed() -> None:
            begun = time.monotonic()
            self.trade(102.0, ETH)
            took.append(time.monotonic() - begun)
            brought.set()

        def at_trade(strategy: Trades, price: float) -> None:
            if price == 101.0:
                self.spawn(feed)
                self.wait(brought)

        self.begin(Trades("A", self.log, at_stop=lambda s: self.bring(*self.trades(101.0))))
        self.swap(Trades("B", self.log, at_trade=at_trade))
        self.until(lambda: self.count("trade") == 2)
        self.assertGreater(took[0], 0.9)
        self.assertLess(took[0], LIMIT / 2, "the delivery waits for this thread")


class ThreadedSwapTests(SwapEvents, unittest.TestCase):
    threaded = True


if __name__ == "__main__":
    unittest.main()
