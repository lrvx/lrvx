"""``LrvxTradingEnv`` on a ``VenueStack``: the clock, refused orders, a clean
reset and funding.

Run from repo root:
    PYTHONPATH=build/python python3 -m pytest python/tests/test_rl_env_venue_stack.py
"""
from __future__ import annotations

import random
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
from lrvx.rl_env import LrvxTradingEnv  # noqa: E402

SECOND = 1_000_000_000
HOUR = 3600 * SECOND

GTC, IOC, POST_ONLY = 0.0, 1.0, 2.0
HOLD = [0.0, 0.0, 0.0]


def tape(prices, *, start=SECOND, step=SECOND, qty=1000.0):
    return [
        (start + step * i, float(price), qty, i % 2) for i, price in enumerate(prices)
    ]


def make_stack(equity=1e6):
    return lrvx.VenueStack.binance_um_futures(account_id=1, equity=equity)


def make_env(prices, *, stack=None, step=SECOND, trade_qty=1000.0, **kwargs):
    options = dict(qty=0.1, window_size=2, tick_size=0.1)
    options.update(kwargs)
    return LrvxTradingEnv.from_venue_stack(
        stack or make_stack(), tape=tape(prices, step=step, qty=trade_qty), **options
    )


def levels(*rows):
    dtype = [("price_raw", "<i8"), ("qty_raw", "<i8"), ("side", "u1")]
    return np.array(
        [(round(price * 1e8), round(qty * 1e8), 0) for price, qty in rows], dtype=dtype
    )


def fills(env):
    return env.venue_stack.executor().fills_list()


class ClockTests(unittest.TestCase):
    def test_every_order_fills_in_every_episode(self) -> None:
        env = make_env([100.0] * 200, action_mode="discrete")
        for _ in range(3):
            env.reset()
            rejected = 0
            for i in range(200):
                *_, info = env.step(1 + i % 2)
                rejected += info["rejected"]
            self.assertEqual(len(fills(env)), 200)
            self.assertEqual(rejected, 0)
            self.assertEqual(info["open_orders"], 0)

    def test_an_order_carries_the_time_of_its_trade(self) -> None:
        env = make_env([100.0] * 5, action_mode="discrete")
        for _ in range(2):
            env.reset()
            for action in (0, 0, 0, 1):
                *_, info = env.step(action)
            self.assertEqual([f["timestamp_ns"] for f in fills(env)], [4 * SECOND])
            self.assertEqual(env.venue_stack.clock().now_ns(), info["ts_ns"])


