/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// The parts of NLevelOrderBook on their own: the table of the far levels, the
// keys of the prices, and the multiplication under them. A feed seldom leads a
// book into their corners, so they are led there directly.

#include "lrvx/book/nlevel_order_book.h"
#include "lrvx/util/base/math.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <map>
#include <numeric>
#include <random>
#include <string>
#include <utility>
#include <vector>

using namespace lrvx;
using detail::FarLevels;
using detail::KeyMaker;

namespace
{

constexpr int64_t kMin = std::numeric_limits<int64_t>::min();
constexpr int64_t kMax = std::numeric_limits<int64_t>::max();

struct Random
{
  explicit Random(uint64_t seed) : engine(seed) {}

  uint64_t below(uint64_t n) { return engine() % n; }
  bool percent(uint64_t p) { return below(100) < p; }
  int64_t any() { return static_cast<int64_t>(engine()); }

  std::mt19937_64 engine;
};

// ---------------------------------------------------------------------------
// A look into the table, to prove that a test has reached its corners
// ---------------------------------------------------------------------------

constexpr size_t kPlaces = 8;  // in a group

// Where the search for a key starts, and what it looks for there.
struct Start
{
  size_t group;
  uint64_t tag;

  bool operator==(const Start&) const = default;
};

struct Corners
{
  size_t fullGroups{0};
  size_t dead{0};          // places of levels that were removed from a full group
  size_t pushedOn{0};      // levels in a group after the one where their search starts
  size_t aroundTheEnd{0};  // those that went on from the last group to the first
  size_t sameTag{0};       // levels with the tag of another one in their group
};

Start startOf(const FarLevels& table, int64_t key);
size_t takenPlaces(const FarLevels& table);
Corners cornersOf(const FarLevels& table);

// All of this is private, but an explicit instantiation may name it.
template <auto Tags, auto Levels, auto Shift, auto TopOf, auto TagOf, int TagShare>
struct Inside
{
  friend Start startOf(const FarLevels& table, int64_t key)
  {
    const uint64_t top = TopOf(key, table.*Shift);
    return {static_cast<size_t>(top >> TagShare), TagOf(key, top)};
  }

  friend size_t takenPlaces(const FarLevels& table)
  {
    size_t taken = 0;
    for (const uint64_t tags : table.*Tags)
    {
      taken += static_cast<size_t>(std::popcount(tags & 0x8080808080808080ull));
    }
    return taken;
  }

  friend Corners cornersOf(const FarLevels& table)
  {
    Corners corners;
    for (size_t group = 0; group < (table.*Tags).size(); ++group)
    {
      size_t taken = 0;
      std::map<uint64_t, size_t> levelsWithTag;
      for (size_t place = 0; place < kPlaces; ++place)
      {
        const uint64_t tag = ((table.*Tags)[group] >> (place * 8)) & 0xFF;
        const auto& [key, quantity] = (table.*Levels)[group * kPlaces + place];
        if (tag == 0)
        {
          continue;
        }
        ++taken;
        if (quantity.isZero())
        {
          ++corners.dead;
          continue;
        }
        const size_t start = startOf(table, key).group;
        corners.pushedOn += start != group;
        corners.aroundTheEnd += start > group;
        corners.sameTag += ++levelsWithTag[tag] > 1;
      }
      corners.fullGroups += taken == kPlaces;
    }
    return corners;
  }
};
template struct Inside<&FarLevels::_tags, &FarLevels::_levels, &FarLevels::_shift,
                       &FarLevels::topOf, &FarLevels::tagOf, FarLevels::kTagShare>;

// ---------------------------------------------------------------------------
// The table beside a map
// ---------------------------------------------------------------------------

using Pairs = std::vector<std::pair<int64_t, int64_t>>;  // key and raw quantity

// A table and a map that are told the same and have to answer the same.
class Both
{
 public:
  explicit Both(size_t capacity) { table.reserve(capacity); }

