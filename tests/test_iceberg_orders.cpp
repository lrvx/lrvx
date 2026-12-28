/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/backtest/simulated_clock.h"
#include "lrvx/backtest/simulated_executor.h"
#include "lrvx/engine/symbol_registry.h"

#include "support/simulator_harness.h"

#include <gtest/gtest.h>

#include <algorithm>

using namespace lrvx;

namespace
{
constexpr SymbolId BTC = 1;

Order makeIceberg(uint64_t id, Side side, double price, double total, double visible)
{
  Order o;
  o.id = id;
  o.symbol = BTC;
  o.side = side;
  o.type = OrderType::ICEBERG;
  o.price = Price::fromDouble(price);
  o.quantity = Quantity::fromDouble(total);
  o.visibleQuantity = Quantity::fromDouble(visible);
  return o;
}

struct Capture
{
  std::vector<OrderEvent> events;
};

void wire(SimulatedExecutor& ex, Capture& cap)
{
  ex.setOrderEventCallback([&](const OrderEvent& ev)
                           { cap.events.push_back(ev); });
}

void pushBook(SimulatedExecutor& ex, double bid, double bidQty, double ask,
              double askQty)
{
  std::pmr::monotonic_buffer_resource pool(512);
  std::pmr::vector<BookLevel> bids(&pool);
  std::pmr::vector<BookLevel> asks(&pool);
  bids.emplace_back(Price::fromDouble(bid), Quantity::fromDouble(bidQty));
  asks.emplace_back(Price::fromDouble(ask), Quantity::fromDouble(askQty));
  ex.onBookUpdate(BTC, bids, asks);
}

double filledTotal(const SimulatedExecutor& ex)
{
  double total = 0.0;
  for (const auto& f : ex.fills())
  {
    total += f.quantity.toDouble();
  }
  return total;
}
}  // namespace

TEST(IcebergOrders, VisibleSliceFillsThenRefreshesAtomically)
{
  SimulatedClock clock;
  SimulatedExecutor ex(clock);
  ex.setQueueModel(QueueModel::FULL, 4);
  Capture cap;
  wire(ex, cap);
  pushBook(ex, 99.0, 1.0, 101.0, 1.0);

  // 10 total, 2 visible per slice.
  ex.submitOrder(makeIceberg(1, Side::BUY, 100.0, 10.0, 2.0));

  // Order in book shows only the visible 2.0.
  EXPECT_EQ(ex.icebergHiddenRemainingRaw(1), Quantity::fromDouble(8.0).raw());

  // Trade through 2.0 — visible tranche fills, refresh kicks in instantly.
  ex.onTrade(BTC, Price::fromDouble(100.0), Quantity::fromDouble(2.0), false);

  EXPECT_EQ(ex.icebergHiddenRemainingRaw(1), Quantity::fromDouble(6.0).raw());
}

TEST(IcebergOrders, FullOrderFillsViaSuccessiveRefreshes)
{
  SimulatedClock clock;
  SimulatedExecutor ex(clock);
  ex.setQueueModel(QueueModel::FULL, 4);
  Capture cap;
  wire(ex, cap);
  pushBook(ex, 99.0, 1.0, 101.0, 1.0);

  ex.submitOrder(makeIceberg(1, Side::BUY, 100.0, 6.0, 2.0));

  // Three trades of 2.0 each consume the full 6.0.
  for (int i = 0; i < 3; ++i)
  {
    ex.onTrade(BTC, Price::fromDouble(100.0), Quantity::fromDouble(2.0), false);
  }
  EXPECT_EQ(ex.icebergHiddenRemainingRaw(1), 0);

  int fills = 0;
  for (const auto& ev : cap.events)
  {
    if (ev.status == OrderEventStatus::FILLED ||
        ev.status == OrderEventStatus::PARTIALLY_FILLED)
    {
      ++fills;
    }
  }
  EXPECT_GE(fills, 3);
}

TEST(IcebergOrders, CancelClearsHiddenRemainder)
{
  SimulatedClock clock;
  SimulatedExecutor ex(clock);
  ex.setQueueModel(QueueModel::FULL, 4);

  ex.submitOrder(makeIceberg(1, Side::BUY, 100.0, 10.0, 2.0));
  EXPECT_EQ(ex.icebergHiddenRemainingRaw(1), Quantity::fromDouble(8.0).raw());

  ex.cancelOrder(1);
  EXPECT_EQ(ex.icebergHiddenRemainingRaw(1), 0);
}

