/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// The market-data hot path must not allocate in steady state. Nothing used to
// check that: the property held by discipline, and the pool's arena silently
// falls back to the heap once its inline buffer is exhausted, so a book deeper
// than the pool was sized for allocated mid-session with no signal.
//
// This binary replaces the global operator new with a counter, which is why it
// is a separate executable rather than a case in a shared test binary.

#include "lrvx/aggregator/custom/footprint_bar.h"
#include "lrvx/aggregator/custom/market_profile.h"
#include "lrvx/aggregator/custom/volume_profile.h"
#include "lrvx/book/events/book_update_event.h"
#include "lrvx/book/events/trade_event.h"
#include "lrvx/engine/abstract_market_data_subscriber.h"
#include "lrvx/strategy/own_orders.h"
#include "lrvx/util/eventing/event_bus.h"
#include "lrvx/util/memory/pool.h"

#include <gtest/gtest.h>
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <limits>
#include <memory>
#include <memory_resource>
#include <new>
#include <numeric>
#include <random>
#include <string>
#include <utility>
#include <vector>

#if defined(_MSC_VER)
#include <malloc.h>  // _aligned_malloc / _aligned_free
#endif

// Replacing the global operator new is fundamentally incompatible with the
// sanitizers: they interpose new/delete themselves, so an allocation served
// by the sanitizer's operator new and released through this file's delete
// (which goes to free) is reported as alloc-dealloc-mismatch -- on gtest's
// own memory, before any lrvx code runs. Under a sanitizer build the counter
// is left alone and the cases skip; the guard still runs in every normal
// build, which is where it does its job.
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
#define SKIP_UNDER_SANITIZER()                                         \
  GTEST_SKIP() << "allocation counting replaces global operator new, " \
                  "which the sanitizers interpose; covered by the "    \
                  "non-sanitizer builds"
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

void countAllocation()
{
  if (g_counting.load(std::memory_order_relaxed))
  {
    g_allocations.fetch_add(1, std::memory_order_relaxed);
  }
}

size_t countedCalloc(size_t count)
{
  countAllocation();
  return count;
}

}  // namespace

// The book takes its memory with std::calloc, which operator new does not see.
#define calloc(count, size) calloc(countedCalloc(count), size)
#include "lrvx/book/nlevel_order_book.h"
#undef calloc

namespace
{

using namespace lrvx;

// The bus slot holds the Handle until that slot is overwritten, so a pool
// smaller than the ring drains permanently and nothing circulates. Keep the
// ring small and the pool larger than it, which is the steady state a live
// deployment is in once the ring has wrapped.
constexpr size_t kRingCapacity = 64;
constexpr size_t kPoolCapacity = 255;
constexpr int kMaxDepth = 512;

struct DepthSink : public IMarketDataSubscriber
{
  SubscriberId id() const override { return 1; }
  void onBookUpdate(const BookUpdateEvent& ev) override { seen += ev.update.bids.size(); }
  size_t seen = 0;
};

using BookPool = pool::Pool<BookUpdateEvent, kPoolCapacity>;
using TestBus = EventBus<pool::Handle<BookUpdateEvent>, kRingCapacity>;

void publish(BookPool& pool, TestBus& bus, int events, int depth)
{
  for (int i = 0; i < events; ++i)
  {
    auto handle = pool.acquire();
    if (!handle)
    {
      continue;
    }
    auto& ev = **handle;
    ev.update.symbol = 1;
    ev.update.type = BookUpdateType::DELTA;
    for (int level = 0; level < depth; ++level)
    {
      ev.update.bids.emplace_back(Price::fromDouble(100.0 - level), Quantity::fromDouble(1.0));
      ev.update.asks.emplace_back(Price::fromDouble(100.0 + level), Quantity::fromDouble(1.0));
    }
    bus.publish(std::move(*handle));
  }
}

}  // namespace

#if !LRVX_TEST_UNDER_SANITIZER

void* operator new(size_t bytes)
{
  countAllocation();
  void* p = std::malloc(bytes);
  if (!p)
  {
    throw std::bad_alloc();
  }
  return p;
}

namespace
{

// MSVC's CRT has no std::aligned_alloc, and memory from _aligned_malloc must
// go back through _aligned_free rather than free().
void* alignedAlloc(size_t bytes, size_t align)
{
#if defined(_MSC_VER)
  return _aligned_malloc(bytes, align);
#else
  const size_t rounded = ((bytes + align - 1) / align) * align;
  return std::aligned_alloc(align, rounded);
#endif
}

void alignedFree(void* p) noexcept
{
#if defined(_MSC_VER)
  _aligned_free(p);
#else
  std::free(p);
#endif
}

}  // namespace

// pmr resources allocate through the aligned overload; counting only the
// plain one is how this guard silently measured nothing at first.
void* operator new(size_t bytes, std::align_val_t align)
{
  countAllocation();
  void* p = alignedAlloc(bytes, static_cast<size_t>(align));
  if (!p)
  {
    throw std::bad_alloc();
  }
  return p;
}

void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, size_t) noexcept { std::free(p); }
void operator delete(void* p, std::align_val_t) noexcept { alignedFree(p); }
void operator delete(void* p, size_t, std::align_val_t) noexcept { alignedFree(p); }

#endif  // !LRVX_TEST_UNDER_SANITIZER

