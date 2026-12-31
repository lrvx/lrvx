"""``LrvxTradingEnv`` on a ``VenueStack``: the clock, refused orders, a clean
reset, funding, fees and equity, and what the env takes and returns.

Run from repo root:
    PYTHONPATH=build/python python3 -m pytest python/tests/test_rl_env_venue_stack.py
"""
from __future__ import annotations

import gc
import random
import sys
import tempfile
import unittest
import warnings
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


def plain(x):
    """Arrays as lists, so that == compares whole episodes."""
    if isinstance(x, np.ndarray):
        return x.tolist()
    if isinstance(x, dict):
        return {k: plain(v) for k, v in x.items()}
    if isinstance(x, (list, tuple)):
        return [plain(v) for v in x]
    return x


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

    def test_the_observation_tells_a_market_order_from_a_limit_order(self) -> None:
        for offset, kind in ((0.0, 0.0), (-5.0, 0.5)):
            with self.subTest(offset=offset):
                stack = make_stack()
                stack.venue().schedule_outage(int(1.5 * SECOND), 2 * SECOND)
                env = make_env([100.0] * 6, stack=stack, max_position=1.0, n_open_slots=1)
                env.reset()
                env.step(HOLD)
                observation, *_ = env.step([1.0, offset, GTC])
                self.assertEqual(observation[[-4, -1]].tolist(), [1.0, kind])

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
        for target in (0.4, 0.7):
            *_, info = env.step([target, -5.0, GTC])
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
        self.assertEqual(obs["1"][4:].tolist(), [0.0] * 8)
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
            episodes.append((plain(seen), fills(env)))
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

    def test_a_symbol_pays_at_the_price_of_the_trade_that_settles(self) -> None:
        for jumps, amount in ((1, -200.0 - 50.0), (2, -100.0 - 70.0)):
            with self.subTest(jumps=jumps):
                stack = make_stack()
                stack.funding().set_constant_rate(self.RATE)
                # The trade of `jumps` is the first one after eight hours.
                env = LrvxTradingEnv.from_venue_stack(
                    stack,
                    tapes={
                        1: tape([100.0] * 8 + [200.0], start=int(jumps == 2), step=HOUR),
                        2: tape([50.0] * 8 + [70.0], start=int(jumps == 1), step=HOUR),
                    },
                    qty=1.0, window_size=2,
                )
                env.reset()
                paid = 0.0
                for _ in range(18):
                    *_, info = env.step({"1": [1.0, 0.0, 0.0], "2": [1.0, 0.0, 0.0]})
                    paid += info["funding"]
                self.assertAlmostEqual(paid, amount * self.RATE, places=9)