TEST(IcebergOrders, NonIcebergUnaffected)
{
  SimulatedClock clock;
  SimulatedExecutor ex(clock);
  ex.setQueueModel(QueueModel::FULL, 4);

  Order o;
  o.id = 2;
  o.symbol = BTC;
  o.side = Side::BUY;
  o.type = OrderType::LIMIT;
  o.price = Price::fromDouble(100.0);
  o.quantity = Quantity::fromDouble(5.0);
  ex.submitOrder(o);

  EXPECT_EQ(ex.icebergHiddenRemainingRaw(2), 0);
}

TEST(IcebergOrders, RefreshLatencyDelaysExposure)
{
  SimulatedClock clock;
  SimulatedExecutor ex(clock);
  ex.setQueueModel(QueueModel::FULL, 4);
  ex.setIcebergRefreshLatency(1000);  // 1µs
  pushBook(ex, 99.0, 1.0, 101.0, 1.0);

  ex.submitOrder(makeIceberg(1, Side::BUY, 100.0, 4.0, 2.0));
  EXPECT_EQ(ex.icebergHiddenRemainingRaw(1), Quantity::fromDouble(2.0).raw());

  // Fill the visible tranche at t=0; the refresh isn't due until t=1000.
  clock.advanceTo(UnixNanos::fromRaw(0));
  ex.onTrade(BTC, Price::fromDouble(100.0), Quantity::fromDouble(2.0), false);
  // Hidden not yet exposed because the refresh deadline hasn't passed.
  EXPECT_EQ(ex.icebergHiddenRemainingRaw(1), Quantity::fromDouble(2.0).raw());

  // Advance past the latency window and feed another tick.
  clock.advanceTo(UnixNanos::fromRaw(2000));
  ex.onTrade(BTC, Price::fromDouble(100.0), Quantity::fromDouble(1.0), false);
  EXPECT_EQ(ex.icebergHiddenRemainingRaw(1), 0);
}

// === Size jitter + priority modes ===

TEST(IcebergOrders, SizeRandomisationZeroIsDeterministic)
{
  // Default 0% jitter must match the deterministic iceberg-slicing baseline.
  SimulatedClock clock;
  SimulatedExecutor ex(clock);
  ex.setQueueModel(QueueModel::FULL, 4);
  EXPECT_DOUBLE_EQ(ex.icebergSizeRandomisationPct(), 0.0);
  pushBook(ex, 99.0, 1.0, 101.0, 1.0);

  ex.submitOrder(makeIceberg(1, Side::BUY, 100.0, 4.0, 1.0));
  EXPECT_EQ(ex.icebergHiddenRemainingRaw(1), Quantity::fromDouble(3.0).raw());
  // Drain the visible tranches one at a time; each refresh exposes
  // exactly 1.0.
  for (int i = 0; i < 3; ++i)
  {
    ex.onTrade(BTC, Price::fromDouble(100.0), Quantity::fromDouble(1.0), false);
  }
  EXPECT_EQ(ex.icebergHiddenRemainingRaw(1), 0);
}

TEST(IcebergOrders, SizeRandomisationKeepsSlicesWithinBound)
{
  // ±10% jitter on a visible size of 10 lots → every drawn slice
  // lies in [9.0, 11.0] (rounded down via raw int).
  SimulatedClock clock;
  SimulatedExecutor ex(clock);
  ex.setQueueModel(QueueModel::FULL, 4);
  ex.setIcebergSizeRandomisationPct(0.10);
  ex.setIcebergJitterSeed(42);
  pushBook(ex, 99.0, 1.0, 101.0, 1.0);

  // Total 200 visible-10 → ~20 refreshes worth of jitter draws.
  ex.submitOrder(makeIceberg(1, Side::BUY, 100.0, 200.0, 10.0));

  std::vector<int64_t> slices;
  int64_t prevHidden = ex.icebergHiddenRemainingRaw(1);
  for (int i = 0; i < 100 && ex.icebergHiddenRemainingRaw(1) > 0; ++i)
  {
    ex.onTrade(BTC, Price::fromDouble(100.0), Quantity::fromDouble(10.0), false);
    const int64_t hiddenNow = ex.icebergHiddenRemainingRaw(1);
    if (hiddenNow != prevHidden)
    {
      slices.push_back(prevHidden - hiddenNow);
      prevHidden = hiddenNow;
    }
  }
  ASSERT_FALSE(slices.empty());
  const int64_t lo = Quantity::fromDouble(8.5).raw();
  const int64_t hi = Quantity::fromDouble(11.5).raw();
  for (int64_t s : slices)
  {
    EXPECT_GE(s, lo) << "slice " << s << " below ±10% lower bound";
    EXPECT_LE(s, hi) << "slice " << s << " above ±10% upper bound";
  }
}