  // Refused only when the level is new and there are as many as fit.
  void set(int64_t key, int64_t quantity)
  {
    ++step;
    isRefused = !table.set(key, Quantity::fromRaw(quantity));
    if (isRefused)
    {
      ASSERT_FALSE(map.contains(key)) << "refused a level that it has, " << at(key);
      ASSERT_EQ(map.size(), table.capacity()) << "refused with room for it, " << at(key);
    }
    else
    {
      map[key] = quantity;
    }
    ASSERT_NO_FATAL_FAILURE(expectSameSize());
  }

  void remove(int64_t key)
  {
    ++step;
    table.remove(key);
    map.erase(key);
    ASSERT_NO_FATAL_FAILURE(expectSameSize());
  }

  void expectRoomFor(size_t levels)
  {
    ++step;
    const bool hasRoom = table.hasRoomFor(levels);
    ASSERT_EQ(hasRoom, map.size() + levels <= table.capacity())
        << "room for " << levels << ", step " << step;
    ASSERT_TRUE(!hasRoom || levels <= room()) << "no places for " << levels << ", step " << step;
    ASSERT_NO_FATAL_FAILURE(expectSameSize());
  }

  // In order, up to a key that is not below the edge or as many as there is room for.
  void write(const std::vector<BookLevel>& levels, int64_t edge)
  {
    ++step;
    const size_t most = std::min(levels.size(), room());
    size_t count = 0;
    for (; count < most && levels[count].price.raw() < edge; ++count)
    {
      const int64_t key = levels[count].price.raw();
      map[key] = levels[count].quantity.raw();
      if (map[key] == 0)
      {
        map.erase(key);
      }
    }
    const BookLevel* const after = table.write(levels.data(), levels.data() + levels.size(), edge,
                                               [](Price price)
                                               { return price.raw(); });
    ASSERT_EQ(after - levels.data(), static_cast<ptrdiff_t>(count))
        << "of " << levels.size() << " levels, at most " << most << ", step " << step;
    ASSERT_NO_FATAL_FAILURE(expectSameSize());
  }

  // `count` keys from `first` up, or fewer at the end of int64.
  void take(int64_t first, uint64_t count)
  {
    ++step;
    const uint64_t toTheEnd = static_cast<uint64_t>(kMax) - static_cast<uint64_t>(first);
    count = count > toTheEnd ? toTheEnd + 1 : count;
    const auto from = map.lower_bound(first);
    auto to = from;
    while (to != map.end() && static_cast<uint64_t>(to->first) - static_cast<uint64_t>(first) < count)
    {
      ++to;
    }
    const Pairs want(from, to);
    map.erase(from, to);

    Pairs got;
    table.take(first, count, [&](const FarLevels::Level& level)
               { got.push_back({level.key, level.quantity.raw()}); });
    std::ranges::sort(got);
    ASSERT_EQ(got, want) << count << " keys, " << at(first);
    ASSERT_NO_FATAL_FAILURE(expectSameSize());
  }

  void clear()
  {
    ++step;
    table.clear();
    map.clear();
  }

  void reserve(size_t capacity)
  {
    ++step;
    table.reserve(capacity);
    ASSERT_EQ(table.capacity(), capacity) << "step " << step;
    ASSERT_EQ(takenPlaces(table), map.size()) << "step " << step;
  }

  void expectSameSize() const
  {
    ASSERT_EQ(table.size(), map.size()) << "step " << step;
    ASSERT_EQ(table.empty(), map.empty()) << "step " << step;
  }

  // Everything the table can be asked, for these keys and their neighbours.
  void expectSame(const std::vector<int64_t>& keys) const
  {
    ASSERT_NO_FATAL_FAILURE(expectSameSize());
    ASSERT_LE(takenPlaces(table), mostPlaces()) << "step " << step;
    ASSERT_EQ(table.bestKey(), map.empty() ? kMin : map.rbegin()->first) << "step " << step;
    Pairs best;
    for (const auto& [key, quantity] : table.bestFirst())
    {
      best.push_back({key, quantity.raw()});
    }
    ASSERT_EQ(best, Pairs(map.rbegin(), map.rend())) << "step " << step;
    for (size_t i = 0; i < keys.size(); ++i)
    {
      for (const int64_t key : {keys[i], keys[i] ^ static_cast<int64_t>(1 + i % 16)})
      {
        const auto held = map.find(key);
        ASSERT_EQ(table.find(key).raw(), held == map.end() ? 0 : held->second) << at(key);
      }
    }
  }

