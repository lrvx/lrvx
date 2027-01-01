# Submit a native bracket order

A bracket is a single venue primitive that wraps three legs:

- An **entry** order (market, limit or a conditional one) that opens the position.
- A **take-profit** child that closes at a price better than entry.
- A **stop** child that closes at a price worse than entry.

The venue ties them together: take-profit and stop only arm after
entry fills, what one of them trades comes off the other, and the one
that closes the position cancels the other. The venue does this itself,
at once and without a latency. Most
modern derivatives venues (Bybit, OKX, Binance UM with "TP/SL on
position") offer this as one API call.

lrvx's `submit_bracket` exposes the same surface in the simulator.
You can hand-wire the three legs via `OrderGroup` for more
flexibility, but the bracket primitive is the right tool when you
just want the standard pattern with no extra wiring.

## Configure

The call on its own:

```python
import lrvx

exec = lrvx.SimulatedExecutor()
exec.submit_bracket(bracket_id=1, symbol=1,
                     entry_side="buy", entry_type="limit",
                     entry_price=50000.0, quantity=0.1,
                     tp_side="sell", tp_type="limit", tp_price=51000.0,
                     stop_side="sell", stop_type="stop_market",
                     stop_trigger_price=49500.0)
state = exec.bracket_state(1)
```

A complete example:

```python
--8<-- "examples/python_bracket_orders.py"
```

In C++ the calls are `submitBracket(const BracketOrder&)` and
`bracketStatus(bracketId)` on `lrvx::SimulatedExecutor`.

## Types and prices of the legs

| leg | types | price argument |
|-----|-------|----------------|
| entry | any [order type](../reference/python/backtest.md) but `"trailing_stop"` | `entry_price` |
| take-profit | `"limit"`, `"iceberg"`, `"tp_market"`, `"tp_limit"` | `tp_price` |
| stop | `"stop_market"`, `"stop_limit"` | `stop_trigger_price` |

Any other type raises `ValueError`. Each leg has one price, and its type
says what the price is:

- `"limit"`: the limit price. The order rests in the book.
- `"iceberg"`: the same. A bracket takes no visible quantity, so the order
  rests as a limit order of the whole size.
- `"stop_market"`, `"tp_market"`: the trigger. The order waits for a trade
  at that price and then fills at the market.
- `"stop_limit"`, `"tp_limit"`: the trigger and the limit price. If the
  market jumps over a `"stop_limit"` exit, the order rests at its price and
  the position stays open. Use `"stop_market"` for an exit that always
  closes.
- `"market"`: an entry fills at once, and `entry_price` is not used.

In C++ a `BracketLeg` has both `price` and `triggerPrice`. Set
`triggerPrice` on every leg of a conditional type: it is never taken from
`price`.

## State machine

The bracket transitions through five states:

| state           | meaning                                          |
|-----------------|--------------------------------------------------|
| pending_entry   | entry submitted; TP + stop are not armed yet     |
| entry_filled    | TP + stop are armed and the position is still open |
| tp_filled       | take-profit closed the position; the rest was cancelled |
| stop_filled     | stop closed the position; the rest was cancelled |
| canceled        | bracket cancelled, or its entry ended before the exits were armed |

`cancel_bracket(bracket_id)` (C++: `cancelBracket`) cancels every leg that is still live, an entry that is
filled in part included. It does nothing to a bracket that has ended.
Before the exits are armed there is nothing to cancel under their ids:
cancel the bracket or the entry.

The state is `canceled` from the call on, but with a cancel latency the
legs work until the cancel arrives, as on a real venue:

- The exits stay tied together. What one of them trades still comes off
  the other, and the one that closes the position cancels the other at
  once. The bracket then ends as `tp_filled` or `stop_filled`.
- An entry can still buy. If the exits were armed, they do not grow by
  it. If they were not, they are not armed any more. Close what it
  bought yourself.
- A leg whose cancel was refused over the rate limit works on. Cancel it
  by its order id: a second `cancel_bracket` does nothing.

An entry that is rejected, cancelled or expired before the exits were
armed ends the bracket as `canceled`. With the default arm mode that
includes an entry that was filled in part: what it bought has no exits,
so close that position yourself.

## Partial fills of the exits

The take-profit and the stop never sell more than the entry has bought
and they have not sold yet:

- An entry of 10 is filled and the take-profit fills 4. The stop is cut
  to 6 at once. It keeps its id and its place, and the strategy gets a
  `REPLACED` event with the 6 that are left.
- A stop that then fires sells 6, and the bracket ends as `stop_filled`.
- An exit that already has no more than what is left is not touched, and
  there is no event.
- An exit that you canceled, or that the venue refused, is not sent
  again, and the other one works on. An exit you made smaller stays
  smaller.
- When the exits have closed everything the entry has bought so far,
  what is left of the entry is cancelled.

The same holds while you replace an exit: a replace that is still on its
way, or that waits for an outage to end, arrives with what is left by
then. An exit that you move to a price that trades at once, from the
event of a fill of the other exit, sells no more than what is left. If
nothing is left, it is `CANCELED`.

An exit can still be larger than what is open in these cases:

- You made it larger yourself. It works with the size you asked for until
  the entry or the other exit trades: then it is cut to what is open.
- You closed a part of the position with an order of your own. The
  bracket counts only its own three orders: make the exits smaller, or
  cancel the bracket.

## OrderId derivation

To keep the API simple, leg OrderIds are derived from the
`bracket_id`:

- entry: `bracket_id * 3 + 0`
- take-profit: `bracket_id * 3 + 1`
- stop: `bracket_id * 3 + 2`

All three ids are taken from the moment you submit the bracket, although
the exits go out later. If one of them already belongs to a live order,
the whole bracket is refused: its entry is `REJECTED` with
`duplicate_order_id`, nothing is placed, and the order that holds the id
works on. An order you submit later under one of the three ids is
refused in the same way.

Small numbers collide easily: bracket 1 takes the ids 3, 4 and 5. If your
strategy numbers its orders itself, start the `bracket_id`s high enough,
for example at 1,000,000. An id is free again after the last event of its
order, the ids of exits that were never armed when the bracket ends.

## Notes

- The child-arm policy is set with
  `set_bracket_child_arm_mode(mode)` on the `SimulatedExecutor`. C++
  has `setBracketChildArmMode(mode)` with `BracketArmMode::OnFullFill`
  and `BracketArmMode::OnPartialFill`:
    - `'on_full_fill'` (**default**) — TP + stop are armed once, on
      the *full* entry fill, each sized to the entry quantity. A
      partially filled entry arms nothing. When the take-profit trades
      a part at once, the stop is sent for what is left.
    - `'on_partial_fill'` — children are armed on the first fill of
      the entry, and every further fill adds its quantity to both. A
      child that grows goes to the back of the queue at its price.
- Re-entering after a partial fill on the entry leg is left to
  higher-level strategies.
- One `bracket_id` names one bracket at a time. While a leg of the first
  is live, a second bracket under the same id is refused and the first
  keeps its state. An entry that you replaced under a new id does not
  count once the bracket is canceled before its exits were armed, even
  if the cancel is still on the way. A fresh `bracket_id` per attempt is
  the simplest.
- Trailing-stop variant is filed as a follow-up — it needs trailing
  logic in the engine, not just composition.
