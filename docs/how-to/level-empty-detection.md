# Detect when a resting limit order is alone at its price level

The MarketPosition state `level_empty` reports when our resting
limit order is the only quantity left at its price. The detector
relies on the queue tracker's view of non-our quantity at the level
and works under every queue model but `none`.

## When it fires

`level_empty` fires when:

1. The queue tracker is enabled (cfg.queueModel != NONE)
2. The data has said what rests at our exact price, and the non-our
   quantity there is zero
3. Either we are at best on our side, or no level on our side exists
   in the book (we are the only quote there)

Most providers drop a level at zero quantity instead of reporting
`qty=0`. When our level is dropped and other levels are left on our
side, our price is better than all of them, and the state is
`mid_spread`, not `level_empty`. Nobody else rests at our price in
either state, so handle both. When no level is left on our side, the
state is `level_empty`. A level deeper than the snapshot reaches is not
known to be empty and keeps what was known about it.

## Configure

Just enable the queue tracker — no extra config. In Python a strategy
gets a queue model from a venue stack:

=== "Python"

    ```python
    # The stack's executor has the "full" queue model, 8 levels deep.
    stack = lrvx.VenueStack.binance_um_futures(account_id=1, equity=100_000.0)
    runner.set_venue_stack(stack)   # runner: a lrvx.BacktestRunner
    ```

=== "C++"

    ```cpp
    lrvx::BacktestConfig cfg;
    cfg.queueModel = lrvx::QueueModel::TOB;
    ```

## React from a strategy

```python
class Watcher(lrvx.Strategy):
    def on_market_position_change(self, ctx, ev):
        if ev.market_position in ("level_empty", "mid_spread"):
            # alone at our price — reprice tighter or step back
            pass
```

## Notes

- Under `queue_model=none` the detector returns `unknown` for
  level-empty queries; you need a queue model to get this signal.
- "Non-our quantity" is tracked from the book snapshots you feed
  into the executor. The simulator never publishes our own resting
  orders to its own book, so the level's `totalQty` represents
  other resting participants only.
- The state is exclusive with `best`: if we are at best and no
  others share our level, we are `level_empty`, not `best`. Both
  imply "best", but `level_empty` is the tighter classification.
