# LiveEngine

`LiveEngine` runs strategies on threads of their own. The `publish*()` calls put an event on a bus and return, unless the bus is full. Each strategy reads trades, books, bars and order events from four buses, on a thread per bus. For a host that runs strategies on the calling thread see [`Runner`](runner.md).

Lives at `include/lrvx/live/live_engine.h`.

```cpp
class LiveEngine final : public LiveHost
{
 public:
  LiveEngine();
  ~LiveEngine();

  void addStrategy(IStrategy& strategy, SignalPath::Observer onSignal = {});

  // From LiveHost.
  void start();
  void stop();

  void publishTrade(const TradeEvent& event);
  void publishBar(const BarEvent& event);
  std::optional<pool::Handle<BookUpdateEvent>> acquireBook();
  void publishBook(pool::Handle<BookUpdateEvent> event);

  void reportOrderEvent(const OrderEvent& event);
  void drain() const;
};
```

## Methods

| Method | Description |
|--------|-------------|
| `addStrategy` | Before `start()` or after `stop()`: throws `std::logic_error` in between, and when the buses have no room for another strategy. `onSignal` sees the signals of this strategy, on the thread that emitted them. |
| `start` | Starts the buses, then the executor, the recorder and the strategies. |
| `stop` | Stops the threads. Order events already reported are delivered; market data still queued is not. Call `drain()` first to have it handled. |
| `acquireBook` | An empty book event from the engine's pool. `nullopt` when every event of the pool is on the bus or held by a caller. |
| `publishBook` | Hands the filled event to the bus. |
| `reportOrderEvent` | What the venue reported about an order. The strategy hears of it after the market data published before this call. |
| `drain` | Returns once every strategy has handled everything published so far, including what its callbacks published in turn. |

The gates, the executor, positions and the market data recorder are described under [What every live host has](runner.md#what-every-live-host-has).

## Publishing a book

```cpp
if (auto book = engine.acquireBook())
{
  BookUpdate& update = (*book)->update;
  update.symbol = btc;
  update.type = BookUpdateType::SNAPSHOT;
  update.bids.push_back({Price::fromDouble(99.5), Quantity::fromDouble(2.0)});
  update.asks.push_back({Price::fromDouble(100.5), Quantity::fromDouble(1.0)});
  engine.publishBook(std::move(*book));
}
```

## Notes

* A strategy's callbacks for trades, books, bars and order events may run at the same time. `Strategy` serializes them per symbol; state shared between symbols needs a lock of its own.
* The gates and the executor are shared by all strategies and are called from their threads, so they must be thread-safe.
* `stop()`, then `start()` again is a new run with the same strategies. What happens when the two meet, on two threads or in a callback, is described under [`start()` and `stop()`](runner.md#start-and-stop).
* A destructor without `stop()` stops the threads, the recorder and the executor. Order events already reported are still delivered, and `stop()` of the strategies is not called.
* With the engine stopped, `reportOrderEvent()` delivers on the calling thread and the `publish*()` calls reach no strategy.
