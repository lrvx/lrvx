# Memory Model

!!! info "Internals — for context only"
    This page explains how the C++ engine avoids heap allocation on the hot path. Bindings (Python, Node.js, Codon) inherit this behaviour automatically — there's no per-language API to manage pools. Read this if you care about the latency story; skip if you just want to ship a strategy.

Zero-allocation event delivery in lrvx.

## The Problem

Dynamic memory allocation is slow and unpredictable:

```cpp
// This allocates memory — bad in hot path
auto event = std::make_shared<TradeEvent>();
tradeBus.publish(event);
```

Each allocation:

- May trigger system calls
- Causes unpredictable latency
- Fragments the heap
- Increases cache misses

## lrvx's Solution

lrvx eliminates allocations in the hot path through:

1. **Pre-allocated ring buffers** — Events stored directly in `EventBus`
2. **Object pools** — Reusable event objects for large events
3. **Reference counting** — Automatic lifetime management without smart pointer overhead

## Small Events: Direct Storage

For small events like `TradeEvent`, the Disruptor stores them directly:

```cpp
// EventBus internal storage
std::array<Storage, CapacityPow2> _storage{};

// Publishing: placement new directly into ring buffer
::new (slot_ptr(idx)) Event(std::forward<Ev>(ev));
```

No allocation happens — the event is copied into pre-allocated storage.

## Large Events: Object Pools

For large events like `BookUpdateEvent` (contains vectors of bid/ask levels), lrvx uses pools:

```cpp
// Pool pre-allocates N objects at startup. N must exceed the bus capacity
// (see "Sizing Pools" below), which makes the pool too big for the stack.
auto bookPool = std::make_unique<
    pool::Pool<BookUpdateEvent, config::DEFAULT_CONNECTOR_POOL_CAPACITY>>();

// Acquire returns std::optional<Handle>; the Handle is a reference-counted
// smart pointer
auto handle = bookPool->acquire();
if (handle) {
  (*handle)->update.symbol = symbolId;
  (*handle)->update.bids = {...};

  // Publish the handle, not the event
  bookBus.publish(std::move(*handle));
}
```

### Pool Design

```
┌──────────────────────────────────────────────────────────────┐
│                         Pool<T, N>                           │
├──────────────────────────────────────────────────────────────┤
│  Pre-allocated slots: [T] [T] [T] [T] [T] [T] ... [T]       │
│                                                              │
│  Free queue: → [ptr] → [ptr] → [ptr] →                      │
│                                                              │
│  acquire(): pop from free queue, return Handle<T>           │
│  release(): push back to free queue                         │
└──────────────────────────────────────────────────────────────┘
```

Key properties:

- All objects allocated at pool construction
- `acquire()` is O(1) — pops from lock-free queue
- `release()` is O(1) — pushes back
- No heap allocation during operation

### The Handle Class

`pool::Handle<T>` is a reference-counted smart pointer:

```cpp
template <typename T>
class Handle {
  T* _ptr;

  // Copy: increment ref count
  Handle(const Handle& other) : _ptr(other._ptr) {
    retain(_ptr);
  }

  // Move: transfer ownership
  Handle(Handle&& other) : _ptr(other._ptr) {
    other._ptr = nullptr;
  }

  // Destructor: decrement ref count, maybe return to pool
  ~Handle() {
    if (_ptr && _ptr->release()) {
      _ptr->releaseToPool();  // Returns to pool when refcount hits 0
    }
  }
};
```

Benefits:

- Automatic lifetime management
- Can be safely copied to multiple consumers
- Returns to pool when last reference dies
- No `shared_ptr` overhead (no control block allocation)

### PoolableBase

Events that use pools inherit from `PoolableBase`:

```cpp
struct BookUpdateEvent : public pool::PoolableBase<BookUpdateEvent> {
  BookUpdate update;

  void clear() {
    update.bids.clear();
    update.asks.clear();
    // ... reset other fields
  }
};
```

The `clear()` method resets the object for reuse.

## Event Flow with Pools

```mermaid
sequenceDiagram
    participant Pool
    participant Conn as Connector
    participant Bus as EventBus
    participant Cons as Consumer

    Note over Pool: Pre-allocated objects

    Conn->>Pool: acquire()
    Pool-->>Conn: Handle (refcount=1)

    Note over Conn: Populate event data

    Conn->>Bus: publish(move(handle))
    Note over Bus: refcount=1

    Bus->>Cons: dispatch(handle)
    Note over Cons: refcount=2 (copied)

    Cons-->>Bus: callback returns
    Note over Bus: refcount=1

    Bus->>Bus: slot reclaimed
    Note over Bus: refcount=0

    Bus->>Pool: releaseToPool()
    Note over Pool: Object ready for reuse
```