class MoneyTests(unittest.TestCase):
    """Equity counted by hand. The first tier of the profile is 2 bps for a
    maker and 4 bps for a taker."""

    def run_targets(self, env, targets):
        env.reset()
        env.step(HOLD)
        return [env.step([target, 0.0, GTC]) for target in targets]

    def test_partial_closes_adds_and_flips(self) -> None:
        # A market order fills at the last trade before it.
        env = make_env([100.0, 110.0, 120.0, 90.0, 80.0, 95.0, 95.0], max_position=1.0)
        steps = self.run_targets(env, [1.0, 0.4, 0.7, -0.5, 0.0, 0.0])
        self.assertEqual(
            [(f["side"], f["price"], round(f["quantity"], 8)) for f in fills(env)],
            [("buy", 100.0, 1.0), ("sell", 110.0, 0.6), ("buy", 120.0, 0.3),
             ("sell", 90.0, 1.2), ("buy", 80.0, 0.5)],
        )
        cash = fee = position = 0.0
        expected = []
        for signed, price, mark in (
            (1.0, 100.0, 110.0), (-0.6, 110.0, 120.0), (0.3, 120.0, 90.0),
            (-1.2, 90.0, 80.0), (0.5, 80.0, 95.0), (0.0, 95.0, 95.0),
        ):
            cash -= signed * price
            fee += abs(signed) * price * 4e-4
            position += signed
            expected.append(cash + position * mark - fee)
        # By hand: +6 on the first close, then 0.7 bought at 108.57 on
        # average and sold at 90, then 0.5 sold at 90 and bought at 80.
        self.assertAlmostEqual(expected[-1], 6.0 - 13.0 + 5.0 - fee, places=9)
        for step, equity in zip(steps, expected):
            info = step[4]
            self.assertAlmostEqual(info["equity_at_mark"] - 1e6, equity, places=6)
            self.assertAlmostEqual(
                info["equity"] + info["unrealized_pnl"], info["equity_at_mark"], places=6
            )
        rewards = [step[1] for step in steps]
        for reward, before, after in zip(rewards, [0.0] + expected, expected):
            self.assertAlmostEqual(reward, after - before, places=6)
        self.assertAlmostEqual(steps[-1][4]["equity"] - 1e6, expected[-1], places=6)

    def test_a_close_counts_once(self) -> None:
        env = make_env([100.0, 100.0, 110.0, 110.0, 110.0], max_position=1.0, is_maker=True)
        steps = self.run_targets(env, [1.0, 1.0, 0.0, 0.0])
        fee = (100.0 + 110.0) * 2e-4
        self.assertAlmostEqual(steps[1][1], 10.0, places=6)
        self.assertAlmostEqual(steps[2][1], -110.0 * 2e-4, places=6)
        self.assertAlmostEqual(steps[3][1], 0.0, places=9)
        self.assertAlmostEqual(steps[3][4]["equity"] - 1e6, 10.0 - fee, places=6)

    def test_the_fee_follows_the_fill(self) -> None:
        # The bid waits at 99.5 until a trade goes through it.
        prices = [100.0, 100.0, 99.0, 99.0]
        for is_maker, resting, crossing in (
            (None, 2e-4, 4e-4), (True, 2e-4, 2e-4), (False, 4e-4, 4e-4)
        ):
            for offset, price, rate in ((-5.0, 99.5, resting), (0.0, 100.0, crossing)):
                with self.subTest(is_maker=is_maker, offset=offset):
                    env = make_env(prices, max_position=1.0, is_maker=is_maker)
                    env.reset()
                    env.step(HOLD)
                    for _ in range(3):
                        *_, info = env.step([1.0, offset, GTC])
                    (fill,) = fills(env)
                    self.assertEqual((fill["price"], fill["is_maker"]), (price, offset < 0))
                    self.assertAlmostEqual(info["equity"] - 1e6, -price * rate, places=6)

    def test_the_constructor_takes_the_side_of_the_fee(self) -> None:
        for is_maker, rate in ((None, 4e-4), (True, 2e-4), (False, 4e-4)):
            with self.subTest(is_maker=is_maker):
                env = LrvxTradingEnv(
                    trades=tape([100.0] * 3), venue_stack=make_stack(), qty=1.0,
                    window_size=2, is_maker=is_maker,
                )
                env.reset()
                env.step(0)
                *_, info = env.step(1)
                self.assertAlmostEqual(info["equity"] - 1e6, -100.0 * rate, places=6)

    def test_a_fill_moves_the_tier_of_later_fills(self) -> None:
        # The maker fee is 2 bps, and 1.6 bps from 250 000 on.
        for size, fees in (
            (2000.0, [40.0, 80.0, 64.0]),  # 200 000, then 400 000 at once
            (3000.0, [60.0, 96.0, 96.0]),  # the first fill alone passes the border
            (1250.0, [25.0, 50.0, 40.0]),  # 125 000 and 250 000
        ):
            with self.subTest(size=size):
                env = make_env([100.0] * 5, max_position=size, is_maker=True)
                steps = self.run_targets(env, [1.0, -1.0, 1.0])
                equity = [1e6] + [step[4]["equity"] for step in steps]
                paid = [before - after for before, after in zip(equity, equity[1:])]
                np.testing.assert_allclose(paid, fees, atol=1e-6)
                self.assertEqual([s[4]["fee_tier"] for s in steps][-1], 1)

    def test_the_tier_starts_again_with_the_episode(self) -> None:
        env = make_env([100.0] * 4, max_position=3000.0, is_maker=True)
        for _ in range(2):
            steps = self.run_targets(env, [1.0, 1.0])
            self.assertAlmostEqual(steps[-1][4]["equity"], 1e6 - 60.0, places=6)
        fees, funding = env.venue_stack.fees(), env.venue_stack.funding()
        self.assertEqual(len(fees.tier_transition_ts_ns()), 1)
        self.assertNotEqual(funding.last_tick_ns(), 0)
        env.reset()
        self.assertEqual(fees.tier_transition_ts_ns(), [])
        self.assertEqual(fees.rolling_notional_30d(), 0.0)
        self.assertEqual(funding.last_tick_ns(), 0)

    def test_symbols_share_the_account(self) -> None:
        # Symbol 1 rises by 1 a trade, symbol 2 falls by 2.
        env = LrvxTradingEnv.from_venue_stack(
            make_stack(),
            tapes={
                1: tape([100.0, 101.0, 102.0, 103.0]),
                2: tape([500.0, 498.0, 496.0, 494.0], start=SECOND + 1),
            },
            qty=1000.0, max_position=1000.0, window_size=2, tick_size=0.1, is_maker=True,
        )
        env.reset()
        for _ in range(2):
            env.step({})
        env.step({"1": [1.0, 0.0, GTC]})  # buys 1000 at 100, sees 101
        env.step({"2": [-0.5, 0.0, GTC]})  # sells 500 at 500, sees 498
        *_, info = env.step({})  # sees 102
        self.assertAlmostEqual(info["equity"], 1e6 - 20.0 - 50.0, places=6)
        self.assertAlmostEqual(info["equity_at_mark"], 1e6 - 70.0 + 2000.0 + 1000.0, places=6)
        self.assertEqual(info["positions"], {1: 1000.0, 2: -500.0})
        # 350 000 so far, so this one pays 1.6 bps.
        _, reward, _, _, info = env.step({"1": HOLD})  # sells at 102, sees 496
        self.assertAlmostEqual(info["equity"], 1e6 - 70.0 + 2000.0 - 16.32, places=6)
        self.assertAlmostEqual(reward, 1000.0 - 16.32, places=6)
        self.assertEqual(info["positions"], {1: 0.0, 2: -500.0})


