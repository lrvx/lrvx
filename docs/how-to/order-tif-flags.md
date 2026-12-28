# Extended time-in-force and reduce-only

The simulator now honours four order flags that real venues
enforce on submit. Strategies built against GTC and POST_ONLY get
the same behaviour as before; the new flags add coverage for the
order types professional venues (Binance UM, Deribit, Bybit
options) accept.

## Flags

| Flag          | Behaviour at submit                                                                                                              |
|---------------|----------------------------------------------------------------------------------------------------------------------------------|
| `gtc` (default) | Rests until cancelled or filled.                                                                                                |
| `ioc`         | Take what the book shows at or better than the limit, cancel the remainder. Never rests.                                         |
| `fok`         | Atomic: fill the entire order at the best price or reject with `fok_not_fillable`. No partial fills.                              |
| `gtd`         | Like `gtc`, plus auto-cancel at `expires_at_ns`. Expiry fires on the next market event after the deadline.                         |
| `post_only`   | Reject any limit that would cross. Same as before this task.                                                                    |
| `reduce_only` (orthogonal flag) | Order may only reduce the open position. Rejected if it would open/grow; truncated if it would overshoot flat; measured again each time it trades. |
| `flags.postOnly` (orthogonal flag, C++) | The same as `post_only`, next to any time in force. See [below](#post-only-as-a-flag). |

A stop-limit or take-profit-limit order follows the same rules at the
moment it triggers, because that is when it enters the book:

- `ioc` takes what the book shows within the limit and cancels the rest.
- `fok` fills in full or is rejected with `fok_not_fillable`.
- `post_only` is rejected with `late_post_only_crossed` if it would cross.
  The venue accepted it earlier, so the reason tells it apart from a
  refusal at submit.

When the price that triggered the order is already past its limit, the
order cannot trade there: `gtc`, `gtd` and `post_only` rest, `ioc` is
cancelled and `fok` is rejected.

The TOB liquidity assumption for FOK is a simplification — only the
best level is consulted. Deeper-walk FOK is a follow-up.

### FOK mode (any-price vs single-price)

Real venues differ on what FOK means when crossing liquidity sits at
a different price than the order's limit:

| Mode           | Behaviour                                                  | Used by                       |
|----------------|------------------------------------------------------------|-------------------------------|
| `any_price`    | Fill if TOB qty ≥ order qty and TOB crosses the limit.      | Default; most crypto venues   |
| `single_price` | Fill only if TOB price equals the order's limit and TOB qty ≥ order qty. | CME, Eurex, most US equities  |

Single-price rejects with `fok_unfillable` when crossing liquidity
sits at a more aggressive level than the limit. `any_price` accepts
that same scenario.

=== "Python"

    ```python
    exec.set_fok_mode("single_price")
    print(exec.fok_mode())  # 'single_price'
    ```

=== "Node.js"

    ```javascript
    exec.setFokMode("single_price");
    exec.fokMode();  // 'single_price'
    ```

## Apply from a strategy

=== "Python"

    ```python
    --8<-- "examples/python_extended_tif.py"
    ```

=== "Node.js"

    ```javascript
    exec.submitOrder(1, 'buy', 50001.0, 1.0, 'limit', 1, { tif: 'fok' });
    exec.submitOrder(2, 'sell', 50000.0, 0.5, 'limit', 1,
                      { tif: 'ioc', reduceOnly: true });
    ```

=== "Codon"

    ```python
    exec.submit_order_ex(1, "buy", 50001.0, 1.0, "limit", 1, "fok")
    exec.submit_order_ex(2, "sell", 50000.0, 0.5, "limit", 1, "ioc",
                         reduce_only=True)
    ```

=== "QuickJS"

    ```javascript
    __lrvx_simulated_executor_submit_ex(exec, 1n, 0, 50001.0, 1.0, 1, 1, 2, 0, 0n);
    // tif=2 (FOK), reduce_only=0
    ```

=== "C++"

    ```cpp
    lrvx::Order o{};
    o.id = 1; o.side = lrvx::Side::BUY;
    o.price = lrvx::Price::fromDouble(50001.0);
    o.quantity = lrvx::Quantity::fromDouble(1.0);
    o.type = lrvx::OrderType::LIMIT;
    o.timeInForce = lrvx::TimeInForce::FOK;
    o.flags.reduceOnly = 1;
    sim.submitOrder(o);
    ```

## Reduce-only mechanics

The simulator maintains a per-symbol net position internally,
updated in `executeFill`. A reduce-only submit is evaluated against
that net:

- Flat → reject with `reduce_only`.
- Same side as the position → reject (would grow).
- Opposite side that exactly reduces or zeros → accepted.
- Opposite side that would flip the sign → truncated to flat.

The truncation is applied before the order enters the book / queue
tracker, so the rest of the lifecycle (fills, queue position, etc.)
operates on the truncated quantity. The `ACCEPTED` event still carries
the quantity that was sent.

The position can change while an order waits, so it is measured again:

- when the order reaches the venue after a latency or an outage;
- when a stop or a take-profit triggers;
- when a replacement enters the book anew. With nothing left to reduce
  it is replaced and then `CANCELED`;
- at every fill. The order trades what still reduces the position, and
  the rest is `CANCELED`.

Example: long 10, a reduce-only take-profit of 10 rests at 105 and a
reduce-only stop of 10 waits at 95. The strategy sells 7 at the market.
The stop then fires, sells 3 and its other 7 are canceled.

Resting orders are not added up: a take-profit and a stop may each cover
the whole position. A resting order whose position is gone stays, and is
canceled if the market reaches it while there is nothing to reduce.

### Reduce-only orders bypass the pre-trade gates

`reduce_only` / flatten / `close_position` orders skip the risk
manager, the kill switch, and the order validator by design — on
both `BacktestRunner` and the live `Runner`, and so does a modify of
one. The gate only fires on entry-type orders (no `flags.reduceOnly`)
and on a modify that can add risk. This is deliberate: if a
strategy holds a position and a tightened risk cap would now reject
the entry, the exit still has to go through, or the strategy is
stuck in the position it can no longer afford to hold.

The consequence is that tripping the kill switch, or any other
pre-trade gate, does not by itself stop reduce-only order flow —
only new exposure. If you need to block exits too during a halt,
add a separate guard rather than relying on the gate; setting
`flags.reduceOnly = true` (or calling `close_position` /
`Strategy.close_position`) is exactly the escape hatch this bypass
exists for.

## Post-only as a flag

An `Order` in C++ can carry `flags.postOnly` next to its time in force:

| With | What happens |
|------|--------------|
| `GTC`, `GTD` | The same as `POST_ONLY`; a `GTD` order still expires. |
| `IOC` | Rejected if it would cross, canceled otherwise. It never trades. |
| `FOK` | Rejected either way: if it would cross as post-only, otherwise with `fok_not_fillable`. |
| A market order, stop-market, take-profit-market or trailing stop | Rejected with `post_only_market` when it is sent: it can only take. |

A replacement that changes the flag is a new order: it goes to the back
of the queue.

## GTD expiry timing

`expires_at_ns` is an absolute timestamp in the simulator's clock
domain. The expiry fires at the next market event (book update /
trade) past the deadline — there is no internal tick-driven
scheduler. For deterministic expiry at exact times, advance the
clock and fire any market event after the deadline.

An order that reaches the venue after its deadline, because of a submit
latency or an outage, is accepted and expires at once: it does not trade
even when it crosses the market.

## Notes

- POST_ONLY already rejected crossing limits before this task; the
  behaviour is unchanged.
- An IOC order takes no more than the visible levels hold. On data
  without a book (bars, trades only) the size on offer is unknown and
  it fills in full.
- IOC partial fills emit `PARTIALLY_FILLED` for the taken portion;
  the unfilled remainder emits `CANCELED` without a free-text
  reason field on cancel (the TIF tag is on the order itself).
- The C ABI ships `lrvx_simulated_executor_submit_order_ex` for
  the extended-flag path. The legacy `submit_order` stays
  byte-compatible.
