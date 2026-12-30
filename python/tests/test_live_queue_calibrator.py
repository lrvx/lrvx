"""Tests for the live-queue calibration toolkit."""
import json
import random
import runpy
import sys
import tempfile
from pathlib import Path

import pytest

import lrvx


def _synthetic_samples(calibrator, true_half_life_ns, true_shrink, n=200):
    """Feed samples that follow the true model exactly: ground truth =
    estimator * 0.5^(elapsed/true_half_life) * true_shrink^events."""
    rng = list(range(n))
    for i in rng:
        estimator_value = 100.0 + (i % 7) * 5.0
        elapsed = (i % 60) * 1_000_000_000  # 0..59s in ns
        events = i % 5
        decay = 0.5 ** (elapsed / true_half_life_ns)
        ground = estimator_value * decay * (true_shrink ** events)
        calibrator.record_sample(
            order_id=i,
            estimator_value=estimator_value,
            ground_truth=ground,
            elapsed_ns=elapsed,
            shrink_events=events,
        )


def test_fit_recovers_synthetic_parameters_within_10_percent():
    cal = lrvx.LiveQueueCalibrator()
    true_hl = 60_000_000_000  # 60s
    true_sf = 0.85
    _synthetic_samples(cal, true_hl, true_sf, n=300)

    result = cal.fit()
    # On the default grid, both half-life and shrink should land on the
    # exact grid points (the synthetic model uses them).
    assert result.half_life_ns == true_hl
    assert abs(result.shrink_factor - true_sf) < 0.06
    # Residual should be tiny because the synthetic model is exact.
    assert result.residual_rmse < 1e-6
    assert result.sample_count == 300


def test_fit_raises_on_empty_samples():
    cal = lrvx.LiveQueueCalibrator()
    with pytest.raises(RuntimeError):
        cal.fit()


def test_clear_resets_sample_count():
    cal = lrvx.LiveQueueCalibrator()
    cal.record_sample(order_id=1, estimator_value=10.0, ground_truth=10.0)
    assert cal.sample_count() == 1
    cal.clear()
    assert cal.sample_count() == 0


def test_export_and_load_roundtrip(tmp_path: Path):
    cal = lrvx.LiveQueueCalibrator()
    _synthetic_samples(cal, 60_000_000_000, 0.85, n=50)
    out = tmp_path / "calibration.json"
    cal.export(out)
    loaded = lrvx.LiveQueueCalibrator.load(out)
    assert loaded.half_life_ns > 0
    assert 0.0 < loaded.shrink_factor < 1.0
    assert loaded.sample_count == 50


def test_apply_pushes_into_attached_estimator():
    est = lrvx.LiveQueuePositionEstimator()
    cal = lrvx.LiveQueueCalibrator(est)
    _synthetic_samples(cal, 30_000_000_000, 0.70, n=50)
    result = cal.fit()
    # apply forwards to set_* on the estimator; the bindings only expose
    # the setters, so verify the call goes through without throwing.
    cal.apply(result)


def test_apply_is_noop_without_estimator():
    cal = lrvx.LiveQueueCalibrator()
    cal.record_sample(order_id=1, estimator_value=10.0, ground_truth=10.0)
    result = cal.fit()
    cal.apply(result)  # no estimator attached: must not raise


def test_test_order_helper_routes_samples_to_calibrator():
    cal = lrvx.LiveQueueCalibrator()
    helper = cal.test_order_helper(symbol=1, size=0.001)
    helper.place(order_id=42, price=50000.0, predicted_ahead=12.5,
                 submit_ns=1_000_000_000)
    helper.record_outcome(filled_at_ns=1_500_000_000, fill_qty=0.001,
                          observed_ahead_at_fill=10.0)
    assert cal.sample_count() == 1


# === scipy + analytical fit methods ===

def test_fit_default_method_is_grid():
    cal = lrvx.LiveQueueCalibrator()
    _synthetic_samples(cal, 60_000_000_000, 0.85, n=50)
    grid = cal.fit()
    explicit_grid = cal.fit(method="grid")
    assert grid.half_life_ns == explicit_grid.half_life_ns
    assert grid.shrink_factor == explicit_grid.shrink_factor


def test_fit_unknown_method_raises():
    cal = lrvx.LiveQueueCalibrator()
    _synthetic_samples(cal, 60_000_000_000, 0.85, n=10)
    with pytest.raises(ValueError):
        cal.fit(method="bogus")


def test_fit_scipy_matches_or_beats_grid_rmse():
    try:
        import scipy  # noqa: F401
    except ImportError:
        pytest.skip("scipy not installed")
    cal = lrvx.LiveQueueCalibrator()
    # Off-grid parameters so scipy has room to improve.
    _synthetic_samples(cal, 45_000_000_000, 0.72, n=300)
    grid = cal.fit(method="grid")
    scipy_res = cal.fit(method="scipy")
    assert scipy_res.residual_rmse <= grid.residual_rmse + 1e-9


def test_fit_scipy_missing_dependency_error_message():
    cal = lrvx.LiveQueueCalibrator()
    cal.record_sample(order_id=1, estimator_value=10.0, ground_truth=10.0,
                       elapsed_ns=1_000_000_000, shrink_events=0)
    try:
        import scipy  # noqa: F401
        # scipy is installed — this test only validates the error
        # message when it's missing; skip otherwise.
        pytest.skip("scipy is installed; error path not exercised")
    except ImportError:
        pass
    with pytest.raises(ImportError, match="scipy"):
        cal.fit(method="scipy")


