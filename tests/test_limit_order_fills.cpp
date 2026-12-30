/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// When a limit order fills because of where the price is: the price goes
// through a resting order, the data has no book, the order is immediate or
// cancel. What a trade at the price of a resting order does is in
// test_queue_level.

#include "lrvx/backtest/backtest_runner.h"
#include "lrvx/book/events/trade_event.h"
#include "lrvx/engine/symbol_registry.h"
#include "lrvx/replay/binary_format_v1.h"
#include "lrvx/replay/writers/binary_log_writer.h"
#include "lrvx/strategy/strategy.h"

#include "support/simulator_harness.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <limits>
#include <random>

using namespace lrvx;
using namespace lrvx::test_simulator;

namespace
{
constexpr QueueModel kNoModel[] = {QueueModel::NONE};
constexpr QueueModel kInTurn[] = {QueueModel::TOB, QueueModel::FULL};
// One raw unit of a price or a quantity.
constexpr double kUnit = 1e-8;

const Trail kNothing{};

std::string line(const std::string& status, OrderId id, const std::string& rest = "")
{
  return status + ' ' + std::to_string(id) + (rest.empty() ? "" : ' ' + rest);
}

Trail sorted(Trail trail)
{
  std::sort(trail.begin(), trail.end());
  return trail;
}

// The events of the market that go through a buy at 100 or at 99.5, down to
// 99. All but the trade leave 99 as the best offer.
struct Move
{
  const char* name;
  bool movesTheBook;
  std::function<void(SidedSimulator&)> play;
};

const std::vector<Move>& movesTo99()
{
  static const std::vector<Move> moves{
      {"trade", false, [](SidedSimulator& sim)
       { sim.print(99.0, 1.0); }},
      {"book", true, [](SidedSimulator& sim)
       { sim.levels({{98.0, 5.0}, {97.0, 5.0}}, {{99.0, 5.0}, {100.0, 5.0}}); }},
      {"top of book", true, [](SidedSimulator& sim)
       { sim.top({{98.0, 5.0}}, {{99.0, 5.0}}); }},
      {"bar", true, [](SidedSimulator& sim)
       { sim.step(99.0); }},
  };
  return moves;
}

// Every move against every model of `models` and either side, with the market
// at 99/101 before it.
void onEveryMove(std::span<const QueueModel> models,
                 const std::function<void(SidedSimulator&, const Move&)>& test)
{
  for (const Move& move : movesTo99())
  {
    SCOPED_TRACE(move.name);
    onEitherSide(models,
                 [&](SidedSimulator& sim)
                 {
                   sim.levels({{99.0, 5.0}}, {{101.0, 5.0}});
                   test(sim, move);
                 });
  }
}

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

// === The price goes through a resting order ===

TEST(LimitOrderFills, ATradeThroughThePriceFillsTheOrderWhateverItsSize)
{
  onEitherSide(kEveryModel,
               [](SidedSimulator& sim)
               {
                 OrderId id = 0;
                 for (const double size : {0.1, 1.0, 1000.0})
                 {
                   for (const bool hitsUs : {true, false})
                   {
                     SCOPED_TRACE(std::to_string(size) + (hitsUs ? " against us" : " with us"));
                     sim.levels({{100.0, 500.0}}, {{101.0, 5.0}});
                     sim.rest(sim.order(++id, 1.0, 100.0));
                     hitsUs ? sim.print(99.9, size) : sim.lift(99.9, size);
                     EXPECT_EQ(sim.take(), (Trail{line("FILLED", id, "1@100 maker")}));
                     EXPECT_FALSE(sim.listed(id));
                   }
                 }
               });
}

TEST(LimitOrderFills, ATradeWithoutASizeThroughThePriceFillsTheOrder)
{
  onEitherSide(kEveryModel,
               [](SidedSimulator& sim)
               {
                 sim.levels({{100.0, 500.0}}, {{101.0, 5.0}});
                 sim.rest(sim.order(1, 1.0, 100.0));
                 sim.exec.onTrade(SYM, sim.price(100.0), /*isBuy=*/true);
                 sim.exec.onTrade(SYM, sim.price(100.0), /*isBuy=*/false);
                 EXPECT_EQ(sim.take(), kNothing);
                 sim.exec.onTrade(SYM, sim.price(99.9), /*isBuy=*/true);
                 EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@100 maker"}));
               });
}

TEST(LimitOrderFills, OneUnitPastThePriceIsThroughItAndThePriceItselfIsNot)
{
  onEitherSide(kEveryModel,
               [](SidedSimulator& sim)
               {
                 sim.levels({{100.0, 500.0}}, {{101.0, 5.0}});
                 sim.rest(sim.order(1, 1.0, 100.0));
                 sim.lift(100.0, 1000.0);
                 sim.lift(100.0 + kUnit, 1000.0);
                 EXPECT_EQ(sim.take(), kNothing);
                 sim.lift(100.0 - kUnit, 0.1);
                 EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@100 maker"}));
               });
}

TEST(LimitOrderFills, WithoutAModelATradeAtThePriceOfABookIsNotAFill)
{
  onEitherSide(kNoModel,
               [](SidedSimulator& sim)
               {
                 sim.levels({{99.0, 5.0}}, {{101.0, 5.0}});
                 sim.rest(sim.order(1, 1.0, 100.0));
                 sim.print(100.0, 1000.0);
                 sim.lift(100.0, 1000.0);
                 EXPECT_EQ(sim.take(), kNothing);
                 EXPECT_EQ(sim.left(1), 1.0);
               });
}

TEST(LimitOrderFills, ATradeThroughThePriceFillsWhatIsLeftOfAPartlyFilledOrder)
{
  struct Case
  {
    QueueModel model;
    double tradedAtThePrice;
    Trail expected;
  };
  const Case cases[] = {
      {QueueModel::TOB, 3.0, {"PARTIALLY_FILLED 1 1@100 maker", "FILLED 1 2@100 maker"}},
      {QueueModel::FULL, 3.0, {"PARTIALLY_FILLED 1 1@100 maker", "FILLED 1 2@100 maker"}},
      {QueueModel::PRO_RATA, 1.0, {"PARTIALLY_FILLED 1 0.6@100 maker", "FILLED 1 2.4@100 maker"}},
      {QueueModel::PRO_RATA_WITH_FIFO, 1.0, {"PARTIALLY_FILLED 1 0.6@100 maker", "FILLED 1 2.4@100 maker"}},
      {QueueModel::TOP_PRO_LMM, 1.0, {"PARTIALLY_FILLED 1 0.36@100 maker", "FILLED 1 2.64@100 maker"}},
      {QueueModel::PRO_RATA_WITH_PRIORITY, 1.0, {"PARTIALLY_FILLED 1 0.6@100 maker", "FILLED 1 2.4@100 maker"}},
  };
  for (const Case& c : cases)
  {
    onEitherSide(std::span(&c.model, 1),
                 [&](SidedSimulator& sim)
                 {
                   sim.levels({{100.0, 2.0}}, {{101.0, 5.0}});
                   sim.rest(sim.order(1, 3.0, 100.0));
                   sim.print(100.0, c.tradedAtThePrice);
                   sim.print(99.0, 0.1);
                   EXPECT_EQ(sim.events.back().order.filledQuantity, Quantity::fromDouble(3.0));
                   EXPECT_EQ(sim.take(), c.expected);
                   EXPECT_EQ(sim.filledRaw(1), Quantity::fromDouble(3.0).raw());
                 });
  }
}

TEST(LimitOrderFills, TheSmallestAndTheLargestOrderFillInFull)
{
  onEveryMove(kEveryModel,
              [](SidedSimulator& sim, const Move& move)
              {
                constexpr double kHuge = 100'000'000.0;
                sim.levels({{100.0, kHuge}}, {{101.0, 5.0}});
                sim.rest(sim.order(1, kUnit, 100.0));
                sim.rest(sim.order(2, kHuge, 100.0));
                move.play(sim);
                EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1e-08@100 maker", "FILLED 2 1e+08@100 maker"}));
                EXPECT_EQ(sim.filledRaw(1), 1);
                EXPECT_EQ(sim.filledRaw(2), Quantity::fromDouble(kHuge).raw());
              });
}

TEST(LimitOrderFills, ABookWithTheOtherSideAtOrThroughThePriceFillsTheOrder)
{
  struct Case
  {
    const char* name;
    Simulator::Levels ours;
    Simulator::Levels theirs;
    Trail expected;
  };
  const Trail filled{"FILLED 1 1@100 maker"};
  const Case cases[] = {
      {"through", {{89.0, 5.0}}, {{90.0, 5.0}}, filled},
      {"at", {{99.0, 5.0}}, {{100.0, 5.0}}, filled},
      {"at, less than the order", {{99.0, 5.0}}, {{100.0, 0.1}}, filled},
      {"locked", {{100.0, 5.0}}, {{100.0, 5.0}}, filled},
      {"no side of ours", {}, {{100.0, 5.0}}, filled},
      {"one unit away", {{99.0, 5.0}}, {{100.0 + kUnit, 5.0}}, {}},
      {"no other side", {{99.0, 5.0}}, {}, {}},
      {"empty", {}, {}, {}},
  };
  for (const Case& c : cases)
  {
    for (const bool wholeBook : {true, false})
    {
      SCOPED_TRACE(std::string(c.name) + (wholeBook ? ", book" : ", top of book"));
      onEitherSide(kEveryModel,
                   [&](SidedSimulator& sim)
                   {
                     sim.levels({{99.0, 5.0}}, {{101.0, 5.0}});
                     sim.rest(sim.order(1, 1.0, 100.0));
                     wholeBook ? sim.levels(c.ours, c.theirs) : sim.top(c.ours, c.theirs);
                     EXPECT_EQ(sim.take(), c.expected);
                   });
    }
  }
}

TEST(LimitOrderFills, TheVolumeAheadDoesNotHoldBackAnOrderThePriceWentThrough)
{
  onEveryMove(kEveryModel,
              [](SidedSimulator& sim, const Move& move)
              {
                sim.levels({{100.0, 500.0}, {99.0, 700.0}}, {{101.0, 5.0}});
                sim.rest(sim.order(1, 1.0, 100.0));
                move.play(sim);
                EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@100 maker"}));
                move.play(sim);
                EXPECT_EQ(sim.take(), kNothing);
              });
}

TEST(LimitOrderFills, ThePriceFillsTheOrdersItPassedInTheOrderTheyRestIn)
{
  onEveryMove(kEveryModel,
              [](SidedSimulator& sim, const Move& move)
              {
                sim.rest(sim.order(5, 1.0, 99.5));
                sim.rest(sim.order(2, 2.0, 100.0));
                sim.rest(sim.order(7, 1.0, 98.5));
                sim.rest(sim.order(1, 3.0, 99.5));
                sim.rest(sim.order(4, 4.0, 100.0));
                move.play(sim);
                EXPECT_EQ(sim.take(), (Trail{"FILLED 5 1@99.5 maker", "FILLED 2 2@100 maker",
                                             "FILLED 1 3@99.5 maker", "FILLED 4 4@100 maker"}));
                EXPECT_EQ(sim.left(7), 1.0);
              });
}

TEST(LimitOrderFills, OnlyTheSideThePriceWentThroughFills)
{
  onEveryMove(kEveryModel,
              [](SidedSimulator& sim, const Move& move)
              {
                Order quote = sim.order(2, 1.0, 100.5);
                quote.side = sim.side == Side::BUY ? Side::SELL : Side::BUY;
                sim.rest(sim.order(1, 1.0, 100.0));
                sim.rest(quote);
                move.play(sim);
                EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@100 maker"}));

                sim.levels({{101.0, 5.0}}, {{102.0, 5.0}});
                EXPECT_EQ(sim.take(), (Trail{"FILLED 2 1@100.5 maker"}));
              });
}

TEST(LimitOrderFills, ATradeGoesThroughOneSideOfAQuoteAtATime)
{
  onEitherSide(kEveryModel,
               [](SidedSimulator& sim)
               {
                 Order quote = sim.order(2, 1.0, 100.5);
                 quote.side = sim.side == Side::BUY ? Side::SELL : Side::BUY;
                 sim.levels({{99.0, 5.0}}, {{101.0, 5.0}});
                 sim.rest(sim.order(1, 1.0, 100.0));
                 sim.rest(quote);
                 sim.print(100.25, 10.0);
                 sim.lift(100.25, 10.0);
                 EXPECT_EQ(sim.take(), kNothing);
                 sim.print(100.75, 10.0);
                 EXPECT_EQ(sim.take(), (Trail{"FILLED 2 1@100.5 maker"}));
                 sim.lift(99.5, 10.0);
                 EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@100 maker"}));
               });
}

TEST(LimitOrderFills, NobodyIsLeftInTheQueueOfAPriceTheMarketPassed)
{
  onEveryMove(kModelsWithAQueue,
              [](SidedSimulator& sim, const Move& move)
              {
                sim.levels({{100.0, 500.0}}, {{101.0, 5.0}});
                sim.rest(sim.order(1, 1.0, 100.0));
                move.play(sim);
                ASSERT_EQ(sim.events.size(), 1u);
                EXPECT_EQ(sim.events[0].status, OrderEventStatus::FILLED);
                EXPECT_EQ(sim.events[0].queueAhead, Quantity{});
                EXPECT_EQ(sim.events[0].queueTotal, Quantity{});
              });
}

TEST(LimitOrderFills, TheOrdersATradePassedFillBeforeTheOnesAtItsPrice)
{
  onEitherSide(kModelsWithAQueue,
               [](SidedSimulator& sim)
               {
                 sim.levels({{98.0, 7.0}}, {{101.0, 5.0}});
                 sim.rest(sim.order(2, 1.0, 99.0));
                 sim.rest(sim.order(1, 1.0, 100.0));
                 sim.print(99.0, 5.0);
                 EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@100 maker", "FILLED 2 1@99 maker"}));
               });
}

TEST(LimitOrderFills, ASideThatWentEmptyDoesNotKeepItsLastPrice)
{
  onEitherSide(kEveryModel,
               [](SidedSimulator& sim)
               {
                 sim.levels({{98.0, 5.0}}, {{99.0, 5.0}});
                 sim.levels({{98.0, 5.0}}, {});
                 sim.rest(sim.order(1, 1.0, 100.0));
                 sim.levels({{98.0, 5.0}}, {});
                 sim.top({{98.0, 5.0}}, {});
                 EXPECT_EQ(sim.take(), kNothing);
               });
}

TEST(LimitOrderFills, AMarketOrderThatWaitedForDataTakesTheFirstPrice)
{
  for (const Feed kind : kFeeds)
  {
    SCOPED_TRACE(nameOf(kind));
    onEitherSide(kEveryModel,
                 [&](SidedSimulator& sim)
                 {
                   sim.rest(market(1, sim.side, 1.0));
                   sim.feed(kind, 100.0);
                   ASSERT_EQ(sim.events.size(), 1u);
                   EXPECT_EQ(sim.events[0].status, OrderEventStatus::FILLED);
                   EXPECT_FALSE(sim.events[0].isMaker);
                 });
  }
}

TEST(LimitOrderFills, TheOrdersOfAnotherSymbolStay)
{
  for (const SymbolId symbol : {SymbolId{2}, SymbolId{256}, SymbolId{300}})
  {
    SCOPED_TRACE(symbol);
    onEveryMove(kEveryModel,
                [&](SidedSimulator& sim, const Move& move)
                {
                  const Price ours = Price::fromDouble(sim.side == Side::BUY ? 99.0 : 101.0);
                  const Price theirs = Price::fromDouble(sim.side == Side::BUY ? 101.0 : 99.0);
                  sim.exec.onTrade(symbol, ours, Quantity::fromDouble(1.0), true);
                  std::pmr::vector<BookLevel> own{{ours, Quantity::fromDouble(5.0)}};
                  std::pmr::vector<BookLevel> other{{theirs, Quantity::fromDouble(5.0)}};
                  sim.side == Side::BUY ? sim.exec.onBookUpdate(symbol, own, other)
                                        : sim.exec.onBookUpdate(symbol, other, own);
                  Order elsewhere = sim.order(2, 1.0, 100.0);
                  elsewhere.symbol = symbol;
                  sim.rest(elsewhere);
                  sim.rest(sim.order(1, 1.0, 100.0));
                  move.play(sim);
                  EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@100 maker"}));
                  EXPECT_EQ(sim.left(2), 1.0);

                  sim.exec.onTrade(symbol, sim.price(99.5), Quantity::fromDouble(0.1), true);
                  EXPECT_EQ(sim.take(), (Trail{"FILLED 2 1@100 maker"}));
                });
  }
}

TEST(LimitOrderFills, ASymbolOfAnyNumberFillsAlike)
{
  for (const SymbolId symbol : {SymbolId{255}, SymbolId{256}, SymbolId{100'000}})
  {
    SCOPED_TRACE(symbol);
    for (const Move& move : movesTo99())
    {
      SCOPED_TRACE(move.name);
      onEitherSide(
          kEveryModel,
          [&](SidedSimulator& sim)
          {
            sim.levels({{100.0, 500.0}}, {{101.0, 5.0}});
            sim.rest(sim.order(1, 1.0, 100.0));
            move.play(sim);
            EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@100 maker"}));
          },
          symbol);
    }
  }
}

TEST(LimitOrderFills, EveryKindOfOrderThatRestsAtALimitFills)
{
  onEveryMove(kEveryModel,
              [](SidedSimulator& sim, const Move& move)
              {
                sim.rest(sim.order(1, 1.0, 100.0, TimeInForce::POST_ONLY));
                sim.rest(goodTill(sim.order(2, 1.0, 100.0), 1'000));

                Order stop = sim.order(3, 1.0, 99.5);
                stop.type = OrderType::STOP_LIMIT;
                stop.triggerPrice = sim.price(102.0);
                sim.exec.submitOrder(stop);
                sim.levels({{102.0, 5.0}}, {{103.0, 5.0}});
                sim.print(102.0, 1.0);
                EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 3", "ACCEPTED 3", "PENDING_TRIGGER 3", "TRIGGERED 3"}));
                EXPECT_EQ(sim.left(3), 1.0);

                move.play(sim);
                EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@100 maker", "FILLED 2 1@100 maker",
                                             "FILLED 3 1@99.5 maker"}));
              });
}

TEST(LimitOrderFills, AnOrderFromBeforeTheModelWasSetFillsWhenThePriceGoesThroughIt)
{
  for (const QueueModel later : kModelsWithAQueue)
  {
    SCOPED_TRACE(modelName(later));
    onEveryMove(kNoModel,
                [&](SidedSimulator& sim, const Move& move)
                {
                  sim.rest(sim.order(1, 1.0, 100.0));
                  sim.exec.setQueueModel(later, 8);
                  sim.levels({{100.0, 500.0}}, {{101.0, 5.0}});
                  EXPECT_EQ(sim.take(), kNothing);
                  move.play(sim);
                  EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@100 maker"}));
                });
  }
}

TEST(LimitOrderFills, AFillOfAnOrderThePriceWentThroughTakesNothingFromTheTradeAtItsOwnPrice)
{
  onEitherSide(kInTurn,
               [](SidedSimulator& sim)
               {
                 sim.levels({{100.0, 5.0}, {99.0, 10.0}}, {{101.0, 5.0}});
                 sim.rest(sim.order(1, 3.0, 100.0));
                 sim.rest(sim.order(2, 2.0, 99.0));
                 sim.print(99.0, 11.0);
                 EXPECT_EQ(sorted(sim.take()), (Trail{"FILLED 1 3@100 maker", "PARTIALLY_FILLED 2 1@99 maker"}));
                 EXPECT_EQ(sim.exec.fills().size(), 2u);
               });
}

// === Bars ===

TEST(LimitOrderFills, ABarThatOnlyReachesThePriceFillsWithoutAModelAlone)
{
  onEitherSide(kEveryModel,
               [](SidedSimulator& sim)
               {
                 sim.step(101.0);
                 sim.rest(sim.order(1, 1.0, 100.0));
                 sim.rest(sim.order(2, 2.0, 100.0));
                 const Trail both{"FILLED 1 1@100 maker", "FILLED 2 2@100 maker"};
                 sim.step(100.0);
                 EXPECT_EQ(sim.take(), sim.model == QueueModel::NONE ? both : kNothing);
                 sim.step(100.0 - kUnit);
                 EXPECT_EQ(sim.take(), sim.model == QueueModel::NONE ? kNothing : both);
               });
}

TEST(LimitOrderFills, ABarThroughThePriceFillsAWholeLevelOfOrders)
{
  onEitherSide(kEveryModel,
               [](SidedSimulator& sim)
               {
                 sim.levels({{100.0, 500.0}}, {{101.0, 5.0}});
                 sim.rest(sim.order(1, 1.0, 100.0));
                 sim.levels({{100.0, 900.0}}, {{101.0, 5.0}});
                 sim.rest(sim.order(2, 20.0, 100.0));
                 sim.rest(sim.order(3, 1.0, 100.0));
                 sim.step(99.9);
                 EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@100 maker", "FILLED 2 20@100 maker",
                                              "FILLED 3 1@100 maker"}));
               });
}