class RewardFunctionTests(unittest.TestCase):
    def envs(self, **kwargs):
        prices = [100.0, 101.0, 99.0, 104.0, 98.0, 97.0]
        own = tape(prices)
        yield "trades, discrete", LrvxTradingEnv(trades=own, window_size=2, **kwargs), 1
        yield "trades, continuous", LrvxTradingEnv(
            trades=own, window_size=2, action_mode="continuous", **kwargs
        ), [0.5, 0.0, 0.0]
        crosses = [1.0, 5.0, POST_ONLY]
        for name, action in (("stack", [0.5, 0.0, GTC]), ("stack, refused", crosses)):
            yield name, make_env(prices, max_position=1.0, reject_penalty=2.0, **kwargs), action
        for name, action in (("symbols", [0.5, 0.0, GTC]), ("symbols, refused", crosses)):
            yield name, LrvxTradingEnv.from_venue_stack(
                make_stack(), tapes={1: own, 2: tape(prices, start=SECOND + 1)}, qty=1.0,
                max_position=1.0, window_size=2, tick_size=0.1, reject_penalty=2.0, **kwargs
            ), {"1": action, "2": action}

    def test_the_context_has_the_default_reward(self) -> None:
        contexts = []

        def triple(env, context):
            contexts.append(context)
            return 3.0 * context["reward"]

        for (name, plain_env, action), (_, env, _) in zip(
            self.envs(), self.envs(reward_fn=triple)
        ):
            with self.subTest(name):
                contexts.clear()
                plain_env.reset()
                env.reset()
                total = 0.0
                for _ in range(5):
                    _, expected, _, _, info = plain_env.step(action)
                    _, reward, _, _, given = env.step(action)
                    self.assertEqual(contexts[-1]["reward"], expected)
                    self.assertAlmostEqual(reward, 3.0 * expected, places=9)
                    self.assertNotIn("reward", info)
                    self.assertNotIn("reward", given)
                    total += abs(expected)
                self.assertGreater(total, 0.0)


