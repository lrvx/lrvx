/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * WHEN TO USE: aggregate L2 market-data view (exchange depth feed in, best/top
 * levels out). It holds every level of the feed: those near the best price of a
 * side in an array indexed by tick that follows this price, the rest in a hash
 * table. No per-order state, no matching. For order-level books see
 * lrvx/book/l3/l3_order_book.h (market data) and lrvx/book/ladder_book.h (venue
 * matching).
 */

#pragma once

#include "lrvx/book/abstract_order_book.h"
#include "lrvx/book/events/book_update_event.h"
#include "lrvx/common.h"
#include "lrvx/util/base/math.h"
#include "lrvx/util/performance/force_inline.h"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iomanip>
#include <iterator>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

namespace lrvx
{

namespace detail
{

// Memory that starts as zero bytes and is not written before it is used. A new
// page costs at the first write to it, so a large array that is taken in the
// middle of an update costs only for the pages that the update needs.
template <typename T>
struct ZeroedMemory
{
  using value_type = T;

  ZeroedMemory() = default;
  template <typename U>
  ZeroedMemory(const ZeroedMemory<U>&)
  {
  }

  T* allocate(size_t count)
  {
    void* const memory = std::calloc(count, sizeof(T));
    if (memory == nullptr)
    {
      throw std::bad_alloc();
    }
    return static_cast<T*>(memory);
  }
  void deallocate(T* memory, size_t) { std::free(memory); }

  // A new element is left as it is when zero bytes are its default value.
  template <typename U>
  void construct(U* place)
  {
    constexpr auto kBytes = std::bit_cast<std::array<unsigned char, sizeof(U)>>(U{});
    if constexpr (kBytes != std::array<unsigned char, sizeof(U)>{})
    {
      std::construct_at(place);
    }
  }
  template <typename U, typename Arg>
  void construct(U* place, Arg&& arg)
  {
    std::construct_at(place, std::forward<Arg>(arg));
  }

  bool operator==(const ZeroedMemory&) const { return true; }
};

template <typename T>
using ZeroedVector = std::vector<T, ZeroedMemory<T>>;

// The levels of one side that are too far from its best price for the window of
// a BookLadder: a hash table of groups of eight places.
//
// A group has a word with a byte for each of its places, so all of them are
// searched at once, and no branch depends on what is found: which level an
// update changes, adds or removes cannot be predicted, and a wrong guess costs
// more than the whole search. Eight neighbouring ticks share a group, so a
// window that moves reads few of them.
class FarLevels
{
 public:
  struct Level
  {
    int64_t key;
    Quantity quantity;
  };

  bool empty() const { return _size == 0; }
  size_t size() const { return _size; }
  // At most half of the places have a level.
  size_t capacity() const { return _levels.size() / 2; }

  // Whether so many new levels fit without more memory.
  bool hasRoomFor(size_t levels)
  {
    if (levels > capacity() - _size)
    {
      return false;
    }
    if (levels > room())
    {
      freeDead();
    }
    return true;
  }

  Quantity find(int64_t key) const
  {
    if (empty())
    {
      return {};
    }
    const Place place = search(key);
    return place.isTaken ? _levels[place.index].quantity : Quantity{};
  }

  // False when the level is new and there is no room for it.
  bool set(int64_t key, Quantity quantity)
  {
    if (!hasRoomFor(1) && find(key).isZero())
    {
      return false;
    }
    _size += store(table(), key, quantity);
    return true;
  }

  void remove(int64_t key)
  {
    if (!empty())
    {
      _size += store(table(), key, {});
    }
  }

  // Write the levels from `next` on whose keys are below `edge`, up to the first
  // that is not or that may have no room here.
  template <typename ToKey>
  LRVX_NO_INLINE const BookLevel* write(const BookLevel* next, const BookLevel* end, int64_t edge,
                                        const ToKey& keyOf)
  {
    end = next + std::min(static_cast<size_t>(end - next), room());
    // Copies, so that the loop has them in registers.
    const ToKey toKey = keyOf;
    const Table table = this->table();
    size_t added = 0;
    for (; next != end; ++next)
    {
      const int64_t key = toKey(next->price);
      if (key >= edge)
      {
        break;
      }
      added += store(table, key, next->quantity);
    }
    _size += added;
    return next;
  }

  void clear()
  {
    if (_size + _dead != 0)
    {
      std::ranges::fill(_tags, 0);
      _size = 0;
      _dead = 0;
    }
  }

  // For a capacity that is a power of two and not less than the size.
  LRVX_NO_INLINE void reserve(size_t capacity)
  {
    const size_t groups = std::max<size_t>(capacity * 2 / kPlaces, 2);
    ZeroedVector<uint64_t> tags(groups);
    ZeroedVector<Level> levels(groups * kPlaces);
    tags.swap(_tags);
    levels.swap(_levels);
    _shift = 64 - kTagShare - std::countr_zero(groups);
    _size = 0;
    _dead = 0;
    for (size_t group = 0; group < tags.size(); ++group)
    {
      forEachIn(tags[group], &levels[group * kPlaces], [&](const Level& level)
                { _size += store(table(), level.key, level.quantity); });
    }
  }

  int64_t bestKey() const
  {
    int64_t best = std::numeric_limits<int64_t>::min();
    forEach([&](const Level& level)
            { best = std::max(best, level.key); });
    return best;
  }

  // Hand over the levels in `count` keys from `first` up, and forget them here.
  template <typename F>
  void take(int64_t first, size_t count, F&& f)
  {
    if (empty())
    {
      return;
    }
    const auto takeFrom = [&](size_t group)
    {
      forEachIn(_tags[group], &_levels[group * kPlaces], [&](const Level level)
                {
                  if (static_cast<uint64_t>(level.key) - static_cast<uint64_t>(first) < count)
                  {
                    remove(level.key);
                    f(level);
                  } });
    };
    if (count / kPlaces >= _tags.size())
    {
      for (size_t group = 0; group < _tags.size(); ++group)
      {
        takeFrom(group);
      }
      return;
    }
    const uint64_t before = static_cast<uint64_t>(first) % kPlaces;
    for (uint64_t i = 0; i < before + count; i += kPlaces)
    {
      size_t group = topOf(static_cast<int64_t>(static_cast<uint64_t>(first) - before + i), _shift) >> kTagShare;
      while (freeIn(_tags[group]) == 0)
      {
        takeFrom(group);
        group = after(group);
      }
      takeFrom(group);
    }
  }

