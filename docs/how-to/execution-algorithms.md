# Execution algorithms (TWAP / VWAP / Iceberg / POV)

A strategy emits a target intent ("buy 1.0 BTC over the next hour" or "sell into 5 percent of market volume"). The execution algorithm turns that intent into a stream of child orders. lrvx ships four of them. They live in the C++ engine and have the same surface in Python: `step(now_ns, executor)` drives the state machine and submits the new child orders through `executor.submit_order`, and `report_fill(qty)` (plus `observe_volume(qty)` for POV) feeds state back so the next step makes the right decision.

## When to reach for which algo

| Algo | Use when |
|---|---|
| `TWAPExecutor` | You want to spread an order evenly in time. Equal-time slicing across a fixed duration. The default for "I have an hour, slice it into 12 child orders". |
| `VWAPExecutor` | You have a volume curve (historical or live forecast) and want slice sizes proportional to expected volume. Better than TWAP when intraday volume is uneven. |
| `IcebergExecutor` | You want to hide size. Show only `visible_qty`; resubmit the next slice when the previous one fills. |
| `POVExecutor` | You want to participate at a fixed share of observed market volume. Adapts to live conditions; you feed it `observe_volume(qty)` from your trade tick. |

All four track `target_qty`, `submitted_qty`, `filled_qty`, and `remaining_qty`. None of them place duplicate orders or exceed the target. None of them know anything specific about your engine; they call `submit_order` and ask you to feed them fills (and, for POV, observed volume).

`is_done()` means that nothing is left to submit. The children may still be filling: `filled_qty` tells how much has.

## Quick start

```python
import lrvx
from lrvx.execution_algos import TWAPExecutor

sim = lrvx.SimulatedExecutor()

twap = TWAPExecutor(
    target_qty=10.0, side="buy", symbol=1,
    duration_ns=3_600_000_000_000,
    slice_count=12,
    first_order_id=1_000_000,   # ids that nothing else on this executor uses
    lot_size=0.001,             # the quantity step of the symbol
)

def on_tick(now_ns):
    twap.step(now_ns, sim)
    if twap.is_done():
        print(twap.submitted_qty, twap.filled_qty)

def on_fill(qty):
    twap.report_fill(qty)
```

The same pattern works for the other three algos. The only differences are the constructor arguments and what each one needs to know to make its decisions. All four need `first_order_id` and `lot_size`, and neither has a default: only you know which ids are free and what step your exchange takes.

In C++ (`lrvx/execution/algos.h`) you submit the children yourself: `step(now_ns)` puts them into `pending()`, you send them and call `clearPending()`. Pass on the `type` of each child: an iceberg slice is meant to rest at its limit price.

## Order ids

An algo numbers its children one after another, from `first_order_id` up. Two algos on one executor need ranges of their own, away from the ids of the orders you send yourself. With an id that is taken, a cancel can hit the order of the other algo.

```python
buy = TWAPExecutor(
    target_qty=10.0, side="buy", symbol=1,
    duration_ns=3_600_000_000_000, slice_count=12,
    first_order_id=1_000_000, lot_size=0.001,
)
sell = TWAPExecutor(
    target_qty=10.0, side="sell", symbol=2,
    duration_ns=3_600_000_000_000, slice_count=12,
    first_order_id=2_000_000, lot_size=0.001,
)
```

Leave room between the ranges: a child that is sent again after a reject or a cancel gets a new id.

The simulator refuses an order whose id belongs to one that is still working: it is `REJECTED` with the reason `duplicate_order_id`.

## Lot size

An exchange takes quantities in steps, 0.001 BTC for example. Name the step in `lot_size`, and every child is a whole number of lots. What one child loses to rounding goes into the next, so the sum is still the target.

```python
registry = lrvx.SymbolRegistry()
btc = registry.add_symbol("binance", "BTCUSDT", tick_size=0.01, lot_size=0.001)

twap = TWAPExecutor(
    target_qty=10.0, side="buy", symbol=btc,
    duration_ns=3_600_000_000_000, slice_count=12,
    first_order_id=1_000_000, lot_size=registry.lot_size(btc),
)
# 0.833, 0.833, 0.834, 0.833, ... 10.0 in all
```

`lot_size=None` or 0 says that the symbol has no step. Children are then cut to 1e-8, the finest quantity lrvx has. An exchange with a larger step rejects all of them, and so does the simulator when the registry names the step: `REJECTED` with the reason `quantity_off_lot`.

- A target that is not a whole number of lots is rounded down to one. The rest stays in `remaining_qty`.
- A target or an iceberg's `visible_qty` of less than one lot raises `ValueError`.
- A slice with less than one lot to send is skipped: 0.005 BTC in 12 slices goes out as five children of 0.001.

