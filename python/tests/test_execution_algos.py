"""Tests for ``lrvx.execution_algos``."""
from __future__ import annotations

import inspect
import math
import sys
import unittest
from pathlib import Path
from typing import Any, Dict, List, Optional

import numpy as np

REPO_ROOT = Path(__file__).resolve().parents[2]
for cand in ("build/python", "build-py312/python"):
    p = REPO_ROOT / cand
    if p.is_dir():
        sys.path.insert(0, str(p))
        break

import lrvx  # noqa: E402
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
            first_order_id=1, lot_size=None,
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
            first_order_id=1, lot_size=None,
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
            duration_ns=3_600_000_000_000, slice_count=12,
            first_order_id=1, lot_size=None, **kwargs,
        )

    def test_without_a_start_time_begins_at_the_first_step(self) -> None:
        interval = 300_000_000_000
        for kwargs in ({}, {"start_time_ns": 0}):
            for first in (0, 1, 1_700_000_000_000_000_000):
                with self.subTest(first=first, **kwargs):
                    algo = self._hourly(**kwargs)
                    ex = _RecordingExecutor()
                    out = algo.step(first, ex)
                    self.assertEqual([o.qty for o in out], [0.83333333])
                    self.assertFalse(algo.is_done())
                    steps = [first + interval - 1, first + interval,
                             first + 4 * interval, first + 11 * interval - 1,
                             first + 11 * interval]
                    self.assertEqual([len(algo.step(t, ex)) for t in steps],
                                     [0, 1, 3, 6, 1])
                    self.assertTrue(algo.is_done())
                    self.assertEqual([c["qty"] for c in ex.calls],
                                     [0.83333333, 0.83333333, 0.83333334] * 4)
                    self.assertEqual(algo.submitted_qty, 10.0)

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

    def test_interval_and_average_slice(self) -> None:
        algo = ea.TWAPExecutor(target_qty=10.0, side="buy", symbol=1,
                               duration_ns=11, slice_count=4,
                               first_order_id=1, lot_size=None)
        self.assertEqual((algo.slice_interval_ns, algo.slice_size), (2, 2.5))

    def test_validates_args(self) -> None:
        good = {"target_qty": 1.0, "side": "buy", "symbol": 1,
                "duration_ns": 1_000, "slice_count": 1,
                "first_order_id": 1, "lot_size": None}
        ea.TWAPExecutor(**good)
        for bad in ({"target_qty": -1.0}, {"side": "upside"},
                    {"duration_ns": 0}, {"slice_count": 0}):
            with self.subTest(**bad):
                with self.assertRaises(ValueError):
                    ea.TWAPExecutor(**{**good, **bad})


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
            first_order_id=1, lot_size=None,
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
            first_order_id=1, lot_size=None,
        )
        ex = _RecordingExecutor()
        algo.step(1_000, ex)
        self.assertEqual(len(ex.calls), 2)

    def test_empty_curve_rejected(self) -> None:
        with self.assertRaises(ValueError):
            ea.VWAPExecutor(target_qty=1.0, side="buy", symbol=1,
                            volume_curve=[],
                            first_order_id=1, lot_size=None)

    def test_negative_volume_rejected(self) -> None:
        with self.assertRaises(ValueError):
            ea.VWAPExecutor(target_qty=1.0, side="buy", symbol=1,
                            volume_curve=[(1, -1.0)],
                            first_order_id=1, lot_size=None)


# ── Iceberg ───────────────────────────────────────────────────────


class IcebergTests(unittest.TestCase):
    def test_resubmits_after_fill(self) -> None:
        algo = ea.IcebergExecutor(
            target_qty=10.0, side="buy", symbol=1,
            visible_qty=2.0,
            first_order_id=1, lot_size=None,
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
            first_order_id=1, lot_size=None,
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
                               visible_qty=0,
                               first_order_id=1, lot_size=None)
        with self.assertRaises(ValueError):
            ea.IcebergExecutor(target_qty=1.0, side="buy", symbol=1,
                               visible_qty=2.0,  # exceeds target
                               first_order_id=1, lot_size=None)


# ── POV ───────────────────────────────────────────────────────────


