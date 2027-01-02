"""BacktestRunner(strategy_time="receive"): the strategy is behind the exchange."""
from __future__ import annotations

import gc
import sys
import tempfile
import threading
import unittest
import weakref
from pathlib import Path

import numpy as np

REPO_ROOT = Path(__file__).resolve().parents[2]
for cand in ("build/python", "build-py312/python"):
    p = REPO_ROOT / cand
    if p.is_dir():
        sys.path.insert(0, str(p))
        break

import lrvx  # noqa: E402
from lrvx import latency_models as lm  # noqa: E402

MS = 1_000_000
SEC = 1000 * MS
T0 = 1_767_225_600 * SEC
SNAPSHOT = 0
LEVEL = np.dtype([("price_raw", np.int64), ("qty_raw", np.int64), ("side", np.uint8)])
BINANCE, BYBIT, BEAT = 1, 2, 3


def ms(value):
    return round(value * MS)


def constant(feed, order, fill):
    return lm.ConstantLatency(ms(feed), ms(order), ms(fill))


# The exchange whose records are never late tells a strategy what time it is.
AT_ONCE = constant(0, 0, 0)


def registry():
    reg = lrvx.SymbolRegistry()
    for exchange in ("binance", "bybit", "beat"):
        reg.add_symbol(exchange, "BTCUSDT", tick_size=0.01)
    return reg


class Tape:
    """Records at milliseconds of their exchange, received `delay` ms later."""

    def __init__(self, folder, delay):
        self.writer = lrvx.DataWriter(folder)
        self.delay = delay
        self.count = 0

    def times(self, at, delay):
        self.count += 1
        at = T0 + ms(at)
        return at, at + ms(self.delay if delay is None else delay)

    def book(self, at, symbol, bid, ask, delay=None):
        sides = [np.array([(ms(price * 100), ms(500), 0)], LEVEL) for price in (bid, ask)]
        assert self.writer.write_book(*self.times(at, delay), self.count, symbol, bids=sides[0],
                                      asks=sides[1], update_type=SNAPSHOT)

    def trade(self, at, symbol, price, delay=None):
        times = self.times(at, delay)
        assert self.writer.write_trade(*times, price, 1.0, self.count, symbol, 1)


def moments(write, until=300, every=1):
    """The writes of a tape by time, {ms: write(tape)}, with a beat each ms."""
    def fill(tape):
        at = {beat - 0.25: lambda t, b=beat: t.trade(b - 0.25, BEAT, 1.0, delay=0)
              for beat in range(0, until, every)}
        for when in sorted([*write, *at]):
            (write.get(when) or at[when])(tape)
    return fill


def run(strategy, write, delay=0, stack=None, **settings):
    """The runner and the stats of a run over a tape that write(Tape) filled."""
    runner = lrvx.BacktestRunner(registry(), 0.0, 10_000.0, **settings)
    runner.set_strategy(strategy)
    if stack is not None:
        runner.set_venue_stack(stack)
    with tempfile.TemporaryDirectory() as folder:
        tape = Tape(folder, delay)
        write(tape)
        tape.writer.close()
        return runner, runner.run_tape(folder)


class Notes(lrvx.Strategy):
    """Notes what it heard and at which ms, and calls act(strategy, what) for it."""

    def __init__(self, act=lambda *_: None):
        super().__init__([BINANCE, BYBIT, BEAT])
        self.act = act
        self.ms = 0
        self.log = []

    def hear(self, what, *more):
        self.log.append((self.ms, what, *more))
        self.act(self, what)

    def on_trade(self, ctx, trade):
        if trade.symbol == BEAT:
            # Between this beat and the next one.
            self.ms = (trade.exchange_ts_ns - T0) // MS + 1
        else:
            self.hear(f"trade {trade.symbol}", trade.price)

    def on_book_update(self, ctx):
        self.hear(f"book {ctx.symbol_id}", ctx.best_bid, ctx.best_ask)

    def on_order_update(self, ctx, event):
        self.hear(event.status)

    def on_fill(self, ctx, event):
        self.hear("fill", event.fill_price, self.position(BYBIT))

    def when(self, what):
        return [entry[0] for entry in self.log if entry[1] == what]


def quote_then_cancel(strategy, what):
    """A bid on bybit at its first book, taken back when binance falls."""
    if what == "book 2":
        strategy.order = strategy.limit_buy(99.0, 1.0, BYBIT)
    elif what == "trade 1":
        strategy.cancel_order(strategy.order)