class EpisodeEndTests(unittest.TestCase):
    def test_a_step_past_the_last_trade(self) -> None:
        own = tape([100.0] * 3)
        symbols = LrvxTradingEnv.from_venue_stack(
            make_stack(), tapes={1: own[:2], 2: tape([50.0], start=SECOND + 1)}, qty=1.0,
            window_size=2,
        )
        for name, env, action in (
            ("trades, discrete", LrvxTradingEnv(trades=own), 0),
            ("trades, continuous", LrvxTradingEnv(trades=own, action_mode="continuous"), HOLD),
            ("stack, discrete", make_env([100.0] * 3, action_mode="discrete"), 0),
            ("stack, continuous", make_env([100.0] * 3), HOLD),
            ("symbols", symbols, {"1": HOLD, "2": HOLD}),
        ):
            with self.subTest(name):
                with self.assertRaisesRegex(RuntimeError, "before the first step"):
                    env.step(action)
                for _ in range(2):
                    env.reset()
                    ends = [env.step(action)[3] for _ in range(3)]
                    self.assertEqual(ends, [False, False, True])
                    for _ in range(2):
                        with self.assertRaises(RuntimeError):
                            env.step(action)

    def test_reset_tells_the_starting_equity(self) -> None:
        symbols = LrvxTradingEnv.from_venue_stack(
            make_stack(equity=700.0), tapes={1: tape([100.0] * 3), 2: tape([50.0] * 3)}, qty=1.0,
        )
        for env, action in (
            (make_env([100.0] * 3, stack=make_stack(equity=700.0)), [1.0, 0.0, 0.0]),
            (symbols, {"1": [1.0, 0.0, 0.0], "2": [1.0, 0.0, 0.0]}),
        ):
            for _ in range(2):
                self.assertEqual(env.reset()[1]["equity_at_mark"], 700.0)
                self.assertLess(env.step(action)[-1]["equity_at_mark"], 700.0)
        self.assertNotIn("equity_at_mark", LrvxTradingEnv(trades=tape([100.0])).reset()[1])

    def test_steps_after_a_liquidation(self) -> None:
        stack = make_stack(equity=100.0)
        env = make_env(
            [100.0, 100.0, 20.0, 20.0, 20.0], stack=stack, qty=10.0, action_mode="discrete"
        )
        env.reset()
        env.step(1)
        env.step(0)
        self.assertTrue(env.step(0)[2])
        self.assertFalse(env.step(0)[3])
        self.assertTrue(env.step(0)[3])
        with self.assertRaises(RuntimeError):
            env.step(0)


