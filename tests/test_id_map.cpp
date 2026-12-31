/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// IdMap against std::unordered_map, with ids chosen to crowd the table, and
// what it promises besides: where values stay, when they are let go, when it
// takes memory.
//
// This binary replaces the global operator new with a counter.

#include "lrvx/util/memory/id_map.h"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <new>
#include <random>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

// The sanitizers have an operator new of their own.
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define LRVX_TEST_UNDER_SANITIZER 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || \
    __has_feature(memory_sanitizer)
#define LRVX_TEST_UNDER_SANITIZER 1
#endif
#endif

#ifndef LRVX_TEST_UNDER_SANITIZER
#define LRVX_TEST_UNDER_SANITIZER 0
#endif

#if LRVX_TEST_UNDER_SANITIZER
#define SKIP_UNDER_SANITIZER() GTEST_SKIP() << "the sanitizer has its own operator new"
#else
#define SKIP_UNDER_SANITIZER() ((void)0)
#endif

namespace
{

std::atomic<long> g_allocations{0};
std::atomic<bool> g_counting{false};

struct CountingScope
{
  CountingScope()
  {
    g_allocations.store(0, std::memory_order_relaxed);
    g_counting.store(true, std::memory_order_relaxed);
  }
  ~CountingScope() { g_counting.store(false, std::memory_order_relaxed); }
  long count() const { return g_allocations.load(std::memory_order_relaxed); }
};

}  // namespace

#if !LRVX_TEST_UNDER_SANITIZER

void* operator new(size_t bytes)
{
  if (g_counting.load(std::memory_order_relaxed))
  {
    g_allocations.fetch_add(1, std::memory_order_relaxed);
  }
  void* p = std::malloc(bytes);
  if (!p)
  {
    throw std::bad_alloc();
  }
  return p;
}

void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, size_t) noexcept { std::free(p); }

#endif  // !LRVX_TEST_UNDER_SANITIZER

namespace
{

using namespace lrvx;

// An id is looked for from the slot that the upper bits of id * kMultiplier
// name. The product of an id made here is the one asked for, so its upper bits
// choose the slot in a table of any size.
constexpr uint64_t kMultiplier = 0x9E3779B97F4A7C15ull;

constexpr uint64_t inverseOf(uint64_t odd)
{
  uint64_t inverse = odd;  // three bits of it are right, and each turn doubles them
  for (int turn = 0; turn < 5; ++turn)
  {
    inverse *= 2 - odd * inverse;
  }
  return inverse;
}
static_assert(kMultiplier * inverseOf(kMultiplier) == 1);

constexpr uint64_t idWithProduct(uint64_t product) { return product * inverseOf(kMultiplier); }

// The first table has 16 slots, for up to 8 ids.
constexpr uint64_t idFromSlotOf16(uint64_t slot, uint64_t which)
{
  return idWithProduct((slot << 60) | which);
}

constexpr uint64_t kNumberOfNew = 7;

// Not zero when new, so a place that was only zeroed shows.
struct Note
{
  uint64_t number{kNumberOfNew};
};

enum class Ids
{
  InARow,
  FromOneSlot,
  AroundTheEnd,  // from the last eighth of the slots, so chains go on at the first ones
  Any,
};

// 0 and ~0 are in every set.
std::vector<uint64_t> makeIds(Ids kind, size_t count, std::mt19937_64& rng)
{
  std::vector<uint64_t> ids{0, ~uint64_t{0}};
  const uint64_t first = 1 + (rng() >> (rng() % 64));
  for (uint64_t i = 0; ids.size() < count; ++i)
  {
    switch (kind)
    {
      case Ids::InARow:
        ids.push_back(first + i);
        break;
      case Ids::FromOneSlot:
        ids.push_back(idWithProduct((first << 52) | i));
        break;
      case Ids::AroundTheEnd:
        ids.push_back(idWithProduct(~(rng() >> 3)));
        break;
      case Ids::Any:
        ids.push_back(rng());
        break;
    }
  }
  return ids;
}

// The same calls on an IdMap and on a std::unordered_map. Every call gives what
// is different between the two afterwards, or nothing.
class Twins
{
 public:
  std::string insert(uint64_t id)
  {
    const auto [note, isNew] = _map.insert(id);
    if (isNew == _held.contains(id))
    {
      return "insert is wrong about whether the id is new";
    }
    return isNew ? fill(id, *note) : at(id);
  }

  std::string subscript(uint64_t id)
  {
    Note& note = _map[id];
    return _held.contains(id) ? at(id) : fill(id, note);
  }

  std::string erase(uint64_t id)
  {
    if (_map.erase(id) != (_held.erase(id) == 1))
    {
      return "erase is wrong about whether there was one";
    }
    return at(id);
  }