class POVTests(unittest.TestCase):
    def test_chases_observed_volume(self) -> None:
        algo = ea.POVExecutor(
            target_qty=10.0, side="buy", symbol=1,
            participation_rate=0.10, min_slice_qty=0.0,
            first_order_id=1, lot_size=None,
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
            first_order_id=1, lot_size=None,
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
                           participation_rate=0.0,
                           first_order_id=1, lot_size=None)
        with self.assertRaises(ValueError):
            ea.POVExecutor(target_qty=1.0, side="buy", symbol=1,
                           participation_rate=1.5,
                           first_order_id=1, lot_size=None)


# ── Common ─────────────────────────────────────────────────────────


class FillReportingTests(unittest.TestCase):
    def test_report_fill_updates_filled_qty(self) -> None:
        algo = ea.TWAPExecutor(
            target_qty=4.0, side="buy", symbol=1,
            duration_ns=1_000, slice_count=2, start_time_ns=0,
            first_order_id=1, lot_size=None,
        )
        algo.report_fill(1.5)
        self.assertAlmostEqual(algo.filled_qty, 1.5)

    def test_negative_fill_rejected(self) -> None:
        algo = ea.TWAPExecutor(
            target_qty=4.0, side="buy", symbol=1,
            duration_ns=1_000, slice_count=2, start_time_ns=0,
            first_order_id=1, lot_size=None,
        )
        with self.assertRaises(ValueError):
            algo.report_fill(-1.0)


_FIVE_CHILDREN = {
    "twap": (ea.TWAPExecutor, {"duration_ns": 5, "slice_count": 5, "start_time_ns": 1}),
    "vwap": (ea.VWAPExecutor, {"volume_curve": [(t, 1.0) for t in range(1, 6)]}),
    "iceberg": (ea.IcebergExecutor, {"visible_qty": 2.0}),
    "pov": (ea.POVExecutor, {"participation_rate": 0.5}),
}


def _algo(name: str, **kwargs: Any) -> Any:
    """Ten units in five children, one a step, unless `kwargs` say otherwise."""
    cls, shape = _FIVE_CHILDREN[name]
    return cls(**{"target_qty": 10.0, "side": "buy", "symbol": 1,
                  "first_order_id": 1, "lot_size": None, **shape, **kwargs})


class ChildOrderTests(unittest.TestCase):
    NOW = 1_700_000_000_000_000_000

    def test_it_is_submitted_and_returned_as_asked(self) -> None:
        own = {"twap": {"start_time_ns": self.NOW},
               "vwap": {"volume_curve": [(self.NOW, 1.0), (self.NOW + 1, 4.0)]}}
        for name in _FIVE_CHILDREN:
            with self.subTest(name):
                algo = _algo(name, side="SELL", symbol=7, type="Limit", price=99.5,
                             first_order_id=5, **own.get(name, {}))
                if name == "pov":
                    algo.observe_volume(4.0)
                ex = _RecordingExecutor()
                self.assertEqual(algo.step(self.NOW, ex),
                                 [ea.ChildOrder(5, self.NOW, 2.0, 99.5, "limit")])
                self.assertEqual(ex.calls, [{"id": 5, "side": "sell", "price": 99.5, "qty": 2.0,
                                             "type": "limit", "symbol": 7}])

    def test_an_unknown_side_or_type_is_refused(self) -> None:
        for name in _FIVE_CHILDREN:
            for param, kwargs in (("side", {"side": "upside"}), ("type", {"type": "stop"})):
                with self.subTest(name, param=param):
                    with self.assertRaisesRegex(ValueError, f"^{param} must be one of"):
                        _algo(name, price=99.5, **kwargs)