  // Dead places may have a quarter more than the levels.
  size_t mostPlaces() const { return table.capacity() / 4 * 5; }
  size_t room() const
  {
    return std::min(table.capacity() - map.size(), mostPlaces() - takenPlaces(table));
  }
  size_t dead() const { return takenPlaces(table) - map.size(); }

  std::string at(int64_t key) const
  {
    return "key " + std::to_string(key) + ", step " + std::to_string(step);
  }

  FarLevels table;
  std::map<int64_t, int64_t> map;
  size_t step{0};
  bool isRefused{false};  // the last level that was set
};

// ---------------------------------------------------------------------------
// Keys
// ---------------------------------------------------------------------------

// Twice as many keys as the table can hold. The first `hot` of them, if any, are
// asked for as often as all of them together.
struct KeySet
{
  std::string name;
  std::vector<int64_t> keys;
  size_t hot{0};

  int64_t any(Random& random) const
  {
    return keys[random.below(hot != 0 && random.percent(50) ? hot : keys.size())];
  }
};

KeySet keysInARow(const char* name, int64_t first, int64_t step, size_t count)
{
  KeySet set{name, {}};
  for (size_t i = 0; i < count; ++i)
  {
    set.keys.push_back(first + static_cast<int64_t>(i) * step);
  }
  return set;
}

KeySet keysAtBothEnds(size_t count)
{
  KeySet set{"both ends of int64", {}};
  for (size_t i = 0; i < count; ++i)
  {
    const auto fromEnd = static_cast<int64_t>(i / 2);
    set.keys.push_back(i % 2 == 0 ? kMin + fromEnd : kMax - fromEnd);
  }
  return set;
}

constexpr size_t kCrowd = 4 * kPlaces;

// Random keys behind a crowd of keys whose searches start at the last group of a
// table of this capacity, and look for one tag if `ofOneTag`.
KeySet crowdedKeys(size_t capacity, bool ofOneTag, Random& random)
{
  KeySet set{ofOneTag ? "one tag" : "last group", {}, kCrowd};
  FarLevels table;
  table.reserve(capacity);
  const size_t lastGroup = capacity * 2 / kPlaces - 1;
  Start start{lastGroup, 0};
  for (int64_t key = random.any() / 2; set.keys.size() < kCrowd; key += ofOneTag ? kPlaces : 1)
  {
    const Start found = startOf(table, key);
    if (found.group == lastGroup && (!ofOneTag || set.keys.empty() || found == start))
    {
      start = found;
      set.keys.push_back(key);
    }
  }
  while (set.keys.size() < 2 * capacity)
  {
    set.keys.push_back(random.any());
  }
  return set;
}

std::vector<KeySet> keySets(size_t capacity, Random& random)
{
  const size_t count = 2 * capacity;
  KeySet scattered{"random", {}};
  while (scattered.keys.size() < count)
  {
    scattered.keys.push_back(random.any());
  }
  return {keysInARow("neighbours", 600003, 1, count),
          keysInARow("neighbours below zero", -600005, 1, count),
          keysInARow("8 apart", -800, 8, count),
          keysInARow("100 apart", -5000000, 100, count),
          keysInARow("128 apart", 1000000, 128, count),
          keysInARow("2^20 apart", -(int64_t{1} << 40), int64_t{1} << 20, count),
          keysAtBothEnds(count),
          scattered,
          crowdedKeys(capacity, false, random),
          crowdedKeys(capacity, true, random)};
}

// ---------------------------------------------------------------------------
// What is done with them
// ---------------------------------------------------------------------------

int64_t someQuantity(Random& random)
{
  const auto quantity = static_cast<int64_t>(1 + random.below(1000000));
  return random.percent(5) ? -quantity : quantity;
}

// Levels of an update: some remove a level, some repeat the key before them.
std::vector<BookLevel> someLevels(const KeySet& set, size_t count, Random& random)
{
  std::vector<BookLevel> levels;
  int64_t key = set.any(random);
  for (size_t i = 0; i < count; ++i)
  {
    key = random.percent(20) ? key : set.any(random);
    levels.push_back({Price::fromRaw(key),
                      Quantity::fromRaw(random.percent(35) ? 0 : someQuantity(random))});
  }
  return levels;
}

// New levels until there is no place for one more.
void fill(Both& both, const KeySet& set, Random& random)
{
  const size_t start = random.below(set.keys.size());
  for (size_t i = 0; i < set.keys.size(); ++i)
  {
    const size_t at = i < set.hot ? i : (start + i) % set.keys.size();
    ASSERT_NO_FATAL_FAILURE(both.set(set.keys[at], someQuantity(random)));
    if (both.isRefused)
    {
      return;
    }
  }
  FAIL() << "never full, step " << both.step;
}

// Levels come and go, about as many as there are places for.
void churn(Both& both, const KeySet& set, size_t steps, Random& random)
{
  std::vector<int64_t> sorted = set.keys;
  std::ranges::sort(sorted);
  for (size_t i = 0; i < steps && !::testing::Test::HasFatalFailure(); ++i)
  {
    const uint64_t what = random.below(1000);
    if (what < 500)
    {
      both.set(set.any(random), someQuantity(random));
    }
    else if (what < 940)
    {
      both.remove(set.any(random));
    }
    else if (what < 960)
    {
      both.expectRoomFor(random.below(both.table.capacity() / 4));
    }
    else if (what < 990)
    {
      // No edge, or one with a few of the keys above it.
      const int64_t edge = random.percent(30) ? kMax : sorted[sorted.size() - 1 - random.below(sorted.size() / 8)];
      both.write(someLevels(set, random.below(40), random), edge);
    }
    else
    {
      const int64_t key = set.any(random);
      const auto below = static_cast<int64_t>(random.below(20));
      both.take(key < kMin + below ? kMin : key - below, random.below(40));
    }
  }
}

}  // namespace

