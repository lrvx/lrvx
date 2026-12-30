"""The orders of ``LrvxTradingEnv`` and of the live policy at a venue: which
are sent, at what price, which are canceled, and that both trade the same.

Run from repo root:
    PYTHONPATH=build/python python3 -m pytest python/tests/test_rl_orders.py
"""
from __future__ import annotations

import functools
import random
import sys
import tempfile
import unittest
import warnings
from pathlib import Path
from types import SimpleNamespace

import numpy as np

REPO_ROOT = Path(__file__).resolve().parents[2]
for cand in ("build/python", "build-py312/python"):
    p = REPO_ROOT / cand
    if p.is_dir():
        sys.path.insert(0, str(p))
        break

import lrvx  # noqa: E402
from lrvx.rl_env import (  # noqa: E402
    ActionDecoder,
    LrvxTradingEnv,
    ObservationBuilder,
    make_rl_policy,
)

SECOND = 1_000_000_000
GTC, IOC, POST_ONLY = 0.0, 1.0, 2.0
HOLD = [0.0, 0.0, 0.0]


def tape(prices, *, start=SECOND, step=SECOND, qty=1000.0):
    return [
        (start + step * i, float(price), qty, i % 2) for i, price in enumerate(prices)
    ]


def make_stack(equity=1e6):
    return lrvx.VenueStack.binance_um_futures(account_id=1, equity=equity)