  std::string rename(uint64_t from, uint64_t to)
  {
    _map.rename(from, to);
    if (from != to && _held.contains(from))
    {
      _held[to] = _held.at(from);
      _held.erase(from);
    }
    const std::string wrong = at(from);
    return wrong.empty() ? at(to) : wrong;
  }

  std::string clear()
  {
    _map.clear();
    _held.clear();
    return {};
  }

  std::string at(uint64_t id) const
  {
    const Note* note = _map.find(id);
    if (_map.size() != _held.size() || _map.empty() != _held.empty())
    {
      return "size " + std::to_string(_map.size()) + ", not " + std::to_string(_held.size());
    }
    const auto held = _held.find(id);
    if (_map.contains(id) != (note != nullptr) || (note != nullptr) != (held != _held.end()))
    {
      return "id " + std::to_string(id) + (note != nullptr ? " is still there" : " is missing");
    }
    if (note == nullptr)
    {
      return {};
    }
    if (note != held->second.address)
    {
      return "the value of id " + std::to_string(id) + " has moved";
    }
    return note->number == held->second.number
               ? std::string{}
               : "id " + std::to_string(id) + " has the value of another";
  }

  std::string atAll(const std::vector<uint64_t>& ids) const
  {
    for (const uint64_t id : ids)
    {
      if (std::string wrong = at(id); !wrong.empty())
      {
        return wrong;
      }
    }
    return {};
  }

 private:
  struct Held
  {
    uint64_t number{};
    const Note* address{};
  };

  std::string fill(uint64_t id, Note& note)
  {
    if (note.number != kNumberOfNew)
    {
      return "the value of a new id is not Value{}";
    }
    note.number = ++_lastNumber;
    _held[id] = {.number = note.number, .address = &note};
    return at(id);
  }

  IdMap<Note> _map;
  std::unordered_map<uint64_t, Held> _held;
  uint64_t _lastNumber{1000};
};

// One random call. The set fills up and empties again, `ids` calls each way.
std::string randomCall(Twins& twins, const std::vector<uint64_t>& ids, int step,
                       std::mt19937_64& rng)
{
  const bool filling = (static_cast<size_t>(step) / (2 * ids.size())) % 2 == 0;
  const uint64_t id = ids[rng() % ids.size()];
  const uint64_t other = ids[rng() % ids.size()];
  const uint64_t call = rng() % 16;
  if (call < 3)
  {
    return twins.rename(id, other);
  }
  if (call < 4)
  {
    return rng() % ids.size() == 0 ? twins.clear() : twins.at(id);
  }
  if (call < (filling ? 6u : 14u))
  {
    return twins.erase(id);
  }
  return call % 2 == 0 ? twins.insert(id) : twins.subscript(id);
}

}  // namespace