def jump(tape):
    """Binance falls at 200, and the bid on bybit is taken at 280."""
    moments({0: lambda t: t.book(0, BYBIT, 99.5, 100.5),
             200: lambda t: t.trade(200, BINANCE, 98.0),
             280: lambda t: t.trade(280, BYBIT, 98.0)}, until=420)(tape)


def both(feed, order, fill):
    return {"binance": constant(feed, order, fill), "bybit": constant(feed, order, fill),
            "beat": AT_ONCE}


class JumpTests(unittest.TestCase):
    """Seen at 52, taken at 80, the cancel is there at 102, the strategy knows at 130."""

    def check(self, latency, delay=0, known=330):
        strategy = Notes(quote_then_cancel)
        _, stats = run(strategy, jump, delay, strategy_time="receive", latency=latency)
        self.assertEqual(strategy.when("trade 1"), [252])
        self.assertEqual(strategy.when("PENDING_CANCEL"), [252])
        self.assertEqual([entry for entry in strategy.log if entry[1] == "fill"],
                         [(known, "fill", 99.0, 1.0)])
        self.assertEqual(strategy.when("CANCELED"), [])
        self.assertEqual(strategy.when("trade 2"), [332])
        fills = {name: one["fills_during_cancel"] for name, one in stats["delays"].items()}
        self.assertEqual(fills, {"binance": 0, "bybit": 1, "beat": 0})
        return stats["delays"]

    def test_a_model_for_each_exchange(self):
        delays = self.check(both(52, 50, 50))
        self.assertEqual(delays["binance"], {
            "records": 1, "typical_delay_ns": ms(52), "worst_1pct_delay_ns": ms(52),
            "smallest_delay_ns": ms(52), "early_records": 0, "fills_during_cancel": 0})
        self.assertEqual(delays["bybit"]["records"], 2)

    def test_the_same_from_the_tape(self):
        # Of a recorder whose clock is 84 ms behind.
        # The report takes as long as the last book of the exchange did: 52 ms.
        recorded = lm.RecordedLatency(order_ns=ms(50), clock_offset_ns=ms(84))
        delays = self.check({"binance": recorded, "bybit": recorded, "beat": AT_ONCE},
                            delay=-32, known=332)
        self.assertEqual(delays["binance"]["typical_delay_ns"], ms(52))

    def test_without_it_the_cancel_is_in_time(self):
        strategy = Notes(quote_then_cancel)
        _, stats = run(strategy, jump)
        self.assertEqual(strategy.when("CANCELED"), [200])
        self.assertEqual(strategy.when("fill"), [])
        self.assertNotIn("delays", stats)


    def test_a_model_of_ones_own(self):
        class Mine(lm.LatencyModel):
            def __init__(self):
                super().__init__()
                self.asked = {"feed": 0, "order": 0, "fill": 0}

            def feed_delay(self):
                self.asked["feed"] += 1
                return ms(52)

            def order_delay(self):
                self.asked["order"] += 1
                return ms(50)

            def fill_delay(self):
                self.asked["fill"] += 1
                return ms(50)

        mine = Mine()
        self.check({"binance": mine, "bybit": mine, "beat": AT_ONCE})
        # Three records; the order and its cancel; that it was accepted, its fill,
        # and the answer to the cancel.
        self.assertEqual(mine.asked, {"feed": 3, "order": 2, "fill": 3})


# Orders of every kind by the number of the trade they are sent at.
PLAN = {
    1: [("limit_buy", 99.0), ("limit_sell", 103.0)],
    3: [("cancel", 0), ("limit_buy", 98.5)],
    5: [("market_buy",)],
    6: [("modify", 1, 101.5), ("limit_buy", 97.5)],
    9: [("market_sell",), ("cancel_all",)],
    12: [("limit_buy", 99.0), ("stop_market", "sell", 97.0)],
    16: [("limit_sell", 100.5)],
}
MIDS = [100.0, 100.5, 101.0, 100.0, 98.0, 99.0, 97.0, 99.0, 100.0, 102.0,
        101.0, 103.0, 100.0, 98.0, 96.0, 99.0, 101.0, 100.0, 97.0, 100.0]


