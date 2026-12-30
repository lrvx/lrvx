# Read queue position from a strategy

Limit orders resting on a simulated book carry a queue position that
shifts as trades consume volume in front of them and as the level
shrinks under cancels. This page shows how to observe that movement
from a strategy.

## What's exposed

For every fill or order-update event delivered to a strategy, the
event payload carries two extra fields:

- `queue_ahead` (`queueAhead` in C++) — volume ahead of the order at its price level at the time of the
  event
- `queue_total` (`queueTotal`) — quantity the other participants have at
  the order's price level

A new event status, `QUEUE_POSITION_UPDATED`, fires when only the
queue position changed (no fill, no cancel, no replace). It dispatches
to an `on_queue_position_change` callback
(`onSymbolQueuePositionChange` in C++) so strategies can react without subscribing to every order update.

## Configure the emission threshold

A naive backtest would emit a queue-position event on every book
tick, which is too chatty for high-frequency books. The simulator
suppresses changes smaller than a configurable fraction of the
order's volume-at-arrival.

=== "Python"

    ```python
    import lrvx

    # For an executor that you drive yourself:
    ex = lrvx.SimulatedExecutor()
    ex.set_queue_model("tob")
    ex.set_queue_position_min_change_fraction(0.05)   # 5%
    ```

=== "C++"

    ```cpp
    lrvx::BacktestConfig cfg;
    cfg.queueModel = lrvx::QueueModel::TOB;
    cfg.queuePositionMinChangeFraction = 0.05;
    ```

Set the fraction to `0.0` to fire on every change of the volume ahead
(lossless, very chatty) or to `1.0` to suppress queue-position events entirely.

## Observe queue position from a strategy

In Python a strategy gets its queue model from a venue stack.
`BacktestRunner` does not take a `SimulatedExecutor`, and its built-in
executor has no queue. The stack's executor has the `"full"` model, 8
levels deep, and its threshold cannot be changed.

```python
import lrvx

class QueueWatcher(lrvx.Strategy):
    def on_queue_position_change(self, ctx, ev):
        ratio = ev.queue_ahead / ev.queue_total if ev.queue_total > 0 else 0.0
        if ratio > 0.8:
            # too far back, cancel and reprice
            self.cancel_order(ev.order_id)

# registry: your SymbolRegistry, btc: the symbol
runner = lrvx.BacktestRunner(registry)
runner.set_venue_stack(
    lrvx.VenueStack.binance_um_futures(account_id=1, equity=100_000.0))
runner.set_strategy(QueueWatcher([btc]))
```

## Notes

- Queue position is a backtest-only signal. Live exchanges do not
  publish queue position; the fields read as `0` on live order
  events.
- Both fields are `0` and no `QUEUE_POSITION_UPDATED` is sent until the
  data says what rests at the level: when the order is deeper than the
  last book reached, or the data has no book. The book that first covers
  the price sends one.
- Fill events (`PARTIALLY_FILLED` / `FILLED`) also carry the queue
  snapshot at fill time, so `on_fill` handlers can record where in
  the queue the fill landed.
- The threshold is computed against the order's `aheadAtArrival`
  snapshot, so a single fractional setting applies uniformly to
  orders of any size.
