# Model order replace acknowledgement

Like cancellation, an order replace request takes time to acknowledge
at the exchange. The simulator can model that delay so a backtest
can reproduce the late-replace-after-fill race: the original order
filling in the window between replaceOrder and the venue's ack.

## Events

Async replace produces a three-event sequence on success:

- REPLACE_SUBMITTED — fires immediately on replaceOrder()
- REPLACE_ACCEPTED — fires at the sampled ack deadline
- REPLACED — terminal "old gone, new alive"

If the original order fills before the ack arrives:

- FILLED — on the original order
- REPLACE_REJECTED — with reject_reason "late_replace_after_fill"

If it is cancelled, expires or is refused by the venue before the ack
arrives:

- CANCELED, EXPIRED or REJECTED — on the original order
- REPLACE_REJECTED — with reject_reason "unknown_order"

The refusal comes right after the last event of the order and carries the
order as it was in that event. Every replace of the order that is on its
way gets its own, in the order they were sent. When the order ends in the
callback of REPLACE_ACCEPTED, the one that is being accepted is the first.
The refusals do not touch an order that the callback of that last event
has submitted under the same id.

A replace is also refused, with or without an ack delay, when:

- it names no live order -- an id never sent, an order already filled or
  cancelled, or one whose replacement did not come into force:
  reject_reason "unknown_order"
- its price or trigger is off the symbol's tick: "price_off_tick" /
  "trigger_off_tick"
- its quantity is off the symbol's declared lot: "quantity_off_lot"
- it would turn an order still waiting on its trigger into another
  order type: "replace_changes_order_type". That includes an order that an
  earlier replace has made a stop while this one was on its way
- its new id belongs to another live order: "duplicate_order_id"
- the order triggered inside the ack window: "late_replace_after_trigger".
  The replacement was written for an untriggered order, so the triggered
  one works on as placed.

Every refusal leaves the original order as it was.

## What the replacement does

The new quantity is what is left to work from the moment of the request.
What fills between the request and its ack counts against it: an order
of 10 with a replacement to 6 on its way fills 2, and 4 are left once the
replacement is acknowledged. When the fills reach the new quantity, the
order ends: REPLACED, then CANCELED.

| Replacement | Place in the queue |
|-------------|--------------------|
| Same price, no more than what is left | Kept |
| A new price, or a larger quantity | The back of the queue at that price |

Whether the replacement carries the id of the order or a new one makes no
difference to its place.

A replacement that crosses the market does what a new order would: it
takes what the book shows within its limit, as a taker, and the rest
waits at its price. A post-only one is replaced and then cancelled.

An order whose submit is not acknowledged yet can be replaced and
cancelled too. REPLACE_SUBMITTED (PENDING_CANCEL for a cancel) comes at
once and the outcome after the order's own ACCEPTED. The same holds for a
request sent from the callback of the order's SUBMITTED, ACCEPTED or
TRIGGERED event.

A replacement sent from the callback of REPLACE_ACCEPTED comes after the
accepted one, whichever of the two ids it names: REPLACED of the accepted
one first, then its own. So does a cancel or a replacement that was sent
before and becomes due in a market event the callback feeds.

The order a replacement brings under a new id can be cancelled and
replaced by that id as soon as the replacement is sent. PENDING_CANCEL
or REPLACE_SUBMITTED names the new id at once, and the request takes
effect after REPLACED. What fills in the meantime counts against every
replacement on its way.

If the first replacement does not come into force, because it is refused
or the original has ended, a second one that names its id gets
REPLACE_REJECTED with reason "unknown_order" when its own ack is due. A
cancel gets no event of its own. An original that has not ended works on.

Acks of all kinds, submit, cancel and replace, arrive in the order of
their deadlines, and in the order of the requests when the deadlines are
equal.