TEST(HotPathAllocation, SteadyStatePublishDoesNotAllocate)
{
  SKIP_UNDER_SANITIZER();
  auto pool = std::make_unique<BookPool>();
  TestBus bus;
  DepthSink sink;
  bus.subscribe(&sink);
  bus.start();

  publish(*pool, bus, 2000, 32);  // warm the arena and the vectors

  {
    CountingScope counting;
    publish(*pool, bus, 20000, 32);
    EXPECT_EQ(counting.count(), 0) << "market-data publish allocated in steady state";
  }

  // Guard the guard: if the pool drains, publish() skips every event and the
  // measurement above is of an empty loop rather than of the hot path. That
  // is exactly how this test read "zero allocations" while testing nothing.
  EXPECT_EQ(pool->exhaustionCount(), 0u) << "pool drained -- the test measured an idle loop";
  EXPECT_GT(pool->releaseCount(), 20000u) << "objects never circulated back to the pool";

  bus.stop();
}

// The regression that motivated this file: a book that deepens mid-session
// grows the pooled vectors, which the arena serves from the heap once its
// inline buffer runs out -- an allocation in the middle of trading.
TEST(HotPathAllocation, PrewarmAbsorbsALaterDepthIncrease)
{
  SKIP_UNDER_SANITIZER();
  auto pool = std::make_unique<BookPool>();
  TestBus bus;
  DepthSink sink;
  bus.subscribe(&sink);
  bus.start();

  pool->prewarm(
      [](BookUpdateEvent& ev)
      {
        ev.update.bids.reserve(kMaxDepth);
        ev.update.asks.reserve(kMaxDepth);
      });

  publish(*pool, bus, 500, 16);

  {
    CountingScope counting;
    publish(*pool, bus, 2000, kMaxDepth);
    EXPECT_EQ(counting.count(), 0) << "depth increase allocated despite prewarm";
  }

  bus.stop();
}

// Escaping to the heap must be observable rather than silent, so an
// undersized pool can be caught in the startup memory report.
TEST(HotPathAllocation, ArenaHeapFallbackIsCounted)
{
  // No global-new interposition here -- this reads the pool's own counter,
  // so it runs under the sanitizers too.
  auto pool = std::make_unique<BookPool>();
  const uint64_t before = pool->upstreamAllocations();

  pool->prewarm(
      [](BookUpdateEvent& ev)
      {
        ev.update.bids.reserve(8192);
        ev.update.asks.reserve(8192);
      });

  EXPECT_GT(pool->upstreamAllocations(), before)
      << "arena fell back to the heap without counting it";
  EXPECT_GT(pool->upstreamBytes(), 0u);
  EXPECT_GE(memory::CountingResource::totalAllocations(), pool->upstreamAllocations());
}

namespace
{

constexpr int kProfileLevels = 64;
constexpr int kProfilePeriods = 26;

// Every level in every expected period, from the middle of the range outwards.
template <typename Profile>
void trade(Profile& profile, int levels)
{
  for (int period = 0; period < kProfilePeriods; ++period)
  {
    for (int i = 0; i < levels; ++i)
    {
      const int offset = i % 2 == 0 ? i / 2 : -(i + 1) / 2;
      TradeEvent ev;
      ev.trade.price = Price::fromDouble(1000 + offset);
      ev.trade.quantity = Quantity::fromDouble(1 + i % 5);
      ev.trade.isBuy = i % 3 == 0;
      ev.trade.exchangeTsNs = UnixNanos::fromRaw(period * 1'800'000'000'000);
      profile.addTrade(ev);
    }
  }
}

// Everything that answers without a container of its own.
template <typename Profile>
int64_t readAll(const Profile& profile)
{
  int64_t sum = 0;
  if constexpr (requires { profile.poc(); })
  {
    sum += profile.poc().raw() + profile.valueAreaHigh().raw() + profile.valueAreaLow().raw();
  }
  if constexpr (requires { profile.currentPeriod(); })
  {
    sum += profile.initialBalanceHigh().raw() + profile.initialBalanceLow().raw() +
           profile.highPrice().raw() + profile.lowPrice().raw() +
           (profile.isPoorHigh() ? 1 : 0) + (profile.isPoorLow() ? 1 : 0);
  }
  for (int price = 900; price < 1100; ++price)
  {
    if constexpr (requires { profile.volumeAt(Price{}); })
    {
      sum += profile.volumeAt(Price::fromDouble(price)).raw();
    }
    else
    {
      sum += profile.levelAt(Price::fromDouble(price)) != nullptr ? 1 : 0;
    }
  }
  return sum;
}

template <typename Profile>
class ProfileAllocation : public ::testing::Test
{
};

using ProfileTypes = ::testing::Types<VolumeProfile<kProfileLevels>, FootprintBar<kProfileLevels>,
                                      MarketProfile<kProfileLevels, kProfilePeriods>>;
TYPED_TEST_SUITE(ProfileAllocation, ProfileTypes);

}  // namespace

TYPED_TEST(ProfileAllocation, NothingUpToTheExpectedLevels)
{
  SKIP_UNDER_SANITIZER();
  TypeParam profile;
  int64_t sum = 0;
  {
    CountingScope counting;
    trade(profile, kProfileLevels);
    sum = readAll(profile);
    EXPECT_EQ(counting.count(), 0);
  }
  EXPECT_NE(sum, 0);
  ASSERT_EQ(profile.numLevels(), static_cast<size_t>(kProfileLevels));

  // Guard the guard: growing past the expected levels has to be counted.
  {
    CountingScope counting;
    trade(profile, 10 * kProfileLevels);
    EXPECT_GT(counting.count(), 0);
  }
  ASSERT_EQ(profile.numLevels(), static_cast<size_t>(10 * kProfileLevels));

  {
    CountingScope counting;
    sum = readAll(profile);
    EXPECT_EQ(counting.count(), 0) << "reading a grown profile allocated";
  }
  EXPECT_NE(sum, 0);
}