class Planned(lrvx.Strategy):
    def __init__(self):
        super().__init__([BYBIT])
        self.sent = []
        self.trades = 0
        self.log = []

    def on_trade(self, ctx, trade):
        self.trades += 1
        for name, *args in PLAN.get(self.trades, ()):
            if name.startswith("limit"):
                self.sent.append(getattr(self, name)(args[0], 1.0))
            elif name.startswith("market"):
                self.sent.append(getattr(self, name)(1.0))
            elif name == "stop_market":
                self.sent.append(self.stop_market(*args, 1.0))
            elif name == "cancel":
                self.cancel_order(self.sent[args[0]])
            elif name == "modify":
                self.modify_order(self.sent[args[0]], args[1], 1.0)
            else:
                self.cancel_all_orders()

    def on_order_update(self, ctx, event):
        self.log.append((self.trades, event.order_id, event.status, event.exchange_ts_ns))

    def on_fill(self, ctx, event):
        self.log.append((self.trades, event.order_id, event.status, event.exchange_ts_ns,
                         event.fill_price, event.fill_qty, self.position()))


def planned_tape(tape):
    for i, mid in enumerate(MIDS):
        tape.trade(100 * i, BYBIT, mid)
        tape.book(100 * i + 30, BYBIT, mid - 0.1, mid + 0.4)
        tape.book(100 * i + 60, BYBIT, mid - 0.25, mid + 0.25)


def planned(**settings):
    strategy = Planned()
    runner, stats = run(strategy, planned_tape, **settings)
    stats.pop("delays", None)
    # Not their time: without it a request waits for the next record of the tape.
    fills = [(*entry[1:3], *entry[4:6]) for entry in strategy.log if len(entry) == 7]
    return strategy.log, fills, stats, runner.trades()


class SameRunTests(unittest.TestCase):
    def test_delays_of_zero_are_the_run_without_it(self):
        plain = planned()
        self.assertGreater(len(plain[1]), 4)
        zero = planned(strategy_time="receive", latency=AT_ONCE)
        self.assertEqual(zero[:3], plain[:3])
        for name, column in plain[3].items():
            np.testing.assert_array_equal(zero[3][name], column)

    def test_feed_and_order_delay_together_are_an_order_delay_of_their_sum(self):
        # 20.5 and 15.25 ms: no record is at the moment a request lands.
        sum_ = planned(latency=constant(0, 35.75, 0))
        apart = planned(strategy_time="receive", latency=constant(20.5, 15.25, 30))
        self.assertGreater(len(sum_[1]), 4)
        self.assertNotEqual(sum_[1], planned()[1])
        self.assertEqual(apart[1], sum_[1])
        self.assertEqual(apart[2], sum_[2])

    def test_one_model_is_for_every_exchange(self):
        strategy = Notes()
        _, stats = run(strategy, jump, strategy_time="receive", latency=constant(40, 0, 0))
        self.assertEqual({name: one["typical_delay_ns"] for name, one in stats["delays"].items()},
                         {"binance": ms(40), "bybit": ms(40), "beat": ms(40)})


def answer_of(read):
    try:
        read()
        return "read"
    except lrvx.LrvxError as error:
        return error.code


class RunnerTests(unittest.TestCase):
    """The fills of the runner are those of the exchange."""

    def play(self, **settings):
        runner = lrvx.BacktestRunner(registry(), 0.0, 10_000.0, **settings)
        answers = []

        def act(strategy, what):
            quote_then_cancel(strategy, what)
            answers.append(answer_of(runner.session_fills))
            answers.append(answer_of(runner.session_fills_list))

        runner.set_strategy(Notes(act))
        with tempfile.TemporaryDirectory() as folder:
            tape = Tape(folder, 0)
            jump(tape)
            tape.writer.close()
            runner.run_tape(folder)
        return runner, answers

    def test_they_cannot_be_read_during_the_run(self):
        runner, answers = self.play(strategy_time="receive", latency=both(52, 50, 50))
        self.assertEqual(set(answers), {"E_RUN_005"})
        self.assertEqual(len(runner.session_fills()), 1)
        self.assertEqual(len(runner.session_fills_list()), 1)

    def test_they_can_without_receive_time(self):
        _, answers = self.play()
        self.assertEqual(set(answers), {"read"})


