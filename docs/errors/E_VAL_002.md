---
code: E_VAL_002
title: Invalid argument to a constructor or function
severity: error
---

# E_VAL_002 — Invalid argument to a constructor or function

A value passed into lrvx fell outside the accepted range.
Common cases:

- `deflated_sharpe`, `pbo_cscv` or `whites_reality_check` got a NaN or an
  infinite value. The message names the array and the index, or the row and
  column.
- `DataReader` or `MergedTapeReader` got a negative `reorder_window_ns`.
- A price CSV has a cell that is not a number. The message names the
  file, the line and the column.
- A column of bars, trades, book levels or option quotes has a NaN or an
  infinite value: `BacktestRunner.run_bars` and `run_ohlcv`,
  `WalkForwardRunner.run_bars`, `Engine.load_ohlcv` and `load_df`, the
  `aggregate_*_bars` functions, `OrderBook.apply_snapshot`,
  `DataWriter.write_option_quotes` and others. The message names the function,
  the column and the row, counted from 0.
- `BacktestRunner` got a `slippage_model` it does not know, or
  `run_tape_bars` got an `interval_seconds` that is not a positive number
  or a symbol the tape has no trades for.
- `Engine.resample` got a `label` other than `"start"` and `"end"`.
- `Runner.replace_strategy` was called for a slot that is being replaced
  already: from another thread, or from the `on_stop` of the strategy that
  leaves it. Or the new strategy has other symbols than the old one.
- `BacktestRunner` was built with slippage or latency settings and then given
  an executor of your own, which would not use them.

The exception message includes the field name and the bad value.

Not every bad argument has this code: many constructors and functions, the
latency models among them, raise a plain `ValueError`. `LrvxError` is not a
subclass of `ValueError`, so catch both if you catch either.

## How to fix

Inspect the failing call site and replace the offending value before the
call. Clean the returns before they reach a statistic: a NaN there is almost
always the first bar of a `pct_change()` or a bar with no price. Drop or fill
the bars with no price before a run. lrvx does not guess which of the two you
want, and it never skips a row.

```python
import numpy as np
import lrvx

# Bad -- reorder_window_ns cannot be negative.
# lrvx.DataReader("./tape", reorder_window_ns=-1)

# Good.
lrvx.DataReader("./tape", reorder_window_ns=30_000_000_000)   # 30 s

# Bad -- the first return of a price series is NaN.
# lrvx.deflated_sharpe(returns, trial_sharpes)

# Good.
returns = returns[np.isfinite(returns)]
lrvx.deflated_sharpe(returns, trial_sharpes)

# Bad -- a bar with no trades in it has no price.
# engine.load_df(df)

# Good: leave the bar out, or carry the last close over it.
engine.load_df(df.dropna(subset=["open", "high", "low", "close", "volume"]))
```

## Common causes

- A NaN in the returns: the first bar has no previous price, or a bar has
  no price at all.
- A DataFrame that was reindexed to a full time grid or joined with another
  one: pandas fills the gaps with NaN.
- A header, a blank or a thousands separator in a numeric column of a CSV.
- A sentinel such as `-1` passed to mean "not set". Leave the argument out.

## See also

- [Numbers that are not finite](../bindings/python.md#numbers-that-are-not-finite)
- [Aggregate tape events](../how-to/aggregate-tape-events.md)
- [Tape record and diff](../how-to/tape-record.md)
