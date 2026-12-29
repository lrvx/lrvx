# White's reality check

A bootstrap test for whether the **best** strategy among K candidates
beats zero, after correcting for the bias from picking the best.

The data-snooping problem: take 50 random strategies, keep the one
with the highest Sharpe, the marginal p-value looks great — but the
multiple-comparison penalty usually erases it. White (2000) handles
the penalty directly. Under the null that no strategy has positive
expected excess return, the test asks how likely the observed best
statistic is.

The implementation uses the [stationary bootstrap of Politis & Romano
(1994)][PR94] so the bootstrap samples preserve the autocorrelation
of the original return series.

[PR94]: https://www.jstor.org/stable/2290993

## Inputs

A 2D matrix of **excess returns** shaped `(num_strategies,
num_periods)`. Each row is one strategy's return series. Benchmark
adjustment is on the caller — pass raw returns to test against zero,
or `returns - benchmark` otherwise.

`num_bootstrap` is the resample count (default 10 000).
`avg_block_size` is the mean block length; `0` (default) picks
`sqrt(num_periods)`, a standard rule of thumb for return-series
autocorrelation.

A NaN or an infinite value in the returns or in `avg_block_size` is an error
(`E_VAL_002`) that names its place, for example `returns at row 2, column 10`.
Both `lrvx.whites_reality_check` in Python and
`lrvx::stats::whitesRealityCheck` in C++ raise it as `LrvxError`.

## Run it

```python
import lrvx
import numpy as np

# rows = strategies, cols = periods. Pass excess returns.
returns = np.array([
    strat_a_excess_returns,   # length T
    strat_b_excess_returns,
    strat_c_excess_returns,
])

result = lrvx.whites_reality_check(
    returns,
    num_bootstrap=10_000,
    avg_block_size=0.0,   # auto = sqrt(T)
    seed=42,
)
print(f"best strategy index: {result['best_index']}")
print(f"observed statistic : {result['best_stat']:.4f}")
print(f"p-value            : {result['p_value']:.4f}")
```

A small p-value (say <5%) means the best strategy's edge survives
the multiple-comparison correction. A large one says the apparent
edge is likely a lucky pick.

## Pairing with `GridSearch` and walk-forward

This is what to run after a grid search before keeping the
top-Sharpe cell.

```python
import numpy as np
import lrvx

results = grid.run()

# Build (K, T) returns from per-cell return series. The factory adds the
# series to the dict it returns, here as "bar_returns": equity-curve
# log-returns, per-trade returns, or per-bar PnL.
returns = np.stack([cell["stats"]["bar_returns"] for cell in results])

# Pass excess returns. Test against zero here; subtract a benchmark
# series before this line if needed.
out = lrvx.whites_reality_check(returns, num_bootstrap=10_000)
print(f"Best of {len(results)} cells: p={out['p_value']:.4f}")
```

Same pattern with [walk-forward](walk-forward.md): feed the
out-of-sample return series for each parameter setting and check
whether the best one is still significant after the sweep.

## Caveats

- The bootstrap recentres each strategy's mean to zero before
  building the bootstrap distribution. `best_stat` reflects the
  in-sample mean; the comparison happens against the bootstrap
  draws.
- The stationary bootstrap preserves short-range autocorrelation
  via block resampling, but does not address survivorship bias in
  the strategy pool or look-ahead bias in the data.
- The seed is fixed (`seed=42` by default), so the same inputs produce
  the same p-value. Pass another `seed=` to draw other resamples.
- The penalty grows quickly with K. A 10 000-sample bootstrap is
  fine up to a few hundred candidates; above that, push
  `num_bootstrap` higher.