def test_fit_analytical_zero_shrink_recovers_half_life():
    # All samples zero shrink → closed-form fit on half-life.
    cal = lrvx.LiveQueueCalibrator()
    true_hl = 45_000_000_000  # 45s, off-grid
    for i in range(200):
        elapsed = (i % 50 + 1) * 1_000_000_000
        ground = 100.0 * 0.5 ** (elapsed / true_hl)
        cal.record_sample(order_id=i, estimator_value=100.0,
                           ground_truth=ground, elapsed_ns=elapsed,
                           shrink_events=0)
    res = cal.fit(method="analytical")
    # The closed form should recover the synthetic half-life within a
    # few percent (it's exact on noiseless data; allow a tiny slack
    # for the bound floor and finite samples).
    assert abs(res.half_life_ns - true_hl) / true_hl < 0.05


@pytest.mark.parametrize("method", ["grid", "analytical", "scipy"])
def test_every_method_returns_the_half_life_the_estimator_uses(method):
    if method == "scipy":
        pytest.importorskip("scipy")
    second = 1_000_000_000
    estimator = lrvx.LiveQueuePositionEstimator()
    cal = lrvx.LiveQueueCalibrator(estimator)
    # 60s is a point of the default grid.
    for i, t in enumerate((10, 20, 40, 60, 90, 120)):
        cal.record_sample(order_id=i, estimator_value=10.0,
                          ground_truth=10.0 * 0.5 ** (t / 60),
                          elapsed_ns=t * second, shrink_events=0)
    result = cal.fit(method=method)
    assert result.half_life_ns == pytest.approx(60 * second, rel=1e-6)

    # One half-life after the placement the confidence is a half.
    cal.apply(result)
    estimator.on_order_placed(symbol=1, side=0, price=100.0, order_id=1,
                              order_qty=1.0, level_qty_now=10.0, ts_ns=0)
    snapshot = estimator.snapshot(1, 60 * second)
    assert snapshot["confidence"] == pytest.approx(0.5, abs=1e-6)


def test_fit_analytical_mixed_shrink_raises():
    cal = lrvx.LiveQueueCalibrator()
    cal.record_sample(order_id=1, estimator_value=10.0, ground_truth=9.0,
                       elapsed_ns=1_000_000_000, shrink_events=0)
    cal.record_sample(order_id=2, estimator_value=10.0, ground_truth=8.0,
                       elapsed_ns=1_000_000_000, shrink_events=2)
    with pytest.raises(ValueError, match="shrink_events"):
        cal.fit(method="analytical")


# === what each fit method promises ===

SECOND = 1_000_000_000
HOUR = 3600 * SECOND
REPO_ROOT = Path(__file__).resolve().parents[2]

METHODS = ["grid", "scipy", "analytical"]
VARIED = [0, 1, 2, 3, 4]
COMMON = [3]
ABSENT = [0]


def _need(method):
    if method == "scipy":
        pytest.importorskip("scipy")


def _model(estimate, elapsed_ns, events, half_life_ns, shrink):
    decay = 0.5 ** (elapsed_ns / half_life_ns) if half_life_ns else 1.0
    return estimate * decay * shrink ** events


def _calibrator(half_life_ns, shrink, events, elapsed, noise=0.0, n=120):
    """Samples of the true model, off by a relative `noise`. `events` and
    `elapsed` repeat; lengths without a common divisor give every pair."""
    rng = random.Random(7)
    cal = lrvx.LiveQueueCalibrator()
    for i in range(n):
        estimate = 100.0 + (i % 7) * 5.0
        t, k = elapsed[i % len(elapsed)], events[i % len(events)]
        truth = _model(estimate, t, k, half_life_ns, shrink)
        cal.record_sample(order_id=i, estimator_value=estimate,
                          ground_truth=truth * (1.0 + rng.gauss(0.0, noise)),
                          elapsed_ns=t, shrink_events=k)
    return cal


def _from_rows(rows):
    """Rows of (estimator_value, ground_truth, elapsed_ns, shrink_events)."""
    cal = lrvx.LiveQueueCalibrator()
    for i, (estimate, truth, elapsed_ns, events) in enumerate(rows):
        cal.record_sample(i, estimate, truth, elapsed_ns, events)
    return cal