  std::vector<Level> bestFirst() const
  {
    std::vector<Level> levels;
    levels.reserve(_size);
    forEach([&](const Level& level)
            { levels.push_back(level); });
    std::ranges::sort(levels, std::greater{}, &Level::key);
    return levels;
  }

 private:
  static constexpr size_t kPlaces = 8;
  static constexpr int kTagShare = 4;
  static constexpr uint64_t kLowBits = 0x0101010101010101ull;
  static constexpr uint64_t kHighBits = 0x8080808080808080ull;

  struct Place
  {
    size_t index;
    bool isTaken;
  };

  // What store() needs of the table.
  struct Table
  {
    uint64_t* tags;
    Level* levels;
    int shift;
  };
  Table table() { return {_tags.data(), _levels.data(), _shift}; }

  // The highest bits of the hash: the group where the search for a key starts, and
  // below it kTagShare bits for its tag.
  static uint64_t topOf(int64_t key, int shift)
  {
    return (static_cast<uint64_t>(key) / kPlaces * 0x9E3779B97F4A7C15ull) >> shift;
  }
  // The byte of a taken place. Neighbours differ in it, and two other levels of a
  // group seldom have the same.
  static uint64_t tagOf(int64_t key, uint64_t top)
  {
    return 0x80 | (top % (1u << kTagShare) * kPlaces) | (static_cast<uint64_t>(key) % kPlaces);
  }
  size_t after(size_t group) const { return (group + 1) & (_tags.size() - 1); }

  // New levels that fit as the table is. There is some room for dead places alone,
  // or a table near its capacity would be freed of them again and again.
  size_t room() const { return std::min(capacity() - _size, capacity() / 4 * 5 - _size - _dead); }

  // Places are the highest bits of their bytes.
  static uint64_t takenIn(uint64_t tags) { return tags & kHighBits; }
  static uint64_t freeIn(uint64_t tags) { return takenIn(tags) ^ kHighBits; }
  // The lowest of them has this tag; one above it may not, as with any match.
  static uint64_t placesWith(uint64_t tags, uint64_t tag)
  {
    return ((tags ^ (tag * kLowBits)) - kLowBits) & takenIn(tags);
  }
  static size_t bitOf(uint64_t places) { return static_cast<size_t>(std::countr_zero(places)) & 56; }
  static size_t indexIn(size_t group, uint64_t places)
  {
    return group * kPlaces + bitOf(places) / 8;
  }

  // The place of a level, or a free one for it.
  LRVX_NO_INLINE Place search(int64_t key) const
  {
    const uint64_t top = topOf(key, _shift);
    for (size_t group = top >> kTagShare;; group = after(group))
    {
      const uint64_t tags = _tags[group];
      for (uint64_t same = placesWith(tags, tagOf(key, top)); same != 0; same &= same - 1)
      {
        const size_t index = indexIn(group, same);
        if (_levels[index].key == key)
        {
          return {index, true};
        }
      }
      if (const uint64_t free = freeIn(tags); free != 0)
      {
        return {indexIn(group, free), false};
      }
    }
  }

  // For a level that is here or has room; one with a quantity of zero is removed.
  // Returns the change in the number of levels.
  LRVX_FORCE_INLINE size_t store(const Table table, int64_t key, Quantity quantity)
  {
    const uint64_t top = topOf(key, table.shift);
    const uint64_t tag = tagOf(key, top);
    const size_t group = top >> kTagShare;
    const uint64_t tags = table.tags[group];
    const uint64_t same = placesWith(tags, tag);
    const uint64_t free = freeIn(tags);
    // The level is in the first place with its tag, or else goes into the first
    // free one, except when the group is full or two levels have the same tag.
    const uint64_t place = same != 0 ? same : free;
    Level& level = table.levels[indexIn(group, place)];
    // Read before it is known to be needed: a branch would be a guess.
    const int64_t there = level.key;
    if ((free == 0) | ((same != 0 ? there : key) != key)) [[unlikely]]
    {
      return storeBySearch(key, quantity);
    }
    const auto change = static_cast<size_t>(!quantity.isZero()) - static_cast<size_t>(same != 0);
    table.tags[group] = tags ^ ((change != 0 ? tag : 0) << bitOf(place));
    level = {key, quantity};
    return change;
  }

  // The same for any group. A full one stays full: other levels were looked for
  // through it and are in the groups after it, so a level that is removed from it
  // leaves a dead place.
  LRVX_NO_INLINE size_t storeBySearch(int64_t key, Quantity quantity)
  {
    const Place place = search(key);
    Level& level = _levels[place.index];
    uint64_t& tags = _tags[place.index / kPlaces];
    const bool isLevel = !quantity.isZero();
    const bool wasLevel = place.isTaken && !level.quantity.isZero();
    const bool takes = isLevel || freeIn(tags) == 0;
    const size_t bit = place.index % kPlaces * 8;
    tags = (tags & ~(uint64_t{0xFF} << bit)) | ((takes ? tagOf(key, topOf(key, _shift)) : 0) << bit);
    level = {key, quantity};
    _dead += static_cast<size_t>(takes && !isLevel) - static_cast<size_t>(place.isTaken && !wasLevel);
    return static_cast<size_t>(isLevel) - static_cast<size_t>(wasLevel);
  }

