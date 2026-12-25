from __future__ import annotations

import warnings
import numpy as np

def _validate_and_prepare(values: np.ndarray) -> np.ndarray:
    arr = np.asarray(values, dtype=np.float64)
    if arr.ndim != 2:
        raise ValueError(f"Expected a 2D array, got {arr.ndim}D")
    return arr.copy()

def demean(values: np.ndarray) -> np.ndarray:
    arr = _validate_and_prepare(values)
    if arr.size == 0:
        return arr

    with warnings.catch_warnings():
        warnings.simplefilter("ignore", category=RuntimeWarning)
        row_mean = np.nanmean(arr, axis=1, keepdims=True)
        return arr - row_mean

def zscore(values: np.ndarray, ddof: int = 1) -> np.ndarray:
    arr = _validate_and_prepare(values)
    if arr.size == 0:
        return arr

    finite_mask = np.isfinite(arr)
    arr_for_min = np.where(finite_mask, arr, np.inf)
    arr_for_max = np.where(finite_mask, arr, -np.inf)
    row_min = np.min(arr_for_min, axis=1, keepdims=True)
    row_max = np.max(arr_for_max, axis=1, keepdims=True)
    has_spread = row_min < row_max

    with warnings.catch_warnings():
        warnings.simplefilter("ignore", category=RuntimeWarning)
        row_mean = np.nanmean(arr, axis=1, keepdims=True)
        row_std = np.nanstd(arr, axis=1, ddof=ddof, keepdims=True)
        demeaned = arr - row_mean
        valid_std = has_spread & np.isfinite(row_std) & (row_std > 0)
        out = np.full_like(arr, np.nan, dtype=np.float64)
        np.divide(demeaned, row_std, out=out, where=valid_std)

    return out

_RANK_METHODS = ("average", "min", "max", "dense", "ordinal")

def rank(values: np.ndarray, method: str = "average") -> np.ndarray:
    """Rank each value against the other values of its row.

    The smallest value of a row has rank 1. NaN is left out of the ranking
    and stays NaN; infinities are ranked like any other value. ``method``
    says what tied values get: "average", "min", "max", "dense" or
    "ordinal" (distinct ranks in the order the values appear in the row).
    """
    if method not in _RANK_METHODS:
        raise ValueError(
            f"Unknown method {method!r}, expected one of {', '.join(_RANK_METHODS)}"
        )
    arr = _validate_and_prepare(values)
    out = np.full(arr.shape, np.nan, dtype=np.float64)

    for i, row in enumerate(arr):
        present = ~np.isnan(row)
        x = row[present]
        if x.size == 0:
            continue

        order = np.argsort(x, kind="stable")
        sorted_x = x[order]
        starts_group = np.empty(x.size, dtype=bool)
        starts_group[0] = True
        starts_group[1:] = sorted_x[1:] != sorted_x[:-1]

        group = np.cumsum(starts_group) - 1
        first = np.flatnonzero(starts_group) + 1.0
        size = np.diff(np.append(first, x.size + 1.0))

        if method == "ordinal":
            sorted_ranks = np.arange(1.0, x.size + 1.0)
        elif method == "min":
            sorted_ranks = first[group]
        elif method == "max":
            sorted_ranks = (first + size - 1.0)[group]
        elif method == "dense":
            sorted_ranks = group + 1.0
        else:
            sorted_ranks = (first + (size - 1.0) / 2.0)[group]

        ranks = np.empty(x.size, dtype=np.float64)
        ranks[order] = sorted_ranks
        out[i, present] = ranks

    return out
