"""Tests for ``lrvx.portfolio_risk.PortfolioRiskAggregator``."""
from __future__ import annotations

import sys
import threading
import unittest
from pathlib import Path
from typing import List

REPO_ROOT = Path(__file__).resolve().parents[2]
for cand in ("build/python", "build-py312/python"):
    p = REPO_ROOT / cand
    if p.is_dir():
        sys.path.insert(0, str(p))
        break

from lrvx import portfolio_risk as pr  # noqa: E402


class UpdateAndSnapshotTests(unittest.TestCase):
    def test_empty_aggregator_has_zero_totals(self) -> None:
        agg = pr.PortfolioRiskAggregator()
        snap = agg.snapshot()
        self.assertEqual(snap.total_daily_pnl, 0.0)
        self.assertEqual(snap.accounts, [])
        self.assertFalse(snap.kill_switch_active)

    def test_update_adds_strategy_row(self) -> None:
        agg = pr.PortfolioRiskAggregator(initial_equity=100_000)
        agg.update("a", realized_pnl=50.0, unrealized_pnl=10.0,
                   gross_exposure=1000.0, net_exposure=500.0)
        snap = agg.snapshot()
        self.assertEqual(len(snap.accounts), 1)
        self.assertAlmostEqual(snap.total_daily_pnl, 60.0)
        self.assertAlmostEqual(snap.total_gross_exposure, 1000.0)

    def test_partial_update_keeps_other_fields(self) -> None:
        agg = pr.PortfolioRiskAggregator()
        agg.update("a", realized_pnl=100.0, gross_exposure=500.0)
        agg.update("a", unrealized_pnl=50.0)  # only updates unrealized
        snap = agg.snapshot()
        self.assertEqual(snap.accounts[0].realized_pnl, 100.0)
        self.assertEqual(snap.accounts[0].unrealized_pnl, 50.0)
        self.assertEqual(snap.accounts[0].gross_exposure, 500.0)

    def test_unknown_field_raises(self) -> None:
        agg = pr.PortfolioRiskAggregator()
        with self.assertRaises(AttributeError):
            agg.update("a", bogus_field=1.0)

    def test_remove_strategy(self) -> None:
        agg = pr.PortfolioRiskAggregator()
        agg.update("a", gross_exposure=100.0)
        agg.update("b", gross_exposure=200.0)
        agg.remove("a")
        self.assertEqual(len(agg.snapshot().accounts), 1)


class DrawdownTests(unittest.TestCase):
    def test_drawdown_triggers_kill_switch(self) -> None:
        breaches: List[pr.Breach] = []
        agg = pr.PortfolioRiskAggregator(
            rules=pr.RiskRules(max_drawdown_pct=0.10),
            initial_equity=100_000,
            on_breach=lambda b: breaches.extend(b),
        )
        # Push equity up to 110k, then drop to 95k → 13.6% drawdown
        agg.update("a", realized_pnl=10_000)
        snap1 = agg.snapshot()
        self.assertFalse(snap1.kill_switch_active)
        self.assertAlmostEqual(snap1.peak_equity, 110_000)

        agg.update("a", realized_pnl=-15_000)  # equity 100k - 15k = 85k
        snap2 = agg.snapshot()
        self.assertTrue(snap2.kill_switch_active)
        self.assertGreater(len(breaches), 0)
        self.assertEqual(breaches[0].rule, "max_drawdown_pct")

    def test_drawdown_below_limit_keeps_switch_off(self) -> None:
        agg = pr.PortfolioRiskAggregator(
            rules=pr.RiskRules(max_drawdown_pct=0.20),
            initial_equity=100_000,
        )
        agg.update("a", realized_pnl=-5_000)  # 5% drawdown
        self.assertFalse(agg.snapshot().kill_switch_active)