  // Take the tags off the dead places. Their groups are not full then, and a search
  // ends there, so the levels that went past them move back. The groups go in the
  // order of the search: when a level moves, those it can move to are done.
  LRVX_NO_INLINE void freeDead()
  {
    size_t group = 0;
    while (freeIn(_tags[group]) == 0)
    {
      group = after(group);
    }
    // No level went past this group: begin after it and end with it.
    bool isPastFull = false;
    for (size_t left = _tags.size(); left != 0; --left)
    {
      group = after(group);
      const uint64_t tags = _tags[group];
      const bool isFull = freeIn(tags) == 0;
      for (uint64_t taken = isFull || isPastFull ? takenIn(tags) : 0; taken != 0; taken &= taken - 1)
      {
        const Level level = _levels[indexIn(group, taken)];
        const bool isLevel = !level.quantity.isZero();
        if (!isLevel || topOf(level.key, _shift) >> kTagShare != group)
        {
          _tags[group] &= ~(uint64_t{0xFF} << bitOf(taken));
          if (isLevel)
          {
            storeBySearch(level.key, level.quantity);
          }
        }
      }
      isPastFull = isFull;
    }
    _dead = 0;
  }

  template <typename F>
  static void forEachIn(uint64_t tags, const Level* levels, F&& f)
  {
    for (uint64_t taken = tags & kHighBits; taken != 0; taken &= taken - 1)
    {
      const Level& level = levels[indexIn(0, taken)];
      if (!level.quantity.isZero())
      {
        f(level);
      }
    }
  }
  template <typename F>
  void forEach(F&& f) const
  {
    for (size_t group = 0; group < _tags.size(); ++group)
    {
      forEachIn(_tags[group], &_levels[group * kPlaces], f);
    }
  }

  ZeroedVector<uint64_t> _tags;  // a word for every group
  ZeroedVector<Level> _levels;
  size_t _size{0};
  size_t _dead{0};  // places with a tag and no level
  int _shift{0};
};

// How the prices of one side turn into keys and back. A higher key is a better
// price: the key of a bid is floor(price / tick) + zero, that of an ask is
// zero - 1 - ceil(price / tick). An off-tick quote is snapped away from the mid,
// so the book does not show a price that nobody offers.
class KeyMaker
{
 public:
  explicit KeyMaker(int64_t tick)
      : _tick(tick), _divider(math::make_fastdiv64(static_cast<uint64_t>(tick)))
  {
    if (tick == 1)
    {
      return;  // a price is its key, or ~key, and needs all of int64
    }
    const auto d = static_cast<uint64_t>(tick);
    // Not zero, or the prices of asks would wrap around twice.
    _zero = static_cast<int64_t>(std::max<uint64_t>((uint64_t{1} << 62) / d, 1));
    _offset = static_cast<uint64_t>(_zero) * d;
    _limit = static_cast<int64_t>((uint64_t{1} << 63) / d);
    const bool isPow2 = _divider.pow2Shift >= 0;
    _multiplier = isPow2 ? uint64_t{1} << 63 : _divider.m;
    _shift = isPow2 ? static_cast<unsigned>(_divider.pow2Shift - 1) : _divider.k;
  }

  template <bool Bid>
  int64_t key(Price price) const
  {
    return Bid ? math::sdiv_floor(price.raw(), _divider) + _zero
               : _zero - 1 - math::sdiv_ceil(price.raw(), _divider);
  }

  // The price of a key in ticks. The keys of a window go on after the last price.
  template <bool Bid>
  int64_t ticks(int64_t key) const
  {
    return Bid ? key - _zero : _zero - 1 - key;
  }
  template <bool Bid>
  Price price(int64_t key) const
  {
    return Price::fromRaw(_tick * ticks<Bid>(key));
  }

  // Whether the quick keys are exact up to this one. For a price whose key is
  // above the limit or below zero they give something that is not below the limit.
  bool isQuickUpTo(int64_t key) const { return key < _limit || _tick == 1; }

  // Calls `f` with a function from a price to its key that has no branches.
  template <bool Bid, typename F>
  LRVX_FORCE_INLINE auto withQuickKeys(F&& f) const
  {
    if (_tick == 1)
    {
      return f([](Price price)
               { return Bid ? price.raw() : ~price.raw(); });
    }
    const uint64_t offset = Bid ? _offset : _offset - static_cast<uint64_t>(_tick);
    return f(
        [offset, multiplier = _multiplier, shift = _shift](Price price)
        {
          const auto raw = static_cast<uint64_t>(price.raw());
          const uint64_t shifted = Bid ? offset + raw : offset - raw;
          return static_cast<int64_t>(math::mul_high(shifted, multiplier) >> shift);
        });
  }

 private:
  int64_t _tick;
  int64_t _zero{0};
  int64_t _limit{0};
  uint64_t _offset{0};
  uint64_t _multiplier{0};
  unsigned _shift{0};
  math::FastDiv64 _divider;
};

// One side of the book. A level has a key, its tick turned so that a higher key
// is a better price. The levels near the best one are in a ring of slots indexed
// by key, the window; the others are all worse than the window and in _far.
//
// The slots are in blocks, and a block without a mark is empty. A mark is set by
// every write and removed when somebody finds the block empty. When the window
// does not start with a block, one block has both its lowest and highest keys.
template <size_t MaxLevels, bool Bid>
class BookLadder
{
 public:
  BookLadder() = default;
  // Copies only: a ladder whose slots were moved away would not match its width.
  BookLadder(const BookLadder&) = default;
  BookLadder& operator=(const BookLadder&) = default;

  // A tick of the smallest size has a price whose key is kMinKey.
  bool empty() const { return _best == kMinKey && at(kMinKey).isZero(); }
  int64_t best() const { return _best; }
  int64_t first() const { return _base; }
  int64_t last() const { return _base + static_cast<int64_t>(_width - 1); }
  size_t bestSlot() const { return slotOf(_best); }

  Quantity at(int64_t key) const
  {
    if (inWindow(key))
    {
      return slots()[slotOf(key)];
    }
    return key < _base ? _far.find(key) : Quantity{};
  }