class RejectedTests(unittest.TestCase):
    def test_rate_limit(self) -> None:
        # All trades in one second: the venue takes 50 orders. From then on
        # the agent stays short, so only a buy is an order.
        results = []
        for penalty in (0.0, 7.0):
            env = make_env(
                [100.0] * 200, step=1000, action_mode="discrete", reject_penalty=penalty
            )
            env.reset()
            results.append([env.step(1 + i % 2) for i in range(200)])
        plain, penalised = results
        refused = [step[4]["rejected"] for step in plain]
        self.assertEqual(refused, [i >= 50 and i % 2 == 0 for i in range(200)])
        self.assertEqual(plain[-1][4]["open_orders"], 0)
        for i, is_refused in enumerate(refused):
            self.assertAlmostEqual(
                plain[i][1] - penalised[i][1], 7.0 if is_refused else 0.0, places=9
            )

    def test_post_only_order_that_would_cross(self) -> None:
        env = make_env([100.0] * 4, max_position=1.0, reject_penalty=10.0)
        env.reset()
        env.step(HOLD)
        _, reward, _, _, info = env.step([1.0, 5.0, POST_ONLY])
        self.assertTrue(info["rejected"])
        self.assertEqual(info["open_orders"], 0)
        self.assertEqual(reward, -10.0)

        # One below the market rests: neither refused nor penalised.
        _, reward, _, _, info = env.step([1.0, -5.0, POST_ONLY])
        self.assertFalse(info["rejected"])
        self.assertEqual(info["open_orders"], 1)
        self.assertEqual(reward, 0.0)

    def test_an_order_sent_in_an_outage_waits(self) -> None:
        # The venue holds it back and takes it after the outage, so it is
        # open and not refused.
        stack = make_stack()
        stack.venue().schedule_outage(int(1.5 * SECOND), 2 * SECOND)
        env = make_env(
            [100.0] * 6, stack=stack, max_position=1.0, reject_penalty=10.0
        )
        for _ in range(2):
            env.reset()
            env.step(HOLD)
            _, reward, _, _, info = env.step([1.0, 0.0, GTC])
            self.assertEqual((info["rejected"], info["open_orders"]), (False, 1))
            self.assertEqual((reward, info["position"]), (0.0, 0.0))
            env.step(HOLD)
            *_, info = env.step(HOLD)
            self.assertEqual((info["open_orders"], info["position"]), (0, 1.0))

    def test_an_order_refused_because_of_an_outage(self) -> None:
        # The orders that waited go first after the outage and use up the
        # limit, so the order of that step is refused.
        stack = make_stack()
        limit = lrvx.RateLimitPolicy()
        limit.add_bucket("orders", window_ns=10 * SECOND, capacity=2)
        stack.executor().set_rate_limit_policy(limit)
        stack.venue().schedule_outage(int(1.5 * SECOND), 2 * SECOND)
        env = make_env(
            [100.0] * 6, stack=stack, max_position=1.0, reject_penalty=10.0
        )
        env.reset()
        env.step(HOLD)
        for _ in range(2):
            *_, info = env.step([1.0, -5.0, GTC])
            self.assertFalse(info["rejected"])
        self.assertEqual(info["open_orders"], 2)
        _, reward, _, _, info = env.step([1.0, -5.0, GTC])
        self.assertTrue(info["rejected"])
        self.assertEqual(info["open_orders"], 2)
        self.assertEqual(reward, -10.0)

    def test_an_outage_that_cancels_a_resting_order(self) -> None:
        stack = make_stack()
        stack.venue().schedule_outage(int(2.5 * SECOND), SECOND)
        env = make_env(
            [100.0] * 5, stack=stack, max_position=1.0, reject_penalty=10.0
        )
        env.reset()
        env.step(HOLD)
        *_, info = env.step([1.0, -5.0, GTC])
        self.assertEqual(info["open_orders"], 1)
        _, reward, _, _, info = env.step(HOLD)
        self.assertEqual((info["rejected"], info["open_orders"]), (False, 0))
        self.assertEqual(reward, 0.0)

    def test_multi_symbol(self) -> None:
        env = LrvxTradingEnv.from_venue_stack(
            make_stack(),
            tapes={1: tape([100.0] * 4), 2: tape([50.0] * 4)},
            qty=1.0, window_size=2, tick_size=0.1, reject_penalty=10.0,
        )
        env.reset()
        for _ in range(2):
            env.step({})
        crosses, rests = [1.0, 5.0, POST_ONLY], [1.0, -5.0, POST_ONLY]
        _, reward, _, _, info = env.step({"1": crosses, "2": crosses})
        self.assertTrue(info["rejected"])
        self.assertEqual(info["open_orders"], 0)
        self.assertEqual(reward, -20.0)
        obs, reward, _, _, info = env.step({"1": crosses, "2": rests})
        self.assertTrue(info["rejected"])
        self.assertEqual(info["open_orders"], 1)
        self.assertEqual(reward, -10.0)
        self.assertEqual(obs["1"][4:], [0.0] * 8)
        self.assertEqual(obs["2"][4], 1.0)


class _Watcher(lrvx.Strategy):
    def __init__(self, symbols):
        super().__init__(symbols)
        self.updates = []

    def on_order_update(self, ctx, event):
        self.updates.append(event.status)