// The whole life of a table: it is filled to the last place, levels come and go,
// many are taken at once, and it is cleared or its places are freed.
TEST(FarLevels, AnswersAsAMapWouldForAnyKeys)
{
  for (const auto& [capacity, seeds] :
       {std::pair<size_t, uint64_t>{16, 60}, {64, 30}, {1024, 3}, {8192, 1}})
  {
    Corners seen;
    const auto look = [&](const Both& both)
    {
      const Corners now = cornersOf(both.table);
      seen.fullGroups += now.fullGroups;
      seen.dead += now.dead;
      seen.pushedOn += now.pushedOn;
      seen.aroundTheEnd += now.aroundTheEnd;
      seen.sameTag += now.sameTag;
    };
    for (uint64_t seed = 1; seed <= seeds; ++seed)
    {
      Random random(seed);
      for (const KeySet& set : keySets(capacity, random))
      {
        SCOPED_TRACE(::testing::Message()
                     << "capacity " << capacity << ", seed " << seed << ", keys: " << set.name);
        Both both(capacity);
        for (const bool clears : {true, false})
        {
          ASSERT_NO_FATAL_FAILURE(fill(both, set, random));
          ASSERT_NO_FATAL_FAILURE(both.expectSame(set.keys));
          look(both);
          ASSERT_NO_FATAL_FAILURE(churn(both, set, 2 * capacity + 300, random));
          ASSERT_NO_FATAL_FAILURE(both.expectSame(set.keys));
          look(both);
          if (clears)
          {
            both.clear();
          }
          else
          {
            ASSERT_NO_FATAL_FAILURE(both.reserve(capacity));
          }
          ASSERT_NO_FATAL_FAILURE(both.expectSame(set.keys));
        }
      }
    }
    SCOPED_TRACE(::testing::Message() << "capacity " << capacity);
    EXPECT_GT(seen.fullGroups, 0u);
    EXPECT_GT(seen.dead, 0u);
    EXPECT_GT(seen.pushedOn, 0u);
    EXPECT_GT(seen.aroundTheEnd, 0u);
    EXPECT_GT(seen.sameTag, 0u);
  }
}

