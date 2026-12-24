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
