# Detect lookahead bias in a strategy

Lookahead bias is the most common backtest bug in algorithmic trading: a strategy reads tomorrow's price by accident, claims a profit it could never have realized live, and quietly fails the moment it ships. The `lrvx lint lookahead` tool walks a strategy's AST and flags the obvious patterns. It is a heuristic, not a proof; run it before trusting any backtest, and treat clean output as necessary, not sufficient.

## Quick start

```bash
lrvx lint lookahead path/to/my_strategy.py
```

Sample output for a clean file:

```
lrvx lint lookahead: OK (path/to/my_strategy.py); no patterns flagged
```

For a file with a bug:

```
lrvx lint lookahead: 1 finding(s) in path/to/my_strategy.py
  17:24 [shift_negative] `.shift(-1)` reads from the future. ...
      next_close = df['close'].shift(-1)
```

Add `--json` if you want machine-readable output for CI integration.

## Patterns it catches

### `shift_negative`

`df.shift(-N)` and `Series.shift(-N)` with positive `N` read from the future. Pandas treats negative shift as "look forward". The same applies to numpy's `roll`, which fires under this same rule name, and to any third-party indicator library that adopts the pandas convention.

```python
# bug
df['next_close'] = df['close'].shift(-1)
next_close = np.roll(df['close'], -1)
```

The shift amount is read whether it arrives positionally, as a `periods=` keyword, or as a literal `**{"periods": -1}` unpack. A shift amount that only exists in a variable (`df.shift(-k)`) is not statically resolvable and is not flagged — verify those by hand.

### `backfill_future`

Pandas' `bfill()` and `backfill()` fill a gap using the next known value. The same warning applies to `fillna(method="bfill")` and `fillna(method="backfill")`. Forward fill (`ffill()`) and a literal `fillna("bfill")` replacement value are not flagged.

### `rolling_centered`

A centered rolling window can include rows after the current one, for example `s.rolling(5, center=True).mean()`. The third positional argument is also checked (`s.rolling(5, None, True)`). The default and literal `center=False` stay clean.

### `diff_negative`

A negative period in `diff(-N)` or `pct_change(-N)` compares the current row to a later one. The same warning applies to a literal `periods=-N` keyword. Zero, positive and default periods stay clean.

These checks also recognize the corresponding literal keyword dictionaries. For `shift`, `bfill`, `backfill`, `fillna`, `diff` and `pct_change`, a literal `axis=1` or `axis="columns"` (including a literal keyword dictionary) is not flagged because it reads within a row rather than across time. For example, `df.bfill(axis=1)` and `df.diff(-1, axis="columns")` stay clean, while `axis=0` and `axis="index"` remain flagged for otherwise future-reading calls. A variable axis is not assumed to select columns. Options or offsets held in variables are not resolved. Like the other method-name rules, they are heuristics and do not infer the type of the object.

### `forward_index_add`

Index arithmetic that walks forward from the current bar peeks at future rows. The literal can sit on either side of the `+`, and a tuple index (`df.iloc[i + 1, 0]`) is checked the same way. Only reads are flagged — assigning to a forward index (`out[i + 1] = v`) is a write, not a lookahead.

```python
# bug
def on_bar(self, ctx, bar):
    future = df.iloc[i + 1]     # flagged
    ahead  = arr[i + 5]         # flagged
    also   = df.iloc[1 + i]     # flagged (literal on the left)
```

Subtraction (`i - N`) is fine; the lint only fires on a positive integer literal added to the index.

### `forward_slice`

A slice whose upper bound is itself `index + N`, with `N` of 2 or more, walks past the current row the same way `forward_index_add` does, in or out of a per-bar callback.

```python
# bug
future_window = close[i:i+3]
```

The upper bound of a slice is exclusive, so `index + 1` stops at the current row and is not flagged. `close[i-19:i+1]` (the last 20 bars), `close[:i+1]` and `df.iloc[:i+1]` read clean. An index of `i + 1`, as in `close[i + 1]`, is still a future row and is reported as `forward_index_add`.

A pandas `.loc` slice includes its upper bound, so `df.loc[:i+1]` reads row `i + 1` and is reported, as are `df.close.loc[i-19:i+1]` and the row slice of `df.loc[i-19:i+1, "close"]`.

### `open_upper_slice_in_callback`