class FirstOrderIdTests(unittest.TestCase):
    """Each algo cuts 10 units into five children, one a step."""

    def _run(self, name: str, ex: Any, first: int) -> List[int]:
        algo = _algo(name, first_order_id=first)
        ids: List[int] = []
        for now in range(1, 9):
            if name == "pov":
                algo.observe_volume(4.0)
            for child in algo.step(now, ex):
                ids.append(child.order_id)
                algo.report_fill(child.qty)
        self.assertTrue(algo.is_done())
        self.assertEqual(algo.first_order_id, first)
        return ids

    def test_children_are_numbered_from_the_first_order_id(self) -> None:
        for name in _FIVE_CHILDREN:
            for first in (1, 2, 1_000_001, 2**40):
                with self.subTest(name, first=first):
                    ex = _RecordingExecutor()
                    expected = list(range(first, first + 5))
                    self.assertEqual(self._run(name, ex, first), expected)
                    self.assertEqual([c["id"] for c in ex.calls], expected)

    def test_a_first_order_id_that_is_not_positive_is_refused(self) -> None:
        for name in _FIVE_CHILDREN:
            for first in (0, -1, -(2**40)):
                with self.subTest(name, first=first):
                    with self.assertRaisesRegex(ValueError, "first_order_id"):
                        _algo(name, first_order_id=first)

    def test_a_first_order_id_that_is_not_a_whole_number_is_refused(self) -> None:
        for name in _FIVE_CHILDREN:
            for first in (1.7, 2.0, "3", None):
                with self.subTest(name, first=first):
                    with self.assertRaises(TypeError):
                        _algo(name, first_order_id=first)

    def test_algos_with_ranges_of_their_own_share_an_executor(self) -> None:
        ex = _RecordingExecutor()
        for i, name in enumerate(_FIVE_CHILDREN):
            self._run(name, ex, 100 * (i + 1))
        ids = [c["id"] for c in ex.calls]
        self.assertEqual(len(ids), 20)
        self.assertEqual(len(set(ids)), 20)


