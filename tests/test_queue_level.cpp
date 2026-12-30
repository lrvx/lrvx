/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// The queue at the price of a resting order: how much of the market stands in
// front of it, what a trade at the price takes and who gets it, what a book
// changes. What happens when the price goes past the order is in
// test_limit_order_fills.

#include "support/simulator_harness.h"

#include <gtest/gtest.h>

#include <cstdlib>
#include <limits>
#include <map>
#include <new>
#include <optional>
#include <random>
#include <set>

// Counting allocations replaces the global operator new, which the sanitizers
// interpose themselves; the counting case skips under them.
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

#if !LRVX_TEST_UNDER_SANITIZER
namespace
{
bool gCounting = false;
size_t gAllocations = 0;

void* counted(void* block)
{
  gAllocations += gCounting ? 1 : 0;
  if (block == nullptr)
  {
    throw std::bad_alloc();
  }
  return block;
}

// MSVC has no std::aligned_alloc, and what _aligned_malloc gave goes back
// through _aligned_free.
void* alignedAlloc(std::size_t size, std::size_t alignment)
{
#if defined(_MSC_VER)
  return _aligned_malloc(size, alignment);
#else
  return std::aligned_alloc(alignment, (size + alignment - 1) / alignment * alignment);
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

void* operator new(std::size_t size) { return counted(std::malloc(size == 0 ? 1 : size)); }
void* operator new(std::size_t size, std::align_val_t alignment)
{
  return counted(alignedAlloc(size, static_cast<std::size_t>(alignment)));
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, std::align_val_t) noexcept { alignedFree(p); }
void operator delete(void* p, std::size_t, std::align_val_t) noexcept { alignedFree(p); }
#endif

using namespace lrvx;
using namespace lrvx::test_simulator;

namespace
{
constexpr QueueModel kInTurn[] = {QueueModel::TOB, QueueModel::FULL};
constexpr QueueModel kShared[] = {QueueModel::PRO_RATA, QueueModel::PRO_RATA_WITH_FIFO,
                                  QueueModel::TOP_PRO_LMM, QueueModel::PRO_RATA_WITH_PRIORITY};
constexpr QueueModel kProRata[] = {QueueModel::PRO_RATA};
constexpr QueueModel kWithFifo[] = {QueueModel::PRO_RATA_WITH_FIFO};
constexpr QueueModel kTopFirst[] = {QueueModel::TOP_PRO_LMM};
constexpr QueueModel kWithPriority[] = {QueueModel::PRO_RATA_WITH_PRIORITY};

// One raw unit of a price or a quantity.
constexpr double kUnit = 1e-8;
constexpr double kHuge = 100'000'000.0;

const Trail kNothing{};

int64_t raw(double qty) { return Quantity::fromDouble(qty).raw(); }

Trail sorted(Trail trail)
{
  std::sort(trail.begin(), trail.end());
  return trail;
}

// Either side and each of the models, with every change of the volume ahead
// reported.
void atALevel(std::span<const QueueModel> models, const std::function<void(SidedSimulator&)>& test,
              SymbolId symbol = SYM)
{
  onEitherSide(
      models,
      [&](SidedSimulator& sim)
      {
        sim.exec.setQueuePositionMinChangeFraction(0.0);
        test(sim);
      },
      symbol);
}

// The volume ahead of the order as last reported, -1 when it never was.
int64_t aheadRaw(const SidedSimulator& sim, OrderId id)
{
  const auto last = std::find_if(sim.queueUpdates.rbegin(), sim.queueUpdates.rend(),
                                 [id](const OrderEvent& ev)
                                 { return ev.order.id == id; });
  return last == sim.queueUpdates.rend() ? -1 : last->queueAhead.raw();
}

// The updates of the queue position since the last call: "1: 45 of 45".
Trail takeUpdates(SidedSimulator& sim)
{
  Trail lines;
  for (const auto& ev : std::exchange(sim.queueUpdates, {}))
  {
    std::ostringstream out;
    out << ev.order.id << ": " << ev.queueAhead.toDouble() << " of " << ev.queueTotal.toDouble();
    lines.push_back(out.str());
  }
  return lines;
}

// A book with `volume` at 100 and little next to it.
void levelOf(SidedSimulator& sim, double volume)
{
  sim.levels({{100.0, volume}, {99.0, 7.0}}, {{101.0, 5.0}});
}

// A book in which nobody is at 100.
void noLevel(SidedSimulator& sim) { sim.levels({{99.0, 7.0}}, {{101.0, 5.0}}); }

// Calls `act` inside the callback of the first fill of order `id`.
void onFirstFillOf(SidedSimulator& sim, OrderId id, const std::function<void()>& act)
{
  sim.strategy = [&sim, id, act](const OrderEvent& ev)
  {
    if (ev.order.id == id && (ev.status == OrderEventStatus::FILLED ||
                              ev.status == OrderEventStatus::PARTIALLY_FILLED))
    {
      const auto once = std::exchange(sim.strategy, nullptr);
      act();
    }
  };
}
}  // namespace

// === The volume ahead of an order that arrives ===

TEST(QueueLevel, AnOrderStandsBehindWhatTheBookShowedAtItsPrice)
{
  atALevel(kInTurn,
           [](SidedSimulator& sim)
           {
             sim.levels({{100.0, 10.0}, {99.0, 500.0}}, {{101.0, 5.0}});
             sim.rest(sim.order(1, 1.0, 99.0));
             sim.print(99.0, 499.0);
             EXPECT_EQ(sim.take(), kNothing);
             EXPECT_EQ(aheadRaw(sim, 1), raw(1.0));
             sim.print(99.0, 1.5);
             EXPECT_EQ(sim.take(), (Trail{"PARTIALLY_FILLED 1 0.5@99 maker"}));
           });
}

TEST(QueueLevel, EveryLevelOfTheBookCountsWhateverTheDepthOfTheModel)
{
  Simulator::Levels ours;
  for (int i = 0; i < 20; ++i)
  {
    ours.emplace_back(100.0 - i, 10.0 + 3.0 * i);
  }
  for (const size_t depth : {1, 8})
  {
    for (const auto& [price, volume] : ours)
    {
      SCOPED_TRACE(std::to_string(price) + ", depth " + std::to_string(depth));
      atALevel(kInTurn,
               [&](SidedSimulator& sim)
               {
                 sim.exec.setQueueModel(sim.model, depth);
                 sim.levels(ours, {{101.0, 5.0}});
                 sim.rest(sim.order(1, 1.0, price));
                 sim.print(price, volume);
                 EXPECT_EQ(sim.filledRaw(1), 0);
                 sim.print(price, 1.0);
                 EXPECT_EQ(sim.filledRaw(1), raw(1.0));
               });
    }
  }
}

TEST(QueueLevel, TheVolumeOfTheArrivalCountsNotTheOneOfTheSubmit)
{
  atALevel(kInTurn,
           [](SidedSimulator& sim)
           {
             sim.exec.setSubmitAckLatency(100, 0);
             sim.levels({{100.0, 10.0}, {99.0, 500.0}}, {{101.0, 5.0}});
             sim.exec.submitOrder(sim.order(1, 1.0, 99.0));
             sim.at(50).levels({{100.0, 10.0}, {99.0, 300.0}}, {{101.0, 5.0}});
             sim.at(150).levels({{100.0, 10.0}, {99.0, 300.0}}, {{101.0, 5.0}});
             EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "ACCEPTED 1"}));
             sim.at(160).print(99.0, 300.0);
             EXPECT_EQ(sim.take(), kNothing);
             sim.at(170).print(99.0, 1.0);
             EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@99 maker"}));
           });
}

TEST(QueueLevel, NobodyIsAheadBetweenTwoLevelsOrInFrontOfTheBest)
{
  for (const double price : {100.0, 99.0 + kUnit, 98.0, 97.0 + kUnit})
  {
    SCOPED_TRACE(price);
    atALevel(kInTurn,
             [&](SidedSimulator& sim)
             {
               sim.levels({{99.0, 10.0}, {97.0, 10.0}}, {{101.0, 5.0}});
               sim.rest(sim.order(1, 1.0, price));
               sim.print(price, 0.25);
               EXPECT_EQ(sim.filledRaw(1), raw(0.25));
               sim.print(price, 5.0);
               EXPECT_EQ(sim.filledRaw(1), raw(1.0));
               EXPECT_EQ(sim.exec.fills().size(), 2u);
             });
  }
}

TEST(QueueLevel, NobodyIsAheadOnASideTheBookShowedEmpty)
{
  atALevel(kInTurn,
           [](SidedSimulator& sim)
           {
             sim.levels({}, {{101.0, 5.0}});
             sim.rest(sim.order(1, 1.0, 98.0));
             sim.print(98.0, 1.0);
             EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@98 maker"}));
           });
}

TEST(QueueLevel, AnOrderThatJoinsAWaitingOneAfterATradeStandsBehindWhatIsLeft)
{
  atALevel(kInTurn,
           [](SidedSimulator& sim)
           {
             levelOf(sim, 10.0);
             sim.rest(sim.order(1, 1.0, 100.0));
             sim.print(100.0, 4.0);
             sim.rest(sim.order(2, 1.0, 100.0));
             sim.print(100.0, 7.0);
             EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@100 maker"}));
             sim.print(100.0, 1.0);
             EXPECT_EQ(sim.take(), (Trail{"FILLED 2 1@100 maker"}));
           });
}

TEST(QueueLevel, ATopOfTheBookSaysNothingOfTheLevelsBehindIt)
{
  atALevel(kInTurn,
           [](SidedSimulator& sim)
           {
             sim.levels({{100.0, 10.0}, {99.0, 500.0}}, {{101.0, 5.0}});
             sim.rest(sim.order(1, 1.0, 99.0));
             sim.top({{100.0, 10.0}, {99.0, 1.0}}, {{101.0, 5.0}});
             sim.print(99.0, 100.0);
             EXPECT_EQ(sim.take(), kNothing);
             EXPECT_EQ(aheadRaw(sim, 1), raw(400.0));
           });
}

TEST(QueueLevel, TheLevelsOfABookMayComeInAnyOrder)
{
  atALevel(kInTurn,
           [](SidedSimulator& sim)
           {
             sim.rest(sim.order(1, 1.0, 99.0));
             sim.levels({{98.0, 3.0}, {100.0, 10.0}, {99.0, 7.0}}, {{102.0, 1.0}, {101.0, 5.0}});
             sim.rest(sim.order(2, 1.0, 98.0));
             EXPECT_EQ(aheadRaw(sim, 1), raw(7.0));
             sim.print(99.0, 7.5);
             EXPECT_EQ(sim.take(), (Trail{"PARTIALLY_FILLED 1 0.5@99 maker"}));
             sim.exec.submitOrder(sim.order(3, 6.0, 102.0));
             EXPECT_EQ(without(sim.take(), {"SUBMITTED", "ACCEPTED"}),
                       (Trail{"FILLED 3 6@101.167 taker"}));
             sim.print(98.0, 3.5);
             EXPECT_EQ(sim.trailOf(2), (Trail{describe(sim.events.back())}));
             EXPECT_EQ(sim.filledRaw(2), raw(0.5));
           });
}