class DailyLossTests(unittest.TestCase):
    def test_daily_loss_breach(self) -> None:
        agg = pr.PortfolioRiskAggregator(
            rules=pr.RiskRules(max_daily_loss=1_000),
        )
        agg.update("a", realized_pnl=-1_500)
        snap = agg.snapshot()
        self.assertTrue(snap.kill_switch_active)
        rules = [b.rule for b in snap.breaches]
        self.assertIn("max_daily_loss", rules)


class GrossExposureTests(unittest.TestCase):
    def test_gross_exposure_breach(self) -> None:
        agg = pr.PortfolioRiskAggregator(
            rules=pr.RiskRules(max_gross_exposure=10_000),
        )
        agg.update("a", gross_exposure=6_000)
        agg.update("b", gross_exposure=7_000)
        self.assertTrue(agg.snapshot().kill_switch_active)


class ConcentrationTests(unittest.TestCase):
    def test_concentration_breach(self) -> None:
        agg = pr.PortfolioRiskAggregator(
            rules=pr.RiskRules(max_concentration_pct=0.50),
        )
        agg.update("a", gross_exposure=8_000)
        agg.update("b", gross_exposure=2_000)  # a is 80% of gross
        snap = agg.snapshot()
        self.assertTrue(snap.kill_switch_active)
        rules = [b.rule for b in snap.breaches]
        self.assertIn("max_concentration_pct", rules)

    def test_balanced_concentration_clean(self) -> None:
        # Concentration only fires when 2+ strategies carry gross
        # exposure; one strategy alone is by definition 100% but
        # that's not concentration risk, that's "only one strategy".
        agg = pr.PortfolioRiskAggregator(
            rules=pr.RiskRules(max_concentration_pct=0.60),
        )
        agg.update("a", gross_exposure=4_000)
        agg.update("b", gross_exposure=6_000)
        self.assertFalse(agg.snapshot().kill_switch_active)

    def test_single_strategy_does_not_trip_concentration(self) -> None:
        agg = pr.PortfolioRiskAggregator(
            rules=pr.RiskRules(max_concentration_pct=0.50),
        )
        agg.update("a", gross_exposure=10_000)
        self.assertFalse(agg.snapshot().kill_switch_active)


class CheckOrderTests(unittest.TestCase):
    def test_within_gross_cap_returns_none(self) -> None:
        agg = pr.PortfolioRiskAggregator(
            rules=pr.RiskRules(max_gross_exposure=10_000),
        )
        agg.update("a", gross_exposure=4_000)
        result = agg.check_order(strategy="b", notional=2_000, side="buy")
        self.assertIsNone(result)

    def test_exceeds_gross_cap_returns_breach(self) -> None:
        agg = pr.PortfolioRiskAggregator(
            rules=pr.RiskRules(max_gross_exposure=10_000),
        )
        agg.update("a", gross_exposure=8_000)
        result = agg.check_order(strategy="a", notional=5_000, side="buy")
        self.assertIsNotNone(result)
        self.assertEqual(result.rule, "max_gross_exposure")

    def test_kill_switch_active_blocks_orders(self) -> None:
        agg = pr.PortfolioRiskAggregator(
            rules=pr.RiskRules(max_daily_loss=100),
        )
        agg.update("a", realized_pnl=-200)  # trips
        result = agg.check_order(strategy="b", notional=1, side="buy")
        self.assertIsNotNone(result)
        self.assertEqual(result.rule, "kill_switch_active")

    def test_side_is_case_insensitive_and_unknown_sides_are_rejected(self) -> None:
        agg = pr.PortfolioRiskAggregator(
            rules=pr.RiskRules(max_gross_exposure=1_000),
        )
        agg.update("short", gross_exposure=1_000, net_exposure=-1_000)

        sell = agg.check_order(strategy="short", notional=500, side="SeLl")
        self.assertIsNotNone(sell)
        self.assertEqual(sell.rule, "max_gross_exposure")
        self.assertIsNone(
            agg.check_order(strategy="short", notional=500, side="BuY")
        )
        self.assertIsNone(
            agg.check_order(strategy="short", notional=500, side="ReDuCe")
        )

        for side in ("short", "", "purchase"):
            with self.subTest(side=side):
                invalid = agg.check_order(
                    strategy="short", notional=1, side=side
                )
                self.assertIsNotNone(invalid)
                self.assertEqual(invalid.rule, "invalid_order")
                self.assertIn(side, invalid.detail)

    def test_non_finite_notional_is_rejected(self) -> None:
        agg = pr.PortfolioRiskAggregator()
        for notional in (float("nan"), float("inf"), float("-inf")):
            with self.subTest(notional=notional):
                invalid = agg.check_order(
                    strategy="strategy", notional=notional, side="buy"
                )
                self.assertIsNotNone(invalid)
                self.assertEqual(invalid.rule, "invalid_order")
                self.assertIn("notional", invalid.detail)


