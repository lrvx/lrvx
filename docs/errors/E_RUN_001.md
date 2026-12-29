---
code: E_RUN_001
title: Backtest run before set_strategy()
severity: error
since: 0.5.7
---

# E_RUN_001 — Backtest run before `set_strategy()`

`BacktestRunner.run_*()` was called without first attaching a strategy
via `set_strategy()`. The runner needs a strategy to know what to do
with each bar.

## How to fix

```python
import lrvx

class MyStrategy(lrvx.Strategy):
    def on_trade(self, ctx, trade): ...

reg = lrvx.SymbolRegistry()
btc = reg.add_symbol("binance", "BTCUSDT", tick_size=0.01)

runner = lrvx.BacktestRunner(reg, fee_rate=0.001, initial_capital=10_000)
runner.set_strategy(MyStrategy([btc]))     # ← required first
runner.run_csv("data.csv", symbol="BTCUSDT")
```

## Common causes

- The strategy class was instantiated but never passed to `set_strategy()`.
- Code was refactored and the `set_strategy()` call accidentally removed.