TYPED_TEST(ProfileAllocation, TheMemoryStaysAfterClear)
{
  SKIP_UNDER_SANITIZER();
  TypeParam profile;
  trade(profile, 10 * kProfileLevels);
  {
    CountingScope counting;
    profile.clear();
    trade(profile, 10 * kProfileLevels);
    EXPECT_EQ(counting.count(), 0);
  }
  EXPECT_EQ(profile.numLevels(), static_cast<size_t>(10 * kProfileLevels));
}

TYPED_TEST(ProfileAllocation, NothingUpToTheExpectedLevelsInACopy)
{
  SKIP_UNDER_SANITIZER();
  TypeParam original;
  trade(original, 3);
  TypeParam copy = original;
  {
    CountingScope counting;
    trade(copy, kProfileLevels);
    EXPECT_EQ(counting.count(), 0);
  }
  EXPECT_EQ(copy.numLevels(), static_cast<size_t>(kProfileLevels));
}

namespace
{

constexpr int64_t kBookTickRaw = 1000000;  // 0.01

// Updates made before anything is counted, with prices in ticks.
class BookFeed
{
 public:
  BookUpdate& next(BookUpdateType type)
  {
    _events.push_back(std::make_unique<BookUpdateEvent>(std::pmr::get_default_resource()));
    _events.back()->update.type = type;
    return last();
  }
  BookUpdate& last() { return _events.back()->update; }

  void playTo(IOrderBook& book) const
  {
    for (const auto& ev : _events)
    {
      book.applyBookUpdate(*ev);
    }
  }

 private:
  std::vector<std::unique_ptr<BookUpdateEvent>> _events;
};

BookLevel at(int64_t tick, int64_t qtyRaw)
{
  return {Price::fromRaw(tick * kBookTickRaw), Quantity::fromRaw(qtyRaw)};
}

// `levels` of each side, `step` ticks apart, behind a touch at `bid` and one tick
// above it.
void snapshotOf(BookFeed& feed, int64_t bid, int64_t levels, int64_t step)
{
  BookUpdate& up = feed.next(BookUpdateType::SNAPSHOT);
  for (int64_t i = 0; i < levels; ++i)
  {
    up.bids.push_back(at(bid - i * step, 100));
    up.asks.push_back(at(bid + 1 + i * step, 100));
  }
}

constexpr int64_t kFarLevels = 6000;

// A few levels at the touch in a snapshot, and then deltas that add levels far
// behind it, most distant ones first.
void deepStretch(BookFeed& feed, int64_t bid, int64_t farLevels, int64_t step = 3)
{
  snapshotOf(feed, bid, 5, 1);
  for (int64_t i = farLevels; i > 0; i -= 10)
  {
    BookUpdate& up = feed.next(BookUpdateType::DELTA);
    for (int64_t k = 0; k < 10; ++k)
    {
      up.bids.push_back(at(bid - 1000 - (i - k) * step, 100));
      up.asks.push_back(at(bid + 1000 + (i - k) * step, 100));
    }
  }
}

}  // namespace

// 200 ticks of depth on each side, less than half of the window. The market goes
// a few windows up and down one tick at a time and is sent anew far away.
TEST(HotPathAllocation, ABookWhoseDepthFitsTheWindowNeverAllocates)
{
  SKIP_UNDER_SANITIZER();
  constexpr int64_t kDepth = 200;
  constexpr int64_t kWalk = 3 * 512;
  BookFeed feed;
  for (const int64_t start : {int64_t{100000}, int64_t{5000000}, int64_t{-100000}})
  {
    snapshotOf(feed, start, kDepth, 1);
    for (int64_t step = 1; step <= 2 * kWalk; ++step)
    {
      const bool rises = step <= kWalk;
      const int64_t bid = rises ? start + step : start + 2 * kWalk - step;
      BookUpdate& up = feed.next(BookUpdateType::DELTA);
      if (rises)
      {
        up.bids.push_back(at(bid - kDepth, 0));
        up.bids.push_back(at(bid, 100));
        up.asks.push_back(at(bid, 0));
        up.asks.push_back(at(bid + kDepth, 100));
      }
      else
      {
        up.bids.push_back(at(bid + 1, 0));
        up.bids.push_back(at(bid + 1 - kDepth, 100));
        up.asks.push_back(at(bid + 1 + kDepth, 0));
        up.asks.push_back(at(bid + 1, 100));
      }
    }
  }

  const auto book = std::make_unique<NLevelOrderBook<512>>(Price::fromRaw(kBookTickRaw));
  {
    CountingScope counting;
    feed.playTo(*book);
    EXPECT_EQ(counting.count(), 0) << "a book that fits its window allocated";
  }
  EXPECT_EQ(book->bestBid().value_or(Price{}).raw(), -100000 * kBookTickRaw);
  EXPECT_EQ(book->getBidLevels(1000).size(), size_t{kDepth});
  EXPECT_EQ(book->getAskLevels(1000).size(), size_t{kDepth});
}

