# Price options and back out implied volatility

`lrvx` ships a generalized Black-Scholes-Merton pricer and an implied-volatility
solver as plain module functions. They cover European options on any underlying by
varying one parameter, the cost-of-carry `b`:

| Case | `carry` (b) |
|------|-------------|
| Crypto (Deribit), priced off the forward | `0.0` (also `rate=0.0`) |
| Option on a future (Black-76) | `0.0` |
| Non-dividend stock | `r` |
| Continuous dividend yield `q` | `r - q` |
| FX (Garman-Kohlhagen) | `r - rf` |

Crypto options are the common case, so `rate` and `carry` both default to `0.0`.

## Price a call and a put

```python
import lrvx

# BTC 30-day ATM call, 60% vol, priced off the forward (rate=carry=0).
call = lrvx.bs_price(lrvx.OptionType.CALL, spot=70000, strike=70000, t=30/365, vol=0.60)
put = lrvx.bs_price(lrvx.OptionType.PUT, spot=70000, strike=70000, t=30/365, vol=0.60)
```

`t` is time to expiry in years. At expiry (`t=0`) or zero vol the function returns the
discounted intrinsic value instead of failing, so a settled contract is safe to price.

## Equity option with a discount rate

Pass `rate` and `carry` for a dated equity option. Here a one-year call on a
non-dividend stock at a 5% rate (so `carry = rate`):

```python
call = lrvx.bs_price(lrvx.OptionType.CALL, spot=100, strike=100, t=1.0, vol=0.20,
                     rate=0.05, carry=0.05)
# 10.4506
```

`cost_of_carry` assembles `b` from the financing pieces an asset actually has, so
the same pricer covers crypto and equities. Crypto passes everything zero; an
equity nets the dividend yield and stock borrow:

```python
b = lrvx.cost_of_carry(rate=0.05, dividend_yield=0.02, borrow_rate=0.01)  # 0.02
call = lrvx.bs_price(lrvx.OptionType.CALL, spot=100, strike=100, t=1.0, vol=0.20,
                     rate=0.05, carry=b)
```

Single-name equities pay lumpy cash dividends, not a smooth yield.
`bs_price_discrete_dividends` uses the escrowed-dividend model: it subtracts the
present value of the dividends paid before expiry from the spot. A dividend lowers
a call and lifts a put.

```python
# A $3 dividend paid in six months, one-year option.
call = lrvx.bs_price_discrete_dividends(lrvx.OptionType.CALL, spot=100, strike=100,
                                        t=1.0, vol=0.25, rate=0.05,
                                        dividends=[(0.5, 3.0)])
```

## Back out implied volatility

`implied_vol` inverts a quoted price to the vol that reproduces it. It uses
Newton-Raphson with a bracketed bisection fallback, so it still lands when vega
collapses on deep in- or out-of-the-money strikes.

```python
quote = lrvx.bs_price(lrvx.OptionType.CALL, spot=100, strike=100,
                      t=1.0, vol=0.20, rate=0.05, carry=0.05)
result = lrvx.implied_vol(lrvx.OptionType.CALL, price=quote, spot=100, strike=100,
                          t=1.0, rate=0.05, carry=0.05)
result["vol"]        # 0.20
result["converged"]  # True
result["iterations"] # iterations used
```

`converged` is `False` and `vol` is `NaN` for two reasons:

- The quoted price breaks the no-arbitrage bounds: it is below the discounted intrinsic
  value of the forward, or not below the discounted asset value (call) or strike (put).
- The price does not depend on the volatility. Deep in the money, a call with spot 200 and
  strike 100 costs 100 at any volatility up to about 28%, so no single one is implied.

Check `converged` before using the result. The volatility has no upper limit: shortly
before expiry a real quote can need more than 1000%.

## American options (early exercise)

Black-Scholes prices European options, which can only be exercised at expiry.
US equity options are American: the holder can exercise early, and that right is
worth something. `lrvx` prices it two ways.

`binomial_price` is a Cox-Ross-Rubinstein lattice. With `american=True` it checks
early exercise at every node; with `american=False` it is a European tree that
converges to `bs_price` as `steps` grows.

```python
# One-year American put, 8% rate, no carry -> a real early-exercise premium.
amer = lrvx.binomial_price(lrvx.OptionType.PUT, spot=100, strike=100, t=1.0, vol=0.30,
                           rate=0.08, steps=500, american=True)
euro = lrvx.bs_price(lrvx.OptionType.PUT, spot=100, strike=100, t=1.0, vol=0.30, rate=0.08)
amer > euro  # True: the right to exercise early is worth more
```

`baw_price` is the Barone-Adesi-Whaley closed-form approximation. It is far cheaper
than a fine tree, so it is the engine to reach for when computing greeks by finite
differences. It returns the European price for calls with `carry >= rate` and
`carry >= 0`, and for puts with `rate <= 0` and `carry <= 0`. Calls with
`carry == rate < 0` still use the usual single-boundary formula.

Calls with `rate < carry < 0` and puts with `rate < 0 < carry` can have two
exercise boundaries. In that case early exercise is optimal only between the
boundaries. Here `baw_price` returns only a lower bound, the larger of
the European price and the value of exercising now. The simulator skips
automatic early exercise in these cases. Use `binomial_price` to model
both boundaries.

```python
amer = lrvx.baw_price(lrvx.OptionType.PUT, spot=100, strike=100, t=1.0, vol=0.30, rate=0.08)
```

