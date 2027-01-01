# Estimate queue position from live trade + book events

Exchanges don't publish per-order queue position, but the value can
be approximated client-side from the order book and trade tape.
`LiveQueuePositionEstimator` ships the same arithmetic the backtest
simulator uses, fed by live events instead of synthetic ones — so
research code can read queue-ahead the same way under both
backtest and live, with the caveat that the live value is a
heuristic.

## How the estimate is built

At placement time, the estimator records the level total. As
events arrive:

- Trades at our price level deduct consumed volume from queue-ahead.
- Level shrinks that *exceed* trade-explained volume are attributed
  to cancellations, using the same proportional-shrink heuristic
  the backtest simulator uses.
- `on_order_filled(order_id, cumulative_fill, ts_ns)` drops the order
  once the fill reaches the quantity it was placed with. An order that
  the estimate itself sees filled by the trades is dropped as well.

`queue_ahead_est = max(0, level_qty_at_arrival - consumed_by_trades
                          - proportional_shrink_share)`

This is a heuristic, not a measurement. The exact ordering of
cancellations vs new joins is hidden, so estimates can drift.

## Confidence

Each snapshot ships a `confidence` value in `[0, 1]`. It starts at
1.0 at placement and decays:

- Time decay: `confidence *= exp(-elapsed * ln(2) / halfLife)`.
  Default half-life is 60 seconds; tune via
  `set_confidence_half_life_ns`.
- Each proportional-shrink attribution multiplies confidence by
  `shrink_attribution_factor` (default 0.85). Trade-attributed
  deductions don't drop confidence — we know what happened.

Use confidence to size queue-position-conditioned bets: a 0.95
confidence is a strong signal; below 0.3 the estimate is roughly
"the queue churned a lot since you joined, no idea where you sit".

## Apply from a strategy

=== "Python"

    ```python
    --8<-- "examples/python_live_queue_position.py"
    ```

=== "C++"

    ```cpp
    #include "lrvx/execution/live_queue_position_estimator.h"
    lrvx::LiveQueuePositionEstimator est;
    est.onOrderPlaced(symbol, lrvx::Side::BUY, lrvx::Price::fromDouble(50000.0),
                      /*orderId=*/42, lrvx::Quantity::fromDouble(0.5),
                      lrvx::Quantity::fromDouble(2.0), /*tsNs=*/0);
    est.onTrade(symbol, lrvx::Price::fromDouble(50000.0),
                lrvx::Quantity::fromDouble(1.0), 1'000'000'000LL);
    auto snap = est.snapshot(/*orderId=*/42);  // std::optional<LiveQueueSnapshot>
    ```

## Snapshot fields

`snapshot(order_id, now_ns=0)` returns `None` when the order is not
tracked (never placed, cancelled or filled), otherwise a dict with:

| Key | Meaning |
|---|---|
| `order_id` | The tracked order |
| `queue_ahead_est` | Estimated volume ahead in the queue |
| `total` | Estimated volume at the level now |
| `confidence` | Decayed confidence in `[0, 1]` |
| `last_update_ns` | Timestamp of the last event that changed this order's estimate: its placement, a trade at its price, a cancellation at its price |
| `hidden_volume_seen` | Trade volume attributed to hidden liquidity |

`tracked_order_count()` reports how many orders the estimator is
currently following.

## Hidden and iceberg liquidity

Hidden fills that a naive estimator books as visible-queue consumption
are the main source of drift. `set_hidden_order_policy(policy)`
selects how trades are attributed:

| Policy | Behaviour |
|---|---|
| `ignore` (default) | Every trade deducts visible queue. Over-attributes when hidden flow is present. |
| `trust_trade_flag` | The caller flags hidden trades; flagged volume neither deducts queue nor feeds the proportional-shrink path. For venues that publish a per-trade hidden flag. |
| `infer_if_trade_exceeds_visible` | Trade volume above what the level still shows is attributed to hidden flow, unless your own orders there account for it. For venues that do not flag hidden but where the excess is observable. |

Under `trust_trade_flag`, feed trades through
`on_trade_with_flag(symbol, price, qty, ts_ns=0, is_hidden=False)`
instead of `on_trade`. Attributed volume accumulates in the
snapshot's `hidden_volume_seen`.

Two more lifecycle hooks matter for accuracy:

- `on_order_cancelled(order_id, ts_ns=0)` — drop a cancelled order
  from tracking.
- `set_shrink_attribution_factor(factor)` — the confidence multiplier
  applied on each proportional-shrink attribution (default 0.85).

## Calibration

The shipped defaults (60s half-life, 0.85 shrink factor) are a
starting point. Calibrating requires real venue data:

- Place a small order, record `queue_ahead_est` over time, observe
  the actual fill outcome.
- For venues that DO publish queue position (some Eurex / Cboe
  feeds), compare estimator output against ground truth and tune
  the shrink factor until residuals minimize.
- Faster venues (Binance, Bybit) generally need a shorter time
  half-life — book churn is high.

Calibration is researcher-side; the engine does not ship venue
profiles for this estimator. File an issue if you have measured
values for a venue you want to share.

## Limits

- Hidden / iceberg orders are invisible to clients. Under the default
  `ignore` policy the proportional-shrink heuristic misattributes
  their fills as cancellations; the two other hidden-order policies
  above reduce but do not eliminate the error.
- Same-price joins from new orders show up as level growth, which
  the estimator treats as "behind us" — correct for queue position
  but understates how much competing volume the level now holds.
- Multi-tick orders (orders whose level changes via a market move)
  reset their queue position; the estimator currently drops them
  rather than tracking across levels. A future enhancement is on
  file.
