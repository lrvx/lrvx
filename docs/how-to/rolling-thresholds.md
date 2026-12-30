# Rolling top-K thresholds for extreme-event filters

A common pattern in research strategies: "fire when this bar's metric is in the top-K of the trailing N-bar window." Range breakout, volume spike, abs-return tail, count-of-prints all reduce to the same primitive once the per-bar metric is computed.

The naive Python loop:

```text
WARMUP = 30 * 24   # 30 days of 1h bars
for i in range(WARMUP, n):
    win = metric[i - WARMUP : i]
    thr = np.partition(win, -K)[-K]
    if metric[i] >= thr:
        ...
```

`lrvx.rolling.top_k_threshold` processes the windows in blocks with a vectorized `np.partition`, because `np.partition` copies its input and one call for all windows would need `(n - window) * window` numbers in memory.

## Function

```text
lrvx.rolling.top_k_threshold(
    values: ArrayLike,
    *,
    window: int,
    k: int = 1,
    out_dtype: np.dtype | None = None,
) -> np.ndarray
```

`thr[i]` is the `k`-th largest value in `values[i - window : i]`. The bar at index `i` itself is excluded, so the helper does not leak future information into the threshold. The first `window` slots are filled with `NaN` so callers can mask out the warmup with `~np.isnan(thr)`.

A window with a `NaN` in it gives `NaN` for every `k`, because a missing value has no rank. Infinite values are ranked like any other number.

## Example

The script below is the same one CI runs on every push. It computes a top-3 threshold over a 100-bar trailing window on a synthetic per-bar metric and confirms the result matches an explicit `np.partition` call:

```python
--8<-- "examples/python_rolling_top_k.py"
```

## Performance

Comparison on Apple M4 Pro, Python 3.12, numpy 2.5.5, best of 3, using the loop at the top of this page:

| Bars | `window` | `top_k_threshold` | Loop with `np.partition` |
|---|---|---|---|
| 17,520 | 720 | 60 ms | 70 ms |
| 70,000 | 720 | 248 ms | 289 ms |
| 70,000 | 100 | 40 ms | 78 ms |
| 70,000 | 20 | 10 ms | 50 ms |

Without `NaN` in the input, the helper gives the same values as the loop, with bar `i` excluded, `NaN` in the warm-up, and more speed for short windows.

## When to use a C++ aggregator instead

If the per-bar metric is itself derived from a tape (not from a pre-computed numpy array), pair `top_k_threshold` with the `OHLCBinAggregator` so the metric and the threshold are produced in a single pass over the tape. The threshold computation stays in numpy because the work is bounded by the OHLC output (one row per bar, not one row per trade); the savings from pushing it down to C++ would not be measurable next to the I/O.

A streaming per-trade top-K (a tape-side filter that emits only the buckets above some trailing-window threshold, without materialising every bucket) is tracked as a separate aggregator task when a use case actually needs it.
