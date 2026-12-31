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
- A marketable limit takes the size that the book shows within its limit,
  and that part is **taker**. The rest waits at the order's own price and
  is **maker** when it trades, so one order can have fills of both kinds.
  On data that shows no sizes (bars, trades only) the whole quantity
  fills on arrival, as taker.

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
    def __init__(self, symbols):
        super().__init__(symbols)
        self._total_fees = 0.0

    def on_fill(self, ctx, ev):
        notional = ev.fill_qty * ev.fill_price
        fee = notional * (MAKER_BPS if ev.is_maker else TAKER_BPS) / 10_000
        self._total_fees += fee
```

## Notes

- `BacktestRunner` already charges fees on every fill: its flat
  `fee_rate`, the same for maker and taker, or the maker and taker rates
  of the [venue stack](realistic-backtest.md#attach-a-venuestack-to-backtestrunner)
  when you attach one. Those fees are in `total_fees` and `net_pnl`. Do
  not subtract a total of your own from `net_pnl` as well, or set
  `fee_rate=0` when you do.
- For live executors that forward exchange-side maker/taker flags,
  the field reflects whatever the venue reports.
