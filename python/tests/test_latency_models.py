"""Tests for ``lrvx.latency_models``."""
from __future__ import annotations

import decimal
import fractions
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


SEC = 1_000_000_000
START = 10**18


class Buy(lrvx.Strategy):
    def __init__(self, symbols, orders):
        super().__init__(symbols)
        self.orders = orders
        self.fills = []

    def on_trade(self, ctx, trade) -> None:
        if trade.price < 100.0 + self.orders:
            self.market_buy(1.0)

    def on_fill(self, ctx, event) -> None:
        self.fills.append((event.exchange_ts_ns, event.fill_price))


def fills_with(latency, orders=1):
    """The fills of a market order at 100.0 and of one on each trade after it, a second apart."""
    timestamps = np.arange(20, dtype=np.int64) * SEC + START
    prices = 100.0 + np.arange(20, dtype=np.float64)
    registry = lrvx.SymbolRegistry()
    symbol = registry.add_symbol("binance", "BTCUSDT", tick_size=0.01)
    strategy = Buy([symbol], orders)
    runner = lrvx.BacktestRunner(registry, latency=latency)
    runner.set_strategy(strategy)
    runner.run_ohlcv(timestamps, prices, "BTCUSDT")
    return strategy.fills


FILLED_AFTER = {seconds: [(START + seconds * SEC, 100.0 + seconds)] for seconds in (5, 7)}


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
        class FiveSeconds(lm.LatencyModel):
            def feed_delay(self) -> int:
                return 0

            def order_delay(self) -> int:
                return 5 * SEC

            def fill_delay(self) -> int:
                return 0

        self.assertEqual(fills_with(lrvx.ConstantLatency(0, 5 * SEC, 0)), FILLED_AFTER[5])
        self.assertEqual(fills_with(FiveSeconds()), FILLED_AFTER[5])


def returning(value):
    class Returning(lm.LatencyModel):
        def feed_delay(self):
            return value

        def order_delay(self):
            return value

        def fill_delay(self):
            return value

    return Returning()


class ReturnedDelayTests(unittest.TestCase):
    """What the methods of a Python model may return."""

    def test_any_real_number_is_a_delay_and_its_fraction_is_dropped(self) -> None:
        for value, ns in (
            (5.9, 5),
            (5e9, 5 * SEC),
            (-0.5, 0),
            (-5e30 / 1e20, 0),
            (True, 1),
            (np.int64(7), 7),
            (np.float64(7.9), 7),
            (np.float32(7.5), 7),
            (np.array(7), 7),
            (np.array(7.5), 7),
            (decimal.Decimal("7.9"), 7),
            (fractions.Fraction(15, 2), 7),
            # Integers a double cannot hold.
            (2**53 + 1, 2**53 + 1),
            (2**63 - 1, 2**63 - 1),
        ):
            with self.subTest(value=value):
                self.assertEqual(returning(value).sample().to_dict(),
                                 {"feed_ns": ns, "order_ns": ns, "fill_ns": ns})

    def test_what_is_not_a_number_is_refused_by_the_name_of_the_method(self) -> None:
        for value, kind in ((None, "NoneType"), ("5", "str"), (1j, "complex"), ([5], "list"),
                            (np.timedelta64(5, "s"), "numpy.timedelta64"),
                            (np.array([5.0, 6.0]), "numpy.ndarray")):
            with self.subTest(value=value):
                with self.assertRaisesRegex(
                        TypeError, r"^Returning\.feed_delay\(\) has to return a number of "
                                   f"nanoseconds, not {kind}$"):
                    returning(value).sample()

    def test_a_number_that_is_no_delay_is_refused(self) -> None:
        for value in (float("nan"), float("inf"), float("-inf"), 2.0**63, 2**63, 2**70, -(2**70)):
            with self.subTest(value=value):
                with self.assertRaisesRegex(
                        ValueError, r"^Returning\.feed_delay\(\) returned .*, "
                                    "which is not a delay in nanoseconds$"):
                    returning(value).sample()

    def test_each_method_is_named_in_its_own_error(self) -> None:
        for name in ("feed_delay", "order_delay", "fill_delay"):
            with self.subTest(name=name):
                model = returning(0)
                setattr(model, name, lambda: None)
                with self.assertRaisesRegex(TypeError, rf"^Returning\.{name}\(\) has to return"):
                    model.sample()

    def test_an_error_of_the_model_is_passed_on(self) -> None:
        class Broken:
            def __float__(self):
                raise RuntimeError("no delay today")

        class Raises(lm.ConstantLatency):
            def feed_delay(self):
                raise RuntimeError("no delay today")

        for model in (returning(Broken()), Raises()):
            with self.assertRaisesRegex(RuntimeError, "no delay today"):
                model.sample()

    def test_a_float_delays_the_order_of_a_backtest(self) -> None:
        self.assertEqual(fills_with(returning(5e9)), FILLED_AFTER[5])

    def test_a_run_whose_model_failed_raises_the_first_error(self) -> None:
        class Fails(lm.ConstantLatency):
            answers = iter(())

            def order_delay(self):
                answer = next(self.answers)
                if isinstance(answer, Exception):
                    raise answer
                return answer

        no_delay = RuntimeError("no delay today")
        for answers, error, text in (
            ([no_delay, None], RuntimeError, "^no delay today$"),
            ([None], TypeError, r"^Fails\.order_delay\(\) has to return a number"),
            ([float("nan")], ValueError, r"^Fails\.order_delay\(\) returned nan, "),
        ):
            with self.subTest(answers=answers):
                model = Fails()
                model.answers = iter(answers)
                with self.assertRaisesRegex(error, text) as caught:
                    fills_with(model, orders=len(answers))
                if error is RuntimeError:
                    self.assertIs(caught.exception, no_delay)
                # The error belongs to that run, not to the next one.
                model.answers = iter([5 * SEC])
                self.assertEqual(fills_with(model), FILLED_AFTER[5])

    def test_an_error_before_the_run_is_not_raised_by_it(self) -> None:
        model = returning(None)
        with self.assertRaises(TypeError):
            model.sample()
        for name in ("feed_delay", "order_delay", "fill_delay"):
            setattr(model, name, lambda: 5 * SEC)
        self.assertEqual(fills_with(model), FILLED_AFTER[5])