class RequiredArgumentTests(unittest.TestCase):
    """The caller always names `first_order_id` and `lot_size`."""

    NOW = 1_000
    # What each algo takes after the price, by position.
    OWN = {
        "twap": (10, 2, NOW),
        "vwap": ([(NOW, 1.0), (NOW + 1, 3.0)],),
        "iceberg": (4.0,),
        "pov": (0.5, 5.0),
    }
    DEFAULTS = {
        "twap": [("duration_ns", 0), ("slice_count", 0), ("start_time_ns", 0)],
        "vwap": [("volume_curve", None)],
        "iceberg": [("visible_qty", 0.0)],
        "pov": [("participation_rate", 0.0), ("min_slice_qty", 0.0)],
    }
    BOTH = {"first_order_id": 70, "lot_size": 0.5}

    def _by_position(self, name: str, *more: Any, **kwargs: Any) -> Any:
        return _FIVE_CHILDREN[name][0](10.0, "buy", 1, "limit", 99.0,
                                       *self.OWN[name], *more, **kwargs)

    def test_leaving_one_out_is_refused_by_its_name(self) -> None:
        for name in _FIVE_CHILDREN:
            for missing in self.BOTH:
                with self.subTest(name, missing=missing):
                    given = {k: v for k, v in self.BOTH.items() if k != missing}
                    with self.assertRaisesRegex(
                            TypeError,
                            f"missing 1 required keyword-only argument: '{missing}'"):
                        self._by_position(name, **given)

    def test_leaving_both_out_is_refused_by_their_names(self) -> None:
        for name in _FIVE_CHILDREN:
            with self.subTest(name):
                with self.assertRaisesRegex(
                        TypeError, "missing 2 required keyword-only arguments: "
                                   "'first_order_id' and 'lot_size'"):
                    self._by_position(name)

    def test_neither_is_taken_by_position(self) -> None:
        for name in _FIVE_CHILDREN:
            for more, kwargs in (((70, 0.5), {}), ((70,), {"lot_size": 0.5}),
                                 ((70,), self.BOTH), ((70, 0.5), self.BOTH)):
                with self.subTest(name, more=more, kwargs=kwargs):
                    with self.assertRaisesRegex(TypeError, r"takes from 4 to \d+ positional"):
                        self._by_position(name, *more, **kwargs)

    def test_the_other_parameters_keep_their_places_and_defaults(self) -> None:
        none = inspect.Parameter.empty
        for name, (cls, _) in _FIVE_CHILDREN.items():
            with self.subTest(name):
                parameters = inspect.signature(cls).parameters.values()
                self.assertEqual(
                    [(p.name, p.default) for p in parameters
                     if p.kind is p.POSITIONAL_OR_KEYWORD],
                    [("target_qty", none), ("side", none), ("symbol", none),
                     ("type", "market"), ("price", 0.0), *self.DEFAULTS[name]])
                self.assertEqual(
                    [(p.name, p.default) for p in parameters if p.kind is p.KEYWORD_ONLY],
                    [("first_order_id", none), ("lot_size", none)])

    def test_what_is_given_by_position_is_used(self) -> None:
        # The second slice of the twap is due at 1_005. For the pov 3 of 6 is
        # below the smallest slice, 5 of 10 is not.
        sizes = {"twap": 5.0, "vwap": 2.5, "iceberg": 4.0, "pov": 5.0}
        for name, size in sizes.items():
            with self.subTest(name):
                algo = self._by_position(name, **self.BOTH)
                ex = _RecordingExecutor()
                if name == "pov":
                    algo.observe_volume(6.0)
                if name != "iceberg":
                    self.assertEqual(algo.step(self.NOW - 1, ex), [])
                if name == "pov":
                    algo.observe_volume(4.0)
                algo.step(self.NOW, ex)
                self.assertEqual(ex.calls, [{"id": 70, "side": "buy", "price": 99.0, "qty": size,
                                             "type": "limit", "symbol": 1}])
                self.assertEqual((algo.first_order_id, algo.lot_size), (70, 0.5))

    def test_the_native_classes_have_no_default_either(self) -> None:
        from lrvx import _lrvx

        for name, (cls, shape) in _FIVE_CHILDREN.items():
            native = getattr(_lrvx, f"_{cls.__name__}Native")
            given = {"target_qty": 10.0, "side": _lrvx._ExecSide.Buy, **shape, **self.BOTH}
            self.assertEqual(native(**given).target_qty, 10.0)
            for missing in (["first_order_id"], ["lot_size"], list(self.BOTH)):
                with self.subTest(name, missing=missing):
                    with self.assertRaises(TypeError):
                        native(**{k: v for k, v in given.items() if k not in missing})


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
            first_order_id=1, lot_size=None,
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
            first_order_id=1, lot_size=None,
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
            first_order_id=1, lot_size=None,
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
            first_order_id=1, lot_size=None,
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

    def test_a_late_step_in_lots_goes_out_once(self) -> None:
        for fail_id in (1, 5, 12):
            with self.subTest(fail_id=fail_id):
                algo = ea.TWAPExecutor(
                    target_qty=10.0, side="buy", symbol=1,
                    duration_ns=12, slice_count=12, start_time_ns=1,
                    first_order_id=1, lot_size=0.001,
                )
                ex = _FailOnceExecutor(fail_order_id=fail_id)
                with self.assertRaises(RuntimeError):
                    algo.step(100, ex)
                self.assertFalse(algo.is_done())

                retried = algo.step(101, ex)
                self.assertEqual([o.order_id for o in retried], list(range(fail_id, 13)))
                self.assertEqual([c["id"] for c in ex.calls], list(range(1, 13)))
                self.assertEqual([c["qty"] for c in ex.calls], [0.833, 0.833, 0.834] * 4)
                self.assertTrue(algo.is_done())
                self.assertEqual(algo.submitted_qty, 10.0)
                self.assertEqual(algo.step(102, ex), [])

    def test_queued_orders_go_before_what_was_reported_unfilled(self) -> None:
        algo = ea.TWAPExecutor(
            target_qty=10.0, side="buy", symbol=1,
            duration_ns=4, slice_count=4, start_time_ns=1,
            first_order_id=1, lot_size=0.5,
        )
        ex = _FailOnceExecutor(fail_order_id=2)
        with self.assertRaises(RuntimeError):
            algo.step(100, ex)
        algo.report_unfilled(2.5)  # the first child, the only one out
        self.assertEqual([(o.order_id, o.qty) for o in algo.step(101, ex)],
                         [(2, 2.5), (3, 2.5), (4, 2.5), (5, 2.5)])
        self.assertTrue(algo.is_done())

    def test_a_late_fill_leaves_the_queued_orders_in_place(self) -> None:
        algo = ea.TWAPExecutor(
            target_qty=10.0, side="buy", symbol=1,
            duration_ns=4, slice_count=4, start_time_ns=1,
            first_order_id=1, lot_size=0.5,
        )
        ex = _FailOnceExecutor(fail_order_id=2)
        with self.assertRaises(RuntimeError):
            algo.step(100, ex)
        algo.report_unfilled(2.5)  # the first child, the only one out
        algo.report_late_fill(2.5)
        self.assertEqual([(o.order_id, o.qty) for o in algo.step(101, ex)],
                         [(2, 2.5), (3, 2.5), (4, 2.5)])
        self.assertTrue(algo.is_done())


