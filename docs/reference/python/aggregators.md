# Aggregators

Aggregate raw trades into bars using different policies. All functions accept numpy arrays and release the GIL.

## Common Parameters

All aggregation functions share the same input signature:

| Parameter | Type | Description |
|-----------|------|-------------|
| `timestamps` | `int64[]` | Trade timestamps in nanoseconds |
| `prices` | `float64[]` | Trade prices |
| `quantities` | `float64[]` | Trade quantities |
| `is_buy` | `uint8[]` | Buy/sell flag (non-zero = buy, 0 = sell) |

`is_buy` is the inverse of the `side` field on `PyTrade` from [`DataReader`](replay.md#pytrade-dtype), where `0 = buy` and `1 = sell`. Convert with `(trades['side'] == 0).astype(np.uint8)` — passing `side` straight through inverts every bar's buy volume (price times quantity, in the quote currency).

**Returns:** `numpy.ndarray` with `PyExtBar` structured dtype. Only fully
closed bars are returned -- a trailing bar still open when the trade array
ends is dropped, so the bar count depends only on the input, not on where
the array happens to stop. Node, QuickJS, and Codon return the same count on
identical input. To see a bar the moment it closes during a live run, use
the bus-fed `BarAggregator` / `Strategy.lastClosedBar` path instead of this
batch function.

### PyExtBar Dtype

| Field | Type | Description |
|-------|------|-------------|
| `start_time_ns` | `int64` | Bar open timestamp (unix ns); for time bars a multiple of the interval, so a 60 s bar starts on a wall-clock minute |
| `end_time_ns` | `int64` | Bar close timestamp (unix ns) |
| `open_raw` | `int64` | Open price * 10^8 |
| `high_raw` | `int64` | High price * 10^8 |
| `low_raw` | `int64` | Low price * 10^8 |
| `close_raw` | `int64` | Close price * 10^8 |
| `volume_raw` | `int64` | Total notional volume (price times quantity, in the quote currency) * 10^8 |
| `buy_volume_raw` | `int64` | Buy-side notional volume (price times quantity, in the quote currency) * 10^8 |
| `trade_count` | `int64` | Number of trades in bar |
| `close_reason` | `uint8` | Why the bar closed: `0` threshold, `2` forced, `3` warmup. Every bar this batch path returns closed on its own threshold, so `0` here. |

---

## Functions

### `aggregate_time_bars(..., interval_seconds)`

Aggregate trades into fixed time intervals.

```python
bars = lrvx.aggregate_time_bars(timestamps, prices, quantities, is_buy,
                                 interval_seconds=60.0)
```

| Parameter | Type | Description |
|-----------|------|-------------|
| `interval_seconds` | `float` | Bar duration in seconds |

### `aggregate_tick_bars(..., tick_count)`

Aggregate trades into bars with a fixed number of trades.

```python
bars = lrvx.aggregate_tick_bars(timestamps, prices, quantities, is_buy,
                                 tick_count=100)
```

| Parameter | Type | Description |
|-----------|------|-------------|
| `tick_count` | `int` | Trades per bar. At least 1, otherwise `ValueError` |

### `aggregate_volume_bars(..., volume_threshold)`

Aggregate trades into bars when cumulative notional volume (price times quantity, in the quote currency) reaches a threshold.

```python
bars = lrvx.aggregate_volume_bars(timestamps, prices, quantities, is_buy,
                                   volume_threshold=1000.0)
```

| Parameter | Type | Description |
|-----------|------|-------------|
| `volume_threshold` | `float` | Notional volume per bar (price times quantity, in the quote currency). At least one raw volume unit (`1e-8`), otherwise `ValueError` |

To convert a target number of coins into the threshold, multiply the number of coins by the current price (for example, 10 coins at a price of 100 means `volume_threshold=1000.0`).

### `aggregate_range_bars(..., range_size)`

Aggregate trades into bars when price range exceeds a threshold.

```python
bars = lrvx.aggregate_range_bars(timestamps, prices, quantities, is_buy,
                                  range_size=10.0)
```

| Parameter | Type | Description |
|-----------|------|-------------|
| `range_size` | `float` | Maximum price range per bar. At least one raw price unit (`1e-8`), otherwise `ValueError` |

### `aggregate_renko_bars(..., brick_size)`

Aggregate trades into Renko bars with a fixed brick size. Unlike the other aggregators here,
Renko can return more bars than there were input trades: a trade that gaps past more than one
brick width closes the brick that was forming and synthesizes the bricks in between, walking
the price from there to the trade in clean brick-size steps (see [bar types](../../explanation/bar-types.md#renko-bars)).

```python
bars = lrvx.aggregate_renko_bars(timestamps, prices, quantities, is_buy,
                                  brick_size=50.0)
```

| Parameter | Type | Description |
|-----------|------|-------------|
| `brick_size` | `float` | Renko brick size. At least one raw price unit (`1e-8`), otherwise `ValueError` |

### `aggregate_heikin_ashi_bars(..., interval_seconds)`

Aggregate trades into Heikin-Ashi bars (smoothed candlesticks).

```python
bars = lrvx.aggregate_heikin_ashi_bars(timestamps, prices, quantities, is_buy,
                                        interval_seconds=60.0)
```

| Parameter | Type | Description |
|-----------|------|-------------|
| `interval_seconds` | `float` | Bar duration in seconds |

---

## Example

```python
import numpy as np
import lrvx

# Load trade data
reader = lrvx.DataReader("./data")
trades = reader.read_trades()

ts = trades['exchange_ts_ns']
px = trades['price_raw'] / 1e8
qty = trades['qty_raw'] / 1e8
is_buy = (trades['side'] == 0).astype(np.uint8)   # PyTrade.side: 0 = buy

# Create 1-minute time bars
bars = lrvx.aggregate_time_bars(ts, px, qty, is_buy, interval_seconds=60.0)
print(f"Generated {len(bars)} time bars")

# Create 500-tick bars
tick_bars = lrvx.aggregate_tick_bars(ts, px, qty, is_buy, tick_count=500)
print(f"Generated {len(tick_bars)} tick bars")

# Access bar data
opens = bars['open_raw'] / 1e8
highs = bars['high_raw'] / 1e8
lows = bars['low_raw'] / 1e8
closes = bars['close_raw'] / 1e8
```