// What a top of the book says of the levels an update before it showed.
TEST(QueueLevel, ATopOfTheBookNarrowsTheBookBeforeIt)
{
  struct Case
  {
    const char* name;
    Simulator::Levels before;
    Simulator::Levels top;
    double price;
    bool nobodyThere;
  };
  const Case cases[] = {
      {"better than the top", {{100.0, 10.0}, {99.0, 5.0}}, {{99.0, 5.0}}, 100.0, true},
      {"between the book and a top past it", {{100.0, 10.0}, {99.0, 5.0}}, {{97.0, 5.0}}, 98.0, true},
      {"behind a top past the book", {{100.0, 10.0}, {99.0, 5.0}}, {{97.0, 5.0}}, 96.0, false},
      {"behind the top of a side that was empty", {}, {{100.0, 5.0}}, 99.0, false},
      {"a side that is empty now", {{100.0, 10.0}}, {}, 98.0, true},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.name);
    atALevel(kInTurn,
             [&](SidedSimulator& sim)
             {
               sim.levels(c.before, {{101.0, 5.0}});
               sim.top(c.top, {{101.0, 5.0}});
               sim.rest(sim.order(1, 1.0, c.price));
               sim.print(c.price, 1.0);
               EXPECT_EQ(sim.filledRaw(1), c.nobodyThere ? raw(1.0) : 0);
             });
  }
}

// === Prices the data says nothing about ===

namespace
{
struct Play
{
  const char* name;
  std::function<void(SidedSimulator&)> play;
};

// Ways to know nothing of the volume at 98.
const std::vector<Play>& unknownAt98()
{
  static const std::vector<Play> plays{
      {"no data", [](SidedSimulator&) {}},
      {"trades only", [](SidedSimulator& sim)
       { sim.print(101.0, 1.0); }},
      {"deeper than the book", [](SidedSimulator& sim)
       { sim.levels({{100.0, 10.0}, {99.0, 10.0}, {98.0 + kUnit, 10.0}}, {{101.0, 5.0}}); }},
      {"deeper than the top of the book", [](SidedSimulator& sim)
       { sim.top({{99.0, 10.0}}, {{101.0, 5.0}}); }},
      {"after a bar", [](SidedSimulator& sim)
       {
         sim.levels({{100.0, 10.0}, {98.0, 5.0}}, {{101.0, 5.0}});
         sim.step(100.0);
       }},
  };
  return plays;
}
}  // namespace

TEST(QueueLevel, OnALevelNobodyReportedATradeAtThePriceFillsNothing)
{
  for (const Play& before : unknownAt98())
  {
    SCOPED_TRACE(before.name);
    atALevel(kModelsWithAQueue,
             [&](SidedSimulator& sim)
             {
               before.play(sim);
               sim.rest(sim.order(1, 1.0, 98.0));
               sim.rest(sim.order(2, 1.0, 98.0));
               sim.print(98.0, 1000.0);
               sim.lift(98.0, 1000.0);
               // Updates that end above the order.
               sim.levels({{100.0, 10.0}, {99.0, 7.0}}, {{101.0, 5.0}});
               sim.top({{100.0, 3.0}}, {{101.0, 5.0}});
               sim.print(98.0, 1000.0);
               EXPECT_EQ(sim.take(), kNothing);
               EXPECT_EQ(takeUpdates(sim), kNothing);

               sim.print(98.0 - kUnit, 0.1);
               ASSERT_EQ(sim.events.size(), 2u);
               for (const auto& ev : sim.events)
               {
                 EXPECT_EQ(ev.queueAhead.raw(), 0);
                 EXPECT_EQ(ev.queueTotal.raw(), 0);
               }
               EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@98 maker", "FILLED 2 1@98 maker"}));
             });
  }
}

TEST(QueueLevel, TheFirstUpdateThatReachesThePricePutsItsVolumeAhead)
{
  struct Case
  {
    const char* name;
    std::function<void(SidedSimulator&)> update;
    double ahead;
  };
  const Case cases[] = {
      {"the level", [](SidedSimulator& sim)
       { sim.levels({{100.0, 10.0}, {98.0, 50.0}}, {{101.0, 5.0}}); }, 50.0},
      {"the top is the level", [](SidedSimulator& sim)
       { sim.top({{98.0, 20.0}}, {{101.0, 5.0}}); }, 20.0},
      {"levels around it", [](SidedSimulator& sim)
       { sim.levels({{100.0, 10.0}, {97.0, 5.0}}, {{101.0, 5.0}}); }, 0.0},
      {"levels behind it", [](SidedSimulator& sim)
       { sim.levels({{97.0, 5.0}}, {{101.0, 5.0}}); }, 0.0},
      {"the top is behind it", [](SidedSimulator& sim)
       { sim.top({{97.0, 5.0}}, {{101.0, 5.0}}); }, 0.0},
      {"an empty side", [](SidedSimulator& sim)
       { sim.levels({}, {{101.0, 5.0}}); }, 0.0},
      {"an empty top", [](SidedSimulator& sim)
       { sim.top({}, {{101.0, 5.0}}); }, 0.0},
  };
  for (const Play& before : unknownAt98())
  {
    for (const Case& c : cases)
    {
      SCOPED_TRACE(std::string(before.name) + ", then " + c.name);
      atALevel(kInTurn,
               [&](SidedSimulator& sim)
               {
                 before.play(sim);
                 sim.rest(sim.order(1, 1.0, 98.0));
                 sim.rest(sim.order(2, 2.0, 98.0));
                 sim.print(98.0, 1000.0);
                 c.update(sim);
                 if (c.ahead > 0.0)
                 {
                   EXPECT_EQ(aheadRaw(sim, 1), raw(c.ahead));
                   EXPECT_EQ(aheadRaw(sim, 2), raw(c.ahead));
                   sim.print(98.0, c.ahead);
                   EXPECT_EQ(sim.take(), kNothing);
                 }
                 sim.print(98.0, 1.5);
                 EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@98 maker", "PARTIALLY_FILLED 2 0.5@98 maker"}));
               });
    }
  }
}

TEST(QueueLevel, OnALevelJustReportedTheProRataModelsShareWithAllOfIt)
{
  for (const Play& before : unknownAt98())
  {
    SCOPED_TRACE(before.name);
    atALevel(kShared,
             [&](SidedSimulator& sim)
             {
               before.play(sim);
               sim.rest(sim.order(1, 1.0, 98.0));
               sim.levels({{100.0, 10.0}, {98.0, 99.0}}, {{101.0, 5.0}});
               sim.print(98.0, 1.0);
               EXPECT_EQ(sim.filledRaw(1), raw(sim.model == QueueModel::TOP_PRO_LMM ? 0.006 : 0.01));
             });
  }
}

TEST(QueueLevel, ABarLeavesTheOrdersThatWaitTheirPlace)
{
  atALevel(kInTurn,
           [](SidedSimulator& sim)
           {
             levelOf(sim, 50.0);
             sim.rest(sim.order(1, 1.0, 100.0));
             sim.step(100.5);
             sim.print(100.0, 20.0);
             EXPECT_EQ(sim.take(), kNothing);
             levelOf(sim, 30.0);
             sim.print(100.0, 30.0);
             EXPECT_EQ(sim.take(), kNothing);
             sim.print(100.0, 1.0);
             EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@100 maker"}));
           });
}

// === What a book update says about a level it does not show ===

TEST(QueueLevel, AMissingLevelIsEmptyOnlyWithinTheReachOfTheUpdate)
{
  struct Case
  {
    const char* name;
    bool wholeBook;
    Simulator::Levels ours;
    double ahead;
  };
  const Case cases[] = {
      {"inside", true, {{100.0, 10.0}, {97.0, 5.0}}, 0.0},
      {"better than the best", true, {{97.0, 5.0}}, 0.0},
      {"empty side", true, {}, 0.0},
      {"of nothing, inside", true, {{100.0, 10.0}, {98.0, 0.0}, {97.0, 5.0}}, 0.0},
      {"of nothing, the deepest", true, {{100.0, 10.0}, {98.0, 0.0}}, 0.0},
      {"deeper than the update", true, {{100.0, 10.0}, {99.0, 3.0}}, 50.0},
      {"one unit deeper", true, {{100.0, 10.0}, {98.0 + kUnit, 3.0}}, 50.0},
      {"deeper than the top", false, {{100.0, 10.0}}, 50.0},
      {"better than the top", false, {{97.0, 5.0}}, 0.0},
      {"empty top", false, {}, 0.0},
      {"the top itself", false, {{98.0, 30.0}}, 30.0},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.name);
    atALevel(kInTurn,
             [&](SidedSimulator& sim)
             {
               sim.levels({{100.0, 10.0}, {99.0, 10.0}, {98.0, 50.0}, {97.0, 5.0}}, {{101.0, 5.0}});
               sim.rest(sim.order(1, 1.0, 98.0));
               for (int i = 0; i < 2; ++i)
               {
                 c.wholeBook ? sim.levels(c.ours, {{101.0, 5.0}}) : sim.top(c.ours, {{101.0, 5.0}});
               }
               if (c.ahead > 0.0)
               {
                 sim.print(98.0, c.ahead);
                 EXPECT_EQ(sim.take(), kNothing);
               }
               sim.print(98.0, 1.0);
               EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@98 maker"}));
             });
  }
}

TEST(QueueLevel, ALevelThatComesBackStandsBehindTheOrder)
{
  atALevel(kInTurn,
           [](SidedSimulator& sim)
           {
             levelOf(sim, 50.0);
             sim.rest(sim.order(1, 1.0, 100.0));
             noLevel(sim);
             levelOf(sim, 40.0);
             sim.rest(sim.order(2, 1.0, 100.0));
             sim.print(100.0, 1.0);
             EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@100 maker"}));
             sim.print(100.0, 40.0);
             EXPECT_EQ(sim.take(), kNothing);
             sim.print(100.0, 1.0);
             EXPECT_EQ(sim.take(), (Trail{"FILLED 2 1@100 maker"}));
           });
}