  // The number of levels is not above this.
  size_t sizeBound() const
  {
    const uint8_t* const mark = marks();
    size_t blocks = 0;
    for (size_t i = 0; i < _width / kBlock; ++i)
    {
      blocks += mark[i];
    }
    return blocks * kBlock + _far.size();
  }

  void clear()
  {
    uint8_t* const mark = marks();
    Quantity* const slot = slots();
    // Most snapshots fill a few blocks of many.
    for (size_t i = 0; i < _width / kBlock; i += kMarksAtOnce)
    {
      uint64_t used;
      std::memcpy(&used, mark + i, kMarksAtOnce);
      if (used == 0)
      {
        continue;
      }
      std::memset(mark + i, 0, kMarksAtOnce);
      for (; used != 0; used &= used - 1)
      {
        const size_t byte = static_cast<size_t>(std::countr_zero(used)) / 8;
        const size_t block = i + (std::endian::native == std::endian::little ? byte : 7 - byte);
        std::fill_n(slot + block * kBlock, kBlock, Quantity{});
      }
    }
    _best = kMinKey;
    _far.clear();
  }

  // Write the levels of an update in their order; a snapshot replaces the side.
  template <typename Levels>
  LRVX_FORCE_INLINE void write(const Levels& levels, bool snapshot, const KeyMaker& keys)
  {
    if (snapshot)
    {
      clear();
    }
    if (levels.empty())
    {
      return;
    }
    if (snapshot)
    {
      // Venues sort their levels, so one of the ends is the best price.
      const int64_t front = keys.template key<Bid>(levels.front().price);
      const int64_t back = keys.template key<Bid>(levels.back().price);
      _base = startFor(std::max(front, back));
      if (std::min(front, back) < _base) [[unlikely]]
      {
        makeRoom(levels, keys, front, back);
      }
    }
    writeLevels(levels.data(), levels.data() + levels.size(), keys);
  }

  // Best level first, until `f` returns false.
  template <typename F>
  void forEach(F&& f) const
  {
    if (empty())
    {
      return;
    }
    const Quantity* const slot = slots();
    const uint8_t* const mark = marks();
    const size_t mask = _width - 1;
    for (int64_t key = _best;;)
    {
      const int64_t start = std::max(blockOf(key), _base);
      if (mark[slotOf(key, mask) / kBlock] != 0)
      {
        for (;; --key)
        {
          const Quantity quantity = slot[slotOf(key, mask)];
          if (!quantity.isZero() && !f(key, quantity))
          {
            return;
          }
          if (key == start)
          {
            break;
          }
        }
      }
      if (start == _base)
      {
        break;
      }
      key = start - 1;
    }
    if (!_far.empty())
    {
      for (const auto& [key, quantity] : _far.bestFirst())
      {
        if (!f(key, quantity))
        {
          return;
        }
      }
    }
  }

 private:
  static constexpr size_t kSlots = std::bit_ceil(MaxLevels);
  // The window grows up to this. It has most updates of the deepest feeds, and a
  // wider one takes longer to clear and leaves the nearer caches.
  static constexpr size_t kWideSlots = std::max<size_t>(kSlots, 32768);
  static constexpr size_t kBlock = std::clamp<size_t>(kSlots / 16, 1, 64);
  static constexpr int kBlockShift = std::countr_zero(kBlock);
  // clear() looks at so many marks at a time, and a window has no fewer.
  static constexpr size_t kMarksAtOnce = sizeof(uint64_t);
  // So many far levels are cheaper to search for than a wider window. More of
  // them come from a deep feed, and the next table lasts for a long time.
  static constexpr size_t kFewFarLevels = std::max<size_t>(kSlots / 8, 16);
  static constexpr size_t kManyFarLevels = 8192;
  // An update of at most so many levels has the time to move the window.
  static constexpr ptrdiff_t kSmallUpdate = 64;
  static constexpr int64_t kMinKey = std::numeric_limits<int64_t>::min();
  static constexpr int64_t kMaxKey = std::numeric_limits<int64_t>::max();

  Quantity* slots() { return _width == kSlots ? _slots.data() : _wide.data(); }
  const Quantity* slots() const { return _width == kSlots ? _slots.data() : _wide.data(); }
  uint8_t* marks() { return _width == kSlots ? _marks.data() : _wideMarks.data(); }
  const uint8_t* marks() const { return _width == kSlots ? _marks.data() : _wideMarks.data(); }
  static size_t slotOf(int64_t key, size_t mask) { return static_cast<uint64_t>(key) & mask; }
  size_t slotOf(int64_t key) const { return slotOf(key, _width - 1); }

  // The first key of a block.
  static int64_t blockOf(int64_t key) { return key & ~static_cast<int64_t>(kBlock - 1); }

  // From one key up to another; more than any width when that is down.
  static uint64_t distance(int64_t from, int64_t to)
  {
    return static_cast<uint64_t>(to) - static_cast<uint64_t>(from);
  }
  bool inWindow(int64_t key) const { return distance(_base, key) < _width; }

  // No window starts above this: its last key would not exist.
  int64_t highestStart() const { return kMaxKey - static_cast<int64_t>(_width - 1); }

  // The start of the window that has `best` at three quarters of it: room for
  // better prices above, and most of the window for the depth.
  int64_t startFor(int64_t best) const
  {
    const int64_t below = static_cast<int64_t>(_width - _width / 4 - 1);
    return std::min(blockOf(std::max(best, kMinKey + below) - below), highestStart());
  }

  // The start of the lowest window that has `best`.
  int64_t lowestFor(int64_t best) const
  {
    const int64_t below = static_cast<int64_t>(_width - 1);
    return std::max(best, kMinKey + below) - below;
  }