TEST(IcebergOrders, PriorityModeDefaultIsBack)
{
  SimulatedClock clock;
  SimulatedExecutor ex(clock);
  EXPECT_EQ(ex.icebergPriorityMode(),
            SimulatedExecutor::IcebergPriorityMode::Back);
}

TEST(IcebergOrders, PriorityModeByNameAcceptsBackAndRetain)
{
  SimulatedClock clock;
  SimulatedExecutor ex(clock);
  ex.setIcebergPriorityModeByName("retain");
  EXPECT_EQ(ex.icebergPriorityMode(),
            SimulatedExecutor::IcebergPriorityMode::Retain);
  ex.setIcebergPriorityModeByName("back");
  EXPECT_EQ(ex.icebergPriorityMode(),
            SimulatedExecutor::IcebergPriorityMode::Back);
  // Unknown name is a no-op.
  ex.setIcebergPriorityModeByName("garbage");
  EXPECT_EQ(ex.icebergPriorityMode(),
            SimulatedExecutor::IcebergPriorityMode::Back);
}

// Back is the default and the crypto-venue behaviour: a refreshed tranche
// queues behind everything already resting at the level, so it waits its turn.
TEST(IcebergOrders, BackModeSendsTheRefreshedTrancheBehindTheLevel)
{
  SimulatedClock clock;
  SimulatedExecutor ex(clock);
  ex.setQueueModel(QueueModel::TOB, 1);
  ex.setIcebergPriorityMode(SimulatedExecutor::IcebergPriorityMode::Back);
  Capture cap;
  wire(ex, cap);

  // We arrive first, with nothing ahead of us.
  pushBook(ex, 100.0, 0.0, 101.0, 5.0);
  ex.submitOrder(makeIceberg(1, Side::BUY, 100.0, 10.0, 2.0));

  // 40 lots join the level behind us.
  pushBook(ex, 100.0, 40.0, 101.0, 5.0);

  // Our visible tranche fills; 38 lots are still resting at the level.
  ex.onTrade(BTC, Price::fromDouble(100.0), Quantity::fromDouble(2.0), false);
  ASSERT_DOUBLE_EQ(filledTotal(ex), 2.0);

  // The refreshed tranche is behind those 38 lots, so small prints do not
  // reach it.
  for (int i = 0; i < 10; ++i)
  {
    ex.onTrade(BTC, Price::fromDouble(100.0), Quantity::fromDouble(1.0), false);
  }
  EXPECT_DOUBLE_EQ(filledTotal(ex), 2.0);

  // Once the queue ahead is gone, it trades.
  ex.onTrade(BTC, Price::fromDouble(100.0), Quantity::fromDouble(30.0), false);
  EXPECT_GT(filledTotal(ex), 2.0);
}

// Retain is the CME-style behaviour: the refreshed tranche keeps the queue
// position the consumed one had, so it trades on the next print.
TEST(IcebergOrders, RetainModeKeepsTheTranchesQueuePosition)
{
  SimulatedClock clock;
  SimulatedExecutor ex(clock);
  ex.setQueueModel(QueueModel::TOB, 1);
  ex.setIcebergPriorityMode(SimulatedExecutor::IcebergPriorityMode::Retain);
  Capture cap;
  wire(ex, cap);

  pushBook(ex, 100.0, 0.0, 101.0, 5.0);
  ex.submitOrder(makeIceberg(1, Side::BUY, 100.0, 10.0, 2.0));
  pushBook(ex, 100.0, 40.0, 101.0, 5.0);

  ex.onTrade(BTC, Price::fromDouble(100.0), Quantity::fromDouble(2.0), false);
  ASSERT_DOUBLE_EQ(filledTotal(ex), 2.0);

  ex.onTrade(BTC, Price::fromDouble(100.0), Quantity::fromDouble(1.0), false);
  EXPECT_DOUBLE_EQ(filledTotal(ex), 3.0);
}

// Whatever the priority mode, the hidden remainder has to keep reaching the
// book. An iceberg that stops refreshing silently stops trading.
TEST(IcebergOrders, RetainModeFillsTheWholeOrderOverSuccessivePrints)
{
  SimulatedClock clock;
  SimulatedExecutor ex(clock);
  ex.setQueueModel(QueueModel::TOB, 1);
  ex.setIcebergPriorityMode(SimulatedExecutor::IcebergPriorityMode::Retain);
  Capture cap;
  wire(ex, cap);

  pushBook(ex, 100.0, 0.0, 101.0, 5.0);
  ex.submitOrder(makeIceberg(1, Side::BUY, 100.0, 10.0, 2.0));

  for (int i = 0; i < 250; ++i)
  {
    ex.onTrade(BTC, Price::fromDouble(100.0), Quantity::fromDouble(2.0), false);
  }

  EXPECT_DOUBLE_EQ(filledTotal(ex), 10.0);
  EXPECT_EQ(ex.icebergHiddenRemainingRaw(1), 0);
}

