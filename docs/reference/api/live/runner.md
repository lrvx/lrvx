# Runner

`Runner` runs strategies on the thread that feeds it: every `on*()` call returns once the strategies have handled the event. Use it with a connector that delivers from one thread, for paper trading, or to drive a strategy by hand. [`LiveEngine`](live_engine.md) gives each strategy threads of its own instead.

Lives at `include/lrvx/live/runner.h`.

```cpp
class Runner final : public LiveHost
{
 public:
  explicit Runner(SignalPath::Observer onSignal = {});

  void addStrategy(IStrategy& strategy);

  // From LiveHost.
  void start();
  void stop();

  void onTrade(const TradeEvent& event);
  void onBookUpdate(const BookUpdateEvent& event);
  void onBar(const BarEvent& event);
  void onOrderEvent(const OrderEvent& event);
};
```

`onSignal` sees every signal of every strategy that passed the gates. It may be empty when an executor works the orders.

## Example

```cpp
#include "lrvx/live/runner.h"

class BuyTheDip : public Strategy
{
 public:
  using Strategy::Strategy;

  void onSymbolTrade(SymbolContext&, const TradeEvent& ev) override
  {
    if (ev.trade.price < Price::fromDouble(100.0) && position(ev.trade.symbol).raw() == 0)
    {
      emitMarketBuy(ev.trade.symbol, Quantity::fromDouble(1.0));
    }
  }
};

void run(const SymbolRegistry& registry, SymbolId btc)
{
  BuyTheDip strategy(1, btc, registry);
  Runner runner([](const Signal& signal) { /* place the order */ });
  runner.addStrategy(strategy);
  runner.signals().setRiskManager([](const Signal& signal)
                                  { return signal.quantity <= Quantity::fromDouble(5.0); });
  runner.start();

  TradeEvent trade{};
  trade.trade.symbol = btc;
  trade.trade.price = Price::fromDouble(99.5);
  trade.trade.quantity = Quantity::fromDouble(0.1);
  runner.onTrade(trade);

  runner.stop();
}
```

## What every live host has

`Runner` and `LiveEngine` share a base class, `LiveHost` (`include/lrvx/live/live_host.h`):