TEST(LimitOrderFills, AnExtremeOfTheBarThroughThePriceFillsTheOrderOnce)
{
  onEitherSide(kEveryModel,
               [](SidedSimulator& sim)
               {
                 sim.step(101.0);
                 sim.rest(sim.order(1, 1.0, 100.0));
                 const Price high = std::max(sim.price(99.0), sim.price(102.0));
                 const Price low = std::min(sim.price(99.0), sim.price(102.0));
                 sim.exec.onBar(SYM, sim.price(101.0), high, low, sim.price(101.0));
                 EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@100 maker"}));

                 sim.rest(sim.order(2, 1.0, 100.0));
                 sim.exec.onBar(SYM, high, low, sim.price(101.0));
                 EXPECT_EQ(sim.take(), (Trail{"FILLED 2 1@100 maker"}));
               });
}

// === Icebergs ===

TEST(LimitOrderFills, AnIcebergThePriceWentThroughFillsSliceBySlice)
{
  using Priority = SimulatedExecutor::IcebergPriorityMode;
  for (const Priority priority : {Priority::Back, Priority::Retain})
  {
    SCOPED_TRACE(priority == Priority::Back ? "back" : "retain");
    onEveryMove(kEveryModel,
                [&](SidedSimulator& sim, const Move& move)
                {
                  sim.exec.setIcebergPriorityMode(priority);
                  sim.rest(sim.sliced(1, 5.0, 2.0, 100.0));
                  sim.rest(sim.order(2, 1.0, 100.0));
                  sim.levels({{100.0, 500.0}}, {{101.0, 5.0}});
                  move.play(sim);
                  EXPECT_EQ(sim.trailOf(2), (Trail{"FILLED 2 1@100 maker"}));
                  EXPECT_EQ(sim.trailOf(1), (Trail{"PARTIALLY_FILLED 1 2@100 maker",
                                                   "PARTIALLY_FILLED 1 2@100 maker",
                                                   "FILLED 1 1@100 maker"}));
                  EXPECT_EQ(sim.events.size(), 4u);
                  EXPECT_FALSE(sim.listed(1));
                });
  }
}

