# Simulate venue downtime and reconnects

Real exchanges go down — scheduled maintenance, surprise outages,
matching-engine restarts. A strategy that ignores this is brittle
in production. lrvx models planned and random outages inside the
backtest, so you can measure the PnL cost and fix the recovery path
before going live.

## What an outage does

When a venue is "down" inside the simulator:

- Submit / cancel / replace requests **wait** and are sent on, in the
  order they were made, when the venue takes them again. They never
  reach the matching engine while the venue is down.
- Market-data callbacks (`onTrade`, `onBookUpdate`, `onBar`) are
  **silently dropped** so the strategy sees a feed gap. No fills,
  no level updates, no trades during the outage. `BacktestRunner` does
  not call the strategy or its subscribers for them either; its event
  callback and event counters still see every record of the tape.
- The venue applies an **on-open-orders policy** to every order it
  holds: resting orders, and stops, take-profits and trailing stops
  that wait for their trigger.
  - `cancel_all` — every order is cancelled at the start of the outage
  - `hold` — the orders stay put and wake up on recovery
  - `expire_gtc_after` — orders older than a TTL are cancelled at the
    start of the outage, and the others as they reach the TTL while it
    lasts

Both planned (scheduled) and random outages are supported. The random
outages of a day depend on the seed and on that day only: the same seed
gives the same outages in every run, on every platform, wherever the
run starts and however often it asks.

## What happens on recovery

- The requests that waited are sent on at the first event of the market
  after the outage, once that event has updated the market. An order
  meets the book of after the outage, not the one from before it. A
  trailing stop starts from the last trade, as at any other time: the
  event itself when it is a trade or a bar, and the last one before the
  outage when it is a book update.
- With a [latency model](backtest-with-latency.md), an order that is due
  after the outage began waits for the first book or bar of its symbol
  after the outage, and not just for the first event. If its time in
  force runs out before that, it expires without a fill. If another
  outage begins while it waits, the on-open-orders policy of that outage
  applies to it as to any order the venue holds. An order on a symbol
  that had no book before the outage does not wait: the first event
  carries it out.
- A request about an order waits behind an earlier one about the same
  order. What a strategy sends from a callback of a request being sent
  on goes behind the ones still waiting.
- A cancel or a replace that waited is about the order that had the id,
  or was asked to take it, when the strategy made the request. If that
  order has another id by then, the request follows it. If it has ended,
  the request does nothing, also when a later order has the id. When the
  one that was to take the id is refused it, the request is about the
  order that had the id before.
- A `cancel_all` that waited takes the orders that existed when it was
  made, not the ones submitted after it.
- An outage that fell between two events of the market still happened:
  its policy is applied at the next event, and what waited for it is
  sent on. The outages that ended before the simulator saw its first
  event do not count.

## Configure

A worked example (Python):

```python
--8<-- "examples/python_venue_downtime.py"
```

```python
import lrvx

va = lrvx.VenueAvailability()
# 2-minute maintenance window, kill every resting order on disconnect
va.schedule_outage(start_ns=t0 + 3600 * 10**9,
                   duration_ns=120 * 10**9,
                   on_open_orders="cancel_all")
# plus 0.5 random outages per day, 30s mean duration, hold open orders
va.auto_random_outages(per_day=0.5,
                       mean_duration_ns=30 * 10**9,
                       on_open_orders="hold",
                       seed=42)

exec = lrvx.SimulatedExecutor()
exec.set_venue_availability(va)
```

## What this catches

Stress-testing a backtest with a downtime profile surfaces failure
modes that a clean tape can't:

- Strategies that cancel the other leg of a pair themselves when one
  fills — under HOLD, the cancel waits for the end of the outage and
  the second leg may fill first. The legs of an OCO and of a bracket
  are tied by the venue: the end of one ends the other at once.
- Reconnect storms: 100 strategies hitting the venue at recovery
  edge all at once. Combined with `RateLimitPolicy`, you see
  realistic rate-limit rejects on flush.
- GTC orders that get cancelled server-side after a long outage —
  `expire_gtc_after` models the typical venue TTL (e.g. 24h on
  Binance, 7 days on Bybit).

## Verifying with isUp

Strategy code can poll `va.is_up(now_ns)` to gate optional actions
during known outage windows (e.g., skip recomputing risk while the
feed is gapped). The same `VenueAvailability` instance is the source
of truth for both the simulator and the strategy, so there is no
desync.

## Outage pathology variants

`schedule_outage` produces a total outage — everything blocks. Real
incidents are messier. Use `schedule_outage_ex` to pick a pathology:

| outage_type           | What happens                                                                       |
|-----------------------|------------------------------------------------------------------------------------|
| `total` (default)     | Submits, cancels and replaces wait, market data is dropped.                         |
| `submit_only_down`    | Cancels still work, submits and replaces wait until it ends. Common during rolling restarts. |
| `cancel_only_down`    | Submits still work, cancels and replaces wait.                                     |
| `slow_degradation`    | Every submit/cancel/replace ack latency multiplied by `degradation_latency_multiplier`. Market data still flows. |
| `stale_book`          | `onBookUpdate` is dropped during the window; trades continue. Orders match against the frozen book. |
| `wrong_side_recovery` | A total outage. When it ends, `wrong_side_recovery_bps` is added up for the next mark feed (consume via `consume_wrong_side_recovery_bps`), once for each outage that ended. |

The open orders policy belongs to the outages that take the whole venue
down, `total` and `wrong_side_recovery`. The other types leave the open
orders alone, whatever `on_open_orders` says.

Outages may overlap. An action or a feed is allowed when every active
outage allows it, and the latency multiplier is the largest of the
active ones.

```python
va.schedule_outage_ex(
    start_ns=t0, duration_ns=120 * 10**9,
    outage_type="slow_degradation",
    degradation_latency_multiplier=50.0,
)
print(va.latency_multiplier(t0 + 10**9))  # 50.0
```

## Notes

- Random outages assume a Poisson process with constant rate
  `perDay`. Real venues cluster outages around upgrade windows; for
  fine-grained scheduling, layer scheduled outages on top.
- The number of requests that wait for the end of an outage is
  unbounded. If your strategy generates 10k orders per second and the
  outage lasts 10 minutes, they are all sent on at once.
