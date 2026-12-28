# Profiles & statistics

---

## VolumeProfile

```javascript
const vp = new lrvx.VolumeProfile(tickSize);
vp.addTrade(price, qty, isBuy);
```

| Method | Returns | Description |
|--------|---------|-------------|
| `addTrade(price, qty, isBuy)` | `void` | Feed a trade |
| `poc()` | `number` | Point of control (highest volume price) |
| `valueAreaHigh()` | `number` | Value area high |
| `valueAreaLow()` | `number` | Value area low |
| `totalVolume()` | `number` | Total volume |
| `clear()` | `void` | Reset |

---

## MarketProfile

```javascript
const mp = new lrvx.MarketProfile(tickSize, periodMinutes, sessionStartNs);
mp.addTrade(timestampNs, price, qty, isBuy);
```

| Method | Returns | Description |
|--------|---------|-------------|
| `addTrade(tsNs, price, qty, isBuy)` | `void` | Feed a trade |
| `poc()` | `number` | Point of control |
| `valueAreaHigh()` | `number` | Value area high |
| `valueAreaLow()` | `number` | Value area low |
| `initialBalanceHigh()` | `number` | Initial balance high |
| `initialBalanceLow()` | `number` | Initial balance low |
| `isPoorHigh()` | `boolean` | Poor high |
| `isPoorLow()` | `boolean` | Poor low |
| `clear()` | `void` | Reset |

---

## FootprintBar

Buy/sell delta per price level.

```javascript
const fp = new lrvx.FootprintBar(tickSize);
fp.addTrade(price, qty, isBuy);
```

| Method / Property | Returns | Description |
|-------------------|---------|-------------|
| `addTrade(price, qty, isBuy)` | `void` | Feed a trade |
| `totalDelta()` | `number` | Net buy minus sell volume |
| `totalVolume()` | `number` | Total volume |
| `numLevels` | `number` | Number of price levels (property) |
| `clear()` | `void` | Reset |

---

## Statistics

Inputs are `Float64Array`, except the signal arrays of `barReturns` / `tradePnl`, which are `Int8Array`.

| Function | Returns | Description |
|----------|---------|-------------|
| `correlation(x, y)` | `number` | Pearson correlation |
| `profitFactor(pnl)` | `number` | Gross profit / gross loss; returns NaN if input contains NaN |
| `winRate(pnl)` | `number` | Fraction of positive values; returns NaN if input contains NaN |
| `bootstrapCI(data, confidence?, samples?)` | `{ lower, median, upper }` | Bootstrap confidence interval; all bounds are NaN for empty data, NaN input, or zero samples |
| `permutationTest(group1, group2, samples?)` | `number` | Two-sample permutation p-value; returns NaN for empty groups, NaN input, or zero samples (default: 10000) |
| `barReturns(longSignals: Int8Array, shortSignals: Int8Array, logReturns)` | `Float64Array` | Per-bar returns given signal arrays |
| `tradePnl(longSignals: Int8Array, shortSignals: Int8Array, logReturns)` | `Float64Array` | PnL per closed trade |
