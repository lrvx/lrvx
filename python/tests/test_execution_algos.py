"""Tests for ``lrvx.execution_algos``."""
from __future__ import annotations

import sys
import unittest
from pathlib import Path
from typing import Any, Dict, List

REPO_ROOT = Path(__file__).resolve().parents[2]
for cand in ("build/python", "build-py312/python"):
    p = REPO_ROOT / cand
    if p.is_dir():
        sys.path.insert(0, str(p))
        break

from lrvx import execution_algos as ea  # noqa: E402


class _RecordingExecutor:
    """Implements the minimal ``submit_order`` contract."""

    def __init__(self) -> None:
        self.calls: List[Dict[str, Any]] = []

    def submit_order(self, id_, side, price, qty, type, symbol):  # noqa: A002
        self.calls.append({
            "id": int(id_),
            "side": side,
            "price": float(price),
            "qty": float(qty),
            "type": type,
            "symbol": int(symbol),
        })


# ── TWAP ──────────────────────────────────────────────────────────


class TWAPTests(unittest.TestCase):
    def test_emits_one_slice_per_tick(self) -> None:
        algo = ea.TWAPExecutor(
            target_qty=10.0, side="buy", symbol=1,
            duration_ns=10_000_000_000,  # 10s
            slice_count=5,
            start_time_ns=0,
        )
        ex = _RecordingExecutor()
        # Tick at 0: first slice fires.
        out = algo.step(0, ex)
        self.assertEqual(len(out), 1)
        self.assertAlmostEqual(out[0].qty, 2.0)
        # Tick at 1ns: not yet time for second slice.
        out = algo.step(1, ex)
        self.assertEqual(out, [])
        # Tick at slice_interval: second slice fires.
        out = algo.step(algo.slice_interval_ns, ex)
        self.assertEqual(len(out), 1)

    def test_completes_after_all_slices(self) -> None:
        algo = ea.TWAPExecutor(
            target_qty=8.0, side="sell", symbol=1,
            duration_ns=4_000_000_000, slice_count=4,
            start_time_ns=1_000_000_000,
        )
        ex = _RecordingExecutor()
        # Advance well past the duration; all 4 slices should fire at once.
        algo.step(10_000_000_000, ex)
        self.assertTrue(algo.is_done())
        self.assertEqual(len(ex.calls), 4)
        self.assertAlmostEqual(sum(c["qty"] for c in ex.calls), 8.0)

    def _hourly(self, **kwargs):
        return ea.TWAPExecutor(
            target_qty=10.0, side="buy", symbol=1,
            duration_ns=3_600_000_000_000, slice_count=12, **kwargs,
        )

    def test_without_a_start_time_begins_at_the_first_step(self) -> None:
        interval = 300_000_000_000
        for kwargs in ({}, {"start_time_ns": 0}):
            for first in (0, 1, 1_700_000_000_000_000_000):
                with self.subTest(first=first, **kwargs):
                    algo = self._hourly(**kwargs)
                    ex = _RecordingExecutor()
                    out = algo.step(first, ex)
                    self.assertEqual([o.qty for o in out], [10.0 / 12])
                    self.assertFalse(algo.is_done())
                    steps = [first + interval - 1, first + interval,
                             first + 4 * interval, first + 11 * interval - 1,
                             first + 11 * interval]
                    self.assertEqual([len(algo.step(t, ex)) for t in steps],
                                     [0, 1, 3, 6, 1])
                    self.assertTrue(algo.is_done())
                    self.assertAlmostEqual(sum(c["qty"] for c in ex.calls), 10.0)

    def test_start_time_is_kept_and_overdue_slices_are_caught_up(self) -> None:
        interval = 300_000_000_000
        now = 1_700_000_000_000_000_000
        algo = self._hourly(start_time_ns=now)
        ex = _RecordingExecutor()
        steps = [now - 1, now, now + interval - 1, now + 11 * interval]
        self.assertEqual([len(algo.step(t, ex)) for t in steps], [0, 1, 0, 11])
        self.assertTrue(algo.is_done())

        overdue = self._hourly(start_time_ns=now - 3 * interval)
        self.assertEqual(len(overdue.step(now, ex)), 4)

    def test_validates_args(self) -> None:
        with self.assertRaises(ValueError):
            ea.TWAPExecutor(target_qty=-1.0, side="buy", symbol=1,
                            duration_ns=1_000, slice_count=1)
        with self.assertRaises(ValueError):
            ea.TWAPExecutor(target_qty=1.0, side="upside", symbol=1,
                            duration_ns=1_000, slice_count=1)
        with self.assertRaises(ValueError):
            ea.TWAPExecutor(target_qty=1.0, side="buy", symbol=1,
                            duration_ns=0, slice_count=1)
        with self.assertRaises(ValueError):
            ea.TWAPExecutor(target_qty=1.0, side="buy", symbol=1,
                            duration_ns=1_000, slice_count=0)