In C++ `first_order_id` and `lot_size` are the last two constructor arguments, and a `lot_size` of 0 means no step.

## Rejected and cancelled children

An algo counts a child as submitted as soon as `step` has made it. When a child is then rejected or cancelled, or expires, report the part of it that did not fill, and the algo sends that quantity again. If `submit_order` raises, there is nothing to report: the next `step` sends that child, and those behind it, as they are.

```python
from lrvx.execution_algos import IcebergExecutor

ice = IcebergExecutor(
    target_qty=100.0, side="sell", symbol=2,
    visible_qty=10.0, type="limit", price=68_500.0,
    first_order_id=3_000_000, lot_size=0.001,
)
[child] = ice.step(now_ns, sim)     # submits 10.0

sim.cancel_order(child.order_id)
ice.report_unfilled(child.qty)
ice.step(now_ns, sim)               # submits 10.0 again
```

An iceberg and a POV send it on the next `step`, a TWAP and a VWAP with the next slice, or on the next `step` when the last slice is out. If a child filled in part, call `report_fill` for that part and `report_unfilled` for the rest. More than what is submitted and not filled raises `ValueError`.

A cancel and a fill can cross on the way, so a fill may arrive for a child that you have already reported unfilled. Report it with `report_late_fill`, and the algo sends that much less:

```python
ice.report_unfilled(10.0)           # the second child was cancelled too
ice.step(now_ns, sim)               # submits a third
ice.report_late_fill(4.0)           # 4.0 of the second had filled after all
ice.report_fill(10.0)               # the third fills
print(ice.remaining_qty)            # 86.0
```

`report_fill` takes no order id, so it would count the 4.0 for the third child, which is open. The algo would then send them again and go over the target. More than what was reported unfilled raises `ValueError`.

If the whole target is out by then, the late fill goes on top of it. Cancel an open child when that is too much.

The algo does not count attempts. If the exchange keeps rejecting the children, it is up to you to stop.

In C++ the calls are `reportUnfilled(qty)` and `reportLateFill(qty)`.

## TWAP start time

`TWAPExecutor` submits equal slices, to within a lot, one every `duration_ns // slice_count`. The first is due at `start_time_ns`.

- Left out, or 0: the schedule begins at the first `step`, whatever its `now_ns` is. That call submits one slice.
- Any other value is a reading of the clock you pass to `step`. No slice goes out before it. A `step` that comes late submits every slice due by then at once, and so does the first `step` when the start time has already passed.

```python
twap = TWAPExecutor(
    target_qty=10.0, side="buy", symbol=1,
    duration_ns=3_600_000_000_000, slice_count=12,
    start_time_ns=session_open_ns,
    first_order_id=4_000_000, lot_size=0.001,
)
```

## VWAP volume curve

`VWAPExecutor` takes `volume_curve` as a sequence of `(bar_ts_ns, volume)` pairs ordered by timestamp; a timestamp earlier than the one before it raises `ValueError`. Each bar's slice is `(bar_volume / total_volume) * target_qty`, in whole lots. Bars with zero volume are skipped.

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
    first_order_id=5_000_000, lot_size=0.001,
)
```

Use a historical 5-day average curve as a starting point. If you have a live volume forecaster, feed its output into the curve; the algo recomputes shares based on whatever you pass.

## Iceberg fill loop

`IcebergExecutor` only emits a new child when the previous one is fully filled. The user app must call `report_fill(qty)` so the algo knows when to step again. With a `lot_size` finer than the real one, an exchange that cuts a child to its own step fills less than the algo sent, and the algo waits for the rest.

```python
from lrvx.execution_algos import IcebergExecutor

ice = IcebergExecutor(
    target_qty=100.0, side="sell", symbol=1,
    visible_qty=10.0, type="limit", price=68_500.0,
    first_order_id=6_000_000, lot_size=0.001,
)
ice.step(now_ns, sim)         # submits 10.0
# ... fill observed ...
ice.report_fill(10.0)
ice.step(now_ns, sim)         # submits the next 10.0
# ... and so on until target_qty is reached
```

The last slice is smaller than `visible_qty` if the remainder does not divide evenly.

## POV market-volume tracking

`POVExecutor` chases a fixed share of observed market volume. You feed it volume, it decides how much to submit so that cumulative submitted is approximately `participation_rate * cumulative observed volume`.

```python
from lrvx.execution_algos import POVExecutor

pov = POVExecutor(
    target_qty=50.0, side="buy", symbol=1,
    participation_rate=0.05,    # 5 percent
    min_slice_qty=0.5,           # do not submit anything smaller
    first_order_id=7_000_000, lot_size=0.001,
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
