# Multi-Exchange Trading

!!! info "C++ CEX layer"
    Multi-exchange aggregation, clock sync, and smart routing live in the C++ CEX coordination layer (`CompositeBookMatrix`, `ExchangeClockSync`, `OrderRouter`). Python has `CompositeBookMatrix`; clock sync and routing are C++ only. See [CEX reference](../reference/api/cex/index.md).

    A Python strategy subscribed to one name on two exchanges says which one it means: `self.market_buy(1.0, symbol="binance:BTCUSDT")`, or the `Symbol` itself. The bare name raises [`E_SYM_002`](../errors/E_SYM_002.md).

Set up trading across multiple exchanges with position aggregation and smart routing.

## Prerequisites

- Multiple exchange connectors configured
- SymbolRegistry with registered exchanges

The C++ of sections 1, 3, 4 and 5 is from [`cpp_multi_exchange.cpp`](https://github.com/lrvx/lrvx/blob/main/docs/examples/cpp_multi_exchange.cpp), a program that CI builds and runs:

```bash
cmake -B build -DLRVX_BUILD_DEMO=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build --target cpp_multi_exchange
./build/demo/cpp_multi_exchange
```

## 1. Register Exchanges and Symbols

```cpp
--8<-- "examples/cpp_multi_exchange.cpp:registry"
```

BTC on three exchanges is three symbols with three ids, and a connector publishes its books and fills under the id of its own exchange. `CompositeBookMatrix`, `AggregatedPositionTracker` and `OrderRouter` compare exchanges within one id, and they do not read the links that `mapEquivalentSymbols` makes. Books given to them under three ids are three instruments to them: the best bid over all exchanges is then the best bid of one.

So the instrument gets one id for these classes. Here it is the first symbol of its group:

```cpp
--8<-- "examples/cpp_multi_exchange.cpp:instrument"
```

On the way in, a book or a fill is moved from the exchange's symbol to that id. On the way out, an order is moved back to the symbol of the exchange it goes to. The next sections do this. The lookup takes the registry's shared lock, so a strategy with a tight latency budget can read the ids once at startup and keep them.

## 2. Set Up Clock Synchronization

```cpp
#include "lrvx/util/sync/exchange_clock_sync.h"

ExchangeClockSync<8> clockSync;

// Record timing samples from API calls
void onApiResponse(ExchangeId ex, int64_t localSend, int64_t serverTime, int64_t localRecv)
{
  clockSync.recordSample(ex, localSend, serverTime, localRecv);
}

// Convert exchange timestamp to local time
int64_t localTs = clockSync.toLocalTimeNs(binance, exchangeTimestamp);

// Check sync quality
if (clockSync.hasReliableSync(binance)) {
  auto est = clockSync.estimate(binance);
  // est.offsetNs, est.latencyNs, est.confidenceNs
}
```

## 3. Aggregate Order Books

```cpp
--8<-- "examples/cpp_multi_exchange.cpp:books"
```

Subscribe `InstrumentBooks` to the book bus in place of the matrix. Each event must name its exchange in `sourceExchange`; the matrix drops one that does not.

Then ask for the best prices by the instrument's id:

```cpp
--8<-- "examples/cpp_multi_exchange.cpp:quotes"
```

With Binance at 50000 / 50010, Bybit at 50100 / 50110 and Kraken at 49900 / 49910 this prints:

```text
Best bid: 50100 on Bybit
Best ask: 49910 on Kraken
Arbitrage: 190
```

The reads are lock-free. Price and quantity are independent atomics, so a reader may see a price from one update with the quantity from the next. Use them for signals and check again before acting.

## 4. Track Positions

```cpp
--8<-- "examples/cpp_multi_exchange.cpp:positions"
```

Subscribe `InstrumentFills` to the order execution bus. The exchange of a fill is the one its order's symbol is registered on.

Positions are read by the same id, for one exchange or for all of them:

```cpp
--8<-- "examples/cpp_multi_exchange.cpp:total"
```

After a buy of 1 at 49910 on Kraken and a sell of 0.3 at 50100 on Bybit:

```text
Position on Kraken: 1
Position on all exchanges: 0.7
PnL at 50200: 260
```

## 5. Configure Order Routing

The router sends through an `IRoutableExecutor` for each exchange. This one puts the exchange's own symbol into the order and hands it to the executor of the connector:

```cpp
--8<-- "examples/cpp_multi_exchange.cpp:orders"
```

```cpp
--8<-- "examples/cpp_multi_exchange.cpp:router"
```

To let the router pick by `LowestLatency`, give it the clock of section 2 with `router.setClockSync(&clockSync)`.

## 6. Track Split Orders

```cpp
#include "lrvx/execution/split_order_tracker.h"

SplitOrderTracker tracker;

// Split parent order across exchanges
OrderId parentId = 1000;
std::array<OrderId, 3> childIds = {1001, 1002, 1003};
Quantity totalQty = Quantity::fromDouble(10.0);  // 10 BTC total

tracker.registerSplit(parentId, childIds, totalQty.raw(), nowNs);

// Update on child events
tracker.onChildFill(1001, Quantity::fromDouble(4.0).raw());  // 4 BTC filled
tracker.onChildComplete(1001, true);

// Check status
auto* state = tracker.getState(parentId);
double fillRatio = state->fillRatio();  // 0.4
bool done = state->allDone();
```

## Routing Strategies

| Strategy | Description | Use Case |
|----------|-------------|----------|
| `BestPrice` | Route to exchange with best price | Default, maximize fill price |
| `LowestLatency` | Route to exchange with lowest RTT | Time-sensitive orders |
| `LargestSize` | Route to exchange with the largest size at its own best price | Large orders |
| `RoundRobin` | Distribute evenly | Load balancing |

## Error Handling

```cpp
auto err = router.route(symbol, side, price, qty, orderId);

switch (err) {
  case RoutingError::Success:
    break;
  case RoutingError::NoExecutor:
    // No executor registered or all disabled
    break;
  case RoutingError::ExchangeDisabled:
    // Disabled at the moment it was picked; otherwise the next best one is picked
    break;
  case RoutingError::NotSent:
    // The executor could not send it: the order is not at any exchange
    break;
}
```

## See Also

- [CEX Components](../reference/api/cex/index.md)
- [Custom Connector](custom-connector.md)
- [Backtest Guide](backtest.md)
