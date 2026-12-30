"""Tests for ``lrvx.latency_models``."""
from __future__ import annotations

import statistics
import sys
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


class ConstantTests(unittest.TestCase):
    def test_returns_configured_values(self) -> None:
        m = lm.ConstantLatency(feed_ns=100, order_ns=200, fill_ns=300)
        self.assertEqual(m.feed_delay(), 100)
        self.assertEqual(m.order_delay(), 200)
        self.assertEqual(m.fill_delay(), 300)

    def test_sample_returns_all_three_components(self) -> None:
        m = lm.ConstantLatency(feed_ns=10, order_ns=20, fill_ns=30)
        s = m.sample()
        self.assertEqual(s.feed_ns, 10)
        self.assertEqual(s.order_ns, 20)
        self.assertEqual(s.fill_ns, 30)

    def test_negative_values_rejected(self) -> None:
        with self.assertRaises(ValueError):
            lm.ConstantLatency(feed_ns=-1)

    def test_zero_default_is_instant(self) -> None:
        m = lm.ConstantLatency()
        self.assertEqual(m.sample().to_dict(),
                         {"feed_ns": 0, "order_ns": 0, "fill_ns": 0})


class GaussianTests(unittest.TestCase):
    def test_distribution_matches_expected_mean(self) -> None:
        m = lm.GaussianLatency(
            feed_mean_ns=1_000, feed_stddev_ns=100,
            order_mean_ns=2_000, order_stddev_ns=200,
            fill_mean_ns=3_000, fill_stddev_ns=300,
            seed=42,
        )
        n = 2_000
        feed = [m.feed_delay() for _ in range(n)]
        order = [m.order_delay() for _ in range(n)]
        fill = [m.fill_delay() for _ in range(n)]
        self.assertAlmostEqual(statistics.mean(feed), 1_000, delta=50)
        self.assertAlmostEqual(statistics.mean(order), 2_000, delta=80)
        self.assertAlmostEqual(statistics.mean(fill), 3_000, delta=120)

    def test_zero_stddev_returns_constant(self) -> None:
        m = lm.GaussianLatency(feed_mean_ns=500, feed_stddev_ns=0)
        for _ in range(20):
            self.assertEqual(m.feed_delay(), 500)

    def test_clamped_to_non_negative(self) -> None:
        m = lm.GaussianLatency(feed_mean_ns=1, feed_stddev_ns=1_000_000, seed=1)
        for _ in range(50):
            self.assertGreaterEqual(m.feed_delay(), 0)

    def test_seed_reproducible(self) -> None:
        a = lm.GaussianLatency(feed_mean_ns=1_000, feed_stddev_ns=100, seed=7)
        b = lm.GaussianLatency(feed_mean_ns=1_000, feed_stddev_ns=100, seed=7)
        for _ in range(20):
            self.assertEqual(a.feed_delay(), b.feed_delay())


class ExponentialTests(unittest.TestCase):
    def test_distribution_mean_close_to_expected(self) -> None:
        m = lm.ExponentialLatency(feed_mean_ns=1_000, seed=99)
        n = 5_000
        samples = [m.feed_delay() for _ in range(n)]
        # Exponential mean equals 1 / rate. With rate = 1/mean, the
        # sample mean should be close to mean. 5% tolerance is loose
        # but bounded.
        self.assertAlmostEqual(statistics.mean(samples), 1_000, delta=80)

    def test_zero_mean_returns_zero(self) -> None:
        m = lm.ExponentialLatency(feed_mean_ns=0, order_mean_ns=0, fill_mean_ns=0)
        for _ in range(20):
            self.assertEqual(m.sample().to_dict(),
                             {"feed_ns": 0, "order_ns": 0, "fill_ns": 0})

    def test_negative_mean_rejected(self) -> None:
        with self.assertRaises(ValueError):
            lm.ExponentialLatency(feed_mean_ns=-1)