// === The iceberg as one order ===

using namespace lrvx::test_simulator;

namespace
{
constexpr QueueModel kQueueModels[] = {QueueModel::NONE, QueueModel::TOB, QueueModel::FULL};

std::string nameOf(QueueModel model) { return "queue model " + std::to_string(int(model)); }

double hidden(const Simulator& sim, OrderId id)
{
  return Quantity::fromRaw(sim.exec.icebergHiddenRemainingRaw(id)).toDouble();
}

// Fills a buy at 100, a slice or more at a time, for as long as it takes.
void sellInto100(Simulator& sim, QueueModel model, double qty)
{
  for (int i = 0; i < 20; ++i)
  {
    if (model == QueueModel::NONE)
    {
      sim.book(98.0, 99.0);
      sim.book(99.0, 101.0);
    }
    else
    {
      sim.trade(100.0, qty, Side::SELL);
    }
  }
}

// An iceberg to buy at 100 with nobody ahead of it.
void restAt100(Simulator& sim, QueueModel model, double qty, double visible)
{
  sim.exec.setQueueModel(model, 4);
  sim.book(100.0, 101.0, 0.0);
  sim.exec.submitOrder(iceberg(1, Side::BUY, qty, visible, 100.0));
  sim.take();
}
}  // namespace

TEST(IcebergOrders, ARejectedIcebergLeavesNothingBehind)
{
  SymbolRegistry registry;
  SymbolInfo info;
  info.exchange = "test";
  info.symbol = "X";
  info.tickSize = Price::fromDouble(0.5);
  info.tickSizeKnown = true;
  info.lotSize = Quantity::fromDouble(1.0);
  ASSERT_EQ(registry.registerSymbol(info), SYM);

  struct Case
  {
    const char* name;
    std::function<void(Simulator&)> prepare;
    Order order;
    std::string event;
  };
  Order reduceOnly = iceberg(1, Side::BUY, 10.0, 2.0, 100.0);
  reduceOnly.flags.reduceOnly = 1;
  Order postOnly = iceberg(1, Side::BUY, 10.0, 2.0, 101.0);
  postOnly.timeInForce = TimeInForce::POST_ONLY;
  const auto nothing = [](Simulator&) {};
  const std::vector<Case> cases{
      {"tick", nothing, iceberg(1, Side::BUY, 10.0, 2.0, 99.7), "REJECTED 1 price_off_tick"},
      {"lot", nothing, iceberg(1, Side::BUY, 10.5, 2.0, 100.0), "REJECTED 1 quantity_off_lot"},
      {"reduce only", nothing, reduceOnly, "REJECTED 1 reduce_only"},
      {"post-only", nothing, postOnly, "REJECTED 1 "},
      {"post-only after a submit latency", [](Simulator& s)
       { s.exec.setSubmitAckLatency(50, 0); }, postOnly, "REJECTED 1 late_post_only_crossed"},
      {"self-trade prevention", [](Simulator& s)
       {
         s.exec.setSTPMode(STPMode::CancelNewest);
         s.exec.submitOrder(limit(9, Side::SELL, 1.0, 100.0)); }, iceberg(1, Side::BUY, 10.0, 2.0, 100.0), "REJECTED 1 stp_cancel_newest"},
      {"rate limit", [](Simulator& s)
       {
         RateLimitPolicy policy;
         policy.addBucket("orders", 1'000'000, 1);
         s.exec.setRateLimitPolicy(policy);
         s.exec.submitOrder(limit(9, Side::BUY, 1.0, 50.0)); }, iceberg(1, Side::BUY, 10.0, 2.0, 100.0), "REJECTED_RATE_LIMIT 1"},
  };
  for (const auto& c : cases)
  {
    for (const QueueModel model : kQueueModels)
    {
      SCOPED_TRACE(std::string(c.name) + ", " + nameOf(model));
      Simulator sim;
      sim.exec.setQueueModel(model, 4);
      sim.exec.setSymbolRegistry(&registry);
      sim.book(99.0, 101.0);
      c.prepare(sim);
      sim.take();

      sim.exec.submitOrder(c.order);
      sim.at(50).book(99.0, 101.0);
      EXPECT_EQ(without(sim.take(), {"SUBMITTED", "ACCEPTED"}), Trail{c.event});
      EXPECT_FALSE(sim.listed(1));
      EXPECT_DOUBLE_EQ(hidden(sim, 1), 0.0);
      sellInto100(sim, model, 50.0);
      EXPECT_EQ(sim.trailOf(1), Trail{});

      sim.exec.clearRateLimitPolicy();
      sim.exec.setSubmitAckLatency(0, 0);
      sim.exec.cancelOrder(9);
      sim.book(99.0, 101.0);
      sim.take();
      sim.exec.submitOrder(limit(1, Side::BUY, 5.0, 100.0));
      EXPECT_DOUBLE_EQ(hidden(sim, 1), 0.0);
      sellInto100(sim, model, 50.0);
      EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "ACCEPTED 1", "FILLED 1 5@100 maker"}));
    }
  }
}

