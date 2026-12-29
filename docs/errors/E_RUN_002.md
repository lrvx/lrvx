---
code: E_RUN_002
title: No data loaded
severity: error
since: 0.5.7
---

# E_RUN_002 — No data loaded

`Engine` was asked for bars before any market data was loaded. The same
code covers two calls that have nothing to work on yet:
`BacktestRunner.equity_curve()`, `trades()` or `open_positions()` before
the first `run_*` finished, and `GridSearch.run()` with no axis.

## How to fix

Load OHLCV bars before using the engine:

```python
eng = lrvx.Engine()
eng.load_csv("btc.csv", symbol="BTCUSDT")   # ← load first

signals = lrvx.SignalBuilder()
signals.buy(int(eng.ts()[0]), 1.0)
eng.run(signals)
```

For OHLCV-from-arrays:

```python
eng.load_ohlcv({
    "ts": ts_array,
    "open": open_array,
    "high": high_array,
    "low": low_array,
    "close": close_array,
    "volume": volume_array,
}, symbol="BTCUSDT")
```

## Common causes

- The data-loading call was skipped.
- `BacktestRunner` results were read before a run, or `add_axis(...)` was
  never called on a `GridSearch`.