TEST(LimitOrderFills, AnIcebergThePriceWentThroughStartsWithWhatIsLeftOfItsSlice)
{
  onEveryMove(kInTurn,
              [](SidedSimulator& sim, const Move& move)
              {
                sim.rest(sim.sliced(1, 6.0, 2.0, 100.0));
                sim.print(100.0, 0.5);
                move.play(sim);
                EXPECT_EQ(sim.take(),
                          (Trail{"PARTIALLY_FILLED 1 0.5@100 maker", "PARTIALLY_FILLED 1 1.5@100 maker",
                                 "PARTIALLY_FILLED 1 2@100 maker", "FILLED 1 2@100 maker"}));
              });
}

TEST(LimitOrderFills, ATradeAtThePriceLeavesOutTheSliceThatIsNotShownYet)
{
  onEveryMove(kModelsWithAQueue,
              [](SidedSimulator& sim, const Move& move)
              {
                sim.exec.setIcebergRefreshLatency(100);
                sim.rest(sim.sliced(1, 6.0, 2.0, 100.0));
                move.play(sim);
                EXPECT_EQ(sim.take(), (Trail{"PARTIALLY_FILLED 1 2@100 maker"}));
                sim.levels({{99.0, 5.0}}, {{101.0, 5.0}});
                sim.rest(sim.order(2, 1.0, 100.0));
                sim.print(100.0, 1.0);
                EXPECT_EQ(sim.take(), (Trail{"FILLED 2 1@100 maker"}));
              });
}

TEST(LimitOrderFills, ASliceThatIsNotShownYetWaitsForItsTime)
{
  onEveryMove(kEveryModel,
              [](SidedSimulator& sim, const Move& move)
              {
                sim.exec.setIcebergRefreshLatency(100);
                sim.rest(sim.sliced(1, 6.0, 2.0, 100.0));
                sim.at(10);
                move.play(sim);
                EXPECT_EQ(sim.take(), (Trail{"PARTIALLY_FILLED 1 2@100 maker"}));
                sim.at(109);
                move.play(sim);
                EXPECT_EQ(sim.take(), kNothing);
                sim.at(110);
                move.play(sim);
                EXPECT_EQ(sim.take(), (Trail{"PARTIALLY_FILLED 1 2@100 maker"}));
                sim.at(210);
                move.play(sim);
                EXPECT_EQ(sim.take(), (Trail{"FILLED 1 2@100 maker"}));
              });
}

// === A strategy that acts inside a fill ===

TEST(LimitOrderFills, AnIcebergAFillMadeSmallerTradesTheSliceItShowsNow)
{
  onEitherSide(kInTurn,
               [](SidedSimulator& sim)
               {
                 sim.levels({{99.0, 7.0}}, {{101.0, 5.0}});
                 sim.rest(sim.order(1, 1.0, 100.0));
                 sim.rest(sim.sliced(2, 6.0, 4.0, 100.0));
                 onFirstFillOf(sim, 1, [&]
                               { sim.exec.replaceOrder(2, sim.sliced(2, 6.0, 2.0, 100.0)); });
                 sim.print(100.0, 5.0);
                 EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@100 maker", "REPLACED 2->2",
                                              "PARTIALLY_FILLED 2 2@100 maker"}));
               });
}

TEST(LimitOrderFills, AFillCanCancelTheNextOneOfTheSameEvent)
{
  onEveryMove(kEveryModel,
              [](SidedSimulator& sim, const Move& move)
              {
                sim.rest(sim.order(1, 1.0, 100.0));
                sim.rest(sim.order(2, 1.0, 100.0));
                sim.rest(sim.order(3, 1.0, 99.5));
                onFirstFillOf(sim, 1, [&]
                              { sim.exec.cancelOrder(2); });
                move.play(sim);
                EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@100 maker", "CANCELED 2",
                                             "FILLED 3 1@99.5 maker"}));
              });
}

TEST(LimitOrderFills, AFillCanCancelTheRestOfItsOwnIceberg)
{
  onEveryMove(kEveryModel,
              [](SidedSimulator& sim, const Move& move)
              {
                sim.rest(sim.sliced(1, 6.0, 2.0, 100.0));
                onFirstFillOf(sim, 1, [&]
                              { sim.exec.cancelOrder(1); });
                move.play(sim);
                EXPECT_EQ(sim.take(), (Trail{"PARTIALLY_FILLED 1 2@100 maker", "CANCELED 1"}));
                EXPECT_FALSE(sim.listed(1));
              });
}

TEST(LimitOrderFills, AnOrderAFillMovedAwayDoesNotFillAtItsOldPrice)
{
  onEveryMove(kEveryModel,
              [](SidedSimulator& sim, const Move& move)
              {
                sim.rest(sim.order(1, 1.0, 100.0));
                sim.rest(sim.order(2, 1.0, 100.0));
                sim.rest(sim.order(3, 1.0, 100.0));
                onFirstFillOf(sim, 1, [&]
                              { sim.exec.replaceOrder(2, sim.order(2, 1.0, 95.0)); });
                move.play(sim);
                EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@100 maker", "REPLACED 2->2",
                                             "FILLED 3 1@100 maker"}));
                EXPECT_EQ(sim.left(2), 1.0);
                sim.print(94.0, 0.1);
                EXPECT_EQ(sim.take(), (Trail{"FILLED 2 1@95 maker"}));
              });
}