# ── VWAP ──────────────────────────────────────────────────────────


class VWAPTests(unittest.TestCase):
    def test_slices_proportional_to_volume(self) -> None:
        # 4 bars, volumes 100/300/100/100 → shares 1/6, 1/2, 1/6, 1/6
        algo = ea.VWAPExecutor(
            target_qty=600.0, side="buy", symbol=1,
            volume_curve=[
                (1_000, 100.0),
                (2_000, 300.0),
                (3_000, 100.0),
                (4_000, 100.0),
            ],
        )
        ex = _RecordingExecutor()
        algo.step(5_000, ex)  # past every bar
        qtys = [c["qty"] for c in ex.calls]
        self.assertEqual(len(qtys), 4)
        self.assertAlmostEqual(qtys[0], 100.0)
        self.assertAlmostEqual(qtys[1], 300.0)
        self.assertAlmostEqual(qtys[2], 100.0)
        self.assertAlmostEqual(qtys[3], 100.0)
        self.assertTrue(algo.is_done())

    def test_zero_volume_bar_skipped(self) -> None:
        algo = ea.VWAPExecutor(
            target_qty=200.0, side="sell", symbol=1,
            volume_curve=[(100, 100.0), (200, 0.0), (300, 100.0)],
        )
        ex = _RecordingExecutor()
        algo.step(1_000, ex)
        self.assertEqual(len(ex.calls), 2)

    def test_empty_curve_rejected(self) -> None:
        with self.assertRaises(ValueError):
            ea.VWAPExecutor(target_qty=1.0, side="buy", symbol=1,
                            volume_curve=[])

    def test_negative_volume_rejected(self) -> None:
        with self.assertRaises(ValueError):
            ea.VWAPExecutor(target_qty=1.0, side="buy", symbol=1,
                            volume_curve=[(1, -1.0)])


# ── Iceberg ───────────────────────────────────────────────────────


class IcebergTests(unittest.TestCase):
    def test_resubmits_after_fill(self) -> None:
        algo = ea.IcebergExecutor(
            target_qty=10.0, side="buy", symbol=1,
            visible_qty=2.0,
        )
        ex = _RecordingExecutor()
        # First step submits one visible slice.
        algo.step(0, ex)
        self.assertEqual(len(ex.calls), 1)
        self.assertAlmostEqual(ex.calls[0]["qty"], 2.0)
        # Without a fill report, no more slices.
        algo.step(0, ex)
        self.assertEqual(len(ex.calls), 1)
        # Report a fill; next step submits the next slice.
        algo.report_fill(2.0)
        algo.step(0, ex)
        self.assertEqual(len(ex.calls), 2)

    def test_last_slice_can_be_smaller_than_visible(self) -> None:
        algo = ea.IcebergExecutor(
            target_qty=5.0, side="sell", symbol=1,
            visible_qty=2.0,
        )
        ex = _RecordingExecutor()
        algo.step(0, ex); algo.report_fill(2.0)
        algo.step(0, ex); algo.report_fill(2.0)
        algo.step(0, ex); algo.report_fill(1.0)
        algo.step(0, ex)
        self.assertEqual(len(ex.calls), 3)
        self.assertAlmostEqual(ex.calls[-1]["qty"], 1.0)
        self.assertTrue(algo.is_done())

    def test_visible_qty_validation(self) -> None:
        with self.assertRaises(ValueError):
            ea.IcebergExecutor(target_qty=1.0, side="buy", symbol=1,
                               visible_qty=0)
        with self.assertRaises(ValueError):
            ea.IcebergExecutor(target_qty=1.0, side="buy", symbol=1,
                               visible_qty=2.0)  # exceeds target


# ── POV ───────────────────────────────────────────────────────────