TEST(QueueLevel, ALevelOutOfReachIsComparedWithWhatWasLastKnownOfIt)
{
  atALevel(kInTurn,
           [](SidedSimulator& sim)
           {
             sim.levels({{100.0, 1.0}, {98.0, 10.0}}, {{101.0, 5.0}});
             sim.rest(sim.order(1, 1.0, 98.0));
             sim.levels({{100.0, 1.0}, {98.0, 40.0}}, {{101.0, 5.0}});
             sim.levels({{100.0, 1.0}, {99.0, 1.0}}, {{101.0, 5.0}});
             sim.top({{100.0, 1.0}}, {{101.0, 5.0}});
             sim.levels({{100.0, 1.0}, {98.0, 20.0}}, {{101.0, 5.0}});
             EXPECT_EQ(aheadRaw(sim, 1), raw(5.0));
             sim.print(98.0, 5.0);
             EXPECT_EQ(sim.take(), kNothing);
             sim.print(98.0, 1.0);
             EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@98 maker"}));
           });
}

// === A trade at the price, first come first served ===

TEST(QueueLevel, ATradeGoesOnceAlongTheQueue)
{
  struct Case
  {
    const char* name;
    std::vector<double> trades;
    Trail expected;
  };
  const Case cases[] = {
      {"both", {12.0}, {"FILLED 1 1@100 maker", "FILLED 2 1@100 maker"}},
      {"the first", {11.0}, {"FILLED 1 1@100 maker"}},
      {"both by two trades", {10.0, 2.0}, {"FILLED 1 1@100 maker", "FILLED 2 1@100 maker"}},
      {"the market", {10.0}, {}},
      {"half of the first", {10.5}, {"PARTIALLY_FILLED 1 0.5@100 maker"}},
      {"half of the second", {11.5}, {"FILLED 1 1@100 maker", "PARTIALLY_FILLED 2 0.5@100 maker"}},
      {"much more", {1000.0}, {"FILLED 1 1@100 maker", "FILLED 2 1@100 maker"}},
      {"three trades", {4.0, 4.0, 4.0}, {"FILLED 1 1@100 maker", "FILLED 2 1@100 maker"}},
      {"halves",
       {10.5, 0.75, 0.75},
       {"PARTIALLY_FILLED 1 0.5@100 maker", "FILLED 1 0.5@100 maker",
        "PARTIALLY_FILLED 2 0.25@100 maker", "FILLED 2 0.75@100 maker"}},
  };
  for (const SymbolId symbol : {SYM, SymbolId{255}, SymbolId{256}, SymbolId{100'000}})
  {
    for (const Case& c : cases)
    {
      SCOPED_TRACE(std::string(c.name) + ", symbol " + std::to_string(symbol));
      atALevel(
          kInTurn,
          [&](SidedSimulator& sim)
          {
            levelOf(sim, 10.0);
            sim.rest(sim.order(1, 1.0, 100.0));
            sim.rest(sim.order(2, 1.0, 100.0));
            for (const double qty : c.trades)
            {
              sim.print(100.0, qty);
            }
            EXPECT_EQ(sim.take(), c.expected);
          },
          symbol);
    }
  }
}

TEST(QueueLevel, ATradePassesTheMarketBetweenOurOrders)
{
  struct Case
  {
    const char* name;
    std::vector<double> trades;
    Trail expected;
  };
  const Case cases[] = {
      {"the first", {11.0}, {"FILLED 1 1@100 maker"}},
      {"up to the second", {16.0}, {"FILLED 1 1@100 maker"}},
      {"half of the second", {16.5}, {"FILLED 1 1@100 maker", "PARTIALLY_FILLED 2 0.5@100 maker"}},
      {"both", {17.0}, {"FILLED 1 1@100 maker", "FILLED 2 1@100 maker"}},
      {"up to the third", {24.0}, {"FILLED 1 1@100 maker", "FILLED 2 1@100 maker"}},
      {"all", {25.0}, {"FILLED 1 1@100 maker", "FILLED 2 1@100 maker", "FILLED 3 1@100 maker"}},
      {"one after the other",
       {10.0, 1.0, 5.0, 1.0, 7.0, 0.5, 0.5},
       {"FILLED 1 1@100 maker", "FILLED 2 1@100 maker", "PARTIALLY_FILLED 3 0.5@100 maker",
        "FILLED 3 0.5@100 maker"}},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.name);
    atALevel(kInTurn,
             [&](SidedSimulator& sim)
             {
               OrderId id = 0;
               for (const double volume : {10.0, 15.0, 22.0})
               {
                 levelOf(sim, volume);
                 sim.rest(sim.order(++id, 1.0, 100.0));
               }
               for (const double qty : c.trades)
               {
                 sim.print(100.0, qty);
               }
               EXPECT_EQ(sim.take(), c.expected);
             });
  }
}

TEST(QueueLevel, ATradeTouchesTheOrdersAtItsPriceOnTheSideItsAggressorHit)
{
  atALevel(kInTurn,
           [](SidedSimulator& sim)
           {
             sim.levels({{100.0, 10.0}, {99.0, 10.0}}, {{100.5, 20.0}});
             Order quote = sim.order(2, 1.0, 100.5);
             quote.side = sim.side == Side::BUY ? Side::SELL : Side::BUY;
             sim.rest(sim.order(1, 1.0, 100.0));
             sim.rest(quote);
             sim.rest(sim.order(3, 1.0, 99.0));
             sim.lift(100.0, 500.0);
             sim.print(100.5, 500.0);
             EXPECT_EQ(sim.take(), kNothing);
             EXPECT_EQ(aheadRaw(sim, 1), -1);
             sim.print(100.0, 10.0);
             sim.lift(100.5, 20.0);
             EXPECT_EQ(sim.take(), kNothing);
             sim.print(100.0, 5.0);
             EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@100 maker"}));
             sim.lift(100.5, 5.0);
             EXPECT_EQ(sim.take(), (Trail{"FILLED 2 1@100.5 maker"}));
             sim.print(99.0, 10.0);
             EXPECT_EQ(sim.take(), kNothing);
             sim.print(99.0, 1.0);
             EXPECT_EQ(sim.take(), (Trail{"FILLED 3 1@99 maker"}));
           });
}

TEST(QueueLevel, ACancelledOrderLeavesItsPlaceToTheNext)
{
  atALevel(kInTurn,
           [](SidedSimulator& sim)
           {
             levelOf(sim, 10.0);
             sim.rest(sim.order(1, 3.0, 100.0));
             sim.rest(sim.order(2, 1.0, 100.0));
             sim.rest(sim.order(3, 1.0, 100.0));
             sim.exec.cancelOrder(2);
             sim.print(100.0, 11.0);
             EXPECT_EQ(sim.take(), (Trail{"CANCELED 2", "PARTIALLY_FILLED 1 1@100 maker"}));
             sim.exec.cancelOrder(1);
             sim.print(100.0, 1.0);
             EXPECT_EQ(sim.take(), (Trail{"CANCELED 1", "FILLED 3 1@100 maker"}));
           });
}

TEST(QueueLevel, TheSmallestAndTheLargestQuantitiesTradeToTheUnit)
{
  for (const double lot : {kUnit, kHuge})
  {
    SCOPED_TRACE(lot);
    atALevel(kInTurn,
             [&](SidedSimulator& sim)
             {
               const Quantity one = Quantity::fromDouble(lot);
               levelOf(sim, lot);
               sim.rest(sim.order(1, lot, 100.0));
               sim.rest(sim.order(2, 3 * lot, 100.0));
               sim.print(100.0, one);
               EXPECT_EQ(sim.exec.fills().size(), 0u);
               sim.print(100.0, Quantity::fromRaw(2 * one.raw()));
               EXPECT_EQ(sim.filledRaw(1), one.raw());
               EXPECT_EQ(sim.filledRaw(2), one.raw());
               sim.print(100.0, Quantity::fromRaw(2 * one.raw() - 1));
               EXPECT_EQ(sim.filledRaw(2), 3 * one.raw() - 1);
               sim.print(100.0, Quantity::fromRaw(1));
               EXPECT_EQ(sim.filledRaw(2), 3 * one.raw());
               EXPECT_FALSE(sim.listed(2));
             });
  }
}

// === A strategy that acts inside a fill at the level ===

TEST(QueueLevel, AFillCanTakeTheNextOrderOutOfTheTrade)
{
  for (const bool cancels : {true, false})
  {
    SCOPED_TRACE(cancels ? "cancelled" : "moved");
    atALevel(kInTurn,
             [&](SidedSimulator& sim)
             {
               levelOf(sim, 10.0);
               for (const OrderId id : {1, 2, 3})
               {
                 sim.rest(sim.order(id, 1.0, 100.0));
               }
               onFirstFillOf(sim, 1, [&]
                             { cancels ? sim.exec.cancelOrder(2)
                                       : sim.exec.replaceOrder(2, sim.order(2, 1.0, 95.0)); });
               sim.print(100.0, 13.0);
               EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@100 maker", cancels ? "CANCELED 2" : "REPLACED 2->2",
                                            "FILLED 3 1@100 maker"}));
               EXPECT_EQ(sim.left(2), cancels ? 0.0 : 1.0);
             });
  }
}

TEST(QueueLevel, AnOrderAFillAddsToTheLevelIsNotPartOfTheTrade)
{
  for (const OrderId added : {OrderId{9}, OrderId{1}})
  {
    SCOPED_TRACE(added == 1 ? "under the id of the filled one" : "under a new id");
    const std::string id = std::to_string(added);
    atALevel(kInTurn,
             [&](SidedSimulator& sim)
             {
               levelOf(sim, 10.0);
               sim.rest(sim.order(1, 1.0, 100.0));
               sim.rest(sim.order(2, 1.0, 100.0));
               onFirstFillOf(sim, 1, [&]
                             { sim.exec.submitOrder(sim.order(added, 2.0, 100.0)); });
               sim.print(100.0, 100.0);
               EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@100 maker", "SUBMITTED " + id, "ACCEPTED " + id,
                                            "FILLED 2 1@100 maker"}));
               EXPECT_EQ(sim.left(added), 2.0);
             });
  }
}

TEST(QueueLevel, AFillThatCancelsItsNeighbourKeepsItOutOfAProRataTrade)
{
  atALevel(kShared,
           [](SidedSimulator& sim)
           {
             levelOf(sim, 8.0);
             sim.rest(sim.order(1, 1.0, 100.0));
             sim.rest(sim.order(2, 1.0, 100.0));
             onFirstFillOf(sim, 1, [&]
                           { sim.exec.cancelOrder(2); });
             sim.print(100.0, 1.0);
             EXPECT_EQ(sim.take(), (Trail{sim.model == QueueModel::TOP_PRO_LMM
                                              ? "PARTIALLY_FILLED 1 0.06@100 maker"
                                              : "PARTIALLY_FILLED 1 0.1@100 maker",
                                          "CANCELED 2"}));
             EXPECT_FALSE(sim.listed(2));
           });
}