// 512 levels in a row are all that the window can hold. However they come, and
// wherever they go in one update, they fit.
TEST(HotPathAllocation, ABookAsDeepAsItsWindowNeverAllocates)
{
  SKIP_UNDER_SANITIZER();
  constexpr int64_t kWidth = 512;
  constexpr int64_t kStart = 100000;
  const auto push = [](BookUpdate& up, int64_t bid, int64_t i, int64_t qty)
  {
    up.bids.push_back(at(bid - i, qty));
    up.asks.push_back(at(bid + 1 + i, qty));
  };
  for (const bool worstFirst : {false, true})
  {
    const auto nth = [&](int64_t i)
    { return worstFirst ? kWidth - 1 - i : i; };
    // The whole book moves by `jump` ticks in one delta.
    const auto move = [&](BookFeed& feed, int64_t from, int64_t jump, bool removalsFirst)
    {
      BookUpdate& up = feed.next(BookUpdateType::DELTA);
      for (const bool removal : {removalsFirst, !removalsFirst})
      {
        for (int64_t i = 0; i < kWidth; ++i)
        {
          push(up, removal ? from : from + jump, nth(i), removal ? 0 : 100);
        }
      }
    };
    for (const bool bySnapshot : {true, false})
    {
      BookFeed feed;
      if (bySnapshot)
      {
        BookUpdate& up = feed.next(BookUpdateType::SNAPSHOT);
        for (int64_t i = 0; i < kWidth; ++i)
        {
          push(up, kStart, nth(i), 100);
        }
      }
      else
      {
        for (int64_t i = 0; i < kWidth; ++i)
        {
          push(feed.next(BookUpdateType::DELTA), kStart, nth(i), 100);
        }
      }
      push(feed.next(BookUpdateType::DELTA), kStart, 0, 200);
      int64_t bid = kStart;
      for (const bool removalsFirst : {true, false})
      {
        for (const int64_t jump : {-600, 600, -5000, 5000})
        {
          move(feed, bid, jump, removalsFirst);
          bid += jump;
        }
      }

      SCOPED_TRACE(std::string(worstFirst ? "worst" : "best") + " level first, " +
                   (bySnapshot ? "in a snapshot" : "one in a delta"));
      const auto book = std::make_unique<NLevelOrderBook<512>>(Price::fromRaw(kBookTickRaw));
      {
        CountingScope counting;
        feed.playTo(*book);
        EXPECT_EQ(counting.count(), 0);
      }
      EXPECT_EQ(book->getBidLevels(1000).size(), size_t{kWidth});
      EXPECT_EQ(book->getAskLevels(1000).size(), size_t{kWidth});
    }
  }
}

// Two levels that are 511 ticks apart fit as well, also at the ends of the price range.
TEST(HotPathAllocation, TwoLevelsAWindowApartDoNotAllocate)
{
  SKIP_UNDER_SANITIZER();
  constexpr int64_t kGap = 511;
  constexpr int64_t kMax = std::numeric_limits<int64_t>::max();
  constexpr int64_t kMin = std::numeric_limits<int64_t>::min();
  const auto raw = [](int64_t priceRaw, int64_t qty)
  { return BookLevel{Price::fromRaw(priceRaw), Quantity::fromRaw(qty)}; };
  // The lower price of the bids and of the asks.
  for (const auto& [bid, ask] : {std::pair{int64_t{0}, int64_t{1000}}, {kMin, kMax - kGap}})
  {
    for (const int64_t gap : {kGap, kGap - 1, int64_t{400}})
    {
      for (const bool worstFirst : {false, true})
      {
        SCOPED_TRACE(::testing::Message() << "bids from " << bid << ", " << gap << " ticks apart, the "
                                          << (worstFirst ? "worst" : "best") << " first");
        const int64_t askBest = ask + kGap - gap;
        BookFeed feed;
        for (const bool worst : {worstFirst, !worstFirst})
        {
          BookUpdate& up = feed.next(BookUpdateType::DELTA);
          up.bids.push_back(raw(worst ? bid : bid + gap, 100));
          up.asks.push_back(raw(worst ? askBest + gap : askBest, 100));
        }
        const auto book = std::make_unique<NLevelOrderBook<512>>(Price::fromRaw(1));
        {
          CountingScope counting;
          feed.playTo(*book);
          EXPECT_EQ(counting.count(), 0);
        }
        EXPECT_EQ(book->bestBid(), Price::fromRaw(bid + gap));
        EXPECT_EQ(book->bestAsk(), Price::fromRaw(askBest));
        EXPECT_EQ(book->getBidLevels(10).size(), 2u);
        EXPECT_EQ(book->getAskLevels(10).size(), 2u);
      }
    }
  }
}

namespace
{

// Levels of one side by their distance from tick zero, one tick or more in a delta.
void deltasOf(BookFeed& feed, bool bids, int64_t zero, const std::vector<int64_t>& distances,
              size_t inOneDelta)
{
  for (size_t i = 0; i < distances.size(); ++i)
  {
    BookUpdate& up = i % inOneDelta == 0 ? feed.next(BookUpdateType::DELTA) : feed.last();
    (bids ? up.bids : up.asks).push_back(at(bids ? zero - distances[i] : zero + distances[i], 100));
  }
}

// The distances 0 to `count` - 1 in several orders.
std::vector<std::vector<int64_t>> rowsOf(int64_t count, uint64_t seed)
{
  std::vector<int64_t> bestFirst(static_cast<size_t>(count));
  std::iota(bestFirst.begin(), bestFirst.end(), 0);
  const std::vector<int64_t> worstFirst(bestFirst.rbegin(), bestFirst.rend());
  std::vector<int64_t> insideOut = bestFirst;
  std::ranges::sort(insideOut, {}, [&](int64_t distance)
                    { return std::abs(2 * distance - count); });
  std::vector<int64_t> shuffled = bestFirst;
  std::mt19937_64 random(seed);
  std::ranges::shuffle(shuffled, random);
  return {bestFirst, worstFirst, insideOut, shuffled};
}

// The window has blocks of up to 64 ticks, and may have to begin inside one.
template <size_t Levels>
void expectAWindowHoldsItsWidthAtEveryTick()
{
  constexpr int64_t kWidth = Levels;
  for (int64_t offset = 0; offset < 64; ++offset)
  {
    std::vector<std::vector<int64_t>> sides = rowsOf(kWidth, static_cast<uint64_t>(offset));
    sides.push_back({0, kWidth - 1});
    sides.push_back({kWidth - 1, 0});
    for (size_t i = 0; i < sides.size(); ++i)
    {
      for (const bool bids : {true, false})
      {
        for (const int64_t beyond : {int64_t{-1}, kWidth})
        {
          SCOPED_TRACE(::testing::Message() << Levels << " levels, " << (bids ? "bids" : "asks")
                                            << " at " << offset << ", order " << i << ", then at "
                                            << beyond);
          BookFeed feed;
          deltasOf(feed, bids, 6400 + offset, sides[i], i % 2 == 0 ? 1 : 5);
          BookFeed oneMore;
          deltasOf(oneMore, bids, 6400 + offset, {beyond}, 1);

          const auto book = std::make_unique<NLevelOrderBook<Levels>>(Price::fromRaw(kBookTickRaw));
          const auto levels = [&]
          { return (bids ? book->getBidLevels(10000) : book->getAskLevels(10000)).size(); };
          {
            CountingScope counting;
            feed.playTo(*book);
            ASSERT_EQ(counting.count(), 0);
          }
          ASSERT_EQ(levels(), sides[i].size());
          {
            CountingScope counting;
            oneMore.playTo(*book);
            ASSERT_GT(counting.count(), 0) << "more than the window can hold";
          }
          ASSERT_EQ(levels(), sides[i].size() + 1);
        }
      }
    }
  }
}

}  // namespace

