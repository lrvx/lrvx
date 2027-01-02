"""The order delay of a latency model holds for cancels and replaces too."""
from __future__ import annotations

import sys
import tempfile
import unittest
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

SEC = 1_000_000_000
T0 = 1_767_225_600 * SEC

# The price of each step; orders are a buy below it or a sell above.
PRICES = [100.0, 100.0, 101.0, 100.0, 98.0, 99.0, 97.0, 99.0, 100.0, 102.0,
          101.0, 103.0, 100.0, 98.0, 96.0, 99.0, 101.0, 100.0, 97.0, 100.0]

# What the strategy does at a step: orders are named by the turn they were sent in.
PLAN = {
    0: [("buy", 99.0), ("buy", 96.5)],
    2: [("cancel", 0)],
    3: [("buy", 98.5), ("sell", 103.0)],
    5: [("modify", 1, 97.5), ("cancel", 2)],
    7: [("buy", 98.0), ("sell", 102.0)],
    8: [("modify", 3, 101.5), ("cancel_all",)],
    11: [("buy", 99.0), ("buy", 97.0), ("sell", 104.0)],
    12: [("cancel_all",)],
    13: [("buy", 95.0), ("cancel", 9)],
    15: [("sell", 101.0)],
    16: [("modify", 10, 100.5)],
}


class Planned(lrvx.Strategy):
    def __init__(self, symbols, plan):
        super().__init__(symbols)
        self.plan = plan
        self.step = 0
        self.sent = []
        self.log = []

    def act(self):
        actions = self.plan.get(self.step, ())
        self.step += 1
        for name, *args in actions:
            if name == "buy":
                self.sent.append(self.limit_buy(args[0], 1.0))
            elif name == "sell":
                self.sent.append(self.limit_sell(args[0], 1.0))
            elif name == "cancel":
                self.cancel_order(self.sent[args[0]])
            elif name == "modify":
                self.modify_order(self.sent[args[0]], args[1], 1.0)
            else:
                self.cancel_all_orders()

    def on_bar(self, ctx, bar):
        self.act()

    def on_trade(self, ctx, trade):
        self.act()

    def on_order_update(self, ctx, event):
        self.note("update", event)

    def on_fill(self, ctx, event):
        self.note("fill", event)

    def note(self, kind, event):
        self.log.append((self.step, kind, event.order_id, event.status, event.fill_qty,
                         event.fill_price, event.exchange_ts_ns, event.reject_reason))

    def statuses(self):
        return [entry[3] for entry in self.log if entry[1] == "update"]

    def fills(self):
        return [entry[5:7] for entry in self.log if entry[1] == "fill"]


def runner_for(plan, settings):
    registry = lrvx.SymbolRegistry()
    symbol = registry.add_symbol("test", "AAA", tick_size=0.01)
    strategy = Planned([int(symbol)], plan)
    runner = lrvx.BacktestRunner(registry, 0.0, 10_000.0, **settings)
    runner.set_strategy(strategy)
    return runner, strategy


def run_bars(runner, lows):
    """Bars of a second that open and close at 100 or at their low if that is higher."""
    low = np.asarray(lows, np.float64)
    top = np.maximum(low, 100.0)
    start = T0 + np.arange(len(low), dtype=np.int64) * SEC
    runner.run_bars(start_time_ns=start, end_time_ns=start + SEC, open=top, high=top, low=low,
                    close=top, volume=np.ones(len(low)), symbol="AAA")


def run_tape(runner, prices):
    n = len(prices)
    ts = T0 + np.arange(n, dtype=np.int64) * SEC
    with tempfile.TemporaryDirectory() as tape:
        writer = lrvx.DataWriter(tape)
        writer.write_trades(ts, ts, np.asarray(prices, np.float64), np.ones(n),
                            np.arange(1, n + 1, dtype=np.uint64), np.ones(n, np.uint32),
                            np.ones(n, np.uint8))
        writer.close()
        runner.run_tape(tape)


FEEDS = {"bars": run_bars, "tape": run_tape}


def play(feed, plan=PLAN, prices=PRICES, **settings):
    runner, strategy = runner_for(plan, settings)
    FEEDS[feed](runner, prices)
    return strategy


def acks(delay):
    return {"submit_ack_latency_ns": delay, "cancel_ack_latency_ns": delay,
            "replace_ack_latency_ns": delay}


