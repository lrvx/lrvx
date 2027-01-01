# Cross-Exchange Coordination (CEX)

Components for multi-exchange trading on centralized exchanges.

## Overview

The CEX module provides building blocks for:

- **Multi-exchange book aggregation** - CompositeBookMatrix provides atomic, thread-safe top-of-book across exchanges
- **Cross-exchange arbitrage detection** - Identify when bid on one exchange exceeds ask on another
- **Aggregated position tracking** - Track positions across exchanges with lock-free reads
- **Clock synchronization** - RTT-based offset estimation with EMA smoothing
- **Smart order routing** - Route orders based on best price, lowest latency, or custom strategies
- **Split order tracking** - Track parent-child order relationships

## Design Principles

- **Zero allocations** on hot paths
- **No `std::variant`** - 17-20% slower than tag+switch dispatch
- **`std::expected` used sparingly** - the only occurrence in `include/` is `validateSymbolScale()` on the symbol-registration path
- **Fixed-size containers** where possible
- **Thread-safe atomic reads** for multi-consumer EventBus architecture

## Components

| Component | Description |
|-----------|-------------|
| [ExchangeInfo](exchange_info.md) | Exchange metadata with fixed-size name |
| [ExchangeClockSync](exchange_clock_sync.md) | RTT-based clock synchronization |
| [CompositeBookMatrix](composite_book_matrix.md) | Thread-safe multi-exchange order book |
| [AggregatedPositionTracker](aggregated_position_tracker.md) | Thread-safe position aggregation |
| [SplitOrderTracker](split_order_tracker.md) | Parent-child order tracking |
| [OrderRouter](order_router.md) | Smart order routing |

## Quick Start

```cpp
#include "lrvx/book/composite_book_matrix.h"
#include "lrvx/position/aggregated_position_tracker.h"
#include "lrvx/execution/order_router.h"
#include "lrvx/util/sync/exchange_clock_sync.h"

// 1. Set up exchanges
SymbolRegistry registry;
ExchangeId binance = registry.registerExchange("Binance");
ExchangeId bybit = registry.registerExchange("Bybit");

// 2. Register the symbols of each exchange and link them
SymbolId btcBinance = registry.registerSymbol(binance, "BTCUSDT");
SymbolId btcBybit = registry.registerSymbol(bybit, "BTCUSDT");
std::array<SymbolId, 2> group = {btcBinance, btcBybit};
registry.mapEquivalentSymbols(group);

// The id the classes below know the instrument by, whatever the exchange
SymbolId btc = group[0];

// 3. Set up composite book (thread-safe)
CompositeBookMatrix<4> matrix;
// ... pass it the books of both exchanges with update.symbol = btc

// 4. Check for arbitrage
if (matrix.hasArbitrageOpportunity(btc)) {
    auto bid = matrix.bestBid(btc);
    auto ask = matrix.bestAsk(btc);
    // bid.exchange != ask.exchange and bid.priceRaw > ask.priceRaw
}

// 5. Track aggregated positions
AggregatedPositionTracker<4> positions;
// ... onFill(exchange, btc, signed quantity, price) for the fills of both
auto total = positions.totalPosition(btc);  // Lock-free read

// 6. Route orders
OrderRouter<4> router;
router.registerExecutor(binance, &toBinance);  // IRoutableExecutor: sends btc as btcBinance
router.registerExecutor(bybit, &toBybit);      // and this one as btcBybit
router.setCompositeBook(&matrix);
router.setRoutingStrategy(RoutingStrategy::BestPrice);
router.route(btc, Side::BUY, price, quantity, orderId);
```

!!! warning "One id for one instrument"
    `CompositeBookMatrix`, `AggregatedPositionTracker` and `OrderRouter` compare exchanges within one `SymbolId`. The registry gives each exchange's symbol an id of its own, connectors publish under that id, and these classes do not read the links of `mapEquivalentSymbols`. Move books and fills to the instrument's id before passing them in, and orders back to the exchange's symbol on the way out. [Multi-Exchange Trading](../../../how-to/multi-exchange-trading.md) has the code for both directions.

## Thread Safety Model

The CEX components are designed for the EventBus multi-consumer architecture where each consumer runs in its own thread:

```
BookBus Consumer Thread          Strategy Consumer Thread
        │                                  │
        ▼                                  ▼
CompositeBookMatrix.onBookUpdate()   CompositeBookMatrix.bestBid()
        │                                  │
        ▼                                  ▼
   Atomic store (release)            Atomic load (acquire)
```

| Component | Writer Thread | Reader Thread | Mechanism |
|-----------|---------------|---------------|----------|
| CompositeBookMatrix | BookBus consumer | Strategy consumer | Atomic top-of-book |
| AggregatedPositionTracker | ExecutionBus consumer | Strategy consumer | Atomic position snapshot |
| ExchangeClockSync | Connector thread | OrderRouter | Single writer, atomic reads |
| SplitOrderTracker | Single thread only | Single thread only | No atomics needed |
| OrderRouter | Control thread (registerExecutor / setEnabled) | Strategy thread | Atomic executor table and enabled flags; atomic round-robin cursor |

## Performance

Benchmark results (Intel Core i7, Release build):

| Operation | Latency | Throughput |
|-----------|---------|------------|
| CompositeBookMatrix.bestBid() (4 exchanges) | ~6ns | 160M/s |
| PositionTracker.position() (single exchange) | ~3ns | 390M/s |
| PositionTracker.totalPosition() (8 exchanges) | ~7ns | 144M/s |
| ClockSync.toLocalTimeNs() | <1ns | 10G/s |
| Atomic load (baseline) | ~0.1ns | 7.8G/s |

## Demo

Run the CEX demo to see all components in action:

```bash
./build/demo/cex_demo
```

The demo demonstrates:
1. Exchange registration and symbol equivalence
2. Clock synchronization with multiple exchanges
3. Composite order book with arbitrage detection
4. Aggregated position tracking
5. Smart order routing with failover
6. Split order tracking
7. Arbitrage detection and execution
