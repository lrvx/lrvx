# Hot-reload a strategy without dropping connections

Strategy logic changes more often than the engine does. A typical session: the engine boots, opens a WebSocket to the exchange, subscribes to a few symbols, and starts dispatching trades to a strategy. Half an hour in you want to tweak a parameter or swap to a different model. The naive path is to stop the engine, edit, restart. That tears down the WebSocket, drops in-flight orders, and depending on the exchange may take 30 seconds to come back.

`Runner.replace_strategy(index, new_strategy)` swaps the strategy while the runner goes on. The bus subscriptions, the executor, the connector session and the working orders all stay intact. The old strategy gets `on_stop`, the new one gets `on_start`, and no market data is lost in between.

## Lifecycle

The engine keeps the subscriptions, the orders and the positions in a slot of its own, and your strategy object sits in that slot. `replace_strategy` changes the object, on the thread that calls it, in this order:

1. `on_stop` of the old strategy, the last chance to save its state.
2. The new strategy takes the slot.
3. `on_start` of the new strategy, the usual place to seed indicators from a saved snapshot.

What other threads bring in the meantime:

| | From the start of `on_stop` to the end of `on_start` |
|---|---|
| Trades, books, tops, bars | Kept, and handed to the new strategy after its `on_start`, in the order they came. Neither strategy sees them earlier |
| Order events and fills (`on_order_event`) | Delivered at once, to the strategy that holds the slot at that moment. An `on_stop` that closes the position can wait for the fill |

The kept events are delivered on a thread of the runner, not on the thread that called `replace_strategy`. The orders the strategy places from those handlers reach `on_signal` and the executor on that thread too. New events line up behind them, so the order holds; the thread that brings the next one waits for the delivery, a second at most.

The `ctx` a kept event comes with is the one of the moment the event arrived. `self.ctx()`, `self.position()` and `self.last_price()` answer with the current state.

`drain()` also waits for the kept events. `stop()` from another thread waits until the swap is over, drops the events that are still waiting, and then calls `on_stop` of the new strategy, which is the last callback. So an `on_stop` or `on_start` that waits for the thread that called `stop()` never ends.

While the runner is stopped, before `start()` or after `stop()`, `replace_strategy` only changes the object. Neither `on_stop` nor `on_start` is called then, and the next `start()` calls `on_start` of the strategy that is in the slot.

A market-data handler of the old strategy that was already running when the swap began runs to its end, possibly at the same time as `on_stop`. A second `replace_strategy` of the same slot from another thread, while the first is not over, raises [`E_VAL_002`](../errors/E_VAL_002.md). So does one from the `on_stop` of the strategy that is being replaced: the slot goes to the strategy of the first call.

## State carry-over

The engine does not migrate state for you. If your new strategy needs to pick up where the old one left off, persist what you need in `on_stop` and reload in `on_start`:

```python
import json
from pathlib import Path

SNAPSHOT = Path("/tmp/strategy_state.json")

class EmaStrategy(lrvx.Strategy):
    def __init__(self, symbols, fast, slow):
        super().__init__(symbols)
        self.fast, self.slow = fast, slow
        self.prices = []

    def on_trade(self, ctx, trade):
        self.prices.append(trade.price)
        # ... the signal of the strategy ...

    def on_stop(self):
        SNAPSHOT.write_text(json.dumps({"prices": list(self.prices)}))

    def on_start(self):
        if SNAPSHOT.exists():
            self.prices = list(json.loads(SNAPSHOT.read_text())["prices"])

runner.replace_strategy(0, EmaStrategy([sym], fast=12, slow=26))
```

The shape of the snapshot is your call. Pickle, JSON, msgpack, a binary buffer, whatever fits. The engine is not opinionated. It guarantees that `on_stop` has finished before `on_start` is called, and that the new strategy sees no market data before its `on_start` has finished, with `threaded=True` as well. An order event can come earlier: load the snapshot in the constructor if `on_fill` or `on_order_update` needs it.

## What it does not do

- **Cancel orders.** Working orders and the position stay with the slot. The new strategy reads the position from `self.position()` and gets the events of the orders the old one placed. Cancel in `on_stop` what the new strategy must not inherit.
- **Replay the past.** Only the events that came during the swap are handed over. If the new strategy needs to "see" the last hour of trades to warm up its indicators, run a brief replay through it before swapping it in.
- **Change the symbols.** The slot hears the symbols of its first strategy. A strategy with other symbols, more or fewer, raises [`E_VAL_002`](../errors/E_VAL_002.md), and the old one stays in place; their order does not matter. To add symbols, stop the runner, add a second strategy for them and start it again. To drop some, build a new runner.

## When to reach for it

- A parameter sweep where each iteration runs against live trades for a few minutes.
- An A/B test between two model variants, kept symmetrical by sharing the connector session.
- A bug fix shipped without a maintenance window.

## When to skip it

- Cold starts. If you can afford a 30-second drop and you already have `on_start` warmup logic, restarting is simpler.
- Symbol-set changes. `replace_strategy` refuses them, see above.

## See also

- [Strategy classes](strategy-classes.md). The Strategy model the swap operates on.
- [Reproducibility bundles](reproducibility-bundles.md). Pin the swap point with a tape so you can replay the before / after deterministically.