class POVTests(unittest.TestCase):
    def test_chases_observed_volume(self) -> None:
        algo = ea.POVExecutor(
            target_qty=10.0, side="buy", symbol=1,
            participation_rate=0.10, min_slice_qty=0.0,
        )
        ex = _RecordingExecutor()
        # No volume yet, no slice.
        algo.step(0, ex)
        self.assertEqual(len(ex.calls), 0)
        # Observe 50.0 of market volume, target = 5.0 cumulative submit.
        algo.observe_volume(50.0)
        algo.step(0, ex)
        self.assertEqual(len(ex.calls), 1)
        self.assertAlmostEqual(ex.calls[0]["qty"], 5.0)
        # More volume → next slice catches the gap.
        algo.observe_volume(50.0)
        algo.step(0, ex)
        self.assertEqual(len(ex.calls), 2)
        self.assertAlmostEqual(ex.calls[1]["qty"], 5.0)
        self.assertTrue(algo.is_done())

    def test_min_slice_holds_back_tiny_slices(self) -> None:
        algo = ea.POVExecutor(
            target_qty=10.0, side="buy", symbol=1,
            participation_rate=0.10, min_slice_qty=2.0,
        )
        ex = _RecordingExecutor()
        algo.observe_volume(15.0)  # would-be slice = 1.5, below 2.0
        algo.step(0, ex)
        self.assertEqual(len(ex.calls), 0)
        algo.observe_volume(15.0)  # cumulative slice = 3.0 → fires
        algo.step(0, ex)
        self.assertEqual(len(ex.calls), 1)

    def test_participation_rate_validation(self) -> None:
        with self.assertRaises(ValueError):
            ea.POVExecutor(target_qty=1.0, side="buy", symbol=1,
                           participation_rate=0.0)
        with self.assertRaises(ValueError):
            ea.POVExecutor(target_qty=1.0, side="buy", symbol=1,
                           participation_rate=1.5)


# ── Common ─────────────────────────────────────────────────────────


class FillReportingTests(unittest.TestCase):
    def test_report_fill_updates_filled_qty(self) -> None:
        algo = ea.TWAPExecutor(
            target_qty=4.0, side="buy", symbol=1,
            duration_ns=1_000, slice_count=2, start_time_ns=0,
        )
        algo.report_fill(1.5)
        self.assertAlmostEqual(algo.filled_qty, 1.5)

    def test_negative_fill_rejected(self) -> None:
        algo = ea.TWAPExecutor(
            target_qty=4.0, side="buy", symbol=1,
            duration_ns=1_000, slice_count=2, start_time_ns=0,
        )
        with self.assertRaises(ValueError):
            algo.report_fill(-1.0)


_FIVE_CHILDREN = {
    "twap": (ea.TWAPExecutor, {"duration_ns": 5, "slice_count": 5, "start_time_ns": 1}),
    "vwap": (ea.VWAPExecutor, {"volume_curve": [(t, 1.0) for t in range(1, 6)]}),
    "iceberg": (ea.IcebergExecutor, {"visible_qty": 2.0}),
    "pov": (ea.POVExecutor, {"participation_rate": 0.5}),
}