TEST(LimitOrderFills, AnOrderAFillMovedToAPriceTheEventAlsoPassedFillsThere)
{
  onEveryMove(kEveryModel,
              [](SidedSimulator& sim, const Move& move)
              {
                sim.rest(sim.order(1, 1.0, 100.0));
                sim.rest(sim.order(2, 1.0, 100.0));
                onFirstFillOf(sim, 1, [&]
                              { sim.exec.replaceOrder(2, sim.order(2, 1.0, 99.5)); });
                move.play(sim);
                // A book or a bar is already there when the replacement
                // arrives, so it takes from it.
                EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@100 maker", "REPLACED 2->2",
                                             move.movesTheBook ? "FILLED 2 1@99 taker"
                                                               : "FILLED 2 1@99.5 maker"}));
              });
}

TEST(LimitOrderFills, AnOrderAFillAddedIsNotAMakerInTheSameEvent)
{
  for (const OrderId added : {OrderId{9}, OrderId{1}})
  {
    SCOPED_TRACE(added == 1 ? "under the id of the filled one" : "under a new id");
    onEveryMove(kEveryModel,
                [&](SidedSimulator& sim, const Move& move)
                {
                  sim.rest(sim.order(1, 1.0, 100.0));
                  onFirstFillOf(sim, 1, [&]
                                { sim.exec.submitOrder(sim.order(added, 2.0, 100.0)); });
                  move.play(sim);
                  Trail expected{"FILLED 1 1@100 maker", line("SUBMITTED", added), line("ACCEPTED", added)};
                  if (move.movesTheBook)
                  {
                    expected.push_back(line("FILLED", added, "2@99 taker"));
                    EXPECT_EQ(sim.take(), expected);
                    return;
                  }
                  EXPECT_EQ(sim.take(), expected);
                  sim.print(99.0, 0.1);
                  EXPECT_EQ(sim.take(), (Trail{line("FILLED", added, "2@100 maker")}));
                });
  }
}

TEST(LimitOrderFills, AnOrderAFillAddedMissesBothPartsOfATrade)
{
  struct Case
  {
    const char* name;
    double resting;
    double added;
  };
  // The trade at 99 goes through one of the prices and stops at the other.
  for (const Case& c : {Case{"added at the price of the trade", 100.0, 99.0},
                        Case{"added where the trade went through", 99.0, 100.0}})
  {
    SCOPED_TRACE(c.name);
    onEitherSide(kModelsWithAQueue,
                 [&](SidedSimulator& sim)
                 {
                   sim.levels({{98.0, 5.0}}, {{101.0, 5.0}});
                   sim.rest(sim.order(1, 1.0, c.resting));
                   onFirstFillOf(sim, 1, [&]
                                 { sim.exec.submitOrder(sim.order(2, 1.0, c.added)); });
                   sim.print(99.0, 5.0);
                   EXPECT_EQ(sim.take(), (Trail{line("FILLED", 1, c.resting == 99.0 ? "1@99 maker" : "1@100 maker"),
                                                "SUBMITTED 2", "ACCEPTED 2"}));
                   EXPECT_EQ(sim.left(2), 1.0);
                 });
  }
}

TEST(LimitOrderFills, TheNextEventOfTheMarketInsideAFillFillsEachOrderOnce)
{
  onEveryMove(kEveryModel,
              [](SidedSimulator& sim, const Move& move)
              {
                sim.rest(sim.order(1, 1.0, 100.0));
                sim.rest(sim.order(2, 1.0, 100.0));
                sim.rest(sim.sliced(3, 3.0, 2.0, 99.5));
                onFirstFillOf(sim, 1, [&]
                              { sim.print(98.5, 0.1); });
                move.play(sim);
                EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@100 maker", "FILLED 2 1@100 maker",
                                             "PARTIALLY_FILLED 3 2@99.5 maker", "FILLED 3 1@99.5 maker"}));
                EXPECT_EQ(sim.exec.fills().size(), 4u);
              });
}

TEST(LimitOrderFills, TheBookInsideAFillDoesNotCallBackTheTradeThatBroughtIt)
{
  onEitherSide(kEveryModel,
               [](SidedSimulator& sim)
               {
                 sim.levels({{99.0, 5.0}}, {{101.0, 5.0}});
                 sim.rest(sim.order(1, 1.0, 100.0));
                 sim.rest(sim.order(2, 1.0, 100.0));
                 onFirstFillOf(sim, 1, [&]
                               { sim.levels({{99.5, 5.0}}, {{102.0, 5.0}}); });
                 sim.print(99.0, 1.0);
                 EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@100 maker", "FILLED 2 1@100 maker"}));
               });
}

TEST(LimitOrderFills, OneLegOfAnOcoFillsWhenThePriceGoesThroughBoth)
{
  onEveryMove(kEveryModel,
              [](SidedSimulator& sim, const Move& move)
              {
                sim.exec.submitOCO({.order1 = sim.order(1, 1.0, 100.0), .order2 = sim.order(2, 1.0, 99.5)});
                sim.take();
                move.play(sim);
                EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@100 maker", "CANCELED 2"}));
              });
}

// === Submit latency ===

TEST(LimitOrderFills, AnOrderOnItsWayIsNotReachedByATradeThroughItsPrice)
{
  onEitherSide(kEveryModel,
               [](SidedSimulator& sim)
               {
                 sim.exec.setSubmitAckLatency(100, 0);
                 sim.levels({{99.0, 5.0}}, {{101.0, 5.0}});
                 sim.exec.submitOrder(sim.order(1, 1.0, 100.0));
                 sim.at(99).print(99.0, 5.0);
                 EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1"}));
                 sim.at(120).lift(101.0, 1.0);
                 EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 1"}));
                 sim.at(130).print(99.0, 0.1);
                 EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@100 maker"}));
               });
}

TEST(LimitOrderFills, AnOrderThatArrivesAfterThePriceWentPastItIsATaker)
{
  onEitherSide(kEveryModel,
               [](SidedSimulator& sim)
               {
                 sim.exec.setSubmitAckLatency(100, 0);
                 sim.levels({{99.0, 5.0}}, {{101.0, 5.0}});
                 sim.exec.submitOrder(sim.order(1, 1.0, 100.0));
                 sim.at(50).levels({{89.0, 5.0}}, {{90.0, 5.0}});
                 EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1"}));
                 sim.at(150).levels({{89.0, 5.0}}, {{90.0, 5.0}});
                 EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 1", "FILLED 1 1@90 taker"}));
               });
}

// === Data without a book ===

TEST(LimitOrderFills, WithoutABookAnOrderAtOrBeyondTheLastTradeIsATaker)
{
  onEitherSide(kEveryModel,
               [](SidedSimulator& sim)
               {
                 sim.print(103.0, 1.0);
                 sim.lift(100.0, 0.1);
                 for (const double price : {100.0, 100.0 + kUnit, 102.0})
                 {
                   SCOPED_TRACE(price);
                   sim.exec.submitOrder(sim.order(1, 1000.0, price));
                   EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "ACCEPTED 1", "FILLED 1 1000@100 taker"}));
                 }
                 sim.exec.submitOrder(sim.sliced(2, 10.0, 2.0, 100.0));
                 EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 2", "ACCEPTED 2", "FILLED 2 10@100 taker"}));

                 sim.rest(sim.order(3, 1.0, 100.0 - kUnit));
                 // The one before may trade here, but no more than rest.
                 sim.lift(105.0, 0.1);
                 sim.take();
                 sim.rest(sim.order(4, 1.0, 102.0));
               });
}

TEST(LimitOrderFills, WithoutABookAPostOnlyOrderAtOrBeyondTheLastTradeIsRefused)
{
  onEitherSide(kEveryModel,
               [](SidedSimulator& sim)
               {
                 sim.print(100.0, 1.0);
                 for (const double price : {100.0, 102.0})
                 {
                   SCOPED_TRACE(price);
                   sim.exec.submitOrder(sim.order(1, 1.0, price, TimeInForce::POST_ONLY));
                   EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "ACCEPTED 1", "REJECTED 1 "}));
                   EXPECT_FALSE(sim.listed(1));
                 }
                 sim.rest(sim.order(2, 1.0, 100.0 - kUnit, TimeInForce::POST_ONLY));
               });
}

TEST(LimitOrderFills, WithoutABookAReplacementOrATriggeredOrderTakesAtTheLastTrade)
{
  onEitherSide(kEveryModel,
               [](SidedSimulator& sim)
               {
                 sim.print(100.0, 1.0);
                 sim.rest(sim.order(1, 1.0, 95.0));
                 sim.exec.replaceOrder(1, sim.order(1, 2.0, 101.0));
                 EXPECT_EQ(sim.take(), (Trail{"REPLACED 1->1", "FILLED 1 2@100 taker"}));

                 Order stop = sim.order(2, 1.0, 106.0);
                 stop.type = OrderType::STOP_LIMIT;
                 stop.triggerPrice = sim.price(105.0);
                 sim.exec.submitOrder(stop);
                 sim.print(105.0, 1.0);
                 EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 2", "ACCEPTED 2", "PENDING_TRIGGER 2",
                                              "TRIGGERED 2", "FILLED 2 1@105 taker"}));
               });
}