class ResetTests(unittest.TestCase):
    def test_reset_clears_switch_until_next_breach(self) -> None:
        agg = pr.PortfolioRiskAggregator(
            rules=pr.RiskRules(max_daily_loss=100),
        )
        agg.update("a", realized_pnl=-200)
        self.assertTrue(agg.snapshot().kill_switch_active)
        agg.reset_kill_switch()
        # PnL hasn't recovered, so the next update re-trips.
        agg.update("a", trade_count=1)
        self.assertTrue(agg.snapshot().kill_switch_active)


class BreachCallbackTests(unittest.TestCase):
    def test_callback_retries_after_exception(self) -> None:
        calls = 0

        def callback(_breaches: List[pr.Breach]) -> None:
            nonlocal calls
            calls += 1
            if calls == 1:
                raise RuntimeError("cancel_all failed")

        agg = pr.PortfolioRiskAggregator(
            rules=pr.RiskRules(max_daily_loss=100),
            on_breach=callback,
        )

        with self.assertLogs("lrvx.portfolio_risk", level="ERROR") as logs:
            # The first callback failure is logged and does not escape update().
            agg.update("a", realized_pnl=-200)
            # The next update retries the still-active breach; this call succeeds.
            agg.update("a", trade_count=1)
            # A successful callback is not repeated for the same breach.
            agg.update("a", trade_count=2)

        self.assertEqual(calls, 2)
        self.assertEqual(len(logs.records), 1)
        self.assertIsNotNone(logs.records[0].exc_info)
        self.assertIn("cancel_all failed", logs.output[0])

    def test_callback_retries_after_breach_clears(self) -> None:
        calls: List[List[pr.Breach]] = []

        def callback(breaches: List[pr.Breach]) -> None:
            calls.append(breaches)
            if len(calls) == 1:
                # Mutating the callback's copy must not corrupt the retry payload.
                breaches[0].value = 0
                raise RuntimeError("cancel_all failed")

        agg = pr.PortfolioRiskAggregator(
            rules=pr.RiskRules(max_daily_loss=100),
            on_breach=callback,
        )

        with self.assertLogs("lrvx.portfolio_risk", level="ERROR") as logs:
            agg.update("a", realized_pnl=-101)
            # The loss recovers, but the native kill switch remains latched
            # and the current breach list becomes empty.
            agg.update("a", realized_pnl=-99)
            cleared = agg.snapshot()
            self.assertTrue(cleared.kill_switch_active)
            self.assertEqual(cleared.breaches, [])

            # Retry the failed payload despite the empty current breach list.
            # A successful retry clears the saved payload.
            agg.update("a", trade_count=1)

        self.assertEqual(len(calls), 2)
        self.assertEqual(calls[0][0].rule, "max_daily_loss")
        self.assertEqual(calls[1][0].rule, "max_daily_loss")
        self.assertEqual(calls[1][0].value, -101)
        self.assertEqual(len(logs.records), 1)
        self.assertIsNotNone(logs.records[0].exc_info)

    def test_reset_during_callback_allows_next_breach_callback(self) -> None:
        calls: List[List[pr.Breach]] = []

        def callback(breaches: List[pr.Breach]) -> None:
            calls.append(breaches)
            if len(calls) == 1:
                agg.reset_kill_switch()

        agg = pr.PortfolioRiskAggregator(
            rules=pr.RiskRules(max_daily_loss=100),
            on_breach=callback,
        )

        agg.update("a", realized_pnl=-200)
        agg.update("a", realized_pnl=-300)

        self.assertEqual(len(calls), 2)

    def test_retry_prefers_current_breaches_over_saved_payload(self) -> None:
        calls: List[List[pr.Breach]] = []

        def callback(breaches: List[pr.Breach]) -> None:
            calls.append(breaches)
            if len(calls) == 1:
                raise RuntimeError("cancel_all failed")

        agg = pr.PortfolioRiskAggregator(
            rules=pr.RiskRules(max_daily_loss=100),
            on_breach=callback,
        )

        with self.assertLogs("lrvx.portfolio_risk", level="ERROR"):
            agg.update("a", realized_pnl=-101)
            agg.update("a", realized_pnl=-200)

        self.assertEqual(len(calls), 2)
        self.assertEqual(calls[1][0].value, -200)

    def test_reset_clears_pending_callback_retry(self) -> None:
        calls = 0

        def callback(_breaches: List[pr.Breach]) -> None:
            nonlocal calls
            calls += 1
            raise RuntimeError("cancel_all failed")

        agg = pr.PortfolioRiskAggregator(
            rules=pr.RiskRules(max_daily_loss=100),
            on_breach=callback,
        )

        with self.assertLogs("lrvx.portfolio_risk", level="ERROR"):
            agg.update("a", realized_pnl=-101)
            agg.update("a", realized_pnl=-99)
            self.assertEqual(len(agg.snapshot().breaches), 0)

            agg.reset_kill_switch()
            agg.update("a", trade_count=1)

        self.assertEqual(calls, 2)
        self.assertFalse(agg.snapshot().kill_switch_active)

    def test_reset_invalidates_in_flight_callback_failure(self) -> None:
        calls = 0

        def callback(_breaches: List[pr.Breach]) -> None:
            nonlocal calls
            calls += 1
            if calls == 1:
                agg.reset_kill_switch()
                raise RuntimeError("cancel_all failed")

        agg = pr.PortfolioRiskAggregator(
            rules=pr.RiskRules(max_daily_loss=100),
            on_breach=callback,
        )

        with self.assertLogs("lrvx.portfolio_risk", level="ERROR"):
            agg.update("a", realized_pnl=-101)

        self.assertFalse(agg.snapshot().kill_switch_active)
        agg.update("a", realized_pnl=-99)
        self.assertEqual(calls, 1)
        agg.update("a", realized_pnl=-101)
        self.assertEqual(calls, 2)

    def test_reset_during_slow_callback_allows_parallel_retry(self) -> None:
        started = threading.Event()
        release = threading.Event()
        calls: List[List[pr.Breach]] = []
        thread_errors: List[BaseException] = []

        def callback(breaches: List[pr.Breach]) -> None:
            calls.append(breaches)
            if len(calls) == 1:
                started.set()
                if not release.wait(timeout=5):
                    raise RuntimeError("timed out waiting for test release")
                # This stale attempt fails after reset and a newer attempt
                # has already succeeded. It must not undo the newer state.
                raise RuntimeError("first callback failed after reset")

        agg = pr.PortfolioRiskAggregator(
            rules=pr.RiskRules(max_daily_loss=100),
            on_breach=callback,
        )

        def first_update() -> None:
            try:
                agg.update("a", realized_pnl=-101)
            except BaseException as exc:
                thread_errors.append(exc)

        worker = threading.Thread(target=first_update)
        with self.assertLogs("lrvx.portfolio_risk", level="ERROR") as logs:
            worker.start()
            try:
                self.assertTrue(started.wait(timeout=5))
                agg.reset_kill_switch()
                # Reset permits a new activation and callback while the first
                # callback is still running.
                agg.update("a", realized_pnl=-101)
                self.assertEqual(len(calls), 2)
            finally:
                release.set()
                worker.join(timeout=5)

        self.assertFalse(worker.is_alive())
        self.assertEqual(thread_errors, [])
        self.assertEqual(len(logs.records), 1)
        self.assertIn("first callback failed after reset", logs.output[0])
        # The stale failure must not clear the handled state from attempt 2.
        agg.update("a", trade_count=1)
        self.assertEqual(len(calls), 2)

    def test_successful_callback_runs_once_across_updates(self) -> None:
        calls: List[List[pr.Breach]] = []
        agg = pr.PortfolioRiskAggregator(
            rules=pr.RiskRules(max_daily_loss=100),
            on_breach=lambda breaches: calls.append(breaches),
        )

        agg.update("a", realized_pnl=-200)
        agg.update("a", trade_count=1)
        agg.update("a", unrealized_pnl=-10)

        self.assertEqual(len(calls), 1)


