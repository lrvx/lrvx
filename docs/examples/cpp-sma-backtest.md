# C++ — SMA backtest

A C++ backtest of an SMA(10/30) crossover: one `Strategy` subclass, fed one-minute bars from a CSV by `BacktestRunner`.

From the root of the repository:

```bash
cmake -B build -DLRVX_BUILD_DEMO=ON -DLRVX_ENABLE_BACKTEST=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build --target cpp_sma_backtest
./build/demo/cpp_sma_backtest docs/examples/data/btcusdt_1m.csv
```

```cpp
--8<-- "examples/cpp_sma_backtest.cpp"
```

## What it shows

- Inheriting from `lrvx::Strategy` (not `IStrategy`): it keeps the position of each symbol and has the `emit...` calls that place orders.
- `onSymbolBar` runs once per closed bar. `ctx.isFlat()` and `ctx.isLong()` read the position the fills have built up, so the strategy keeps no flags of its own.
- `util::readOhlcvCsv` parses the CSV, and `BacktestRunner::runBars` replays the bars. For recorded `.lrvx` segments, `BacktestRunner::run` takes a reader instead.
- `BacktestResult::computeStats()` returns the statistics that Python returns as a dict.

## The same strategy in Python

[Python — backtest & live](python-backtest-vs-live.md) runs the same crossover
and also takes it live through `Runner`.

Its profit differs slightly from the one here. `run_csv` replays each close as a
trade, and an order fills at the close that caused it. `runBars` replays whole
bars, and an order sent from `onSymbolBar` fills at the open of the next bar.
Python's `BacktestRunner.run_bars` works the same way as `runBars` and gives the
same numbers.
