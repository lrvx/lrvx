# Parameter optimization with grid search

Find good strategy parameters by sweeping a grid and ranking results. The pattern is the same in Python and C++: define a grid, run a backtest per combination, rank by your chosen metric.

## Quick start

=== "Python"

    `my_strategies.py` holds the `SmaCrossover` from [Strategy classes](strategy-classes.md).

    ```python
    import lrvx
    import pandas as pd
    from my_strategies import SmaCrossover

    def run_one(fast: int, slow: int) -> dict:
        reg = lrvx.SymbolRegistry()
        btc = reg.add_symbol("binance", "BTCUSDT", tick_size=0.01)
        strat = SmaCrossover([btc], fast=fast, slow=slow)
        bt = lrvx.BacktestRunner(reg, fee_rate=0.0004, initial_capital=10_000)
        bt.set_strategy(strat)
        return bt.run_csv("data/btcusdt_1m.csv", "BTCUSDT")

    rows = []
    for fast in [5, 10, 15, 20]:
        for slow in [20, 30, 40, 50]:
            if fast >= slow:
                continue
            stats = run_one(fast, slow)
            rows.append({"fast": fast, "slow": slow, **stats})

    df = pd.DataFrame(rows).sort_values("sharpe_ratio", ascending=False)
    print(df.head())
    df.to_csv("grid_results.csv", index=False)
    ```

    For parallelism, wrap `run_one` in `multiprocessing.Pool` or `concurrent.futures.ProcessPoolExecutor`. Use processes, not threads: `run_csv` calls the strategy on every bar, and only one thread at a time runs Python, so threads take turns and give no speedup. [Several runs at once](backtest.md#several-runs-at-once) says when threads do help.

=== "C++"

    ```cpp
    #include "lrvx/backtest/backtest_optimizer.h"
    #include "lrvx/backtest/optimization_stats.h"

    struct MAParams {
      int fastPeriod, slowPeriod;
      std::string toString() const {
        return "fast=" + std::to_string(fastPeriod) + ",slow=" + std::to_string(slowPeriod);
      }
    };

    struct MAGrid {
      std::vector<int> fastPeriods = {5, 10, 15, 20};
      std::vector<int> slowPeriods = {20, 30, 40, 50};
      size_t totalCombinations() const { return fastPeriods.size() * slowPeriods.size(); }
      MAParams operator[](size_t i) const {
        return { fastPeriods[i / slowPeriods.size()], slowPeriods[i % slowPeriods.size()] };
      }
    };

    BacktestOptimizer<MAParams, MAGrid> optimizer;
    optimizer.setParameterGrid(MAGrid{});
    optimizer.setBacktestFactory([&](const MAParams& p) { return runBacktest(p); });
    auto results = optimizer.runLocal();
    auto ranked  = BacktestOptimizer<MAParams, MAGrid>::rankResults(results, RankMetric::SharpeRatio);
    std::cout << "Best: " << ranked[0].parameters.toString() << "\n";
    ```

`runLocal(numThreads)` runs the combinations on that many threads, one per hardware thread when it is 0, and returns the results in grid order. The factory is called from several threads at once, so it builds everything a backtest touches per call and shares only read-only inputs, such as a bar vector loaded once. The type-erased `GridSearch::run(numThreads)` works the same way from C++.

## Ranking metrics

Keys below are for the dict returned by `BacktestRunner.run_csv` / `run_ohlcv` / `run_bars` / `run_tape` / `run_tapes`, which is what the examples on this page rank on.

| Metric | Python | C++ (`RankMetric::*`) |
|---|---|---|
| Sharpe | `sharpe_ratio` | `SharpeRatio` |
| Sortino | `sortino_ratio` | `SortinoRatio` |
| Calmar | `calmar_ratio` | `CalmarRatio` |
| Total return | `return_pct` | `TotalReturn` |
| Max drawdown | `max_drawdown_pct` | `MaxDrawdown` |
| Win rate | `win_rate` | `WinRate` |
| Profit factor | `profit_factor` | `ProfitFactor` |

All three ratios are on this dict. `BacktestResult.stats()` carries the same names plus the trade-duration, streak and TWR fields — see [Two stats shapes, one set of key names](backtest.md#two-stats-shapes-one-set-of-key-names).

## Filtering, stability, statistical tests

The C++ `BacktestOptimizer` ships ranking, filtering, bootstrap CIs, and permutation tests as templated utilities (see [`optimization_stats.h`](../reference/api/backtest/optimization_stats.md)). The same primitives are exposed as free functions in `lrvx` — prefer them over hand-rolling with `scipy`:

=== "Python"

    ```python
    import numpy as np
    import lrvx

    sharpes = df["sharpe_ratio"].values
    returns = df["return_pct"].values
    print("mean Sharpe:", sharpes.mean(), " std:", sharpes.std())
    print("corr(Sharpe, return):", np.corrcoef(sharpes, returns)[0, 1])

    # Is the best cell better than luck? Ask on bars that the sweep has not seen.
    # held_out: close prices of the bars after the sweep, shape (T,)
    best = df.iloc[0]
    fast = lrvx.sma(held_out, int(best["fast"]))
    slow = lrvx.sma(held_out, int(best["slow"]))
    long = (fast > slow)[:-1]  # the position held over each return
    log_returns = np.diff(np.log(held_out))

    # Bootstrap 95% CI for the mean return per bar -> (lower, median, upper)
    print("CI:", lrvx.bootstrap_ci(log_returns * long, confidence=0.95, num_samples=10_000))

    # Two-sample permutation test: bars in the position vs. the other bars -> p-value
    print("p =", lrvx.permutation_test(log_returns[long], log_returns[~long], num_permutations=10_000))

    # Multiple-comparison correction across K candidate strategies.
    # excess: shape (K, T) of EXCESS returns -> {p_value, best_stat, best_index}
    print(lrvx.whites_reality_check(excess, num_bootstrap=10_000))
    ```

    Do not run these two tests on the scores of the cells. The cells trade the
    same prices, so their scores move together, and the best cells differ from
    the worst ones by construction. A comparison of the top cells with the bottom
    cells gives a small p-value on pure noise too.

    `lrvx` also ships `profit_factor(returns)`, `win_rate(trade_pnls)` and
    `trade_pnl(signal_long, signal_short, log_returns)`.

=== "C++"

    ```cpp
    using Stats = OptimizationStatistics<MAParams, MAGrid>;
    Stats::printSummary(results);
    auto sharpes = extractMetric(results, RankMetric::SharpeRatio);
    auto ci      = Stats::bootstrapCI(sharpes, 0.95, 10000);     // .lower / .median / .upper
    auto pValue  = Stats::permutationTest(group1, group2, 10000);
    bool wrote   = Stats::generateReport(results, "report.md");  // false if the path can't be opened
    ```

    `generateReport` prints the Drawdown column straight from
    `max_drawdown_pct`, which is already a percent -- 10.00% means ten
    percent of the account. The Win Rate column beside it is scaled from a
    fraction, which is why only one of the two carries a `* 100`.

    `bootstrapCI` and `permutationTest` resample with a fixed default seed
    (`42`), so the same inputs always return the same result; pass a trailing
    `seed` argument for an independent resample. See
    [`optimization_stats.h`](../reference/api/backtest/optimization_stats.md)
    for the full signatures.

## Best practices

1. **Avoid overfitting** — every extra parameter increases overfit risk
2. **Walk-forward** — optimise on train, validate on a held-out test slice
3. **Parameter stability** — the best point should have good neighbours, not be an isolated peak; `grid_neighborhood` measures that
4. **Realistic costs** — include slippage and exchange fees
5. **Statistical significance** — bootstrap CI / permutation tests on data the sweep has not seen separate luck from edge; `pbo_cscv` and `deflated_sharpe` ask whether the selection itself overfit (see [Overfitting checks](robustness-statistics.md))

## Type-erased `GridSearch` class

The template-based `BacktestOptimizer<ParamsT, GridT>` shown above is C++-only. `GridSearch` takes axes of `double` values and a factory callback, and works from Python as well. Last axis varies fastest (row-major flatten).

```python
import lrvx

reg = lrvx.SymbolRegistry()
btc = reg.add_symbol("exchange", "BTCUSDT", 0.01)


def factory(params):
    fast, slow = int(params[0]), int(params[1])
    if fast >= slow:
        return {"sharpe_ratio": 0.0, "return_pct": 0.0, "total_trades": 0}

    class _S(lrvx.Strategy):
        def __init__(self, syms):
            super().__init__(syms)
            self.fast = lrvx.SMA(fast)
            self.slow = lrvx.SMA(slow)
        def on_trade(self, ctx, t):
            f = self.fast.update(t.price); s = self.slow.update(t.price)
            if f is None or s is None or not self.slow.ready: return
            if f > s and ctx.is_flat(): self.market_buy(0.01)
            elif f < s and ctx.is_long(): self.market_sell(0.01)

    bt = lrvx.BacktestRunner(reg, 0.0004, 10_000)
    bt.set_strategy(_S([btc]))
    return bt.run_csv("data/btcusdt_sample.csv", symbol="BTCUSDT")


gs = lrvx.GridSearch()
gs.add_axis([5.0, 10.0, 20.0])
gs.add_axis([30.0, 50.0, 100.0])
gs.set_factory(factory)
for r in gs.run():
    fast, slow = r["params"]
    s = r["stats"]
    print(f"fast={int(fast):3d} slow={int(slow):3d}: "
          f"return={s['return_pct']:+.4f}% sharpe={s['sharpe_ratio']:+.4f}")
```

The factory takes `list[float]` and returns the same dict shape as `BacktestRunner.run_csv`. The dict comes back unchanged as `stats` in the result. A return value that is not a dict raises `E_RUN_003`, and an exception from the factory stops the run and reaches the caller of `run()`.

### Pairs with walk-forward

Compose with [walk-forward](walk-forward.md): run a `GridSearch` on each fold's train slice, pick the best params by your criterion, evaluate on test. The two primitives stay separate so the choice of "best" stays opinionated to the caller (sharpe vs. profit factor vs. drawdown-aware).

### Limitations

`GridSearch.run()` in Python runs the combinations one after another: the factory holds the GIL while it builds and runs the strategy. A parallel sweep from Python uses the process pool shown in the quick start; from C++, `GridSearch::run(numThreads)` and `BacktestOptimizer::runLocal(numThreads)` run on threads. The result list is unsorted — sort or filter on the caller side.

## See also

- [Backtesting](./backtest.md)
- [Walk-forward](./walk-forward.md)
- [Optimization stats reference (C++)](../reference/api/backtest/optimization_stats.md)
- [Python optimizer reference](../reference/python/optimizer.md)
