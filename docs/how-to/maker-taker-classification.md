# Read maker / taker on a fill

Every fill event carries a flag indicating whether the order acted as
a maker (rested in the book and was consumed by an aggressive
opposite trade) or a taker (arrived marketable and crossed the book).

## What's exposed

For `PARTIALLY_FILLED` and `FILLED` events:

- Python: `ev.is_maker` (bool), `ev.fill_role` (`"maker"` |
  `"taker"`)
- C++: `OrderEvent::isMaker` (bool)

Events that are not fills always report `is_maker = False`, and
`fill_role` is an empty string.

## How the simulator classifies

- A resting limit order whose queue position gets consumed by an
  aggressive trade in the opposite direction is **maker**.
- A market order, or a limit order that arrived marketable and
  crossed the book on submission, is **taker**.
- A marketable limit that partially crosses then rests will record
  the crossed fill as taker and any subsequent queue-consumption
  fills as maker.

This holds in every queue model, `none` included. Under `none` the
resting order fills as soon as the opposite touch crosses its price,
without a modelled queue in front of it, and that fill is still a
maker fill at the price the order posted.

## Use in a fee model

```python
import lrvx

MAKER_BPS = 1.0   # 1 bp rebate or fee depending on venue
TAKER_BPS = 5.0

class FeeTracker(lrvx.Strategy):
    def on_fill(self, ctx, ev):
        notional = ev.fill_qty * ev.fill_price
        fee = notional * (MAKER_BPS if ev.is_maker else TAKER_BPS) / 10_000
        self._total_fees += fee
```

## Notes

- The classification is exposed as data; the simulator does not
  apply a fee model based on it. Strategies that need realistic fee
  bookkeeping should multiply through their own `MAKER_BPS` /
  `TAKER_BPS` values per venue tier.
- For live executors that forward exchange-side maker/taker flags,
  the field reflects whatever the venue reports.