TEST(IdMap, AnswersLikeAnUnorderedMapWhateverIsDoneToIt)
{
  struct Case
  {
    const char* ids;
    Ids kind;
    size_t count;
    int seeds;
    int steps;
    int stepsPerFullCheck;
  };
  constexpr Case kCases[] = {
      {"in a row", Ids::InARow, 3, 50, 100, 1},
      {"in a row", Ids::InARow, 40, 20, 1000, 1},
      {"in a row", Ids::InARow, 5000, 1, 60'000, 5000},
      {"from one slot", Ids::FromOneSlot, 10, 100, 200, 1},
      {"from one slot", Ids::FromOneSlot, 300, 2, 3000, 100},
      {"around the end", Ids::AroundTheEnd, 10, 200, 200, 1},
      {"around the end", Ids::AroundTheEnd, 60, 20, 1000, 1},
      {"around the end", Ids::AroundTheEnd, 3000, 1, 40'000, 4000},
      {"any", Ids::Any, 12, 100, 200, 1},
      {"any", Ids::Any, 5000, 1, 60'000, 5000},
  };
  for (const Case& c : kCases)
  {
    for (int seed = 1; seed <= c.seeds; ++seed)
    {
      std::mt19937_64 rng(static_cast<uint64_t>(seed));
      const std::vector<uint64_t> ids = makeIds(c.kind, c.count, rng);
      Twins twins;
      for (int step = 0; step < c.steps; ++step)
      {
        std::string wrong = randomCall(twins, ids, step, rng);
        if (wrong.empty() && step % c.stepsPerFullCheck == 0)
        {
          wrong = twins.atAll(ids);
        }
        ASSERT_EQ(wrong, "") << c.count << " ids " << c.ids << ", seed " << seed << ", step "
                             << step;
      }
      ASSERT_EQ(twins.atAll(ids), "") << c.count << " ids " << c.ids << ", seed " << seed;
    }
  }
}

TEST(IdMap, AnEmptyOneAnswersEveryCall)
{
  IdMap<Note> map;
  for (const uint64_t id : {uint64_t{0}, uint64_t{1}, ~uint64_t{0}})
  {
    EXPECT_EQ(map.find(id), nullptr);
    EXPECT_FALSE(map.contains(id));
    EXPECT_FALSE(map.erase(id));
    map.rename(id, 5);
  }
  map.clear();
  EXPECT_TRUE(map.empty());
  EXPECT_EQ(map.size(), 0u);
}

TEST(IdMap, AskingAtAnIdThatIsNotThereThrows)
{
  IdMap<Note> map;
  EXPECT_THROW(map.at(1), std::out_of_range);
  map[1].number = 10;
  map[2].number = 20;
  EXPECT_EQ(&map.at(1), map.find(1));
  EXPECT_EQ(map.at(2).number, 20u);
  EXPECT_THROW(map.at(3), std::out_of_range);
  map.rename(1, 3);
  EXPECT_EQ(map.at(3).number, 10u);
  EXPECT_THROW(map.at(1), std::out_of_range);
  map.erase(2);
  EXPECT_THROW(map.at(2), std::out_of_range);
  map.clear();
  EXPECT_THROW(map.at(3), std::out_of_range);
}

TEST(IdMap, ARenameOfAnIdThatIsNotThereLeavesTheOther)
{
  IdMap<Note> map;
  map[2].number = 20;
  map.rename(1, 2);
  ASSERT_NE(map.find(2), nullptr);
  EXPECT_EQ(map.find(2)->number, 20u);
  map.rename(2, 2);
  ASSERT_NE(map.find(2), nullptr);
  EXPECT_EQ(map.find(2)->number, 20u);
  EXPECT_EQ(map.size(), 1u);
}

// Six ids in the last two and the first two of the 16 slots, in every
// arrangement of the slots they start from, and each of the six removed.
TEST(IdMap, AnIdRemovedFromAChainAroundTheEndHidesNoOther)
{
  constexpr std::array<uint64_t, 4> kSlots{14, 15, 0, 1};
  constexpr uint64_t kIds = 6;
  for (uint64_t arrangement = 0; arrangement < 4096; ++arrangement)
  {
    std::array<uint64_t, kIds> ids{};
    for (uint64_t i = 0; i < kIds; ++i)
    {
      ids[i] = idFromSlotOf16(kSlots[(arrangement >> (2 * i)) % 4], i);
    }
    for (const uint64_t removed : ids)
    {
      IdMap<Note> map;
      for (const uint64_t id : ids)
      {
        map[id].number = id;
      }
      ASSERT_TRUE(map.erase(removed)) << "arrangement " << arrangement;
      for (const uint64_t id : ids)
      {
        const Note* note = map.find(id);
        ASSERT_EQ(note != nullptr, id != removed)
            << "arrangement " << arrangement << ", removed " << removed << ", asked for " << id;
        ASSERT_TRUE(note == nullptr || note->number == id) << "arrangement " << arrangement;
      }
    }
  }
}

TEST(IdMap, AnErasedOrReplacedValueIsLetGoAtOnce)
{
  const auto owned = std::make_shared<int>(1);
  {
    IdMap<std::shared_ptr<int>> map;
    for (uint64_t id = 0; id < 100; ++id)
    {
      map[id] = owned;
    }
    ASSERT_EQ(owned.use_count(), 101);
    map.erase(10);
    EXPECT_EQ(owned.use_count(), 100);
    map.rename(20, 21);
    EXPECT_EQ(owned.use_count(), 99) << "the value 21 had";
    map.rename(30, 1000);
    EXPECT_EQ(owned.use_count(), 99);
    map.rename(10, 40);
    EXPECT_EQ(owned.use_count(), 99) << "there is no 10 to rename";
    map.clear();
    EXPECT_EQ(owned.use_count(), 1);
    EXPECT_EQ(map[21], nullptr);

    map[21] = owned;
    EXPECT_EQ(owned.use_count(), 2);
  }
  EXPECT_EQ(owned.use_count(), 1) << "after the map is gone";
}

TEST(IdMap, ValuesWithMemoryOfTheirOwnComeThroughGrowthAndRemoval)
{
  const auto textOf = [](uint64_t id)
  { return "a text too long to be kept inside the string, " + std::to_string(id); };
  constexpr uint64_t kIds = 3 * 700;
  IdMap<std::string> map;
  for (uint64_t id = 0; id < kIds; ++id)
  {
    ASSERT_EQ(map[id], "") << id;
    map[id] = textOf(id);
    if (id % 3 == 2)
    {
      ASSERT_TRUE(map.erase(id - 1));
    }
  }
  for (uint64_t id = 0; id < kIds; ++id)
  {
    const std::string* text = map.find(id);
    ASSERT_EQ(text == nullptr, id % 3 == 1) << id;
    ASSERT_TRUE(text == nullptr || *text == textOf(id)) << id;
  }
}

// SimulatedExecutor can be moved, and takes its map along.
TEST(IdMap, AMovedOneKeepsItsValuesAndLeavesAnEmptyOneBehind)
{
  IdMap<std::string> from;
  for (uint64_t id = 0; id < 100; ++id)
  {
    from[id] = "value " + std::to_string(id);
  }
  from.erase(50);
  const std::string* const seven = from.find(7);

  IdMap<std::string> to{std::move(from)};
  EXPECT_EQ(to.size(), 99u);
  EXPECT_EQ(to.find(7), seven);
  EXPECT_FALSE(to.contains(50));
  to[50] = "back";
  EXPECT_EQ(*to.find(99), "value 99");

  EXPECT_TRUE(from.empty());
  EXPECT_FALSE(from.contains(7));
  from[7] = "new";
  EXPECT_EQ(from.size(), 1u);
  EXPECT_EQ(*to.find(7), "value 7");
}

TEST(IdMap, IdsThatComeAndGoTakeNoMemory)
{
  SKIP_UNDER_SANITIZER();
  for (const uint64_t size : {1, 7, 8, 9, 16, 17, 100, 1000})
  {
    IdMap<Note> map;
    for (uint64_t id = 0; id < size; ++id)
    {
      map.insert(id);
    }
    CountingScope counting;
    for (uint64_t id = 0; id < 5 * size; ++id)
    {
      map.erase(id);
      map.insert(id + size);
      map.rename(id + size, id);
      map.rename(id, id + size);
      map.find(id);
    }
    EXPECT_EQ(counting.count(), 0) << size << " ids";
    EXPECT_EQ(map.size(), size);
  }
}

TEST(IdMap, ARenameOverAnotherIdGivesItsPlaceBack)
{
  SKIP_UNDER_SANITIZER();
  IdMap<Note> map;
  map.insert(0);
  map.insert(1);
  CountingScope counting;
  for (uint64_t id = 1; id <= 1000; ++id)
  {
    map.rename(id - 1, id);
    map.insert(id + 1);
  }
  EXPECT_EQ(counting.count(), 0);
  EXPECT_EQ(map.size(), 2u);
}

TEST(IdMap, TheMemoryStaysWhenTheIdsGoOneByOne)
{
  SKIP_UNDER_SANITIZER();
  for (const uint64_t size : {8, 9, 100, 1000})
  {
    IdMap<Note> map;
    for (uint64_t id = 0; id < size; ++id)
    {
      map.insert(id);
    }
    CountingScope counting;
    for (uint64_t run = 1; run <= 3; ++run)
    {
      for (uint64_t id = 0; id < size; ++id)
      {
        map.erase((run - 1) * 5000 + id);
      }
      for (uint64_t id = 0; id < size; ++id)
      {
        map.insert(run * 5000 + id);
      }
    }
    EXPECT_EQ(counting.count(), 0) << size << " ids";
    EXPECT_EQ(map.size(), size);
  }
}

TEST(IdMap, AskingForIdsThatAreThereTakesNoMemory)
{
  SKIP_UNDER_SANITIZER();
  for (uint64_t size = 1; size <= 100; ++size)
  {
    IdMap<Note> map;
    for (uint64_t id = 0; id < size; ++id)
    {
      map.insert(id);
    }
    CountingScope counting;
    for (uint64_t id = 0; id < size; ++id)
    {
      map.insert(id);
      map[id].number = id;
    }
    EXPECT_EQ(counting.count(), 0) << size << " ids";
  }
}

TEST(IdMap, TheMemoryStaysAfterClear)
{
  SKIP_UNDER_SANITIZER();
  for (const uint64_t size : {1, 8, 9, 100, 1000})
  {
    IdMap<Note> map;
    for (uint64_t id = 0; id < size; ++id)
    {
      map.insert(id);
    }
    {
      CountingScope counting;
      for (uint64_t run = 1; run <= 3; ++run)
      {
        map.clear();
        for (uint64_t id = 0; id < size; ++id)
        {
          map.insert(run * 5000 + id);
        }
      }
      EXPECT_EQ(counting.count(), 0) << size << " ids";
    }
    // The counter works: the next size up has to take memory.
    CountingScope counting;
    for (uint64_t id = 0; id < size + 16; ++id)
    {
      map.insert(50'000 + id);
    }
    EXPECT_GT(counting.count(), 0) << size << " ids";
  }
}
