# Attribute hidden / iceberg flow correctly in queue estimation

The proportional-shrink heuristic in
`LiveQueuePositionEstimator` cannot distinguish three
sources of level shrinkage:

1. Visible volume printed as a trade.
2. Visible volume cancelled (proportional-shrink path).
3. Hidden / iceberg fills — venue prints them as trades at the
   price level even though the visible book never showed that
   volume.

On venues with material hidden liquidity (Bybit some products,
OKX dark pools), category 3 gets mis-attributed by the default
estimator as either trade-consumed visible volume or cancelled
visible volume. Either path drains the estimator's queue-ahead
faster than reality, so resting maker orders look closer to the
front than they actually are.

`HiddenOrderPolicy` lets the caller choose one of three handling
modes per estimator instance.

## Modes

| Mode                              | Behaviour                                                                                                                                                                       |
|-----------------------------------|---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| `ignore` (default)                | Every trade deducts visible queue — the estimator's original behaviour.                                                                                                                       |
| `trust_trade_flag`                | Caller passes `is_hidden` flag on the trade. Flagged trades do not deduct queue or feed the proportional-shrink path; instead they accumulate into `hidden_volume_seen`.            |
| `infer_if_trade_exceeds_visible`  | When the reported trade volume exceeds what the level at that price still shows and what is left of your orders there, the part above what the level shows is attributed to hidden flow; the rest deducts queue normally.    |

`hidden_volume_seen` is a cumulative diagnostic on the snapshot —
not subtracted from queue-ahead. Use it to size your confidence in
the estimator on venues with active hidden flow.

## Apply from a strategy

=== "Python"

    ```python
    --8<-- "examples/python_hidden_order_attribution.py"
    ```

=== "C++"

    ```cpp
    est.setHiddenOrderPolicy(lrvx::HiddenOrderPolicy::TrustTradeFlag);
    est.onTradeWithFlag(symbol, lrvx::Price::fromDouble(50000.0),
                        lrvx::Quantity::fromDouble(1.0), tsNs, /*isHidden=*/true);
    ```

## Venue flag availability

| Venue                  | Per-trade `is_hidden`                              |
|------------------------|----------------------------------------------------|
| Binance UM futures     | No                                                  |
| Bybit linear perps     | Partial — flag on some product lines               |
| OKX swap               | Inference path is the practical choice              |
| Deribit options        | No                                                  |

For venues without a flag, `infer_if_trade_exceeds_visible` is the
fallback. A trade is compared with what the level still shows: its last
known total less the trades reported since. A trade that goes on into your
own orders there, which the total given at placement leaves out, counts as
their fill, not as hidden flow. A total that is already used up gives nothing
to compare with, and the trade then counts as visible.

## Notes

- Hidden-attributed deductions do not penalise confidence — the
  estimator knows it was a hidden fill, not a cancellation race.
- The estimator learns level totals from `on_order_placed` and
  `on_level_update`. For inference mode to work, the caller must
  feed level-update events; without them the total is the one given at
  placement, less the trades.
- `hidden_volume_seen` is per-order: it accumulates only for orders
  resting at the price level the trade hit.