// Two levels as far apart as the ends of the window, and as many levels in a row as
// it is wide, at every tick where such a side can begin and in any order.
TEST(HotPathAllocation, AWindowHoldsItsWidthWhereverItBegins)
{
  SKIP_UNDER_SANITIZER();
  ASSERT_NO_FATAL_FAILURE(expectAWindowHoldsItsWidthAtEveryTick<16>());
  ASSERT_NO_FATAL_FAILURE(expectAWindowHoldsItsWidthAtEveryTick<64>());
  ASSERT_NO_FATAL_FAILURE(expectAWindowHoldsItsWidthAtEveryTick<512>());
}

// What an update removes further on makes room for what it adds before that, however
// many far levels there are.
TEST(HotPathAllocation, AnUpdateThatReplacesFarLevelsDoesNotAllocate)
{
  SKIP_UNDER_SANITIZER();
  constexpr int64_t kStep = 1000;  // one level in a window
  for (int64_t levels = 1; levels <= 150; ++levels)
  {
    BookFeed first;
    snapshotOf(first, 0, levels + 1, kStep);
    BookFeed second;
    BookUpdate& up = second.next(BookUpdateType::DELTA);
    // One level comes and goes, the others move by a tick.
    up.bids.push_back(at(-600, 100));
    up.asks.push_back(at(600, 100));
    for (int64_t i = 1; i <= levels; ++i)
    {
      up.bids.push_back(at(-i * kStep - 1, 100));
      up.asks.push_back(at(i * kStep + 2, 100));
    }
    for (int64_t i = 1; i <= levels; ++i)
    {
      up.bids.push_back(at(-i * kStep, 0));
      up.asks.push_back(at(i * kStep + 1, 0));
    }
    up.bids.push_back(at(-600, 0));
    up.asks.push_back(at(600, 0));

    BookUpdate& shortLived = second.next(BookUpdateType::DELTA);
    for (const int64_t qty : {100, 0})
    {
      shortLived.bids.push_back(at(-600, qty));
      shortLived.asks.push_back(at(600, qty));
    }
    shortLived.bids.push_back(at(-601, 0));
    shortLived.asks.push_back(at(601, 0));

    const auto book = std::make_unique<NLevelOrderBook<512>>(Price::fromRaw(kBookTickRaw));
    first.playTo(*book);
    {
      CountingScope counting;
      second.playTo(*book);
      ASSERT_EQ(counting.count(), 0) << levels << " far levels";
    }
    ASSERT_EQ(book->getBidLevels(1000).size(), static_cast<size_t>(levels + 1));
    ASSERT_EQ(book->getAskLevels(1000).size(), static_cast<size_t>(levels + 1));
  }
}

// A snapshot deeper than the widest window takes a window and a table for each side
// before its levels are written, and the next one of its size finds them there.
TEST(HotPathAllocation, ADeepSnapshotTakesItsMemoryAtOnce)
{
  SKIP_UNDER_SANITIZER();
  constexpr int64_t kStep = 5;
  for (const auto& [levels, worstFirst] :
       {std::pair{8000, false}, {8000, true}, {20000, false}, {20000, true}})
  {
    SCOPED_TRACE(::testing::Message()
                 << levels << " levels, the " << (worstFirst ? "worst" : "best") << " first");
    BookFeed feed;
    BookUpdate& up = feed.next(BookUpdateType::SNAPSHOT);
    for (int64_t i = 0; i < levels; ++i)
    {
      const int64_t distance = (worstFirst ? levels - 1 - i : i) * kStep;
      up.bids.push_back(at(100000 - distance, 100));
      up.asks.push_back(at(100001 + distance, 100));
    }
    const auto book = std::make_unique<NLevelOrderBook<512>>(Price::fromRaw(kBookTickRaw));
    {
      CountingScope counting;
      feed.playTo(*book);
      EXPECT_GT(counting.count(), 0) << "the memory of the book is not counted";
      // For a side: the slots of the window and their marks, the far levels and their tags.
      EXPECT_LE(counting.count(), 2 * 4);
    }
    {
      CountingScope counting;
      feed.playTo(*book);
      EXPECT_EQ(counting.count(), 0) << "the same snapshot allocated again";
    }
    EXPECT_EQ(book->getBidLevels(100000).size(), static_cast<size_t>(levels));
    EXPECT_EQ(book->getAskLevels(100000).size(), static_cast<size_t>(levels));
  }
}