class EmpiricalTests(unittest.TestCase):
    def test_only_returns_observed_values(self) -> None:
        m = lm.EmpiricalLatency(
            feed_samples=[100, 200, 300],
            order_samples=[10],
            fill_samples=[1, 2],
            seed=11,
        )
        seen_feed = {m.feed_delay() for _ in range(50)}
        seen_order = {m.order_delay() for _ in range(50)}
        seen_fill = {m.fill_delay() for _ in range(50)}
        self.assertTrue(seen_feed.issubset({100, 200, 300}))
        self.assertEqual(seen_order, {10})
        self.assertTrue(seen_fill.issubset({1, 2}))

    def test_a_component_without_samples_is_instant(self) -> None:
        m = lm.EmpiricalLatency(order_samples=[10])
        self.assertEqual(m.sample().to_dict(), {"feed_ns": 0, "order_ns": 10, "fill_ns": 0})

    def test_empty_arrays_rejected(self) -> None:
        with self.assertRaises(ValueError):
            lm.EmpiricalLatency()

    def test_negative_value_rejected(self) -> None:
        with self.assertRaises(ValueError):
            lm.EmpiricalLatency(feed_samples=[100, -1])

    def test_calibrate_helper_returns_empirical(self) -> None:
        m = lm.calibrate_from_samples(
            feed_samples=[1, 2, 3],
            order_samples=[10, 20],
            fill_samples=[100],
        )
        self.assertIsInstance(m, lm.EmpiricalLatency)


class ResetTests(unittest.TestCase):
    def test_gaussian_reset_restarts_sequence(self) -> None:
        m = lm.GaussianLatency(feed_mean_ns=1_000, feed_stddev_ns=100, seed=5)
        first_run = [m.feed_delay() for _ in range(5)]
        m.reset(seed=5)
        second_run = [m.feed_delay() for _ in range(5)]
        self.assertEqual(first_run, second_run)


class PythonSubclassTests(unittest.TestCase):
    def test_sample_calls_documented_methods_and_clamps_negative_values(self) -> None:
        class Custom(lm.LatencyModel):
            def feed_delay(self) -> int:
                return 1

            def order_delay(self) -> int:
                return -2

            def fill_delay(self) -> int:
                return 3

        self.assertEqual(Custom().sample().to_dict(),
                         {"feed_ns": 1, "order_ns": 0, "fill_ns": 3})

    def test_runner_rejects_missing_or_legacy_method_names(self) -> None:
        class Missing(lm.LatencyModel):
            def feed_delay(self) -> int:
                return 0

            def order_delay(self) -> int:
                return 0

        class Legacy(lm.LatencyModel):
            def feedDelay(self) -> int:
                return 0

            def orderDelay(self) -> int:
                return 0

            def fillDelay(self) -> int:
                return 0

        class NonCallable(lm.LatencyModel):
            feed_delay = None

            def order_delay(self) -> int:
                return 0

        registry = lrvx.SymbolRegistry()
        with self.assertRaisesRegex(TypeError, "fill_delay"):
            lrvx.BacktestRunner(registry, latency=Missing())
        with self.assertRaisesRegex(TypeError, "feed_delay.*order_delay.*fill_delay"):
            lrvx.BacktestRunner(registry, latency=Legacy())
        with self.assertRaisesRegex(TypeError, "feed_delay.*fill_delay"):
            lrvx.BacktestRunner(registry, latency=NonCallable())

    def test_python_subclass_matches_constant_latency_backtest(self) -> None:
        sec = 1_000_000_000
        start = 10**18
        timestamps = np.arange(20, dtype=np.int64) * sec + start
        prices = 100.0 + np.arange(20, dtype=np.float64)

        class FiveSeconds(lm.LatencyModel):
            def feed_delay(self) -> int:
                return 0

            def order_delay(self) -> int:
                return 5 * sec

            def fill_delay(self) -> int:
                return 0

        class BuyOnce(lrvx.Strategy):
            def __init__(self, symbols):
                super().__init__(symbols)
                self.fills = []

            def on_trade(self, ctx, trade) -> None:
                if trade.price == 100.0:
                    self.market_buy(1.0)

            def on_fill(self, ctx, event) -> None:
                self.fills.append((event.exchange_ts_ns, event.fill_price))

        def run(latency):
            registry = lrvx.SymbolRegistry()
            symbol = registry.add_symbol("binance", "BTCUSDT", tick_size=0.01)
            strategy = BuyOnce([symbol])
            runner = lrvx.BacktestRunner(registry, latency=latency)
            runner.set_strategy(strategy)
            runner.run_ohlcv(timestamps, prices, "BTCUSDT")
            return strategy.fills

        constant = run(lrvx.ConstantLatency(0, 5 * sec, 0))
        custom = run(FiveSeconds())
        self.assertEqual(len(constant), 1)
        self.assertEqual(custom, constant)
        self.assertEqual(constant[0], (start + 5 * sec, 105.0))


if __name__ == "__main__":
    unittest.main()