def _around(half_life_ns):
    """Twelve times from zero to two half-lives."""
    return [half_life_ns * i // 6 for i in range(12)]


@pytest.mark.parametrize("events", [[1], COMMON], ids=["one", "three"])
@pytest.mark.parametrize("shrink", [0.3, 0.72, 0.97, 1.0])
@pytest.mark.parametrize("half_life_ns", [SECOND // 5, 7 * SECOND, 45 * SECOND, 24 * HOUR])
def test_analytical_recovers_both_values(half_life_ns, shrink, events):
    cal = _calibrator(half_life_ns, shrink, events, _around(half_life_ns))
    result = cal.fit(method="analytical")
    assert result.half_life_ns == pytest.approx(half_life_ns, rel=1e-8)
    assert isinstance(result.half_life_ns, int)
    assert result.shrink_factor == pytest.approx(shrink, rel=1e-8)
    assert result.residual_rmse < 1e-6
    assert result.sample_count == 120


@pytest.mark.parametrize("half_life_ns", [SECOND // 5, 7 * SECOND, 45 * SECOND, 24 * HOUR])
def test_analytical_without_shrink_events_recovers_the_half_life(half_life_ns):
    result = _calibrator(half_life_ns, 0.5, ABSENT, _around(half_life_ns)).fit(method="analytical")
    assert result.half_life_ns == pytest.approx(half_life_ns, rel=1e-8)
    assert result.shrink_factor == 0.85

    # One elapsed time is enough when there is no penalty to tell apart.
    result = _calibrator(half_life_ns, 0.5, ABSENT, [half_life_ns // 2]).fit(method="analytical")
    assert result.half_life_ns == pytest.approx(half_life_ns, rel=1e-8)


@pytest.mark.parametrize("events", [VARIED, COMMON, ABSENT], ids=["varied", "common", "absent"])
@pytest.mark.parametrize("half_life_ns, shrink", [
    (17 * SECOND, 0.55), (45 * SECOND, 0.72), (200 * SECOND, 0.93),  # between grid points
    (SECOND // 5, 0.3), (HOUR, 0.997),                               # outside the grid
])
def test_scipy_recovers_values_off_the_grid(half_life_ns, shrink, events):
    pytest.importorskip("scipy")
    cal = _calibrator(half_life_ns, shrink, events, _around(half_life_ns))
    result = cal.fit(method="scipy")
    assert result.half_life_ns == pytest.approx(half_life_ns, rel=1e-5)
    assert isinstance(result.half_life_ns, int)
    assert result.shrink_factor == pytest.approx(0.85 if events is ABSENT else shrink, rel=1e-5)
    assert result.residual_rmse < 1e-3
    assert result.sample_count == 120


@pytest.mark.parametrize("method, events", [
    ("analytical", COMMON), ("analytical", ABSENT),
    ("scipy", VARIED), ("scipy", COMMON), ("scipy", ABSENT),
])
def test_a_noisy_fit_comes_close(method, events):
    _need(method)
    cal = _calibrator(45 * SECOND, 0.72, events, _around(45 * SECOND), noise=0.02, n=600)
    result = cal.fit(method=method)
    assert result.half_life_ns == pytest.approx(45 * SECOND, rel=0.03)
    assert result.shrink_factor == pytest.approx(0.85 if events is ABSENT else 0.72, rel=0.01)
    assert 0.1 < result.residual_rmse < 3.0


def test_scipy_is_never_worse_than_the_grid():
    pytest.importorskip("scipy")
    # On a grid point the grid leaves nothing to improve.
    cal = _calibrator(30 * SECOND, 0.7, VARIED, _around(30 * SECOND))
    assert cal.fit(method="scipy") == cal.fit(method="grid")
    assert cal.fit().residual_rmse == 0.0

    rng = random.Random(3)
    for _ in range(20):
        cal = _from_rows([(rng.uniform(1, 100), rng.uniform(0, 100),
                           rng.randrange(0, 300 * SECOND), rng.randrange(0, 5))
                          for _ in range(12)])
        assert cal.fit(method="scipy").residual_rmse <= cal.fit(method="grid").residual_rmse


def test_scipy_starts_from_the_grid_it_is_given():
    pytest.importorskip("scipy")
    cal = _calibrator(45 * SECOND, 0.72, VARIED, _around(45 * SECOND))
    # Neither point is in the default grid; an exact one is returned as it is.
    result = cal.fit([45 * SECOND], [0.72], method="scipy")
    assert (result.half_life_ns, result.shrink_factor) == (45 * SECOND, 0.72)
    assert result.residual_rmse == 0.0
    # A start without decay and without loss is still a start.
    result = cal.fit([0], [1.0], method="scipy")
    assert result.half_life_ns == pytest.approx(45 * SECOND, rel=1e-5)
    assert result.shrink_factor == pytest.approx(0.72, rel=1e-5)


def test_grid_returns_the_best_point_of_its_grid():
    cal = _calibrator(45 * SECOND, 0.72, VARIED, _around(45 * SECOND))
    half_lives = [20 * SECOND, 44 * SECOND, 90 * SECOND]
    shrinks = [0.4, 0.71, 0.9]
    result = cal.fit(half_life_grid_ns=half_lives, shrink_grid=shrinks)
    assert (result.half_life_ns, result.shrink_factor) == (44 * SECOND, 0.71)
    others = [cal.fit([hl], [sf]).residual_rmse for hl in half_lives for sf in shrinks]
    assert result.residual_rmse == min(others)

    result = cal.fit()
    assert result.half_life_ns in (30 * SECOND, 60 * SECOND)
    assert result.shrink_factor == 0.70


def test_the_residual_is_the_rms_over_all_samples():
    cal = _from_rows([
        (10.0, 7.0, 60 * SECOND, 1),   # 10 * 0.5 * 0.8 = 4
        (10.0, 6.4, 0, 2),             # 10 * 0.64
        (20.0, 14.0, 60 * SECOND, 0),  # 20 * 0.5 = 10
        (0.0, 0.0, 60 * SECOND, 3),
    ])
    result = cal.fit([60 * SECOND], [0.8])
    assert result.residual_rmse == pytest.approx(2.5)  # sqrt((9 + 0 + 16 + 0) / 4)
    assert result.sample_count == 4


@pytest.mark.parametrize("method", ["grid", "scipy"])
def test_estimates_of_zero_leave_the_truth_as_the_residual(method):
    _need(method)
    result = _from_rows([(0.0, 3.0, SECOND, 1), (0.0, 3.0, 2 * SECOND, 2)]).fit(method=method)
    assert result.residual_rmse == 3.0


def test_scipy_missing_is_a_clear_error_and_leaves_the_rest_working(monkeypatch, tmp_path):
    # None in sys.modules makes the import fail, installed or not.
    monkeypatch.setitem(sys.modules, "scipy", None)
    monkeypatch.setitem(sys.modules, "scipy.optimize", None)
    cal = _calibrator(45 * SECOND, 0.72, COMMON, _around(45 * SECOND))
    before = cal.fit(method="analytical")
    with pytest.raises(ImportError, match="pip install scipy"):
        cal.fit(method="scipy")
    cal.export(tmp_path / "fit.json")
    assert cal.load(tmp_path / "fit.json") == before
    assert cal.fit(method="grid").sample_count == 120


# === the closed form at the borders of the model ===

def _ratios(events, *rows):
    """Rows of (elapsed in seconds, ground_truth / estimator_value)."""
    return _from_rows([(10.0, 10.0 * ratio, t * SECOND, events) for t, ratio in rows])


def test_analytical_keeps_the_factor_at_or_below_one():
    # The free line is log2(ratio) = 1 - t / 10s, a factor of two at the start.
    # Through zero the least squares give 20 / (10^2 + 20^2) = 1 / 25s.
    for events, shrink in ((1, 1.0), (0, 0.85)):
        result = _ratios(events, (10, 1.0), (20, 0.5)).fit(method="analytical")
        assert result.half_life_ns == pytest.approx(25 * SECOND, rel=1e-9)
        assert result.shrink_factor == shrink


def test_analytical_never_fits_a_growth_with_time():
    # Less missing later: no decay, and the penalty is the mean in log space.
    result = _ratios(2, (10, 0.16), (20, 0.36)).fit(method="analytical")
    assert result.half_life_ns == 0
    assert result.shrink_factor == pytest.approx(0.24 ** 0.5, rel=1e-9)

    # More in front than estimated: neither knob can explain it.
    for events, shrink in ((1, 1.0), (0, 0.85)):
        result = _ratios(events, (10, 1.5), (20, 2.0)).fit(method="analytical")
        assert (result.half_life_ns, result.shrink_factor) == (0, shrink)


def test_analytical_fits_the_usable_samples_and_scores_all():
    cal = _calibrator(45 * SECOND, 0.72, COMMON, _around(45 * SECOND))
    cal.record_sample(1000, 0.0, 5.0, SECOND, 3)
    cal.record_sample(1001, 0.0, 0.0, SECOND, 3)
    result = cal.fit(method="analytical")
    assert result.half_life_ns == pytest.approx(45 * SECOND, rel=1e-8)
    assert result.shrink_factor == pytest.approx(0.72, rel=1e-8)
    assert result.sample_count == 122
    assert result.residual_rmse == pytest.approx((25.0 / 122) ** 0.5, rel=1e-6)


def test_a_fitted_half_life_is_at_least_a_millisecond():
    cal = _calibrator(1000, 0.72, COMMON, _around(1000))
    assert cal.fit(method="analytical").half_life_ns == 1_000_000


# === what the samples say nothing about ===

@pytest.mark.parametrize("method", METHODS)
def test_without_shrink_events_the_factor_stays_at_its_default(method):
    _need(method)
    cal = _calibrator(30 * SECOND, 0.5, ABSENT, _around(30 * SECOND))
    for grids in ({}, {"shrink_grid": [0.5, 0.99]}):
        result = cal.fit(method=method, **grids)
        assert result.half_life_ns == pytest.approx(30 * SECOND, rel=1e-6)
        assert result.shrink_factor == 0.85
    # Off the grid, where scipy does not hand back a grid point.
    result = _calibrator(45 * SECOND, 0.5, ABSENT, _around(45 * SECOND)).fit(method=method)
    assert result.shrink_factor == pytest.approx(0.85, rel=1e-12)


@pytest.mark.parametrize("method", METHODS)
def test_without_elapsed_time_the_half_life_stays_at_its_default(method):
    _need(method)
    cal = _calibrator(5 * SECOND, 0.7, COMMON, [0])
    for grids in ({}, {"half_life_grid_ns": [5 * SECOND, 0]}):
        result = cal.fit(method=method, **grids)
        assert result.half_life_ns == 60 * SECOND
        assert result.shrink_factor == pytest.approx(0.7, rel=1e-6)


def test_analytical_without_elapsed_time_recovers_the_factor_off_the_grid():
    result = _calibrator(5 * SECOND, 0.72, COMMON, [0]).fit(method="analytical")
    assert result.half_life_ns == 60 * SECOND
    assert result.shrink_factor == pytest.approx(0.72, rel=1e-9)


@pytest.mark.parametrize("method", METHODS)
@pytest.mark.parametrize("elapsed_ns, events", [(0, 0), (-SECOND, -1)])
def test_samples_without_either_leave_both_defaults(method, elapsed_ns, events):
    _need(method)
    cal = _from_rows([(10.0, 8.0, elapsed_ns, events), (12.0, 9.0, 0, 0)])
    result = cal.fit([5 * SECOND], [0.5], method=method)
    assert (result.half_life_ns, result.shrink_factor) == (60 * SECOND, 0.85)
    assert result.residual_rmse == pytest.approx(6.5 ** 0.5)


@pytest.mark.parametrize("method", METHODS)
def test_test_orders_fit_the_half_life_only(method):
    _need(method)
    cal = lrvx.LiveQueueCalibrator()
    for i, seconds in enumerate((5, 15, 30, 60)):
        helper = cal.test_order_helper(symbol=1, size=0.001)
        helper.place(order_id=i, price=50000.0, predicted_ahead=12.5, submit_ns=7 * SECOND)
        helper.record_outcome(filled_at_ns=(7 + seconds) * SECOND, fill_qty=0.001,
                              observed_ahead_at_fill=12.5 * 0.5 ** (seconds / 30))
    result = cal.fit(method=method)
    assert result.half_life_ns == pytest.approx(30 * SECOND, rel=1e-6)
    assert result.shrink_factor == 0.85
    assert result.residual_rmse < 1e-4
    assert result.sample_count == 4


@pytest.mark.parametrize("method", METHODS)
@pytest.mark.parametrize("filled_at_ns", [7 * SECOND, 6 * SECOND])
def test_a_test_order_filled_at_once_leaves_both_defaults(method, filled_at_ns):
    _need(method)
    cal = lrvx.LiveQueueCalibrator()
    helper = cal.test_order_helper(symbol=1, size=0.001)
    helper.place(order_id=1, price=50000.0, predicted_ahead=12.5, submit_ns=7 * SECOND)
    helper.record_outcome(filled_at_ns=filled_at_ns, fill_qty=0.001, observed_ahead_at_fill=10.0)
    result = cal.fit(method=method)
    assert (result.half_life_ns, result.shrink_factor) == (60 * SECOND, 0.85)
    assert result.residual_rmse == pytest.approx(2.5)


# === a half-life of zero ===

def test_a_zero_half_life_predicts_no_decay():
    rows = [(10.0, 7.0, 0, 1), (10.0, 7.0, HOUR, 1), (10.0, 4.9, 5 * SECOND, 2)]
    result = _from_rows(rows).fit([10 * SECOND, 0, 600 * SECOND], [0.7])
    assert result.half_life_ns == 0
    assert result.residual_rmse == pytest.approx(0.0, abs=1e-12)

    # It is one more point of the grid, not a preferred one.
    cal = _calibrator(60 * SECOND, 0.85, VARIED, _around(60 * SECOND))
    assert cal.fit([0, 60 * SECOND]).half_life_ns == 60 * SECOND


@pytest.mark.parametrize("events", [COMMON, ABSENT], ids=["common", "absent"])
def test_analytical_returns_zero_for_samples_that_do_not_decay(events):
    elapsed = _around(45 * SECOND)
    result = _calibrator(0, 0.72, events, elapsed).fit(method="analytical")
    assert result.half_life_ns == 0
    assert result.shrink_factor == pytest.approx(0.85 if events is ABSENT else 0.72, rel=1e-8)
    assert result.residual_rmse < 1e-9


def test_a_half_life_beyond_an_int64_is_zero():
    # 1e-12 lost in a second is a half-life of 6.9e20 ns, 1e-9 one of 6.9e17.
    beyond = _from_rows([(1.0, 1.0 - 1e-12, SECOND, 0)]).fit(method="analytical")
    assert beyond.half_life_ns == 0
    within = _from_rows([(1.0, 1.0 - 1e-9, SECOND, 0)]).fit(method="analytical")
    assert within.half_life_ns == pytest.approx(6.93e17, rel=1e-3)


@pytest.mark.parametrize("events", [VARIED, COMMON, ABSENT], ids=["varied", "common", "absent"])
def test_scipy_returns_zero_for_samples_that_do_not_decay(events):
    pytest.importorskip("scipy")
    cal = _calibrator(0, 0.72, events, _around(45 * SECOND))
    result = cal.fit(method="scipy")
    assert result.half_life_ns == 0
    assert result.shrink_factor == pytest.approx(0.85 if events is ABSENT else 0.72, rel=1e-6)
    assert result.residual_rmse < 1e-4
    # With zero in the grid nothing is left to improve.
    assert cal.fit([0, 60 * SECOND], [0.72], method="scipy").half_life_ns == 0


def test_a_zero_half_life_reaches_the_estimator_and_the_file(tmp_path):
    estimator = lrvx.LiveQueuePositionEstimator()
    cal = lrvx.LiveQueueCalibrator(estimator)
    for t in (10, 20, 40):
        cal.record_sample(t, 10.0, 10.0, t * SECOND)
    result = cal.fit(method="analytical")
    cal.export(tmp_path / "fit.json")
    assert cal.load(tmp_path / "fit.json").half_life_ns == 0

    estimator.on_order_placed(symbol=1, side=0, price=100.0, order_id=1,
                              order_qty=1.0, level_qty_now=10.0, ts_ns=0)
    assert estimator.snapshot(1, HOUR)["confidence"] < 0.01
    cal.apply(result)
    assert estimator.snapshot(1, HOUR)["confidence"] == 1.0


# === errors ===

def test_an_unknown_method_is_refused_with_the_valid_names():
    cal = _from_rows([(10.0, 8.0, SECOND, 0)])
    with pytest.raises(ValueError) as err:
        cal.fit(method="Grid")
    for name in ("Grid", *METHODS):
        assert f"'{name}'" in str(err.value), name


def test_analytical_refuses_varied_shrink_events():
    # The odd one out may be the last.
    cal = _from_rows([(10.0, 8.0, SECOND, 2), (10.0, 7.0, 2 * SECOND, 2), (10.0, 6.0, 3 * SECOND, 3)])
    with pytest.raises(ValueError, match="shrink_events.*'grid'.*'scipy'"):
        cal.fit(method="analytical")
    # A count below zero is no event, in every method.
    cal = _from_rows([(10.0, 5.0, 30 * SECOND, 0), (10.0, 2.5, 60 * SECOND, -1)])
    assert cal.fit(method="analytical").half_life_ns == pytest.approx(30 * SECOND, rel=1e-8)


@pytest.mark.parametrize("estimate, truth", [(0.0, 5.0), (5.0, 0.0), (-5.0, -4.0)])
def test_analytical_refuses_samples_without_a_logarithm(estimate, truth):
    cal = _from_rows([(estimate, truth, SECOND, 0), (estimate, truth, 2 * SECOND, 0)])
    with pytest.raises(ValueError, match="estimator_value.*ground_truth.*above zero.*'grid'.*'scipy'"):
        cal.fit(method="analytical")
    assert cal.fit().sample_count == 2


def test_analytical_refuses_one_elapsed_time_for_two_unknowns():
    cal = _from_rows([(10.0, 8.0, 5 * SECOND, 2), (12.0, 9.0, 5 * SECOND, 2)])
    with pytest.raises(ValueError, match="same elapsed_ns.*different times.*'grid'"):
        cal.fit(method="analytical")
    # A second time is all it takes.
    cal.record_sample(3, 10.0, 7.0, 6 * SECOND, 2)
    assert cal.fit(method="analytical").sample_count == 3


@pytest.mark.parametrize("method", METHODS)
def test_a_fit_without_samples_says_what_to_call(method):
    cal = lrvx.LiveQueueCalibrator()
    with pytest.raises(RuntimeError, match="record_sample"):
        cal.fit(method=method)


def test_an_outcome_before_the_order_says_what_to_call():
    cal = lrvx.LiveQueueCalibrator()
    helper = cal.test_order_helper(symbol=1, size=0.001)
    with pytest.raises(RuntimeError, match="place"):
        helper.record_outcome(filled_at_ns=1, fill_qty=0.001, observed_ahead_at_fill=1.0)
    assert cal.sample_count() == 0


# === export ===

@pytest.mark.parametrize("method", METHODS)
def test_export_writes_the_last_fit_of_every_method(method, tmp_path):
    _need(method)
    cal = _calibrator(45 * SECOND, 0.72, COMMON, _around(45 * SECOND))
    path = tmp_path / "fit.json"
    for other in METHODS:
        if other != "scipy" or method == "scipy":
            cal.fit(method=other)
    result = cal.fit([44 * SECOND], [0.71], method=method)
    cal.export(path)
    assert lrvx.LiveQueueCalibrator.load(path) == result
    assert json.loads(path.read_text(encoding="utf-8")) == {
        "half_life_ns": result.half_life_ns,
        "shrink_factor": result.shrink_factor,
        "residual_rmse": result.residual_rmse,
        "sample_count": 120,
    }
    if method == "grid":
        assert (result.half_life_ns, result.shrink_factor) == (44 * SECOND, 0.71)
    else:
        assert result.half_life_ns == pytest.approx(45 * SECOND, rel=1e-5)


def test_export_without_a_fit_runs_the_default_one(tmp_path):
    cal = _calibrator(45 * SECOND, 0.72, VARIED, _around(45 * SECOND))
    cal.export(str(tmp_path / "fit.json"))
    assert cal.load(str(tmp_path / "fit.json")) == cal.fit()

    with pytest.raises(RuntimeError, match="record_sample"):
        lrvx.LiveQueueCalibrator().export(tmp_path / "none.json")
    assert not (tmp_path / "none.json").exists()


def test_a_refused_fit_leaves_the_last_one(tmp_path):
    cal = _calibrator(45 * SECOND, 0.72, COMMON, _around(45 * SECOND))
    result = cal.fit(method="analytical")
    cal.record_sample(1000, 10.0, 9.0, SECOND, 1)
    for method in ("analytical", "bogus"):
        with pytest.raises(ValueError):
            cal.fit(method=method)
    cal.export(tmp_path / "fit.json")
    assert cal.load(tmp_path / "fit.json") == result


def test_clear_forgets_the_last_fit(tmp_path):
    cal = _calibrator(45 * SECOND, 0.72, COMMON, _around(45 * SECOND))
    cal.fit(method="analytical")
    cal.clear()
    with pytest.raises(RuntimeError, match="record_sample"):
        cal.export(tmp_path / "fit.json")
    assert not (tmp_path / "fit.json").exists()

    cal.record_sample(1, 10.0, 7.0, 0, 1)
    cal.export(tmp_path / "fit.json")
    loaded = cal.load(tmp_path / "fit.json")
    assert (loaded.half_life_ns, loaded.shrink_factor) == (60 * SECOND, 0.7)
    assert loaded.sample_count == 1


# === docs/how-to/calibrate-live-queue.md ===

def test_the_worked_example_prints_the_values_it_put_in(capsys):
    runpy.run_path(str(REPO_ROOT / "docs" / "examples" / "python_live_queue_calibration.py"))
    lines = [" ".join(line.split()) for line in capsys.readouterr().out.splitlines()]
    assert lines == [
        "fitted half_life_ns = 60_000_000_000",
        "fitted shrink_factor = 0.85",
        "residual_rmse = 0.000000",
        "roundtrip: half_life = 60000000000, shrink = 0.85",
    ]


@pytest.mark.parametrize("half_life_ns, shrink, half_life_edge, shrink_edge", [
    (SECOND, 0.2, 10 * SECOND, 0.50),
    (10 * HOUR, 0.9999, 600 * SECOND, 0.99),
])
def test_the_default_grid_ends_where_the_page_says(half_life_ns, shrink, half_life_edge, shrink_edge):
    cal = _calibrator(half_life_ns, shrink, VARIED, _around(60 * SECOND))
    result = cal.fit()
    assert (result.half_life_ns, result.shrink_factor) == (half_life_edge, shrink_edge)


@pytest.mark.parametrize("unit", [SECOND, SECOND // 1000])
def test_scipy_returns_zero_for_samples_equal_to_the_estimate(unit):
    pytest.importorskip("scipy")
    result = _from_rows([(10.0, 10.0, t * unit, 0) for t in (10, 20, 40)]).fit(method="scipy")
    assert (result.half_life_ns, result.shrink_factor, result.residual_rmse) == (0, 0.85, 0.0)


def test_scipy_returns_one_for_events_that_cost_nothing():
    pytest.importorskip("scipy")
    result = _from_rows([(10.0, 10.0, 0, events) for events in (1, 2, 3)]).fit(method="scipy")
    assert (result.half_life_ns, result.shrink_factor) == (60 * SECOND, 1.0)


def test_scipy_without_elapsed_time_keeps_the_default_off_the_grid():
    pytest.importorskip("scipy")
    cal = _from_rows([(100.0, 100.0 * 0.72 ** k, 0, k) for k in (1, 2, 3)])
    result = cal.fit(method="scipy")
    assert result.half_life_ns == 60 * SECOND
    assert result.shrink_factor == pytest.approx(0.72, rel=1e-6)


def test_analytical_refuses_one_long_elapsed_time():
    # The mean of these times is not exactly the time itself.
    cal = _from_rows([(100.0, 50.0 + i % 3, 86_400_274_277_351, 1) for i in range(111)])
    with pytest.raises(ValueError, match="same elapsed_ns"):
        cal.fit(method="analytical")


@pytest.mark.parametrize("method", ["grid", "scipy"])
@pytest.mark.parametrize("grids", [([], None), (None, []), ([], [])])
def test_an_empty_grid_is_refused(method, grids):
    if method == "scipy":
        pytest.importorskip("scipy")
    with pytest.raises(ValueError, match="at least one value"):
        _from_rows([(10.0, 5.0, SECOND, 1)]).fit(*grids, method=method)


def test_scipy_keeps_the_grid_point_that_fits_exactly():
    pytest.importorskip("scipy")
    cal = _calibrator(60 * SECOND, 0.85, VARIED, _around(45 * SECOND))
    grid, fitted = cal.fit(), cal.fit(method="scipy")
    assert (fitted.half_life_ns, fitted.shrink_factor) == (60 * SECOND, 0.85)
    assert fitted.residual_rmse <= grid.residual_rmse


@pytest.mark.parametrize("method", ["grid", "scipy", "analytical"])
def test_a_negative_elapsed_time_and_event_count_mean_zero(method):
    if method == "scipy":
        pytest.importorskip("scipy")
    rows = [(100.0, 100.0 * 0.5 ** (t / 45), t * SECOND, 0) for t in (15, 40, 90)]
    if method != "analytical":
        rows += [(100.0, 72.0, 0, 1), (100.0, 52.0, 0, 2)]
    clean = _from_rows(rows + [(100.0, 97.0, 0, 0)]).fit(method=method)
    early = _from_rows(rows + [(100.0, 97.0, -500 * SECOND, -7)]).fit(method=method)
    assert early == clean


def test_analytical_sees_a_time_that_differs_in_the_middle():
    rows = [(100.0, 100.0 * 0.8 * 0.5 ** (t / 45), t * SECOND, 1) for t in (30, 90, 30)]
    result = _from_rows(rows).fit(method="analytical")
    assert result.half_life_ns == pytest.approx(45 * SECOND, rel=1e-9)
    assert result.shrink_factor == pytest.approx(0.8, rel=1e-9)


@pytest.mark.parametrize("shrink_grid", [[0.0], [1.2], [0.0, 1.2]])
def test_scipy_starts_from_a_factor_outside_its_range(shrink_grid):
    pytest.importorskip("scipy")
    cal = _calibrator(45 * SECOND, 0.72, VARIED, _around(45 * SECOND))
    result = cal.fit([60 * SECOND], shrink_grid, method="scipy")
    assert result.half_life_ns == pytest.approx(45 * SECOND, rel=1e-4)
    assert result.shrink_factor == pytest.approx(0.72, rel=1e-4)


@pytest.mark.parametrize("size", [1e-8, 1.0, 1e9])
def test_scipy_does_not_depend_on_the_size_of_the_quantities(size):
    pytest.importorskip("scipy")
    rows = [(size, size * 0.72 ** k * 0.5 ** (t / 45), t * SECOND, k)
            for t, k in ((15, 1), (40, 3), (90, 2), (60, 0))]
    result = _from_rows(rows).fit(method="scipy")
    assert result.half_life_ns == pytest.approx(45 * SECOND, rel=1e-4)
    assert result.shrink_factor == pytest.approx(0.72, rel=1e-4)


def test_every_half_life_fits_the_estimator_up_to_the_largest_int64():
    # Losing x of the queue in a second is a half-life of 6.93e8 / x ns.
    for lost, fits in ((7.7e-11, True), (7.4e-11, False), (5.8e-11, False), (3.0e-11, False)):
        estimator = lrvx.LiveQueuePositionEstimator()
        cal = lrvx.LiveQueueCalibrator(estimator)
        cal.record_sample(1, 1.0, 1.0 - lost, SECOND)
        result = cal.fit(method="analytical")
        assert (0 < result.half_life_ns < 2 ** 63) if fits else result.half_life_ns == 0, lost
        cal.apply(result)


@pytest.mark.parametrize("half_life", [10, 30, 60, 120, 300, 600])
@pytest.mark.parametrize("shrink", [0.50, 0.60, 0.70, 0.80, 0.85, 0.90, 0.95, 0.99])
def test_the_default_grid_finds_each_of_its_points(half_life, shrink):
    result = _from_rows([(100.0, 100.0 * 0.5 ** (t / half_life) * shrink ** k, t * SECOND, k)
                         for t, k in ((5, 1), (20, 0), (60, 2), (240, 1))]).fit()
    assert (result.half_life_ns, result.shrink_factor) == (half_life * SECOND, shrink)


def test_scipy_with_only_negative_times_keeps_the_default_half_life():
    pytest.importorskip("scipy")
    result = _from_rows([(10.0, 8.0, -SECOND, 1), (10.0, 6.4, -2 * SECOND, 2)]).fit(method="scipy")
    assert result.half_life_ns == 60 * SECOND
    assert result.shrink_factor == pytest.approx(0.8, rel=1e-6)


def test_scipy_with_only_negative_event_counts_keeps_the_default_factor():
    pytest.importorskip("scipy")
    # The queue did not shrink, so no decay fits best; the factor stays unknown.
    result = _from_rows([(10.0, 10.0, SECOND, -1), (10.0, 11.0, 2 * SECOND, -2)]).fit(method="scipy")
    assert (result.half_life_ns, result.shrink_factor) == (0, 0.85)


def test_scipy_is_never_worse_than_a_grid_point_outside_its_range():
    pytest.importorskip("scipy")
    cal = _from_rows([(10.0, 12.0, 0, 1), (10.0, 14.4, 0, 2)])
    grid = cal.fit(shrink_grid=[1.2])
    assert grid.residual_rmse == pytest.approx(0.0, abs=1e-12)
    assert cal.fit(shrink_grid=[1.2], method="scipy").residual_rmse <= grid.residual_rmse


def test_scipy_keeps_the_factor_at_or_below_one():
    pytest.importorskip("scipy")
    # More in front than estimated: no penalty can explain it.
    result = _from_rows([(10.0, 12.0, 0, 1), (10.0, 14.4, 0, 2)]).fit(method="scipy")
    assert result.shrink_factor == 1.0
    result = _from_rows([(10.0, 12.0, SECOND, 1), (10.0, 14.4, 2 * SECOND, 2),
                         (10.0, 15.0, 3 * SECOND, 1)]).fit(method="scipy")
    assert (result.half_life_ns, result.shrink_factor) == (0, 1.0)


# Rows of (estimator_value, ground_truth, elapsed_ns, shrink_events). With an
# estimate of zero no knob changes the residual of the sample.
NOTHING_ABOUT_EITHER = [(0.0, 3.0, SECOND, 1), (0.0, 3.0, 2 * SECOND, 2)]
NOTHING_ABOUT_THE_DECAY = [(10.0, 8.0, 0, 0), (0.0, 0.0, 30 * SECOND, 0)]
NOTHING_ABOUT_THE_SHRINK = [(10.0, 5.0, 60 * SECOND, 0), (10.0, 2.5, 120 * SECOND, 0),
                            (0.0, 0.0, 60 * SECOND, 2)]


@pytest.mark.parametrize("method", ["grid", "scipy"])
@pytest.mark.parametrize("rows", [NOTHING_ABOUT_EITHER, NOTHING_ABOUT_THE_DECAY, NOTHING_ABOUT_THE_SHRINK],
                         ids=["either", "decay", "shrink"])
def test_samples_with_an_estimate_of_zero_leave_the_defaults(rows, method):
    _need(method)
    result = _from_rows(rows).fit(method=method)
    assert (result.half_life_ns, result.shrink_factor) == (60 * SECOND, 0.85)