REPLACED still fires through the existing onOrderReplaced listener;
the new in-flight statuses dispatch through three new virtuals
onOrderReplaceSubmitted, onOrderReplaceAccepted, onOrderReplaceRejected.
On the strategy callback surface, the in-flight events flow through
the existing on_order_update path (onSymbolOrderUpdate in C++).

## Configure

Two BacktestConfig knobs:

- replaceAckLatencyNs — base ack delay. Default 0 preserves the
  legacy synchronous replaceOrder().
- replaceAckJitterNs — uniform jitter band, clamped non-negative.

RNG sampling shares cancelAckSeed.

A [latency model](backtest-with-latency.md) attached to the run delays
replaces too: its order_delay() is added to the sampled ack delay.

In Python, BacktestRunner takes the pair as constructor arguments
(replace_ack_latency_ns, replace_ack_jitter_ns) and applies them to its
built-in executor. A SimulatedExecutor you drive yourself takes them
through set_replace_ack_latency(latency_ns, jitter_ns=0).

=== "Python"

    ```python
    import lrvx

    bt = lrvx.BacktestRunner(reg, fee_rate=0.0004, initial_capital=10_000.0,
                             replace_ack_latency_ns=10_000_000,
                             replace_ack_jitter_ns=2_000_000)

    ex = lrvx.SimulatedExecutor()
    ex.set_replace_ack_latency(10_000_000, 2_000_000)
    ```

=== "C++"

    ```cpp
    lrvx::BacktestConfig cfg;
    cfg.replaceAckLatencyNs = 10'000'000;
    cfg.replaceAckJitterNs  =  2'000'000;
    lrvx::BacktestRunner runner(cfg);
    ```

## Detect the race from a strategy

```python
import lrvx

class ReplaceWatcher(lrvx.Strategy):
    def __init__(self, syms):
        super().__init__(syms)
        self.replaces_lost = 0

    def on_order_update(self, ctx, ev):
        if (ev.status == "REPLACE_REJECTED" and
            ev.reject_reason == "late_replace_after_fill"):
            self.replaces_lost += 1
```

## Notes

- A backtest replace is emitted from the strategy (modify_order in
  Python, emitModify in C++); the runner turns that Modify signal into
  replaceOrder on its own executor. A Python script that drives a
  SimulatedExecutor itself calls its modify_order.
- A Modify names an order id, a new price and a new quantity. The
  replacement is that order with the two fields changed: it keeps its
  id, symbol, side, type and flags, so a later cancel or modify by the
  same id still finds it. The new quantity is the quantity left to
  work when the Modify is sent; what the original had filled before that
  is not carried over.
- Replace ack finalization runs on the next simulator tick after the
  deadline passes.
- A stop, take-profit or trailing order that has not triggered yet is
  replaced in place and goes on waiting, on the same async path when
  the replace is delayed. The one price a Modify carries is the price
  the order works at: the trigger of a stop-market, take-profit-market
  or trailing-stop order, the limit of a stop-limit or take-profit-limit
  (its trigger stays). A trailing stop keeps trailing from the trigger
  it was given.
- With a pre-trade gate attached, a Modify that can add risk is put to
  the gates before it reaches the executor; a refused one leaves the
  order as it was and fires no replace event. See
  [What a gate sees of a modify](../reference/python/strategy.md#what-a-gate-sees-of-a-modify).
- A Modify that names a finished order comes back to the strategy as
  REPLACE_REJECTED "unknown_order" on that order's symbol. One that names
  an id the run never sent belongs to no symbol: execution listeners see
  the refusal, strategy callbacks do not.
- A Modify sent from on_bar in a run on bars is in force at once, and a
  cancel after it works at once. An order in the book that goes to the
  back of the queue, or that would cross, meets no price before the next
  bar of its symbol: from that open on it does what a new order sent
  from the same on_bar does. In a run on bars filled by ticks the Modify
  of an order in the book is taken at the next market event.
- The clock source is the engine's simulated clock; live runs
  follow whichever clock the connector attached.