class ConcurrencyTests(unittest.TestCase):
    def test_concurrent_updates_do_not_corrupt(self) -> None:
        agg = pr.PortfolioRiskAggregator()

        def worker(prefix: str, n: int) -> None:
            for i in range(n):
                agg.update(f"{prefix}-{i}",
                           realized_pnl=1.0, gross_exposure=10.0)

        threads = [threading.Thread(target=worker, args=(f"t{i}", 50)) for i in range(4)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()

        snap = agg.snapshot()
        self.assertEqual(len(snap.accounts), 200)
        self.assertAlmostEqual(snap.total_daily_pnl, 200.0)



class GateAgreesWithSnapshotTests(unittest.TestCase):
    """The pre-trade gate and the snapshot have to describe the same book.

    Every disagreement between them was silent: an order came back refused
    and ``snapshot()`` had nothing in it to explain why.
    """

    def test_single_strategy_can_open_a_position(self) -> None:
        agg = pr.PortfolioRiskAggregator(
            rules=pr.RiskRules(max_concentration_pct=0.40),
            initial_equity=100_000,
        )
        self.assertIsNone(
            agg.check_order(strategy="solo", notional=10_000, side="buy"))
        agg.update("solo", gross_exposure=5_000)
        self.assertIsNone(
            agg.check_order(strategy="solo", notional=10_000, side="buy"))
        self.assertFalse(agg.snapshot().kill_switch_active)

    def test_flattening_one_of_two_does_not_halt_the_portfolio(self) -> None:
        agg = pr.PortfolioRiskAggregator(
            rules=pr.RiskRules(max_concentration_pct=0.60),
            initial_equity=100_000,
        )
        agg.update("a", gross_exposure=10_000)
        agg.update("b", gross_exposure=10_000)
        agg.update("b", gross_exposure=0)
        snap = agg.snapshot()
        self.assertFalse(snap.kill_switch_active)
        self.assertEqual(snap.breaches, [])

    def test_reduce_passes_the_gross_cap(self) -> None:
        agg = pr.PortfolioRiskAggregator(
            rules=pr.RiskRules(max_gross_exposure=50_000),
            initial_equity=100_000,
        )
        agg.update("a", gross_exposure=49_000)
        self.assertIsNotNone(
            agg.check_order(strategy="a", notional=10_000, side="buy"))
        self.assertIsNone(
            agg.check_order(strategy="a", notional=10_000, side="reduce"))
        self.assertIsNone(
            agg.check_order(strategy="a", notional=10_000, side="sell"))

    def test_daily_loss_boundary_matches_the_breach_list(self) -> None:
        agg = pr.PortfolioRiskAggregator(
            rules=pr.RiskRules(max_daily_loss=10_000),
            initial_equity=100_000,
        )
        agg.update("a", realized_pnl=-10_000)
        self.assertEqual(agg.snapshot().breaches, [])
        self.assertIsNone(
            agg.check_order(strategy="a", notional=100, side="buy"))

    def test_negative_daily_loss_cap_is_a_magnitude(self) -> None:
        agg = pr.PortfolioRiskAggregator(
            rules=pr.RiskRules(max_daily_loss=-10_000),
            initial_equity=100_000,
        )
        agg.update("a", realized_pnl=0.0)
        self.assertIsNone(
            agg.check_order(strategy="a", notional=100, side="buy"))


class SellAgainstGrossTests(unittest.TestCase):
    """A strategy that reports only gross exposure is read as long of that size.

    A sell of N against a gross of G leaves ``|G - N|``: it reduces risk below
    2G and adds N - 2G from there on.
    """

    def assertBreach(self, breach, rule: str, value: float, limit: float) -> None:
        self.assertIsNotNone(breach)
        self.assertEqual(breach.rule, rule)
        self.assertAlmostEqual(breach.value, value)
        self.assertAlmostEqual(breach.limit, limit)

    def test_gross_cap_applies_to_what_the_sell_leaves(self) -> None:
        agg = pr.PortfolioRiskAggregator(
            rules=pr.RiskRules(max_gross_exposure=10_000))
        agg.update("s", gross_exposure=9_000)
        for notional in (4_000, 9_000, 17_999, 18_000, 18_500, 19_000, -19_000):
            with self.subTest(notional=notional):
                self.assertIsNone(
                    agg.check_order(strategy="s", notional=notional, side="sell"))
        for notional, value in ((19_500, 10_500), (-19_500, 10_500),
                                (5_000_000, 4_991_000)):
            with self.subTest(notional=notional):
                self.assertBreach(
                    agg.check_order(strategy="s", notional=notional, side="sell"),
                    "max_gross_exposure", value, 10_000)

    def test_small_position_may_turn_into_a_larger_short(self) -> None:
        agg = pr.PortfolioRiskAggregator(
            rules=pr.RiskRules(max_gross_exposure=10_000))
        agg.update("s", gross_exposure=3_000)
        self.assertIsNone(agg.check_order(strategy="s", notional=8_000, side="sell"))
        # With 5500 held by another strategy 1500 are left.
        agg.update("other", gross_exposure=5_500)
        self.assertIsNone(agg.check_order(strategy="s", notional=7_500, side="sell"))
        self.assertBreach(
            agg.check_order(strategy="s", notional=8_000, side="sell"),
            "max_gross_exposure", 10_500, 10_000)

    def test_concentration_is_the_share_the_sell_leaves(self) -> None:
        agg = pr.PortfolioRiskAggregator(
            rules=pr.RiskRules(max_concentration_pct=0.60))
        agg.update("s", gross_exposure=3_000)
        self.assertIsNone(agg.check_order(strategy="s", notional=50_000, side="sell"))
        agg.update("other", gross_exposure=4_000)
        self.assertIsNone(agg.check_order(strategy="s", notional=9_000, side="sell"))
        self.assertBreach(
            agg.check_order(strategy="s", notional=12_000, side="sell"),
            "max_concentration_pct", 9_000 / 13_000, 0.60)

    def test_broken_daily_loss_stops_a_sell_from_twice_the_position(self) -> None:
        agg = pr.PortfolioRiskAggregator(rules=pr.RiskRules(max_daily_loss=1_000))
        agg.update("s", realized_pnl=-1_500, gross_exposure=9_000)
        self.assertEqual(
            agg.check_order(strategy="s", notional=9_000, side="sell").rule,
            "kill_switch_active")
        agg.reset_kill_switch()
        self.assertIsNone(agg.check_order(strategy="s", notional=9_000, side="sell"))
        self.assertIsNone(agg.check_order(strategy="s", notional=17_999, side="sell"))
        for notional in (18_000, 50_000):
            with self.subTest(notional=notional):
                self.assertBreach(
                    agg.check_order(strategy="s", notional=notional, side="sell"),
                    "max_daily_loss", -1_500, -1_000)

    def test_reported_net_exposure_is_read_instead_of_the_gross(self) -> None:
        # None is an allowed order, a number the total of the gross rule.
        table = (
            (4_000, "sell", 7_999, None),
            (4_000, "sell", 8_000, 12_000),
            (4_000, "sell", 8_500, 12_500),
            (-4_000, "sell", 7_000, 11_000),
            (-4_000, "buy", 7_999, None),
            (-4_000, "buy", 8_000, 12_000),
            (0, "sell", 6_000, None),
            (0, "sell", 7_000, 11_000),
            (1_000, "sell", 1_999, None),
            (1_000, "sell", 8_000, 12_000),
        )
        for net, side, notional, value in table:
            with self.subTest(net=net, side=side, notional=notional):
                agg = pr.PortfolioRiskAggregator(
                    rules=pr.RiskRules(max_gross_exposure=10_000))
                agg.update("s", gross_exposure=4_000, net_exposure=net)
                breach = agg.check_order(strategy="s", notional=notional, side=side)
                if value is None:
                    self.assertIsNone(breach)
                else:
                    self.assertBreach(breach, "max_gross_exposure", value, 10_000)

    def test_other_orders_do_not_depend_on_the_position(self) -> None:
        agg = pr.PortfolioRiskAggregator(
            rules=pr.RiskRules(max_gross_exposure=10_000))
        agg.update("s", gross_exposure=9_000)
        agg.update("flat", gross_exposure=0)
        self.assertIsNone(
            agg.check_order(strategy="s", notional=5_000_000, side="reduce"))
        self.assertBreach(
            agg.check_order(strategy="s", notional=18_000, side="buy"),
            "max_gross_exposure", 27_000, 10_000)
        for name in ("flat", "unknown"):
            with self.subTest(strategy=name):
                self.assertIsNone(
                    agg.check_order(strategy=name, notional=1_000, side="sell"))
                self.assertBreach(
                    agg.check_order(strategy=name, notional=1_500, side="sell"),
                    "max_gross_exposure", 10_500, 10_000)


class NonFiniteUpdateTests(unittest.TestCase):
    """``update`` refuses NaN and infinite values (#724)."""

    FIELDS = ("realized_pnl", "unrealized_pnl", "fees",
              "gross_exposure", "net_exposure")
    BAD = (float("nan"), float("inf"), float("-inf"))

    def test_each_field_refuses_nan_and_infinity(self) -> None:
        for field in self.FIELDS:
            for bad in self.BAD:
                with self.subTest(field=field, value=bad):
                    agg = pr.PortfolioRiskAggregator(initial_equity=100_000)
                    agg.update("b", **{field: 250.0})
                    with self.assertRaises(ValueError) as caught:
                        agg.update("b", **{field: bad})
                    self.assertIn(field, str(caught.exception))
                    self.assertIn('"b"', str(caught.exception))
                    row = agg.snapshot().accounts[0]
                    self.assertEqual(getattr(row, field), 250.0)

    def test_refused_update_does_not_create_a_strategy(self) -> None:
        agg = pr.PortfolioRiskAggregator(initial_equity=100_000)
        with self.assertRaises(ValueError):
            agg.update("new", unrealized_pnl=float("nan"))
        self.assertEqual(agg.snapshot().accounts, [])

    def test_loss_still_trips_the_kill_switch_after_a_refused_update(self) -> None:
        agg = pr.PortfolioRiskAggregator(
            rules=pr.RiskRules(max_daily_loss=100, max_drawdown_pct=0.1,
                               max_gross_exposure=1_000),
            initial_equity=10_000,
        )
        agg.update("a", unrealized_pnl=-9_000, gross_exposure=5_000)
        with self.assertRaises(ValueError):
            agg.update("b", unrealized_pnl=float("nan"),
                       gross_exposure=float("nan"))
        self.assertTrue(agg.snapshot().kill_switch_active)
        self.assertIsNotNone(
            agg.check_order(strategy="b", notional=1_000_000, side="buy"))


class DrawdownCapitalBaseTests(unittest.TestCase):
    def test_drawdown_rule_needs_a_capital_base(self) -> None:
        # Left at the default initial equity of zero the rule did nothing:
        # a 500,000 loss reported a drawdown of 0.0000 and every order went
        # through.
        with self.assertRaises(ValueError):
            pr.PortfolioRiskAggregator(rules=pr.RiskRules(max_drawdown_pct=0.20))

    def test_other_rules_still_default_to_zero_equity(self) -> None:
        agg = pr.PortfolioRiskAggregator(
            rules=pr.RiskRules(max_gross_exposure=1_000))
        self.assertIsNotNone(agg)

    def test_drawdown_is_clamped_to_one(self) -> None:
        agg = pr.PortfolioRiskAggregator(
            rules=pr.RiskRules(max_drawdown_pct=0.20), initial_equity=1.0)
        agg.update("a", realized_pnl=1_000.0)
        agg.update("a", realized_pnl=-500_000.0)
        self.assertLessEqual(agg.snapshot().drawdown_pct, 1.0)


class RuleValueTests(unittest.TestCase):
    """Every comparison with NaN is false, so a rule set to NaN is refused."""

    VALID = {"max_drawdown_pct": 0.2, "max_daily_loss": 1_000.0,
             "max_gross_exposure": 50_000.0, "max_concentration_pct": 0.6}

    def breaches(self, rule: str, value) -> list:
        # The book has a drawdown of 0.1, a loss of 1000, a gross exposure of
        # 4000 and 0.75 of it in one strategy.
        agg = pr.PortfolioRiskAggregator(
            rules=pr.RiskRules(**{rule: value}), initial_equity=10_000)
        agg.update("s", realized_pnl=-1_000, gross_exposure=3_000)
        agg.update("other", gross_exposure=1_000)
        return [(b.rule, b.limit) for b in agg.snapshot().breaches]

    def test_nan_is_refused_by_the_name_of_the_rule(self) -> None:
        for rule in self.VALID:
            for others in ({}, self.VALID):
                rules = pr.RiskRules(**{**others, rule: float("nan")})
                # Without capital a drawdown rule is refused too, but NaN is
                # named first.
                for equity in (100_000, 0):
                    with self.subTest(rule=rule, others=others, equity=equity):
                        with self.assertRaises(ValueError) as caught:
                            pr.PortfolioRiskAggregator(
                                rules=rules, initial_equity=equity)
                        self.assertIn(rule, str(caught.exception))
                        self.assertIn("nan", str(caught.exception))
                        self.assertNotIn("initial_equity", str(caught.exception))

    def test_unset_and_infinite_rules_are_never_exceeded(self) -> None:
        for rule in self.VALID:
            for value in (None, float("inf")):
                with self.subTest(rule=rule, value=value):
                    self.assertEqual(self.breaches(rule, value), [])

    def test_zero_and_negative_rules_are_taken(self) -> None:
        for rule in self.VALID:
            for value in (0.0, -0.0, -0.05):
                with self.subTest(rule=rule, value=value):
                    self.assertEqual(self.breaches(rule, value), [(rule, value)])

    def test_minus_infinity_rules_are_taken(self) -> None:
        for rule in self.VALID:
            with self.subTest(rule=rule):
                # The loss is compared with the absolute value of its cap.
                expected = 0 if rule == "max_daily_loss" else 1
                self.assertEqual(len(self.breaches(rule, float("-inf"))), expected)

    def test_negative_daily_loss_caps_the_loss_at_its_absolute_value(self) -> None:
        self.assertEqual(self.breaches("max_daily_loss", -1_000), [])
        self.assertEqual(self.breaches("max_daily_loss", -999),
                         [("max_daily_loss", -999)])


if __name__ == "__main__":
    unittest.main()