TEST(LimitOrderFills, WithoutABookOrAModelATradeAtThePriceFillsTheOrder)
{
  for (const double reached : {100.0, 100.0 - kUnit, 90.0})
  {
    for (const bool hitsUs : {true, false})
    {
      SCOPED_TRACE(std::to_string(reached) + (hitsUs ? " against us" : " with us"));
      onEitherSide(kNoModel,
                   [&](SidedSimulator& sim)
                   {
                     sim.print(101.0, 1.0);
                     sim.rest(sim.order(1, 1.0, 100.0));
                     sim.rest(sim.order(2, 5.0, 100.0));
                     sim.rest(sim.order(3, 1.0, 89.0));
                     sim.print(100.0 + kUnit, 100.0);
                     EXPECT_EQ(sim.take(), kNothing);
                     hitsUs ? sim.print(reached, 0.1) : sim.lift(reached, 0.1);
                     EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@100 maker", "FILLED 2 5@100 maker"}));
                     EXPECT_EQ(sim.left(3), 1.0);
                   });
    }
  }
}

TEST(LimitOrderFills, WithoutABookAModelFillsOnATradeThroughThePriceOnly)
{
  onEitherSide(kModelsWithAQueue,
               [](SidedSimulator& sim)
               {
                 sim.print(101.0, 1.0);
                 sim.rest(sim.order(1, 1.0, 100.0));
                 sim.print(100.0, 1'000'000.0);
                 sim.lift(100.0, 1'000'000.0);
                 EXPECT_EQ(sim.take(), kNothing);
                 sim.print(100.0 - kUnit, 0.1);
                 EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@100 maker"}));
               });
}

TEST(LimitOrderFills, NothingTradesBeforeTheFirstTrade)
{
  onEitherSide(kEveryModel,
               [](SidedSimulator& sim)
               {
                 sim.rest(sim.order(1, 1.0, 100.0));
                 sim.rest(sim.order(2, 1.0, 102.0, TimeInForce::POST_ONLY));
                 sim.exec.submitOrder(sim.order(3, 1.0, 102.0, TimeInForce::IOC));
                 EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 3", "ACCEPTED 3", "CANCELED 3"}));
                 sim.lift(103.0, 1.0);
                 EXPECT_EQ(sim.take(), kNothing);
                 sim.lift(101.0, 1.0);
                 EXPECT_EQ(sim.take(), (Trail{"FILLED 2 1@102 maker"}));
                 sim.lift(99.0, 1.0);
                 EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@100 maker"}));
               });
}

TEST(LimitOrderFills, AnEmptySideOfABookIsNotTheLastTrade)
{
  struct Case
  {
    const char* name;
    std::function<void(SidedSimulator&)> play;
  };
  const Case cases[] = {
      {"book", [](SidedSimulator& sim)
       { sim.levels({{99.0, 5.0}}, {}); }},
      {"top of book", [](SidedSimulator& sim)
       { sim.top({{99.0, 5.0}}, {}); }},
      {"empty book", [](SidedSimulator& sim)
       { sim.levels({}, {}); }},
      {"side that emptied", [](SidedSimulator& sim)
       { sim.levels({{99.0, 5.0}}, {{100.0, 5.0}}); sim.levels({{99.0, 5.0}}, {}); }},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.name);
    onEitherSide(kEveryModel,
                 [&](SidedSimulator& sim)
                 {
                   sim.print(100.0, 1.0);
                   c.play(sim);
                   sim.print(100.0, 1.0);
                   sim.rest(sim.order(1, 1.0, 105.0));
                   sim.rest(sim.order(2, 1.0, 105.0, TimeInForce::POST_ONLY));
                   EXPECT_EQ(sim.left(1), 1.0);
                 });
  }
}

TEST(LimitOrderFills, AfterABarTheLastTradeDoesNotStandForTheBestPrices)
{
  onEitherSide(kEveryModel,
               [](SidedSimulator& sim)
               {
                 sim.step(101.0);
                 sim.print(95.0, 1.0);
                 sim.rest(sim.order(1, 1.0, 100.0));
                 sim.print(100.0, 1000.0);
                 EXPECT_EQ(sim.take(), kNothing);
                 sim.exec.submitOrder(sim.order(2, 1.0, 101.0));
                 EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 2", "ACCEPTED 2", "FILLED 2 1@101 taker"}));
               });
}

TEST(LimitOrderFills, TheBookOfAnotherSymbolIsNotABookOfThisOne)
{
  for (const SymbolId symbol : {SymbolId{1}, SymbolId{300}})
  {
    SCOPED_TRACE(symbol);
    onEitherSide(
        kEveryModel,
        [](SidedSimulator& sim)
        {
          const std::pmr::vector<BookLevel> bids{{Price::fromDouble(50.0), Quantity::fromDouble(1.0)}};
          const std::pmr::vector<BookLevel> asks{{Price::fromDouble(150.0), Quantity::fromDouble(1.0)}};
          sim.exec.onBookUpdate(2, bids, asks);
          sim.exec.onBookUpdate(301, bids, asks);
          sim.print(100.0, 1.0);
          sim.exec.submitOrder(sim.order(1, 1.0, 100.0));
          EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "ACCEPTED 1", "FILLED 1 1@100 taker"}));
        },
        symbol);
  }
}

TEST(LimitOrderFills, ResetForgetsThatThereWasABook)
{
  onEitherSide(kEveryModel,
               [](SidedSimulator& sim)
               {
                 for (const bool bar : {false, true})
                 {
                   SCOPED_TRACE(bar ? "bar" : "book");
                   sim.levels({{99.0, 5.0}}, {});
                   if (bar)
                   {
                     sim.step(101.0);
                   }
                   sim.print(100.0, 1.0);
                   sim.exec.reset();

                   sim.rest(sim.order(1, 1.0, 100.0));
                   sim.exec.cancelOrder(1);
                   sim.print(101.0, 1.0);
                   sim.take();
                   sim.exec.submitOrder(sim.order(2, 1.0, 102.0));
                   EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 2", "ACCEPTED 2", "FILLED 2 1@101 taker"}));
                   sim.exec.reset();
                 }
               });
}

TEST(LimitOrderFills, WithoutABookTheLastTradeAtArrivalCounts)
{
  onEitherSide(kNoModel,
               [](SidedSimulator& sim)
               {
                 sim.exec.setSubmitAckLatency(100, 0);
                 sim.print(101.0, 1.0);
                 sim.exec.submitOrder(sim.order(1, 1.0, 100.0));
                 sim.at(50).print(99.0, 1.0);
                 EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1"}));
                 sim.at(150).print(99.0, 1.0);
                 EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 1", "FILLED 1 1@99 taker"}));

                 sim.exec.submitOrder(sim.order(2, 1.0, 100.0));
                 sim.at(200).print(101.0, 1.0);
                 sim.at(300).print(101.0, 1.0);
                 EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 2", "ACCEPTED 2"}));
                 sim.at(310).print(100.0, 0.1);
                 EXPECT_EQ(sim.take(), (Trail{"FILLED 2 1@100 maker"}));
               });
}

// === Trades from a tape ===

namespace
{
constexpr int64_t kSecond = 1'000'000'000;
constexpr int64_t kStart = 1'767'225'600 * kSecond;

SymbolRegistry& registry()
{
  static SymbolRegistry instance;
  static const SymbolId id = instance.registerSymbol("test", "BTCUSDT");
  EXPECT_EQ(id, SYM);
  return instance;
}

// Buys one lot at 100 the first time it is called.
class BuysAt100 : public Strategy
{
 public:
  BuysAt100() : Strategy(1, std::vector<SymbolId>{SYM}, registry()) {}

  bool onBars{false};

 protected:
  void onSymbolTrade(SymbolContext&, const TradeEvent&) override { buy(!onBars); }
  void onSymbolBar(SymbolContext&, const BarEvent&) override { buy(onBars); }

 private:
  void buy(bool now)
  {
    if (now && !std::exchange(_sent, true))
    {
      emitLimitBuy(SYM, Price::fromDouble(100.0), Quantity::fromDouble(1.0));
    }
  }
  bool _sent{false};
};

// A tape of trades of one lot, thirty seconds apart.
class TradeTape
{
 public:
  explicit TradeTape(const std::vector<double>& prices)
      : path(std::filesystem::temp_directory_path() /
             ("lrvx_limit_order_fills_" + std::to_string(std::random_device{}())))
  {
    std::filesystem::create_directories(path);
    replay::WriterConfig cfg;
    cfg.output_dir = path;
    replay::BinaryLogWriter writer(cfg);
    for (size_t i = 0; i < prices.size(); ++i)
    {
      replay::TradeRecord r{};
      r.exchange_ts_ns = kStart + static_cast<int64_t>(i) * 30 * kSecond;
      r.recv_ts_ns = r.exchange_ts_ns;
      r.price_raw = Price::fromDouble(prices[i]).raw();
      r.qty_raw = Quantity::fromDouble(1.0).raw();
      r.symbol_id = SYM;
      r.side = 1;
      r.trade_id = i + 1;
      writer.writeTrade(r);
    }
    writer.close();
  }
  ~TradeTape() { std::filesystem::remove_all(path); }

  const std::filesystem::path path;
};
}  // namespace

TEST(LimitOrderFills, ALimitOrderFillsOnATapeOfTrades)
{
  const TradeTape tape({101.0, 102.0, 101.0, 100.0, 103.0});
  BuysAt100 strategy;
  BacktestRunner runner;
  runner.setStrategy(&strategy);
  const BacktestResult result = runner.runTape(tape.path);
  ASSERT_EQ(result.fills().size(), 1u);
  EXPECT_EQ(result.fills()[0].price, Price::fromDouble(100.0));
  EXPECT_EQ(result.fills()[0].quantity, Quantity::fromDouble(1.0));
  EXPECT_EQ(result.fills()[0].timestampNs.raw(), kStart + 90 * kSecond);
  EXPECT_TRUE(result.fills()[0].isMaker);
}