class ImmediateOrCancelTests(unittest.TestCase):
    def test_the_rest_is_not_open(self) -> None:
        # The environment replays trades only, so the book comes from a
        # backtest on the same stack.
        registry = lrvx.SymbolRegistry()
        symbol = registry.add_symbol("binance", "BTCUSDT", tick_size=0.1)
        stack = make_stack()
        env = make_env(
            [100.0] * 4, stack=stack, symbol_id=int(symbol), max_position=1.0,
            reject_penalty=10.0,
        )
        env.reset()
        watcher = _Watcher([symbol])
        runner = lrvx.BacktestRunner(registry, 0.0, 1e6)
        runner.set_venue_stack(stack)
        runner.set_strategy(watcher)
        with tempfile.TemporaryDirectory() as folder:
            writer = lrvx.DataWriter(folder, 256, 0)
            writer.write_book(
                SECOND // 2, SECOND // 2, 1, int(symbol), True,
                bids=levels((99.9, 5.0)), asks=levels((100.1, 0.25), (101.0, 5.0)),
            )
            writer.close()
            runner.run_tape(folder)

        *_, info = env.step([1.0, 5.0, IOC])
        self.assertEqual(info["position"], 0.25)
        self.assertEqual(info["open_orders"], 0)
        self.assertFalse(info["rejected"])
        # Whoever listened to the executor before still hears of it.
        self.assertEqual(watcher.updates[-1], "CANCELED")

        # Nothing at that price: canceled, which is not refused.
        *_, info = env.step([1.0, -5.0, IOC])
        self.assertEqual(info["position"], 0.25)
        self.assertEqual(info["open_orders"], 0)
        self.assertFalse(info["rejected"])


class ResetTests(unittest.TestCase):
    def test_the_first_price_comes_from_this_episode(self) -> None:
        env = make_env([100.0 + i for i in range(101)], action_mode="discrete")
        for _ in range(3):
            env.reset()
            env.step(2)
            self.assertEqual(fills(env)[0]["price"], 100.0)
            for _ in range(100):
                env.step(0)

    def check_episodes(self, env, actions) -> None:
        episodes = []
        for _ in range(3):
            seen = [env.reset()]
            for action in actions:
                seen.append(env.step(action))
                if seen[-1][2] or seen[-1][3]:
                    break
            episodes.append((seen, fills(env)))
        self.assertGreater(len(episodes[0][1]), 0)
        self.assertTrue(any(step[4]["rejected"] for step in episodes[0][0][1:]))
        self.assertEqual(episodes[0], episodes[1])
        self.assertEqual(episodes[0], episodes[2])

    def stack_with_everything(self):
        stack = make_stack(equity=1e5)
        stack.funding().set_constant_rate(0.001)
        stack.venue().auto_random_outages(2000.0, 5 * SECOND, seed=7)
        return stack

    def prices(self, rng, n=600):
        price, out = 100.0, []
        for _ in range(n):
            price = round(max(1.0, price + rng.uniform(-0.5, 0.5)), 1)
            out.append(price)
        return out

    def test_episodes_are_equal(self) -> None:
        rng = random.Random(3)
        env = make_env(
            self.prices(rng), stack=self.stack_with_everything(), trade_qty=1.0,
            max_position=2.0, max_price_offset_ticks=5,
        )
        self.check_episodes(env, [
            [rng.uniform(-1, 1), rng.uniform(-5, 5), rng.uniform(0, 2)]
            for _ in range(600)
        ])

    def test_episodes_are_equal_with_several_symbols(self) -> None:
        rng = random.Random(4)
        env = LrvxTradingEnv.from_venue_stack(
            self.stack_with_everything(),
            tapes={s: tape(self.prices(rng, 300), qty=1.0) for s in (1, 2)},
            qty=1.0, max_position=2.0, window_size=2, tick_size=0.1,
            max_price_offset_ticks=5,
        )
        self.check_episodes(env, [
            {
                s: [rng.uniform(-1, 1), rng.uniform(-5, 5), rng.uniform(0, 2)]
                for s in ("1", "2")
            }
            for _ in range(600)
        ])

    def test_a_liquidation_does_not_reach_the_next_episode(self) -> None:
        stack = make_stack(equity=100.0)
        stack.liquidation().set_insurance_fund_capital(1000.0)
        env = make_env(
            [100.0, 100.0, 20.0, 20.0], stack=stack, qty=10.0, action_mode="discrete"
        )
        outcomes = []
        for _ in range(2):
            env.reset()
            self.assertEqual(stack.liquidation().insurance_fund_balance(), 1000.0)
            env.step(1)
            env.step(0)
            _, _, terminated, _, info = env.step(0)
            self.assertTrue(terminated)
            outcomes.append((info, stack.liquidation().insurance_fund_balance()))
        self.assertNotEqual(outcomes[0][1], 1000.0)
        self.assertEqual(outcomes[0], outcomes[1])