| Method | Description |
|--------|-------------|
| `start()`, `stop()` | Begin and end a run: see [below](#start-and-stop). |
| `signals()` | The [`SignalPath`](signal_path.md): gates, executor, observers, trace recorder. |
| `setMarketDataRecorder(recorder)` | Attaches an `IMarketDataRecorder`, or detaches it with `nullptr`. |
| `seedPosition(strategy, symbol, position, avgEntry)` | The position the account already has when the host starts. Throws `std::invalid_argument` for a strategy that is not attached or already holds something of the symbol. |
| `correctPosition(strategy, symbol, position, avgEntry)` | The position of the account takes the place of the one the strategy holds, after a time in which fills were not reported. The realized PnL stays. With an `avgEntry` of zero, a position of the same side keeps its entry. Throws `std::invalid_argument` for a strategy that is not attached. |
| `positionsOf(strategy)` | The strategy's own position tracker, `nullptr` for a strategy that is not attached. |
| `orderClosed(orderId)` | The order is no longer at the venue: a later Modify of it is refused. |

### start() and stop()

`start()` starts the executor, then the recorder, then the strategies. `stop()` goes in reverse. A strategy can place an order from its `start()` and cancel its orders from its `stop()`: the executor is running both times.

A second `start()` or `stop()` in a row changes nothing. The two may also meet, on two threads or because a callback calls one of them:

| Called | While | What happens |
|--------|-------|--------------|
| `start()` | `stop()` is in progress | Throws `std::logic_error`. Call it once `stop()` has returned. |
| `stop()` | another `stop()` is in progress | Returns at once. |
| `stop()` | `start()` is in progress | Returns at once. That `start()` starts the remaining strategies, then stops the host before it returns. |

`start()` does not wait for the `stop()` in progress: that one may be waiting for the callback `start()` was called from.

An exception from a strategy's `start()` leaves the host running, with that strategy and those after it not started: call `stop()`.

### Order events

Report what the venue says about an order with `onOrderEvent()` (`reportOrderEvent()` of `LiveEngine`). An order id is `(subscriber id << 32) + n`, so the event goes to the strategy that issued the order. That strategy's position counts the fill before the strategy hears of it. The second leg of an OCO belongs to the strategy of the first leg, also when its fill arrives after the strategy cancelled the pair. An order that no attached strategy issued, such as one placed by hand, is heard by every strategy and counted by no position.

A spot venue may take its fee out of the coin bought. The event of such a fill has it in `baseFee`, and the position changes by `fillQty` less `baseFee`. What is left after a sale and is less than one step of the symbol counts as 0. The step is the one the venue has reported, or else the `lotSize` of the registry; where neither is known, the rest stays. The position after an order does not depend on how many fills the order had, and the realized PnL does not either, with one exception. What a part of a sale has left, and counted as 0, is sold with the next part of the same order, at its entry price. The exception is an order that closes the position or turns it over and has a fee in the coin itself: the PnL of its parts and of one fill can differ by up to that fee times the move of the price. A rebate in the coin (`baseFee` below 0) is added, but not by the sale that closes the position: that leaves 0, and the rebate stays in the account only. An event that brings nothing but a fee (`isFeeAlone()`) changes the position, and `onOrderEvent()` of the strategy is not called for it. The entry price stays, unless the fee turns the position over or makes one: then it is the `fillPrice` of the event, or the entry price of before where the event has none.

A reported status alone does not take the order off the host's record. Call `orderClosed()` for that.

### Refused orders

An order that a gate refuses, or that the executor has no call for, never reaches the venue. The strategy that sent it hears so in `onOrderEvent()`, as it would of a refusal by the venue:

| Refused | `status` | The order in the event |
|---------|----------|------------------------|
| A new order | `REJECTED` | `order`, as it was sent. For an OCO, its first leg. |
| A Modify of an order on record | `REPLACE_REJECTED` | `order` as it still works, `newOrder` as it would have become. |

`rejectReason` is the token of what refused it: `kill_switch`, `order_validator`, `risk_manager` or `unsupported_by_executor`. No event follows a refused cancel, a refused liquidity signal or a Modify of an order that is not on record; those go to the [refusal handler](signal_path.md#refusals) only.

The event never comes inside the emit. It comes after the callback that sent the order has returned:

| | `Runner` | `LiveEngine` |
|---|---|---|
| Sent from a callback | Before the call that feeds the event, such as `onTrade()`, returns | On the strategy's order-event thread |
| Sent from outside a callback | With the next event of any kind | The same, at once |
| Sent from the event of another refused order | With the next event of any kind | With the next event of any kind |
| Sent from the strategy's `start()` | Before `start()` of the host returns | The same |
| Sent from the strategy's `stop()` | Once every strategy has stopped, while the executor still runs | The same |

So a strategy that sends every refused order again is refused once for each event, and does not loop.

### Market data recorder

```cpp
class IMarketDataRecorder : public ISubsystem
{
 public:
  virtual void onTrade(const TradeEvent& event, UnixNanos received) {}
  virtual void onBookUpdate(const BookUpdateEvent& event, UnixNanos received) {}
};
```

Sees every trade and book event the host is fed, on the thread that feeds it. `Runner` calls it after the strategies.

`received` is the wall clock when the host was fed the event, read before the strategies see it and before a wait for room on the bus. `BinaryLogRecorderHook` attached from Python writes it to the tape as [`recv_ts_ns`](../../../spec/lrvx.md#receive-time). A host without a recorder does not read the clock.

## Notes

* `addStrategy()` throws `std::logic_error` from the moment `start()` is called until `stop()` has returned.
* The host does not own its strategies. They must live until it is stopped or destroyed, and must not emit or read a position once it is destroyed.
* Two strategies with the same subscriber id would issue the same order ids: the second one is refused with `std::invalid_argument`.
* A recorder or an executor attached while the host runs is started at once; the one it replaces is stopped. Attaching the one that is there already changes nothing.
* A host destroyed without `stop()` stops the recorder and the executor, but not the strategies.