TEST(LimitOrderFills, ALimitOrderOfABarStrategyFillsOnTheTradesOfTheTape)
{
  const TradeTape tape({101.0, 102.0, 101.0, 100.5, 100.0, 103.0});
  BuysAt100 strategy;
  strategy.onBars = true;
  BacktestRunner runner;
  runner.setStrategy(&strategy);
  const BacktestResult result = runner.runTapeBarsOnTicks(tape.path, std::chrono::seconds(60));
  ASSERT_EQ(result.fills().size(), 1u);
  EXPECT_EQ(result.fills()[0].price, Price::fromDouble(100.0));
  EXPECT_EQ(result.fills()[0].timestampNs.raw(), kStart + 120 * kSecond);
  EXPECT_TRUE(result.fills()[0].isMaker);
}

// === Where the order stands ===

namespace
{
int32_t lastDistance(const SidedSimulator& sim)
{
  return sim.marketPositions.empty() ? std::numeric_limits<int32_t>::min() + 1
                                     : sim.marketPositions.back().distanceToBestTicks;
}
}  // namespace

TEST(LimitOrderFills, TheDistanceToTheBestPriceIsInTicksOfTheSymbol)
{
  struct Case
  {
    double tick;
    double best;
    int32_t expected;
  };
  const Case cases[] = {
      {0.01, 130.0, 3000},
      {0.01, 99.99, -1},
      {0.5, 130.0, 60},
      {0.5, 80.0, -40},
      {10.0, 190.0, 9},
      // No tick: raw units of the price, as far as the type goes.
      {0.0, 100.0 + 10 * kUnit, 10},
      {0.0, 100.0 - 10 * kUnit, -10},
      {0.0, 110.0, 1'000'000'000},
      {0.0, 130.0, std::numeric_limits<int32_t>::max()},
      {0.0, 60.0, std::numeric_limits<int32_t>::min()},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE("tick " + std::to_string(c.tick) + ", best " + std::to_string(c.best));
    SymbolRegistry symbols;
    SymbolInfo info;
    info.exchange = "test";
    info.symbol = "BTCUSDT";
    info.tickSize = Price::fromDouble(c.tick);
    info.tickSizeKnown = true;
    ASSERT_EQ(symbols.registerSymbol(info), SYM);
    onEitherSide(kEveryModel,
                 [&](SidedSimulator& sim)
                 {
                   sim.exec.setSymbolRegistry(&symbols);
                   sim.rest(sim.order(1, 1.0, 100.0));
                   sim.levels({{c.best, 5.0}}, {{std::max(c.best, 100.0) + 1.0, 5.0}});
                   ASSERT_EQ(sim.marketPositions.size(), 1u);
                   EXPECT_EQ(lastDistance(sim), c.expected);
                 });
  }
}

TEST(LimitOrderFills, WithoutARegistryTheDistanceIsInRawUnitsAndDoesNotWrap)
{
  onEitherSide(kEveryModel,
               [](SidedSimulator& sim)
               {
                 sim.rest(sim.order(1, 1.0, 100.0));
                 sim.levels({{130.0, 5.0}}, {{131.0, 5.0}});
                 EXPECT_EQ(lastDistance(sim), std::numeric_limits<int32_t>::max());
                 EXPECT_EQ(sim.marketPositions.back().marketPosition, MarketPosition::BehindBest);
                 sim.levels({{100.0 - 3 * kUnit, 5.0}}, {{131.0, 5.0}});
                 EXPECT_EQ(lastDistance(sim), -3);
                 EXPECT_EQ(sim.marketPositions.back().marketPosition, MarketPosition::MidSpread);
               });
}

TEST(LimitOrderFills, ALevelNobodyReportedIsNotCalledEmpty)
{
  const auto emptyReports = [](const SidedSimulator& sim)
  {
    return std::count_if(sim.marketPositions.begin(), sim.marketPositions.end(),
                         [](const OrderEvent& ev)
                         { return ev.marketPosition == MarketPosition::LevelEmpty; });
  };
  onEitherSide(kModelsWithAQueue,
               [&](SidedSimulator& sim)
               {
                 sim.rest(sim.order(1, 1.0, 95.0));
                 sim.print(101.0, 1.0);
                 sim.print(95.0, 1.0);
                 sim.step(96.0);
                 EXPECT_EQ(emptyReports(sim), 0);
                 // The levels shown end above the order.
                 sim.levels({{100.0, 5.0}, {99.0, 5.0}}, {{101.0, 5.0}});
                 sim.top({{100.0, 5.0}}, {{101.0, 5.0}});
                 EXPECT_EQ(emptyReports(sim), 0);

                 sim.levels({}, {{101.0, 5.0}});
                 EXPECT_EQ(emptyReports(sim), 1);
                 EXPECT_EQ(sim.marketPositions.back().marketPosition, MarketPosition::LevelEmpty);
                 sim.levels({{95.0, 5.0}}, {{101.0, 5.0}});
                 EXPECT_EQ(sim.marketPositions.back().marketPosition, MarketPosition::Best);
                 sim.levels({{95.0, 0.0}, {94.0, 5.0}}, {{101.0, 5.0}});
                 EXPECT_EQ(sim.take(), kNothing);
               });
}

TEST(LimitOrderFills, WithoutABookThePlaceOfAnOrderIsUnknown)
{
  onEitherSide(kEveryModel,
               [](SidedSimulator& sim)
               {
                 sim.rest(sim.order(1, 1.0, 100.0));
                 sim.print(101.0, 1.0);
                 sim.print(102.0, 1.0);
                 ASSERT_EQ(sim.marketPositions.size(), 1u);
                 EXPECT_EQ(sim.marketPositions[0].marketPosition, MarketPosition::Unknown);
                 EXPECT_EQ(lastDistance(sim), 0);
               });
  // Nor does a book without a price say more.
  onEitherSide(kNoModel,
               [](SidedSimulator& sim)
               {
                 sim.rest(sim.order(1, 1.0, 100.0));
                 sim.levels({}, {});
                 ASSERT_EQ(sim.marketPositions.size(), 1u);
                 EXPECT_EQ(sim.marketPositions[0].marketPosition, MarketPosition::Unknown);
               });
}

TEST(LimitOrderFills, AnOrderTheOtherSideReachedIsCrossedBeforeItFills)
{
  onEitherSide(kEveryModel,
               [](SidedSimulator& sim)
               {
                 sim.levels({{99.0, 5.0}}, {{101.0, 5.0}});
                 sim.rest(sim.order(1, 1.0, 100.0));
                 sim.levels({{99.0, 5.0}}, {{100.0, 5.0}});
                 ASSERT_FALSE(sim.marketPositions.empty());
                 EXPECT_EQ(sim.marketPositions.back().marketPosition, MarketPosition::Crossed);
                 EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@100 maker"}));
               });
}

TEST(LimitOrderFills, ThereIsNoDistanceToASideThatIsEmpty)
{
  onEitherSide(kEveryModel,
               [](SidedSimulator& sim)
               {
                 sim.rest(sim.order(1, 1.0, 100.0));
                 sim.levels({}, {{101.0, 5.0}});
                 ASSERT_EQ(sim.marketPositions.size(), 1u);
                 EXPECT_EQ(lastDistance(sim), 0);
               });
}

TEST(LimitOrderFills, ALevelBelowABookATakerEmptiedIsNotCalledEmpty)
{
  onEitherSide(kModelsWithAQueue,
               [](SidedSimulator& sim)
               {
                 sim.levels({{100.0, 5.0}, {99.0, 5.0}}, {{101.0, 5.0}});
                 sim.rest(sim.order(1, 1.0, 95.0));
                 const Side other = sim.side == Side::BUY ? Side::SELL : Side::BUY;
                 sim.exec.submitOrder(market(2, other, 10.0));
                 sim.print(101.0, 1.0);
                 ASSERT_FALSE(sim.marketPositions.empty());
                 EXPECT_EQ(sim.marketPositions.back().marketPosition, MarketPosition::MidSpread);
               });
}

// The order rests in symbol 2, and the event that reports it is one of symbol 1.
TEST(LimitOrderFills, ANewPlaceIsReportedWithTheNextEventOfAnySymbol)
{
  onEitherSide(
      kEveryModel,
      [](SidedSimulator& sim)
      {
        sim.levels({{99.0, 5.0}}, {{101.0, 5.0}});
        sim.rest(sim.order(1, 1.0, 100.0));
        sim.book(50.0, 51.0);
        ASSERT_EQ(sim.marketPositions.size(), 1u);
        EXPECT_EQ(sim.marketPositions[0].marketPosition, MarketPosition::MidSpread);

        // It takes every offer there is.
        sim.exec.submitOrder(sim.order(2, 5.0, 101.0));
        sim.book(50.0, 51.0);
        ASSERT_EQ(sim.marketPositions.size(), 2u);
        EXPECT_EQ(sim.marketPositions[1].marketPosition, MarketPosition::Unknown);
      },
      /*symbol=*/2);
}

TEST(LimitOrderFills, AWaitingMarketOrderHasNoPlace)
{
  onEitherSide(kEveryModel,
               [](SidedSimulator& sim)
               {
                 sim.levels({{99.0, 5.0}}, {});
                 sim.rest(market(1, sim.side, 1.0));
                 sim.levels({{98.0, 5.0}}, {});
                 EXPECT_EQ(sim.marketPositions.size(), 0u);
                 sim.print(101.0, 1.0);
                 EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@101 taker"}));
               });
}

TEST(LimitOrderFills, AnOrderCancelledByTheUpdateBeforeItsOwnIsNotReported)
{
  for (const OrderEventStatus status :
       {OrderEventStatus::QUEUE_POSITION_UPDATED, OrderEventStatus::MARKET_POSITION_CHANGED})
  {
    SCOPED_TRACE(status == OrderEventStatus::QUEUE_POSITION_UPDATED ? "queue" : "market");
    onEitherSide(kModelsWithAQueue,
                 [&](SidedSimulator& sim)
                 {
                   sim.levels({{100.0, 10.0}}, {{101.0, 5.0}});
                   sim.rest(sim.order(1, 1.0, 100.0));
                   sim.rest(sim.order(2, 1.0, 100.0));
                   std::vector<OrderId> reported;
                   sim.exec.setOrderEventCallback(
                       [&](const OrderEvent& ev)
                       {
                         if (ev.status == status)
                         {
                           reported.push_back(ev.order.id);
                           sim.exec.cancelOrder(2);
                         }
                       });
                   sim.levels({{100.0, 5.0}}, {{101.0, 5.0}});
                   EXPECT_EQ(reported, (std::vector<OrderId>{1}));
                 });
  }
}

// === Immediate or cancel ===

TEST(LimitOrderFills, AnImmediateOrderTradesWhatTheBookShowsAndNoMore)
{
  struct Case
  {
    const char* name;
    Simulator::Levels theirs;
    double limit;
    Trail expected;
    double filled;
  };
  const Case cases[] = {
      {"one level", {{101.0, 1.0}}, 101.0, {"PARTIALLY_FILLED 1 1@101 taker", "CANCELED 1"}, 1.0},
      {"two levels", {{101.0, 1.0}, {102.0, 2.0}}, 102.0, {"PARTIALLY_FILLED 1 3@101.667 taker", "CANCELED 1"}, 3.0},
      {"stops at the limit", {{101.0, 1.0}, {102.0, 2.0}}, 101.0, {"PARTIALLY_FILLED 1 1@101 taker", "CANCELED 1"}, 1.0},
      {"stops between levels", {{101.0, 1.0}, {102.0, 2.0}}, 101.5, {"PARTIALLY_FILLED 1 1@101 taker", "CANCELED 1"}, 1.0},
      {"beyond the book", {{101.0, 1.0}, {102.0, 2.0}}, 200.0, {"PARTIALLY_FILLED 1 3@101.667 taker", "CANCELED 1"}, 3.0},
      {"exactly the size", {{101.0, 4.0}, {102.0, 6.0}}, 102.0, {"FILLED 1 10@101.6 taker"}, 10.0},
      {"one unit short", {{101.0, 10.0 - kUnit}}, 101.0, {"PARTIALLY_FILLED 1 10@101 taker", "CANCELED 1"}, 10.0 - kUnit},
      {"enough", {{101.0, 50.0}}, 101.0, {"FILLED 1 10@101 taker"}, 10.0},
      {"no cross", {{101.0, 50.0}}, 100.0, {"CANCELED 1"}, 0.0},
      {"a level of nothing", {{101.0, 0.0}, {102.0, 2.0}}, 101.0, {"CANCELED 1"}, 0.0},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.name);
    onEitherSide(kEveryModel,
                 [&](SidedSimulator& sim)
                 {
                   sim.levels({{99.0, 5.0}}, c.theirs);
                   sim.exec.submitOrder(sim.order(1, 10.0, c.limit, TimeInForce::IOC));
                   ASSERT_FALSE(sim.events.empty());
                   EXPECT_EQ(sim.events.back().order.filledQuantity, Quantity::fromDouble(c.filled));
                   EXPECT_EQ(without(sim.take(), {"SUBMITTED", "ACCEPTED"}), c.expected);
                   EXPECT_EQ(sim.filledRaw(1), Quantity::fromDouble(c.filled).raw());
                   EXPECT_FALSE(sim.listed(1));
                 });
  }
}