class FundingTests(unittest.TestCase):
    RATE = 0.0001

    def test_24_hours(self) -> None:
        # One trade an hour. The position is long from 01:00 to 09:00 and
        # short afterwards, so it pays at 08:00 and receives at 16:00 and
        # 24:00.
        prices = [100.0 + i for i in range(25)]
        stack = make_stack()
        stack.funding().set_constant_rate(self.RATE)
        env = LrvxTradingEnv.from_venue_stack(
            stack, tape=tape(prices, start=0, step=HOUR), qty=2.0, window_size=2,
            action_mode="discrete",
        )
        schedule = lrvx.FundingSchedule.constant(8 * HOUR, self.RATE)
        for _ in range(2):
            env.reset()
            schedule.reset()
            charged, position = {}, 0.0
            for hour, price in enumerate(prices):
                expected = sum(
                    p.amount
                    for p in schedule.tick(hour * HOUR, [1], [position], [price])
                )
                action = {1: 1, 9: 2}.get(hour, 0)
                _, reward, _, _, info = env.step(action)
                self.assertAlmostEqual(info["funding"], expected, places=9)
                if action == 0:
                    # Nothing traded: price move plus funding.
                    move = position * (price - prices[hour - 1]) if hour else 0.0
                    self.assertAlmostEqual(reward, move + expected, places=6)
                if expected:
                    charged[hour] = info["funding"]
                position = info["position"]
            self.assertEqual(list(charged), [8, 16, 24])
            self.assertAlmostEqual(charged[8], -2.0 * 108.0 * self.RATE, places=9)
            self.assertAlmostEqual(charged[16], 2.0 * 116.0 * self.RATE, places=9)

    def test_an_order_at_the_settlement_does_not_change_it(self) -> None:
        stack = make_stack()
        stack.funding().set_constant_rate(self.RATE)
        env = LrvxTradingEnv.from_venue_stack(
            stack, tape=tape([100.0] * 10, start=0, step=HOUR), qty=1.0,
            window_size=2, action_mode="discrete",
        )
        env.reset()
        for _ in range(8):
            env.step(0)
        *_, info = env.step(1)
        self.assertEqual((info["position"], info["funding"]), (1.0, 0.0))

    def test_multi_symbol(self) -> None:
        stack = make_stack()
        stack.funding().set_constant_rate(self.RATE)
        env = LrvxTradingEnv.from_venue_stack(
            stack,
            tapes={
                1: tape([100.0] * 9, start=0, step=HOUR),
                2: tape([50.0] * 9, start=0, step=HOUR),
            },
            qty=1.0, window_size=2,
        )
        env.reset()
        paid = 0.0
        for _ in range(18):
            _, _, _, _, info = env.step({"1": [1.0, 0.0, 0.0], "2": [-0.5, 0.0, 0.0]})
            paid += info["funding"]
        # Long 1 at 100 pays, short 0.5 at 50 receives.
        self.assertAlmostEqual(paid, (-100.0 + 25.0) * self.RATE, places=9)


if __name__ == "__main__":
    unittest.main()