  // Place the window for a snapshot with these ends, and take the memory for the
  // rest of its levels before they are written. A snapshot that is not sorted
  // makes the guess wrong, and its levels take what they need later.
  template <typename Levels>
  LRVX_NO_INLINE void makeRoom(const Levels& levels, const KeyMaker& keys, int64_t front, int64_t back)
  {
    const int64_t best = std::max(front, back);
    const int64_t worst = std::min(front, back);
    const uint64_t depth = distance(worst, best);
    const auto countFar = [&]() -> size_t
    {
      _base = startFor(best);
      if (depth < _width)
      {
        _base = std::min(_base, worst);
        return 0;
      }
      const auto edge = std::ranges::partition_point(
          levels, [&](const auto& level)
          { return (keys.template key<Bid>(level.price) < _base) == (back > front); });
      return static_cast<size_t>(back > front ? edge - levels.begin() : levels.end() - edge);
    };
    size_t far = countFar();
    if (far > kFewFarLevels && _width < kWideSlots)
    {
      // Twice the depth, so that a shallow feed does not outgrow it.
      widen(std::bit_ceil(std::min<uint64_t>(depth, kWideSlots / 2) * 2));
      far = countFar();
    }
    if (far > _far.capacity())
    {
      _far.reserve(far <= kFewFarLevels
                       ? kFewFarLevels
                       : std::max(kManyFarLevels, std::bit_ceil(far + far / 8)));
    }
  }

  LRVX_FORCE_INLINE void writeLevels(const BookLevel* next, const BookLevel* const end, const KeyMaker& keys)
  {
    const bool isSmall = end - next <= kSmallUpdate;
    for (;;)
    {
      next = writeInside(next, end, keys);
      if (next == end)
      {
        break;
      }
      next = writeOutside(next, end, keys);
    }
    if (!isBestHeld() && !findBest())
    {
      settle(false, isSmall);
      return;
    }
    // With far levels, the best one belongs in the third quarter of the window.
    if (!_far.empty() && distance(_base, _best) - _width / 2 >= _width / 4)
    {
      settle(true, isSmall);
    }
  }

  // Write the levels from `next` on, up to the first that is not in the window.
  LRVX_FORCE_INLINE const BookLevel* writeInside(const BookLevel* next, const BookLevel* end, const KeyMaker& keys)
  {
    if (!keys.isQuickUpTo(last())) [[unlikely]]
    {
      return next;
    }
    return keys.template withQuickKeys<Bid>([&](const auto& toKey)
                                            { return writeInside(next, end, toKey); });
  }

  // The time of an update is spent here. What the loop needs is copied, so that it
  // stays in registers. A removed level counts for the best price too: that costs
  // nothing here, and findBest puts it right when it was the best.
  template <typename ToKey>
  LRVX_FORCE_INLINE const BookLevel* writeInside(const BookLevel* next, const BookLevel* const end, const ToKey toKey)
  {
    const int64_t base = _base;
    const size_t mask = _width - 1;
    Quantity* const slot = slots();
    uint8_t* const mark = marks();
    int64_t best = _best;
    // Two at a time, so that the levels do not wait for each other in `best`.
    for (; end - next >= 2; next += 2)
    {
      const int64_t key = toKey(next[0].price);
      const int64_t key2 = toKey(next[1].price);
      if ((distance(base, key) > mask) | (distance(base, key2) > mask)) [[unlikely]]
      {
        break;
      }
      const size_t at = slotOf(key, mask);
      const size_t at2 = slotOf(key2, mask);
      slot[at] = next[0].quantity;
      slot[at2] = next[1].quantity;
      mark[at >> kBlockShift] = 1;
      mark[at2 >> kBlockShift] = 1;
      best = std::max(best, std::max(key, key2));
    }
    for (; next != end; ++next)
    {
      const int64_t key = toKey(next->price);
      if (distance(base, key) > mask) [[unlikely]]
      {
        break;
      }
      const size_t at = slotOf(key, mask);
      slot[at] = next->quantity;
      mark[at >> kBlockShift] = 1;
      best = std::max(best, key);
    }
    _best = best;
    return next;
  }

  bool isBestHeld() const { return inWindow(_best) && !slots()[slotOf(_best)].isZero(); }

  // Bring _best down to a level. False, and kMinKey, when the window has none.
  LRVX_NO_INLINE bool findBest()
  {
    if (!inWindow(_best))
    {
      return false;
    }
    const Quantity* const slot = slots();
    uint8_t* const mark = marks();
    const size_t mask = _width - 1;
    int64_t key = _best;
    for (;;)
    {
      const int64_t start = std::max(blockOf(key), _base);
      uint8_t& marked = mark[slotOf(key, mask) >> kBlockShift];
      if (marked != 0)
      {
        for (;; --key)
        {
          if (!slot[slotOf(key, mask)].isZero())
          {
            _best = key;
            return true;
          }
          if (key == start)
          {
            break;
          }
        }
        // Nothing is above _best, so all of the block is empty, unless it has the
        // lowest keys of the window too.
        marked = blockOf(key) + static_cast<int64_t>(kBlock - 1) > last();
      }
      if (start == _base)
      {
        _best = kMinKey;
        return false;
      }
      key = start - 1;
    }
  }

  // Write the levels from `next` on that are not in the window, or where the quick
  // keys do not work. At least one, and the place after them.
  LRVX_NO_INLINE const BookLevel* writeOutside(const BookLevel* next, const BookLevel* end, const KeyMaker& keys)
  {
    const auto toKey = [&keys](Price price)
    { return keys.template key<Bid>(price); };
    const int64_t key = toKey(next->price);
    if (key < _base)
    {
      const BookLevel* const after =
          keys.isQuickUpTo(_base)
              ? keys.template withQuickKeys<Bid>([&](const auto& quick)
                                                 { return _far.write(next, end, _base, quick); })
              : _far.write(next, end, _base, toKey);
      if (after != next)
      {
        return after;
      }
    }
    const Quantity quantity = next->quantity;
    if (quantity.isZero())
    {
      remove(key);
      return next + 1;
    }
    if (add(key, quantity))
    {
      return next + 1;
    }
    // What the rest of the update removes needs no room now.
    bool removed = false;
    for (const BookLevel* later = next + 1; later != end; ++later)
    {
      if (later->quantity.isZero())
      {
        const int64_t laterKey = toKey(later->price);
        removed |= laterKey == key;
        remove(laterKey);
      }
    }
    while (!removed && !add(key, quantity))
    {
      grow();
    }
    return next + 1;
  }