def show_book(stack, registry, symbol, bid, ask):
    """The env replays trades only, so a book comes from a backtest on the
    same stack. The caller has to keep the runner as long as the stack."""
    dtype = [("price_raw", "<i8"), ("qty_raw", "<i8"), ("side", "u1")]
    bids, asks = (
        np.array([(round(price * 1e8), round(qty * 1e8), 0)], dtype=dtype)
        for price, qty in (bid, ask)
    )
    runner = lrvx.BacktestRunner(registry, 0.0, 1e6)
    runner.set_venue_stack(stack)
    strategy = lrvx.Strategy([symbol])
    runner.set_strategy(strategy)
    with tempfile.TemporaryDirectory() as folder:
        writer = lrvx.DataWriter(folder, 256, 0)
        writer.write_book(SECOND // 2, SECOND // 2, 1, symbol, True, bids=bids, asks=asks)
        writer.close()
        runner.run_tape(folder)
    return runner, strategy


def limited_stack(window_ns, capacity):
    """A venue that takes ``capacity`` orders and cancels in a window."""
    stack = make_stack()
    limit = lrvx.RateLimitPolicy()
    limit.add_bucket("orders", window_ns=int(window_ns), capacity=capacity)
    stack.executor().set_rate_limit_policy(limit)
    return stack


def outage_stack(kind, start_ns, duration_ns):
    """A venue that is partly or fully down for a while. Orders that rest
    there stay, and what is sent meanwhile waits for the end."""
    stack = make_stack()
    stack.venue().schedule_outage_ex(
        int(start_ns), int(duration_ns), kind, "hold", 0, 1.0, 0.0
    )
    return stack


def deaf_stack(start_ns, duration_ns):
    """A venue that hears no cancel for a while. All else goes through."""
    return outage_stack("cancel_only_down", start_ns, duration_ns)


class _Recorder:
    """An executor or a stack that also notes the orders and cancels it is
    asked for."""

    def __init__(self, target, log, prices):
        self._target, self._log, self._prices = target, log, prices

    def __getattr__(self, name):
        return getattr(self._target, name)

    def executor(self):
        return _Recorder(self._target.executor(), self._log, self._prices)

    def submit_order(self, **order):
        self._log.append((order["side"], order["type"], round(order["quantity"], 8)))
        self._prices.append(order["price"])
        self._target.submit_order(**order)

    def cancel_order(self, order_id):
        self._log.append(("cancel", order_id))
        self._target.cancel_order(order_id)


class Desk:
    """Steps an env for symbol 1. With ``several`` the env has a second
    symbol, whose only trade comes first."""

    def __init__(self, prices, *, several=False, stack=None, step=SECOND, trade_qty=1000.0,
                 **kwargs):
        options = dict(qty=1.0, max_position=1.0, window_size=2, tick_size=0.1)
        options.update(kwargs)
        self.several, self.log, self.prices = several, [], []
        self.stack = stack or make_stack()
        own = tape(prices, step=step, qty=trade_qty)
        if several:
            self.env = LrvxTradingEnv.from_venue_stack(
                self.stack, tapes={1: own, 2: [(SECOND // 2, 500.0, 1.0, 0)]}, **options
            )
        else:
            self.env = LrvxTradingEnv.from_venue_stack(self.stack, tape=own, **options)
        self.env.venue_stack = _Recorder(self.stack, self.log, self.prices)
        self.env.reset()
        if several:
            self.env.step({})

    def step(self, *action):
        """Returns what the env asked the venue for in this step."""
        self.log.clear()
        action = list(action) or HOLD
        self.obs, self.reward, self.terminated, _, self.info = self.env.step(
            {"1": action} if self.several else action
        )
        return list(self.log)

    @property
    def position(self):
        return self.info["positions"][1] if self.several else self.info["position"]


def for_one_and_two_symbols(test):
    @functools.wraps(test)
    def run(self):
        for several in (False, True):
            with self.subTest(several=several):
                test(self, several)

    return run


class OrdersOnTheWayTests(unittest.TestCase):
    """The wanted position is a target, and orders on the way count."""

    @for_one_and_two_symbols
    def test_an_order_is_not_sent_again(self, several) -> None:
        desk = Desk([100.0] * 8, several=several)
        desk.step()
        for side, target in (("buy", 1.0), ("sell", -1.0)):
            sent = desk.step(target, -5.0, GTC)
            self.assertEqual(sent[-1], (side, "limit", 1.0))
            for _ in range(2):
                self.assertEqual(desk.step(target, -5.0, GTC), [])
                self.assertEqual(desk.info["open_orders"], 1)

    @for_one_and_two_symbols
    def test_only_the_missing_part_is_sent(self, several) -> None:
        desk = Desk([100.0] * 5, several=several)
        desk.step()
        self.assertEqual(desk.step(0.3, -5.0, GTC), [("buy", "limit", 0.3)])
        self.assertEqual(desk.step(1.0, -4.0, GTC), [("buy", "limit", 0.7)])
        self.assertEqual(desk.step(1.0, -3.0, GTC), [])
        self.assertEqual(desk.info["open_orders"], 2)

    def test_a_filled_part_is_not_sent_again(self) -> None:
        registry = lrvx.SymbolRegistry()
        symbol = int(registry.add_symbol("binance", "BTCUSDT", tick_size=0.1))
        desk = Desk([100.0] * 5, symbol_id=symbol)
        runner = show_book(desk.stack, registry, symbol, bid=(99.9, 5.0), ask=(100.1, 0.25))
        desk.step()
        # An IOC order takes what the book has, and the venue cancels the rest.
        desk.step(1.0, 5.0, IOC)
        self.assertEqual((desk.position, desk.info["open_orders"]), (0.25, 0))
        self.assertEqual(desk.step(1.0, -5.0, GTC), [("buy", "limit", 0.75)])
        self.assertEqual(desk.step(1.0, -5.0, GTC), [])
        self.assertAlmostEqual(desk.obs[4], 0.75, places=9)
        del runner

    @for_one_and_two_symbols
    def test_orders_beyond_the_target_are_canceled(self, several) -> None:
        desk = Desk([100.0] * 6, several=several)
        desk.step()
        desk.step(0.5, -5.0, GTC)
        first = desk.env._next_order_id
        desk.step(1.0, -5.0, GTC)
        self.assertEqual(desk.step(0.5, -5.0, GTC), [("cancel", first + 1)])
        self.assertEqual(
            desk.step(0.2, -5.0, GTC), [("cancel", first), ("buy", "limit", 0.2)]
        )
        self.assertEqual(desk.info["open_orders"], 1)

    @for_one_and_two_symbols
    def test_an_order_for_the_other_side_is_canceled(self, several) -> None:
        desk = Desk([100.0] * 4, several=several)
        desk.step()
        desk.step(1.0, -5.0, GTC)
        order = desk.env._next_order_id
        self.assertEqual(
            desk.step(-0.4, -5.0, GTC), [("cancel", order), ("sell", "limit", 0.4)]
        )
        self.assertEqual(desk.info["open_orders"], 1)

    @for_one_and_two_symbols
    def test_a_wish_for_the_position_held_cancels_the_orders(self, several) -> None:
        desk = Desk([100.0] * 5, several=several)
        desk.step()
        desk.step(0.5, 0.0, GTC)
        desk.step(1.0, -5.0, GTC)
        order = desk.env._next_order_id
        self.assertEqual(desk.step(0.5, -5.0, GTC), [("cancel", order)])
        self.assertEqual((desk.position, desk.info["open_orders"]), (0.5, 0))

    @for_one_and_two_symbols
    def test_a_market_action_replaces_resting_orders(self, several) -> None:
        desk = Desk([100.0] * 4, several=several)
        desk.step()
        desk.step(0.6, -5.0, GTC)
        order = desk.env._next_order_id
        self.assertEqual(
            desk.step(1.0, 0.0, GTC), [("cancel", order), ("buy", "market", 1.0)]
        )
        self.assertEqual((desk.position, desk.info["open_orders"]), (1.0, 0))

    @for_one_and_two_symbols
    def test_market_and_ioc_orders_are_left_to_end(self, several) -> None:
        # The venue holds them back until the outage is over.
        for offset in (0.0, 5.0):
            stack = make_stack()
            stack.venue().schedule_outage(int(1.5 * SECOND), 3 * SECOND)
            desk = Desk([100.0] * 6, stack=stack, several=several)
            desk.step()
            kind = "limit" if offset else "market"
            self.assertEqual(desk.step(0.6, offset, IOC), [("buy", kind, 0.6)])
            self.assertEqual(desk.step(0.6, offset, IOC), [])
            self.assertEqual(desk.step(1.0, 0.0, IOC), [("buy", "market", 0.4)])
            self.assertEqual(desk.info["open_orders"], 2)
            desk.step(1.0, 0.0, IOC)
            self.assertEqual((desk.position, desk.info["open_orders"]), (1.0, 0))

    @for_one_and_two_symbols
    def test_orders_that_end_on_their_own_count_first(self, several) -> None:
        stack = outage_stack("submit_only_down", 2.5 * SECOND, 2 * SECOND)
        desk = Desk([100.0] * 5, stack=stack, several=several)
        desk.step()
        desk.step(0.5, -5.0, GTC)
        self.assertEqual(desk.step(1.0, 5.0, IOC), [("buy", "limit", 0.5)])
        # With the IOC order on the way the resting one is too much.
        sent = desk.step(0.6, -5.0, GTC)
        self.assertEqual([order[0] for order in sent], ["cancel", "buy"])
        self.assertEqual(sent[1], ("buy", "limit", 0.1))
        desk.step(0.6, -5.0, GTC)
        self.assertEqual((desk.position, desk.info["open_orders"]), (0.5, 1))

    @for_one_and_two_symbols
    def test_fills_that_come_with_a_cancel(self, several) -> None:
        # The cancel is the first thing the venue hears after the outage,
        # and it fills the order it held back before.
        stack = outage_stack("total", 2.5 * SECOND, SECOND)
        desk = Desk([100.0] * 5, stack=stack, several=several)
        desk.step()
        desk.step(0.5, -5.0, GTC)
        self.assertEqual(desk.step(1.0, 0.0, GTC)[-1], ("buy", "market", 0.5))
        self.assertEqual(desk.step(-0.5, -5.0, GTC)[-1], ("sell", "limit", 1.0))
        self.assertEqual((desk.position, desk.info["open_orders"]), (0.5, 1))

    @for_one_and_two_symbols
    def test_an_order_refused_after_its_step(self, several) -> None:
        # The price falls while the outage holds the order back, so the
        # post-only order would cross when it gets to the venue.
        stack = outage_stack("total", 1.5 * SECOND, 2 * SECOND)
        desk = Desk([100.0, 100.0, 100.0, 98.0, 98.0], stack=stack, several=several,
                    reject_penalty=7.0)
        desk.step()
        self.assertEqual(desk.step(1.0, -5.0, POST_ONLY), [("buy", "limit", 1.0)])
        for open_orders in (1, 0):
            self.assertEqual(desk.step(1.0, -5.0, POST_ONLY), [])
            self.assertEqual(desk.info["open_orders"], open_orders)
            self.assertEqual((desk.reward, desk.info["rejected"]), (0.0, False))
        self.assertEqual(desk.step(1.0, -5.0, POST_ONLY), [("buy", "limit", 1.0)])

    def test_discrete_hold_leaves_the_orders_alone(self) -> None:
        stack = make_stack()
        stack.venue().schedule_outage(int(1.5 * SECOND), 3 * SECOND)
        env = LrvxTradingEnv.from_venue_stack(
            stack, tape=tape([100.0] * 7), qty=1.0, window_size=2, tick_size=0.1,
            action_mode="discrete",
        )
        log = []
        env.venue_stack = _Recorder(stack, log, [])
        env.reset()
        env.step(0)
        env.step(1)
        self.assertEqual(log, [("buy", "market", 1.0)])
        for position in (0.0, 0.0, 1.0, 1.0):
            *_, info = env.step(0)
            self.assertEqual(info["position"], position)
        self.assertEqual(len(log), 1)

    @for_one_and_two_symbols
    def test_an_unconfirmed_cancel_is_asked_again_after_a_second(self, several) -> None:
        # Cancels do not reach the venue for 2.2 s, everything else does.
        stack = deaf_stack(1.05 * SECOND, 2.2 * SECOND)
        desk = Desk([100.0] * 30, step=SECOND // 10, stack=stack, several=several)
        desk.step(1.0, -5.0, GTC)
        order = desk.env._next_order_id
        asked = []
        for i in range(1, 30):
            if ("cancel", order) in desk.step(0.0, -5.0, GTC):
                asked.append(i)
            self.assertEqual(desk.info["open_orders"], 1 if i < 23 else 0)
            self.assertFalse(desk.info["rejected"])
        self.assertEqual(asked, [1, 11, 21])

    @for_one_and_two_symbols
    def test_an_order_counts_until_its_cancel_is_confirmed(self, several) -> None:
        # The fourth trade fills the order that was to be canceled.
        stack = deaf_stack(2.5 * SECOND, 2 * SECOND)
        desk = Desk([100.0, 100.0, 100.0, 99.0, 99.0, 99.0], stack=stack, several=several)
        desk.step()
        desk.step(1.0, -5.0, GTC)
        self.assertEqual(len(desk.step(0.0, -5.0, GTC)), 1)
        self.assertEqual(desk.step(1.0, -5.0, GTC), [])
        self.assertEqual((desk.position, desk.info["open_orders"]), (1.0, 0))
        self.assertEqual(desk.step(1.0, -5.0, GTC), [])

    @for_one_and_two_symbols
    def test_a_refused_cancel(self, several) -> None:
        # The order uses up the limit for the next 2.25 s.
        stack = limited_stack(2.25 * SECOND, 1)
        desk = Desk(
            [100.0] * 40, step=SECOND // 10, stack=stack, reject_penalty=10.0, several=several
        )
        desk.step(1.0, -5.0, GTC)
        order = desk.env._next_order_id
        asked = []
        for i in range(1, 40):
            if desk.step(0.0, -5.0, GTC) == [("cancel", order)]:
                asked.append(i)
            self.assertFalse(desk.info["rejected"])
            self.assertEqual(desk.reward, 0.0)
            self.assertEqual(desk.info["open_orders"], 1 if i < 31 else 0)
        self.assertEqual(asked, [1, 11, 21, 31])

    @for_one_and_two_symbols
    def test_a_refused_order_is_sent_again(self, several) -> None:
        stack = limited_stack(2.5 * SECOND, 1)
        desk = Desk([100.0] * 6, stack=stack, reject_penalty=10.0, several=several)
        desk.step()
        desk.step(0.5, -5.0, GTC)
        for refused in (True, True, False):
            self.assertEqual(desk.step(1.0, -5.0, GTC), [("buy", "limit", 0.5)])
            self.assertEqual(desk.info["rejected"], refused)
            self.assertEqual(desk.reward, -10.0 if refused else 0.0)
            self.assertEqual(desk.info["open_orders"], 1 if refused else 2)

    @for_one_and_two_symbols
    def test_a_difference_of_nothing(self, several) -> None:
        desk = Desk([100.0] * 7, several=several)
        desk.step()
        desk.step(0.5, 0.0, GTC)
        for offset in (0.0, -5.0):
            self.assertEqual(desk.step(0.5 + 4e-9, offset, GTC), [])
            self.assertEqual(desk.step(0.5 - 4e-9, offset, GTC), [])
        self.assertEqual(desk.step(0.5 + 2e-8, 0.0, GTC), [("buy", "market", 2e-8)])

    def test_symbols_do_not_count_for_each_other(self) -> None:
        env = LrvxTradingEnv.from_venue_stack(
            make_stack(), tapes={1: tape([100.0] * 4), 2: tape([50.0] * 4)},
            qty=1.0, max_position=1.0, window_size=2, tick_size=0.1,
        )
        log = []
        env.venue_stack = _Recorder(env.venue_stack, log, [])
        env.reset()
        for _ in range(2):
            env.step({})
        env.step({"1": [1.0, -5.0, GTC]})
        order = env._next_order_id
        env.step({"2": [-1.0, -5.0, GTC]})
        self.assertEqual(log, [("buy", "limit", 1.0), ("sell", "limit", 1.0)])
        # A symbol without an action keeps its orders.
        *_, info = env.step({"2": [-1.0, -5.0, GTC]})
        self.assertEqual((len(log), info["open_orders"]), (2, 2))
        *_, info = env.step({"1": HOLD})
        self.assertEqual((log[2:], info["open_orders"]), ([("cancel", order)], 1))


class LimitPriceTests(unittest.TestCase):
    PRICES = [100.0, 103.0, 98.0, 107.0, 95.0, 101.0]

    def test_the_last_trade_seen_sets_the_price(self) -> None:
        # The trade a step feeds is one the agent could not know of.
        for several in (False, True):
            for target, sign in ((1.0, 1), (-1.0, -1)):
                for offset in (-3.0, 2.0):
                    for i in range(1, len(self.PRICES)):
                        with self.subTest(
                            several=several, target=target, offset=offset, trade=i
                        ):
                            desk = Desk(self.PRICES, several=several)
                            for _ in range(i):
                                desk.step()
                            desk.step(target, offset, GTC)
                            self.assertEqual(len(desk.prices), 1)
                            self.assertAlmostEqual(
                                desk.prices[0],
                                self.PRICES[i - 1] + offset * 0.1 * sign, places=9,
                            )

    def test_each_symbol_has_its_own_last_trade(self) -> None:
        env = LrvxTradingEnv.from_venue_stack(
            make_stack(),
            tapes={
                1: tape([100.0, 110.0, 120.0]),
                2: tape([50.0, 60.0, 70.0], start=SECOND + 1),
            },
            qty=1.0, max_position=1.0, window_size=2, tick_size=0.1,
        )
        prices = []
        env.venue_stack = _Recorder(env.venue_stack, [], prices)
        env.reset()
        for _ in range(3):
            env.step({})
        # Seen so far: 100 and 110 of symbol 1, 50 of symbol 2.
        env.step({"1": [1.0, -5.0, GTC], "2": [-1.0, -5.0, GTC]})
        self.assertEqual([round(price, 6) for price in prices], [109.5, 50.5])


class _LiveDesk:
    """The live policy on a runner whose venue is the test: it sees the
    orders and answers them."""

    def __init__(self, risk_manager=None):
        registry = lrvx.SymbolRegistry()
        self.symbol = int(registry.add_symbol("binance", "BTCUSDT", tick_size=0.1))
        self.action, self.observations = HOLD, []
        self.orders, self.prices, self._new = {}, [], []
        self.answer = None  # called with the number of each order and cancel
        self.now_ns = 0
        self.policy = make_rl_policy(
            self, self.symbol,
            observation_builder=ObservationBuilder(
                window_size=2, n_open_slots=2, tick_size=0.1
            ),
            action_decoder=ActionDecoder(tick_size=0.1),
        )
        self.runner = lrvx.Runner(registry, self._on_signal, threaded=False)
        if risk_manager is not None:
            self.runner.set_risk_manager(risk_manager)
        self.runner.add_strategy(self.policy)
        self.runner.start()

    def predict(self, observation, deterministic=True):
        self.observations.append(observation)
        return self.action, None

    def _on_signal(self, signal) -> None:
        number = signal.order_id
        if signal.order_type == "cancel":
            self._new.append(("cancel", number))
        else:
            self.orders[number] = (signal.side, signal.order_type)
            self.prices.append(signal.price)
            self._new.append((signal.side, signal.order_type, round(signal.quantity, 8)))
        if self.answer is not None:
            self.answer(number, signal.order_type == "cancel")

    def tell(self, number, status, quantity=0.0, price=100.0, reason="") -> None:
        side, order_type = self.orders[number]
        self.runner.on_order_event(
            number, self.symbol, side, status, order_type=order_type, fill_qty=quantity,
            fill_price=price if quantity else 0.0, reject_reason=reason, ts_ns=self.now_ns,
        )

    def trade(self, action, price=100.0, after=0.1):
        """A trade ``after`` seconds. Returns the orders and cancels sent."""
        self._new.clear()
        self.action = action
        self.now_ns += round(after * 1e9)
        asked = len(self.observations)
        self.runner.on_trade(self.symbol, price, 1.0, True, self.now_ns)
        assert len(self.observations) == asked + 1
        return list(self._new)

    @property
    def last(self) -> int:
        return max(self.orders)


class LivePolicyTests(unittest.TestCase):
    BID = [1.0, -5.0, GTC]

    def test_orders_on_the_way_count(self) -> None:
        desk = _LiveDesk()
        self.assertEqual(desk.trade([0.4, -5.0, 0.0]), [("buy", "limit", 0.4)])
        self.assertEqual(desk.trade([0.4, -5.0, 0.0]), [])
        first = desk.last
        self.assertEqual(desk.trade(self.BID, price=101.0), [("buy", "limit", 0.6)])
        self.assertEqual([round(price, 6) for price in desk.prices], [99.5, 100.5])
        second = desk.last
        self.assertEqual(desk.trade([0.4, -5.0, 0.0]), [("cancel", second)])
        desk.tell(second, "CANCELED")
        self.assertEqual(desk.trade([0.4, -5.0, 0.0]), [])
        # The buy is not over yet, and the sell is for the wanted position
        # without it.
        self.assertEqual(
            desk.trade([-0.5, -5.0, 0.0]), [("cancel", first), ("sell", "limit", 0.5)]
        )

    def test_an_order_without_an_answer_is_not_sent_twice(self) -> None:
        desk = _LiveDesk()
        self.assertEqual(desk.trade([1.0, 0.0, GTC]), [("buy", "market", 1.0)])
        for action in ([1.0, 0.0, GTC], self.BID, HOLD, [1.0, 0.0, GTC]):
            self.assertEqual(desk.trade(action, after=5.0), [])
            self.assertEqual(desk.observations[-1][4], 1.0)

    def test_a_cancel_is_asked_again_after_a_second(self) -> None:
        for status, reason in (
            (None, ""), ("REJECTED", "cancel rejected: busy"), ("REJECTED_RATE_LIMIT", "")
        ):
            with self.subTest(status=status):
                desk = _LiveDesk()
                desk.trade(self.BID)
                order = desk.last
                desk.tell(order, "ACCEPTED")
                asked = []
                for i in range(25):
                    if desk.trade(HOLD) == [("cancel", order)]:
                        asked.append(i)
                        if status is not None:
                            desk.tell(order, status, reason=reason)
                    # Still at the venue, and still in sight of the model.
                    self.assertEqual(desk.observations[-1][4], 1.0)
                self.assertEqual(asked, [0, 10, 20])
                self.assertEqual(desk.trade(self.BID), [])

    def test_a_cancel_refused_before_the_order_is_accepted(self) -> None:
        desk = _LiveDesk()
        desk.trade(self.BID)
        order = desk.last
        desk.tell(order, "SUBMITTED")
        self.assertEqual(desk.trade(HOLD), [("cancel", order)])
        desk.tell(order, "REJECTED_RATE_LIMIT")
        self.assertEqual(desk.trade(self.BID), [])
        self.assertEqual(desk.observations[-1][4], 1.0)
        desk.tell(order, "ACCEPTED")
        desk.tell(order, "CANCELED")
        self.assertEqual(desk.trade(self.BID), [("buy", "limit", 1.0)])

    def test_the_observation_tells_a_market_order_from_a_limit_order(self) -> None:
        for action, kind in (([1.0, 0.0, 0.0], 0.0), (self.BID, 0.5)):
            with self.subTest(kind=kind):
                desk = _LiveDesk()
                desk.trade(action)
                self.assertEqual(desk.trade(action), [])
                self.assertEqual(desk.observations[-1][[4, 7]].tolist(), [1.0, kind])

    def test_an_order_with_nothing_left_is_over(self) -> None:
        # An exchange may fill an order and report it closed later.
        desk = _LiveDesk()
        desk.trade(self.BID)
        for _ in range(2):
            desk.tell(desk.last, "PARTIALLY_FILLED", 0.5)
        self.assertEqual(desk.trade([-1.0, 0.0, 0.0]), [("sell", "market", 2.0)])
        self.assertEqual(desk.observations[-1][4:].tolist(), [0.0] * 8)

    def test_a_refused_order_is_decided_again(self) -> None:
        for status in ("REJECTED", "REJECTED_RATE_LIMIT", "CANCELED", "EXPIRED"):
            with self.subTest(status=status):
                desk = _LiveDesk()
                desk.trade(self.BID)
                desk.tell(desk.last, status, reason="no margin")
                self.assertEqual(desk.trade(self.BID), [("buy", "limit", 1.0)])
                self.assertEqual(desk.observations[-1][4:].tolist(), [0.0] * 8)

    def test_an_order_dropped_before_the_venue(self) -> None:
        class Risk(lrvx.RiskManager):
            open = False

            def allow(self, order):
                return self.open

        risk = Risk()
        desk = _LiveDesk(risk)
        for _ in range(3):
            self.assertEqual(desk.trade(self.BID), [])
            self.assertEqual(desk.observations[-1][4:].tolist(), [0.0] * 8)
        risk.open = True
        self.assertEqual(desk.trade(self.BID), [("buy", "limit", 1.0)])
        self.assertEqual(desk.trade(self.BID), [])
        self.assertEqual(desk.observations[-1][4], 1.0)

    def test_events_that_come_while_the_order_is_sent(self) -> None:
        def fill(quantity, status):
            def answer(number, cancel):
                desk.tell(number, "ACCEPTED")
                desk.tell(number, status, quantity)
            return answer

        desk = _LiveDesk()
        desk.answer = fill(1.0, "FILLED")
        self.assertEqual(desk.trade(self.BID), [("buy", "limit", 1.0)])
        desk.answer = None
        self.assertEqual(desk.trade(self.BID), [])
        self.assertEqual(desk.observations[-1][2:].tolist(), [1.0] + [0.0] * 9)

        desk = _LiveDesk()
        desk.answer = fill(0.3, "PARTIALLY_FILLED")
        desk.trade(self.BID)
        self.assertEqual(desk.trade(self.BID), [])
        self.assertAlmostEqual(desk.observations[-1][2], 0.3, places=9)
        self.assertAlmostEqual(desk.observations[-1][4], 0.7, places=9)

        desk = _LiveDesk()
        desk.answer = lambda number, cancel: desk.tell(number, "REJECTED", reason="no margin")
        for _ in range(2):
            self.assertEqual(desk.trade(self.BID), [("buy", "limit", 1.0)])

    def test_fills_that_come_with_a_cancel(self) -> None:
        for filled, last in ((0.6, "FILLED"), (0.2, "CANCELED")):
            with self.subTest(filled=filled):
                desk = _LiveDesk()
                desk.trade([0.6, -5.0, 0.0])

                def answer(number, cancel):
                    if cancel and last == "FILLED":
                        desk.tell(number, "FILLED", filled)
                    elif cancel:
                        desk.tell(number, "PARTIALLY_FILLED", filled)
                        desk.tell(number, "CANCELED")

                desk.answer = answer
                order = desk.last
                self.assertEqual(
                    desk.trade([-0.5, 0.0, 0.0]),
                    [("cancel", order), ("sell", "market", round(0.5 + filled, 8))],
                )

    def test_filled_ends_an_order_whatever_is_left(self) -> None:
        desk = _LiveDesk()
        desk.trade(self.BID)
        desk.tell(desk.last, "FILLED", 0.75)
        self.assertEqual(desk.trade(self.BID), [("buy", "limit", 0.25)])

    def test_a_partial_fill_is_not_sent_again(self) -> None:
        desk = _LiveDesk()
        desk.trade(self.BID)
        order = desk.last
        desk.tell(order, "PARTIALLY_FILLED", 0.25)
        self.assertEqual(desk.trade(self.BID), [])
        self.assertEqual(desk.observations[-1][[2, 4]].tolist(), [0.25, 0.75])
        # The 0.75 on the way are more than this needs.
        self.assertEqual(desk.trade([0.5, -5.0, 0.0]), [("cancel", order)])
        desk.tell(order, "CANCELED")
        self.assertEqual(desk.trade([0.5, -5.0, 0.0]), [("buy", "limit", 0.25)])

    def test_the_observation_has_the_real_entry_price(self) -> None:
        desk = _LiveDesk()
        desk.trade(self.BID)
        desk.tell(desk.last, "PARTIALLY_FILLED", 0.5, price=90.0)
        desk.trade(self.BID, price=100.0)
        self.assertEqual(desk.observations[-1][:4].tolist(), [1.0, 1.0, 0.5, 5.0])
        desk.tell(desk.last, "FILLED", 0.5, price=80.0)
        desk.trade(self.BID, price=110.0)
        np.testing.assert_allclose(desk.observations[-1][:4], [1.0, 1.1, 1.0, 25.0])

    def test_each_start_is_an_episode(self) -> None:
        desk = _LiveDesk()
        desk.trade(self.BID)
        desk.trade(self.BID, price=101.0)
        desk.runner.stop()
        desk.runner.start()
        self.assertEqual(desk.trade(self.BID, price=200.0), [("buy", "limit", 1.0)])
        self.assertEqual(desk.observations[-1].tolist(), [1.0, 1.0] + [0.0] * 10)

    def test_an_action_that_is_not_three_finite_numbers(self) -> None:
        decoder = ActionDecoder()
        desk = _LiveDesk()
        trade = SimpleNamespace(price=100.0, exchange_ts_ns=1)
        for action in ([float("nan"), 0.0, 0.0], [1.0, float("inf"), 0.0], [1.0, 0.0], [1.0] * 4):
            with self.subTest(action=action):
                with self.assertRaises(ValueError):
                    decoder.decode(action, 100.0, 0.0)
                desk.action = action
                with self.assertRaises(ValueError):
                    desk.policy.on_trade(SimpleNamespace(position=0.0, entry_price=0.0), trade)
        self.assertEqual(desk.orders, {})

    def test_a_cancel_refused_after_a_partial_fill(self) -> None:
        desk = _LiveDesk()
        desk.trade(self.BID)
        order = desk.last
        desk.tell(order, "ACCEPTED")
        desk.tell(order, "PARTIALLY_FILLED", quantity=0.4, price=99.5)
        self.assertEqual(desk.trade(HOLD)[0], ("cancel", order))
        desk.tell(order, "REJECTED_RATE_LIMIT")
        # 0.6 of the bid is still at the venue.
        self.assertNotIn(("buy", "limit", 0.6), desk.trade(self.BID))
        self.assertAlmostEqual(desk.observations[-1][4], 0.6, places=6)

    def test_a_second_refused_cancel_of_an_order_not_accepted_yet(self) -> None:
        desk = _LiveDesk()
        self.assertEqual(desk.trade(self.BID), [("buy", "limit", 1.0)])
        order = desk.last
        self.assertEqual(desk.trade(HOLD), [("cancel", order)])
        desk.tell(order, "REJECTED", reason="cancel rejected: busy")
        self.assertEqual(desk.trade(HOLD, after=1.0), [("cancel", order)])
        desk.tell(order, "REJECTED_RATE_LIMIT")
        self.assertEqual(desk.trade(self.BID), [])
        self.assertEqual(desk.observations[-1][4], 1.0)


# Notional of 30 days, maker and taker fee in bps: the first tiers of Binance.
FEE_TIERS = (
    (0.0, 2.0, 4.0), (250_000.0, 1.6, 4.0), (2_500_000.0, 1.4, 3.5), (7_500_000.0, 1.2, 3.2),
    (22_500_000.0, 1.0, 3.0), (50_000_000.0, 0.8, 2.7),
)


def count_money(fills, last):
    """Cash flows of the fills, plus the positions at the last prices, minus
    the fees. ``last`` is symbol -> price."""
    money = notional = 0.0
    for fill in fills:
        sign = 1 if fill["side"] == "buy" else -1
        value = fill["quantity"] * fill["price"]
        _, maker, taker = [tier for tier in FEE_TIERS if notional >= tier[0]][-1]
        money += sign * fill["quantity"] * last[fill["symbol"]] - sign * value
        money -= value * (maker if fill["is_maker"] else taker) / 1e4
        notional += value
    return money


def random_walk(rng, n, step, price):
    trades = []
    for i in range(n):
        price = round(price + rng.choice([-0.2, -0.1, 0.0, 0.1, 0.2]), 1)
        trades.append((SECOND + step * i, price, rng.choice([0.05, 0.3, 2.0]), rng.randrange(2)))
    return trades


def random_actions(rng, n):
    """Wishes that last for a while, some of them out of bounds."""
    change = rng.choice([0.1, 0.3, 1.0])
    actions, action = [], HOLD
    for _ in range(n):
        if rng.random() < change:
            offset = rng.choice([0, 0, -1, -2, -3, 1, 4])
            action = [rng.uniform(-1.1, 1.1), float(offset), rng.uniform(0.0, 2.0)]
        actions.append(action)
    return actions


class _Venue(_Recorder):
    """Keeps the orders the venue works on, by the events it sends."""

    def __init__(self, stack):
        super().__init__(stack, [], [])
        self.working = {}  # id -> [symbol, signed quantity, accepted]
        self.refused = 0

    def executor(self):
        self._executor = self._target.executor()
        return self

    def __getattr__(self, name):
        source = self._target
        if "_executor" in self.__dict__ and not hasattr(source, name):
            source = self._executor
        return getattr(source, name)

    def submit_order(self, **order):
        sign = 1 if order["side"] == "buy" else -1
        self.working[order["id"]] = [order["symbol"], sign * order["quantity"], False]
        self._executor.submit_order(**order)

    def cancel_order(self, order_id):
        self._executor.cancel_order(order_id)

    def record_order_events(self, action):
        events = self._executor.record_order_events(action)
        for event in events:
            order, status = self.working.get(event["order_id"]), event["status"]
            if order is None:
                continue
            if status == "ACCEPTED":
                order[2] = True
            elif status == "REJECTED" or (status == "REJECTED_RATE_LIMIT" and not order[2]):
                # The limit on an accepted order refused its cancel.
                self.refused += 1
                del self.working[event["order_id"]]
            elif status in ("FILLED", "CANCELED", "EXPIRED"):
                del self.working[event["order_id"]]
        return events


class RandomTests(unittest.TestCase):
    """Random wishes over random tapes."""

    def setUp(self) -> None:
        # The random actions go out of bounds, which the env warns of.
        catcher = warnings.catch_warnings()
        catcher.__enter__()
        self.addCleanup(catcher.__exit__, None, None, None)
        warnings.simplefilter("ignore", RuntimeWarning)

    def run_env(self, seed) -> int:
        rng = random.Random(seed)
        symbols = rng.choice([(1,), (1, 2), (1, 2, 7)])
        n, step = 60, rng.choice([SECOND // 20, SECOND // 3, 2 * SECOND])
        size = rng.choice([0.05, 1 / 3, 700.0])
        trouble = rng.choice(["none", "none", "rate limit", "deaf"])
        if trouble == "rate limit":
            stack = limited_stack(rng.choice([1, 5]) * SECOND, rng.choice([1, 2, 4]))
        elif trouble == "deaf":
            stack = deaf_stack(SECOND + step * n // 4, step * n // 2)
        else:
            stack = make_stack()
            stack.executor().clear_rate_limit_policy()
        venue = _Venue(stack)
        tapes = {s: random_walk(rng, n, step, 100.0 * s) for s in symbols}
        options = dict(
            qty=size, max_position=size, window_size=3, tick_size=0.1, reject_penalty=3.0
        )
        one = len(symbols) == 1
        env = LrvxTradingEnv.from_venue_stack(
            stack, **({"tape": tapes[1]} if one else {"tapes": tapes}), **options
        )
        env.venue_stack = venue
        env.reset()
        executor = stack.executor()
        wishes = {s: random_actions(rng, n * len(symbols)) for s in symbols}
        last = {s: tapes[s][0][1] for s in symbols}
        reach = {s: (0.0, 0.0) for s in symbols}
        money = 0.0
        for i in range(n * len(symbols)):
            action = {str(s): wishes[s][i] for s in symbols if one or rng.random() < 0.8}
            venue.refused = 0
            obs, reward, _, _, info = env.step(action["1"] if one else action)
            self.assertTrue(env.observation_space.contains(obs))
            last[1 if one else info["event_symbol"]] = info["price" if one else "event_price"]

            before, money = money, info["equity_at_mark"] - 1e6
            self.assertAlmostEqual(money, count_money(executor.fills_list(), last), delta=1e-3)
            self.assertAlmostEqual(reward, money - before - 3.0 * venue.refused, delta=1e-6)
            self.assertEqual(info["rejected"], venue.refused > 0)
            self.assertEqual(info["open_orders"], len(venue.working))

            held = dict.fromkeys(symbols, 0.0)
            for fill in executor.fills_list():
                held[fill["symbol"]] += fill["quantity"] * (1 if fill["side"] == "buy" else -1)
            for s in symbols:
                self.assertAlmostEqual(
                    info["position"] if one else info["positions"][s], held[s], places=7
                )
                on_the_way = [left for owner, left, _ in venue.working.values() if owner == s]
                low = held[s] + sum(left for left in on_the_way if left < 0)
                high = held[s] + sum(left for left in on_the_way if left > 0)
                allowed = [*reach[s]]
                if str(s) in action:
                    target = max(-1.0, min(1.0, action[str(s)][0])) * size
                    allowed.append(target)
                    # A GTC or a market order stays until it is done. An order
                    # for a symbol that has not traded yet waits at the venue.
                    if trouble == "none" and action[str(s)][2] < 0.5 and i > len(symbols):
                        self.assertAlmostEqual(low if low < held[s] else high, target, places=7)
                # Whatever fills now, the position stays within the wishes.
                self.assertGreaterEqual(low, min(allowed) - 5e-8)
                self.assertLessEqual(high, max(allowed) + 5e-8)
                reach[s] = (low, high)

        # The venue ends the orders the env counts as open, and no others.
        executor.clear_rate_limit_policy()
        stack.clock().advance_to(10**15)

        def end_all():
            for s in symbols:
                executor.cancel_all(s)
                executor.on_trade_qty(s, last[s], 1e-8, True)

        ended = {
            event["order_id"] for event in executor.record_order_events(end_all)
            if event["status"] in ("CANCELED", "FILLED")
        }
        self.assertEqual(ended, set(venue.working))
        return executor.fill_count

    def test_the_env_against_a_count_by_hand(self) -> None:
        fills = 0
        for seed in range(40):
            with self.subTest(seed=seed):
                fills += self.run_env(seed)
        self.assertGreater(fills, 200)

    def test_the_env_and_the_live_policy_trade_the_same(self) -> None:
        fills = 0
        for seed in range(40):
            with self.subTest(seed=seed):
                fills += self.run_both(seed)
        self.assertGreater(fills, 200)

    def run_both(self, seed) -> int:
        rng = random.Random(seed)
        n, step = 80, rng.choice([SECOND // 20, SECOND // 3, 2 * SECOND])
        size = rng.choice([0.05, 1 / 3, 700.0])
        limit = rng.choice([None, (SECOND, 1), (SECOND, 2), (5 * SECOND, 3)])
        trades, actions = random_walk(rng, n, step, 100.0), random_actions(rng, n)
        # Over the last trade an episode decides nothing.
        actions[-1] = actions[-2]

        def new_stack():
            return limited_stack(*limit) if limit else make_stack()

        stack = new_stack()
        env = LrvxTradingEnv.from_venue_stack(
            stack, tape=trades, qty=size, max_position=size, window_size=4, n_open_slots=3,
            tick_size=0.1,
        )
        env.reset()
        # The policy decides after a trade, and the env before it.
        seen = [env.step(action) for action in [HOLD] + actions[:-1]]
        info = seen[-1][4]

        class Model:
            def __init__(self):
                self.observations = []

            def predict(self, observation, deterministic=True):
                self.observations.append(observation)
                return actions[len(self.observations) - 1], None

        model = Model()
        registry = lrvx.SymbolRegistry()
        symbol = int(registry.add_symbol("binance", "BTCUSDT", tick_size=0.1))
        policy = make_rl_policy(
            model, symbol,
            observation_builder=ObservationBuilder(
                window_size=4, n_open_slots=3, tick_size=0.1, max_position=size
            ),
            action_decoder=ActionDecoder(max_position=size, tick_size=0.1),
        )
        live = new_stack()
        runner = lrvx.BacktestRunner(registry, 0.0, 1e6)
        runner.set_venue_stack(live)
        runner.set_strategy(policy)
        with tempfile.TemporaryDirectory() as folder:
            writer = lrvx.DataWriter(folder, 256, 0)
            for i, (ts_ns, price, qty, side) in enumerate(trades):
                writer.write_trade(ts_ns, ts_ns, price, qty, i, symbol, side)
            writer.close()
            stats = runner.run_tape(folder)

        self.assertEqual(len(model.observations), n)
        # The engine keeps the entry price to eight decimals.
        np.testing.assert_allclose(
            model.observations, [step[0] for step in seen], rtol=0.0, atol=1e-6 + 2e-8 * size
        )
        keys = ("side", "price", "quantity", "is_maker")
        of_env, of_live = (
            [tuple(fill[key] for key in keys) for fill in s.executor().fills_list()]
            for s in (stack, live)
        )
        # The policy also acts on the last trade.
        self.assertEqual(of_live[:len(of_env)], of_env)
        if len(of_live) == len(of_env) and stats["total_trades"]:
            self.assertAlmostEqual(
                stats["final_equity"], info["equity_at_mark"], delta=1e-3
            )
        return len(of_env)


if __name__ == "__main__":
    unittest.main()
