"""python/tests/test_stats_nan.py

permutation_test, bootstrap_ci, profit_factor and win_rate with a NaN, an
infinity, an empty group and no resamples (#888). One NaN made permutation_test report
p = 0, the strongest possible result, and bootstrap_ci crashed the process
with num_samples=0.
"""

import math

import numpy as np
import pytest

import lrvx

# The same data and p-value are checked in the C++ test
# (tests/test_optimization_stats.cpp) and the Node one
# (node/test/test_stats_nan.js), so the three agree.
GROUP1 = np.array([0.3, -0.1, 0.2, 0.5, -0.4, 0.1, 0.0, 0.25])
GROUP2 = np.array([0.35, 0.2, -0.05, 0.6, 0.1, 0.15, 0.4, 0.05])
SHARED_P_VALUE = 686 / 2001


def _groups():
    rng = np.random.default_rng(0)
    return rng.normal(0.00, 1, 50), rng.normal(0.05, 1, 50)


@pytest.mark.parametrize("which", [0, 1])
def test_permutation_test_nan_in_either_group_gives_nan(which):
    groups = list(_groups())
    groups[which][3] = np.nan
    assert math.isnan(lrvx.permutation_test(groups[0], groups[1], 1000))


@pytest.mark.parametrize("which", [0, 1])
@pytest.mark.parametrize("value", [np.inf, -np.inf])
def test_permutation_test_infinity_in_either_group_gives_nan(which, value):
    groups = list(_groups())
    groups[which][3] = value
    assert math.isnan(lrvx.permutation_test(groups[0], groups[1], 1000))


@pytest.mark.parametrize("which", [0, 1])
def test_permutation_test_empty_group_gives_nan(which):
    groups = list(_groups())
    groups[which] = np.array([], dtype=float)
    assert math.isnan(lrvx.permutation_test(groups[0], groups[1], 1000))


def test_permutation_test_zero_permutations_gives_nan():
    a, b = _groups()
    assert math.isnan(lrvx.permutation_test(a, b, 0))


def test_permutation_test_far_apart_groups_is_one_over_n_plus_one():
    a, _ = _groups()
    assert lrvx.permutation_test(a, a + 100, 1000) == pytest.approx(1 / 1001)


def test_permutation_test_matches_cpp_and_node():
    assert lrvx.permutation_test(GROUP1, GROUP2, 2000) == SHARED_P_VALUE


def test_bootstrap_ci_nan_gives_nan_for_every_bound():
    a, _ = _groups()
    a[3] = np.nan
    assert all(math.isnan(v) for v in lrvx.bootstrap_ci(a, 0.95, 1000))


@pytest.mark.parametrize("values", [[np.inf], [-np.inf], [np.inf, -np.inf]])
def test_bootstrap_ci_infinity_gives_nan_for_every_bound(values):
    a, _ = _groups()
    a[3:3 + len(values)] = values
    assert all(math.isnan(v) for v in lrvx.bootstrap_ci(a, 0.95, 1000))


def test_bootstrap_ci_nan_confidence_level_gives_nan():
    a, _ = _groups()
    assert all(math.isnan(v) for v in lrvx.bootstrap_ci(a, float("nan"), 1000))


def test_bootstrap_ci_zero_samples_gives_nan():
    a, _ = _groups()
    assert all(math.isnan(v) for v in lrvx.bootstrap_ci(a, 0.95, 0))


def test_bootstrap_ci_empty_still_raises():
    with pytest.raises(Exception, match="must not be empty"):
        lrvx.bootstrap_ci(np.array([], dtype=float), 0.95, 1000)


def test_profit_factor_and_win_rate_nan_gives_nan():
    pnl = np.array([1, np.nan, 2, -2, 3.0])
    assert math.isnan(lrvx.profit_factor(pnl))
    assert math.isnan(lrvx.win_rate(pnl))
    assert lrvx.profit_factor(np.array([1, -1, 2, -2, 3.0])) == pytest.approx(2.0)
    assert lrvx.win_rate(np.array([1, -1, 2, -2, 3.0])) == pytest.approx(0.6)
