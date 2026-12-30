"""pbo_cscv, deflated_sharpe and grid_neighborhood through the binding.

The C++ tests pin the arithmetic; these pin the binding's shapes, the
errors it raises for the wrong shape, and that the numbers reach Python
unchanged on the two hand-checkable cases.
"""

from __future__ import annotations

import math

import numpy as np
import pytest

import lrvx


def test_pbo_consistent_winner_is_zero_and_flipping_winner_is_one() -> None:
    consistent = np.array([[1.0, 2.0, 1.0, 2.0], [-1.0, -2.0, -1.0, -2.0]])
    out = lrvx.pbo_cscv(consistent, num_blocks=2)
    assert out["splits"] == 2
    assert out["pbo"] == 0.0
    assert abs(out["mean_oos_rank"] - 2.0 / 3.0) < 1e-12
    assert abs(out["mean_logit"] - math.log(2.0)) < 1e-12

    flipping = np.array([[1.0, 2.0, -1.0, -2.0], [-1.0, -2.0, 1.0, 2.0]])
    assert lrvx.pbo_cscv(flipping, num_blocks=2)["pbo"] == 1.0


def test_pbo_of_one_strategy_with_many_sizes_is_the_one_of_copies() -> None:
    one = np.random.default_rng(1).normal(0, 1, 320)
    sized = np.array([one * (1 + k / 10) for k in range(20)])
    assert lrvx.pbo_cscv(sized, 16) == lrvx.pbo_cscv(np.tile(one, (20, 1)), 16)
    assert lrvx.pbo_cscv(sized, 16)["pbo"] == 0.5


def test_whites_reality_check_does_not_depend_on_the_unit() -> None:
    x = np.random.default_rng(1).choice([1.0, -1.0, 2.0], size=(1, 12), p=[0.4, 0.4, 0.2])
    want = lrvx.whites_reality_check(x, 20_000)["p_value"]
    for unit in (0.1, 1e-6):
        assert lrvx.whites_reality_check(x * unit, 20_000)["p_value"] == want


@pytest.mark.parametrize("unit", [1.0, 10.0, 0.1, 1e-6])
def test_permutation_test_counts_equal_results(unit: float) -> None:
    # Take profit 1.7, stop -1.1. The exact value is 2 * C(20, 4) / C(40, 4).
    a = np.array([1.7] * 20) * unit
    b = np.array([1.7] * 16 + [-1.1] * 4) * unit
    assert lrvx.permutation_test(a, b) == pytest.approx(0.1060, abs=0.01)


def test_pbo_identical_trials_are_not_reported_as_free_of_overfitting() -> None:
    # 20 copies of one strategy tie on every score: the in-sample best ranks
    # at the median out of sample, which counts as half a split below it.
    one = np.random.default_rng(1).normal(0, 1, 480)
    out = lrvx.pbo_cscv(np.tile(one, (20, 1)), 8)
    assert out["pbo"] == 0.5
    assert out["mean_oos_rank"] == 0.5
    rows = np.random.default_rng(2).normal(0, 1, (3, 480))
    copies = np.vstack([np.tile(rows[0], (18, 1)), rows[1:]])
    shuffled = copies[np.random.default_rng(3).permutation(20)]
    assert lrvx.pbo_cscv(copies, 8) == lrvx.pbo_cscv(shuffled, 8)


def test_pbo_default_blocks_and_unsplittable_input() -> None:
    rng = np.random.default_rng(3)
    rets = rng.standard_normal((10, 256)) * 0.01
    out = lrvx.pbo_cscv(rets)
    assert out["splits"] == 12870  # C(16, 8)
    assert 0.0 <= out["pbo"] <= 1.0
    assert math.isnan(lrvx.pbo_cscv(rets, num_blocks=7)["pbo"])
    with pytest.raises(lrvx.LrvxError):
        lrvx.pbo_cscv(rets[0])  # 1-D
    with pytest.raises(lrvx.LrvxError):
        lrvx.pbo_cscv(np.empty((0, 5)))


def test_deflated_sharpe_without_trials_is_the_probabilistic_sharpe_ratio() -> None:
    rng = np.random.default_rng(21)
    r = rng.standard_normal(500) * 0.01 + 0.002
    out = lrvx.deflated_sharpe(r)
    mean = r.mean()
    sr = mean / r.std(ddof=1)
    d = r - mean
    m2 = (d**2).mean()
    skew = (d**3).mean() / m2**1.5
    kurt = (d**4).mean() / m2**2
    assert abs(out["sharpe"] - sr) < 1e-12
    assert abs(out["skewness"] - skew) < 1e-12
    assert abs(out["kurtosis"] - kurt) < 1e-12
    assert out["expected_max_sharpe"] == 0.0
    z = sr * math.sqrt(499) / math.sqrt(1 - skew * sr + (kurt - 1) / 4 * sr * sr)
    assert abs(out["dsr"] - 0.5 * math.erfc(-z / math.sqrt(2))) < 1e-12


