from __future__ import annotations

from dataclasses import dataclass
import numpy as np


@dataclass(frozen=True)
class PCAResult:
    eigenvalues: np.ndarray
    explained_variance_ratio: np.ndarray
    loadings: np.ndarray
    mean: np.ndarray


def pca(values: np.ndarray, n_components: int | None = None) -> PCAResult:
    arr = np.asarray(values, dtype=float)

    if arr.ndim != 2:
        raise ValueError("values must be a 2D array")

    t_rows, s_cols = arr.shape
    if t_rows < 2:
        raise ValueError("values must have at least two rows")

    if not np.all(np.isfinite(arr)):
        raise ValueError("values must not contain NaN or infinity")

    max_components = min(t_rows, s_cols)
    if n_components is None:
        k = max_components
    else:
        if not (1 <= n_components <= max_components):
            raise ValueError(f"n_components must be between 1 and {max_components}")
        k = n_components

    mean = arr.mean(axis=0)
    centered = arr - mean

    _, singular_values, vt = np.linalg.svd(centered, full_matrices=False)

    all_eigenvalues = (singular_values ** 2) / (t_rows - 1)
    total_variance = all_eigenvalues.sum()

    eigenvalues = all_eigenvalues[:k]
    if total_variance == 0:
        explained_variance_ratio = np.zeros(k, dtype=float)
    else:
        explained_variance_ratio = eigenvalues / total_variance

    loadings = vt[:k].T.copy()

    # Deterministic sign convention: largest absolute weight in each column is positive.
    # np.argmax returns the first index on a tie.
    for j in range(k):
        idx = int(np.argmax(np.abs(loadings[:, j])))
        if loadings[idx, j] < 0:
            loadings[:, j] = -loadings[:, j]

    return PCAResult(
        eigenvalues=eigenvalues,
        explained_variance_ratio=explained_variance_ratio,
        loadings=loadings,
        mean=mean,
    )