// A window that moves asks for as many keys as it has slots. When these are more
// than the table has places, every group is read once instead of every key.
TEST(FarLevels, HandsOverTheLevelsOfAnyRangeOfKeys)
{
  constexpr uint64_t kHalf = uint64_t{1} << 63;  // of all keys
  for (const size_t capacity : {size_t{16}, size_t{64}, size_t{1024}, size_t{8192}})
  {
    const uint64_t places = 2 * capacity;
    Random random(capacity);
    for (const KeySet& set : keySets(capacity, random))
    {
      SCOPED_TRACE(::testing::Message() << "capacity " << capacity << ", keys: " << set.name);
      Both full(capacity);
      ASSERT_NO_FATAL_FAILURE(fill(full, set, random));
      ASSERT_NO_FATAL_FAILURE(churn(full, set, capacity, random));
      for (const uint64_t count : {uint64_t{0}, uint64_t{1}, uint64_t{7}, uint64_t{8}, uint64_t{9},
                                   places - 8, places - 1, places, places + 1, uint64_t{1} << 30})
      {
        for (int64_t offset = 0; offset < 8; offset += capacity > 1024 ? 3 : 1)
        {
          Both both = full;
          const int64_t key = set.any(random);
          ASSERT_NO_FATAL_FAILURE(both.take(key < kMin + offset ? kMin : key - offset, count));
          // The rest: all keys below zero, and all others.
          ASSERT_NO_FATAL_FAILURE(both.take(kMin, kHalf));
          ASSERT_NO_FATAL_FAILURE(both.take(0, kHalf));
          ASSERT_TRUE(both.table.empty());
        }
      }
    }
  }
}

// Far more levels pass through than there are places, and the table is full after
// each of them. The places of removed levels are used again, so it never refuses one.
TEST(FarLevels, UsesThePlacesOfRemovedLevelsAgain)
{
  for (const size_t capacity : {size_t{16}, size_t{64}, size_t{1024}, size_t{8192}})
  {
    for (const size_t held : {capacity / 2, capacity})
    {
      for (const int64_t step : {1, 8, 100})
      {
        SCOPED_TRACE(::testing::Message() << "capacity " << capacity << ", " << held << " levels "
                                          << step << " apart");
        Both both(capacity);
        size_t mostDead = 0;
        for (size_t i = 0; i < 6 * capacity; ++i)
        {
          const int64_t key = static_cast<int64_t>(i) * step;
          if (i >= held)
          {
            ASSERT_NO_FATAL_FAILURE(both.remove(key - static_cast<int64_t>(held) * step));
          }
          ASSERT_NO_FATAL_FAILURE(both.set(key, 1 + key));
          ASSERT_FALSE(both.isRefused) << both.at(key);
          mostDead = std::max(mostDead, both.dead());
        }
        ASSERT_NO_FATAL_FAILURE(both.expectSame({}));
        // Neighbours fill whole groups, and each of those keeps its places.
        EXPECT_TRUE(step != 1 || mostDead >= capacity / 4 - 1) << mostDead << " dead places";

        // Without levels, the places of the removed ones are free at once.
        while (!both.map.empty())
        {
          ASSERT_NO_FATAL_FAILURE(both.remove(both.map.begin()->first));
        }
        both.clear();
        EXPECT_TRUE(both.table.hasRoomFor(capacity));
        EXPECT_EQ(takenPlaces(both.table), 0u);
      }
    }
  }
}

// When the dead places are freed, the levels that went past their groups are looked
// for in fewer groups than before and have to be there.
TEST(FarLevels, KeepsItsLevelsWhenDeadPlacesAreFreed)
{
  for (const size_t capacity : {size_t{16}, size_t{64}, size_t{1024}})
  {
    size_t freed = 0;
    size_t movedBack = 0;
    size_t movedAroundTheEnd = 0;
    Random random(capacity + 1);
    for (const KeySet& set : keySets(capacity, random))
    {
      SCOPED_TRACE(::testing::Message() << "capacity " << capacity << ", keys: " << set.name);
      Both both(capacity);
      ASSERT_NO_FATAL_FAILURE(fill(both, set, random));
      for (size_t i = 0; i < 20 * capacity + 1000; ++i)
      {
        ASSERT_NO_FATAL_FAILURE(both.remove(set.any(random)));
        const size_t dead = both.dead();
        const bool isLooked = capacity <= 64 || both.room() == 0;
        const Corners before = isLooked ? cornersOf(both.table) : Corners{};
        ASSERT_NO_FATAL_FAILURE(both.set(set.any(random), someQuantity(random)));
        if (isLooked && dead > 1 && both.dead() == 0)
        {
          const Corners after = cornersOf(both.table);
          ++freed;
          movedBack += before.pushedOn > after.pushedOn;
          movedAroundTheEnd += before.aroundTheEnd > after.aroundTheEnd;
          ASSERT_NO_FATAL_FAILURE(both.expectSame(set.keys));
        }
      }
    }
    SCOPED_TRACE(::testing::Message() << "capacity " << capacity);
    EXPECT_GT(freed, 0u);
    EXPECT_GT(movedBack, 0u);
    EXPECT_GT(movedAroundTheEnd, 0u);
  }
}