// Far levels need memory of their own, once: the same stretch again, or fewer far
// levels at other prices, finds it there. At 3 ticks apart they fit the widest
// window, at 40 most of them do not.
TEST(HotPathAllocation, ABookKeepsTheMemoryOfItsFarLevels)
{
  SKIP_UNDER_SANITIZER();
  for (const int64_t step : {3, 40})
  {
    SCOPED_TRACE("ticks between the levels: " + std::to_string(step));
    BookFeed deep;
    deepStretch(deep, 100000, kFarLevels, step);
    BookFeed elsewhere;
    deepStretch(elsewhere, 900000, kFarLevels / 2, step);

    const auto book = std::make_unique<NLevelOrderBook<512>>(Price::fromRaw(kBookTickRaw));
    {
      CountingScope counting;
      deep.playTo(*book);
      EXPECT_GT(counting.count(), 0) << "the memory of the book is not counted";
    }
    ASSERT_EQ(book->getBidLevels(10000).size(), size_t{kFarLevels + 5});
    ASSERT_EQ(book->getAskLevels(10000).size(), size_t{kFarLevels + 5});

    {
      CountingScope counting;
      deep.playTo(*book);
      EXPECT_EQ(counting.count(), 0) << "the same stretch allocated again";
    }
    {
      CountingScope counting;
      elsewhere.playTo(*book);
      EXPECT_EQ(counting.count(), 0) << "fewer far levels than before allocated";
    }
    {
      CountingScope counting;
      book->clear();
      deep.playTo(*book);
      EXPECT_EQ(counting.count(), 0) << "clear() gave the memory away";
    }
    EXPECT_EQ(book->getBidLevels(10000).size(), size_t{kFarLevels + 5});
  }
}

// Levels far from the touch come and go for a long time, and there are never more of
// them than at first. The places of the removed ones have to be used again: far more
// levels pass through than a table for them has places.
TEST(HotPathAllocation, NewFarLevelsUseTheMemoryOfRemovedOnes)
{
  SKIP_UNDER_SANITIZER();
  // The levels are in rows of neighbours, one row in a window.
  constexpr int64_t kRowsApart = 40000;
  for (const auto& [levels, inARow] : {std::pair<int64_t, int64_t>{64, 1}, {64, 8}, {6144, 1}, {6144, 8}, {8192, 1}, {8192, 8}})
  {
    SCOPED_TRACE(::testing::Message() << levels << " far levels, " << inARow << " in a row");
    const auto distance = [row = inARow](int64_t i)
    { return (1 + i / row) * kRowsApart + i % row; };
    const auto change = [&](BookFeed& feed, int64_t i, int64_t qty)
    {
      feed.last().bids.push_back(at(-distance(i), qty));
      feed.last().asks.push_back(at(distance(i), qty));
    };
    BookFeed first;
    snapshotOf(first, 0, 1, 1);
    for (int64_t i = 0; i < levels; ++i)
    {
      first.next(BookUpdateType::DELTA);
      change(first, i, 100);
    }
    const int64_t turns = 3 * std::max<int64_t>(levels, 1000);
    BookFeed second;
    for (int64_t i = 0; i < turns; ++i)
    {
      second.next(BookUpdateType::DELTA);
      change(second, i, 0);
      change(second, i + levels, 100);
    }

    const auto book = std::make_unique<NLevelOrderBook<512>>(Price::fromRaw(kBookTickRaw));
    first.playTo(*book);
    {
      CountingScope counting;
      second.playTo(*book);
      EXPECT_EQ(counting.count(), 0);
    }
    EXPECT_EQ(book->getBidLevels(10000).size(), static_cast<size_t>(levels + 1));
    EXPECT_EQ(book->getAskLevels(10000).size(), static_cast<size_t>(levels + 1));
    EXPECT_EQ(book->bidAtPrice(at(-distance(turns), 0).price).raw(), 100);
    EXPECT_EQ(book->bidAtPrice(at(-distance(turns - 1), 0).price).raw(), 0);
  }
}

// The touch comes and goes in a deep book, so that levels keep crossing the end of
// the window in both directions.
TEST(HotPathAllocation, AWindowThatMovesThroughADeepBookAllocatesOnce)
{
  SKIP_UNDER_SANITIZER();
  constexpr int64_t kDepth = 3000;
  BookFeed feed;
  snapshotOf(feed, 100000, kDepth, 1);
  for (const int64_t distance : {1, 100, 511, 512, 513, 5000})
  {
    for (const int64_t qty : {100, 0})
    {
      BookUpdate& up = feed.next(BookUpdateType::DELTA);
      up.bids.push_back(at(100000 + distance, qty));
      up.asks.push_back(at(100001 - distance, qty));
    }
  }
  // Down through the levels and up again.
  for (const int64_t qty : {0, 100})
  {
    for (int64_t i = 0; i < 2000; i += 20)
    {
      BookUpdate& up = feed.next(BookUpdateType::DELTA);
      for (int64_t k = i; k < i + 20; ++k)
      {
        const int64_t offset = qty == 0 ? k : 1999 - k;
        up.bids.push_back(at(100000 - offset, qty));
        up.asks.push_back(at(100001 + offset, qty));
      }
    }
  }

  const auto book = std::make_unique<NLevelOrderBook<512>>(Price::fromRaw(kBookTickRaw));
  feed.playTo(*book);
  {
    CountingScope counting;
    feed.playTo(*book);
    EXPECT_EQ(counting.count(), 0) << "the same stretch allocated again";
  }
  EXPECT_EQ(book->getBidLevels(10000).size(), size_t{kDepth});
  EXPECT_EQ(book->getAskLevels(10000).size(), size_t{kDepth});
}

