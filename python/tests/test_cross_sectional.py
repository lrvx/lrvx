import warnings
import numpy as np
import pytest

from lrvx.cross_sectional import demean, rank, zscore

def test_examples_from_issue():
    data = np.array(
        [
            [1.0, 2.0, 3.0],
            [2.0, -2.0, 10.0],
            [1.0, np.nan, 3.0],
        ]
    )

    dm = demean(data)
    zs = zscore(data)

    expected_dm = np.array(
        [
            [-1.0, 0.0, 1.0],
            [-1.3333, -5.3333, 6.6667],
            [-1.0, np.nan, 1.0],
        ]
    )
    expected_zs = np.array(
        [
            [-1.0, 0.0, 1.0],
            [-0.2182, -0.8729, 1.0911],
            [-0.7071, np.nan, 0.7071],
        ]
    )

    np.testing.assert_allclose(dm, expected_dm, atol=1e-4, equal_nan=True)
    np.testing.assert_allclose(zs, expected_zs, atol=1e-4, equal_nan=True)

def test_ddof_zero():
    data = np.array([[1.0, 2.0, 3.0]])
    zs = zscore(data, ddof=0)
    np.testing.assert_allclose(zs, [[-1.2247, 0.0, 1.2247]], atol=1e-4)

def test_edge_cases_and_no_warnings():
    data = np.array(
        [
            [5.0, 5.0, 5.0],             # exact constant row
            [0.1, 0.1, 0.1],             # floating-point constant row
            [np.nan, np.nan, np.nan],    # all-NaN row
            [np.inf, np.inf, np.inf],    # all-inf row
            [4.0, np.nan, np.nan],       # single finite value (< 2 finite values)
        ]
    )
    original = data.copy()

    with warnings.catch_warnings():
        warnings.simplefilter("error", RuntimeWarning)
        dm = demean(data)
        zs = zscore(data)

    # Input must not be modified
    np.testing.assert_array_equal(data, original)

    # Constant rows: demean is 0, zscore is all NaN
    np.testing.assert_allclose(dm[0], [0.0, 0.0, 0.0], atol=1e-12)
    assert np.all(np.isnan(zs[0]))
    np.testing.assert_allclose(dm[1], [0.0, 0.0, 0.0], atol=1e-12)
    assert np.all(np.isnan(zs[1]))

    # All-NaN and all-inf rows: both outputs all NaN without warnings
    assert np.all(np.isnan(dm[2]))
    assert np.all(np.isnan(zs[2]))
    assert np.all(np.isnan(dm[3]))
    assert np.all(np.isnan(zs[3]))

    # Single finite value row: demean is 0 at finite position, zscore is all NaN
    np.testing.assert_allclose(dm[4], [0.0, np.nan, np.nan], equal_nan=True)
    assert np.all(np.isnan(zs[4]))

def test_single_column_and_empty_array():
    single_col = np.array([[1.0], [2.0], [3.0]])
    np.testing.assert_allclose(demean(single_col), np.zeros((3, 1)))
    assert np.all(np.isnan(zscore(single_col)))

    empty = np.empty((0, 5), dtype=np.float64)
    dm_empty = demean(empty)
    zs_empty = zscore(empty)
    assert dm_empty.shape == (0, 5) and dm_empty.dtype == np.float64
    assert zs_empty.shape == (0, 5) and zs_empty.dtype == np.float64

def test_invalid_dimensions_raise_value_error():
    with pytest.raises(ValueError):
        demean(np.array([1.0, 2.0, 3.0]))
    with pytest.raises(ValueError):
        zscore(np.zeros((2, 2, 2)))

@pytest.mark.parametrize(
    "method, expected",
    [
        ("average", [1.5, 3.0, 1.5, 4.0]),
        ("min", [1.0, 3.0, 1.0, 4.0]),
        ("max", [2.0, 3.0, 2.0, 4.0]),
        ("dense", [1.0, 2.0, 1.0, 3.0]),
        ("ordinal", [1.0, 3.0, 2.0, 4.0]),
    ],
)
def test_rank_methods(method, expected):
    ranks = rank(np.array([[10.0, 20.0, 10.0, 30.0]]), method=method)
    assert ranks.dtype == np.float64
    np.testing.assert_array_equal(ranks, [expected])

def test_rank_default_method_is_average():
    np.testing.assert_array_equal(
        rank(np.array([[10.0, 20.0, 10.0, 30.0]])), [[1.5, 3.0, 1.5, 4.0]]
    )

def test_rank_rows_are_ranked_separately():
    data = np.array([[3.0, 1.0, 2.0], [1.0, 2.0, 3.0]])
    np.testing.assert_array_equal(rank(data), [[3.0, 1.0, 2.0], [1.0, 2.0, 3.0]])

def test_rank_leaves_nan_out():
    np.testing.assert_array_equal(
        rank(np.array([[3.0, np.nan, 1.0]])), [[2.0, np.nan, 1.0]]
    )

def test_rank_treats_infinity_as_a_value():
    np.testing.assert_array_equal(
        rank(np.array([[1.0, -np.inf, np.inf, 1.0]])), [[2.5, 1.0, 4.0, 2.5]]
    )

@pytest.mark.parametrize("method", ["average", "min", "max", "dense", "ordinal"])
def test_rank_all_nan_row_without_warnings(method):
    data = np.array([[np.nan, np.nan, np.nan], [2.0, 1.0, np.nan]])
    with warnings.catch_warnings():
        warnings.simplefilter("error")
        ranks = rank(data, method=method)
    assert np.all(np.isnan(ranks[0]))
    np.testing.assert_array_equal(ranks[1], [2.0, 1.0, np.nan])

def test_rank_single_column_and_empty_array():
    np.testing.assert_array_equal(
        rank(np.array([[5.0], [np.nan], [-1.0]])), [[1.0], [np.nan], [1.0]]
    )
    empty = rank(np.empty((0, 5), dtype=np.float64))
    assert empty.shape == (0, 5) and empty.dtype == np.float64

def test_rank_rejects_bad_input():
    with pytest.raises(ValueError):
        rank(np.array([1.0, 2.0, 3.0]))
    with pytest.raises(ValueError):
        rank(np.array([[1.0, 2.0]]), method="descending")

def test_rank_does_not_modify_input():
    data = np.array([[10.0, np.nan, 10.0, 30.0]])
    original = data.copy()
    rank(data, method="ordinal")
    np.testing.assert_array_equal(data, original)