// The table of a book that gets deeper and deeper: it is full, dead places
// included, whenever it gets twice the memory.
TEST(FarLevels, KeepsItsLevelsInALargerTable)
{
  Random random(7);
  for (const KeySet& set : keySets(8192, random))
  {
    SCOPED_TRACE("keys: " + set.name);
    Both both(16);
    for (size_t capacity = 16; capacity < 8192; capacity *= 2)
    {
      ASSERT_NO_FATAL_FAILURE(fill(both, set, random));
      ASSERT_NO_FATAL_FAILURE(churn(both, set, capacity, random));
      ASSERT_NO_FATAL_FAILURE(both.reserve(2 * capacity));
      ASSERT_NO_FATAL_FAILURE(both.expectSame(set.keys));
    }
  }
}

// As many levels as the new table can hold, which is the least that it is made for.
TEST(FarLevels, KeepsItsLevelsInATableThatTheyFill)
{
  for (const size_t capacity : {size_t{16}, size_t{64}, size_t{1024}})
  {
    Random random(capacity);
    for (const KeySet& set : keySets(capacity, random))
    {
      SCOPED_TRACE(::testing::Message() << "capacity " << capacity << ", keys: " << set.name);
      Both both(4 * capacity);
      for (size_t i = 0; i < capacity; ++i)
      {
        ASSERT_NO_FATAL_FAILURE(both.set(set.keys[i], someQuantity(random)));
      }
      ASSERT_NO_FATAL_FAILURE(both.reserve(capacity));
      ASSERT_NO_FATAL_FAILURE(both.expectSame(set.keys));
      ASSERT_NO_FATAL_FAILURE(both.expectRoomFor(0));
      ASSERT_NO_FATAL_FAILURE(both.expectRoomFor(1));
    }
  }
}

TEST(FarLevels, ACopyIsATableOfItsOwn)
{
  constexpr size_t kCapacity = 64;
  Random random(3);
  for (const KeySet& set : keySets(kCapacity, random))
  {
    SCOPED_TRACE("keys: " + set.name);
    Both first(kCapacity);
    ASSERT_NO_FATAL_FAILURE(fill(first, set, random));
    ASSERT_NO_FATAL_FAILURE(churn(first, set, kCapacity, random));
    Both constructed = first;
    Both assigned(4 * kCapacity);
    ASSERT_NO_FATAL_FAILURE(assigned.set(12345, 6));
    assigned = first;
    for (Both* const both : {&constructed, &first, &assigned})
    {
      ASSERT_NO_FATAL_FAILURE(churn(*both, set, 5 * kCapacity, random));
      ASSERT_NO_FATAL_FAILURE(constructed.expectSame(set.keys));
      ASSERT_NO_FATAL_FAILURE(first.expectSame(set.keys));
      ASSERT_NO_FATAL_FAILURE(assigned.expectSame(set.keys));
      both->clear();
    }
  }
}