  // The lowest level of the window, which has one.
  int64_t lowestLevel() const
  {
    const Quantity* const slot = slots();
    const uint8_t* const mark = marks();
    for (int64_t key = _base;;)
    {
      const size_t at = slotOf(key);
      if (mark[at >> kBlockShift] == 0)
      {
        key = blockOf(key) + static_cast<int64_t>(kBlock);
      }
      else if (slot[at].isZero())
      {
        ++key;
      }
      else
      {
        return key;
      }
    }
  }

  void put(int64_t key, Quantity quantity)
  {
    const size_t at = slotOf(key);
    slots()[at] = quantity;
    marks()[at >> kBlockShift] = 1;
    _best = std::max(_best, key);
  }

  void remove(int64_t key)
  {
    if (inWindow(key))
    {
      slots()[slotOf(key)] = {};
    }
    else if (key < _base)
    {
      _far.remove(key);
    }
  }

  // A new level. False when it takes more memory.
  bool add(int64_t key, Quantity quantity)
  {
    if (key > last() && !raiseTo(key))
    {
      return false;
    }
    if (key >= _base)
    {
      put(key, quantity);
      return true;
    }
    if (_far.empty())
    {
      // Before a level is far, slide the window down as far as its best allows.
      const int64_t base = lowestFor(findBest() ? _best : key);
      if (base <= key)
      {
        _base = base;
        put(key, quantity);
        return true;
      }
    }
    return _far.set(key, quantity);
  }

  // Move the window up to a better price than it can hold; what falls out of it
  // goes to the far levels. False when they have no room for it.
  bool raiseTo(int64_t key)
  {
    const int64_t base = std::max(_base, startFor(key));
    if (!findBest())
    {
      _base = base;
      return true;
    }
    // Leave as few levels behind as possible in one update: a little more than
    // this price needs, or none at all.
    const int64_t lowest = lowestFor(key);
    raise(std::min(base, std::max(lowestLevel(), lowest + step())));
    return _base >= lowest;
  }

  // How far the window moves when it has a choice.
  int64_t step() const { return static_cast<int64_t>(std::min<size_t>(_width / 16, 128)); }

  // Raise the window to `base`, or as far as there is room for the levels that
  // it leaves behind.
  void raise(int64_t base)
  {
    Quantity* const slot = slots();
    uint8_t* const mark = marks();
    if (base <= _base)
    {
      return;
    }
    const int64_t end = inWindow(base) ? base : last() + 1;
    for (int64_t from = _base; from < end;)
    {
      const size_t at = slotOf(from);
      const auto count = static_cast<size_t>(std::min(blockOf(from) + static_cast<int64_t>(kBlock), end) - from);
      if (mark[at >> kBlockShift] != 0)
      {
        const std::span<Quantity> levels(slot + at, count);
        const auto isLevel = [](Quantity quantity)
        { return !quantity.isZero(); };
        const auto held = std::ranges::count_if(levels, isLevel);
        if (held != 0 && !_far.hasRoomFor(static_cast<size_t>(held)))
        {
          _base = from + (std::ranges::find_if(levels, isLevel) - levels.begin());
          return;
        }
        for (size_t i = 0; held != 0 && i < count; ++i)
        {
          if (!levels[i].isZero())
          {
            _far.set(from + static_cast<int64_t>(i), levels[i]);
            levels[i] = {};
          }
        }
        // The rest of a block that is cut may have levels.
        mark[at >> kBlockShift] = count < kBlock;
      }
      from += static_cast<int64_t>(count);
    }
    _base = base;
  }

  // Lower the window to `base` and bring back the levels it has reached.
  void lowerTo(int64_t base)
  {
    const size_t count = std::min<uint64_t>(distance(base, _base), _width);
    _base = base;
    _far.take(base, count, [this](const FarLevels::Level& level)
              { put(level.key, level.quantity); });
  }

  // The best level is not in the window, or not where it belongs. In the second
  // case move by a step, and in a small update: a price that runs comes with
  // large ones, which take long enough without it.
  LRVX_NO_INLINE void settle(bool held, bool isSmall)
  {
    if (!held)
    {
      if (!_far.empty())
      {
        lowerTo(startFor(_far.bestKey()));
      }
      return;
    }
    const uint64_t height = distance(_base, _best);
    if (height >= _width / 2)
    {
      if (isSmall)
      {
        raise(std::min(_base, highestStart() - step()) + step());
      }
    }
    else if (isSmall || height < _width / 4)
    {
      lowerTo(std::max(_base, kMinKey + step()) - step());
    }
  }

  // More memory for far levels, after `add` had none.
  void grow()
  {
    if (_width < kWideSlots && _far.capacity() > 0)
    {
      widen(kWideSlots);
      lowerTo(std::min(_base, empty() ? highestStart() : startFor(_best)));
    }
    else
    {
      _far.reserve(_far.capacity() == 0 ? kFewFarLevels
                                        : std::max(kManyFarLevels, _far.capacity() * 2));
    }
  }

  void widen(size_t width)
  {
    ZeroedVector<Quantity> wide(width);
    ZeroedVector<uint8_t> wideMarks(std::max(width / kBlock, kMarksAtOnce));
    const Quantity* const slot = slots();
    const uint8_t* const mark = marks();
    for (size_t done = 0; done < _width;)
    {
      const int64_t from = _base + static_cast<int64_t>(done);
      const size_t count = std::min(kBlock - slotOf(from, kBlock - 1), _width - done);
      if (mark[slotOf(from) >> kBlockShift] != 0)
      {
        std::copy_n(slot + slotOf(from), count, &wide[slotOf(from, width - 1)]);
        wideMarks[slotOf(from, width - 1) >> kBlockShift] = 1;
      }
      done += count;
    }
    _wide = std::move(wide);
    _wideMarks = std::move(wideMarks);
    _width = width;
  }

