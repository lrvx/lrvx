# Profiles

Order flow and volume analysis tools: footprint bars, volume profile, and market profile (TPO).

## FootprintBar

Tracks bid/ask volume (in units of the instrument) at each price level within a bar for order flow analysis.

```python
fp = lrvx.FootprintBar(tick_size=0.01)
```

| Parameter | Type | Description |
|-----------|------|-------------|
| `tick_size` | `float` | Price level granularity |

### Methods

#### `add_trade(price, quantity, is_buy)`

Add a single trade.

#### `add_trades(prices, quantities, is_buy)`

Add trades from numpy arrays (GIL released).

```python
fp.add_trades(
    prices=np.array([100.0, 100.01, 100.0]),
    quantities=np.array([5.0, 3.0, 2.0]),
    is_buy=np.array([1, 0, 1], dtype=np.uint8),
)
```

#### `total_delta() -> float`

Net delta (buy volume - sell volume), in units of the instrument.

#### `total_volume() -> float`

Total volume across all levels, in units of the instrument.

#### `num_levels() -> int`

Number of price levels with activity.

#### `levels() -> list[dict]`

All price levels with volume breakdown.

```python
for lvl in fp.levels():
    print(f"{lvl['price']}: bid={lvl['bid_volume']}, ask={lvl['ask_volume']}, "
          f"delta={lvl['delta']}, imbalance={lvl['imbalance_ratio']:.2f}")
```

| Key | Type | Description |
|-----|------|-------------|
| `price` | `float` | Price level |
| `bid_volume` | `float` | Sell volume at level (in units of the instrument) |
| `ask_volume` | `float` | Buy volume at level (in units of the instrument) |
| `delta` | `float` | Ask - bid volume (in units of the instrument) |
| `imbalance_ratio` | `float` | Volume imbalance ratio |
| `total_volume` | `float` | Total volume at level (in units of the instrument) |

#### `highest_buying_pressure() -> float`

Price with the most buy volume (in units of the instrument).

#### `highest_selling_pressure() -> float`

Price with the most sell volume (in units of the instrument).

#### `strongest_imbalance(threshold=0.7) -> float | None`

Price level with the strongest volume imbalance above threshold, or `None`.

#### `clear()`

Reset all data.

---

## VolumeProfile

Volume distribution (price times quantity, in the quote currency) across price levels. Computes POC, value area, and per-level delta.

```python
vp = lrvx.VolumeProfile(tick_size=0.01)
```

### Methods

#### `add_trade(price, quantity, is_buy)`

Add a single trade.

#### `add_trades(prices, quantities, is_buy)`

Add trades from numpy arrays (GIL released).

#### `poc() -> float`

Point of Control — price level with the highest notional volume (price times quantity, in the quote currency).

#### `value_area_high() -> float`

Upper bound of the value area (70% of notional volume, price times quantity, in the quote currency).

#### `value_area_low() -> float`

Lower bound of the value area.

#### `total_volume() -> float`

Total notional volume across all levels (price times quantity, in the quote currency).

#### `total_delta() -> float`

Net notional delta across all levels (price times quantity, in the quote currency).

#### `num_levels() -> int`

Number of active price levels.

#### `levels() -> list[dict]`

All levels with volume breakdown.

| Key | Type | Description |
|-----|------|-------------|
| `price` | `float` | Price level |
| `volume` | `float` | Total notional volume (price times quantity, in the quote currency) |
| `buy_volume` | `float` | Buy-side notional volume (price times quantity, in the quote currency) |
| `sell_volume` | `float` | Sell-side notional volume (price times quantity, in the quote currency) |
| `delta` | `float` | Buy - sell notional volume (price times quantity, in the quote currency) |

#### `volume_at(price) -> float`

Notional volume (price times quantity, in the quote currency) at a specific price level.

#### `clear()`

Reset all data.

---

## MarketProfile

Market Profile (TPO) aggregator. Tracks price activity across time periods for auction theory analysis.

```python
mp = lrvx.MarketProfile(tick_size=0.01, period_minutes=30, session_start_ns=start_ns)
```

| Parameter | Type | Description |
|-----------|------|-------------|
| `tick_size` | `float` | Price level granularity |
| `period_minutes` | `int` | TPO period duration |
| `session_start_ns` | `int64` | Session start timestamp (unix ns). Trades before it are left out. `0` starts the session with its first trade |

A session may have any number of periods. With `session_start_ns=0` periods are counted from the epoch in steps of `period_minutes`, and period 0 is the one the first trade is in.

### Methods

#### `add_trade(timestamp_ns, price, quantity, is_buy)`

Add a single trade with timestamp.

#### `add_trades(timestamps_ns, prices, quantities, is_buy)`

Add trades from numpy arrays (GIL released).

#### `poc() -> float`

Point of Control.

#### `value_area_high() -> float`

Value area high.

#### `value_area_low() -> float`

Value area low.

#### `initial_balance_high() -> float`

Initial balance high (the high of the first two periods).

#### `initial_balance_low() -> float`

Initial balance low (the low of the first two periods).

#### `single_prints() -> list[float]`

Price levels visited in only one TPO period (potential support/resistance).

#### `is_poor_high() -> bool`

`True` when the highest level was visited in only one TPO period.

#### `is_poor_low() -> bool`

`True` when the lowest level was visited in only one TPO period.

#### `num_levels() -> int`

Number of price levels.

#### `current_period() -> int`

Current TPO period index.

#### `levels() -> list[dict]`

All levels with TPO data.

| Key | Type | Description |
|-----|------|-------------|
| `price` | `float` | Price level |
| `tpo_count` | `int` | Number of TPO periods at this level |
| `is_single_print` | `bool` | Only visited in one period |

#### `clear()`

Reset all data. The session start stays, so for a session with another start create a new `MarketProfile`.