// Most books never have a far level, and their tables no memory.
TEST(FarLevels, ATableWithoutMemoryIsEmptyAndHasNoRoom)
{
  Both both(16);
  both.table = FarLevels{};
  EXPECT_EQ(both.table.capacity(), 0u);
  const std::vector<int64_t> keys = {kMin, -1, 0, 1, kMax};
  for (const int64_t key : keys)
  {
    ASSERT_NO_FATAL_FAILURE(both.set(key, 1));
    EXPECT_TRUE(both.isRefused);
    ASSERT_NO_FATAL_FAILURE(both.remove(key));
    ASSERT_NO_FATAL_FAILURE(both.take(key, 100));
  }
  ASSERT_NO_FATAL_FAILURE(both.expectRoomFor(0));
  ASSERT_NO_FATAL_FAILURE(both.expectRoomFor(1));
  ASSERT_NO_FATAL_FAILURE(both.write({{Price::fromRaw(1), Quantity::fromRaw(1)}}, kMax));
  both.clear();
  ASSERT_NO_FATAL_FAILURE(both.expectSame(keys));
}

// ---------------------------------------------------------------------------
// Prices and keys
// ---------------------------------------------------------------------------

namespace
{

constexpr int64_t kTicks[] = {1, 2, 3, 5, 7, 1000000, 10000000, 100000000,
                              (int64_t{1} << 62) + 1, kMax};

std::vector<int64_t> ticksToTest(Random& random)
{
  std::vector<int64_t> ticks(std::begin(kTicks), std::end(kTicks));
  for (int shift = 2; shift <= 62; ++shift)
  {
    const int64_t power = int64_t{1} << shift;
    ticks.push_back(power);
    ticks.push_back(power + static_cast<int64_t>(random.below(static_cast<uint64_t>(power))));
  }
  return ticks;
}

// floor(price / tick) and ceil(price / tick), held against what these words mean
// where the compiler has numbers that are wide enough for it.
int64_t floorOf(int64_t price, int64_t tick)
{
  const int64_t ticks = price / tick - (price % tick < 0);
#if defined(__SIZEOF_INT128__)
  const __int128_t rest = static_cast<__int128_t>(price) - static_cast<__int128_t>(ticks) * tick;
  EXPECT_TRUE(rest >= 0 && rest < tick) << "price " << price << ", raw tick " << tick;
#endif
  return ticks;
}

int64_t ceilOf(int64_t price, int64_t tick)
{
  const int64_t ticks = price / tick + (price % tick > 0);
#if defined(__SIZEOF_INT128__)
  const __int128_t rest = static_cast<__int128_t>(ticks) * tick - price;
  EXPECT_TRUE(rest >= 0 && rest < tick) << "price " << price << ", raw tick " << tick;
#endif
  return ticks;
}

// The largest key up to which the quick ones are said to be exact.
int64_t lastQuickKey(const KeyMaker& keys)
{
  if (keys.isQuickUpTo(kMax))
  {
    return kMax;
  }
  int64_t quick = kMin;
  int64_t slow = kMax;
  while (slow - 1 != quick)
  {
    const int64_t middle = std::midpoint(quick, slow);
    (keys.isQuickUpTo(middle) ? quick : slow) = middle;
  }
  return quick;
}

// Multiples of the tick at both ends of int64, around zero, around the first and
// the last quick key, and anywhere, all with their neighbours; and other prices.
// In ascending order.
std::vector<int64_t> pricesToTest(int64_t tick, const std::vector<int64_t>& borders, Random& random)
{
  std::vector<int64_t> prices = {kMin, kMin + 1, kMax - 1, kMax};
  const int64_t mostTicks = kMax / tick;
  const auto addAround = [&](int64_t ticks)
  {
    if (ticks < -mostTicks || ticks > mostTicks)
    {
      return;
    }
    const int64_t price = ticks * tick;
    prices.insert(prices.end(), {price - 1, price, price == kMax ? price : price + 1});
  };
  for (int64_t i = 0; i < 4; ++i)
  {
    addAround(mostTicks - i);
    addAround(i - mostTicks);
    for (const int64_t border : borders)
    {
      addAround(border + i);
      addAround(border - i);
    }
  }
  for (int i = 0; i < 100; ++i)
  {
    addAround(random.any() / tick);
    prices.push_back(random.any());
    prices.push_back(random.any() >> random.below(64));
  }
  std::ranges::sort(prices);
  return prices;
}

template <bool Bid>
void expectKeys(int64_t tick, Random& random)
{
  SCOPED_TRACE(::testing::Message() << (Bid ? "bids" : "asks") << ", raw tick " << tick);
  const KeyMaker keys(tick);
  const int64_t keyOfZero = keys.key<Bid>(Price{});
  const int64_t lastQuick = lastQuickKey(keys);
  // With a tick above 2^62 a price has one of four keys at most, and one is enough.
  ASSERT_GE(lastQuick, tick > int64_t{1} << 62 ? 0 : keyOfZero) << "prices near zero have no quick keys";

  std::vector<int64_t> borders = {0};
  if (lastQuick != kMax)
  {
    const int64_t first = Bid ? -keyOfZero : keyOfZero;
    borders.insert(borders.end(), {first, Bid ? first + lastQuick : first - lastQuick});
  }
  int64_t before = Bid ? kMin : kMax;
  for (const int64_t raw : pricesToTest(tick, borders, random))
  {
    const Price price = Price::fromRaw(raw);
    const int64_t ticks = Bid ? floorOf(raw, tick) : ceilOf(raw, tick);
    const int64_t key = keys.key<Bid>(price);
    ASSERT_EQ(key, Bid ? keyOfZero + ticks : keyOfZero - ticks) << "price " << raw;
    ASSERT_EQ(keys.ticks<Bid>(key), ticks) << "price " << raw;
    ASSERT_TRUE(Bid ? key >= before : key <= before) << "price " << raw << " is worse than its key";
    before = key;
    if (raw % tick == 0)
    {
      ASSERT_EQ(keys.price<Bid>(key).raw(), raw);
    }

    const int64_t quick = keys.withQuickKeys<Bid>([&](const auto& toKey)
                                                  { return toKey(price); });
    if (tick == 1 || (key >= 0 && key <= lastQuick))
    {
      ASSERT_EQ(quick, key) << "price " << raw;
    }
    else
    {
      ASSERT_GT(quick, lastQuick) << "price " << raw << ", key " << key;
    }
  }
}

}  // namespace

