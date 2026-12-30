# Submit a native bracket order

A bracket is a single venue primitive that wraps three legs:

- An **entry** order (limit or stop) that opens the position.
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

## State machine

The bracket transitions through five states:

| state           | meaning                                          |
|-----------------|--------------------------------------------------|
| pending_entry   | entry submitted; not filled yet                  |
| entry_filled    | TP + stop are armed and the position is still open |
| tp_filled       | take-profit closed the position; the rest was cancelled |
| stop_filled     | stop closed the position; the rest was cancelled |
| canceled        | bracket cancelled before children resolved       |

`cancel_bracket(bracket_id)` (C++: `cancelBracket`) cancels every leg that is still live, an entry that is
filled in part included. It does nothing to a bracket that has ended.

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

## OrderId derivation

To keep the API simple, leg OrderIds are derived from the
`bracket_id`:

- entry: `bracket_id * 3 + 0`
- take-profit: `bracket_id * 3 + 1`
- stop: `bracket_id * 3 + 2`

If your strategy assigns OrderIds manually, allocate `bracket_id`s
out of a space that doesn't collide with the manually-issued
OrderIds. The simulator does not currently enforce this.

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
- Bracket is not chainable: you cannot submit a new bracket whose
  entry order id collides with an existing one. Reuse a fresh
  `bracket_id` per attempt.
- Trailing-stop variant is filed as a follow-up — it needs trailing
  logic in the engine, not just composition.
