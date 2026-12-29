# CompositeBookMatrix

Thread-safe composite order book across multiple exchanges.

## Header

```cpp
#include "lrvx/book/composite_book_matrix.h"
```

## Synopsis

```cpp
template <size_t MaxExchanges = 4>
class CompositeBookMatrix : public IMarketDataSubscriber
{
public:
  struct BestQuote {
    int64_t priceRaw{0};
    int64_t qtyRaw{0};
    ExchangeId exchange{InvalidExchangeId};
    bool valid{false};
  };

  // ISubscriber interface
  SubscriberId id() const override;
  void setId(SubscriberId id) noexcept;

  // Writer thread (BookBus consumer)
  void onBookUpdate(const BookUpdateEvent& ev) override;

  // Reader thread (Strategy consumer) - lock-free
  BestQuote bestBid(SymbolId symbol) const noexcept;
  BestQuote bestAsk(SymbolId symbol) const noexcept;

  // Per-exchange queries
  BestQuote bidForExchange(SymbolId symbol, ExchangeId exchange) const noexcept;
  BestQuote askForExchange(SymbolId symbol, ExchangeId exchange) const noexcept;

  // Arbitrage detection
  bool hasArbitrageOpportunity(SymbolId symbol) const noexcept;
  int64_t spreadRaw(SymbolId symbol) const noexcept;

  // Staleness management
  void markStale(ExchangeId exchange, SymbolId symbol) noexcept;
  void markExchangeStale(ExchangeId exchange) noexcept;
  void checkStaleness(int64_t nowNs, int64_t thresholdNs) noexcept;
};
```

## Thread Safety

The CompositeBookMatrix uses atomic operations for thread-safe reads:

- **Writer thread**: `onBookUpdate()` applies the frame to the book of the exchange and publishes its best quote. The updates of one exchange must come from one thread, as they do from a `BookBus`
- **Reader threads**: `bestBid()`, `bestAsk()` use lock-free atomic loads. The price and the quantity are two loads, so a reader that runs into an update may get the price of one frame with the quantity of the next

```cpp
// Writer thread (BookBus consumer)
void onBookUpdate(const BookUpdateEvent& ev) {
  // ... apply the levels to the book of the exchange ...

  // Atomic publish with release semantics
  exState.bidPrice.store(best.priceRaw, std::memory_order_release);
  exState.bidQty.store(best.qtyRaw, std::memory_order_release);
  // ...
}

// Reader thread (Strategy consumer)
BestQuote bestBid(SymbolId symbol) const noexcept {
  // Atomic load with acquire semantics
  int64_t price = exState.bidPrice.load(std::memory_order_acquire);
  // ...
}
```

## Snapshots, deltas and top-of-book frames

The matrix publishes the best quote of each exchange and keeps the depth of each book behind it. `onBookUpdate()` applies a frame by its `BookUpdateEvent::update.type`:

- A **SNAPSHOT** is the whole book of that exchange. Both sides are replaced, and a side with no levels is empty: `bidForExchange` / `askForExchange` report it invalid. The levels may come in any order; from best to worst or from worst to best is the fast way.
- A **DELTA** lists the levels that changed. A level with a quantity takes that quantity, a level with quantity 0 ends, every other level stays. A new level behind the best one does not move the quote. When the best level ends, the next one becomes the quote, and when the last one ends, the side is empty. A side the delta does not mention stays as it was.
- A **TOP_OF_BOOK** frame is the exchange's complete word on the touch. Levels better than it are gone, an empty side means that side is empty, and the deeper levels stay for the deltas that follow. The touch itself stays only until the next `TOP_OF_BOOK`, unless a snapshot or a delta has that price too: a depth feed never reports the end of a level it did not show.

In a snapshot and in a delta the last mention of a price counts, and a quantity below zero ends a level like a zero does.

A delta only makes sense on top of the frames before it, and the matrix does not look at `seq` / `prevSeq`. After a reconnect or a lost frame feed it a new snapshot: until then a level whose end was lost stays in the book and may be the quote. `markStale()` hides the quotes of an exchange until its next frame and does not clear its book.

## Symbol capacity

The matrix has a place for symbols with an id below 256. An update of any other symbol is dropped and its quotes stay invalid. A debug build stops on an assertion instead, and a release build writes an error to the log for every such update. `SymbolRegistry` numbers symbols from one in the order they are registered, so register the symbols you need quotes for first.

## Usage

### Basic Setup

```cpp
CompositeBookMatrix<4> matrix;  // Support up to 4 exchanges

// Subscribe to BookBus
bookBus.subscribe(&matrix);
```

### Query Best Quotes

```cpp
auto bid = matrix.bestBid(symbol);
auto ask = matrix.bestAsk(symbol);

if (bid.valid && ask.valid) {
  std::cout << "Best bid: " << bid.priceRaw << " on exchange " << bid.exchange << "\n";
  std::cout << "Best ask: " << ask.priceRaw << " on exchange " << ask.exchange << "\n";
  std::cout << "Spread: " << (ask.priceRaw - bid.priceRaw) << "\n";
}
```

### Arbitrage Detection

```cpp
if (matrix.hasArbitrageOpportunity(symbol)) {
  auto bid = matrix.bestBid(symbol);
  auto ask = matrix.bestAsk(symbol);

  // bid.exchange != ask.exchange (different exchanges)
  // bid.priceRaw > ask.priceRaw (can buy low, sell high)

  int64_t profit = bid.priceRaw - ask.priceRaw;
  // Execute arbitrage...
}
```

### Staleness Management

```cpp
// Mark specific symbol on exchange as stale
matrix.markStale(exchangeId, symbol);

// Mark all symbols on exchange as stale (e.g., on disconnect)
matrix.markExchangeStale(exchangeId);

// Periodic staleness check based on time
matrix.checkStaleness(nowNs, staleThresholdNs);
```

## Performance

Updates are measured on an Apple M4 Pro, queries on an Intel Core i7, both in a release build.

| Operation | Complexity | Latency |
|-----------|------------|---------|
| onBookUpdate(), a delta of one level near the touch | O(levels in the frame) | ~8ns |
| onBookUpdate(), a delta of 4 levels in a book of 50 a side | O(levels in the frame × levels better than them) | ~30ns |
| onBookUpdate(), a snapshot of 50 levels a side in price order | O(levels in the frame) | ~100ns |
| onBookUpdate(), the same snapshot in no order | O(n log n) in the levels of the frame | ~770ns |
| bestBid() | O(MaxExchanges) | ~3-6ns |
| bestAsk() | O(MaxExchanges) | ~6-10ns |
| hasArbitrageOpportunity() | O(MaxExchanges) | ~11-16ns |
| markStale() | O(1) | <1ns |

## Cache Alignment

The per-exchange state is aligned to 64-byte cache lines to prevent false sharing:

```cpp
struct alignas(64) ExchangeBookState {
  std::atomic<int64_t> bidPrice{0};
  std::atomic<int64_t> bidQty{0};
  std::atomic<int64_t> askPrice{0};
  std::atomic<int64_t> askQty{0};
  std::atomic<int64_t> lastUpdateNs{0};
  std::atomic<bool> stale{true};
  std::unique_ptr<Depth> depth;  // read and written by the writer thread only
};
```

## See Also

- [AggregatedPositionTracker](aggregated_position_tracker.md) - Thread-safe position tracking
- [OrderRouter](order_router.md) - Smart order routing using CompositeBookMatrix