# Each built-in model answering 1, 2 and 3.
BUILT_IN = (
    (lm.ConstantLatency, (1, 2, 3)),
    (lm.GaussianLatency, (1, 0, 2, 0, 3, 0)),
    (lm.EmpiricalLatency, ([1], [2], [3])),
    (lm.ExponentialLatency, (0, 0, 0)),
)


class BuiltInSubclassTests(unittest.TestCase):
    """A Python class derived from one of the built-in models."""

    def test_the_methods_it_defines_are_called_and_the_rest_are_the_models(self) -> None:
        for base, args in BUILT_IN:
            for name in ("feed", "order", "fill"):
                with self.subTest(base=base.__name__, name=name):
                    derived = type("Derived", (base,), {f"{name}_delay": lambda self: 700})
                    expected = base(*args).sample().to_dict()
                    expected[f"{name}_ns"] = 700
                    self.assertEqual(derived(*args).sample().to_dict(), expected)

    def test_a_subclass_that_defines_nothing_is_the_model(self) -> None:
        for base, args in BUILT_IN:
            with self.subTest(base=base.__name__):
                derived = type("Derived", (base,), {})
                self.assertEqual(derived(*args).sample().to_dict(), base(*args).sample().to_dict())

    def test_super_is_the_model_itself(self) -> None:
        for base, args in BUILT_IN:
            class Slower(base):  # type: ignore[valid-type, misc]
                def feed_delay(self) -> int:
                    return super().feed_delay() + 100

                def order_delay(self) -> int:
                    return self.model_order_delay() + 100

                def model_order_delay(self) -> int:
                    return super().order_delay()

                def fill_delay(self) -> int:
                    own = super().fill_delay
                    return max([own() for _ in range(3)]) + 100

            with self.subTest(base=base.__name__):
                self.assertEqual(
                    Slower(*args).sample().to_dict(),
                    {name: ns + 100 for name, ns in base(*args).sample().to_dict().items()})

    def test_a_method_that_calls_another_gets_the_override(self) -> None:
        class SameBothWays(lm.ConstantLatency):
            def feed_delay(self) -> int:
                return self.order_delay()

            def order_delay(self) -> int:
                return 700

        self.assertEqual(SameBothWays(1, 2, 3).sample().to_dict(),
                         {"feed_ns": 700, "order_ns": 700, "fill_ns": 3})

    def test_a_method_can_be_replaced_between_calls(self) -> None:
        class Derived(lm.ConstantLatency):
            pass

        model = Derived(1, 2, 3)
        self.assertEqual(model.sample().order_ns, 2)
        model.order_delay = lambda: 700
        self.assertEqual(model.sample().order_ns, 700)
        del model.order_delay
        self.assertEqual(model.sample().order_ns, 2)
        Derived.order_delay = lambda self: 800
        self.assertEqual(model.sample().order_ns, 800)

    def test_reset_of_a_subclass_reaches_the_model(self) -> None:
        class Counting(lm.GaussianLatency):
            seeds: list = []

            def reset(self, seed: int = 0) -> None:
                self.seeds.append(seed)
                super().reset(seed)

        plain = lm.GaussianLatency(1_000, 100, seed=5)
        model = Counting(1_000, 100, seed=6)
        model.reset(5)
        self.assertEqual(Counting.seeds, [5])
        self.assertEqual([model.feed_delay() for _ in range(5)],
                         [plain.feed_delay() for _ in range(5)])

    def test_the_base_class_has_no_delay_of_its_own(self) -> None:
        class Asks(lm.LatencyModel):
            def feed_delay(self) -> int:
                return super().feed_delay()

        with self.assertRaisesRegex(TypeError, r"must implement feed_delay\(\)"):
            Asks().sample()
        for name in ("feed_delay", "order_delay", "fill_delay"):
            with self.assertRaisesRegex(TypeError, rf"must implement {name}\(\)"):
                getattr(lm.LatencyModel(), name)()

    def test_the_runner_takes_one_overridden_method(self) -> None:
        class SlowOrders(lm.ConstantLatency):
            def order_delay(self) -> int:
                return super().order_delay() + 2 * SEC

        self.assertEqual(fills_with(SlowOrders(0, 5 * SEC, 0)), FILLED_AFTER[7])

    def test_the_runner_refuses_a_method_that_cannot_be_called(self) -> None:
        class NonCallable(lm.ConstantLatency):
            order_delay = None

        with self.assertRaisesRegex(TypeError, "must implement order_delay$"):
            lrvx.BacktestRunner(lrvx.SymbolRegistry(), latency=NonCallable())


if __name__ == "__main__":
    unittest.main()
