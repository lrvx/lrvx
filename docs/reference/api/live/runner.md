# Runner

`Runner` runs strategies on the thread that feeds it: every `on*()` call returns once the strategies have handled the event. Use it with a connector that delivers from one thread, for paper trading, or to drive a strategy by hand. [`LiveEngine`](live_engine.md) gives each strategy threads of its own instead.

Lives at `include/lrvx/live/runner.h`.

```cpp
class Runner final : public LiveHost
{
 public:
  explicit Runner(SignalPath::Observer onSignal = {});

  void addStrategy(IStrategy& strategy);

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
| `signals()` | The [`SignalPath`](signal_path.md): gates, executor, observers, trace recorder. |
| `setMarketDataRecorder(recorder)` | Attaches an `IMarketDataRecorder`, or detaches it with `nullptr`. |
| `seedPosition(strategy, symbol, position, avgEntry)` | The position the account already has when the host starts. Throws `std::invalid_argument` for a strategy that is not attached or already holds something of the symbol. |
| `positionsOf(strategy)` | The strategy's own position tracker, `nullptr` for a strategy that is not attached. |
| `orderClosed(orderId)` | The order is no longer at the venue: a later Modify of it is refused. |

### Order events

Report what the venue says about an order with `onOrderEvent()` (`reportOrderEvent()` of `LiveEngine`). An order id is `(subscriber id << 32) + n`, so the event goes to the strategy that issued the order. That strategy's position counts the fill before the strategy hears of it. The second leg of an OCO belongs to the strategy of the first leg, also when its fill arrives after the strategy cancelled the pair. An order that no attached strategy issued, such as one placed by hand, is heard by every strategy and counted by no position.

A reported status alone does not take the order off the host's record. Call `orderClosed()` for that.

### Market data recorder

```cpp
class IMarketDataRecorder : public ISubsystem
{
 public:
  virtual void onTrade(const TradeEvent& event) {}
  virtual void onBookUpdate(const BookUpdateEvent& event) {}
};
```

Sees every trade and book event the host is fed, on the thread that feeds it. `Runner` calls it after the strategies.

## Notes

* `addStrategy()` throws `std::logic_error` between `start()` and `stop()`.
* The host does not own its strategies. They must live until it is stopped or destroyed, and must not emit or read a position once it is destroyed.
* Two strategies with the same subscriber id would issue the same order ids: the second one is refused with `std::invalid_argument`.
* `start()` starts the executor, then the recorder, then the strategies. `stop()` goes in reverse. A strategy can place an order from its `start()` and cancel its orders from its `stop()`: the executor is running both times. A second `start()` or `stop()` in a row changes nothing.
* A recorder or an executor attached while the host runs is started at once; the one it replaces is stopped. Attaching the one that is there already changes nothing.
* A host destroyed without `stop()` stops the recorder and the executor, but not the strategies.