class FirstOrderIdTests(unittest.TestCase):
    """Each algo cuts 10 units into five children, one a step."""

    def _run(self, name: str, ex: Any, **kwargs: Any) -> List[int]:
        cls, shape = _FIVE_CHILDREN[name]
        algo = cls(target_qty=10.0, side="buy", symbol=1, **shape, **kwargs)
        ids: List[int] = []
        for now in range(1, 9):
            if name == "pov":
                algo.observe_volume(4.0)
            for child in algo.step(now, ex):
                ids.append(child.order_id)
                algo.report_fill(child.qty)
        self.assertTrue(algo.is_done())
        self.assertEqual(algo.first_order_id, kwargs.get("first_order_id", 1))
        return ids

    def test_children_are_numbered_from_one_by_default(self) -> None:
        for name in _FIVE_CHILDREN:
            with self.subTest(name):
                ex = _RecordingExecutor()
                self.assertEqual(self._run(name, ex), [1, 2, 3, 4, 5])
                self.assertEqual([c["id"] for c in ex.calls], [1, 2, 3, 4, 5])

    def test_children_are_numbered_from_the_first_order_id(self) -> None:
        for name in _FIVE_CHILDREN:
            for first in (1, 2, 1_000_001, 2**40):
                with self.subTest(name, first=first):
                    ex = _RecordingExecutor()
                    expected = list(range(first, first + 5))
                    self.assertEqual(self._run(name, ex, first_order_id=first), expected)
                    self.assertEqual([c["id"] for c in ex.calls], expected)

    def test_a_first_order_id_that_is_not_positive_is_refused(self) -> None:
        for name, (cls, shape) in _FIVE_CHILDREN.items():
            for first in (0, -1, -(2**40)):
                with self.subTest(name, first=first):
                    with self.assertRaisesRegex(ValueError, "first_order_id"):
                        cls(target_qty=10.0, side="buy", symbol=1,
                            first_order_id=first, **shape)

    def test_a_first_order_id_that_is_not_a_whole_number_is_refused(self) -> None:
        for name, (cls, shape) in _FIVE_CHILDREN.items():
            for first in (1.7, 2.0, "3", None):
                with self.subTest(name, first=first):
                    with self.assertRaises(TypeError):
                        cls(target_qty=10.0, side="buy", symbol=1,
                            first_order_id=first, **shape)

    def test_algos_with_ranges_of_their_own_share_an_executor(self) -> None:
        ex = _RecordingExecutor()
        for i, name in enumerate(_FIVE_CHILDREN):
            self._run(name, ex, first_order_id=100 * (i + 1))
        ids = [c["id"] for c in ex.calls]
        self.assertEqual(len(ids), 20)
        self.assertEqual(len(set(ids)), 20)


class FirstOrderIdIsTheLastParameterTests(unittest.TestCase):
    """What was positional before `first_order_id` came keeps its place."""

    def test_the_parameters_before_it_keep_their_places(self) -> None:
        now = 1_000
        cases = {
            # The second slice is due at 1_005.
            "twap": (ea.TWAPExecutor, (10, 2, now), 0.0, [5.0]),
            "vwap": (ea.VWAPExecutor, ([(now, 1.0), (now + 1, 3.0)],), 0.0, [2.5]),
            "iceberg": (ea.IcebergExecutor, (4.0,), 0.0, [4.0]),
            # 3 of 6 is below the smallest slice, 5 of 10 is not.
            "pov": (ea.POVExecutor, (0.5, 5.0), 10.0, [5.0]),
        }
        for name, (cls, own, volume, sizes) in cases.items():
            for first, tail in ((1, ()), (70, (70,))):
                with self.subTest(name, first=first):
                    algo = cls(10.0, "buy", 1, "limit", 99.0, *own, *tail)
                    if name == "pov":
                        algo.observe_volume(6.0)
                        self.assertEqual(algo.step(now, _RecordingExecutor()), [])
                        algo.observe_volume(volume - 6.0)
                    ex = _RecordingExecutor()
                    self.assertEqual(algo.step(now - 1, ex) if name in ("twap", "vwap") else [], [])
                    algo.step(now, ex)
                    self.assertEqual([(c["id"], c["qty"]) for c in ex.calls],
                                     [(first + i, q) for i, q in enumerate(sizes)])
                    self.assertEqual(algo.first_order_id, first)


class _FailOnceExecutor(_RecordingExecutor):
    """Fails once on a specific order id, then succeeds on retry."""

    def __init__(self, fail_order_id: int) -> None:
        super().__init__()
        self._fail_order_id = fail_order_id
        self._failed = False

    def submit_order(self, id_, side, price, qty, type, symbol):  # noqa: A002
        if int(id_) == self._fail_order_id and not self._failed:
            self._failed = True
            raise RuntimeError(f"submit failed for order {id_}")
        super().submit_order(id_, side, price, qty, type, symbol)