class LotSizeTests(unittest.TestCase):
    def test_every_algo_cuts_to_the_lot(self) -> None:
        for name in _FIVE_CHILDREN:
            with self.subTest(name):
                algo = _algo(name, target_qty=10.5, first_order_id=7, lot_size=1.0)
                ex = _RecordingExecutor()
                for now in range(1, 9):
                    if name == "pov":
                        algo.observe_volume(4.0)
                    for child in algo.step(now, ex):
                        algo.report_fill(child.qty)
                self.assertEqual([(c["id"], c["qty"]) for c in ex.calls],
                                 [(i, 2.0) for i in range(7, 12)])
                self.assertTrue(algo.is_done())
                self.assertEqual(algo.remaining_qty, 0.5)
                self.assertEqual((algo.target_qty, algo.lot_size), (10.5, 1.0))

    def test_it_is_kept_as_a_float_or_none(self) -> None:
        for name in _FIVE_CHILDREN:
            for lot, kept in ((None, "None"), (0, "0.0"), (1, "1.0"), (0.001, "0.001")):
                with self.subTest(name, lot=lot):
                    self.assertEqual(repr(_algo(name, lot_size=lot).lot_size), kept)

    def test_none_and_zero_mean_the_unit_of_the_engine(self) -> None:
        for lot in (None, 0, 0.0, 1e-8):
            with self.subTest(lot=lot):
                algo = ea.TWAPExecutor(
                    target_qty=1.0, side="buy", symbol=1,
                    duration_ns=3, slice_count=3, start_time_ns=1,
                    first_order_id=1, lot_size=lot,
                )
                self.assertEqual([o.qty for o in algo.step(3, _RecordingExecutor())],
                                 [0.33333333, 0.33333333, 0.33333334])
                self.assertTrue(algo.is_done())


class ReportUnfilledTests(unittest.TestCase):
    def test_every_algo_sends_it_again_under_a_new_id(self) -> None:
        with_the_next_slice = [2.0, 4.0, 2.0, 2.0, 2.0]
        expected = {
            "twap": with_the_next_slice,
            "vwap": with_the_next_slice,
            "iceberg": [2.0] * 6,
            "pov": with_the_next_slice,
        }
        for name in _FIVE_CHILDREN:
            with self.subTest(name):
                algo = _algo(name)
                ex = _RecordingExecutor()
                for now in range(1, 9):
                    if name == "pov":
                        algo.observe_volume(4.0)
                    for child in algo.step(now, ex):
                        if child.order_id == 1:
                            algo.report_unfilled(child.qty)
                            self.assertEqual(algo.submitted_qty, 0.0)
                        else:
                            algo.report_fill(child.qty)
                self.assertEqual([c["qty"] for c in ex.calls], expected[name])
                self.assertEqual([c["id"] for c in ex.calls],
                                 list(range(1, len(ex.calls) + 1)))
                self.assertTrue(algo.is_done())
                self.assertEqual(algo.filled_qty, 10.0)

                algo.report_fill(0)
                algo.report_unfilled(0)
                self.assertTrue(algo.is_done())

    def test_a_late_fill_is_not_sent_again(self) -> None:
        for name in _FIVE_CHILDREN:
            with self.subTest(name):
                algo = _algo(name)
                ex = _RecordingExecutor()
                for now in range(1, 9):
                    if name == "pov":
                        algo.observe_volume(4.0)
                    for child in algo.step(now, ex):
                        if child.order_id == 1:
                            algo.report_unfilled(child.qty)
                        algo.report_fill(child.qty)
                        self.assertEqual(algo.remaining_qty, 10.0 - 2.0 * child.order_id)
                self.assertEqual([c["qty"] for c in ex.calls], [2.0] * 5)
                self.assertTrue(algo.is_done())
                self.assertEqual(algo.filled_qty, 10.0)

    def test_a_late_fill_with_another_child_open_is_not_sent_again(self) -> None:
        for name in _FIVE_CHILDREN:
            with self.subTest(name):
                algo = _algo(name)
                ex = _RecordingExecutor()
                filled = 0.0
                for now in range(1, 9):
                    if name == "pov":
                        algo.observe_volume(4.0)
                    children = algo.step(now, ex)
                    if now == 1:
                        algo.report_unfilled(2.0)
                        continue
                    if now == 2:
                        algo.report_late_fill(1.5)
                        filled = 1.5
                        self.assertEqual(algo.filled_qty, 1.5)
                    for child in children:
                        algo.report_fill(child.qty)
                        filled += child.qty
                self.assertEqual(filled, 10.0)
                self.assertEqual(algo.filled_qty, 10.0)
                self.assertTrue(algo.is_done())

    def test_an_algo_that_was_done_goes_on(self) -> None:
        algo = ea.IcebergExecutor(target_qty=3.0, side="buy", symbol=1, visible_qty=3.0,
                                  first_order_id=1, lot_size=None)
        ex = _RecordingExecutor()
        algo.step(1, ex)
        self.assertTrue(algo.is_done())
        algo.report_unfilled(1)
        self.assertFalse(algo.is_done())
        self.assertEqual(algo.remaining_qty, 1.0)
        algo.report_fill(2)
        self.assertEqual([o.qty for o in algo.step(2, ex)], [1.0])
        self.assertTrue(algo.is_done())