**Text representation:**
```
Pool → Connector (acquire) → EventBus (publish) → Consumer (dispatch) → Pool (release)
```

## PMR (Polymorphic Memory Resources)

For events with variable-size data (like vectors), lrvx uses PMR:

```cpp
// In Pool constructor
std::array<std::byte, 128 * 1024> _buffer;         // Stack buffer
std::pmr::monotonic_buffer_resource _arena;        // Fast bump allocator
std::pmr::unsynchronized_pool_resource _pool;      // Pool allocator
```

When `BookUpdateEvent` allocates vectors for bids/asks:

1. Memory comes from the pre-allocated buffer
2. `monotonic_buffer_resource` provides fast bump-pointer allocation
3. No system calls, no heap fragmentation

## RefCountable Interface

```cpp
class RefCountable {
protected:
  std::atomic<uint32_t> _refCount{0};

public:
  void retain() noexcept {
    _refCount.fetch_add(1, std::memory_order_relaxed);
  }

  // Returns true when this was the last reference.
  bool release() noexcept {
    auto prev = _refCount.fetch_sub(1, std::memory_order_acq_rel);
    if (prev == 0) [[unlikely]] {
      std::abort();   // release on a zero refcount is a bug, not a no-op
    }
    return prev == 1;
  }

  void resetRefCount(uint32_t value = 0) noexcept {
    _refCount.store(value, std::memory_order_relaxed);
  }

  uint32_t refCount() const noexcept {
    return _refCount.load(std::memory_order_relaxed);
  }
};
```

The counter starts at **0**, not 1 — the pool sets it explicitly via
`resetRefCount(n)` when it hands an object out. `release()` on a
zero refcount calls `std::abort()` rather than wrapping around, so a
double-release fails loudly instead of corrupting the pool.

Atomic operations ensure thread safety across bus consumers.

## Best Practices

### Do

```cpp
// Acquire from pool, move into bus
if (auto handle = bookPool->acquire()) {
  (*handle)->update = buildUpdate();
  bookBus.publish(std::move(*handle));
} else {
  // Pool exhausted: log a warning, skip the event, or use a fallback
}
```

### Don't

```cpp
// Don't hold handles longer than necessary
pool::Handle<BookUpdateEvent> cachedHandle;  // Bad: blocks pool slot

// Don't allocate in callbacks
void onTrade(const TradeEvent& ev) {
  auto data = std::make_unique<BigData>();  // Bad: allocation in hot path
}

// Don't store event pointers
void onBookUpdate(const BookUpdateEvent& ev) {
  _cachedEvent = &ev;  // Bad: event will be recycled
}
```

## Sizing Pools

A pool that feeds an `EventBus` must hold more events than the bus has slots:

```cpp
// 8191 events for the default bus of 4096 slots
auto bookPool = std::make_unique<
    pool::Pool<BookUpdateEvent, config::DEFAULT_CONNECTOR_POOL_CAPACITY>>();
```

The size does not depend on how fast the consumers are. The bus keeps its reference to an event until the slot is written again, one full turn of the ring later. A pool no larger than the ring is empty before the first slot comes round, and nothing is ever returned to it. Handles you keep outside the bus come on top.

Signs your pool is too small:

- `acquire()` returns `nullopt`, and `exhaustionCount()` grows
- Consumers get as many events as the pool holds, then nothing

## Memory Layout

lrvx optimizes for cache efficiency:

```cpp
// Cache-line aligned atomics
alignas(64) std::atomic<int64_t> _next{-1};

// Contiguous event storage
std::array<Storage, CapacityPow2> _storage{};
```

The effect:

- No false sharing between atomics
- Sequential access patterns for events
- Minimal cache misses

## Summary

| Component | Strategy | Allocation |
|-----------|----------|------------|
| `TradeBus` | Direct storage | Zero (ring buffer) |
| `BookUpdateBus` | Pool + Handle | Zero (pre-allocated) |
| Small events | Copy into bus | Zero |
| Large events | Pool acquire/release | Zero (at runtime) |
| Event vectors | PMR | Zero (from buffer) |

## Next Steps

- [The Disruptor Pattern](disruptor.md) — How the ring buffer works
- [Optimize Performance](../how-to/optimize-performance.md) — Tune for latency