class SubmitFailureTests(unittest.TestCase):
    def _assert_fail_once_twap(self, fail_id: int, expected_retry_ids: List[int]) -> None:
        algo = ea.TWAPExecutor(
            target_qty=4.0, side="buy", symbol=1,
            duration_ns=4_000_000_000, slice_count=4,
            start_time_ns=1_000_000_000,
        )
        ex = _FailOnceExecutor(fail_order_id=fail_id)

        with self.assertRaisesRegex(RuntimeError, f"submit failed for order {fail_id}"):
            algo.step(10_000_000_000, ex)
        self.assertFalse(algo.is_done())

        # Retry submits only the failed order and those queued behind it.
        retried = algo.step(10_000_000_000, ex)
        self.assertTrue(algo.is_done())
        self.assertEqual([o.order_id for o in retried], expected_retry_ids)
        self.assertEqual([c["id"] for c in ex.calls], [1, 2, 3, 4])
        self.assertAlmostEqual(sum(c["qty"] for c in ex.calls), 4.0)

        # Nothing remains queued on a subsequent step.
        self.assertEqual(algo.step(11_000_000_000, ex), [])

    def test_twap_failure_on_first_middle_and_last(self) -> None:
        self._assert_fail_once_twap(fail_id=1, expected_retry_ids=[1, 2, 3, 4])
        self._assert_fail_once_twap(fail_id=2, expected_retry_ids=[2, 3, 4])
        self._assert_fail_once_twap(fail_id=4, expected_retry_ids=[4])

    def test_is_done_waits_for_queued_last_order(self) -> None:
        algo = ea.TWAPExecutor(
            target_qty=4.0, side="buy", symbol=1,
            duration_ns=4_000_000_000, slice_count=4, start_time_ns=0,
        )
        ex = _FailOnceExecutor(fail_order_id=4)

        now_ns = 0
        failures = 0
        steps = 0
        while not algo.is_done():
            steps += 1
            self.assertLess(steps, 20, "is_done() never became True")
            try:
                algo.step(now_ns, ex)
            except RuntimeError:
                failures += 1
                self.assertFalse(algo.is_done())
            now_ns += 1_000_000_000

        self.assertEqual(failures, 1)
        self.assertTrue(algo.is_done())
        self.assertEqual([c["id"] for c in ex.calls], [1, 2, 3, 4])
        self.assertAlmostEqual(sum(c["qty"] for c in ex.calls), 4.0)

    def test_twap_queued_orders_precede_newly_emitted_slices(self) -> None:
        algo = ea.TWAPExecutor(
            target_qty=4.0, side="buy", symbol=1,
            duration_ns=4_000_000_000, slice_count=4,
            start_time_ns=1_000_000_000,
        )
        ex = _FailOnceExecutor(fail_order_id=2)

        # Slices 1, 2, 3 due at t=3s; slice 1 succeeds, slice 2 fails.
        with self.assertRaises(RuntimeError):
            algo.step(3_000_000_000, ex)
        self.assertEqual([c["id"] for c in ex.calls], [1])

        # At t=4s slice 4 also becomes due; 2 and 3 must go out ahead of 4.
        submitted = algo.step(4_000_000_000, ex)
        self.assertEqual([o.order_id for o in submitted], [2, 3, 4])
        self.assertEqual([c["id"] for c in ex.calls], [1, 2, 3, 4])
        self.assertAlmostEqual(sum(c["qty"] for c in ex.calls), 4.0)

    def _assert_fail_once_vwap(self, fail_id: int, expected_retry_ids: List[int]) -> None:
        algo = ea.VWAPExecutor(
            target_qty=600.0, side="sell", symbol=1,
            volume_curve=[
                (1_000, 100.0),
                (2_000, 200.0),
                (3_000, 200.0),
                (4_000, 100.0),
            ],
        )
        ex = _FailOnceExecutor(fail_order_id=fail_id)

        with self.assertRaisesRegex(RuntimeError, f"submit failed for order {fail_id}"):
            algo.step(5_000, ex)
        self.assertFalse(algo.is_done())

        retried = algo.step(5_000, ex)
        self.assertTrue(algo.is_done())
        self.assertEqual([o.order_id for o in retried], expected_retry_ids)
        self.assertEqual([c["id"] for c in ex.calls], [1, 2, 3, 4])
        self.assertAlmostEqual(sum(c["qty"] for c in ex.calls), 600.0)
        self.assertEqual(algo.step(6_000, ex), [])

    def test_vwap_failure_on_first_middle_and_last(self) -> None:
        self._assert_fail_once_vwap(fail_id=1, expected_retry_ids=[1, 2, 3, 4])
        self._assert_fail_once_vwap(fail_id=2, expected_retry_ids=[2, 3, 4])
        self._assert_fail_once_vwap(fail_id=4, expected_retry_ids=[4])


if __name__ == "__main__":
    unittest.main()