TEST(QueueLevel, TheNextEventInsideAFillFillsNobodyTwice)
{
  const Play plays[] = {
      {"a trade", [](SidedSimulator& sim)
       { sim.print(100.0, 5.0); }},
      {"a trade that goes through", [](SidedSimulator& sim)
       { sim.print(99.0, 1.0); }},
      {"a book without the level", [](SidedSimulator& sim)
       { noLevel(sim); }},
      {"a book with more", [](SidedSimulator& sim)
       { levelOf(sim, 50.0); }},
  };
  for (const Play& inside : plays)
  {
    SCOPED_TRACE(inside.name);
    atALevel(kInTurn,
             [&](SidedSimulator& sim)
             {
               levelOf(sim, 10.0);
               for (const OrderId id : {1, 2, 3})
               {
                 sim.rest(sim.order(id, 1.0, 100.0));
               }
               onFirstFillOf(sim, 1, [&]
                             { inside.play(sim); });
               sim.print(100.0, 13.0);
               EXPECT_EQ(sorted(sim.take()), (Trail{"FILLED 1 1@100 maker", "FILLED 2 1@100 maker",
                                                    "FILLED 3 1@100 maker"}));
             });
  }
}

// === A level that gets smaller or larger without a trade ===

TEST(QueueLevel, ALevelThatShrinksTakesTheSameShareFromTheVolumeAhead)
{
  struct Case
  {
    double ahead;
    double from;
    double to;
    int64_t expectedRaw;
  };
  const Case cases[] = {
      {10.0, 30.0, 10.0, 333'333'333},
      {10.0, 10.0, 5.0, 500'000'000},
      {10.0, 30.0, 20.0, 666'666'666},
      {10.0, 30.0, 0.0, 0},
      {1000.0, 1000.0, 999.0, 99'900'000'000},
      {500.0, 1000.0, 999.0, 49'950'000'000},
      {999.0, 1000.0, 1000.0 - kUnit, 99'899'999'999},
      {kHuge, kHuge, kHuge - 1.0, raw(kHuge) - raw(1.0)},
      {kHuge, 2 * kHuge, 1.5 * kHuge, raw(0.75 * kHuge)},
      {kHuge / 2, kHuge, kUnit, 0},
      {kUnit, 2 * kUnit, kUnit, 0},
      {2 * kUnit, 3 * kUnit, 2 * kUnit, 1},
      {3 * kUnit, 4 * kUnit, 3 * kUnit, 2},
  };
  for (const Case& c : cases)
  {
    std::ostringstream name;
    name << c.ahead << " of " << c.from << ", falls to " << c.to;
    SCOPED_TRACE(name.str());
    atALevel(kInTurn,
             [&](SidedSimulator& sim)
             {
               levelOf(sim, c.ahead);
               sim.rest(sim.order(1, 1.0, 100.0));
               levelOf(sim, c.from);
               levelOf(sim, c.to);
               EXPECT_EQ(aheadRaw(sim, 1), c.expectedRaw);
               if (c.expectedRaw > 0)
               {
                 sim.print(100.0, Quantity::fromRaw(c.expectedRaw));
                 EXPECT_EQ(sim.filledRaw(1), 0);
               }
               sim.print(100.0, Quantity::fromRaw(1));
               EXPECT_EQ(sim.filledRaw(1), 1);
             });
  }
}

TEST(QueueLevel, TheVolumeAheadShrinksForEachOrderByItself)
{
  atALevel(kInTurn,
           [](SidedSimulator& sim)
           {
             levelOf(sim, 10.0);
             for (OrderId id = 1; id <= 5; ++id)
             {
               sim.rest(sim.order(id, 1.0, 100.0));
             }
             levelOf(sim, 5.0);
             for (OrderId id = 1; id <= 5; ++id)
             {
               EXPECT_EQ(aheadRaw(sim, id), raw(5.0)) << id;
             }
             sim.print(100.0, 9.5);
             EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@100 maker", "FILLED 2 1@100 maker",
                                          "FILLED 3 1@100 maker", "FILLED 4 1@100 maker",
                                          "PARTIALLY_FILLED 5 0.5@100 maker"}));
           });
}

TEST(QueueLevel, OrdersFromDifferentTimesKeepTheirSharesOfAShrinkingLevel)
{
  atALevel(kInTurn,
           [](SidedSimulator& sim)
           {
             levelOf(sim, 10.0);
             sim.rest(sim.order(1, 1.0, 100.0));
             levelOf(sim, 30.0);
             sim.rest(sim.order(2, 1.0, 100.0));
             levelOf(sim, 15.0);
             EXPECT_EQ(aheadRaw(sim, 1), raw(5.0));
             EXPECT_EQ(aheadRaw(sim, 2), raw(15.0));
             levelOf(sim, 10.0);
             EXPECT_EQ(aheadRaw(sim, 1), 333'333'333);
             EXPECT_EQ(aheadRaw(sim, 2), raw(10.0));
             sim.print(100.0, 11.5);
             EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@100 maker", "PARTIALLY_FILLED 2 0.5@100 maker"}));
           });
}

TEST(QueueLevel, ALevelThatGrowsMovesNobody)
{
  atALevel(kInTurn,
           [](SidedSimulator& sim)
           {
             levelOf(sim, 10.0);
             sim.rest(sim.order(1, 1.0, 100.0));
             levelOf(sim, 30.0);
             sim.top({{100.0, 50.0}}, {{101.0, 5.0}});
             sim.print(100.0, 10.0);
             EXPECT_EQ(sim.take(), kNothing);
             sim.print(100.0, 1.0);
             EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@100 maker"}));
           });
}

TEST(QueueLevel, ABookThatShowsWhatTheTradeLeftIsNotACancel)
{
  struct Case
  {
    const char* name;
    double left;
    int64_t aheadRaw;
  };
  const Case cases[] = {
      {"the same", 6.0, 600'000'000},
      {"more", 9.0, 600'000'000},
      {"less", 3.0, 300'000'000},
      {"nothing", 0.0, 0},
  };
  for (const Case& c : cases)
  {
    for (const bool wholeBook : {true, false})
    {
      SCOPED_TRACE(std::string(c.name) + (wholeBook ? ", book" : ", top of book"));
      atALevel(kInTurn,
               [&](SidedSimulator& sim)
               {
                 levelOf(sim, 10.0);
                 sim.rest(sim.order(1, 1.0, 100.0));
                 sim.print(100.0, 1.0);
                 sim.print(100.0, 3.0);
                 wholeBook ? levelOf(sim, c.left) : sim.top({{100.0, c.left}}, {{101.0, 5.0}});
                 EXPECT_EQ(aheadRaw(sim, 1), c.aheadRaw);
                 if (c.aheadRaw > 0)
                 {
                   sim.print(100.0, Quantity::fromRaw(c.aheadRaw));
                   EXPECT_EQ(sim.take(), kNothing);
                 }
                 sim.print(100.0, 1.0);
                 EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@100 maker"}));
               });
    }
  }
}

TEST(QueueLevel, ATradeLargerThanTheLevelLeavesItEmpty)
{
  atALevel(kInTurn,
           [](SidedSimulator& sim)
           {
             levelOf(sim, 10.0);
             sim.rest(sim.order(1, 2.0, 100.0));
             sim.rest(sim.order(2, 2.0, 100.0));
             sim.print(100.0, 11.0);
             EXPECT_EQ(sim.take(), (Trail{"PARTIALLY_FILLED 1 1@100 maker"}));
             // New volume, all of it behind us.
             levelOf(sim, 8.0);
             levelOf(sim, 4.0);
             sim.print(100.0, 2.5);
             EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@100 maker", "PARTIALLY_FILLED 2 1.5@100 maker"}));
           });
}

// === Our own orders among themselves ===

TEST(QueueLevel, OurOrdersTradeInTheOrderTheyJoinedTheLevel)
{
  atALevel(kInTurn,
           [](SidedSimulator& sim)
           {
             levelOf(sim, 10.0);
             for (const OrderId id : {5, 2, 9, 1})
             {
               sim.rest(sim.order(id, 1.0, 100.0));
             }
             // Leaves the level and joins it again.
             sim.exec.replaceOrder(2, sim.order(2, 1.0, 95.0));
             sim.exec.replaceOrder(2, sim.order(2, 1.0, 100.0));
             sim.take();
             sim.print(100.0, 12.0);
             EXPECT_EQ(sim.take(), (Trail{"FILLED 5 1@100 maker", "FILLED 9 1@100 maker"}));
             sim.print(100.0, 2.0);
             EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@100 maker", "FILLED 2 1@100 maker"}));
           });
}

TEST(QueueLevel, ANewSliceOfAnIcebergGoesBehindOrKeepsItsPlace)
{
  using Priority = SimulatedExecutor::IcebergPriorityMode;
  for (const Priority priority : {Priority::Back, Priority::Retain})
  {
    SCOPED_TRACE(priority == Priority::Back ? "back" : "retain");
    atALevel(kInTurn,
             [&](SidedSimulator& sim)
             {
               sim.exec.setIcebergPriorityMode(priority);
               noLevel(sim);
               sim.rest(sim.sliced(1, 6.0, 2.0, 100.0));
               sim.rest(sim.order(2, 1.0, 100.0));
               levelOf(sim, 10.0);
               sim.print(100.0, 2.0);
               EXPECT_EQ(sim.take(), (Trail{"PARTIALLY_FILLED 1 2@100 maker"}));
               levelOf(sim, 8.0);
               if (priority == Priority::Retain)
               {
                 sim.print(100.0, 2.0);
                 EXPECT_EQ(sim.take(), (Trail{"PARTIALLY_FILLED 1 2@100 maker"}));
                 sim.print(100.0, 2.0);
                 EXPECT_EQ(sim.take(), (Trail{"FILLED 1 2@100 maker"}));
                 sim.print(100.0, 1.0);
                 EXPECT_EQ(sim.take(), (Trail{"FILLED 2 1@100 maker"}));
                 return;
               }
               // Our other order, the eight of the market, the slice.
               sim.print(100.0, 9.0);
               EXPECT_EQ(sim.take(), (Trail{"FILLED 2 1@100 maker"}));
               sim.print(100.0, 2.0);
               EXPECT_EQ(sim.take(), (Trail{"PARTIALLY_FILLED 1 2@100 maker"}));
             });
  }
}

TEST(QueueLevel, ANewSliceInFrontOfOthersKeepsTheVolumeAheadOfIt)
{
  using Priority = SimulatedExecutor::IcebergPriorityMode;
  for (const Priority priority : {Priority::Back, Priority::Retain})
  {
    SCOPED_TRACE(priority == Priority::Back ? "back" : "retain");
    atALevel(kWithPriority,
             [&](SidedSimulator& sim)
             {
               sim.exec.setIcebergPriorityMode(priority);
               sim.exec.setOrderPriorityMultiplier(1, 8.0);
               levelOf(sim, 8.0);
               sim.rest(sim.sliced(1, 3.0, 1.0, 100.0));
               // Half to the slice, half to one lot of the market.
               sim.print(100.0, 2.0);
               EXPECT_EQ(sim.take(), (Trail{"PARTIALLY_FILLED 1 1@100 maker"}));
               levelOf(sim, 6.0);
               levelOf(sim, 3.0);
               EXPECT_EQ(aheadRaw(sim, 1), raw(priority == Priority::Back ? 3.0 : 3.5));
             });
  }
}