class StackTests(unittest.TestCase):
    """The stack is the exchange: during the run it is ahead of the strategy."""

    READS = {
        "executor": [lambda e: e.fills_list(), lambda e: e.fill_count],
        "account": [lambda a: a.equity(), lambda a: a.position_count(),
                    lambda a: a.total_unrealised_pnl()],
        "liquidation": [lambda q: q.liquidations_count()],
        "fees": [lambda f: f.rolling_notional_30d()],
    }

    def play(self, **settings):
        stack = lrvx.VenueStack.binance_um_futures(account_id=7, equity=10_000.0)
        other = lrvx.VenueStack.binance_um_futures(account_id=8, equity=5.0)
        kept = {part: getattr(stack, part)() for part in self.READS}
        # Looked up before the run, and through the class.
        methods = [kept["account"].equity, kept["executor"].fills_list,
                   lambda: lrvx.Account.equity(kept["account"])]
        answers = []

        def act(strategy, what):
            quote_then_cancel(strategy, what)
            self.assertEqual(other.account().equity(), 5.0)
            answers.extend(map(answer_of, methods))
            for part, reads in self.READS.items():
                for of in (kept[part], getattr(stack, part)()):
                    answers.extend(answer_of(lambda: read(of)) for read in reads)

        strategy = Notes(act)
        _, stats = run(strategy, jump, stack=stack, **settings)
        self.assertEqual(kept["executor"].fill_count, len(strategy.when("fill")))
        self.assertEqual(stack.account().position_count(), len(strategy.when("fill")))
        self.assertTrue(answers)
        return strategy, answers

    def test_it_cannot_be_read_during_the_run(self):
        strategy, answers = self.play(strategy_time="receive", latency=both(52, 50, 50))
        self.assertEqual(strategy.when("fill"), [330])
        self.assertEqual(set(answers), {"E_RUN_005"})

    def test_it_can_without_receive_time(self):
        _, answers = self.play()
        self.assertEqual(set(answers), {"read"})

    def test_a_run_that_ends_gives_back_its_own_stack(self):
        # The first of two runs to begin is the first to end.
        first, second = (lrvx.VenueStack.binance_um_futures(account_id=i, equity=10_000.0)
                         for i in (1, 2))
        first_began, second_began, first_ended = (threading.Event() for _ in range(3))
        answers = {}

        def in_first(*_):
            first_began.set()
            self.assertTrue(second_began.wait(30))

        def in_second(*_):
            if not second_began.is_set():
                second_began.set()
                self.assertTrue(first_ended.wait(30))
                answers.update({"ended": answer_of(first.account().equity),
                                "running": answer_of(second.account().equity)})

        def play(act, stack):
            run(Notes(act), jump, stack=stack, strategy_time="receive", latency=both(52, 50, 50))

        def play_second():
            if first_began.wait(30):
                play(in_second, second)

        other = threading.Thread(target=play_second)
        other.start()
        play(in_first, first)
        first_ended.set()
        other.join()
        self.assertEqual(answers, {"ended": "read", "running": "E_RUN_005"})
        self.assertEqual(answer_of(second.account().equity), "read")

    def test_it_can_be_read_after_a_run_that_failed(self):
        stack = lrvx.VenueStack.binance_um_futures(account_id=7, equity=10_000.0)

        class Failing(lm.ConstantLatency):
            def feed_delay(self):
                raise KeyError("mine")

        with self.assertRaises(KeyError):
            run(Notes(), jump, stack=stack, strategy_time="receive", latency=Failing(0, 0, 0))
        self.assertEqual(stack.account().equity(), 10_000.0)