Inside a per-bar callback (a function named `on_trade`, `on_bar`, `on_book`, `on_book_update`, `on_book_top`, `on_touch`, `on_tick`, `on_quote`, `signal`, `should_enter`, `should_exit`, `compute` or `update`), an open-upper slice whose lower bound is a bare name spans every future row.

```python
# bug
def on_bar(self, ctx, bar):
    history_plus_future = bar.history[i:]   # flagged
```

Cap the upper bound at the current index (`bar.history[i - 100:i]`) and the lint stays quiet. A literal lower bound is a different idiom, not a lookahead, and is not flagged: `buf = buf[1:]` (drop the oldest entry) and `last20 = buf[-20:]` (a fixed tail window) both read clean regardless of callback depth.

### Slices inside a tuple index

`forward_slice` and `open_upper_slice_in_callback` also check a slice that is one part of a tuple index. For `.iloc` and `.loc` only the first part is checked, because the second one selects columns. For any other object every part is checked.

```python
df.iloc[i:i+3, 0]        # flagged: the next two rows of one column
df.loc[i:, 'close']      # flagged inside a per-bar callback
arr[0, i:i+3]            # flagged
df.iloc[i, j:j+3]        # not flagged: j selects columns
```

### `future_attr_name`

Attributes named `next_*`, `future_*`, or `lookahead_*` look like deliberate future references. The lint flags them so you confirm by hand. Some are legitimate (`next_funding_time` is published in advance by the exchange); the warning exists so the read is intentional, not accidental.

## Use it from Python

`lrvx.lookahead.validate_strategy_no_lookahead(code)` takes the source of a strategy as a string and returns the findings as JSON. An AI agent with a terminal can run `lrvx lint lookahead --json strategy.py` for the same result.

## What it does not catch

The detector is intentionally narrow. It will miss:

- An offset held in a variable rather than a literal. With `K = 1`, `df['close'].shift(-K)` is not flagged, and neither are `arr[i + n]` and `df.loc[t + delta]`. The lint resolves literals; it does not trace values.
- A read inside a helper function. The open-upper-slice rule applies only inside functions named like a per-bar callback (the names listed above), so `def peek(self, i): return self.closes[i:]` passes even when `on_bar` calls it. The scoping is by name alone: any function named `update` or `compute` counts as a callback wherever it is defined.
- An open-upper slice whose lower bound is not a bare name. Inside `on_bar`, `self.closes[i:]` is flagged; `self.closes[self.i:]` and `self.closes[i - 1:]` are not.
- Function calls that peek at future state inside code the lint does not read: it parses one file and does not follow imports.
- Indirect lookahead through external state (e.g. a global cache populated from a future bar).
- Vectorised computations that read forward without index arithmetic (`np.where(df['close'] > df['close'].rolling(5).mean(), ...)` is fine; rolling-window configurations held in variables or using custom indexers can still leak).
- Boolean masks built from forward-looking data and applied to the current row.

A file the lint cannot read at all — wrong encoding, deleted mid-scan, no read permission — surfaces as a `read_error` finding rather than crashing the process, the same way a syntax error does.

A strategy that needs a hard guarantee should pair this lint with an integration test: run on a tape, then re-run on the same tape with the last K rows truncated, and confirm signals up to bar `T-K` are identical between both runs. lrvx does not ship that test; it belongs next to the strategy it protects.

## Wiring into CI

```yaml
- name: Lint strategies for lookahead bias
  run: |
    set -e
    for f in strategies/*.py; do
      lrvx lint lookahead "$f"
    done
```

`lrvx` is the console script installed with `lrvx`. Without it on
`PATH`, call the module directly: `python3 -m lrvx.cli lint
lookahead "$f"` (`lrvx` itself has no `__main__`).

`--json` lets you aggregate findings across many strategies if you have a fleet. Exit code is `0` when clean, `1` when the lint flags anything, `2` when the file is missing.

## See also

* [Replay-equivalence gate](../explanation/replay-equivalence-gate.md). Pins the engine, not your strategy: four frozen order scenarios run on a seven-trade tape, and each scenario's trade count, fills and filled quantity are compared field by field with its frozen `expected_output.json`.
* [Backtesting](backtest.md). The pipeline this lint protects.
* [Reproducibility bundles](reproducibility-bundles.md). Bundle a strategy plus a tape plus the expected output and the bias becomes visible in the `validate` diff.