TEST(LimitOrderFills, AnImmediateOrderPaysTheAverageOfWhatItTook)
{
  onEitherSide(kEveryModel,
               [](SidedSimulator& sim)
               {
                 const Simulator::Levels theirs{{101.0, 1.0}, {102.0, 2.0}};
                 sim.levels({{99.0, 5.0}}, theirs);
                 sim.exec.submitOrder(sim.order(1, 3.0, 102.0));
                 sim.levels({{99.0, 5.0}}, theirs);
                 sim.exec.submitOrder(sim.order(2, 10.0, 102.0, TimeInForce::IOC));
                 ASSERT_EQ(sim.exec.fills().size(), 2u);
                 EXPECT_EQ(sim.exec.fills()[1].price, sim.exec.fills()[0].price);
                 EXPECT_NEAR(sim.exec.fills()[1].price.toDouble(), sim.price(305.0 / 3.0).toDouble(), 2 * kUnit);
               });
}

TEST(LimitOrderFills, AnImmediateOrderGetsWhatTheOnesBeforeItLeft)
{
  onEitherSide(kEveryModel,
               [](SidedSimulator& sim)
               {
                 const auto send = [&](OrderId id, double qty, double limit)
                 {
                   sim.exec.submitOrder(sim.order(id, qty, limit, TimeInForce::IOC));
                   return without(sim.take(), {"SUBMITTED", "ACCEPTED"});
                 };
                 sim.levels({{99.0, 5.0}}, {{101.0, 1.0}, {102.0, 2.0}, {103.0, 3.0}});
                 EXPECT_EQ(send(1, 0.5, 101.0), (Trail{"FILLED 1 0.5@101 taker"}));
                 EXPECT_EQ(send(2, 2.0, 101.0), (Trail{"PARTIALLY_FILLED 2 0.5@101 taker", "CANCELED 2"}));
                 EXPECT_EQ(send(3, 2.0, 101.0), (Trail{"CANCELED 3"}));
                 EXPECT_EQ(send(4, 4.0, 102.0), (Trail{"PARTIALLY_FILLED 4 2@102 taker", "CANCELED 4"}));
                 EXPECT_EQ(send(5, 4.0, 200.0), (Trail{"PARTIALLY_FILLED 5 3@103 taker", "CANCELED 5"}));
                 EXPECT_EQ(send(6, 4.0, 200.0), (Trail{"CANCELED 6"}));

                 sim.top({{99.0, 5.0}}, {{101.0, 2.0}});
                 EXPECT_EQ(send(7, 4.0, 200.0), (Trail{"PARTIALLY_FILLED 7 2@101 taker", "CANCELED 7"}));
               });
}

TEST(LimitOrderFills, AnImmediateOrderMeetsTheBookOfItsArrival)
{
  onEitherSide(kEveryModel,
               [](SidedSimulator& sim)
               {
                 sim.exec.setSubmitAckLatency(100, 0);
                 sim.levels({{99.0, 5.0}}, {{101.0, 10.0}});
                 sim.exec.submitOrder(sim.order(1, 10.0, 101.0, TimeInForce::IOC));
                 sim.at(50).levels({{99.0, 5.0}}, {{101.0, 2.0}});
                 sim.at(150).levels({{99.0, 5.0}}, {{101.0, 2.0}});
                 EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "ACCEPTED 1",
                                              "PARTIALLY_FILLED 1 2@101 taker", "CANCELED 1"}));
               });
}

TEST(LimitOrderFills, AnImmediateOrderCancelledByItsOwnFillEndsOnce)
{
  onEitherSide(kEveryModel,
               [](SidedSimulator& sim)
               {
                 sim.levels({{99.0, 5.0}}, {{101.0, 1.0}});
                 onFirstFillOf(sim, 1, [&]
                               { sim.exec.cancelOrder(1); });
                 sim.exec.submitOrder(sim.order(1, 10.0, 101.0, TimeInForce::IOC));
                 EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "ACCEPTED 1",
                                              "PARTIALLY_FILLED 1 1@101 taker", "CANCELED 1"}));
               });
}

TEST(LimitOrderFills, WithoutABookAnImmediateOrderFillsInFull)
{
  onEitherSide(kEveryModel,
               [](SidedSimulator& sim)
               {
                 const auto send = [&](OrderId id, double limit)
                 {
                   sim.exec.submitOrder(sim.order(id, 10.0, limit, TimeInForce::IOC));
                   return without(sim.take(), {"SUBMITTED", "ACCEPTED"});
                 };
                 sim.print(101.0, 0.1);
                 EXPECT_EQ(send(1, 101.0), (Trail{"FILLED 1 10@101 taker"}));
                 EXPECT_EQ(send(2, 102.0), (Trail{"FILLED 2 10@101 taker"}));
                 EXPECT_EQ(send(3, 100.0), (Trail{"CANCELED 3"}));

                 // A bar takes the levels of the book before it away.
                 sim.levels({{99.0, 5.0}}, {{101.0, 1.0}});
                 sim.step(101.0);
                 EXPECT_EQ(send(4, 101.0), (Trail{"FILLED 4 10@101 taker"}));
                 EXPECT_EQ(send(5, 100.0), (Trail{"CANCELED 5"}));
               });
}

TEST(LimitOrderFills, ALimitOrderTakesWhatIsShownAndAMarketOrderFillsInFull)
{
  onEitherSide(kEveryModel,
               [](SidedSimulator& sim)
               {
                 const Simulator::Levels theirs{{101.0, 1.0}, {102.0, 2.0}};
                 sim.levels({{99.0, 5.0}}, theirs);
                 sim.exec.submitOrder(sim.order(1, 10.0, 101.0));
                 sim.levels({{99.0, 5.0}}, theirs);
                 sim.exec.submitOrder(sim.order(2, 10.0, 102.0));
                 sim.levels({{99.0, 5.0}}, theirs);
                 sim.exec.submitOrder(market(3, sim.side, 10.0));
                 EXPECT_EQ(without(sim.take(), {"SUBMITTED", "ACCEPTED"}),
                           (Trail{"PARTIALLY_FILLED 1 1@101 taker", "PARTIALLY_FILLED 2 3@101.667 taker", "FILLED 3 10@102 taker"}));
               });
}