def test_deflated_sharpe_more_trials_means_a_higher_bar() -> None:
    rng = np.random.default_rng(5)
    r = rng.standard_normal(300) * 0.01 + 0.001
    ten = lrvx.deflated_sharpe(r, trial_sharpes=np.linspace(-0.15, 0.15, 10))
    thousand = lrvx.deflated_sharpe(r, trial_sharpes=np.linspace(-0.15, 0.15, 1000))
    assert ten["expected_max_sharpe"] > 0.0
    assert thousand["expected_max_sharpe"] > ten["expected_max_sharpe"]
    assert thousand["dsr"] < ten["dsr"]
    with pytest.raises(ValueError, match=r"returns must be a one-dimensional .* \(2, 2\)"):
        lrvx.deflated_sharpe(np.zeros((2, 2)))
    assert math.isnan(lrvx.deflated_sharpe(np.array([0.01]))["sharpe"])


_SHARPE_FIELDS = ("sharpe", "skewness", "kurtosis", "expected_max_sharpe", "dsr")


@pytest.mark.parametrize("size", [1e-8, 1e-4, 3e-4, 1e-3, 0.1, 0.3, 1.0, 7.7, 1e3])
def test_deflated_sharpe_of_equal_returns_is_nan(size: float) -> None:
    for value in (size, -size):
        for periods in (2, 3, 7, 10, 100, 252, 1000):
            out = lrvx.deflated_sharpe(np.full(periods, value))
            assert all(math.isnan(out[f]) for f in _SHARPE_FIELDS), (value, periods, out)


def test_deflated_sharpe_of_returns_that_differ_by_rounding_is_nan() -> None:
    # A price that grows by the same factor on every bar.
    for growth in (1.0001, 1.01, 0.997):
        prices = 100.0 * growth ** np.arange(200)
        returns = prices[1:] / prices[:-1] - 1.0
        assert np.ptp(returns) > 0.0
        out = lrvx.deflated_sharpe(returns)
        assert all(math.isnan(out[f]) for f in _SHARPE_FIELDS), (growth, out)


def test_deflated_sharpe_answers_for_a_very_small_dispersion() -> None:
    r = 1e-4 + 1e-10 * np.random.default_rng(3).standard_normal(500)
    out = lrvx.deflated_sharpe(r)
    assert out["sharpe"] == pytest.approx(r.mean() / r.std(ddof=1), rel=1e-6)
    assert math.isfinite(out["skewness"]) and math.isfinite(out["kurtosis"])


def test_deflated_sharpe_of_equal_trials_expects_no_maximum_above_zero() -> None:
    r = np.random.default_rng(5).standard_normal(300) * 0.01 + 0.001
    alone = lrvx.deflated_sharpe(r)
    for trials in (np.full(10, 0.1), np.full(7, -0.07), 0.1 * (1.0 + 1e-15 * np.arange(20))):
        assert lrvx.deflated_sharpe(r, trial_sharpes=trials) == alone


def test_grid_neighborhood_keeps_the_shape() -> None:
    values = np.arange(1.0, 10.0).reshape(3, 3)
    out = lrvx.grid_neighborhood(values)
    assert out["neighbor_mean"].shape == (3, 3)
    assert out["neighbor_count"].shape == (3, 3)
    assert out["neighbor_count"][1, 1] == 8
    assert out["neighbor_mean"][1, 1] == 5.0
    assert out["neighbor_count"][0, 0] == 3
    assert abs(out["neighbor_mean"][0, 0] - 11.0 / 3.0) < 1e-12

    line = np.array([1.0, 2.0, 3.0, 4.0])
    wide = lrvx.grid_neighborhood(line, radius=2)
    assert wide["neighbor_count"][0] == 2
    assert wide["neighbor_mean"][0] == 2.5

    with_nan = lrvx.grid_neighborhood(np.array([1.0, np.nan, 3.0]))
    assert with_nan["neighbor_count"][0] == 0
    assert math.isnan(with_nan["neighbor_mean"][0])
    assert with_nan["neighbor_count"][1] == 2


@pytest.mark.parametrize("bad", [np.nan, np.inf, -np.inf])
def test_pbo_cscv_refuses_a_non_finite_return(bad: float) -> None:
    rets = np.random.default_rng(3).normal(0, 0.01, (4, 64))
    rets[2, 10] = bad
    with pytest.raises(lrvx.LrvxError, match="returns at row 2, column 10"):
        lrvx.pbo_cscv(rets)


@pytest.mark.parametrize("bad", [np.nan, np.inf, -np.inf])
def test_deflated_sharpe_refuses_a_non_finite_value(bad: float) -> None:
    rets = np.random.default_rng(3).normal(0, 0.01, 64)
    trials = np.linspace(-0.1, 0.1, 10)
    trials[3] = bad
    with pytest.raises(lrvx.LrvxError, match=r"trial_sharpes\[3\]"):
        lrvx.deflated_sharpe(rets, trial_sharpes=trials)
    rets[7] = bad
    with pytest.raises(lrvx.LrvxError, match=r"returns\[7\]"):
        lrvx.deflated_sharpe(rets)
