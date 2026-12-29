# SymbolStateMap

`SymbolStateMap` is an O(1) container for per-symbol state, indexed by `SymbolId`.

```cpp
template <typename State, size_t MaxSymbols = 256>
class SymbolStateMap;
```

## Purpose

- Provide O(1) access to per-symbol state
- Optimize for the common case (symbol IDs < 256)
- Handle overflow gracefully for large symbol counts
- Cache-line aligned for optimal memory access

## Design

The container uses a two-tier approach:

1. **Flat array** (symbols 0-255): Direct O(1) access, cache-line aligned
2. **Overflow deque** (symbols >= 256): Linear search, rare case

```cpp
alignas(64) std::array<State, kMaxSymbols> _flat{};
std::array<Flag, kMaxSymbols> _initialized{};  // relaxed atomic flags
OverflowStorage<State, std::is_move_constructible_v<State>> _overflowStorage;
```

`OverflowStorage` is conditional: for a move-constructible `State` it holds a
`std::deque<std::pair<SymbolId, State>>`; for a non-move-constructible `State` it is an empty stub
whose `size()` is always 0. So a `State` that cannot be moved gets no overflow tier at all — only the
flat array is available, and symbols at or above `kMaxSymbols` are not storable.

The overflow tier is a `std::deque`, not a `std::vector`: a vector reallocates and moves every
existing element once its capacity runs out, which would invalidate every reference `operator[]`,
`tryGet`, and any live iterator had already handed out for an overflow symbol. A deque's
`push_back`/`emplace_back` never relocates existing elements, so a reference obtained from an
earlier overflow lookup stays valid across later insertions of *other* overflow symbols (only
iterators are invalidated by that, and this class never caches one across a mutation).

The **const** `operator[]`, `tryGet`, and `contains` never create an entry and never mark a symbol
initialized — a read-only query on a symbol that was never written returns a default-constructed
`State` (for the flat range) or a shared static empty `State` (for the overflow range) without
changing `size()` or what `forEach` visits. Only the non-const `operator[]` creates state. A caller
that reaches this container through a `mutable` member from a `const` method has to be careful which
overload actually gets picked — a `mutable` member is never `const`, so `mutable T member` plus
`member[symbol]` inside a `const` method binds the non-const overload regardless of the method's own
constness, silently creating state on a read. `PositionTracker` had exactly this bug; see
[position_tracker.md](../position/position_tracker.md).

The container does not synchronise anything: access to the state of one symbol has to be ordered by
whoever owns it. A `State` made of atomics needs no more than that for symbols below `kMaxSymbols`,
because one thread may create the state of a symbol while others look it up. `CompositeBookMatrix`
and `AggregatedPositionTracker` rely on it.

## API

### Access

```cpp
// Get or create state for symbol (O(1) for sym < 256)
State& operator[](SymbolId symbol) noexcept;
const State& operator[](SymbolId symbol) const noexcept;

// Get pointer if exists, nullptr otherwise
State* tryGet(SymbolId symbol) noexcept;
const State* tryGet(SymbolId symbol) const noexcept;

// Check if symbol has state
bool contains(SymbolId symbol) const noexcept;
```

### Iteration

```cpp
// Iterate over all initialized symbols
template <typename Func>
void forEach(Func&& fn);

// Func signature: void(SymbolId, State&)
```

### Utilities

```cpp
void clear() noexcept;          // Clear all state
size_t size() const noexcept;   // Count of initialized symbols
```

## Example

```cpp
// Per-symbol position tracking
struct PositionState
{
  double quantity{0.0};
  double avgPrice{0.0};
  double realizedPnl{0.0};
};

SymbolStateMap<PositionState> positions;

// Update position
positions[btcSymbol].quantity += 10.0;
positions[btcSymbol].avgPrice = 50000.0;

// Check if tracked
if (positions.contains(ethSymbol))
{
  auto& state = positions[ethSymbol];
  // ...
}

// Iterate all positions
positions.forEach([](SymbolId sym, PositionState& pos) {
  std::cout << "Symbol " << sym << ": " << pos.quantity << "\n";
});

// Accumulate total PnL
double totalPnl = 0.0;
positions.forEach([&totalPnl](SymbolId, const PositionState& pos) {
  totalPnl += pos.realizedPnl;
});
```

## Performance

| Operation | Complexity (sym < 256) | Complexity (sym >= 256) |
|-----------|------------------------|-------------------------|
| `operator[]` | O(1) | O(n) overflow search |
| `contains` | O(1) | O(n) overflow search |
| `tryGet` | O(1) | O(n) overflow search |
| `forEach` | O(MaxSymbols) | O(MaxSymbols + n) |

For most trading systems with < 256 symbols, all operations are O(1).

## Memory

- Flat array: `MaxSymbols * sizeof(State)` bytes (64-byte aligned)
- Initialized flags: `MaxSymbols` bytes
- Overflow: dynamic allocation only when needed

The flat array is allocated whole when the map is constructed, so a large `State` is expensive even
for one symbol: with `SymbolContext`, which is ~8 KB, it comes to ~2 MB. `Strategy` keeps its
contexts in its own table for that reason; see
[Who owns a strategy's per-symbol state](../../../explanation/strategy-state-ownership.md).

## Template Parameters

```cpp
template <typename State, size_t MaxSymbols = 256>
```

| Parameter | Default | Description |
|-----------|---------|-------------|
| `State` | - | Per-symbol state type |
| `MaxSymbols` | 256 | Flat array size, symbols >= this go to overflow |

## See Also

- [SymbolContext](symbol_context.md) - Per-symbol state struct
- [Strategy](strategy.md) - Strategy base class
