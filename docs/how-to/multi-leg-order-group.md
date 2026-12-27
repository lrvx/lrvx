# Submit a multi-leg order group

A pair-trade or basket signal needs to send several related orders. The bookkeeping (track each leg's id, query status, unwind on partial fill, cancel the rest on reject) repeats in every strategy that does it. `lrvx.OrderGroup` ships that bookkeeping as a single state machine.

The group is a passive state machine: legs + policy + recorded events go in; aggregate state + recommended actions come out. The strategy wires the recommended cancels / reverts into its executor — `OrderGroup` does no I/O itself. The C++ primitive lives in `include/lrvx/execution/order_group.h` and every binding (pybind11 / NAPI / QuickJS / Codon) wraps it, so a strategy in any language gets the same semantics.

```python
import lrvx

g = lrvx.OrderGroup(parent_signal_id=42, policy=lrvx.OrderGroupPolicy.ALL_OR_NOTHING)
g.add_market_leg(symbol=btc, side=0, qty=0.1)   # long BTC
g.add_market_leg(symbol=eth, side=1, qty=2.0)   # short ETH
g.record_submit(0, order_id=100)
g.record_submit(1, order_id=101)
g.record_fill(0, cumulative_qty=0.1)
g.record_failure(1)

for action in g.recommended_actions():
    if action["kind"] == "cancel":
        strategy.emit_cancel(action["order_id"])
    else:  # revert
        if action["side"] == 0:
            strategy.emit_market_buy(action["symbol"], action["qty"])
        else:
            strategy.emit_market_sell(action["symbol"], action["qty"])
    g.mark_action_dispatched(action["leg_index"], action["kind"])
```

## Policies

- **`BestEffort`**. Submit every leg, observe independently; the group never recommends a corrective action.
- **`AllOrNothing`**. Once any leg is cancelled or fails, the group unwinds. It recommends: *cancel* every leg that is still open, *revert* every leg that has filled, fully or in part and whatever its state, with an opposite-side market order. A leg that filled in part and still rests gets both. `state()` is `Reverting`, except when every leg was cancelled and nothing filled: that group is `Cancelled`.
- **`OneSided`**. The first leg to fill, even in part, is the one kept. From then on the group recommends *cancelling* every other open leg, also one that has filled in part, and also when the kept leg is cancelled or fails later. It never reverts.

Policies and states are exposed as named string constants in JS bindings and as enums (`lrvx.OrderGroupPolicy` / `lrvx.OrderGroupState`) in Python. Hand-writing integer codes is never the right path.

## How an unwind runs

`recommended_actions()` lists the cancels first, then the reverts, each in leg order, so that a market revert does not trade against the resting remainder of its own leg. A leg has at most one of each. A leg that was not submitted yet is listed with order id 0: there is nothing to cancel at the venue, and it should not be submitted any more.

Orders still fill while the cancels are on their way. Keep recording events and keep dispatching until the list is empty:

- A revert covers the filled quantity that was not reverted yet. If 0.6 was reverted and the leg then fills to 1.0, the next revert is for 0.4.
- A fill that arrives after `record_cancel` or `record_failure` is counted and reverted too. The leg stays cancelled or failed, unless the fill completes its target: then it is filled.
- Once an action has been dispatched, the group unwinds to the end and stays `Reverting`, even if every leg turns out to be filled. If a cancelled or failed leg fills completely before anything was dispatched, there is nothing to unwind.
- A cancel belongs to one order. After `record_submit` or `record_replace_accepted` with a new order id, the cancel is recommended again for the new order. A filled leg has nothing left to cancel, so it gets none.

`record_submit` opens a new order on the leg, also when the previous one was cancelled or failed. On a leg that is filled, in part or completely, it records the id and the leg keeps its state. A fill may be reported before you have the order's id, for example while the emit is still running: record it at once, and the `record_submit` that follows only adds the id. A cancel or a failure reported before the id has to be recorded after `record_submit`, otherwise the leg counts as open again.

`cumulative_qty` in `record_fill` is the total filled on the leg, over all its orders. Zero, or a value below the recorded one, changes nothing.

## Cross-binding

```javascript
// node
const { OrderGroup, OrderGroupPolicy } = require('@lrvx/lrvx');
const g = new OrderGroup({ parentSignalId: 42, policy: OrderGroupPolicy.AllOrNothing });
g.addMarketLeg(btc, 0, 0.1);
g.addMarketLeg(eth, 1, 2.0);
g.recordSubmit(0, 100); g.recordSubmit(1, 101);
g.recordFill(0, 0.1); g.recordFailure(1);
for (const a of g.recommendedActions()) {
  // `emit` is the third argument of a strategy callback.
  if (a.kind === 'cancel') emit.cancel(a.orderId);
  else if (a.side === 0) emit.marketBuy(a.qty, a.symbol);
  else emit.marketSell(a.qty, a.symbol);
  g.markActionDispatched(a.legIndex, a.kind);
}
```

```javascript
// QuickJS — `OrderGroup` and `OrderGroupPolicy` are globals from the
// embedded stdlib.
const g = new OrderGroup({ parentSignalId: 42, policy: OrderGroupPolicy.AllOrNothing });
g.addMarketLeg(btc, 0, 0.1);
g.addMarketLeg(eth, 1, 2.0);
```

```codon
# codon
from lrvx.order_group import OrderGroup, ALL_OR_NOTHING

g = OrderGroup(parent_signal_id=42, policy=ALL_OR_NOTHING)
g.add_market_leg(btc, 0, 0.1)
g.add_market_leg(eth, 1, 2.0)
```

## Auto-dispatch through the executor

When the strategy already exposes `emit_cancel(order_id)` /
`emit_market_buy(symbol, qty)` / `emit_market_sell(symbol, qty)`, the
group can fire the recommended actions itself instead of having the
strategy read the list and dispatch by hand:

```python
# pybind11
fired = g.auto_dispatch(strategy)  # returns the number of actions sent
```

```javascript
// node
const fired = g.autoDispatch({
  emitCancel: (orderId) => emit.cancel(orderId),
  emitMarketBuy: (symbol, qty) => emit.marketBuy(qty, symbol),
  emitMarketSell: (symbol, qty) => emit.marketSell(qty, symbol),
});
```

```javascript
// QuickJS: calls .cancel(orderId), .marketBuy({ symbol, qty }) and
// .marketSell({ symbol, qty }), which every Strategy has.
const fired = g.autoDispatch(this);
```

```python
# codon
fired = g.auto_dispatch(strategy)  # strategy is any class with the three emit_* methods
```

`auto_dispatch` sends each action exactly once, goes on until nothing is recommended, and returns the number of actions it sent. Call it after every `record_*` event. It marks what it sends, so do not mark those actions yourself.

An emit method may record events and call `auto_dispatch` itself, as happens when the executor reports a fill before the emit returns. The nested call returns 0 and leaves the work to the outer one, which also sends what the new events made necessary.

If an emit method raises, the exception reaches the caller and that action stays recommended, so the next `auto_dispatch` sends it.

If you dispatch by hand instead of through `auto_dispatch`, call `mark_action_dispatched(leg_index, kind)` after emitting so the same action is not recommended again. `kind` is the action's `"cancel"` / `"revert"` string, anything else is an error. The mark covers what the latest `recommended_actions()` offered for that leg. A fill recorded between the two calls is offered next, and so is the cancel of an order that replaced the offered one.

The C API has `lrvx_order_group_mark_dispatched(group, action)` as well. It takes the five slots of one action as `lrvx_order_group_recommended_actions` wrote them and marks exactly that action, even if the list was read again in between. In C++ the same is `markActionDispatched(action)`.

## Reading leg state

| Method | Returns |
|---|---|
| `leg_count()` | Number of legs added |
| `leg_state(i)` | That leg's `LegState` |
| `leg_filled(i)` | Cumulative filled quantity on the leg |
| `leg_order_id(i)` | Order id recorded by `record_submit` or `record_replace_accepted` |
| `find_leg_by_order_id(id)` | Leg index for an order id |

`record_cancel(leg_index)` is the counterpart to `record_fill` /
`record_failure` for a leg the venue confirmed cancelled.

## Group-level risk gate

`OrderGroup` accepts a small set of basket-level limits that gate submission before any leg goes out:

| Limit | Meaning | Off when |
|---|---|---|
| `max_gross_notional` | absolute notional sum across legs | zero |
| `max_concentration_pct` | basket gross notional as a fraction of equity | zero |
| `max_leg_qty` | per-leg quantity cap | zero |

`precheck_submission(equity, market_ref_prices)` runs the configured limits against the current legs and returns a breach record. The strategy guards on `breach.denied` before it submits any leg. The group does not submit legs: emit each order and record its id.

```python
# pybind11
g = lrvx.OrderGroup()
g.add_market_leg(symbol=btc, side=0, qty=0.1)
g.add_market_leg(symbol=eth, side=1, qty=2.0)
g.set_risk_limits(max_concentration_pct=0.05)  # cap at 5% of equity
breach = g.precheck_submission(equity=100_000.0,
                                 market_ref_prices=[50_000.0, 3_000.0])
if breach["denied"]:
    log.warning("group denied: %s — %s", breach["rule"], breach["detail"])
    return
g.record_submit(0, strategy.emit_market_buy(btc, 0.1))
g.record_submit(1, strategy.emit_market_sell(eth, 2.0))
```

```javascript
// node
const g = new lrvx.OrderGroup();
g.addMarketLeg(btc, 0, 0.1);
g.addMarketLeg(eth, 1, 2.0);
g.setRiskLimits({ maxConcentrationPct: 0.05 });
const breach = g.precheckSubmission({
  equity: 100000,
  marketRefPrices: [50000, 3000],
});
if (breach.denied) return;
g.recordSubmit(0, emit.marketBuy(0.1, btc));
g.recordSubmit(1, emit.marketSell(2.0, eth));
```

```python
# codon
g.set_risk_limits(max_concentration_pct=0.05)
denied, rule, detail = g.precheck_submission(equity=100_000.0,
                                              market_ref_prices=[50_000.0, 3_000.0])
if denied:
    return
g.record_submit(0, strategy.emit_market_buy(btc, 0.1))
g.record_submit(1, strategy.emit_market_sell(eth, 2.0))
```

The cap is **additive** to the per-order risk gates (KillSwitch / OrderValidator / RiskManager) — those still fire on every leg the strategy emits.

## Pair latency budget (`OneSided`)

A pair-trade where the second leg only makes sense once the first one is live needs a deadline. `OrderGroup` exposes a budget the strategy checks each tick to decide whether to submit the follower, cancel the leader on timeout, or keep waiting:

| Decision | When |
|---|---|
| `wait` | budget unset, or leader still inside budget without an ack |
| `submit_follower` | leader acked within the budget |
| `cancel_leader` | leader ack arrived past the budget, or no ack and elapsed time has already exceeded it |

```python
# pybind11
g = lrvx.OrderGroup(policy=lrvx.OrderGroupPolicy.ONE_SIDED)
g.add_limit_leg(btc, 0, 50_000.0, 0.1)
g.add_limit_leg(eth, 1, 3_000.0, 1.5)
g.set_pair_latency_budget_ns(50_000_000)  # 50 ms

# After submitting leg A, on each tick:
decision = g.pair_latency_decision(submit_ts_ns, ack_ts_ns, ack_received=False)
if decision == "submit_follower":
    g.record_submit(1, strategy.emit_limit_sell(eth, 3_000.0, 1.5))
elif decision == "cancel_leader":
    strategy.emit_cancel(g.leg_order_id(0))
```

```javascript
// node
const g = new lrvx.OrderGroup({ policy: 'OneSided' });
g.setPairLatencyBudgetNs(50_000_000);
const d = g.pairLatencyDecision({
  leaderSubmitTsNs: submitTs,
  leaderAckTsNs: nowTs,
  ackReceived: false,
});
```

```javascript
// QuickJS — same shape; `OrderGroup` is a global from the embedded stdlib.
g.setPairLatencyBudgetNs(50_000_000);
const d = g.pairLatencyDecision({ leaderSubmitTsNs, leaderAckTsNs, ackReceived });
```

```python
# codon
g.set_pair_latency_budget_ns(50_000_000)
d = g.pair_latency_decision(submit_ts_ns, ack_ts_ns, False)  # "wait" | "submit_follower" | "cancel_leader"
```

When no ack has arrived yet, pass the current feed time as `leader_ack_ts_ns` — the budget logic treats it as "elapsed since submit" and switches to `cancel_leader` once that exceeds the cap.