  // No level of the window is above _best. While an update is written it need not
  // be one itself; afterwards it is, or kMinKey when the window is empty.
  int64_t _best{kMinKey};
  int64_t _base{0};
  size_t _width{kSlots};
  FarLevels _far;
  // The slots and marks of a window wider than kSlots, which has them in _slots.
  ZeroedVector<Quantity> _wide;
  ZeroedVector<uint8_t> _wideMarks;
  std::array<uint8_t, std::max(kSlots / kBlock, kMarksAtOnce)> _marks{};
  alignas(64) std::array<Quantity, kSlots> _slots{};
};

}  // namespace detail

// MaxLevels is the width in ticks of the part of a side that is stored in the
// object itself. A deeper side is held as well, with memory from the heap.
template <size_t MaxLevels = 8192>
class NLevelOrderBook : public IOrderBook
{
 public:
  static constexpr size_t MAX_LEVELS = MaxLevels;

  // The tick size arrives from instrument configuration and from every binding,
  // so a bad one is bad input rather than a programmer error and is rejected
  // here. A zero tick used to divide by zero while building the reciprocal and
  // leave a book that answered "one tick" for every price and a price of zero
  // for every index, for the rest of its life and without a single diagnostic.
  explicit NLevelOrderBook(Price tickSize)
      : _tickSize(tickSize), _keys(std::max<int64_t>(tickSize.raw(), 1))
  {
    if (_tickSize.raw() <= 0)
    {
      throw std::invalid_argument("NLevelOrderBook: tick size must be positive");
    }
  }

  // Where the best level is in the storage of its side, which is no price.
  std::optional<size_t> bestBidIndex() const { return slotOfBest(_bids); }
  std::optional<size_t> bestAskIndex() const { return slotOfBest(_asks); }

  void dump(std::ostream& os, size_t levels,
            int pricePrec = 4, int qtyPrec = 3, bool ansi = false) const
  {
    if (levels == 0)
    {
      return;
    }

    if (levels > 512)
    {
      levels = 512;
    }

    auto aBest = bestAsk();
    auto bBest = bestBid();

    const double ts = _tickSize.toDouble();
    os.setf(std::ios::fixed);
    os << "tick=" << std::setprecision(pricePrec) << ts
       << "  baseIndex=" << _keys.ticks<true>(_bids.first()) << "/" << _keys.ticks<false>(_asks.last());

    if (aBest && bBest)
    {
      const double ba = aBest->toDouble(), bb = bBest->toDouble();
      os << "  spread=" << std::setprecision(pricePrec) << (ba - bb)
         << "  mid=" << std::setprecision(pricePrec) << ((ba + bb) * 0.5);
    }
    os << "\n";

    struct Row
    {
      double px{0}, qty{0};
      bool have{false};
    };

    std::array<Row, 512> asks{}, bids{};
    size_t na = 0, nb = 0;
    for (const PriceLevel& level : getAskLevels(levels))
    {
      asks[na++] = {level.price.toDouble(), level.quantity.toDouble(), true};
    }
    for (const PriceLevel& level : getBidLevels(levels))
    {
      bids[nb++] = {level.price.toDouble(), level.quantity.toDouble(), true};
    }

    auto num_len = [](double v, int prec) -> int
    {
      char buf[64];
      auto r = std::to_chars(buf, buf + sizeof(buf), v, std::chars_format::fixed, prec);
      return int(r.ptr - buf);
    };

    auto print_num = [](std::ostream& o, double v, int prec, int width)
    {
      char buf[64];
      auto r = std::to_chars(buf, buf + sizeof(buf), v, std::chars_format::fixed, prec);
      int len = int(r.ptr - buf);
      for (int i = 0; i < width - len; ++i)
      {
        o.put(' ');
      }
      o.write(buf, len);
    };

    auto print_dash = [](std::ostream& o, int width)
    {
      for (int i = 0; i < width - 1; ++i)
      {
        o.put(' ');
      }
      o.put('-');
    };

    int wQty = 7;
    int wPx = 6;

    for (size_t i = 0; i < na; ++i)
    {
      wQty = std::max(wQty, num_len(asks[i].qty, qtyPrec));
      wPx = std::max(wPx, num_len(asks[i].px, pricePrec));
    }

    for (size_t i = 0; i < nb; ++i)
    {
      wQty = std::max(wQty, num_len(bids[i].qty, qtyPrec));
      wPx = std::max(wPx, num_len(bids[i].px, pricePrec));
    }

    const char* RED = ansi ? "\033[31m" : "";
    const char* GRN = ansi ? "\033[32m" : "";
    const char* DIM = ansi ? "\033[2m" : "";
    const char* RST = ansi ? "\033[0m" : "";

    os << "  " << std::setw(wQty) << "ASK_QTY"
       << "  " << std::setw(wPx) << "ASK_PX"
       << "  " << DIM << "│" << RST << "  "
       << std::setw(wPx) << "BID_PX"
       << "  " << std::setw(wQty) << "BID_QTY"
       << "\n";

    const size_t rows = std::max(na, nb);

    for (size_t r = 0; r < rows; ++r)
    {
      os << "  ";
      if (r < na && asks[r].have)
      {
        os << RED;
        print_num(os, asks[r].qty, qtyPrec, wQty);
        os << RST;
      }
      else
      {
        print_dash(os, wQty);
      }

      os << "  ";
      if (r < na && asks[r].have)
      {
        os << RED;
        print_num(os, asks[r].px, pricePrec, wPx);
        os << RST;
      }
      else
      {
        print_dash(os, wPx);
      }

      os << "  " << DIM << "│" << RST << "  ";

      if (r < nb && bids[r].have)
      {
        os << GRN;
        print_num(os, bids[r].px, pricePrec, wPx);
        os << RST;
      }
      else
      {
        print_dash(os, wPx);
      }

      os << "  ";
      if (r < nb && bids[r].have)
      {
        os << GRN;
        print_num(os, bids[r].qty, qtyPrec, wQty);
        os << RST;
      }
      else
      {
        print_dash(os, wQty);
      }

      os << "\n";
    }
  }