class BadNumberTests(unittest.TestCase):
    """The message starts with the name of the input."""

    BAD = (math.nan, math.inf, -math.inf)

    def test_constructors(self) -> None:
        own = {
            "vwap": ("volume_curve", lambda bad: [(1, 1.0), (2, bad)]),
            "iceberg": ("visible_qty", lambda bad: bad),
            "pov": ("min_slice_qty", lambda bad: bad),
        }
        for name in _FIVE_CHILDREN:
            for bad in self.BAD:
                cases = [("target_qty", {"target_qty": bad}), ("price", {"price": bad}),
                         ("lot_size", {"lot_size": bad})]
                if name in own:
                    param, value = own[name]
                    cases.append((param, {param: value(bad)}))
                if name == "pov":
                    cases.append(("participation_rate", {"participation_rate": bad}))
                for param, kwargs in cases:
                    with self.subTest(name, param=param, bad=bad):
                        with self.assertRaisesRegex(ValueError, f"^{param}"):
                            _algo(name, **kwargs)

    def test_lots(self) -> None:
        for name in _FIVE_CHILDREN:
            for param, lot in (("lot_size", -0.001), ("target_qty", 10.5)):
                with self.subTest(name, lot=lot):
                    with self.assertRaisesRegex(ValueError, f"^{param}"):
                        _algo(name, lot_size=lot)

    def test_a_curve_out_of_order(self) -> None:
        with self.assertRaisesRegex(ValueError, "^volume_curve"):
            ea.VWAPExecutor(target_qty=10.0, side="buy", symbol=1,
                            volume_curve=[(2, 1.0), (1, 1.0)],
                            first_order_id=1, lot_size=None)

    def test_reports_change_nothing(self) -> None:
        algo = _algo("pov")
        ex = _RecordingExecutor()
        algo.observe_volume(4.0)
        algo.step(1, ex)
        algo.report_fill(0.5)
        for bad in (*self.BAD, -1.0):
            with self.subTest(bad=bad):
                with self.assertRaisesRegex(ValueError, "^fill qty"):
                    algo.report_fill(bad)
                with self.assertRaisesRegex(ValueError, "^unfilled qty"):
                    algo.report_unfilled(bad)
                with self.assertRaisesRegex(ValueError, "^late fill qty"):
                    algo.report_late_fill(bad)
                with self.assertRaisesRegex(ValueError, "^observed volume"):
                    algo.observe_volume(bad)
        with self.assertRaisesRegex(ValueError, "^unfilled qty"):
            algo.report_unfilled(1.501)
        with self.assertRaisesRegex(ValueError, "^late fill qty"):
            algo.report_late_fill(0.001)
        self.assertEqual((algo.submitted_qty, algo.filled_qty), (2.0, 0.5))
        self.assertEqual(algo.step(2, ex), [])