// === Pro-rata ===

TEST(QueueLevel, TheMarketTakesItsShareOfAProRataTrade)
{
  struct Case
  {
    const char* name;
    double market;
    std::vector<double> ours;
    double trade;
    // Of each order; in top_pro_lmm four tenths of the trade are the share of
    // the first in the queue, here the market.
    std::vector<int64_t> expectedRaw;
    std::vector<int64_t> behindTheTopRaw;
  };
  const Case cases[] = {
      {"one of a hundred", 99.0, {1.0}, 1.0, {1'000'000}, {600'000}},
      {"two orders", 90.0, {4.0, 6.0}, 10.0, {40'000'000, 60'000'000}, {24'000'000, 36'000'000}},
      {"rounded down", 2.0, {1.0}, 1.0, {33'333'333}, {20'000'000}},
      {"rounded to nothing", 99.0, {1.0}, 50 * kUnit, {0}, {0}},
      {"a trade over the level", 10.0, {1.0, 2.0}, 1000.0, {100'000'000, 200'000'000}, {100'000'000, 200'000'000}},
      {"large", kHuge, {kHuge, 2 * kHuge}, kHuge, {raw(kHuge / 4), raw(kHuge / 2)}, {raw(0.15 * kHuge), raw(0.3 * kHuge)}},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.name);
    atALevel(kShared,
             [&](SidedSimulator& sim)
             {
               sim.exec.setQueueFifoTopN(2);
               levelOf(sim, c.market);
               OrderId id = 0;
               for (const double qty : c.ours)
               {
                 sim.rest(sim.order(++id, qty, 100.0));
               }
               sim.print(100.0, c.trade);
               const auto& expected =
                   sim.model == QueueModel::TOP_PRO_LMM ? c.behindTheTopRaw : c.expectedRaw;
               for (size_t i = 0; i < expected.size(); ++i)
               {
                 EXPECT_EQ(sim.filledRaw(i + 1), expected[i]) << "order " << i + 1;
               }
               for (const auto& fill : sim.exec.fills())
               {
                 EXPECT_EQ(fill.price, sim.price(100.0));
                 EXPECT_TRUE(fill.isMaker);
               }
             });
  }
}

TEST(QueueLevel, ATradeOfExactlyTheLevelFillsAllOfOurs)
{
  constexpr QueueModel models[] = {QueueModel::PRO_RATA, QueueModel::PRO_RATA_WITH_FIFO,
                                   QueueModel::PRO_RATA_WITH_PRIORITY};
  atALevel(models,
           [](SidedSimulator& sim)
           {
             levelOf(sim, 10.0);
             sim.rest(sim.order(1, 1.0, 100.0));
             sim.rest(sim.order(2, 2.0, 100.0));
             sim.print(100.0, 13.0);
             EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@100 maker", "FILLED 2 2@100 maker"}));
           });
}

TEST(QueueLevel, WithoutMarketVolumeAProRataTradeIsSplitAmongOurOrders)
{
  constexpr QueueModel models[] = {QueueModel::PRO_RATA, QueueModel::PRO_RATA_WITH_FIFO,
                                   QueueModel::PRO_RATA_WITH_PRIORITY};
  atALevel(models,
           [](SidedSimulator& sim)
           {
             sim.exec.setQueueFifoTopN(0);
             noLevel(sim);
             sim.rest(sim.order(1, 3.0, 100.0));
             sim.rest(sim.order(2, 1.0, 100.0));
             sim.print(100.0, 2.0);
             EXPECT_EQ(sim.take(), (Trail{"PARTIALLY_FILLED 1 1.5@100 maker", "PARTIALLY_FILLED 2 0.5@100 maker"}));
             sim.print(100.0, 100.0);
             EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1.5@100 maker", "FILLED 2 0.5@100 maker"}));
           });
}

TEST(QueueLevel, AProRataShareIsExactForVolumesADoubleCannotHold)
{
  atALevel(kProRata,
           [](SidedSimulator& sim)
           {
             levelOf(sim, kHuge);
             sim.rest(sim.order(1, kHuge, 100.0));
             sim.print(100.0, Quantity::fromRaw(10'000'000'000'000'003));
             EXPECT_EQ(sim.filledRaw(1), 5'000'000'000'000'001);
           });
}

TEST(QueueLevel, TheNextProRataTradeMeetsWhatTheOneBeforeLeft)
{
  atALevel(kProRata,
           [](SidedSimulator& sim)
           {
             levelOf(sim, 99.0);
             sim.rest(sim.order(1, 1.0, 100.0));
             sim.print(100.0, 1.0);
             EXPECT_EQ(sim.filledRaw(1), 1'000'000);
             levelOf(sim, 98.0);
             // 0.99 of 98.99.
             sim.print(100.0, 1.0);
             EXPECT_EQ(sim.filledRaw(1), 1'000'000 + 1'000'101);
             levelOf(sim, 0.0);
             sim.print(100.0, 10.0);
             EXPECT_EQ(sim.filledRaw(1), raw(1.0));
           });
}

TEST(QueueLevel, APriorityMultiplierWeighsTheOrderAndNotTheMarket)
{
  atALevel(kWithPriority,
           [](SidedSimulator& sim)
           {
             sim.exec.setOrderPriorityMultiplier(1, 2.0);
             levelOf(sim, 10.0);
             sim.rest(sim.order(1, 1.0, 100.0));
             sim.rest(sim.order(2, 1.0, 100.0));
             sim.print(100.0, 1.3);
             EXPECT_EQ(sim.filledRaw(1), raw(0.2));
             EXPECT_EQ(sim.filledRaw(2), raw(0.1));
           });
  atALevel(kWithPriority,
           [](SidedSimulator& sim)
           {
             sim.exec.setOrderPriorityMultiplier(1, 7.0);
             levelOf(sim, 1.0);
             sim.rest(sim.order(1, 1.0, 100.0));
             // Seven eighths of it are more than the order has.
             sim.print(100.0, 1.6);
             EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@100 maker"}));
           });
}

TEST(QueueLevel, TheFirstOrdersTradeInTurnOnlyWithNobodyAhead)
{
  struct Case
  {
    const char* name;
    size_t topN;
    // Orders of one lot that were there before the ten of the market, and
    // after them.
    int before;
    int after;
    double trade;
    std::vector<int64_t> expectedRaw;
  };
  const Case cases[] = {
      {"two in turn, the third shares", 2, 3, 0, 3.0, {100'000'000, 100'000'000, 9'090'909}},
      {"too little for the third", 2, 3, 0, 1.5, {100'000'000, 50'000'000, 0}},
      {"one in turn", 1, 2, 0, 0.5, {50'000'000, 0}},
      {"none in turn", 0, 2, 0, 1.2, {10'000'000, 10'000'000}},
      {"both behind the market", 2, 0, 2, 1.2, {10'000'000, 10'000'000}},
      {"one ahead of the market", 2, 1, 1, 2.0, {100'000'000, 9'090'909}},
      {"one ahead, less than it has", 2, 1, 1, 0.5, {50'000'000, 0}},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.name);
    atALevel(kWithFifo,
             [&](SidedSimulator& sim)
             {
               sim.exec.setQueueFifoTopN(c.topN);
               OrderId id = 0;
               noLevel(sim);
               for (int i = 0; i < c.before; ++i)
               {
                 sim.rest(sim.order(++id, 1.0, 100.0));
               }
               levelOf(sim, 10.0);
               for (int i = 0; i < c.after; ++i)
               {
                 sim.rest(sim.order(++id, 1.0, 100.0));
               }
               sim.print(100.0, c.trade);
               for (size_t i = 0; i < c.expectedRaw.size(); ++i)
               {
                 EXPECT_EQ(sim.filledRaw(i + 1), c.expectedRaw[i]) << "order " << i + 1;
               }
             });
  }
}

TEST(QueueLevel, AnOrderTradesInTurnOnceTheMarketAheadIsGone)
{
  atALevel(kWithFifo,
           [](SidedSimulator& sim)
           {
             sim.exec.setQueueFifoTopN(1);
             levelOf(sim, 10.0);
             sim.rest(sim.order(1, 1.0, 100.0));
             sim.rest(sim.order(2, 1.0, 100.0));
             noLevel(sim);
             levelOf(sim, 10.0);
             sim.print(100.0, 1.0);
             EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@100 maker"}));
           });
}

TEST(QueueLevel, TheTopShareGoesToOurFirstOrderOnlyWithNobodyAhead)
{
  atALevel(kTopFirst,
           [](SidedSimulator& sim)
           {
             noLevel(sim);
             sim.rest(sim.order(1, 1.0, 100.0));
             levelOf(sim, 10.0);
             sim.rest(sim.order(2, 2.0, 100.0));
             sim.print(100.0, 1.0);
             EXPECT_EQ(sim.filledRaw(1), raw(0.4));
             // Two of twelve in the other six tenths.
             EXPECT_EQ(sim.filledRaw(2), raw(0.1));
           });
  atALevel(kTopFirst,
           [](SidedSimulator& sim)
           {
             levelOf(sim, 8.0);
             sim.rest(sim.order(1, 1.0, 100.0));
             sim.rest(sim.order(2, 1.0, 100.0));
             sim.print(100.0, 1.0);
             EXPECT_EQ(sim.filledRaw(1), raw(0.06));
             EXPECT_EQ(sim.filledRaw(2), raw(0.06));
           });
  atALevel(kTopFirst,
           [](SidedSimulator& sim)
           {
             sim.exec.setTopPriorityShare(0.75);
             levelOf(sim, 9.0);
             sim.rest(sim.order(1, 1.0, 100.0));
             sim.print(100.0, 1.0);
             EXPECT_EQ(sim.filledRaw(1), raw(0.025));
           });
}

TEST(QueueLevel, TheBonusOfAMarketMakerWeighsItsOrderAndNotTheMarket)
{
  struct Case
  {
    const char* name;
    std::optional<double> bonus;
    std::optional<double> multiplier;
    double market;
    int64_t secondRaw;
  };
  // Ten of weight in all, one of them the first order.
  const Case cases[] = {
      {"by default", std::nullopt, std::nullopt, 7.5, 9'000'000},
      {"twice", 2.0, std::nullopt, 7.0, 12'000'000},
      {"on top of the multiplier", 1.5, 2.0, 6.0, 18'000'000},
      {"the multiplier alone", 1.0, 3.0, 6.0, 18'000'000},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.name);
    atALevel(kTopFirst,
             [&](SidedSimulator& sim)
             {
               sim.exec.setLmmOrders({2});
               if (c.bonus)
               {
                 sim.exec.setLmmBonusMultiplier(*c.bonus);
               }
               if (c.multiplier)
               {
                 sim.exec.setOrderPriorityMultiplier(2, *c.multiplier);
               }
               levelOf(sim, c.market);
               sim.rest(sim.order(1, 1.0, 100.0));
               sim.rest(sim.order(2, 1.0, 100.0));
               sim.print(100.0, 1.0);
               EXPECT_EQ(sim.filledRaw(1), 6'000'000);
               EXPECT_EQ(sim.filledRaw(2), c.secondRaw);
             });
  }
}

TEST(QueueLevel, AProRataTradeTakesFromTheVolumeAheadWhatTheMarketTraded)
{
  struct Case
  {
    double market;
    double trade;
    double ahead;
    // In top_pro_lmm the market trades the share of the top as well.
    double aheadBehindTheTop;
  };
  const Case cases[] = {
      {10.0, 10.0, 5.0, 3.0},
      {40.0, 10.0, 8.0, 7.8},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.market);
    atALevel(kShared,
             [&](SidedSimulator& sim)
             {
               levelOf(sim, 10.0);
               sim.rest(sim.order(1, 10.0, 100.0));
               levelOf(sim, c.market);
               sim.print(100.0, c.trade);
               EXPECT_NEAR(aheadRaw(sim, 1),
                           raw(sim.model == QueueModel::TOP_PRO_LMM ? c.aheadBehindTheTop : c.ahead), 1);
             });
  }
}

// === What a strategy sees ===

TEST(QueueLevel, AnUpdateCarriesTheVolumeAheadAndTheVolumeOfTheLevel)
{
  atALevel(kInTurn,
           [](SidedSimulator& sim)
           {
             levelOf(sim, 10.0);
             sim.rest(sim.order(1, 4.0, 100.0));
             levelOf(sim, 40.0);
             takeUpdates(sim);
             levelOf(sim, 20.0);
             EXPECT_EQ(takeUpdates(sim), (Trail{"1: 5 of 20"}));
             sim.print(100.0, 2.0);
             EXPECT_EQ(takeUpdates(sim), (Trail{"1: 3 of 18"}));
             sim.print(100.0, 4.0);
             ASSERT_EQ(sim.events.size(), 1u);
             EXPECT_EQ(sim.events[0].queueAhead.raw(), 0);
             EXPECT_EQ(sim.take(), (Trail{"PARTIALLY_FILLED 1 1@100 maker"}));
             EXPECT_EQ(takeUpdates(sim), (Trail{"1: 0 of 14"}));
           });
}

TEST(QueueLevel, OurOwnOrdersAreNotPartOfTheReportedVolume)
{
  atALevel(kInTurn,
           [](SidedSimulator& sim)
           {
             levelOf(sim, 10.0);
             sim.rest(sim.order(1, 100.0, 100.0));
             sim.rest(sim.order(2, 100.0, 100.0));
             levelOf(sim, 6.0);
             EXPECT_EQ(sorted(takeUpdates(sim)), (Trail{"1: 6 of 6", "2: 6 of 6"}));
           });
}

TEST(QueueLevel, ALevelThatBecomesKnownIsReportedOnceAndMeasuredFromThere)
{
  for (const Play& before : unknownAt98())
  {
    SCOPED_TRACE(before.name);
    onEitherSide(kInTurn,
                 [&](SidedSimulator& sim)
                 {
                   sim.exec.setQueuePositionMinChangeFraction(0.1);
                   before.play(sim);
                   sim.rest(sim.order(1, 1.0, 98.0));
                   sim.levels({{100.0, 10.0}, {99.0, 10.0}}, {{101.0, 5.0}});
                   EXPECT_EQ(takeUpdates(sim), kNothing);
                   sim.levels({{100.0, 10.0}, {98.0, 50.0}}, {{101.0, 5.0}});
                   EXPECT_EQ(takeUpdates(sim), (Trail{"1: 50 of 50"}));
                   sim.levels({{100.0, 10.0}, {98.0, 50.0}}, {{101.0, 5.0}});
                   sim.print(98.0, 4.0);
                   EXPECT_EQ(takeUpdates(sim), kNothing);
                   sim.print(98.0, 1.0);
                   EXPECT_EQ(takeUpdates(sim), (Trail{"1: 45 of 45"}));
                 });
  }
}

TEST(QueueLevel, ASliceShownOnABarReportsItsPlace)
{
  atALevel(kInTurn,
           [](SidedSimulator& sim)
           {
             sim.exec.setIcebergRefreshLatency(100);
             levelOf(sim, 10.0);
             sim.rest(sim.sliced(1, 4.0, 2.0, 100.0));
             sim.print(100.0, 12.0);
             EXPECT_EQ(sim.take(), (Trail{"PARTIALLY_FILLED 1 2@100 maker"}));
             takeUpdates(sim);
             sim.at(100).step(101.0);
             EXPECT_EQ(takeUpdates(sim), (Trail{"1: 0 of 0"}));
           });
}

TEST(QueueLevel, AFractionOfOneTurnsTheUpdatesOff)
{
  atALevel(kModelsWithAQueue,
           [](SidedSimulator& sim)
           {
             sim.exec.setQueuePositionMinChangeFraction(1.0);
             levelOf(sim, 10.0);
             sim.rest(sim.order(1, 1.0, 100.0));
             sim.print(100.0, 10.0);
             noLevel(sim);
             EXPECT_EQ(takeUpdates(sim), kNothing);
           });
}

// === Runs and symbols ===

TEST(QueueLevel, ResetForgetsTheVolumeOfTheLevels)
{
  for (const SymbolId symbol : {SYM, SymbolId{300}})
  {
    SCOPED_TRACE(symbol);
    atALevel(
        kInTurn,
        [](SidedSimulator& sim)
        {
          for (int run = 0; run < 2; ++run)
          {
            SCOPED_TRACE(run);
            sim.rest(sim.order(1, 1.0, 100.0));
            sim.print(100.0, 1000.0);
            EXPECT_EQ(sim.take(), kNothing);
            levelOf(sim, 3.0);
            sim.rest(sim.order(2, 1.0, 100.0));
            sim.print(100.0, 4.5);
            EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@100 maker", "PARTIALLY_FILLED 2 0.5@100 maker"}));
            levelOf(sim, 20.0);
            sim.exec.reset();
          }
        },
        symbol);
  }
}

TEST(QueueLevel, TheSamePriceOfTwoSymbolsIsTwoLevels)
{
  for (const SymbolId symbol : {SymbolId{2}, SymbolId{300}, SymbolId{301}})
  {
    SCOPED_TRACE(symbol);
    atALevel(kInTurn,
             [&](SidedSimulator& sim)
             {
               const auto elsewhere = [&](double volume)
               {
                 const std::pmr::vector<BookLevel> own{{sim.price(100.0), Quantity::fromDouble(volume)}};
                 const std::pmr::vector<BookLevel> other{{sim.price(101.0), Quantity::fromDouble(5.0)}};
                 sim.side == Side::BUY ? sim.exec.onBookUpdate(symbol, own, other)
                                       : sim.exec.onBookUpdate(symbol, other, own);
               };
               const auto printElsewhere = [&](double qty)
               {
                 sim.exec.onTrade(symbol, sim.price(100.0), Quantity::fromDouble(qty), sim.side == Side::SELL);
               };
               levelOf(sim, 10.0);
               elsewhere(20.0);
               Order other = sim.order(2, 1.0, 100.0);
               other.symbol = symbol;
               sim.rest(other);
               sim.rest(sim.order(1, 1.0, 100.0));

               sim.print(100.0, 10.0);
               printElsewhere(15.0);
               noLevel(sim);
               printElsewhere(5.0);
               EXPECT_EQ(sim.take(), kNothing);
               elsewhere(8.0);
               sim.print(100.0, 5.0);
               EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@100 maker"}));
               printElsewhere(1.0);
               EXPECT_EQ(sim.take(), (Trail{"FILLED 2 1@100 maker"}));
             });
  }
}

// === Random runs ===

namespace
{
constexpr int64_t kOnePrice = 100'000'000;

// Numbers that are the same with every standard library.
class Dice
{
 public:
  explicit Dice(uint64_t seed) : _engine(seed) {}
  int64_t operator()(int64_t from, int64_t to)
  {
    return from + static_cast<int64_t>(_engine() % static_cast<uint64_t>(to - from + 1));
  }
  bool percent(int64_t chance) { return (*this)(1, 100) <= chance; }

 private:
  std::mt19937_64 _engine;
};

std::pmr::vector<BookLevel> toSide(const SidedSimulator& sim, const std::map<int, int64_t>& levels,
                                   bool bestIsHighest)
{
  std::pmr::vector<BookLevel> side;
  for (const auto& [price, volume] : levels)
  {
    side.emplace_back(sim.mirrored(Price::fromRaw(price * kOnePrice)), Quantity::fromRaw(volume));
  }
  if (bestIsHighest)
  {
    std::reverse(side.begin(), side.end());
  }
  return side;
}

// The queue of tob and full written down rule by rule, for a buyer, prices in
// whole units and volumes raw.
class PlainQueue
{
 public:
  struct Resting
  {
    OrderId id;
    int price;
    int64_t left;
    int64_t ahead;
  };
  struct Level
  {
    bool known{false};
    int64_t volume{0};
  };

  // In the order they joined.
  std::vector<Resting> orders;
  // Of the prices our orders wait at.
  std::map<int, Level> levels;
  // "id quantity@price" of the last event.
  Trail fills;

  int bestOther() const { return _bestOther; }

  void update(const std::map<int, int64_t>& own, std::optional<int> other)
  {
    _shown = own;
    _bestOther = other.value_or(kNoPrice);
    fillWhere([&](const Resting& o)
              { return o.price >= _bestOther; });
    const int reach = own.empty() ? std::numeric_limits<int>::min() : own.begin()->first;
    _reachedOnce = std::min(_reachedOnce, reach);
    std::erase_if(_tradedAt, [&](int price)
                  { return price >= reach; });
    for (auto& [price, level] : levels)
    {
      if (price >= reach)
      {
        const auto it = own.find(price);
        report(price, level, it == own.end() ? 0 : it->second);
      }
    }
  }

  void bar(int close)
  {
    fillWhere([&](const Resting& o)
              { return o.price > close; });
    _shown.reset();
    _reachedOnce = kNoPrice;
    _bestOther = close;
    _tradedAt.clear();
  }

  void trade(int price, int64_t qty, bool hitsUs)
  {
    if (!_shown && _reachedOnce == kNoPrice && !_sawBar)
    {
      _bestOther = price;
    }
    fillWhere([&](const Resting& o)
              { return o.price > price; });
    if (!hitsUs)
    {
      return;
    }
    _tradedAt.insert(price);
    const auto level = levels.find(price);
    if (level == levels.end() || !level->second.known)
    {
      return;
    }
    int64_t left = qty;
    int64_t eaten = 0;
    for (Resting& o : orders)
    {
      if (o.price != price)
      {
        continue;
      }
      const int64_t market = std::min(left, std::max<int64_t>(0, o.ahead - eaten));
      eaten += market;
      left -= market;
      const int64_t ours = std::min(left, o.left);
      left -= ours;
      if (ours > 0)
      {
        fill(o, ours);
      }
    }
    for (Resting& o : orders)
    {
      if (o.price == price)
      {
        o.ahead = std::max<int64_t>(0, o.ahead - eaten);
      }
    }
    level->second.volume = std::max<int64_t>(0, level->second.volume - qty);
    dropFilled();
  }

  void sawBar() { _sawBar = true; }

  // Whether the rules say in so many words what stands at the price: no trade
  // since the last book that reported it, and no earlier book that reached
  // further than the last one.
  bool isPlain(int price) const
  {
    if (_tradedAt.contains(price) || (_shown && _shown->empty()))
    {
      return false;
    }
    return !_shown || price >= _shown->begin()->first || price < _reachedOnce;
  }

  void join(OrderId id, int price, int64_t qty)
  {
    const auto [it, isFirst] = levels.try_emplace(price);
    if (isFirst && _shown && price >= _shown->begin()->first)
    {
      const auto shown = _shown->find(price);
      it->second = {true, shown == _shown->end() ? 0 : shown->second};
    }
    orders.push_back({id, price, qty, it->second.known ? it->second.volume : 0});
  }

  void leave(OrderId id)
  {
    std::erase_if(orders, [id](const Resting& o)
                  { return o.id == id; });
    dropEmptyLevels();
  }

  static constexpr int kNoPrice = std::numeric_limits<int>::max();

 private:
  void report(int price, Level& level, int64_t volume)
  {
    for (Resting& o : orders)
    {
      if (o.price != price)
      {
        continue;
      }
      if (!level.known || volume == 0)
      {
        o.ahead = volume;
      }
      else if (volume < level.volume)
      {
        o.ahead = mulDivI64(o.ahead, volume, level.volume);
      }
    }
    level = {true, volume};
  }

  template <class Predicate>
  void fillWhere(Predicate reached)
  {
    fills.clear();
    for (Resting& o : orders)
    {
      if (reached(o))
      {
        fill(o, o.left);
      }
    }
    dropFilled();
  }

  void fill(Resting& o, int64_t qty)
  {
    o.left -= qty;
    fills.push_back(std::to_string(o.id) + ' ' + std::to_string(qty) + '@' + std::to_string(o.price));
  }

  void dropFilled()
  {
    std::erase_if(orders, [](const Resting& o)
                  { return o.left == 0; });
    dropEmptyLevels();
  }

  void dropEmptyLevels()
  {
    std::erase_if(levels, [&](const auto& level)
                  { return std::none_of(orders.begin(), orders.end(), [&](const Resting& o)
                                        { return o.price == level.first; }); });
  }

  // The last ladder of our side; none before the first and after a bar.
  std::optional<std::map<int, int64_t>> _shown;
  // The deepest price any ladder has reached since then.
  int _reachedOnce{kNoPrice};
  int _bestOther{kNoPrice};
  bool _sawBar{false};
  std::set<int> _tradedAt;
};

// Plays one random run against the simulator and the plain queue. Returns
// what went wrong, with everything that led to it, or nothing.
std::string playInTurn(uint64_t seed)
{
  Dice dice(seed);
  constexpr int64_t kLots[] = {1, 100'000'000, 12'345'679, 1'000'000'000'000'000};
  const int64_t lot = kLots[dice(0, 3)];
  const auto amount = [&](int64_t most)
  {
    const int64_t lots = dice(1, most);
    return lots * lot - (lot > 1 ? dice(0, 2) : 0);
  };

  const Side side = kBothSides[dice(0, 1)];
  const QueueModel model = kInTurn[dice(0, 1)];
  SidedSimulator sim(side, model, dice.percent(50) ? SYM : SymbolId{300});
  sim.exec.setQueuePositionMinChangeFraction(0.0);
  PlainQueue plain;
  size_t seenFills = 0;
  OrderId nextId = 1000;
  std::ostringstream log;
  log << "seed " << seed << ": " << modelName(sim.model) << (sim.side == Side::BUY ? ", buy" : ", sell")
      << ", symbol " << sim.symbol << '\n';

  const auto somePrice = [&]() -> std::optional<int>
  {
    const int highest = std::min(plain.bestOther(), 101) - 1;
    const int price = highest - static_cast<int>(dice(0, 5));
    return plain.isPlain(price) ? std::optional(price) : std::nullopt;
  };

  for (int step = 0; step < 40; ++step)
  {
    log << "  " << step << ": ";
    plain.fills.clear();
    const auto before = plain.orders;
    const auto levelsBefore = plain.levels;
    sim.queueUpdates.clear();

    const int64_t action = dice(1, 100);
    const auto oneOfOurs = [&]
    { return plain.orders[static_cast<size_t>(dice(0, static_cast<int64_t>(plain.orders.size()) - 1))]; };
    if (action <= 35)
    {
      const bool topOnly = action > 25;
      std::map<int, int64_t> own;
      std::map<int, int64_t> other;
      int best = static_cast<int>(dice(97, 99));
      best -= dice.percent(3) ? 4 : 0;
      if (!dice.percent(4))
      {
        for (int price = best; price > best - 6 && (!topOnly || own.empty()); --price)
        {
          if (price == best || dice.percent(70))
          {
            const auto level = plain.levels.find(price);
            own[price] = level != plain.levels.end() && level->second.volume > 0 && dice.percent(30)
                             ? level->second.volume
                             : amount(20);
          }
        }
      }
      if (!dice.percent(4))
      {
        other[best + static_cast<int>(dice(1, 3))] = amount(20);
      }
      log << (topOnly ? "top" : "book");
      for (const auto& [price, volume] : own)
      {
        log << ' ' << price << 'x' << volume;
      }
      log << " / " << (other.empty() ? std::string("none") : std::to_string(other.begin()->first)) << '\n';
      const auto ours = toSide(sim, own, true);
      const auto theirs = toSide(sim, other, false);
      const auto& bids = sim.side == Side::BUY ? ours : theirs;
      const auto& asks = sim.side == Side::BUY ? theirs : ours;
      topOnly ? sim.exec.onTopOfBook(sim.symbol, bids, asks) : sim.exec.onBookUpdate(sim.symbol, bids, asks);
      plain.update(own, other.empty() ? std::nullopt : std::optional(other.begin()->first));
    }
    else if (action <= 65)
    {
      int price = static_cast<int>(dice(94, 102));
      if (!plain.orders.empty() && dice.percent(85))
      {
        price = oneOfOurs().price;
        for (const auto& o : plain.orders)
        {
          price = dice.percent(80) ? std::max(price, o.price) : price;
        }
      }
      const int64_t qty = amount(25);
      const bool hitsUs = dice.percent(90);
      log << "trade " << qty << '@' << price << (hitsUs ? " against us" : " with us") << '\n';
      sim.exec.onTrade(sim.symbol, sim.mirrored(Price::fromRaw(price * kOnePrice)), Quantity::fromRaw(qty),
                       (sim.side == Side::SELL) == hitsUs);
      plain.trade(price, qty, hitsUs);
    }
    else if (action <= 90)
    {
      const auto price = somePrice();
      if (!price || plain.orders.size() >= 8)
      {
        log << "-\n";
        continue;
      }
      Order o = sim.order(--nextId, 0.0, *price);
      o.quantity = Quantity::fromRaw(amount(8));
      log << "submit " << o.id << ' ' << o.quantity.raw() << '@' << *price << '\n';
      sim.exec.submitOrder(o);
      plain.join(o.id, *price, o.quantity.raw());
    }
    else if (action <= 97)
    {
      const auto price = somePrice();
      if (plain.orders.empty())
      {
        log << "-\n";
        continue;
      }
      const auto o = oneOfOurs();
      if (action <= 94 || !price || *price == o.price)
      {
        log << "cancel " << o.id << '\n';
        sim.exec.cancelOrder(o.id);
        plain.leave(o.id);
      }
      else
      {
        log << "move " << o.id << " to " << o.left << '@' << *price << '\n';
        Order moved = sim.order(--nextId, 0.0, *price);
        moved.quantity = Quantity::fromRaw(o.left);
        sim.exec.cancelOrder(o.id);
        sim.exec.submitOrder(moved);
        plain.leave(o.id);
        plain.join(moved.id, *price, o.left);
      }
    }
    else
    {
      const int close = static_cast<int>(dice(95, 101));
      const bool onAKnownLevel = std::any_of(plain.orders.begin(), plain.orders.end(), [&](const auto& o)
                                             { return o.price <= close && plain.levels.at(o.price).known; });
      if (onAKnownLevel)
      {
        log << "-\n";
        continue;
      }
      log << "bar " << close << '\n';
      sim.exec.onBar(sim.symbol, sim.mirrored(Price::fromRaw(close * kOnePrice)));
      plain.sawBar();
      plain.bar(close);
    }

    Trail fills;
    for (; seenFills < sim.exec.fills().size(); ++seenFills)
    {
      const Fill& f = sim.exec.fills()[seenFills];
      const int64_t price = sim.mirrored(f.price).raw();
      fills.push_back(std::to_string(f.orderId) + ' ' + std::to_string(f.quantity.raw()) + '@' +
                      std::to_string(price / kOnePrice) + (f.isMaker ? "" : " taker"));
    }
    if (sorted(fills) != sorted(plain.fills))
    {
      log << "filled " << ::testing::PrintToString(sorted(fills)) << "\nnot    "
          << ::testing::PrintToString(sorted(plain.fills));
      return log.str();
    }
    for (const auto& o : plain.orders)
    {
      const PlainQueue::Level& level = plain.levels.at(o.price);
      const OrderEvent* last = nullptr;
      for (const auto& ev : sim.queueUpdates)
      {
        last = ev.order.id == o.id ? &ev : last;
      }
      const auto was = std::find_if(before.begin(), before.end(), [&](const auto& b)
                                    { return b.id == o.id; });
      const bool changed = was != before.end() && was->ahead != o.ahead &&
                           (levelsBefore.at(o.price).known || o.ahead > 0);
      if (last == nullptr ? changed
                          : !level.known || last->queueAhead.raw() != o.ahead ||
                                last->queueTotal.raw() != level.volume)
      {
        log << "order " << o.id << " reported ";
        last ? log << last->queueAhead.raw() << " of " << last->queueTotal.raw() : log << "nothing";
        log << "\nnot ";
        level.known ? log << o.ahead << " of " << level.volume : log << "nothing";
        return log.str();
      }
    }
  }
  return {};
}

// Plays trades at one price against orders of a pro-rata model. Returns what
// went wrong or nothing.
std::string playShared(uint64_t seed)
{
  Dice dice(seed);
  constexpr int64_t kLots[] = {1, 100'000'000, 12'345'679, 1'000'000'000'000'000};
  const int64_t lot = kLots[dice(0, 3)];
  const auto amount = [&](int64_t most)
  {
    const int64_t lots = dice(1, most);
    return lots * lot + (lot > 1 ? dice(0, 2) : 0);
  };

  const Side side = kBothSides[dice(0, 1)];
  SidedSimulator sim(side, kShared[seed % 4], dice.percent(50) ? SYM : SymbolId{300});
  sim.exec.setQueuePositionMinChangeFraction(0.0);
  sim.exec.setQueueFifoTopN(static_cast<size_t>(dice(0, 3)));
  sim.exec.setTopPriorityShare(static_cast<double>(dice(0, 10)) / 10.0);
  sim.exec.setLmmOrders({static_cast<OrderId>(dice(1, 4)), static_cast<OrderId>(dice(1, 8))});
  for (OrderId id = 1; id <= 8; ++id)
  {
    sim.exec.setOrderPriorityMultiplier(id, static_cast<double>(dice(1, 6)) / 2.0);
  }

  struct Ours
  {
    int64_t left;
    int64_t ahead;
  };
  std::map<OrderId, Ours> ours;
  OrderId nextId = 0;
  std::ostringstream log;
  log << "seed " << seed << ": " << modelName(sim.model) << (sim.side == Side::BUY ? ", buy" : ", sell")
      << ", symbol " << sim.symbol << '\n';

  const auto readUpdates = [&]
  {
    for (const auto& ev : std::exchange(sim.queueUpdates, {}))
    {
      if (const auto it = ours.find(ev.order.id); it != ours.end())
      {
        it->second.ahead = ev.queueAhead.raw();
      }
    }
  };

  for (int round = 0; round < 6; ++round)
  {
    int64_t market = dice.percent(15) ? 0 : amount(40);
    std::map<int, int64_t> own{{99, lot}};
    if (market > 0)
    {
      own[100] = market;
    }
    const auto ourSide = toSide(sim, own, true);
    const auto other = toSide(sim, {{101, lot}}, false);
    log << "  " << round << ": market " << market;
    side == Side::BUY ? sim.exec.onBookUpdate(sim.symbol, ourSide, other)
                      : sim.exec.onBookUpdate(sim.symbol, other, ourSide);
    readUpdates();
    for (int64_t added = dice(0, 2); added > 0 && ours.size() < 6; --added)
    {
      Order o = sim.order(++nextId, 0.0, 100.0);
      o.quantity = Quantity::fromRaw(amount(10));
      log << ", submit " << o.id << ' ' << o.quantity.raw();
      sim.exec.submitOrder(o);
      ours[o.id] = {o.quantity.raw(), market};
    }

    for (int64_t trades = dice(1, 3); trades > 0; --trades)
    {
      const int64_t qty = amount(dice.percent(20) ? 120 : 20);
      log << ", trade " << qty;
      sim.events.clear();
      sim.print(100.0, Quantity::fromRaw(qty));
      const auto before = ours;
      readUpdates();

      int64_t all = market;
      for (const auto& [id, o] : before)
      {
        all += o.left;
      }
      int64_t filled = 0;
      for (const auto& ev : sim.events)
      {
        const int64_t got = ev.fillQty.raw();
        const auto it = ours.find(ev.order.id);
        filled += got;
        if (it == ours.end() || got <= 0 || got > it->second.left || !ev.isMaker ||
            ev.fillPrice != sim.price(100.0) ||
            (ev.status == OrderEventStatus::FILLED) != (got == it->second.left) ||
            it->second.left != before.at(ev.order.id).left)
        {
          log << "\na wrong fill: " << describe(ev);
          return log.str();
        }
        it->second.left -= got;
      }
      if (filled > qty)
      {
        log << "\nfilled " << filled;
        return log.str();
      }
      for (const auto& [id, o] : before)
      {
        const int64_t got = o.left - ours.at(id).left;
        const int64_t share = mulDivI64(qty, o.left, all);
        if (sim.model == QueueModel::PRO_RATA && got != std::min(share, o.left))
        {
          log << "\norder " << id << " got " << got << ", its share is " << share;
          return log.str();
        }
        // More may stand ahead than the level still holds: it shrinks in step
        // with the level then, by more than was traded.
        if (ours.at(id).left > 0 && o.ahead <= market && filled + (o.ahead - ours.at(id).ahead) > qty + 1)
        {
          log << "\nfilled " << filled << " and the volume ahead of " << id << " fell from " << o.ahead
              << " to " << ours.at(id).ahead;
          return log.str();
        }
      }
      std::erase_if(ours, [](const auto& o)
                    { return o.second.left == 0; });
      market = std::max<int64_t>(0, market - qty);
    }
    log << '\n';
  }
  return {};
}

// The first few failures are enough to look at.
void playSeeds(uint64_t seeds, std::string (*play)(uint64_t))
{
  int failures = 0;
  for (uint64_t seed = 1; seed <= seeds && failures < 3; ++seed)
  {
    if (const std::string wrong = play(seed); !wrong.empty())
    {
      ++failures;
      ADD_FAILURE() << wrong;
    }
  }
}
}  // namespace

TEST(QueueLevel, RandomRunsAgreeWithThePlainQueue) { playSeeds(4000, playInTurn); }

TEST(QueueLevel, RandomProRataTradesNeverGiveMoreThanTheyHave) { playSeeds(4000, playShared); }

// === Allocations ===

TEST(QueueLevel, AnEventThatFillsNobodyAllocatesNothing)
{
#if LRVX_TEST_UNDER_SANITIZER
  GTEST_SKIP() << "sanitizer runtime owns the allocator";
#else
  constexpr int kLevels = 20;
  const auto ladder = [](Side side, double volume)
  {
    std::pmr::vector<BookLevel> levels;
    for (int i = 0; i < kLevels; ++i)
    {
      levels.emplace_back(Price::fromDouble(side == Side::BUY ? 100.0 - i : 101.0 + i),
                          Quantity::fromDouble(volume));
    }
    return levels;
  };
  const auto touch = [&](Side side, double volume)
  { return std::pmr::vector<BookLevel>{ladder(side, volume)[0]}; };
  // Two books, so that every update changes the queues.
  const std::pmr::vector<BookLevel> bids[] = {ladder(Side::BUY, 1000.0), ladder(Side::BUY, 900.0)};
  const std::pmr::vector<BookLevel> asks[] = {ladder(Side::SELL, 1000.0), ladder(Side::SELL, 900.0)};
  const std::pmr::vector<BookLevel> bid[] = {touch(Side::BUY, 1000.0), touch(Side::BUY, 900.0)};
  const std::pmr::vector<BookLevel> ask[] = {touch(Side::SELL, 1000.0), touch(Side::SELL, 900.0)};

  struct Event
  {
    const char* name;
    std::function<void(SimulatedExecutor&, SymbolId, int)> play;
  };
  const Event events[] = {
      {"trade at our price", [](SimulatedExecutor& exec, SymbolId symbol, int)
       { exec.onTrade(symbol, Price::fromDouble(100.0), Quantity::fromRaw(1), false); }},
      {"trade where we are not", [](SimulatedExecutor& exec, SymbolId symbol, int)
       { exec.onTrade(symbol, Price::fromDouble(100.5), Quantity::fromRaw(1), false); }},
      {"book", [&](SimulatedExecutor& exec, SymbolId symbol, int i)
       { exec.onBookUpdate(symbol, bids[i % 2], asks[i % 2]); }},
      {"top of book", [&](SimulatedExecutor& exec, SymbolId symbol, int i)
       { exec.onTopOfBook(symbol, bid[i % 2], ask[i % 2]); }},
      {"bar", [](SimulatedExecutor& exec, SymbolId symbol, int)
       { exec.onBar(symbol, Price::fromDouble(100.5)); }},
  };

  for (const QueueModel model : kEveryModel)
  {
    for (const SymbolId symbol : {SYM, SymbolId{300}})
    {
      SCOPED_TRACE(std::string(modelName(model)) + ", symbol " + std::to_string(symbol));
      SimulatedClock clock;
      SimulatedExecutor exec(clock);
      size_t queueUpdates = 0;
      size_t fills = 0;
      exec.setOrderEventCallback(
          [&](const OrderEvent& ev)
          {
            queueUpdates += ev.status == OrderEventStatus::QUEUE_POSITION_UPDATED ? 1 : 0;
            fills += ev.fillQty.raw() != 0 ? 1 : 0;
          });
      exec.setQueueModel(model, 8);
      exec.setQueuePositionMinChangeFraction(0.0);
      exec.onBookUpdate(symbol, bids[0], asks[0]);
      OrderId id = 0;
      for (int i = 0; i < 10 * kLevels; ++i)
      {
        for (const Side side : kBothSides)
        {
          Order o = limit(++id, side, 1.0, side == Side::BUY ? 100.0 - i % kLevels : 101.0 + i % kLevels);
          o.symbol = symbol;
          exec.submitOrder(o);
        }
      }
      const auto playAll = [&](const Event& event)
      {
        for (int i = 0; i < 20; ++i)
        {
          event.play(exec, symbol, i);
        }
      };
      for (int warmUp = 0; warmUp < 2; ++warmUp)
      {
        std::for_each(std::begin(events), std::end(events), playAll);
      }
      EXPECT_EQ(queueUpdates > 0, model != QueueModel::NONE);
      for (const Event& event : events)
      {
        gAllocations = 0;
        gCounting = true;
        playAll(event);
        gCounting = false;
        EXPECT_EQ(gAllocations, 0u) << event.name;
      }
      EXPECT_EQ(fills, 0u);
    }
  }
#endif
}

// The deepest price of a book can be listed without a quantity. The book has
// said that nothing rests there, so an order that joins later is the first.
TEST(QueueLevel, NobodyIsAheadAtTheDeepestPriceListedWithoutAQuantity)
{
  atALevel(kInTurn,
           [](SidedSimulator& sim)
           {
             sim.levels({{100.0, 10.0}, {99.0, 4.0}, {98.0, 0.0}}, {{101.0, 5.0}});
             sim.rest(sim.order(1, 1.0, 98.0));
             sim.print(98.0, 1.0);
             EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@98 maker"}));
           });
}