// Best prices, the quantity at a price however far it is, and a fill from the levels
// near the touch.
TEST(HotPathAllocation, ReadingADeepBookDoesNotAllocate)
{
  SKIP_UNDER_SANITIZER();
  constexpr int64_t kStep = 40;
  BookFeed feed;
  deepStretch(feed, 100000, kFarLevels, kStep);
  const auto book = std::make_unique<NLevelOrderBook<512>>(Price::fromRaw(kBookTickRaw));
  feed.playTo(*book);

  int64_t sum = 0;
  {
    CountingScope counting;
    const Quantity near = Quantity::fromRaw(5 * 100);
    sum += book->consumeBids(near).first.raw() + book->consumeAsks(near).first.raw();
    for (const int64_t distance : {1000 + kStep, 1000 + kFarLevels * kStep})
    {
      sum += book->bidAtPrice(at(100000 - distance, 0).price).raw();
      sum += book->askAtPrice(at(100000 + distance, 0).price).raw();
    }
    sum += book->bestBid().has_value() + book->bestAsk().has_value() + book->mid().has_value();
    EXPECT_EQ(counting.count(), 0);
  }
  EXPECT_EQ(sum, 2 * 5 * 100 + 4 * 100 + 3);
}

// So few far levels that a small table holds them take that table and nothing else.
// The same levels again find it there, also when it is full.
TEST(HotPathAllocation, AFewFarLevelsTakeOneSmallTable)
{
  SKIP_UNDER_SANITIZER();
  constexpr int64_t kStep = 40000;  // one level in the widest window
  for (int64_t farLevels = 1; farLevels <= 64; ++farLevels)
  {
    BookFeed feed;
    snapshotOf(feed, 0, farLevels + 1, kStep);
    const auto book = std::make_unique<NLevelOrderBook<512>>(Price::fromRaw(kBookTickRaw));
    {
      CountingScope counting;
      feed.playTo(*book);
      // For a side: the far levels and their tags.
      ASSERT_EQ(counting.count(), 2 * 2) << farLevels << " far levels";
    }
    {
      CountingScope counting;
      feed.playTo(*book);
      ASSERT_EQ(counting.count(), 0) << "the same snapshot of " << farLevels << " far levels again";
    }
    ASSERT_EQ(book->getBidLevels(1000).size(), static_cast<size_t>(farLevels + 1));
    ASSERT_EQ(book->getAskLevels(1000).size(), static_cast<size_t>(farLevels + 1));
  }
}

// A side that is too deep for the window but not for the widest one has all of its
// levels in the wider window, and takes no table for thousands of them.
TEST(HotPathAllocation, ASideThatAWiderWindowHoldsTakesNoLargeTable)
{
  SKIP_UNDER_SANITIZER();
  for (const int64_t levels : {700, 5000, 20000})
  {
    for (const bool bySnapshot : {true, false})
    {
      SCOPED_TRACE(::testing::Message()
                   << levels << " levels, " << (bySnapshot ? "in a snapshot" : "one in a delta"));
      BookFeed feed;
      if (bySnapshot)
      {
        snapshotOf(feed, 100000, levels, 1);
      }
      else
      {
        for (int64_t i = 0; i < levels; ++i)
        {
          BookUpdate& up = feed.next(BookUpdateType::DELTA);
          up.bids.push_back(at(100000 - i, 100));
          up.asks.push_back(at(100001 + i, 100));
        }
      }
      const auto book = std::make_unique<NLevelOrderBook<512>>(Price::fromRaw(kBookTickRaw));
      {
        CountingScope counting;
        feed.playTo(*book);
        // For a side: the slots of the window and their marks. Levels that come one by
        // one are in a small table before that, which has its tags.
        EXPECT_LE(counting.count(), bySnapshot ? 2 * 2 : 2 * 4);
      }
      EXPECT_EQ(book->getBidLevels(100000).size(), static_cast<size_t>(levels));
      EXPECT_EQ(book->getAskLevels(100000).size(), static_cast<size_t>(levels));
    }
  }
}

// One level is far away, and the rest of the book is 200 ticks deep and goes a few
// windows up and down. The window goes with it, so the distant level stays the only
// one that needs memory.
TEST(HotPathAllocation, AWindowFollowsThePriceInABookWithADistantLevel)
{
  SKIP_UNDER_SANITIZER();
  constexpr int64_t kDepth = 200;
  constexpr int64_t kStart = 100000;
  constexpr int64_t kWalk = 5 * 512;
  constexpr int64_t kDistant = 1000000;
  BookFeed feed;
  snapshotOf(feed, kStart, kDepth, 1);
  feed.last().bids.push_back(at(kStart - kDistant, 100));
  feed.last().asks.push_back(at(kStart + kDistant, 100));
  for (int64_t step = 0; step < 4 * kWalk; ++step)
  {
    const bool rises = step < kWalk || step >= 3 * kWalk;
    const int64_t bid = kStart + (step <= kWalk       ? step
                                  : step <= 3 * kWalk ? 2 * kWalk - step
                                                      : step - 4 * kWalk);
    BookUpdate& up = feed.next(BookUpdateType::DELTA);
    if (rises)
    {
      up.bids.push_back(at(bid + 1 - kDepth, 0));
      up.bids.push_back(at(bid + 1, 100));
      up.asks.push_back(at(bid + 1, 0));
      up.asks.push_back(at(bid + 1 + kDepth, 100));
    }
    else
    {
      up.bids.push_back(at(bid, 0));
      up.bids.push_back(at(bid - kDepth, 100));
      up.asks.push_back(at(bid + kDepth, 0));
      up.asks.push_back(at(bid, 100));
    }
  }

  const auto book = std::make_unique<NLevelOrderBook<512>>(Price::fromRaw(kBookTickRaw));
  {
    CountingScope counting;
    feed.playTo(*book);
    // For a side: the far levels and their tags.
    EXPECT_EQ(counting.count(), 2 * 2);
  }
  EXPECT_EQ(book->bestBid(), at(kStart, 0).price);
  EXPECT_EQ(book->bestAsk(), at(kStart + 1, 0).price);
  EXPECT_EQ(book->getBidLevels(1000).size(), size_t{kDepth + 1});
  EXPECT_EQ(book->getAskLevels(1000).size(), size_t{kDepth + 1});
}

