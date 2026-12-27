# Execution algorithms (TWAP / VWAP / Iceberg / POV)

A strategy emits a target intent ("buy 1.0 BTC over the next hour" or "sell into 5 percent of market volume"). The execution algorithm turns that intent into a stream of child orders. lrvx ships four of them. They live in the C++ engine and are exposed through every binding (Python, Node, Codon, QuickJS) with the same surface: `step(now_ns)` drives the state machine and yields any newly emitted child orders, the user dispatches them through whichever executor is running, and `report_fill(qty)` (plus `observe_volume(qty)` for POV) feeds state back so the next step makes the right decision.

## When to reach for which algo

| Algo | Use when |
|---|---|
| `TWAPExecutor` | You want to spread an order evenly in time. Equal-time slicing across a fixed duration. The default for "I have an hour, slice it into 12 child orders". |
| `VWAPExecutor` | You have a volume curve (historical or live forecast) and want slice sizes proportional to expected volume. Better than TWAP when intraday volume is uneven. |
| `IcebergExecutor` | You want to hide size. Show only `visible_qty`; resubmit the next slice when the previous one fills. |
| `POVExecutor` | You want to participate at a fixed share of observed market volume. Adapts to live conditions; you feed it `observe_volume(qty)` from your trade tick. |

All four track `target_qty`, `submitted_qty`, `filled_qty`, and `remaining_qty`. None of them place duplicate orders or exceed the target. None of them know anything specific about your engine; they call `submit_order` and ask you to feed them fills (and, for POV, observed volume).

## Quick start

=== "Python"

    ```python
    import lrvx
    from lrvx.execution_algos import TWAPExecutor

    sim = lrvx.SimulatedExecutor()

    twap = TWAPExecutor(
        target_qty=10.0, side="buy", symbol=1,
        duration_ns=3_600_000_000_000,
        slice_count=12,
    )

    def on_tick(now_ns):
        twap.step(now_ns, sim)
        if twap.is_done():
            print(twap.submitted_qty, twap.filled_qty)

    def on_fill(qty):
        twap.report_fill(qty)
    ```

=== "Node.js"

    ```javascript
    const lrvx = require('@lrvx/lrvx');

    const twap = new lrvx.TWAPExecutor({
      targetQty: 10, side: 'buy', symbol: 1,
      durationNs: 3_600_000_000_000,
      sliceCount: 12,
    });

    function onTick(nowNs) {
      const children = twap.step(nowNs);
      for (const c of children) sim.submitOrder(c.orderId, 'buy', c.price, c.qty, c.type, 1);
      if (twap.isDone()) console.log(twap.submittedQty(), twap.filledQty());
    }

    function onFill(qty) { twap.reportFill(qty); }
    ```

=== "Codon"

    ```python
    from lrvx.execution_algos import TWAPExecutor, SIDE_BUY

    twap = TWAPExecutor(10.0, SIDE_BUY, 1,
                        3_600_000_000_000, 12)
    n = twap.step(now_ns)
    ```

=== "QuickJS"

    ```javascript
    var twap = new lrvx.TWAPExecutor({
        targetQty: 10, side: 'buy', symbol: 1,
        durationNs: 3600000000000, sliceCount: 12,
    });
    var children = twap.step(nowNs);
    ```

The same pattern works for the other three algos. The only differences are the constructor arguments and what each one needs to know to make its decisions.

In Node.js you submit the children yourself. A child carries `orderId`, `price`, `qty` and `type`; the side and the symbol are the ones you gave the algo. Always pass `c.type`: without it `submitOrder` sends a market order, and an iceberg slice meant to rest at its limit price takes the book instead.

## TWAP start time

`TWAPExecutor` submits equal slices, one every `duration_ns // slice_count`. The first is due at `start_time_ns` (`startTimeNs` in JavaScript).

- Left out, or 0: the schedule begins at the first `step`, whatever its `now_ns` is. That call submits one slice.
- Any other value is a reading of the clock you pass to `step`. No slice goes out before it. A `step` that comes late submits every slice due by then at once, and so does the first `step` when the start time has already passed.

```python
twap = TWAPExecutor(
    target_qty=10.0, side="buy", symbol=1,
    duration_ns=3_600_000_000_000, slice_count=12,
    start_time_ns=session_open_ns,
)
```

## VWAP volume curve

`VWAPExecutor` takes `volume_curve` as a sequence of `(bar_ts_ns, volume)` pairs ordered by timestamp. Each bar's slice is `(bar_volume / total_volume) * target_qty`. Bars with zero volume are skipped.

```python
from lrvx.execution_algos import VWAPExecutor

curve = [
    (bar_ts_ns(9, 30), 1_000.0),
    (bar_ts_ns(9, 31), 1_500.0),
    (bar_ts_ns(9, 32), 2_000.0),
    # ... full intraday profile
]
vwap = VWAPExecutor(
    target_qty=100.0, side="buy", symbol=1,
    volume_curve=curve,
)
```

Use a historical 5-day average curve as a starting point. If you have a live volume forecaster, feed its output into the curve; the algo recomputes shares based on whatever you pass.

## Iceberg fill loop

`IcebergExecutor` only emits a new child when the previous one is fully filled. The user app must call `report_fill(qty)` so the algo knows when to step again.

```python
from lrvx.execution_algos import IcebergExecutor

ice = IcebergExecutor(
    target_qty=100.0, side="sell", symbol=1,
    visible_qty=10.0, type="limit", price=68_500.0,
)
ice.step(now_ns, sim)         # submits 10.0
# ... fill observed ...
ice.report_fill(10.0)
ice.step(now_ns, sim)         # submits the next 10.0
# ... and so on until target_qty is reached
```

The last slice is naturally smaller than `visible_qty` if the remainder does not divide evenly.

## POV market-volume tracking

`POVExecutor` chases a fixed share of observed market volume. You feed it volume, it decides how much to submit so that cumulative submitted is approximately `participation_rate * cumulative observed volume`.

```python
from lrvx.execution_algos import POVExecutor

pov = POVExecutor(
    target_qty=50.0, side="buy", symbol=1,
    participation_rate=0.05,    # 5 percent
    min_slice_qty=0.5,           # do not submit anything smaller
)

def on_trade(ts_ns, sym, price, qty, is_buy):
    pov.observe_volume(qty)
    pov.step(ts_ns, sim)
```

`min_slice_qty` is the floor below which the algo holds back; useful when round-tripping tiny orders is wasteful.

## What's not here yet

- `AdaptiveExecutor` that switches strategies based on market conditions. The composition is non-trivial and this layer is intentionally simple.
- An `ExecutionAlgo` that runs *inside* the engine off `ExecutionListener` callbacks. Today the algos are driven by the caller: you call `step()` and feed fills back with `report_fill` / `observe_volume`.
- Backtest-fidelity tuning. Slippage and queue-aware fills already work through `lrvx.SimulatedExecutor`. Latency-aware fill timing pairs naturally with the `latency_models` module.

## See also

* [Backtest with realistic fills](backtest-realistic-fills.md). The slippage and queue knobs that make these algos backtest-faithful.
* [Backtest with latency](backtest-with-latency.md). Sample latencies you can apply between the algo's `submit_order` call and the simulator's matching tick.
* [Paper trading](paper-trading.md). The wrapper that drives an algo against a live data feed without touching real exchange credentials.