TEST(IcebergOrders, SelfTradePreventionCountsTheHiddenPart)
{
  struct Case
  {
    const char* name;
    double own;        // the resting sell at 101
    double leftOwn;    // of it
    double leftOfTen;  // of the iceberg
  };
  for (const auto& c : {Case{"smaller", 5.0, 0.0, 5.0}, Case{"larger", 12.0, 2.0, 0.0},
                        Case{"all but a slice and a half", 7.0, 0.0, 3.0}})
  {
    SCOPED_TRACE(c.name);
    Simulator sim;
    sim.exec.setSTPMode(STPMode::Decrement);
    sim.book(100.0, 102.0);
    sim.exec.submitOrder(limit(2, Side::SELL, c.own, 101.0));
    sim.exec.submitOrder(iceberg(1, Side::BUY, 10.0, 2.0, 101.0));
    EXPECT_DOUBLE_EQ(sim.left(2), c.leftOwn);
    EXPECT_DOUBLE_EQ(sim.listed(1) ? 2.0 + hidden(sim, 1) : 0.0, c.leftOfTen);

    sim.take();
    for (int i = 0; i < 5; ++i)
    {
      sim.book(98.0, 99.0);
      sim.book(100.0, 102.0);
    }
    EXPECT_DOUBLE_EQ(sim.filled(1), c.leftOfTen);
    const Trail fills = sim.trailOf(1);
    EXPECT_EQ(std::count_if(fills.begin(), fills.end(), [](const std::string& line)
                            { return line.starts_with("FILLED"); }),
              c.leftOfTen > 0.0 ? 1 : 0);
    EXPECT_DOUBLE_EQ(hidden(sim, 1), 0.0);
  }
}

// The hidden part gives way first, so the slice in the book stays whole for as
// long as there is enough left for it.
TEST(IcebergOrders, ADecrementTakesFromTheHiddenPartOfARestingIceberg)
{
  struct Case
  {
    double incoming;
    double hidden;
    Trail end;
    Trail fills;  // of what is left
  };
  const std::string slice = "PARTIALLY_FILLED 1 2@100 maker";
  const Trail refused{"REJECTED 2 stp_decrement_newest"};
  const std::vector<Case> cases{
      {3.0, 5.0, refused, {slice, slice, slice, "FILLED 1 1@100 maker"}},
      {7.0, 1.0, refused, {slice, "FILLED 1 1@100 maker"}},
      {8.0, 0.0, refused, {"FILLED 1 2@100 maker"}},
      {9.0, 0.0, refused, {"FILLED 1 1@100 maker"}},
      {12.0, 0.0, {"CANCELED 1"}, {}},
  };
  for (const auto& c : cases)
  {
    for (const QueueModel model : kQueueModels)
    {
      SCOPED_TRACE("incoming " + std::to_string(c.incoming) + ", " + nameOf(model));
      Simulator sim;
      sim.exec.setSTPMode(STPMode::Decrement);
      sim.exec.setQueueModel(model, 4);
      sim.book(99.0, 101.0, 0.0);
      sim.exec.submitOrder(iceberg(1, Side::BUY, 10.0, 2.0, 100.0));
      sim.take();

      sim.exec.submitOrder(limit(2, Side::SELL, c.incoming, 100.0));
      EXPECT_EQ(without(sim.take(), {"SUBMITTED", "ACCEPTED"}), c.end);
      EXPECT_DOUBLE_EQ(sim.left(2), std::max(0.0, c.incoming - 10.0));
      EXPECT_DOUBLE_EQ(hidden(sim, 1), c.hidden);
      EXPECT_EQ(sim.listed(1), c.incoming < 10.0);

      sellInto100(sim, model, 50.0);
      EXPECT_EQ(sim.trailOf(1), c.fills);
      EXPECT_FALSE(sim.listed(1));
    }
  }
}

