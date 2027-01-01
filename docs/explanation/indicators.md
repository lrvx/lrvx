# Indicators

lrvx has 26 streaming indicator classes plus several batch-only functions, split across moving averages, oscillators, trend, volatility, volume, and statistics. Python and C++ share one implementation of each.

Most of them work in two modes: batch (pass an array, get an array back) and streaming (call `.update()` each tick, check `.ready` before reading `.value`). Several are batch-only — a free function but no indicator class or streaming mode: **ADX**, **OBV**, **VWAP**, **CVD**, plus the statistical **ADF** stationarity test and **Hurst/DFA** (`hurst_dfa`, `rolling_hurst`). The 26 streaming classes are the ones in `include/lrvx/indicator/registry.def`; `lrvx.list_indicators()` returns exactly that list at runtime.

This page covers what each one actually measures and when you'd want it.

---

## Moving averages

### SMA

Arithmetic mean over a sliding window. Every bar gets equal weight.

```
SMA(n) = (x₁ + x₂ + ... + xₙ) / n
```

Responds slowly to recent price movement, which makes it less useful for short-term signals but reasonable as a long-term trend reference. If you need a baseline to compare against, this is the simplest one.

### EMA

Weighted average where recent bars count more. Smoothing factor: `α = 2/(period+1)`.

```
EMA = α × price + (1 − α) × EMA_prev
```

Responds faster than SMA. MACD, ATR smoothing, and most other indicators build on it. The default choice when you need a moving average and have no strong reason to pick something else.

### RMA

Same structure as EMA but `α = 1/period` — slower. RSI and ATR use it internally (it's Wilder's smoothing).

You probably won't use RMA directly unless you're reimplementing RSI/ATR from scratch or need exact TradingView parity.

### DEMA

```
DEMA = 2 × EMA − EMA(EMA)
```

Less lag than EMA. Warmup takes `2 × period` bars. Worth trying when EMA crossover signals are consistently arriving a bar or two late.

### TEMA

```
TEMA = 3 × EMA − 3 × EMA(EMA) + EMA(EMA(EMA))
```

More lag reduction than DEMA. Warmup is `3 × period`. Very reactive — expect more false signals in choppy markets.

### WMA

Weighted mean over a sliding window. The newest bar has the weight `n`, the one before it `n − 1`, the oldest 1.

```
WMA(n) = (1 × x₁ + 2 × x₂ + ... + n × xₙ) / (n × (n + 1) / 2)
```

Follows the price more closely than SMA, and unlike EMA it forgets a bar completely once the bar leaves the window. A NaN or an infinite value gives NaN while it is in the window and leaves no trace after that. The first value comes after `period` bars.

### HMA

Hull Moving Average: a fast WMA, corrected by a slow one and smoothed again. `n/2` and `√n` are rounded down.

```
HMA(n) = WMA(2 × WMA(x, n/2) − WMA(x, n), √n)
```

Much less lag than a WMA of the same period, and smooth. The price for that is overshoot: after a sharp turn HMA can go past the price itself. The first value comes after `period + √period − 1` bars, and a NaN in the input takes as many bars to pass. The smallest period is 2.

### KAMA

Kaufman Adaptive Moving Average. Adjusts the smoothing factor based on an "efficiency ratio": how much price moved versus how much it oscillated. Goes fast in trending markets, slow in sideways ones.

Useful if you want one MA that self-adjusts across regimes rather than manually switching between a fast and a slow EMA.

A NaN keeps the output NaN while it remains inside the `period + 1` input window, like SMA. Before seeding, that restarts the warm-up until a full clean window arrives; after seeding, KAMA continues from its last valid value once the NaN slides out.

### Slope

Two-point rate of change over a rolling window, not a linear regression: the difference between the current value and the value `length` bars back, divided by the window length.

```
slope = (x[i] − x[i − length]) / length
```

This is cheaper than an OLS fit and reacts only to the window's two endpoints, ignoring the points between them. On a clean straight line the two formulas agree, so the difference is easy to miss in a simple example; on a noisy series they can diverge by 50% or more, since the two-point version does not average away the noise the way a regression slope does.

Positive = upward trend. Magnitude is the steepness. Good for momentum filtering.

---

## Oscillators

### RSI