TEST(LimitOrderFills, AQuoteWithoutASizeFillsAnImmediateOrderInFull)
{
  onEitherSide(kEveryModel,
               [](SidedSimulator& sim)
               {
                 sim.levels({{99.0, 5.0}}, {{101.0, 0.0}});
                 sim.exec.submitOrder(sim.order(1, 10.0, 101.0, TimeInForce::IOC));
                 sim.top({{99.0, 5.0}}, {{101.0, 0.0}});
                 sim.exec.submitOrder(sim.order(2, 10.0, 101.0, TimeInForce::IOC));
                 EXPECT_EQ(without(sim.take(), {"SUBMITTED", "ACCEPTED"}),
                           (Trail{"FILLED 1 10@101 taker", "FILLED 2 10@101 taker"}));
               });
}

TEST(LimitOrderFills, TheSameTopOfTheBookTwiceIsOneLevel)
{
  onEitherSide(kEveryModel,
               [](SidedSimulator& sim)
               {
                 sim.top({{99.0, 5.0}}, {{101.0, 5.0}});
                 sim.top({{99.0, 5.0}}, {{101.0, 5.0}});
                 sim.exec.submitOrder(sim.order(1, 10.0, 101.0, TimeInForce::IOC));
                 EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "ACCEPTED 1",
                                              "PARTIALLY_FILLED 1 5@101 taker", "CANCELED 1"}));
               });
}

TEST(LimitOrderFills, AnImmediateIcebergHidesNothingDuringItsFill)
{
  onEitherSide(kEveryModel,
               [](SidedSimulator& sim)
               {
                 sim.levels({{99.0, 5.0}}, {{101.0, 3.0}});
                 Order order = sim.sliced(1, 10.0, 2.0, 101.0);
                 order.timeInForce = TimeInForce::IOC;
                 int64_t hidden = -1;
                 onFirstFillOf(sim, 1, [&]
                               { hidden = sim.exec.icebergHiddenRemainingRaw(1); });
                 sim.exec.submitOrder(order);
                 EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "ACCEPTED 1",
                                              "PARTIALLY_FILLED 1 3@101 taker", "CANCELED 1"}));
                 EXPECT_EQ(hidden, 0);
               });
}

TEST(LimitOrderFills, AReplacementOfAnImmediateOrderFromItsFillComesTooLate)
{
  onEitherSide(kEveryModel,
               [](SidedSimulator& sim)
               {
                 sim.levels({{99.0, 5.0}}, {{101.0, 1.0}});
                 onFirstFillOf(sim, 1, [&]
                               { sim.exec.replaceOrder(1, sim.order(1, 5.0, 100.0)); });
                 sim.exec.submitOrder(sim.order(1, 10.0, 101.0, TimeInForce::IOC));
                 EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "ACCEPTED 1",
                                              "PARTIALLY_FILLED 1 1@101 taker", "CANCELED 1",
                                              "REPLACE_REJECTED 1 unknown_order"}));
                 EXPECT_FALSE(sim.listed(1));
               });
}

TEST(LimitOrderFills, TheIdOfAnImmediateLegIsFreeOnceItsPairEndedIt)
{
  onEitherSide(kEveryModel,
               [](SidedSimulator& sim)
               {
                 sim.levels({{99.0, 5.0}}, {{101.0, 1.0}});
                 OCOParams pair;
                 pair.order1 = sim.order(1, 1.0, 95.0);
                 pair.order2 = sim.order(2, 10.0, 101.0, TimeInForce::IOC);
                 onFirstFillOf(sim, 2, [&]
                               { sim.print(94.0, 1.0); });
                 sim.exec.submitOCO(pair);
                 EXPECT_EQ(sim.trailOf(2).back(), "CANCELED 2");
                 EXPECT_FALSE(sim.listed(1));
                 EXPECT_FALSE(sim.listed(2));
                 sim.take();
                 sim.rest(sim.order(2, 1.0, 90.0));
                 EXPECT_TRUE(sim.listed(2));
               });
}

TEST(LimitOrderFills, AFillOrKillOrderDoesNotCountTheSizeOfABookBeforeABar)
{
  onEitherSide(kEveryModel,
               [](SidedSimulator& sim)
               {
                 sim.levels({{99.0, 5.0}}, {{101.0, 50.0}});
                 sim.step(101.0);
                 sim.exec.submitOrder(sim.order(1, 10.0, 101.0, TimeInForce::FOK));
                 EXPECT_EQ(without(sim.take(), {"SUBMITTED", "ACCEPTED"}),
                           (Trail{"REJECTED 1 fok_not_fillable"}));
               });
}

TEST(LimitOrderFills, TheLastTradeHasNoSizeToMeasureAnImpactAgainst)
{
  onEitherSide(kEveryModel,
               [](SidedSimulator& sim)
               {
                 SlippageProfile impact;
                 impact.model = SlippageModel::VOLUME_IMPACT;
                 impact.impactCoeff = 0.01;
                 sim.exec.setDefaultSlippage(impact);
                 sim.levels({{99.0, 5.0}}, {{101.0, 5.0}});
                 sim.print(101.0, 1.0);
                 sim.levels({{99.0, 5.0}}, {});
                 sim.exec.submitOrder(market(1, sim.side, 5.0));
                 EXPECT_EQ(without(sim.take(), {"SUBMITTED", "ACCEPTED"}),
                           (Trail{"FILLED 1 5@101 taker"}));
               });
}

// A stop-limit and a take-profit-limit reach the book when they trigger.
TEST(LimitOrderFills, ATriggeredOrderFollowsItsTimeInForce)
{
  struct Case
  {
    const char* name;
    TimeInForce tif;
    double qty;
    double limit;
    Simulator::Levels theirs;
    Trail expected;
    double left;
  };
  const Simulator::Levels offers{{105.0, 1.0}, {106.0, 2.0}, {107.0, 9.0}};
  const Case cases[] = {
      {"rests", TimeInForce::GTC, 10.0, 106.0, {{107.0, 9.0}}, {}, 10.0},
      {"fills in part", TimeInForce::GTC, 10.0, 106.0, offers, {"PARTIALLY_FILLED 1 3@105.667 taker"}, 7.0},
      {"fills", TimeInForce::GTC, 3.0, 106.0, offers, {"FILLED 1 3@105.667 taker"}, 0.0},
      {"past its limit rests", TimeInForce::GTC, 10.0, 104.5, {{104.0, 9.0}}, {}, 10.0},

      {"ioc in part", TimeInForce::IOC, 10.0, 106.0, offers, {"PARTIALLY_FILLED 1 3@105.667 taker", "CANCELED 1"}, 0.0},
      {"ioc in full", TimeInForce::IOC, 3.0, 106.0, offers, {"FILLED 1 3@105.667 taker"}, 0.0},
      {"ioc no better than the trigger", TimeInForce::IOC, 10.0, 106.0, {{104.0, 1.0}}, {"PARTIALLY_FILLED 1 1@105 taker", "CANCELED 1"}, 0.0},
      {"ioc without a cross", TimeInForce::IOC, 10.0, 106.0, {{107.0, 9.0}}, {"CANCELED 1"}, 0.0},
      {"ioc past its limit", TimeInForce::IOC, 10.0, 104.5, {{104.0, 9.0}}, {"CANCELED 1"}, 0.0},

      {"fok in full", TimeInForce::FOK, 1.0, 106.0, offers, {"FILLED 1 1@105 taker"}, 0.0},
      {"fok too large", TimeInForce::FOK, 10.0, 106.0, offers, {"REJECTED 1 fok_not_fillable"}, 0.0},
      {"fok past its limit", TimeInForce::FOK, 1.0, 104.5, {{104.0, 9.0}}, {"REJECTED 1 fok_not_fillable"}, 0.0},

      {"post only rests", TimeInForce::POST_ONLY, 1.0, 106.0, {{107.0, 9.0}}, {}, 1.0},
      {"post only crosses", TimeInForce::POST_ONLY, 1.0, 106.0, offers, {"REJECTED 1 late_post_only_crossed"}, 0.0},
      {"post only past its limit", TimeInForce::POST_ONLY, 1.0, 104.5, {{104.0, 9.0}}, {}, 1.0},
  };
  for (const Case& c : cases)
  {
    for (const OrderType type : {OrderType::STOP_LIMIT, OrderType::TAKE_PROFIT_LIMIT})
    {
      SCOPED_TRACE(std::string(c.name) + (type == OrderType::STOP_LIMIT ? ", stop" : ", take profit"));
      onEitherSide(kEveryModel,
                   [&](SidedSimulator& sim)
                   {
                     sim.levels({{103.0, 5.0}}, c.theirs);
                     Order order = sim.order(1, c.qty, c.limit, c.tif);
                     order.type = type;
                     order.triggerPrice = sim.price(105.0);
                     sim.exec.submitOrder(order);
                     EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "ACCEPTED 1", "PENDING_TRIGGER 1"}));
                     sim.print(105.0, 1.0);
                     EXPECT_EQ(sim.take(), concat({{"TRIGGERED 1"}, c.expected}));
                     EXPECT_EQ(sim.left(1), c.left);
                     EXPECT_EQ(sim.listed(1), c.left > 0.0);
                   });
    }
  }
}
