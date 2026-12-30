# Wait for multiple feeds with a known staleness budget

Cross-symbol decisions read from N feeds. Without a clock, a strategy that recomputes a ratio on every BTC tick uses a stale ETH price every time the ETH feed lags. The `MultiFeedClock` makes the staleness budget explicit and exposes per-feed lag so the strategy can score its own decisions.

The clock is a C++ class in `include/lrvx/feed/multi_feed_clock.h`, and Python's `lrvx.MultiFeedClock` wraps it, so both have the same semantics. The policy is an enum, `lrvx::FeedClockPolicy` in C++ and `lrvx.FeedClockPolicy` in Python.

```python
import lrvx

clock = lrvx.MultiFeedClock(
    symbols=[btc, eth],
    policy=lrvx.FeedClockPolicy.WAIT_FOR_ALL,
    timeout_ms=200,
)

class PairTrade(lrvx.Strategy):
    def on_trade(self, ctx, trade):
        state = clock.tick(trade.exchange_ts_ns, ctx.symbol_id)
        if state["fired"]:
            self.evaluate(state)
```

## Policies

- `WaitForAll` (`WAIT_FOR_ALL` in Python): fire when every listed feed has emitted at least one event since the last fire. If the timeout elapses first, fire anyway with whatever the latest known prices are; the per-feed `staleness_ns` map lets the strategy down-weight the decision.
- `FireOnAny` (`FIRE_ON_ANY`): fire on every tick from any listed feed. Explicit so the staleness budget is visible to readers.
- `LeaderFollower` (`LEADER_FOLLOWER`): fire on the leader's tick only if every follower's lag is within `staleness_budget_ms`. Used when one feed is the source of truth and the others are confirmation.

## Tick result

`tick(ts_ns, symbol)` returns a snapshot with:

- `fired`: whether the strategy should evaluate now.
- `last_ts_ns[symbol]`: most recent observed timestamp per feed.
- `staleness_ns[symbol]`: `tick_ts - last_ts` per feed at the moment of fire. A feed that has not ticked yet has the largest `int64` (`FeedClockSnapshot::kNeverTicked` in C++) and a `last_ts_ns` of 0, so it is over any budget you compare it with.
- `triggered_by`: which feed's tick caused the fire (or `0` for out-of-band).

## Out-of-band symbols

Calling `tick()` with a symbol that was not in the original `symbols` list returns immediately: it never fires, and it does not touch any last-seen timestamp, staleness value, or fire state, since the clock has no slot allocated for a symbol outside `symbols`. `triggered_by` on the returned snapshot still echoes the symbol you passed in, but `last_ts_ns` / `staleness_ns` only ever cover the registered symbols. This keeps the clock honest if a strategy is also subscribed to feeds beyond the cross-symbol decision: those feeds simply cannot influence it.

## Tests

`python/tests/test_feed_clock.py` covers all three policies, the timeout fallback path (including firing before any full WaitForAll fire, and surviving a first fire at timestamp zero), the staleness map, the leader / follower freshness check, and the out-of-band symbol path. `tests/test_multi_feed_clock.cpp` covers the same class directly in C++.
