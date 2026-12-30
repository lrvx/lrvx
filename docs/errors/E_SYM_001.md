---
code: E_SYM_001
title: Symbol is not registered
severity: error
since: 0.1.0
---

# E_SYM_001 — Symbol is not registered

A request referenced a symbol name (e.g. `"BTCUSDT"`) that the engine or
the `SymbolRegistry` has never seen. lrvx maps every name to a compact
`uint32_t` ID up front, so a name has to be known before anything refers
to it.

## Where it fires

- `Engine.run(signals)` when a signal names a symbol that has no data
  loaded, and the `Engine` accessors (`close("…")`, `ts("…")`,
  `resample("…", …)`) for a name that was never loaded.
- `BacktestRunner.run_csv()`, `run_ohlcv()` and `WalkForwardRunner` when
  the `symbol` argument is not in the `SymbolRegistry` they were built with.
- `Runner.on_trade("…")` and the other methods that bring events, the same way.
- `Strategy` methods that take a symbol (`market_buy(..., symbol="…")`,
  `position("…")`) when the strategy was not created for a symbol of that name.

With `Runner`, `BacktestRunner`, `WalkForwardRunner` and `Strategy` a symbol is given by
name (`"BTCUSDT"`), by exchange and name (`"bybit:BTCUSDT"`), by id or as the
`Symbol` that `add_symbol` returned. A name that two exchanges list is
[`E_SYM_002`](E_SYM_002.md).

## How to fix

With `Engine`, a symbol exists once its data is loaded. Load it under the
same name that the signals use:

```python
import lrvx

eng = lrvx.Engine()
eng.load_csv("btc.csv", symbol="BTCUSDT")   # ← load under this name

signals = lrvx.SignalBuilder()
signals.buy(int(eng.ts()[0]), 1.0, symbol="BTCUSDT")   # ← then reference it
eng.run(signals)
```

With `BacktestRunner`, register the symbol first:

```python
class MyStrategy(lrvx.Strategy):
    def on_trade(self, ctx, trade): ...

reg = lrvx.SymbolRegistry()
btc = reg.add_symbol("bybit", "BTCUSDT", 0.1)

bt = lrvx.BacktestRunner(reg)
bt.set_strategy(MyStrategy([btc]))
bt.run_csv("btc.csv", symbol="BTCUSDT")
```

## Common causes

- **Typos** between the registered name and the one referenced later.
  lrvx is case-sensitive; `"BTCUSDT"` and `"btcusdt"` are different
  symbols.
- **Forgetting to register a symbol** that appears in the dataset but
  isn't part of the strategy's declared universe — register every symbol
  you intend to read from, even if you won't trade it.
- **Loading without a name**: `load_csv(path)` infers the symbol from the
  file name, and `load_ohlcv(data)` uses `"default"`.

## Diagnosing

The `LrvxError` exception carries the offending symbol name in its
`message` field. Print the known set to compare:

```python
try:
    eng.run(signals)
except lrvx.LrvxError as e:
    print(f"{e.code}: {e.message}")
    print(f"registered: {sorted(eng.symbols)}")
```