// Prices around a quarter of the whole range from zero, where the short way from a
// price to its key ends in the middle of a side.
TEST(HotPathAllocation, ASnapshotThatFitsTheWindowNeverAllocatesAtLargePrices)
{
  SKIP_UNDER_SANITIZER();
  constexpr int64_t kDepth = 200;
  constexpr int64_t kQuarter = int64_t{1} << 62;
  for (const int64_t tickRaw : {2, 3, 7, 1000000})
  {
    for (const auto& [bid, ask] : {std::pair{-kQuarter, kQuarter}, {kQuarter - 1000 * tickRaw, kQuarter}, {-kQuarter, 1000 * tickRaw - kQuarter}})
    {
      for (const bool worstFirst : {false, true})
      {
        SCOPED_TRACE(::testing::Message() << "raw tick " << tickRaw << ", bids at " << bid << ", the "
                                          << (worstFirst ? "worst" : "best") << " first");
        BookFeed feed;
        BookUpdate& up = feed.next(BookUpdateType::SNAPSHOT);
        for (int64_t i = 0; i < kDepth; ++i)
        {
          const int64_t offset = ((worstFirst ? kDepth - 1 - i : i) - kDepth / 2) * tickRaw;
          up.bids.push_back({Price::fromRaw(bid - offset), Quantity::fromRaw(100)});
          up.asks.push_back({Price::fromRaw(ask + offset), Quantity::fromRaw(100)});
        }
        const auto book = std::make_unique<NLevelOrderBook<512>>(Price::fromRaw(tickRaw));
        {
          CountingScope counting;
          feed.playTo(*book);
          EXPECT_EQ(counting.count(), 0);
        }
        EXPECT_EQ(book->getBidLevels(1000).size(), size_t{kDepth});
        EXPECT_EQ(book->getAskLevels(1000).size(), size_t{kDepth});
      }
    }
  }
}

// A fill or a list of levels that ends with the last level near the touch does not
// look at the far ones, which would have to be sorted for it.
TEST(HotPathAllocation, AReadThatEndsNearTheTouchLeavesTheFarLevelsAlone)
{
  SKIP_UNDER_SANITIZER();
  constexpr int64_t kNear = 5;
  BookFeed feed;
  snapshotOf(feed, 0, kNear, 1);
  for (int64_t i = 1; i <= 20; ++i)
  {
    feed.last().bids.push_back(at(-i * 40000, 100));
    feed.last().asks.push_back(at(i * 40000, 100));
  }
  const auto book = std::make_unique<NLevelOrderBook<512>>(Price::fromRaw(kBookTickRaw));
  feed.playTo(*book);
  for (int64_t count = 1; count <= kNear; ++count)
  {
    SCOPED_TRACE(::testing::Message() << count << " levels");
    const Quantity need = Quantity::fromRaw(count * 100);
    int64_t filled = 0;
    {
      CountingScope counting;
      filled = book->consumeBids(need).first.raw() + book->consumeAsks(need).first.raw();
      EXPECT_EQ(counting.count(), 0);
    }
    EXPECT_EQ(filled, 2 * need.raw());
    {
      CountingScope counting;
      const auto bids = book->getBidLevels(static_cast<size_t>(count));
      const auto asks = book->getAskLevels(static_cast<size_t>(count));
      EXPECT_EQ(counting.count(), 2) << "more than the two lists";
      EXPECT_EQ(bids.size() + asks.size(), static_cast<size_t>(2 * count));
    }
  }
}

// A new order takes the entry of the one forgotten for it.
TEST(HotPathAllocation, RememberedOrdersDoNotAllocateOnceTheRecordIsFull)
{
  SKIP_UNDER_SANITIZER();
  OwnOrders orders;
  OrderEvent ev;
  ev.exchangeTsNs = UnixNanos::fromRaw(1'700'000'000'000'000'000);
  OrderId next = 1;
  const auto trade = [&](size_t count)
  {
    for (size_t i = 0; i < count; ++i)
    {
      ev.order.id = next++;
      ev.status = OrderEventStatus::ACCEPTED;
      orders.note(ev);
      ev.status = OrderEventStatus::FILLED;
      orders.note(ev);
    }
  };
  trade(2 * OwnOrders::kFinishedKept);

  long allocations = 0;
  {
    CountingScope counting;
    trade(2 * OwnOrders::kFinishedKept);
    allocations = counting.count();
  }

  EXPECT_EQ(allocations, 0);
  EXPECT_EQ(orders.getStatus(next - 1), OrderEventStatus::FILLED);

  // The next run starts with an empty record.
  {
    CountingScope counting;
    orders.clear();
    trade(2 * OwnOrders::kFinishedKept);
    allocations = counting.count();
  }

  EXPECT_EQ(allocations, 0);
  EXPECT_EQ(orders.getStatus(next - 1), OrderEventStatus::FILLED);
}