  void applyBookUpdate(const BookUpdateEvent& ev) override
  {
    const auto& up = ev.update;

    // The touch, not the book (see BookUpdateType). Levels this book holds
    // behind the touch are still valid, so there is nothing a depth book
    // can safely do with one-level frames; it keeps tracking the depth feed.
    if (up.type == BookUpdateType::TOP_OF_BOOK)
    {
      return;
    }

    const bool snapshot = up.type == BookUpdateType::SNAPSHOT;
    _bids.write(up.bids, snapshot, _keys);
    _asks.write(up.asks, snapshot, _keys);
  }

  std::optional<Price> bestBid() const override
  {
    if (_bids.empty()) [[unlikely]]
    {
      return std::nullopt;
    }
    return bidPrice(_bids.best());
  }

  std::optional<Price> bestAsk() const override
  {
    if (_asks.empty()) [[unlikely]]
    {
      return std::nullopt;
    }
    return askPrice(_asks.best());
  }

  Quantity bidAtPrice(Price p) const override { return _bids.at(_keys.key<true>(p)); }
  Quantity askAtPrice(Price p) const override { return _asks.at(_keys.key<false>(p)); }

  std::pair<Quantity, Volume> consumeAsks(Quantity needQty) const
  {
    return consume(_asks, needQty, [this](int64_t key)
                   { return askPrice(key); });
  }

  std::pair<Quantity, Volume> consumeBids(Quantity needQty) const
  {
    return consume(_bids, needQty, [this](int64_t key)
                   { return bidPrice(key); });
  }

  Price tickSize() const { return _tickSize; }

  inline bool isCrossed() const
  {
    return !_bids.empty() && !_asks.empty() && bidPrice(_bids.best()) >= askPrice(_asks.best());
  }

  inline std::optional<Price> spread() const
  {
    if (_bids.empty() || _asks.empty())
    {
      return std::nullopt;
    }
    return askPrice(_asks.best()) - bidPrice(_bids.best());
  }

  inline std::optional<Price> mid() const
  {
    if (_bids.empty() || _asks.empty())
    {
      return std::nullopt;
    }
    // Half of the sum, rounded towards zero, without the sum: it may not fit.
    const int64_t bid = bidPrice(_bids.best()).raw();
    const int64_t ask = askPrice(_asks.best()).raw();
    const int64_t half = (bid & ask) + ((bid ^ ask) >> 1);
    return Price::fromRaw(half + ((bid ^ ask) & static_cast<int64_t>(half < 0)));
  }

  struct PriceLevel
  {
    Price price;
    Quantity quantity;
  };

  std::vector<PriceLevel> getBidLevels(size_t maxLevels) const
  {
    return levelsOf(_bids, maxLevels, [this](int64_t key)
                    { return bidPrice(key); });
  }

  std::vector<PriceLevel> getAskLevels(size_t maxLevels) const
  {
    return levelsOf(_asks, maxLevels, [this](int64_t key)
                    { return askPrice(key); });
  }

  void clear()
  {
    _bids.clear();
    _asks.clear();
  }

 private:
  Price bidPrice(int64_t key) const { return _keys.price<true>(key); }
  Price askPrice(int64_t key) const { return _keys.price<false>(key); }

  template <typename Ladder>
  static std::optional<size_t> slotOfBest(const Ladder& side)
  {
    if (side.empty())
    {
      return std::nullopt;
    }
    return side.bestSlot();
  }

  template <typename Ladder, typename ToPrice>
  static std::vector<PriceLevel> levelsOf(const Ladder& side, size_t maxLevels, ToPrice toPrice)
  {
    std::vector<PriceLevel> levels(std::min(maxLevels, side.sizeBound()));
    if (!levels.empty())
    {
      PriceLevel* next = levels.data();
      PriceLevel* const end = next + levels.size();
      side.forEach(
          [&](int64_t key, Quantity quantity)
          {
            *next++ = {toPrice(key), quantity};
            return next != end;
          });
      levels.resize(static_cast<size_t>(next - levels.data()));
    }
    return levels;
  }

  template <typename Ladder, typename ToPrice>
  static std::pair<Quantity, Volume> consume(const Ladder& side, Quantity needQty, ToPrice toPrice)
  {
    if (needQty.raw() <= 0)
    {
      return {Quantity{}, Volume{}};
    }

#if LRVX_HAS_NATIVE_INT128
    // Fast path: 128-bit accumulator with single division at end (GCC/Clang)
    int64_t remRaw = needQty.raw();
    __int128_t notionalRaw2 = 0;
    side.forEach(
        [&](int64_t key, Quantity quantity)
        {
          const int64_t takeRaw = std::min(quantity.raw(), remRaw);
          notionalRaw2 += static_cast<__int128_t>(takeRaw) *
                          static_cast<__int128_t>(toPrice(key).raw());
          remRaw -= takeRaw;
          return remRaw > 0;
        });

    // Narrowed with a check: the notional of a deep side can be past the range of
    // int64, and a wrapped one has the wrong sign.
    return {Quantity::fromRaw(needQty.raw() - remRaw),
            Volume::fromRaw(checkedNarrowI64(notionalRaw2 / Volume::Scale))};
#else
    // Fallback: use type-safe operators (slower but portable)
    Quantity remaining = needQty;
    Volume notional{};
    side.forEach(
        [&](int64_t key, Quantity available)
        {
          const Quantity take = available.raw() < remaining.raw() ? available : remaining;
          notional = notional + (take * toPrice(key));
          remaining = remaining - take;
          return remaining.raw() > 0;
        });

    return {needQty - remaining, notional};
#endif
  }

  Price _tickSize;
  detail::KeyMaker _keys;
  detail::BookLadder<MaxLevels, true> _bids;
  detail::BookLadder<MaxLevels, false> _asks;
};

}  // namespace lrvx