Both prices are never below the value of exercising now, and `baw_price` is never below
`bs_price`, also at `vol=0`. When the volatility is too small against `carry` for the usual
tree, `binomial_price` builds the tree along the forward price.

A finer tree is more accurate but slower; BAW trades a small approximation error for
speed. Pick the lattice when you need a reference value, BAW when you need many prices.

## Volatility surface (SVI)

Marking every option at one flat vol is a toy. A real backtest marks each step to
the volatility surface as it was on that date. `lrvx` fits a raw-SVI surface and
serves point-in-time, no-lookahead vols.

Calibrate one expiry's smile from observed log-moneyness and total variance
(`iv**2 * t`):

```python
params = lrvx.calibrate_svi(log_moneyness=[-0.4, -0.2, 0.0, 0.2, 0.4],
                            total_variance=[0.055, 0.050, 0.048, 0.051, 0.058])
params["rho"]  # skew of the fitted slice
```

`calibrate_svi` raises `ValueError` when the two lists have different lengths, when
there are fewer than five points, and when a value is NaN or infinite or a variance
is negative. The message has the two lengths or the index of the bad value.

Read the smile where you have quotes. When all of them lie on one side of its lowest
point, puts only for example, small errors in the quotes hardly change the fit at the
strikes and can change it a lot past the last one. In C++,
`isButterflyFree(params, kLo, kHi)` rejects most of the fits that go far off, when
`kLo` and `kHi` are the ends of the range you read.

The wings of the fit are never steeper than 2, `b * (1 + abs(rho)) <= 2`: total variance
that grows faster than twice the log-moneyness allows arbitrage. Quotes that are steeper
than that among themselves get the closest smile within the limit, so it can miss them.

Stack slices into a surface and read an implied vol at any strike and expiry. The
surface interpolates in total-variance space and can check itself for calendar
arbitrage:

```python
surf = lrvx.VolSurface()
surf.add_slice(t=0.25, **params)
surf.add_slice(t=1.00, a=0.06, b=0.10, rho=-0.2, m=0.0, sigma=0.2)
surf.implied_vol(log_moneyness=0.0, t=0.5)  # vol to mark a 6-month ATM option
surf.is_calendar_free()                     # True when variance rises with time
```

`add_slice` raises `ValueError` for parameters that are not a smile: `t` or `sigma` not
above zero, `b` below zero, `rho` outside (-1, 1), or a total variance that goes below
zero at some strike.

For a historical backtest, build the surface from timestamped quotes. Pass the as-of
time and the length of one snapshot of the option chain:

```python
# quotes: list of (ts_ns, t, log_moneyness, iv), t in years of 365 days from ts_ns
surf = lrvx.build_surface_as_of(quotes, asof_ns=cutoff, window_ns=60 * 10**9)
```

The surface comes from the last snapshot you could have seen at `cutoff`. Quotes stamped
later are not used, and neither are quotes stamped more than `window_ns` before the
newest one left: averaged in, they would drag the surface back to an older market. Set
`window_ns` to the time one pass over the chain takes, or to 0 when all the quotes of a
snapshot carry the same timestamp. Within the window, a quote replaces the earlier ones
at the same log-moneyness.

Times to expiry in the surface count from `cutoff`, so ask for
`(expiry_ns - cutoff) / (365 * 86400 * 10**9)`. An expiry that has passed by then is left
out, and so is one with fewer than five strikes, too thin to identify the five SVI
parameters. `surf.slice_count()` says how many are left. A quote whose `iv` or `t` is not
above zero is skipped, and a NaN, infinite or overflowing value raises `ValueError`.

## Volatility cone (realized vs implied)

A vol cone is the backdrop a trader reads implied against: for each horizon it slides
a window across the price history, annualizes the realized vol in each window, and
reports the distribution. Plot today's implied on it to see whether options are rich
or cheap versus how the underlying has actually moved.

```python
# periods_per_year is 365 for 24/7 crypto, 252 for equities.
cone = lrvx.vol_cone(prices, horizons=[10, 30, 60, 90], periods_per_year=365)
cone[0]["p50"]  # median realized vol at the 10-period horizon
```

Each cone entry's `samples` field is the observation *count*, not the observations
themselves. `implied_percentile_in_cone` wants the flat list of realized-vol
samples, so rebuild it with `realized_vol` over the same rolling window the cone
uses — log returns, window of `horizon` returns, one annualized vol per window:

```python
import math

rets = [math.log(prices[i] / prices[i - 1]) for i in range(1, len(prices))]
horizon = 30
samples = [lrvx.realized_vol(rets[i - horizon:i], 365)
           for i in range(horizon, len(rets) + 1)]

# implied_percentile_in_cone(realized_samples, implied_vol) -> 0..1
rich = lrvx.implied_percentile_in_cone(samples, implied_vol=0.65)
```

`len(samples)` matches `cone[1]["samples"]` and `min` / `max` match the cone's
`min` / `max` for that horizon.

## Vega and forward price

```python
lrvx.bs_vega(spot=100, strike=100, t=1.0, vol=0.20, rate=0.05, carry=0.05)
lrvx.forward_price(spot=100, t=1.0, carry=0.05)
```

`bs_vega` is the sensitivity of price to a 1.0 (100 vol-point) change in volatility and
is identical for calls and puts. The full greek set (delta, gamma, theta, rho, plus the
second-order vanna, volga, charm) is covered in a separate guide.
