# L3OrderBook
`L3OrderBook` is an exception free, fixed capacity, level 3 order book, designed for HFT systems and simulation. 
It tracks individual resting orders (order ID, price, quantity, side), maintains time-price FIFO ordering at each price level, 
and provides efficient access to order-level and price-level inquiries. 

The implementation uses preallocated flat hash maps, intrusive doubly linked lists for FIFO ordering, and supports explicit lifecycle boundaries via snapshots. 
```
template <std::size_t MaxOrders = 8192>
class L3OrderBook
{
 public:
  L3OrderBook(); 

  OrderStatus addOrder(OrderId id, Price price, Quantity quantity, Side side) noexcept; 
 
  OrderStatus removeOrder(OrderId id) noexcept;

  OrderStatus modifyOrder(OrderId id, Quantity newQty) noexcept;

  std::optional<Price> bestBid() noexcept;

  std::optional<Price> bestAsk() noexcept;

  Quantity bidAtPrice(Price price) const noexcept;

  Quantity askAtPrice(Price price) const noexcept;

  [[nodiscard]] OrderStatus buildFromSnapshot(const L3Snapshot& snap) noexcept;

  L3Snapshot exportSnapshot() const;
};
```
## Purpose
Maintain full-depth, order-level (L3) view of the market: 
- Track which orders exits 
- At which prices
- On which sides 
- With what quantity
- And in FIFO time order per price level 

## Design Invariants
1) Fixed capacity (`MaxOrders`)
2) Zero dynamic allocation after construction
3) Exception-free
4) Deterministic memory layout
5) Time–price FIFO within each price level
6) Explicit lifecycle boundaries via snapshots

## OrderStatus Contract 
All mutating operations return an `OrderStatus` describing the outcome: 
```
enum class OrderStatus : uint8_t
{
  Ok,         // Operation succeeded
  NoCapacity, // The order or the snapshot does not fit in MaxOrders
  NotFound,   // OrderId not present
  Extant      // Duplicate OrderId on add
};
```
Semantic Paths 
| Operation     | Status Meaning                                |
| ------------- | --------------------------------------------- |
| `addOrder`    | `Extant` if OrderId already exists            |
| `addOrder`    | `NoCapacity` if `MaxOrders` orders are resting |
| `addOrder`    | `Ok` on successful order insertion            |
| `removeOrder` | `NotFound` if OrderId does not exist          |
| `removeOrder` | `Ok` on successful order removal              |
| `modifyOrder` | `NotFound` if OrderId does not exist          |
| `modifyOrder` | `Ok` on successful order quantity update      |
| `buildFromSnapshot` | `NoCapacity` if the snapshot has more than `MaxOrders` entries |
| `buildFromSnapshot` | `Ok` on successful rebuild |

No mutating operation leaves the book in a partially mutated state. All operations either succeed or inflict no state change. 

## Responsibilities 
| Aspect         | Description                                                           |
| -------------- | --------------------------------------------------------------------- |
| Input          | Explicit order-level events (`add`, `remove`, `modify`)               |
| Order Tracking | Individual orders indexed by `OrderId`                                |
| Price Levels   | Aggregated quantity per price for compatibility with L2-style queries |
| FIFO Ordering  | Intrusive doubly linked lists per price level                         |
| Queries        | `bestBid`, `bestAsk`, `bidAtPrice`, `askAtPrice`                      |
| Lifecycle      | Snapshot export and rebuild for session boundaries                    |

## Storage Model 
### Orders 
- Stored in a preallocated array
- Free slots managed through intrusive freelist
- Indexed by OrderId using a flat hash map 

### Price Levels
- Separate preallocated bid / ask arrays
- Each level owns a FIFO list of orders 
- Levels indexed by price using a flat hash map 

### Hashing 
- Linear probing, tables at most half full 
- An erase moves later entries of the run back into the gap, so it leaves no tombstones 
- Probe chains depend on the orders resting now, not on how many have come and gone 

## Snapshot Contract 
Represents an authoritative, point-in-time view of all resting orders in a Level-3 order book.
This structure is intentionally a plain data container with no behavior.
It exists to define the minimal information required to rebuild an L3OrderBook from a clean state (e.g. on startup, recovery, replay, or session boundary).
Snapshots are produced by upstream systems (exchange feeds, replay engines, simulators, or checkpoint loaders) and are consumed by L3OrderBook via buildFromSnapshot(...).
Snapshot creation is not part of the L3OrderBook hot path and is expected to occur infrequently. Use of std::vector is intentional.
```
struct OrderSnapshot
{
  OrderId id{};
  Price price{};
  Quantity quantity{};
  Side side{};
};

struct L3Snapshot
{
  std::vector<OrderSnapshot> orders_;
};
```
`exportSnapshot()`
- Walks all active price levels
- Emits one entry per live order
- FIFO order preserved per price level
- Snapshot is NOT latency-sensitive
- May allocate 

`buildFromSnapshot(...)`
- Returns `NoCapacity` for a snapshot with more than `MaxOrders` entries, repeated ids included, and leaves the book as it is
- Otherwise clears all internal state and returns `Ok`
- Replays snapshot orders via addOrder, so a repeated id keeps its first order
- Rebuilds:
- order indices
- price indices
- FIFO links
- cached best bid / ask

This operation is intended for:
- exchange snapshot replay
- backtest session resets
- simulation boundaries

## Best-price cache

`bestBid()` and `bestAsk()` answer from a cached level index when one is warm.
Removing the last order at the cached level drops the cache, and it is rebuilt
lazily on the next read rather than claimed by whatever price is added next.
A batch of L3 events that removes the touch and then adds a worse level, with
no read in between, still reports the best price actually resting in the book.
Both methods are non-`const` for this reason.

## Final Word on Performance 
- Hot-path operation (add, remove, modify) are allocation free 
- The cost of an operation does not grow with the number of orders the book has seen, so a book can follow a feed for as long as it runs without a rebuild 