TEST(IcebergOrders, CrossingOnArrivalTakesWithTheWholeQuantity)
{
  for (const QueueModel model : kQueueModels)
  {
    SCOPED_TRACE(nameOf(model));
    Simulator sim;
    sim.exec.setQueueModel(model, 4);
    sim.book(100.0, 101.0, 0.0, 20.0);
    sim.exec.submitOrder(iceberg(1, Side::BUY, 10.0, 2.0, 101.0));
    EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "ACCEPTED 1", "FILLED 1 10@101 taker"}));
    EXPECT_FALSE(sim.listed(1));
    EXPECT_DOUBLE_EQ(hidden(sim, 1), 0.0);
  }
}

// How much a book thinner than the order gives is the same question for every
// limit order; the iceberg only hides a part of what is left.
TEST(IcebergOrders, CrossingAThinBookTakesWhatAPlainOrderTakes)
{
  for (const QueueModel model : kQueueModels)
  {
    SCOPED_TRACE(nameOf(model));
    Simulator plain;
    Simulator sliced;
    for (Simulator* sim : {&plain, &sliced})
    {
      sim->exec.setQueueModel(model, 4);
      sim->book(100.0, 101.0, 0.0, 4.0);
    }
    plain.exec.submitOrder(limit(1, Side::BUY, 10.0, 101.0));
    sliced.exec.submitOrder(iceberg(1, Side::BUY, 10.0, 2.0, 101.0));
    EXPECT_EQ(sliced.take(), plain.take());
    const double left = 10.0 - sliced.filled(1);
    EXPECT_EQ(sliced.listed(1), left > 0.0);
    EXPECT_DOUBLE_EQ(hidden(sliced, 1), std::max(0.0, left - 2.0));
  }
}

TEST(IcebergOrders, TheWholeQuantityFillsUnderEveryQueueModel)
{
  for (const QueueModel model : {QueueModel::NONE, QueueModel::TOB, QueueModel::FULL,
                                 QueueModel::PRO_RATA, QueueModel::PRO_RATA_WITH_FIFO})
  {
    for (const double tradeQty : {1.0, 3.0, 50.0})
    {
      SCOPED_TRACE(nameOf(model) + ", trades of " + std::to_string(tradeQty));
      Simulator sim;
      restAt100(sim, model, 10.0, 3.0);
      EXPECT_DOUBLE_EQ(hidden(sim, 1), 7.0);
      sellInto100(sim, model, tradeQty);
      EXPECT_DOUBLE_EQ(sim.filled(1), 10.0);
      EXPECT_FALSE(sim.listed(1));
      EXPECT_DOUBLE_EQ(hidden(sim, 1), 0.0);
      for (const auto& fill : sim.exec.fills())
      {
        EXPECT_DOUBLE_EQ(fill.price.toDouble(), 100.0);
        EXPECT_LE(fill.quantity.toDouble(), 3.0);
      }
    }
  }
}

TEST(IcebergOrders, AReplacementGivesANewWholeAndANewVisibleQuantity)
{
  struct Case
  {
    double qty;
    double visible;
    double hidden;
    bool copiesTheWorkingOrder{false};
  };
  for (const QueueModel model : kQueueModels)
  {
    for (const int64_t latency : {0, 10})
    {
      for (const OrderId newId : {1, 2})
      {
        for (const auto& c : {Case{12.0, 3.0, 9.0}, Case{5.0, 2.0, 3.0}, Case{5.0, 1.0, 4.0},
                              Case{10.0, 4.0, 6.0}, Case{3.0, 3.0, 0.0},
                              Case{12.0, 2.0, 10.0, true}, Case{5.0, 2.0, 3.0, true}})
        {
          SCOPED_TRACE(nameOf(model) + ", latency " + std::to_string(latency) + ", new id " +
                       std::to_string(newId) + ", to " + std::to_string(c.qty) + " showing " +
                       std::to_string(c.visible) +
                       (c.copiesTheWorkingOrder ? ", a copy of the working order" : ""));
          Simulator sim;
          restAt100(sim, model, 10.0, 2.0);
          Order replacement = iceberg(newId, Side::BUY, c.qty, c.visible, 100.0);
          if (c.copiesTheWorkingOrder)
          {
            ASSERT_NE(sim.exec.findOrder(1), nullptr);
            replacement = *sim.exec.findOrder(1);
            replacement.id = newId;
            replacement.quantity = Quantity::fromDouble(c.qty);
          }
          sim.exec.setReplaceAckLatency(latency, 0);
          sim.exec.replaceOrder(1, replacement);
          sim.at(10).trade(101.0, 1.0, Side::BUY);
          EXPECT_EQ(without(sim.take(), {"REPLACE_SUBMITTED", "REPLACE_ACCEPTED"}),
                    Trail{"REPLACED 1->" + std::to_string(newId)});
          EXPECT_DOUBLE_EQ(hidden(sim, newId), c.hidden);

          sellInto100(sim, model, 50.0);
          EXPECT_DOUBLE_EQ(sim.filled(newId), c.qty);
          ASSERT_FALSE(sim.exec.fills().empty());
          EXPECT_DOUBLE_EQ(sim.exec.fills().front().quantity.toDouble(), c.visible);
          EXPECT_FALSE(sim.listed(newId));
        }
      }
    }
  }
}