class BadActionTests(unittest.TestCase):
    BAD = (
        [float("nan"), 0.0, 0.0], [0.5, float("nan"), 0.0], [0.5, 0.0, float("nan")],
        [float("inf"), 0.0, 0.0], [0.5, float("-inf"), 0.0], [], [0.5], [0.5, 0.0],
        [0.5, 0.0, 0.0, 0.0], 0.5, None,
    )

    def test_an_action_that_is_not_three_finite_numbers(self) -> None:
        own = tape([100.0] * 3)
        for name, env, wrap in (
            ("trades", LrvxTradingEnv(trades=own, action_mode="continuous"), lambda a: a),
            ("stack", make_env([100.0] * 3), lambda a: a),
            ("symbols", LrvxTradingEnv.from_venue_stack(
                make_stack(), tapes={1: own, 2: own}, qty=1.0, window_size=2
            ), lambda a: {"1": HOLD, "2": a}),
        ):
            env.reset()
            for action in self.BAD:
                if name == "symbols" and action is None:
                    continue  # no action for this symbol
                with self.subTest(name, action=action):
                    with self.assertRaises(ValueError):
                        env.step(wrap(action))
            # None of them was a step.
            self.assertFalse(env.step(wrap(HOLD))[3])

    def test_out_of_bounds_is_clipped(self) -> None:
        env = make_env([100.0] * 6, max_position=1.0, max_price_offset_ticks=5)
        env.reset()
        env.step(HOLD)
        for action, clipped in (
            ([1.0, -5.0, 2.0], False), ([1.5, -5.0, GTC], True), ([1.0, -9.0, GTC], True),
            ([1.0, -5.0, 3.0], True),
        ):
            with self.subTest(action=action):
                with warnings.catch_warnings(record=True) as caught:
                    warnings.simplefilter("always")
                    *_, info = env.step(action)
                self.assertEqual(info["action_clipped"], clipped)
                self.assertEqual(
                    [w.category for w in caught], [RuntimeWarning] if clipped else []
                )
                # All of them are the same order: full size, five ticks away.
                (order,) = env._open_orders.values()
                self.assertEqual(order["qty_remaining"], 1.0)
                self.assertAlmostEqual(order["price"], 99.5, places=9)