class RefusalTests(unittest.TestCase):
    def refused(self, kind, words, **settings):
        with self.assertRaisesRegex(kind, words):
            lrvx.BacktestRunner(registry(), **settings)

    def test_settings_that_do_not_go_together(self):
        model = constant(1, 1, 1)
        error = lrvx.LrvxError
        self.refused(error, "'exchange' or 'receive'; got 'later'", strategy_time="later")
        self.refused(error, "strategy_time='receive' needs latency", strategy_time="receive")
        self.refused(error, "strategy_time='receive' needs latency", strategy_time="receive",
                     latency={})
        self.refused(error, "a dict of latency models takes strategy_time='receive'",
                     latency={"bybit": model})
        self.refused(error, "RecordedLatency reads the delay", latency=lm.RecordedLatency(1))
        self.refused(TypeError, r"latency\['bybit'\] must be", strategy_time="receive",
                     latency={"bybit": 5})
        self.refused(TypeError, "keys of latency are the names", strategy_time="receive",
                     latency={2: model})
        self.refused(TypeError, "latency must be", strategy_time="receive", latency=5)

    def test_an_exchange_without_a_model(self):
        with self.assertRaisesRegex(Exception, "no latency model for the exchange 'bybit'.*"
                                               "'beat', 'binance'"):
            run(Notes(), jump, strategy_time="receive",
                latency={"binance": AT_ONCE, "beat": AT_ONCE})

    def test_a_tape_without_times_of_receipt(self):
        recorded = {"binance": AT_ONCE, "bybit": lm.RecordedLatency(1), "beat": AT_ONCE}
        with self.assertRaisesRegex(Exception, "bybit"):
            run(Notes(), jump, strategy_time="receive", latency=recorded)

    def test_a_clock_that_was_not_corrected(self):
        recorded = {"binance": AT_ONCE, "bybit": lm.RecordedLatency(1), "beat": AT_ONCE}
        with self.assertRaisesRegex(Exception, "clock_offset"):
            run(Notes(), jump, delay=-32, strategy_time="receive", latency=recorded)

    def test_other_ways_to_run(self):
        runner = lrvx.BacktestRunner(registry(), strategy_time="receive", latency=AT_ONCE)
        runner.set_strategy(Notes())
        ts = np.array([T0], np.int64)
        one = np.ones(1)
        for call in (lambda: runner.run_ohlcv(ts, one, "BTCUSDT"),
                     lambda: runner.run_bars(ts, ts + SEC, one, one, one, one, one, "BTCUSDT"),
                     lambda: runner.run_tape_bars("nowhere", interval_seconds=1),
                     lambda: runner.run_tape_bars_on_ticks("nowhere", interval_seconds=1),
                     lambda: runner.begin_session()):
            with self.assertRaisesRegex(lrvx.LrvxError, "is for run_tape and run_tapes"):
                call()

    def test_an_executor_of_ones_own(self):
        class Mine(lrvx.Executor):
            def submit(self, order):
                pass

        runner = lrvx.BacktestRunner(registry(), strategy_time="receive", latency=AT_ONCE)
        with self.assertRaisesRegex(lrvx.LrvxError, "set_executor: strategy_time='receive'"):
            runner.set_executor(Mine())


class ModelTests(unittest.TestCase):
    def test_recorded_latency(self):
        model = lrvx._lrvx.RecordedLatency(5, clock_offset_ns=-3)
        self.assertIs(type(model), lm.RecordedLatency)
        self.assertEqual((model.order_delay(), model.clock_offset_ns), (5, -3))
        self.assertEqual(lm.RecordedLatency(5).clock_offset_ns, 0)
        for method in (model.feed_delay, model.fill_delay):
            with self.assertRaises(Exception):
                method()
        with self.assertRaises(TypeError):
            type("Mine", (lm.RecordedLatency,), {})

    def test_an_error_of_a_model_is_the_error_of_the_run(self):
        for method in ("feed_delay", "order_delay", "fill_delay"):
            with self.subTest(method=method):
                def fail(self):
                    raise KeyError("mine")

                model = type("Failing", (lm.ConstantLatency,), {method: fail})(0, 0, 0)
                with self.assertRaisesRegex(KeyError, "mine"):
                    run(Notes(quote_then_cancel), jump, strategy_time="receive",
                        latency={"binance": AT_ONCE, "bybit": model, "beat": AT_ONCE})

    def test_the_runner_keeps_its_models(self):
        class Mine(lm.ConstantLatency):
            def feed_delay(self):
                return ms(7)

        model = Mine(0, 0, 0)
        gone = weakref.ref(model)
        latency = {"binance": model, "bybit": AT_ONCE, "beat": AT_ONCE}
        runner = lrvx.BacktestRunner(registry(), strategy_time="receive", latency=latency)
        strategy = Notes()
        runner.set_strategy(strategy)
        del model, latency
        gc.collect()
        with tempfile.TemporaryDirectory() as folder:
            tape = Tape(folder, 0)
            jump(tape)
            tape.writer.close()
            runner.run_tape(folder)
        self.assertEqual(strategy.when("trade 1"), [207])
        del runner, strategy
        gc.collect()
        self.assertIsNone(gone())


if __name__ == "__main__":
    unittest.main()