Ratio of average gains to average losses over `period` bars, scaled to 0–100.

```
RSI = 100 − 100 / (1 + RS)
RS  = avg_gain / avg_loss   (Wilder's RMA)
```

The classic levels (70 = overbought, 30 = oversold) work well in ranging markets. In a strong trend, RSI can stay above 70 for a long time; whether that helps or hurts depends on your strategy. Period 14 is standard; shorter periods make it noisier.

A window with zero gain and zero loss (the instrument hasn't moved at all) reports the neutral 50, not 100: on a flat market, "maximally overbought" would be a misleading signal. A genuine uptrend (all gains) still reports 100, and a decline followed by a flat plateau still reports 0.

The first value comes after `period + 1` values in a row. A NaN before that restarts the warm-up, so the RSI of another indicator starts where that indicator does. After the warm-up a NaN repeats the last value.

### MACD

Difference between a fast EMA and a slow EMA, with a signal line on top.

```
MACD line   = EMA(fast) − EMA(slow)    [default: 12, 26]
signal line = EMA(MACD line, 9)
histogram   = MACD line − signal line
```

Crossing zero signals a momentum shift. The histogram slope shows whether momentum is accelerating or fading. Watching the histogram flatten before the line crossover is a common entry filter.

A NaN before the signal line has seeded resets the fast, slow and signal lines so MACD warms up again as a whole. After warm-up, a NaN leaves internal state unchanged and repeats the last line, signal and histogram values.

### Stochastic

Where is the close relative to the recent high-low range?

```
%K = 100 × (close − lowest_low) / (highest_high − lowest_low)
%D = SMA(%K, d_period)
```

Ranges 0–100. Common levels: 80 overbought, 20 oversold. The %D line smooths %K. Main signals are the %K/%D crossover and divergence between price and the indicator.

### Aroon

How long ago were the highest high and the lowest low? The window is the current bar and the `period` bars before it.

```
up         = 100 × (period − bars since the highest high) / period
down       = 100 × (period − bars since the lowest low) / period
oscillator = up − down
```

`up` and `down` range 0–100: 100 when the current bar holds the extreme, 0 when the oldest bar of the window does. Of two equal highs or lows the later one counts. An `up` near 100 with a `down` near 0 points to an uptrend, and the reverse to a downtrend. All three lines are NaN for the first `period` bars and while a NaN is in the window of the highs or of the lows. The smallest period is 1.

### CCI

Distance of the typical price from its SMA, divided by mean absolute deviation.

```
TP  = (high + low + close) / 3
CCI = (TP − SMA(TP)) / (0.015 × mean_deviation)
```

Scaled so roughly 70% of values fall between −100 and +100. Values outside that band signal unusual strength or weakness. Often used as a momentum filter rather than a primary entry signal.

### ROC

Rate of change: how far the value is from the one `period` steps ago, in percent.

```
ROC = 100 × (x[now] − x[now − period]) / x[now − period]
```

Positive when the value has risen over the period, negative when it has fallen; it is a simple momentum measure. It needs `period + 1` values, so the first `period` results are NaN. It looks at the two values only: NaN when one of them is NaN or infinite, or when the old one is 0. The smallest period is 1.

### CMO

Chande momentum oscillator: how much of the movement of the last `period` changes went up, and how much went down.

```
up   = sum of the changes above 0
down = sum of the changes below 0, without the minus sign
CMO  = 100 × (up − down) / (up + down)
```

Ranges −100 to +100: +100 when every change was up, −100 when every change was down, and 0 when up and down are equal or nothing changed. Levels of +50 and −50 are commonly read as overbought and oversold. The sums are plain ones. Some libraries smooth them the way RSI does, and their numbers are different.

It needs `period + 1` values, so the first `period` results are NaN. It is also NaN while a NaN or an infinite value is among those values, and carries on as if it had never been there once it has left. The smallest period is 1.

### Bollinger Bands

SMA with bands at ±N standard deviations.

```
middle = SMA(price, period)
upper  = middle + multiplier × std(price, period)
lower  = middle − multiplier × std(price, period)
```

Bands widen in volatile markets and contract when price quiets down. The squeeze — when bands get unusually narrow — often comes before a directional move. Price touching a band is context, not a signal by itself.

---

## Trend

### ADX

*Batch-only — `adx(high, low, close, period)`. No streaming class.*

Measures trend strength, not direction. Comes with two directional indicators.

```
+DI  = Wilder(upward movement, period)
−DI  = Wilder(downward movement, period)
ADX  = Wilder(|+DI − −DI| / (+DI + −DI), period)
```

ADX above 25 typically means there's a trend worth following. Below 20 is choppy. +DI and −DI tell you direction; ADX tells you whether to care.

Any bar with NaN in `high`, `low` or `close` is treated as missing, and the bar after it has no previous bar so its movement and true range are also unknown. During the DI warm-up a missing bar restarts DI and ADX warm-up from the next valid bar. Once DI has seeded, missing bars (and the bar after) leave smoothed DM/TR and DI unchanged and repeat the last `+DI`/`−DI`; during ADX warm-up that restarts the ADX seed count, and after ADX has seeded it leaves ADX unchanged and repeats the last ADX instead of writing `0`. A genuinely flat market (`sTr == 0`, no NaN) still writes `0`.

### Ichimoku

Four lines that show the trend. Each is the middle between the highest high and the lowest low of some number of bars, the current one included, or the mean of two such lines.

```
middle(n) = (highest high of n bars + lowest low of n bars) / 2

tenkan = middle(tenkan_period)          [default: 9]
kijun  = middle(kijun_period)           [default: 26]
span_a = (tenkan + kijun) / 2
span_b = middle(senkou_b_period)        [default: 52]
```

`span_a` and `span_b` are the edges of the cloud. A price above the cloud is commonly read as an uptrend, a price below it as a downtrend, and `tenkan` crossing `kijun` as a change of momentum.

**The shift of the cloud.** Charts draw `span_a` and `span_b` 26 bars to the right and the close 26 bars to the left (the Chikou line). That is only drawing. Here every number is on the bar where it is known:

- The cloud that a chart shows at bar `i` is `span_a[i - 26]` and `span_b[i - 26]`.
- There is no Chikou output. At bar `i` it is the close of bar `i + 26`, so a backtest that reads it looks into the future. To get the same signal without that, compare the close with the close 26 bars ago.

All four lines start on the same bar, the one where the longest of the three windows is full, and all four are NaN while a NaN is in that window. The periods can have any order, and the smallest is 1.

### CHOP

*Streaming class `CHOP(period)` with `update(high, low, close)`, and batch `chop(high, low, close, period)`.*

How much price moved as a fraction of the maximum possible range over the period.

```
CHOP = 100 × log₁₀(Σ ATR / (highest_high − lowest_low)) / log₁₀(period)
```

High CHOP (near 100) means directionless. Low (near 0) means trending. More useful for switching between strategy modes than as a signal itself.

---

## Volatility

### ATR

Average range per bar, accounting for gaps.

```
true_range = max(high − low, |high − prev_close|, |low − prev_close|)
ATR        = RMA(true_range, period)
```

Not directional. Standard use: position sizing (stop = N × ATR from entry) and filtering signals by volatility regime.

A NaN true range (from a NaN `high`, `low` or previous `close`) restarts the warm-up until `period` consecutive valid true ranges arrive. After warm-up it leaves state unchanged and repeats the last value. On a missing bar with NaN `close`, the bar immediately after it also has a NaN previous close and therefore a NaN true range.

### Donchian channel

The highest high and the lowest low of the last `period` bars, the current one included.

```
upper  = highest high of the last period bars
lower  = lowest low of the same bars
middle = (upper + lower) / 2
```

The classic use is a breakout. The current bar is part of the channel, so a close is never above `upper`: compare it with `upper` of the bar before. All three lines are NaN for the first `period − 1` bars and while a NaN is in the window of the highs or of the lows. Default period 20, smallest 1.

### Keltner channel

An EMA of the close with bands at a multiple of the ATR.

```
middle = EMA(close, period)                      [default: 20]
upper  = middle + multiplier × ATR(atr_period)   [default: 2, 10]
lower  = middle − multiplier × ATR(atr_period)
```

Like Bollinger Bands, but the width follows the average range of the bars and not the standard deviation of the close, so it moves more smoothly. All three lines start on the same bar, where both the EMA and the ATR have a value. A NaN does what it does in the EMA and the ATR: during the warm-up it starts that part again, and after that the part repeats its last value.

### Parkinson volatility

Uses high-low ranges instead of close-to-close returns.

```
σ = sqrt(mean(ln(H/L)²) / (4 × ln(2)))
```

More efficient than close-to-close when you have intraday OHLC data. Underestimates if the market gaps frequently, since gaps don't show in the H-L range.

### Rogers-Satchell volatility

OHLC volatility estimator designed to handle drift (trending markets) without bias.

```
σ² = mean(ln(H/C) × ln(H/O) + ln(L/C) × ln(L/O))
```

Better than Parkinson for trending assets. Both can be annualized by multiplying by `sqrt(periods_per_year)`.

The result is NaN while a bar with a NaN, or with a price that is not above 0, is in the window.

---

## Volume

### OBV

*Batch-only — `obv(close, volume)`. No streaming class.*

Running total: add volume on up bars, subtract on down bars.

```
OBV = OBV_prev + (close > prev_close ? +volume : −volume)
```

The absolute value is meaningless — you're looking at the trend of OBV and divergences from price. Price makes a new high but OBV doesn't: the rally may not have conviction.

A bar with a NaN close or a NaN volume adds nothing, and the total goes on from there.

### VWAP

*Batch-only — `vwap(close, volume, window)`. No streaming class.*

Average price weighted by volume, over a rolling window.

```
VWAP = Σ(price × volume) / Σ(volume)
```

Price above VWAP = buyers have been in control over that window. Used as a fair-value reference and order execution benchmark. Institutions care about VWAP when filling large orders.

### CVD

*Batch-only — `cvd(open, high, low, close, volume)`. No streaming class.*

Running total of buying minus selling volume, inferred from OHLCV.

```
CVD = CVD_prev + buy_volume − sell_volume
```

Similar to OBV but directional. Divergence between CVD and price is one of the more reliable short-term signals when it appears.

A bar with a NaN adds nothing, and the total goes on from there.

---

## Statistical

### Rolling z-score

How many standard deviations is the current value from the rolling mean?

```
z = (x − mean(x, period)) / std(x, period)
```

Standard use is mean-reversion signals: z > 2 or < −2 marks statistically unusual levels. Returns NaN when std = 0.

### Skewness

Fisher-Pearson skewness of a rolling window — measures distribution asymmetry.

```
skew = (n / ((n−1)(n−2))) × Σ((x − mean) / std)³
```

Positive = right tail (large gains skew the distribution). Negative = left tail. Common in volatility forecasting and regime detection. Requires period ≥ 3; NaN if std = 0.

### Kurtosis

Tail heaviness relative to a normal distribution (Fisher excess kurtosis, so a normal distribution = 0).

High kurtosis means fat tails: more outliers than a normal distribution would predict. Used in risk models to understand tail exposure. Requires period ≥ 4; NaN if std = 0.

### Shannon entropy

How random is the recent price distribution? Normalized to [0, 1] using histogram binning.

```
H = −Σ p(x) × ln(p(x)) / ln(bins)
```

1 = uniform distribution (maximum uncertainty). 0 = all values identical. Entropy tends to drop before trends develop and rise in choppy, uncertain markets. That makes it usable as a regime filter.

### Autocorrelation

Rolling Pearson correlation of a series with itself at a fixed lag.

```
AC(window, lag) = corr(x[t], x[t − lag])   over the trailing `window`
```

Constructed as `AutoCorrelation(window, lag)`. Positive values mean the series continues in the same direction at that lag (momentum); negative values mean it reverses (mean reversion). Useful for picking a holding horizon or deciding whether a series is worth a momentum model at all. Returns NaN when the window is constant.

### Correlation

Rolling Pearson correlation between two series.

```
r = Σ(x − x̄)(y − ȳ) / sqrt(Σ(x − x̄)² × Σ(y − ȳ)²)
```

Range [−1, 1]. Used for pairs construction, cross-asset filters, or detecting when a relationship is breaking down. Returns NaN when either series is constant within the window.

For the cross-symbol case (`Correlation(BTC, ETH)` from a live strategy or paired bar arrays), the engine does **not** auto-align timestamps — the caller must synchronise the streams first. See [the cross-symbol how-to](../how-to/cross-symbol-indicators.md) for the alignment recipe.