class ObservationSpaceTests(unittest.TestCase):
    def check(self, env, observation) -> None:
        self.assertTrue(env.observation_space.contains(observation), observation)
        parts = observation.values() if isinstance(observation, dict) else [observation]
        for part in parts:
            self.assertIsInstance(part, np.ndarray)
            self.assertEqual(part.dtype, np.float64)

    def test_orders_for_twice_the_largest_position(self) -> None:
        for sign in (1.0, -1.0):
            for size in (0.3, 1.0, 700.0):
                with self.subTest(sign=sign, size=size):
                    env = make_env([100.0] * 5, qty=size, max_position=size)
                    self.check(env, env.reset()[0])
                    env.step(HOLD)
                    env.step([-sign, 0.0, GTC])
                    observation = env.step([sign, -5.0, GTC])[0]
                    self.assertAlmostEqual(observation[2], -sign * size, places=7)
                    self.assertAlmostEqual(observation[4], 2.0 * sign, places=7)
                    self.check(env, observation)

    def test_every_mode(self) -> None:
        prices = [100.0, 1.0, 1e5, 100.0, 0.1, 100.0]
        own = tape(prices)
        for name, env, actions in (
            ("trades, discrete", LrvxTradingEnv(trades=own), [1, 2, 0]),
            ("trades, continuous", LrvxTradingEnv(trades=own, action_mode="continuous"),
             [[1.0, 0.0, 0.0], [-1.0, 0.0, 0.0], [0.3, 0.0, 0.0]]),
            ("stack", make_env(prices, stack=make_stack(1e9)),
             [[1.0, -50.0, GTC], [-1.0, -50.0, GTC], [0.5, 0.0, GTC]]),
            ("symbols", LrvxTradingEnv.from_venue_stack(
                make_stack(1e9), tapes={1: own, 2: tape(prices, start=SECOND + 1)}, qty=1.0,
                max_position=1.0, window_size=2, tick_size=0.1,
            ), [{"1": [1.0, -50.0, GTC], "2": [-1.0, -50.0, GTC]}, {"2": [1.0, 0.0, GTC]}, {}]),
        ):
            with self.subTest(name):
                self.check(env, env.reset()[0])
                for i in range(len(prices)):
                    self.check(env, env.step(actions[i % 3])[0])

    def test_the_oldest_orders_get_the_slots(self) -> None:
        env = make_env([100.0] * 6, max_position=1.0, n_open_slots=2)
        env.reset()
        env.step(HOLD)
        slots = []
        for action in ([0.2, -5.0, GTC], [0.5, -10.0, GTC], [0.9, -20.0, GTC]):
            slots.append(env.step(action)[0][-8:].reshape(2, 4)[:, [0, 2]])
        first, second = [0.2, -0.1], [0.3, -0.2]
        np.testing.assert_allclose(slots[0], [first, [0.0, 0.0]], atol=1e-7)
        np.testing.assert_allclose(slots[1], [first, second], atol=1e-7)
        np.testing.assert_allclose(slots[2], [first, second], atol=1e-7)

    def test_each_symbol_has_its_own_position_and_pnl(self) -> None:
        env = LrvxTradingEnv.from_venue_stack(
            make_stack(),
            tapes={1: tape([100.0, 100.0, 103.0]),
                   2: tape([50.0, 50.0, 48.0], start=SECOND + SECOND // 2)},
            qty=1.0, max_position=1.0, window_size=2, tick_size=0.1,
        )
        env.reset()
        for action in ({}, {}, {"1": [1.0, 0.0, GTC]}, {"2": [-0.5, 0.0, GTC]}, {}, {}):
            observation = env.step(action)[0]
        np.testing.assert_allclose(observation["1"][2:4], [1.0, 3.0], atol=1e-9)
        np.testing.assert_allclose(observation["2"][2:4], [-0.5, 1.0], atol=1e-9)

    def test_the_age_of_an_order_is_in_trades_of_its_symbol(self) -> None:
        env = LrvxTradingEnv.from_venue_stack(
            make_stack(),
            tapes={1: tape([100.0] * 6), 2: tape([50.0] * 6, start=SECOND + SECOND // 2)},
            qty=1.0, max_position=1.0, window_size=10, tick_size=0.1, n_open_slots=1,
        )
        env.reset()
        for _ in range(4):
            env.step({})
        ages = []
        for _ in range(4):
            observation = env.step({"1": [1.0, -5.0, GTC]})[0]
            size, age, distance, _ = observation["1"][-4:]
            self.assertAlmostEqual(size, 1.0)
            self.assertAlmostEqual(distance, -0.1)
            ages.append(round(age * 10))
        self.assertEqual(ages, [1, 1, 2, 2])


def backtest(stack, strategy=None, prices=(100.0,), fee_rate=0.0, equity=1e6):
    """Runs a backtest on the stack and returns its statistics."""
    registry = lrvx.SymbolRegistry()
    symbol = int(registry.add_symbol("x", "BTCUSDT", tick_size=0.1))
    runner = lrvx.BacktestRunner(registry, fee_rate, equity)
    runner.set_venue_stack(stack)
    runner.set_strategy(strategy(symbol) if strategy else lrvx.Strategy([symbol]))
    with tempfile.TemporaryDirectory() as folder:
        writer = lrvx.DataWriter(folder, 256, 0)
        for ts, price, qty, side in tape(prices):
            writer.write_trade(ts, ts, price, qty, 0, symbol, side)
        writer.close()
        return runner.run_tape(folder)


class _BuyOnce(lrvx.Strategy):
    def __init__(self, symbol):
        super().__init__([symbol])
        self.symbol, self.sent = symbol, False

    def on_trade(self, ctx, trade):
        if not self.sent:
            self.sent = True
            self.emit_market_buy(self.symbol, 1.0)


class BacktestOnTheStackTests(unittest.TestCase):
    def test_an_env_after_a_backtest_on_the_same_stack(self) -> None:
        for strategy in (None, _BuyOnce):
            stack = make_stack()
            backtest(stack, strategy)
            gc.collect()
            env = make_env([100.0] * 4, stack=stack, max_position=1.0)
            env.reset()
            for _ in range(4):
                *_, info = env.step([1.0, 0.0, 0.0])
            self.assertEqual(info["position"], 1.0)
            self.assertEqual(len(fills(env)), 1)

    def test_a_backtest_after_another_on_the_same_stack(self) -> None:
        stack = make_stack()
        first = backtest(stack, _BuyOnce, [100.0, 101.0])
        gc.collect()
        self.assertEqual(first["unrealized_pnl"], 1.0)
        self.assertEqual(backtest(stack, _BuyOnce, [100.0, 101.0])["unrealized_pnl"], 1.0)

    def test_the_fee_of_a_position_left_open(self) -> None:
        stack = make_stack(equity=1e4)
        stats = backtest(stack, _BuyOnce, [100.0, 101.0, 104.0], equity=1e4)
        fill, = stack.executor().fills_list()
        fee = make_stack().fees().fee_for(fill["timestamp_ns"], fill["price"], False)
        self.assertGreater(fee, 0.0)
        self.assertEqual(stats["total_trades"], 0)
        self.assertAlmostEqual(stats["total_fees"], fee, places=6)
        self.assertAlmostEqual(stats["final_equity"], 1e4 + 104.0 - fill["price"] - fee, places=6)


class ExecutorOfTheRunnerTests(unittest.TestCase):
    def setUp(self) -> None:
        self.registry = lrvx.SymbolRegistry()
        self.symbol = int(self.registry.add_symbol("x", "BTCUSDT", tick_size=0.1))
        self.runner = lrvx.BacktestRunner(self.registry, 0.0, 1e6)
        self.runner.set_strategy(lrvx.Strategy([self.symbol]))

    def takes_an_order_off_the_tick(self, stack) -> bool:
        """Only an executor that knows the ticks of the runner refuses it."""
        executor = stack.executor()
        executor.on_trade_qty(self.symbol, 100.0, 5.0, True)
        executor.submit_order(id=1, side="buy", price=100.05, quantity=1.0, type="limit",
                              symbol=self.symbol, account_id=1)
        return bool(executor.fills_list())

    def test_the_stack_in_use_knows_the_ticks(self) -> None:
        stack = make_stack()
        self.runner.set_venue_stack(stack)
        self.assertFalse(self.takes_an_order_off_the_tick(stack))

    def test_another_stack_lets_the_first_one_go(self) -> None:
        first, second = make_stack(), make_stack()
        self.runner.set_venue_stack(first)
        self.runner.set_venue_stack(second)
        self.assertTrue(self.takes_an_order_off_the_tick(first))
        self.assertFalse(self.takes_an_order_off_the_tick(second))

    def test_none_lets_the_stack_go(self) -> None:
        stack = make_stack()
        self.runner.set_venue_stack(stack)
        self.runner.set_venue_stack(None)
        self.assertTrue(self.takes_an_order_off_the_tick(stack))


class FillsListTests(unittest.TestCase):
    def test_the_first_fills_can_be_left_out(self) -> None:
        for name, executor in (
            ("venue", make_stack().executor()), ("simulated", lrvx.SimulatedExecutor())
        ):
            with self.subTest(name):
                self.assertEqual(executor.fills_list(0), [])
                self.assertEqual(executor.fills_list(1), [])
                executor.on_trade_qty(1, 100.0, 5.0, True)
                for i in range(4):
                    order = dict(id=i + 1, side="buy", price=100.0, quantity=1.0 + i,
                                 type="market", symbol=1)
                    if name == "venue":
                        order["account_id"] = 1
                    executor.submit_order(**order)
                everything = executor.fills_list()
                self.assertEqual([f["order_id"] for f in everything], [1, 2, 3, 4])
                self.assertEqual(executor.fills_list(first=0), everything)
                for first in range(1, 8):
                    self.assertEqual(executor.fills_list(first), everything[first:])
                self.assertEqual(executor.fills_list(first=2**40), [])
                # It counts from the oldest fill, not from the end.
                with self.assertRaises(TypeError):
                    executor.fills_list(-1)


if __name__ == "__main__":
    unittest.main()