class _OnBars(lrvx.Strategy):
    """Sends the children of an algo as market orders of a backtest."""

    def __init__(self, algo: Any) -> None:
        super().__init__([algo.symbol])
        self.algo = algo
        self.now = 0
        self.ended: List[Any] = []

    def on_bar(self, ctx, bar) -> None:
        self.now += 1
        if self.now > 20:
            return
        sent = _RecordingExecutor()
        if isinstance(self.algo, ea.POVExecutor):
            self.algo.observe_volume(4.0)
        self.algo.step(self.now, sent)
        for call in sent.calls:
            self.market_buy(call["qty"])

    def on_order_update(self, ctx, ev) -> None:
        if ev.status == "REJECTED":
            self.ended.append(ev.reject_reason)

    def on_fill(self, ctx, ev) -> None:
        self.ended.append("FILLED")


class SimulatorTests(unittest.TestCase):
    """Ten units against `lrvx.SimulatedExecutor` and a registry that names a
    lot of 0.001."""

    SHAPES = {
        "twap": (ea.TWAPExecutor, {"duration_ns": 12, "slice_count": 12, "start_time_ns": 1}),
        "vwap": (ea.VWAPExecutor,
                 {"volume_curve": [(1, 1.0), (2, 2.0), (3, 0.5), (4, 3.5)]}),
        "iceberg": (ea.IcebergExecutor, {"visible_qty": 10.0 / 3.0}),
        "pov": (ea.POVExecutor, {"participation_rate": 1.0 / 3.0}),
    }

    def setUp(self) -> None:
        self.registry = lrvx.SymbolRegistry()
        self.symbol = self.registry.add_symbol("binance", "BTCUSDT",
                                               tick_size=0.01, lot_size=0.001)
        self.sim = lrvx.SimulatedExecutor()
        self.sim.set_symbol_registry(self.registry)

    def _bought(self) -> int:
        """In whole numbers of 1e-8."""
        return sum(round(f["quantity"] * 1e8) for f in self.sim.fills_list())

    def _run(self, name: str, lot_size: Optional[float]) -> Any:
        self.setUp()
        self.sim.on_book_snapshot(self.symbol, [(99.0, 1e6)], [(100.0, 1e6)])
        cls, shape = self.SHAPES[name]
        algo = cls(target_qty=10.0, side="buy", symbol=self.symbol,
                   first_order_id=1, lot_size=lot_size, **shape)
        for now in range(1, 21):
            if name == "pov":
                algo.observe_volume(4.0)
            known = len(self.sim.fills_list())
            algo.step(now, self.sim)
            for fill in self.sim.fills_list(known):
                algo.report_fill(fill["quantity"])
        return algo

    def test_with_the_lot_of_the_registry_all_of_it_is_bought(self) -> None:
        for name in self.SHAPES:
            with self.subTest(name):
                algo = self._run(name, self.registry.lot_size(self.symbol))
                self.assertEqual(self._bought(), 10 * 10**8)
                self.assertTrue(algo.is_done())
                self.assertEqual(algo.filled_qty, 10.0)

    def test_without_a_lot_the_children_are_rejected(self) -> None:
        # The last bar of the curve is half of the volume: 5.0 is on the lot.
        bought = {"twap": 0, "vwap": 5 * 10**8, "iceberg": 0, "pov": 0}
        for name in self.SHAPES:
            with self.subTest(name):
                algo = self._run(name, None)
                self.assertGreater(algo.submitted_qty, 0.0)
                self.assertFalse(self.sim.order_is_live(1))
                self.assertEqual(self._bought(), bought[name])

    def test_the_reason_of_the_rejection_is_the_lot(self) -> None:
        minute = 60_000_000_000
        start = 1_700_000_000_000_000_000 + np.arange(25, dtype=np.int64) * minute
        prices = {k: np.full(25, 100.0) for k in ("open", "high", "low", "close")}
        # The last child of the curve is on the lot without being cut to it.
        for name, without in (("twap", {"quantity_off_lot"}),
                              ("vwap", {"quantity_off_lot", "FILLED"}),
                              ("pov", {"quantity_off_lot"})):
            for lot, ended in ((None, without), (0.001, {"FILLED"})):
                with self.subTest(name, lot=lot):
                    cls, shape = self.SHAPES[name]
                    algo = cls(target_qty=10.0, side="buy", symbol=self.symbol,
                               first_order_id=1, lot_size=lot, **shape)
                    strategy = _OnBars(algo)
                    runner = lrvx.BacktestRunner(self.registry, fee_rate=0.0,
                                                 initial_capital=100_000.0)
                    runner.set_strategy(strategy)
                    runner.run_bars(start_time_ns=start, end_time_ns=start + minute,
                                    volume=np.full(25, 1e6), symbol="BTCUSDT", **prices)
                    self.assertEqual(set(strategy.ended), ended)

    def _live(self) -> List[int]:
        return [i for i in range(100, 300) if self.sim.order_is_live(i)]

    def _resting(self, name: str, **kwargs: Any) -> Any:
        algo = _algo(name, symbol=self.symbol, type="limit",
                     lot_size=self.registry.lot_size(self.symbol), **kwargs)
        if name == "pov":
            algo.observe_volume(4.0)
        return algo

    def test_algos_with_ranges_of_their_own_leave_each_others_children_alone(self) -> None:
        for name in _FIVE_CHILDREN:
            with self.subTest(name):
                self.setUp()
                self.sim.on_book_snapshot(self.symbol, [(99.0, 1e6)], [(101.0, 1e6)])
                buy = self._resting(name, side="buy", price=90.0, first_order_id=100)
                sell = self._resting(name, side="sell", price=110.0, first_order_id=200)
                # Late: the twap and the vwap send all five at once.
                sent = [c.order_id for algo in (buy, sell) for c in algo.step(5, self.sim)]
                count = 5 if name in ("twap", "vwap") else 1
                self.assertEqual(sent, [*range(100, 100 + count), *range(200, 200 + count)])
                self.assertEqual(self._live(), sent)

                self.sim.cancel_order(100)
                self.assertEqual(self._live(), sent[1:])

    def test_a_child_sent_again_does_not_take_the_id_of_the_first(self) -> None:
        for name in _FIVE_CHILDREN:
            with self.subTest(name):
                self.setUp()
                self.sim.on_book_snapshot(self.symbol, [(99.0, 1e6)], [(101.0, 1e6)])
                algo = self._resting(name, price=90.0, first_order_id=100)
                for now, order_id in ((1, 100), (2, 101), (3, 102)):
                    [child] = algo.step(now, self.sim)
                    self.assertEqual(child.order_id, order_id)
                    self.assertEqual(self._live(), [order_id])
                    self.sim.cancel_order(order_id)
                    algo.report_unfilled(child.qty)

    def test_a_symbol_without_a_lot(self) -> None:
        plain = self.registry.add_symbol("binance", "ETHUSDT", tick_size=0.01)
        algo = ea.TWAPExecutor(target_qty=1.0, side="buy", symbol=plain,
                               duration_ns=3, slice_count=3, first_order_id=1,
                               lot_size=self.registry.lot_size(plain))
        self.assertIsNone(algo.lot_size)
        self.sim.on_book_snapshot(plain, [(99.0, 1e6)], [(100.0, 1e6)])
        for now in (1, 2, 3):
            algo.step(now, self.sim)
        self.assertEqual(self._bought(), 10**8)

    def test_a_child_cancelled_in_part_is_made_up_for(self) -> None:
        algo = ea.IcebergExecutor(
            target_qty=10.0, side="buy", symbol=self.symbol, type="limit", price=100.0,
            visible_qty=4.0, first_order_id=1,
            lot_size=self.registry.lot_size(self.symbol),
        )
        # 1.503 for sale at the limit: the rest of the child stays on the book.
        self.sim.on_book_snapshot(self.symbol, [(99.0, 1e6)], [(100.0, 1.503)])
        [first] = algo.step(1, self.sim)
        self.assertEqual(self._bought(), 150_300_000)
        self.sim.cancel_order(first.order_id)
        self.assertFalse(self.sim.order_is_live(first.order_id))
        algo.report_fill(1.503)
        algo.report_unfilled(first.qty - 1.503)

        self.sim.on_book_snapshot(self.symbol, [(99.0, 1e6)], [(100.0, 1e6)])
        sizes = []
        for now in range(2, 6):
            for child in algo.step(now, self.sim):
                sizes.append(child.qty)
                algo.report_fill(child.qty)
        self.assertEqual(sizes, [4.0, 4.0, 0.497])
        self.assertEqual(self._bought(), 10 * 10**8)
        self.assertTrue(algo.is_done())


if __name__ == "__main__":
    unittest.main()