class Counting(lm.ConstantLatency):
    def __init__(self, order_ns):
        super().__init__(0, order_ns, 0)
        self.calls = 0

    def order_delay(self):
        self.calls += 1
        return super().order_delay()


class InTurn(lm.ConstantLatency):
    def __init__(self, *answers):
        super().__init__(0, 0, 0)
        self.answers = iter(answers)

    def order_delay(self):
        return next(self.answers)


class OrderDelayTests(unittest.TestCase):
    def test_a_constant_delay_is_the_same_run_as_all_three_acks_of_that_length(self):
        for feed in FEEDS:
            seen = set()
            for delay in (1, SEC // 2, SEC, SEC + 1, 5 * SEC // 2):
                with self.subTest(feed=feed, delay=delay):
                    with_acks = play(feed, **acks(delay))
                    with_model = play(feed, latency=lm.ConstantLatency(0, delay, 0))
                    self.assertEqual(with_model.log, with_acks.log)
                    seen.update(with_acks.statuses())
                    self.assertTrue(with_acks.fills())
            self.assertLessEqual({"PENDING_CANCEL", "CANCELED", "REPLACED"}, seen)

    def test_a_delay_of_zero_is_the_run_without_a_model(self):
        for feed in FEEDS:
            with self.subTest(feed=feed):
                plain = play(feed)
                self.assertNotIn("PENDING_CANCEL", plain.statuses())
                self.assertEqual(play(feed, latency=lm.ConstantLatency(0, 0, 0)).log, plain.log)

    def test_each_request_asks_the_model_once(self):
        buys = [("buy", 90.0), ("buy", 89.0), ("buy", 88.0)]
        for feed in FEEDS:
            for name, request, calls in (
                ("nothing", [], 3),
                ("cancel", [("cancel", 0)], 4),
                ("cancel all", [("cancel_all",)], 4),
                ("replace", [("modify", 0, 91.0)], 4),
                ("two cancels", [("cancel", 0), ("cancel", 1)], 5),
            ):
                with self.subTest(feed=feed, request=name):
                    model = Counting(SEC // 2)
                    play(feed, plan={0: buys, 4: request}, prices=[100.0] * 8, latency=model)
                    self.assertEqual(model.calls, calls)

    def test_a_model_that_fails_in_a_request_fails_the_run_when_the_data_is_through(self):
        class FailsAfterTheSubmit(Counting):
            error = RuntimeError("no delay today")

            def order_delay(self):
                if super().order_delay() == 0 and self.calls > 1:
                    raise self.error
                return 0

        for feed in FEEDS:
            for request in (("cancel", 0), ("cancel_all",), ("modify", 0, 90.0)):
                with self.subTest(feed=feed, request=request[0]):
                    model = FailsAfterTheSubmit(0)
                    runner, strategy = runner_for({0: [("buy", 95.0)], 2: [request]},
                                                  {"latency": model})
                    with self.assertRaises(RuntimeError) as caught:
                        FEEDS[feed](runner, [100.0, 100.0, 100.0, 100.0, 94.0, 100.0])
                    self.assertIs(caught.exception, model.error)
                    self.assertEqual(model.calls, 2)
                    self.assertEqual(strategy.step, 6)
                    self.assertEqual([price for price, _ in strategy.fills()], [95.0])
                    for status in ("PENDING_CANCEL", "CANCELED", "REPLACE_SUBMITTED", "REPLACED"):
                        self.assertNotIn(status, strategy.statuses())

    def test_on_bars_a_cancel_loses_to_the_next_bar_only_when_it_takes_longer_than_a_bar(self):
        plan = {0: [("buy", 95.0)], 2: [("cancel", 0)]}
        lows = [100.0, 100.0, 100.0, 90.0, 100.0]

        def submit_at_once(delay):
            return play("bars", plan=plan, prices=lows, latency=InTurn(0, delay))

        for delay in (1, SEC):
            with self.subTest(delay=delay):
                run = submit_at_once(delay)
                self.assertEqual(run.fills(), [])
                self.assertEqual(run.statuses()[-2:], ["PENDING_CANCEL", "CANCELED"])
        late = submit_at_once(SEC + 1)
        self.assertEqual([price for price, _ in late.fills()], [95.0])
        self.assertNotIn("CANCELED", late.statuses())
        self.assertEqual(late.log[-1][-1], "late_cancel_after_fill")


if __name__ == "__main__":
    unittest.main()
