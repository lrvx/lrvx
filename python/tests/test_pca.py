import numpy as np
import pytest

from lrvx.pca import pca, reconstruct, residuals, transform


def test_rank_one_matrix():
    rng = np.random.default_rng(0)
    base = rng.normal(size=(50, 1))
    values = base * np.array([1.0, 2.5, -3.0, 0.5])

    result = pca(values)
    assert np.isclose(result.explained_variance_ratio[0], 1.0, rtol=0, atol=1e-12)


def test_two_factor_returns():
    rng = np.random.default_rng(42)
    t_rows, s_cols = 200, 10
    factors = rng.normal(size=(t_rows, 2))
    weights = rng.normal(size=(2, s_cols))
    noise = 0.05 * rng.normal(size=(t_rows, s_cols))
    values = factors @ weights + noise

    result = pca(values)
    assert result.explained_variance_ratio[:2].sum() > 0.85


def test_matches_numpy_cov():
    rng = np.random.default_rng(7)
    values = rng.normal(size=(100, 5))

    result = pca(values)
    cov_eigs = np.linalg.eigvalsh(np.cov(values, rowvar=False))[::-1]

    np.testing.assert_allclose(result.eigenvalues, cov_eigs, rtol=0, atol=1e-10)
    assert np.isclose(result.explained_variance_ratio.sum(), 1.0, rtol=0, atol=1e-12)


def test_sign_invariance():
    rng = np.random.default_rng(123)
    values = rng.normal(size=(40, 6))

    res_pos = pca(values)
    res_neg = pca(-values)

    np.testing.assert_allclose(res_pos.loadings, res_neg.loadings, rtol=0, atol=1e-12)


def test_n_components_subset():
    rng = np.random.default_rng(99)
    values = rng.normal(size=(100, 5))

    full = pca(values)
    sub = pca(values, n_components=2)

    np.testing.assert_allclose(sub.eigenvalues, full.eigenvalues[:2], rtol=0, atol=1e-12)
    np.testing.assert_allclose(
        sub.explained_variance_ratio, full.explained_variance_ratio[:2], rtol=0, atol=1e-12
    )
    assert sub.loadings.shape == (5, 2)


@pytest.mark.parametrize(
    "values, n_components",
    [
        (np.array([1.0, 2.0, 3.0]), None),                  # 1D
        (np.zeros((2, 2, 2)), None),                        # 3D
        (np.array([[1.0, 2.0]]), None),                     # < 2 rows
        (np.array([[1.0, np.nan], [3.0, 4.0]]), None),      # NaN
        (np.array([[1.0, np.inf], [3.0, 4.0]]), None),      # +inf
        (np.array([[1.0, -np.inf], [3.0, 4.0]]), None),     # -inf
        (np.ones((5, 3)), 0),                               # n_components < 1
        (np.ones((5, 3)), 4),                               # n_components > min(T, S)
    ],
)
def test_invalid_inputs(values, n_components):
    with pytest.raises(ValueError):
        pca(values, n_components=n_components)

def test_input_not_modified():
    rng = np.random.default_rng(11)
    values = rng.normal(size=(20, 4))
    original = values.copy()

    pca(values)
    np.testing.assert_array_equal(values, original)


def _random_full():
    values = np.random.default_rng(21).normal(size=(60, 5))
    return values, pca(values)


def test_transform_scores_have_eigenvalue_variances():
    values, result = _random_full()

    cov = np.cov(transform(values, result), rowvar=False, ddof=1)

    np.testing.assert_allclose(np.diag(cov), result.eigenvalues, rtol=0, atol=1e-10)
    np.testing.assert_allclose(cov - np.diag(np.diag(cov)), 0.0, rtol=0, atol=1e-10)


def test_reconstruct_inverts_transform():
    values, result = _random_full()

    rebuilt = reconstruct(transform(values, result), result)
    np.testing.assert_allclose(rebuilt, values, rtol=0, atol=1e-10)


def test_residuals_with_all_components_are_zero():
    values, result = _random_full()

    np.testing.assert_allclose(residuals(values, result), 0.0, rtol=0, atol=1e-10)


def test_residuals_plus_partial_reconstruction_is_values():
    values, result = _random_full()
    scores = transform(values, result)

    total = residuals(values, result, k=2) + reconstruct(scores[:, :2], result)
    np.testing.assert_allclose(total, values, rtol=0, atol=1e-10)


def test_rank_one_residuals_are_zero():
    base = np.random.default_rng(3).normal(size=(50, 1))
    values = base * np.array([1.0, 2.5, -3.0, 0.5])

    out = residuals(values, pca(values, n_components=1))
    np.testing.assert_allclose(out, 0.0, rtol=0, atol=1e-10)


def test_shapes_with_two_of_four_components():
    values = np.random.default_rng(5).normal(size=(30, 4))
    result = pca(values, n_components=2)

    scores = transform(values, result)
    assert scores.shape == (30, 2)
    assert reconstruct(scores, result).shape == (30, 4)


_RESULT = pca(np.random.default_rng(8).normal(size=(10, 3)), n_components=2)


@pytest.mark.parametrize(
    "call",
    [
        lambda: transform(np.ones(3), _RESULT),                         # 1D
        lambda: transform(np.ones((4, 2)), _RESULT),                    # wrong column count
        lambda: transform(np.array([[1.0, np.nan, 0.0]]), _RESULT),     # NaN
        lambda: residuals(np.array([[np.inf, 0.0, 0.0]]), _RESULT),     # inf
        lambda: reconstruct(np.ones(2), _RESULT),                       # 1D
        lambda: reconstruct(np.ones((4, 0)), _RESULT),                  # 0 columns
        lambda: reconstruct(np.ones((4, 3)), _RESULT),                  # more than n columns
        lambda: reconstruct(np.array([[np.nan, 0.0]]), _RESULT),        # NaN
        lambda: residuals(np.ones((4, 3)), _RESULT, k=0),               # k < 1
        lambda: residuals(np.ones((4, 3)), _RESULT, k=3),               # k > n
    ],
)
def test_projection_invalid_inputs(call):
    with pytest.raises(ValueError):
        call()


def test_projection_inputs_not_modified():
    values, result = _random_full()
    scores = transform(values, result)
    copies = [values.copy(), scores.copy(), result.mean.copy(), result.loadings.copy()]

    transform(values, result)
    reconstruct(scores, result)
    residuals(values, result, k=2)

    for before, after in zip(copies, [values, scores, result.mean, result.loadings]):
        np.testing.assert_array_equal(after, before)
