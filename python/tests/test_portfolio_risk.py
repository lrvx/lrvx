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


class OnBreachCallbackTests(unittest.TestCase):
    def test_failed_callback_logs_error_and_retries_until_success(self) -> None:
        calls: List[List[pr.Breach]] = []

        def flaky_on_breach(breaches: List[pr.Breach]) -> None:
            calls.append(breaches)
            if len(calls) == 1:
                raise RuntimeError("cancel_all failed")

        agg = pr.PortfolioRiskAggregator(
            rules=pr.RiskRules(max_daily_loss=1_000),
            on_breach=flaky_on_breach,
        )

        # First update trips the limit; callback raises but update() does not.
        with self.assertLogs("lrvx.portfolio_risk", level="ERROR") as logs:
            agg.update("a", realized_pnl=-1_500)

        self.assertEqual(len(calls), 1)
        self.assertEqual(len(logs.records), 1)
        self.assertEqual(logs.records[0].levelname, "ERROR")
        self.assertIsNotNone(logs.records[0].exc_info)
        self.assertIn("cancel_all failed", "\n".join(logs.output))
        self.assertIn("Traceback", "\n".join(logs.output))

        # Second update retries the callback, which now succeeds.
        with self.assertNoLogs("lrvx.portfolio_risk", level="ERROR"):
            agg.update("a", realized_pnl=-1_600)
        self.assertEqual(len(calls), 2)

        # Further updates do not invoke the callback again for the same breach.
        agg.update("a", realized_pnl=-1_700)
        self.assertEqual(len(calls), 2)

        # Resetting the kill switch allows a subsequent breach to fire again.
        agg.reset_kill_switch()
        agg.update("a", realized_pnl=-1_800)
        self.assertEqual(len(calls), 3)

    def test_successful_callback_runs_once_across_updates(self) -> None:
        calls: List[List[pr.Breach]] = []
        agg = pr.PortfolioRiskAggregator(
            rules=pr.RiskRules(max_daily_loss=1_000),
            on_breach=lambda breaches: calls.append(breaches),
        )

        agg.update("a", realized_pnl=-1_500)
        agg.update("a", realized_pnl=-1_600)
        agg.update("a", realized_pnl=-1_700)

        self.assertEqual(len(calls), 1)
        self.assertEqual(calls[0][0].rule, "max_daily_loss")


if __name__ == "__main__":
    unittest.main()