// Order 1 shows two of ten lots behind five, and fifteen more came after it.
TEST(IcebergOrders, TheVisibleSliceKeepsItsPlaceUnlessTheWholeGrows)
{
  struct Case
  {
    double qty;
    bool keepsItsPlace;
  };
  for (const auto& c : {Case{10.0, true}, Case{6.0, true}, Case{20.0, false}})
  {
    for (const QueueModel model : {QueueModel::TOB, QueueModel::FULL})
    {
      for (const int64_t latency : {0, 10})
      {
        for (const OrderId newId : {1, 2})
        {
          SCOPED_TRACE("to " + std::to_string(c.qty) + ", " + nameOf(model) + ", latency " +
                       std::to_string(latency) + ", new id " + std::to_string(newId));
          Simulator sim;
          sim.exec.setQueueModel(model, 4);
          sim.exec.setReplaceAckLatency(latency, 0);
          sim.book(100.0, 101.0, 5.0);
          sim.exec.submitOrder(iceberg(1, Side::BUY, 10.0, 2.0, 100.0));
          sim.book(100.0, 101.0, 20.0);
          sim.exec.replaceOrder(1, iceberg(newId, Side::BUY, c.qty, 2.0, 100.0));
          sim.at(10).trade(101.0, 1.0, Side::BUY);
          sim.take();
          sim.queueUpdates.clear();

          sim.trade(100.0, 5.0, Side::SELL);
          if (!c.keepsItsPlace)
          {
            sim.trade(100.0, 2.0, Side::SELL);
            sim.trade(100.0, 13.0, Side::SELL);
          }
          EXPECT_EQ(sim.take(), Trail{});
          sim.trade(100.0, 2.0, Side::SELL);
          EXPECT_EQ(sim.take(),
                    Trail{"PARTIALLY_FILLED " + std::to_string(newId) + " 2@100 maker"});
          EXPECT_DOUBLE_EQ(hidden(sim, newId), c.qty - 4.0);
          EXPECT_DOUBLE_EQ(hidden(sim, 3 - newId), 0.0);

          sellInto100(sim, model, 50.0);
          EXPECT_DOUBLE_EQ(sim.filled(newId), c.qty);
          EXPECT_DOUBLE_EQ(sim.filled(3 - newId), 0.0);
          EXPECT_FALSE(sim.listed(newId));
          for (const auto& ev : sim.queueUpdates)
          {
            EXPECT_EQ(ev.order.id, newId);
          }
        }
      }
    }
  }
}

TEST(IcebergOrders, AReplacementAfterASliceCoversWhatIsLeftToWork)
{
  for (const bool filledMeanwhile : {false, true})
  {
    SCOPED_TRACE(filledMeanwhile ? "slice filled after the request" : "slice filled before it");
    Simulator sim;
    restAt100(sim, QueueModel::TOB, 10.0, 2.0);
    sim.exec.setReplaceAckLatency(50, 0);
    const Order replacement = iceberg(1, Side::BUY, 6.0, 2.0, 100.0);
    if (filledMeanwhile)
    {
      sim.exec.replaceOrder(1, replacement);
    }
    sim.at(10).trade(100.0, 2.0, Side::SELL);
    ASSERT_DOUBLE_EQ(sim.filled(1), 2.0);
    if (!filledMeanwhile)
    {
      sim.exec.replaceOrder(1, replacement);
    }
    sim.at(100).trade(101.0, 1.0, Side::BUY);
    EXPECT_DOUBLE_EQ(hidden(sim, 1), filledMeanwhile ? 2.0 : 4.0);
    sellInto100(sim, QueueModel::TOB, 2.0);
    EXPECT_DOUBLE_EQ(sim.filled(1), filledMeanwhile ? 6.0 : 8.0);
    EXPECT_FALSE(sim.listed(1));
  }
}

