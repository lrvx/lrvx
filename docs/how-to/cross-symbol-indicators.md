# Cross-symbol indicators

Compute an indicator that consumes **two** synchronised symbol
streams — `Correlation(BTC, ETH)`, the same at a lag, hedge
ratios, regime filters keyed off a benchmark.

> **Different page**: `multi-symbol-indicators.md` covers running
> the *same* single-input indicator (SMA, EMA, RSI) independently
> per symbol. This page covers two-input indicators where the
> output depends on values from **both** symbols at the same
> instant.

## Alignment is your job

The engine does **not** synchronise across symbols for you. Two
separate trade / bar streams arrive at different timestamps and
different cadences (BTCUSDT trades at one tick rate, ETHUSDT at
another). Before feeding a pair-input indicator you must:

1. **Pick a clock** — usually the slower symbol's bar boundaries.
2. **Forward-fill** missing observations on the faster symbol so
   each clock tick has a value for both.
3. **Drop warmup** — discard the first samples until both series
   have a value.

The `lrvx.MultiFeedClock` helper exists exactly for step (1) on the
streaming path; see [`multi-feed-clock.md`](multi-feed-clock.md).

## Batch recipe

For research / backtest preprocessing, numpy's structured arrays
are the simplest path:

```python
import lrvx
import numpy as np

# Two pre-aligned bar arrays — same length, same timestamps.
btc_close = btc_bars["close"]
eth_close = eth_bars["close"]
assert btc_close.shape == eth_close.shape

# Streaming Correlation with a 30-bar window.
corr = lrvx.Correlation(period=30)
out = np.empty(len(btc_close))
for i, (b, e) in enumerate(zip(btc_close, eth_close)):
    # update() returns None until the window fills; `or nan` would also
    # swallow a legitimate 0.0, so test for None explicitly.
    v = corr.update(b, e)
    out[i] = np.nan if v is None else v

# Final value for the trailing 30-bar window:
print(corr.value)
```

If your bar arrays are **not** pre-aligned, do it with a
timestamp join first:

```python
import pandas as pd

df = pd.merge_asof(
    btc_bars.sort_values("ts"),
    eth_bars.sort_values("ts"),
    on="ts", suffixes=("_btc", "_eth"),
    direction="backward",
)
df = df.dropna(subset=["close_btc", "close_eth"])
```

## Streaming recipe

In a live `Strategy`, subscribe to both symbols, buffer the last
seen value per symbol, and tick the indicator only when both have
a fresh value:

```python
import lrvx

class CorrelatedPair(lrvx.Strategy):
    def __init__(self, symbols):
        super().__init__(symbols)  # the ids: [btc.id, eth.id]
        self._btc_id, self._eth_id = symbols
        self._last_btc: float | None = None
        self._last_eth: float | None = None
        self._corr = lrvx.Correlation(period=30)

    def on_trade(self, ctx, trade):
        if ctx.symbol_id == self._btc_id:
            self._last_btc = trade.price
        elif ctx.symbol_id == self._eth_id:
            self._last_eth = trade.price
        if self._last_btc is None or self._last_eth is None:
            return
        # Both symbols have traded since the last tick. Drop both
        # prices after the tick, so that no price is used twice.
        c = self._corr.update(self._last_btc, self._last_eth)
        self._last_btc = self._last_eth = None
        if c is not None and abs(c) < 0.2:
            # Pair has decorrelated — example signal.
            # market_buy is (qty, symbol_name); emit_market_buy takes a symbol id.
            self.emit_market_buy(self._btc_id, 0.01)
```

This pattern is intentionally manual. The alternative — emitting
a "synced bar" event from the engine — couples the runtime to a
pairing decision (which symbol leads? what timeout?) that varies
per strategy. Keeping it caller-side keeps the engine honest.

## What about `AutoCorrelation`?

`AutoCorrelation(window, lag)` is single-input — it correlates a
series with a *lagged version of itself*. It does not give a
cross-correlation, and neither does the autocorrelation of the
difference of two series. For a cross-correlation at a lag, align
both streams as above, delay the leading one by the lag and feed the
pair to `Correlation`:

```python
from collections import deque

lag = 5
corr = lrvx.Correlation(period=30)
delayed = deque(maxlen=lag + 1)
for b, e in zip(btc_close, eth_close):
    delayed.append(b)
    if len(delayed) > lag:
        corr.update(delayed[0], e)   # BTC `lag` bars ago against ETH now
print(corr.value)
```

## See also

- [`multi-symbol-indicators.md`](multi-symbol-indicators.md) —
  the same single-input indicator across many symbols.
- [`multi-feed-clock.md`](multi-feed-clock.md) — the alignment
  primitive for streaming pair-trade decisions.
- [`../explanation/indicators.md#correlation`](../explanation/indicators.md#correlation) —
  what `Correlation` computes and how the streaming variant
  manages its window.