TEST(KeyMaker, AKeyIsTheTickOfAPriceAndHigherForABetterOne)
{
  Random random(11);
  for (const int64_t tick : ticksToTest(random))
  {
    ASSERT_NO_FATAL_FAILURE(expectKeys<true>(tick, random));
    ASSERT_NO_FATAL_FAILURE(expectKeys<false>(tick, random));
  }
}

// ---------------------------------------------------------------------------
// The multiplication under them
// ---------------------------------------------------------------------------

namespace
{

// By hand, from the products of the halves.
uint64_t upperHalf(uint64_t a, uint64_t b)
{
  constexpr uint64_t kLow = 0xFFFFFFFF;
  const uint64_t low = (a & kLow) * (b & kLow);
  const uint64_t middle = (a >> 32) * (b & kLow) + (low >> 32);
  const uint64_t otherMiddle = (a & kLow) * (b >> 32) + (middle & kLow);
  return (a >> 32) * (b >> 32) + (middle >> 32) + (otherMiddle >> 32);
}

}  // namespace

TEST(MulHigh, IsTheUpperHalfOfTheProduct)
{
  constexpr uint64_t kTop = std::numeric_limits<uint64_t>::max();
  const uint64_t edges[] = {0, 1, 2, 3, kTop >> 33, (kTop >> 32) - 1, kTop >> 32, (kTop >> 32) + 1,
                            kTop >> 1, (kTop >> 1) + 1, (kTop >> 1) + 2, kTop - 1, kTop};
  EXPECT_EQ(math::mul_high(kTop, kTop), kTop - 1);
  EXPECT_EQ(math::mul_high(uint64_t{1} << 32, uint64_t{1} << 32), 1u);
  EXPECT_EQ(math::mul_high(kTop >> 32, kTop >> 32), 0u);
  for (const uint64_t a : edges)
  {
    for (const uint64_t b : edges)
    {
      EXPECT_EQ(math::mul_high(a, b), upperHalf(a, b)) << a << " * " << b;
    }
  }
  Random random(5);
  for (int i = 0; i < 100000; ++i)
  {
    const uint64_t a = random.engine() >> random.below(64);
    const uint64_t b = random.engine() >> random.below(64);
    ASSERT_EQ(math::mul_high(a, b), upperHalf(a, b)) << a << " * " << b;
  }
}