TEST(IcebergOrders, EventsCarryTheWholeQuantityAndAllThatFilled)
{
  for (const QueueModel model : {QueueModel::TOB, QueueModel::FULL})
  {
    SCOPED_TRACE(nameOf(model));
    Simulator sim;
    sim.exec.setQueueModel(model, 4);
    sim.book(100.0, 101.0, 0.0);
    sim.exec.submitOrder(iceberg(1, Side::BUY, 6.0, 2.0, 100.0));
    EXPECT_DOUBLE_EQ(hidden(sim, 1), 4.0);
    EXPECT_EQ(sim.trail(), (Trail{"SUBMITTED 1", "ACCEPTED 1"}));
    for (const auto& ev : sim.events)
    {
      EXPECT_DOUBLE_EQ(ev.order.quantity.toDouble(), 6.0) << describe(ev);
      EXPECT_DOUBLE_EQ(ev.order.filledQuantity.toDouble(), 0.0) << describe(ev);
    }
    sim.take();

    struct Print
    {
      double qty;
      std::string event;
      double filled;
      double hidden;
    };
    const std::vector<Print> prints{{2.0, "PARTIALLY_FILLED 1 2@100 maker", 2.0, 2.0},
                                    {1.0, "PARTIALLY_FILLED 1 1@100 maker", 3.0, 2.0},
                                    {1.0, "PARTIALLY_FILLED 1 1@100 maker", 4.0, 0.0},
                                    {2.0, "FILLED 1 2@100 maker", 6.0, 0.0}};
    for (const auto& print : prints)
    {
      SCOPED_TRACE(print.filled);
      sim.trade(100.0, print.qty, Side::SELL);
      ASSERT_EQ(sim.trail(), Trail{print.event});
      EXPECT_DOUBLE_EQ(sim.events[0].order.quantity.toDouble(), 6.0);
      EXPECT_DOUBLE_EQ(sim.events[0].order.filledQuantity.toDouble(), print.filled);
      EXPECT_DOUBLE_EQ(hidden(sim, 1), print.hidden);
      sim.take();
    }
    EXPECT_FALSE(sim.listed(1));
  }
}

TEST(IcebergOrders, TheEndOfAPartlyFilledIcebergCarriesTheWholeQuantity)
{
  struct Case
  {
    const char* name;
    std::function<void(Simulator&)> end;
    OrderEventStatus status;
  };
  const std::vector<Case> cases{
      {"cancel", [](Simulator& s)
       { s.exec.cancelOrder(1); }, OrderEventStatus::CANCELED},
      {"cancel all", [](Simulator& s)
       { s.exec.cancelAllOrders(SYM); }, OrderEventStatus::CANCELED},
      {"expiry", [](Simulator& s)
       { s.at(200).book(99.0, 101.0); }, OrderEventStatus::EXPIRED},
  };
  for (const auto& c : cases)
  {
    SCOPED_TRACE(c.name);
    Simulator sim;
    sim.exec.setQueueModel(QueueModel::TOB, 1);
    sim.book(100.0, 101.0, 0.0);
    sim.exec.submitOrder(goodTill(iceberg(1, Side::BUY, 10.0, 2.0, 100.0), 100));
    sim.trade(100.0, 2.0, Side::SELL);
    sim.trade(100.0, 1.0, Side::SELL);
    sim.take();

    c.end(sim);
    ASSERT_EQ(sim.events.size(), 1u);
    EXPECT_EQ(sim.events[0].status, c.status);
    EXPECT_DOUBLE_EQ(sim.events[0].order.quantity.toDouble(), 10.0);
    EXPECT_DOUBLE_EQ(sim.events[0].order.filledQuantity.toDouble(), 3.0);
    EXPECT_DOUBLE_EQ(hidden(sim, 1), 0.0);
  }
}

// Between two slices nothing of the order is in the book, but it is live.
TEST(IcebergOrders, AnIcebergThatWaitsForItsNextSliceCanBeCancelled)
{
  Simulator sim;
  sim.exec.setIcebergRefreshLatency(100);
  restAt100(sim, QueueModel::TOB, 10.0, 2.0);
  sim.at(10).trade(100.0, 2.0, Side::SELL);
  EXPECT_EQ(sim.take(), Trail{"PARTIALLY_FILLED 1 2@100 maker"});
  EXPECT_TRUE(sim.listed(1));
  sim.at(50).exec.cancelOrder(1);
  EXPECT_EQ(sim.take(), Trail{"CANCELED 1"});
  EXPECT_FALSE(sim.listed(1));
  sim.at(200).trade(100.0, 50.0, Side::SELL);
  sim.at(300).trade(100.0, 50.0, Side::SELL);
  EXPECT_EQ(sim.take(), Trail{});
}
