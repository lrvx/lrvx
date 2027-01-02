# Model cancellation ack latency

Real exchanges take time to acknowledge a cancel request. The
simulator can model that delay so backtests can reproduce the
late-cancel-after-fill race: an order that gets hit by an aggressive
trade in the window between `cancelOrder()` and the venue's ack.

## What's exposed

Three settings. In C++ they are `BacktestConfig` fields, in Python they
are keyword arguments of the `BacktestRunner` constructor:

| C++ | Python | Meaning |
|---|---|---|
| `cancelAckLatencyNs` | `cancel_ack_latency_ns` | Base ack delay in nanoseconds. With the default `0` the cancel is synchronous: `CANCELED` comes in the same tick. |
| `cancelAckJitterNs` | `cancel_ack_jitter_ns` | Uniform jitter around the base. The sampled latency lands in `[base - jitter, base + jitter]` and is never negative. |
| `cancelAckSeed` | `cancel_ack_seed` | Seed of the random draw, so that a run can be repeated. Default `42`. |

A `SimulatedExecutor` that you drive yourself has these methods (C++
spells them in camelCase):

- `set_cancel_ack_latency(latency_ns, jitter_ns=0)` — base + jitter.
- `set_cancel_ack_latency_distribution(dist)` — a `LatencyDistribution`
  (`constant`, `uniform`, `lognormal`, `empirical`, plus
  `set_burst_correlation`) instead of the base/jitter pair.
- `apply_latency_profile(name)` — a named venue profile:
  `binance_um_futures`, `bybit_linear`, `okx_swap`, `deribit`,
  `idealized`, `adversarial`.

It has no setter for the seed: the draw always uses the default one.

A [latency model](backtest-with-latency.md) attached to the run delays cancels
too: its `order_delay()` is added to the sampled ack latency. With
[`strategy_time="receive"`](backtest-with-latency.md#the-strategy-behind-the-exchange)
the strategy also hears late whether the cancel was in time.

When the total is above zero, the simulator emits `PENDING_CANCEL`
immediately and defers `CANCELED` until simulation time reaches the
sampled ack deadline. In the meantime the order stays in the book
and can still fill.

If the order fills before the ack arrives, the simulator emits
`REJECTED` with `reject_reason = "late_cancel_after_fill"` on the
cancel attempt; the fill itself fires normally.

## Configure the model

=== "Python"

    ```python
    import lrvx

    registry = lrvx.SymbolRegistry()
    runner = lrvx.BacktestRunner(registry,
                                 cancel_ack_latency_ns=10_000_000,
                                 cancel_ack_jitter_ns=2_000_000,
                                 cancel_ack_seed=42)

    # Or on an executor that you drive yourself:
    ex = lrvx.SimulatedExecutor()
    ex.set_cancel_ack_latency(10_000_000, 2_000_000)   # 10 ms base, ±2 ms jitter

    # Or a distribution instead of base/jitter:
    ex.set_cancel_ack_latency_distribution(
        lrvx.LatencyDistribution.lognormal(10_000_000, 0.4))

    # Or a named venue profile (sets submit / cancel / replace together):
    ex.apply_latency_profile("binance_um_futures")
    ```

=== "C++"

    ```cpp
    lrvx::BacktestConfig cfg;
    cfg.cancelAckLatencyNs = 10'000'000;
    cfg.cancelAckJitterNs = 2'000'000;
    cfg.cancelAckSeed = 42;
    lrvx::BacktestRunner runner(cfg);
    ```

## Detect a lost-to-fill race from a strategy

```python
import lrvx

class CancelWatcher(lrvx.Strategy):
    def __init__(self, syms):
        super().__init__(syms)
        self.fills_lost = 0

    def on_order_update(self, ctx, ev):
        if (ev.status == "REJECTED" and
            ev.reject_reason == "late_cancel_after_fill"):
            self.fills_lost += 1
```

## Notes

- The clock source is the engine's simulated clock. Cancel ack
  finalization runs on the next simulator tick (book update, trade,
  or bar) after the sampled deadline has passed. If no ticks occur,
  the cancel sits in the pending queue. A trade that arrives at or after
  the deadline, or a book after it, does not fill the order: the ack comes
  first.
- Acks arrive in the order of their deadlines, cancels, submits and
  replaces alike.
- An order whose submit is not acknowledged yet can be cancelled:
  `PENDING_CANCEL` comes at once, `CANCELED` after the order's
  `ACCEPTED`.
- An order that a replacement on its way brings under a new id can be
  cancelled by that id: `PENDING_CANCEL` comes at once, `CANCELED` after
  `REPLACED`. See
  [What the replacement does](order-replace-flow.md#what-the-replacement-does).
- For `cancelAllOrders(symbol)`, every matching order is enqueued
  separately and receives an independently sampled ack delay. The
  `order_delay()` of a latency model is drawn once for all of them. Orders
  held for the open of the next bar come first, then the resting ones,
  the conditional ones, those whose submit is not acknowledged yet, and
  those an outage holds, each group in the order of submission.
- When one leg of an OCO or a bracket ends, the venue cancels the other
  one itself: at once, without an ack delay.
- Conditional orders (stops, take-profits, trailing) are cancelled
  through the same async path when the base latency is above zero.
