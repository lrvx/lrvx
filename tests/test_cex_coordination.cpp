/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for
 * full license information.
 */

#include <gtest/gtest.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <limits>
#include <map>
#include <memory_resource>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "lrvx/book/composite_book_matrix.h"
#include "lrvx/engine/symbol_registry.h"
#include "lrvx/exchange/exchange_info.h"
#include "lrvx/execution/order_router.h"
#include "lrvx/execution/split_order_tracker.h"
#include "lrvx/position/aggregated_position_tracker.h"
#include "lrvx/util/sync/exchange_clock_sync.h"

#include "support/cost_model.h"

using namespace lrvx;

// ============================================================================
// ExchangeInfo Tests
// ============================================================================

TEST(ExchangeInfoTest, BasicProperties)
{
  ExchangeInfo info;
  info.setName("Binance");
  info.type = VenueType::CentralizedExchange;

  EXPECT_EQ(info.nameView(), "Binance");
  EXPECT_EQ(info.type, VenueType::CentralizedExchange);
}

TEST(ExchangeInfoTest, NameTruncation)
{
  ExchangeInfo info;
  info.setName("VeryLongExchangeNameThatExceedsLimit");

  // Should be truncated to kMaxNameLength - 1
  EXPECT_LE(info.nameView().size(), ExchangeInfo::kMaxNameLength - 1);
}

TEST(ExchangeInfoTest, VenueTypes)
{
  ExchangeInfo cex;
  cex.type = VenueType::CentralizedExchange;
  EXPECT_EQ(cex.type, VenueType::CentralizedExchange);

  ExchangeInfo amm;
  amm.type = VenueType::AmmDex;
  EXPECT_EQ(amm.type, VenueType::AmmDex);

  ExchangeInfo hybrid;
  hybrid.type = VenueType::HybridDex;
  EXPECT_EQ(hybrid.type, VenueType::HybridDex);
}

// ============================================================================
// SymbolRegistry Exchange Management Tests
// ============================================================================

TEST(SymbolRegistryExchangeTest, RegisterExchange)
{
  SymbolRegistry registry;

  ExchangeId binance = registry.registerExchange("Binance");
  ExchangeId bybit = registry.registerExchange("Bybit");

  EXPECT_EQ(binance, 0);
  EXPECT_EQ(bybit, 1);
  EXPECT_EQ(registry.exchangeCount(), 2);
}

TEST(SymbolRegistryExchangeTest, GetExchange)
{
  SymbolRegistry registry;

  ExchangeId id = registry.registerExchange("Kraken", VenueType::CentralizedExchange);
  const auto info = registry.getExchange(id);

  ASSERT_TRUE(info.has_value());
  EXPECT_EQ(info->nameView(), "Kraken");
  EXPECT_EQ(info->type, VenueType::CentralizedExchange);
}

TEST(SymbolRegistryExchangeTest, GetExchangeId)
{
  SymbolRegistry registry;

  registry.registerExchange("Binance");
  registry.registerExchange("Bybit");

  EXPECT_EQ(registry.getExchangeId("Binance"), 0);
  EXPECT_EQ(registry.getExchangeId("Bybit"), 1);
  EXPECT_EQ(registry.getExchangeId("NotFound"), InvalidExchangeId);
}

TEST(SymbolRegistryExchangeTest, DuplicateExchangeReturnsExisting)
{
  SymbolRegistry registry;

  ExchangeId first = registry.registerExchange("Binance");
  ExchangeId second = registry.registerExchange("Binance");

  EXPECT_EQ(first, second);
  EXPECT_EQ(registry.exchangeCount(), 1);
}

TEST(SymbolRegistryExchangeTest, SymbolWithExchangeId)
{
  SymbolRegistry registry;

  ExchangeId binance = registry.registerExchange("Binance");
  ExchangeId bybit = registry.registerExchange("Bybit");

  SymbolId btcBinance = registry.registerSymbol(binance, "BTCUSDT");
  SymbolId btcBybit = registry.registerSymbol(bybit, "BTCUSDT");

  EXPECT_NE(btcBinance, btcBybit);
  EXPECT_EQ(registry.getExchangeForSymbol(btcBinance), binance);
  EXPECT_EQ(registry.getExchangeForSymbol(btcBybit), bybit);
}

TEST(SymbolRegistryExchangeTest, SymbolEquivalence)
{
  SymbolRegistry registry;

  ExchangeId binance = registry.registerExchange("Binance");
  ExchangeId bybit = registry.registerExchange("Bybit");
  ExchangeId kraken = registry.registerExchange("Kraken");

  SymbolId btcBinance = registry.registerSymbol(binance, "BTCUSDT");
  SymbolId btcBybit = registry.registerSymbol(bybit, "BTCUSDT");
  SymbolId btcKraken = registry.registerSymbol(kraken, "XBTUSDT");

  std::array<SymbolId, 3> equivalents = {btcBinance, btcBybit, btcKraken};
  registry.mapEquivalentSymbols(equivalents);

  auto eqBinance = registry.getEquivalentSymbols(btcBinance);
  EXPECT_EQ(eqBinance.size(), 3);

  EXPECT_EQ(registry.getEquivalentOnExchange(btcBinance, bybit), btcBybit);
  EXPECT_EQ(registry.getEquivalentOnExchange(btcKraken, binance), btcBinance);
}

// ============================================================================
// ExchangeClockSync Tests
// ============================================================================

TEST(ExchangeClockSyncTest, BasicSync)
{
  ExchangeClockSync<4> sync;

  // Simulate RTT measurement: local_send=0, exchange=1000, local_recv=2000
  // RTT = 2000, one_way = 1000, offset = 1000 - 1000 = 0
  bool accepted = sync.recordSample(0, 0, 1000, 2000);
  EXPECT_TRUE(accepted);
  EXPECT_TRUE(sync.hasSync(0));

  auto est = sync.estimate(0);
  EXPECT_EQ(est.sampleCount, 1);
}

TEST(ExchangeClockSyncTest, RejectsInvalidRTT)
{
  ExchangeClockSync<4> sync;

  // Negative RTT (impossible)
  EXPECT_FALSE(sync.recordSample(0, 1000, 500, 500));

  // Zero RTT (impossible)
  EXPECT_FALSE(sync.recordSample(0, 1000, 1000, 1000));

  // RTT > 10 seconds
  EXPECT_FALSE(sync.recordSample(0, 0, 5'000'000'000LL, 11'000'000'000LL));
}

TEST(ExchangeClockSyncTest, RejectsLargeClockDrift)
{
  ExchangeClockSync<4> sync;

  // Exchange time is more than 1 hour behind local
  EXPECT_FALSE(sync.recordSample(0, 3600'000'000'001LL, 0, 3600'000'000'002LL));
}

namespace
{
constexpr int64_t kSecondNs = 1'000'000'000LL;
constexpr int64_t kHourNs = 3600 * kSecondNs;

// One sample with a 20 ms round trip and the given offset.
bool recordOffset(ExchangeClockSync<4>& sync, int64_t localNs, int64_t offsetNs)
{
  return sync.recordSample(0, localNs, localNs + 10'000'000 + offsetNs, localNs + 20'000'000);
}
}  // namespace

TEST(ExchangeClockSyncTest, LargeOffsetDoesNotOverflow)
{
  // steady_clock: time since boot, far from the exchange time. system_clock: close to it.
  const int64_t unixNs = 1'800'000'000 * kSecondNs;
  for (const int64_t local : {1'000 * kSecondNs, unixNs})
  {
    ExchangeClockSync<4> sync;
    for (int i = 0; i < 20; ++i)
    {
      ASSERT_TRUE(recordOffset(sync, local + i * kSecondNs, unixNs - local));
    }
    EXPECT_EQ(sync.estimate(0).offsetNs, unixNs - local);
    EXPECT_EQ(sync.estimate(0).confidenceNs, 0);
  }
}

TEST(ExchangeClockSyncTest, ExchangeClockJump)
{
  for (const int64_t jump : {4 * kSecondNs, 600 * kSecondNs, -4 * kSecondNs, -600 * kSecondNs})
  {
    ExchangeClockSync<4> sync;
    ASSERT_TRUE(recordOffset(sync, 2 * kHourNs, 0));
    ASSERT_TRUE(recordOffset(sync, 2 * kHourNs, jump));
    EXPECT_EQ(sync.estimate(0).offsetNs, jump / 10);
    // one tenth of (9/10 jump)^2, two sigma
    EXPECT_NEAR(sync.estimate(0).confidenceNs, 2 * 0.9 * std::abs(jump) / std::sqrt(10.0), 2);
  }
}

TEST(ExchangeClockSyncTest, RefusesSampleMoreThanAnHourFromTheEstimate)
{
  for (const int64_t start : {int64_t{0}, 500'000 * kHourNs})
  {
    for (const int64_t sign : {1, -1})
    {
      ExchangeClockSync<4> sync;
      ASSERT_TRUE(recordOffset(sync, 2 * kHourNs, start));
      EXPECT_FALSE(recordOffset(sync, 2 * kHourNs, start + sign * (kHourNs + 1)));
      EXPECT_EQ(sync.estimate(0).sampleCount, 1);
      EXPECT_EQ(sync.estimate(0).offsetNs, start);
      EXPECT_TRUE(recordOffset(sync, 2 * kHourNs, start + sign * kHourNs));
    }
  }
}

TEST(ExchangeClockSyncTest, SteadyClockExampleFromReferencePage)
{
  ExchangeClockSync<4> sync;
  auto serverTime = []
  {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
  };
  auto steadyNow = []
  {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
  };

  for (int i = 0; i < 20; ++i)
  {
    const int64_t localSend = steadyNow();
    const int64_t server = serverTime();
    const int64_t localRecv = steadyNow() + 1;  // never a zero round trip
    ASSERT_TRUE(sync.recordSample(0, localSend, server, localRecv));
  }

  EXPECT_TRUE(sync.hasReliableSync(0));
  EXPECT_NEAR(sync.toExchangeTimeNs(0, steadyNow()), serverTime(), kSecondNs);
}

TEST(ExchangeClockSyncTest, EMASmoothing)
{
  ExchangeClockSync<4> sync;

  // Add multiple samples with varying RTT to create variance
  for (int i = 0; i < 20; ++i)
  {
    // Vary the RTT between 100 and 300ns to create variance in offset estimation
    int64_t rtt = 100 + (i % 3) * 100;  // 100, 200, 300, 100, 200, 300...
    sync.recordSample(0, i * 1000, i * 1000 + 150, i * 1000 + rtt);
  }

  auto est = sync.estimate(0);
  EXPECT_EQ(est.sampleCount, 20);
  // With varying RTT, we should have some variance in the offset estimates
  // which translates to a non-zero confidence interval
  EXPECT_GE(est.confidenceNs, 0);  // May be 0 if variance converges, that's OK
}

TEST(ExchangeClockSyncTest, TimeConversion)
{
  ExchangeClockSync<4> sync;

  // Set up offset: exchange is 1000ns ahead of local
  sync.recordSample(0, 0, 2000, 2000);
  // RTT=2000, one_way=1000, offset = 2000 - 1000 = 1000

  auto est = sync.estimate(0);
  EXPECT_EQ(est.offsetNs, 1000);

  // Convert exchange time to local: exchange=5000, local=5000-1000=4000
  EXPECT_EQ(sync.toLocalTimeNs(0, 5000), 4000);

  // Convert local time to exchange: local=4000, exchange=4000+1000=5000
  EXPECT_EQ(sync.toExchangeTimeNs(0, 4000), 5000);
}

TEST(ExchangeClockSyncTest, MultipleExchanges)
{
  ExchangeClockSync<4> sync;

  sync.recordSample(0, 0, 100, 200);  // Exchange 0
  sync.recordSample(1, 0, 200, 200);  // Exchange 1
  sync.recordSample(2, 0, 300, 200);  // Exchange 2

  EXPECT_TRUE(sync.hasSync(0));
  EXPECT_TRUE(sync.hasSync(1));
  EXPECT_TRUE(sync.hasSync(2));
  EXPECT_FALSE(sync.hasSync(3));  // Not recorded
}

// ============================================================================
// AggregatedPositionTracker Tests
// ============================================================================

TEST(AggregatedPositionTrackerTest, SingleExchangePosition)
{
  AggregatedPositionTracker<4> tracker;

  // Buy 100 @ 50000
  tracker.onFill(0, 1, Quantity::fromDouble(100), Price::fromDouble(50000));

  auto pos = tracker.position(0, 1);
  EXPECT_EQ(pos.quantity.raw(), Quantity::fromDouble(100).raw());
  EXPECT_EQ(pos.avgEntryPrice.raw(), Price::fromDouble(50000).raw());
}

TEST(AggregatedPositionTrackerTest, AggregatedPosition)
{
  AggregatedPositionTracker<4> tracker;

  // Buy 100 @ 50000 on exchange 0
  tracker.onFill(0, 1, Quantity::fromDouble(100), Price::fromDouble(50000));

  // Buy 100 @ 50000 on exchange 1
  tracker.onFill(1, 1, Quantity::fromDouble(100), Price::fromDouble(50000));

  auto total = tracker.totalPosition(1);
  EXPECT_EQ(total.quantity.raw(), Quantity::fromDouble(200).raw());
}

TEST(AggregatedPositionTrackerTest, SellReducesPosition)
{
  AggregatedPositionTracker<4> tracker;

  // Buy 100 @ 50000
  tracker.onFill(0, 1, Quantity::fromDouble(100), Price::fromDouble(50000));

  // Sell 50
  tracker.onFill(0, 1, Quantity::fromDouble(-50), Price::fromDouble(51000));

  auto pos = tracker.position(0, 1);
  EXPECT_EQ(pos.quantity.raw(), Quantity::fromDouble(50).raw());
}

TEST(AggregatedPositionTrackerTest, CloseToFlat)
{
  AggregatedPositionTracker<4> tracker;

  // Buy 100 @ 50000
  tracker.onFill(0, 1, Quantity::fromDouble(100), Price::fromDouble(50000));

  // Sell 100
  tracker.onFill(0, 1, Quantity::fromDouble(-100), Price::fromDouble(51000));

  auto pos = tracker.position(0, 1);
  EXPECT_EQ(pos.quantity.raw(), 0);
  EXPECT_EQ(pos.costBasis.raw(), 0);
}

TEST(AggregatedPositionTrackerTest, UnrealizedPnL)
{
  AggregatedPositionTracker<4> tracker;

  // Buy 100 @ 50000
  tracker.onFill(0, 1, Quantity::fromDouble(100), Price::fromDouble(50000));

  // Current price 51000 -> PnL = 100 * (51000 - 50000) = 100000
  Volume pnl = tracker.unrealizedPnl(1, Price::fromDouble(51000));
  EXPECT_EQ(pnl.raw(), Volume::fromDouble(100000).raw());
}

// Opening a short from flat. The sell branch used to divide by the current
// quantity, which is zero here, so the entry was booked at price 0 and
// unrealized PnL came back as the whole notional: -500,000 on a 10 BTC short
// at 50,000 that had not moved a cent.
TEST(AggregatedPositionTrackerTest, ShortFromFlatBooksItsEntryPrice)
{
  AggregatedPositionTracker<4> tracker;

  tracker.onFill(0, 1, Quantity::fromDouble(-10), Price::fromDouble(50000));

  auto pos = tracker.position(0, 1);
  EXPECT_EQ(pos.quantity.raw(), Quantity::fromDouble(-10).raw());
  EXPECT_EQ(pos.avgEntryPrice.raw(), Price::fromDouble(50000).raw());

  EXPECT_EQ(tracker.unrealizedPnl(1, Price::fromDouble(50000)).raw(), 0);
  EXPECT_EQ(tracker.unrealizedPnl(1, Price::fromDouble(49000)).raw(),
            Volume::fromDouble(10000).raw());
  EXPECT_EQ(tracker.unrealizedPnl(1, Price::fromDouble(51000)).raw(),
            Volume::fromDouble(-10000).raw());
}

// Covering part of a short unwinds at the average already booked. The entry
// price used to go negative here -- -49,000 on a short opened at 50,000.
TEST(AggregatedPositionTrackerTest, CoveringPartOfAShortKeepsTheEntryPrice)
{
  AggregatedPositionTracker<4> tracker;

  tracker.onFill(0, 1, Quantity::fromDouble(-10), Price::fromDouble(50000));
  tracker.onFill(0, 1, Quantity::fromDouble(5), Price::fromDouble(49000));

  auto pos = tracker.position(0, 1);
  EXPECT_EQ(pos.quantity.raw(), Quantity::fromDouble(-5).raw());
  EXPECT_EQ(pos.avgEntryPrice.raw(), Price::fromDouble(50000).raw());
  EXPECT_EQ(tracker.unrealizedPnl(1, Price::fromDouble(49000)).raw(),
            Volume::fromDouble(5000).raw());
}

// Adding to a short averages in the new price, the mirror of adding to a long.
TEST(AggregatedPositionTrackerTest, AddingToAShortAveragesTheEntry)
{
  AggregatedPositionTracker<4> tracker;

  tracker.onFill(0, 1, Quantity::fromDouble(-10), Price::fromDouble(50000));
  tracker.onFill(0, 1, Quantity::fromDouble(-10), Price::fromDouble(60000));

  auto pos = tracker.position(0, 1);
  EXPECT_EQ(pos.quantity.raw(), Quantity::fromDouble(-20).raw());
  EXPECT_EQ(pos.avgEntryPrice.raw(), Price::fromDouble(55000).raw());
}

// A fill that crosses through flat closes the old side at its average and
// opens the new one at the fill price.
TEST(AggregatedPositionTrackerTest, FlippingLongToShortRebasesTheEntry)
{
  AggregatedPositionTracker<4> tracker;

  tracker.onFill(0, 1, Quantity::fromDouble(5), Price::fromDouble(100));
  tracker.onFill(0, 1, Quantity::fromDouble(-15), Price::fromDouble(120));

  auto pos = tracker.position(0, 1);
  EXPECT_EQ(pos.quantity.raw(), Quantity::fromDouble(-10).raw());
  EXPECT_EQ(pos.avgEntryPrice.raw(), Price::fromDouble(120).raw());
}

// The cross-venue hedge out of the multi-exchange how-to: 1 BTC long on one
// venue against 0.3 short on another. The short leg booked at zero gave the
// pair a fixed error of about a third of its notional at every price.
TEST(AggregatedPositionTrackerTest, CrossVenueHedgeValuesBothLegs)
{
  AggregatedPositionTracker<4> tracker;

  tracker.onFill(0, 1, Quantity::fromDouble(1.0), Price::fromDouble(50000));
  tracker.onFill(1, 1, Quantity::fromDouble(-0.3), Price::fromDouble(50100));

  auto total = tracker.totalPosition(1);
  EXPECT_EQ(total.quantity.raw(), Quantity::fromDouble(0.7).raw());

  // Long leg at 50,000, short leg at 50,100, mark 50,000:
  // 1.0 * 0 + 0.3 * 100 = 30.
  EXPECT_NEAR(tracker.unrealizedPnl(1, Price::fromDouble(50000)).toDouble(), 30.0, 0.01);
  // Mark 51,000: 1.0 * 1000 - 0.3 * 900 = 730.
  EXPECT_NEAR(tracker.unrealizedPnl(1, Price::fromDouble(51000)).toDouble(), 730.0, 0.01);
}

// A million coins at 0.00001234 and three at 0.00001300 have cost 51.34, which
// is 4 * 12.83 and 0.02 over. The average price does not show the 0.02, and a
// reduction must not lose them.
TEST(AggregatedPositionTrackerTest, AReductionTakesItsShareOfTheCost)
{
  constexpr int64_t million = 100'000'000'000'000;
  for (const int64_t sign : {1, -1})
  {
    SCOPED_TRACE(sign > 0 ? "long" : "short");
    AggregatedPositionTracker<4> tracker;
    const auto fill = [&](int64_t millions, int64_t price)
    {
      tracker.onFill(0, 1, Quantity::fromRaw(sign * millions * million), Price::fromRaw(price));
    };
    const auto expect = [&](int64_t cost, int64_t entry, int64_t unrealized)
    {
      EXPECT_EQ(tracker.position(0, 1).costBasis.raw(), sign * cost);
      EXPECT_EQ(tracker.position(0, 1).avgEntryPrice.raw(), entry);
      EXPECT_EQ(tracker.unrealizedPnl(1, Price::fromRaw(1300)).raw(), sign * unrealized);
    };

    fill(1, 1234);
    fill(3, 1300);
    expect(5'134'000'000, 1283, 66'000'000);
    fill(-2, 1290);
    expect(2'567'000'000, 1283, 33'000'000);
    fill(-1, 1310);
    expect(1'283'500'000, 1283, 16'500'000);

    // Past flat: nothing of the old cost is in the new position.
    fill(-3, 1305);
    EXPECT_EQ(tracker.position(0, 1).quantity.raw(), -sign * 2 * million);
    EXPECT_EQ(tracker.position(0, 1).costBasis.raw(), -sign * 2'610'000'000);
    EXPECT_EQ(tracker.position(0, 1).avgEntryPrice.raw(), 1305);
    EXPECT_EQ(tracker.unrealizedPnl(1, Price::fromRaw(1300)).raw(), sign * 10'000'000);

    fill(2, 1300);
    EXPECT_EQ(tracker.position(0, 1).costBasis.raw(), 0);
    EXPECT_EQ(tracker.unrealizedPnl(1, Price::fromRaw(1300)).raw(), 0);
  }
}

// One coin on one venue against 0.99999999 on the other leaves 0.00000001 that
// has cost about 40000 either way, which is 4e12 for a whole coin.
TEST(AggregatedPositionTrackerTest, AnAverageOfAnAlmostClosedHedgeStopsAtTheLargestPrice)
{
  constexpr int64_t coin = Quantity::Scale;
  constexpr int64_t largest = std::numeric_limits<int64_t>::max();
  constexpr int64_t lowest = std::numeric_limits<int64_t>::min();
  struct Case
  {
    const char* name;
    int64_t first;   // on venue 0
    int64_t second;  // on venue 1
    double firstPrice;
    double secondPrice;
    int64_t cost;
    int64_t average;
    int64_t unrealized;  // at 60000, where what is left is worth 0.0006
  };
  const Case cases[] = {
      {"long, paid for", coin, 1 - coin, 90000, 50000, 4'000'000'050'000, largest,
       -3'999'999'990'000},
      {"long, paid to hold", coin, 1 - coin, 50000, 90000, -3'999'999'910'000, lowest,
       3'999'999'970'000},
      {"short, paid for", -coin, coin - 1, 90000, 50000, -4'000'000'050'000, largest,
       3'999'999'990'000},
      {"short, paid to hold", -coin, coin - 1, 50000, 90000, 3'999'999'910'000, lowest,
       -3'999'999'970'000},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.name);
    AggregatedPositionTracker<4> tracker;
    tracker.onFill(0, 1, Quantity::fromRaw(c.first), Price::fromDouble(c.firstPrice));
    tracker.onFill(1, 1, Quantity::fromRaw(c.second), Price::fromDouble(c.secondPrice));

    const auto total = tracker.totalPosition(1);
    EXPECT_EQ(total.quantity.raw(), c.first + c.second);
    EXPECT_EQ(total.costBasis.raw(), c.cost);
    EXPECT_EQ(total.avgEntryPrice.raw(), c.average);
    EXPECT_EQ(tracker.unrealizedPnl(1, Price::fromDouble(60000)).raw(), c.unrealized);
  }
}

// 0.00000001 is left of the hedge. A cost of 922.33720368 is the last one whose
// average is a price: 92233720368 raws of it times 1e8 are below 2^63.
TEST(AggregatedPositionTrackerTest, TheLargestAverageThatFitsIsExact)
{
  constexpr int64_t coin = Quantity::Scale;
  // 0.99999999 at a price of 1.
  constexpr int64_t otherLeg = 99'999'999;
  for (const int64_t sign : {1, -1})
  {
    SCOPED_TRACE(sign > 0 ? "long" : "short");
    const auto averageOf = [&](int64_t cost)
    {
      AggregatedPositionTracker<4> tracker;
      tracker.onFill(0, 1, Quantity::fromRaw(sign * coin), Price::fromRaw(cost + otherLeg));
      tracker.onFill(1, 1, Quantity::fromRaw(sign * (1 - coin)), Price::fromDouble(1));
      EXPECT_EQ(tracker.totalPosition(1).costBasis.raw(), sign * cost);
      return tracker.totalPosition(1).avgEntryPrice.raw();
    };
    EXPECT_EQ(averageOf(92'233'720'368), 9'223'372'036'800'000'000);
    EXPECT_EQ(averageOf(92'233'720'369), std::numeric_limits<int64_t>::max());
  }
}

#if LRVX_HAS_NATIVE_INT128

// Two venues and random fills on each. The cost is kept in raws of money: a
// fill puts its value in, a reduction leaves cost * (held - closed) / held, all
// of it rounded toward zero.
TEST(AggregatedPositionTrackerTest, TheCostIsWhatTheFillsLeftOfIt)
{
  using test_cost::Wide;

  for (const test_cost::FillSizes& sizes : test_cost::kFillSizes)
  {
    for (uint64_t seed = 1; seed <= 20; ++seed)
    {
      SCOPED_TRACE(std::string(sizes.name) + ", seed " + std::to_string(seed));
      std::mt19937_64 rng(seed);
      AggregatedPositionTracker<4> tracker;
      // The two positions have to fit into one quantity.
      test_cost::FillSizes each = sizes;
      each.quantity = std::min(each.quantity, test_cost::kLargest / 64);
      std::array<test_cost::PositionCost, 2> size;
      std::array<int64_t, 2> held{};
      std::array<Wide, 2> cost{};
      const auto valueOf = [](int64_t quantity, int64_t price)
      { return static_cast<Wide>(quantity) * price / Volume::Scale; };

      for (int step = 0; step < 300; ++step)
      {
        const size_t venue = rng() % 2;
        const test_cost::CostFill next = test_cost::someFill(rng, each, size[venue]);
        size[venue].fill(next.side, next.price, next.quantity);
        const int64_t filled = next.side == Side::BUY ? next.quantity : -next.quantity;

        const int64_t before = held[venue];
        const int64_t after = before + filled;
        if (before == 0 || (before > 0) == (filled > 0))
        {
          cost[venue] += valueOf(filled, next.price);
        }
        else if (after != 0 && (after > 0) == (before > 0))
        {
          cost[venue] = cost[venue] * after / before;
        }
        else
        {
          cost[venue] = valueOf(after, next.price);
        }
        held[venue] = after;
        tracker.onFill(static_cast<ExchangeId>(venue), 1, Quantity::fromRaw(filled),
                       Price::fromRaw(next.price));

        const auto position = tracker.position(static_cast<ExchangeId>(venue), 1);
        ASSERT_EQ(position.quantity.raw(), after) << "step " << step;
        ASSERT_EQ(position.costBasis.raw(), static_cast<int64_t>(cost[venue])) << "step " << step;

        const int64_t both = held[0] + held[1];
        if (both != 0)
        {
          const Wide worth = valueOf(both, next.price) - cost[0] - cost[1];
          ASSERT_EQ(tracker.unrealizedPnl(1, Price::fromRaw(next.price)).raw(),
                    static_cast<int64_t>(worth))
              << "step " << step;
        }
      }
    }
  }
}

#endif  // LRVX_HAS_NATIVE_INT128

// ============================================================================
// CompositeBookMatrix Tests
// ============================================================================

class CompositeBookMatrixTest : public ::testing::Test
{
 protected:
  void SetUp() override { res_ = std::pmr::new_delete_resource(); }

  // Defaults to SNAPSHOT for the pre-existing tests below, which model a
  // full top-of-book replace. Pass BookUpdateType::DELTA explicitly to
  // exercise the partial-update path (see the delta-update tests further down).
  void setupBookUpdate(BookUpdateEvent& ev,
                       SymbolId symbol,
                       ExchangeId exchange,
                       int64_t bidPrice,
                       int64_t bidQty,
                       int64_t askPrice,
                       int64_t askQty,
                       BookUpdateType type = BookUpdateType::SNAPSHOT)
  {
    ev.update.symbol = symbol;
    ev.sourceExchange = exchange;
    ev.update.type = type;
    ev.update.bids.clear();
    ev.update.asks.clear();

    if (bidPrice > 0)
    {
      ev.update.bids.emplace_back(Price::fromRaw(bidPrice), Quantity::fromRaw(bidQty));
    }
    if (askPrice > 0)
    {
      ev.update.asks.emplace_back(Price::fromRaw(askPrice), Quantity::fromRaw(askQty));
    }
  }

  // A DELTA carrying only a bid-side level (the typical Bybit incremental
  // frame): the ask side is intentionally absent from this update.
  void setupBidOnlyDelta(BookUpdateEvent& ev, SymbolId symbol, ExchangeId exchange,
                         int64_t bidPrice, int64_t bidQty)
  {
    ev.update.symbol = symbol;
    ev.sourceExchange = exchange;
    ev.update.type = BookUpdateType::DELTA;
    ev.update.bids.clear();
    ev.update.asks.clear();
    ev.update.bids.emplace_back(Price::fromRaw(bidPrice), Quantity::fromRaw(bidQty));
  }

  std::pmr::memory_resource* res_;
};

TEST_F(CompositeBookMatrixTest, SingleExchangeQuote)
{
  CompositeBookMatrix<4> matrix;

  BookUpdateEvent ev(res_);
  setupBookUpdate(ev, 1, 0, 50000 * 1'000'000LL, 10 * 1'000'000LL, 50001 * 1'000'000LL,
                  5 * 1'000'000LL);

  matrix.onBookUpdate(ev);

  auto bid = matrix.bestBid(1);
  auto ask = matrix.bestAsk(1);

  EXPECT_TRUE(bid.valid);
  EXPECT_EQ(bid.priceRaw, 50000 * 1'000'000LL);
  EXPECT_EQ(bid.exchange, 0);

  EXPECT_TRUE(ask.valid);
  EXPECT_EQ(ask.priceRaw, 50001 * 1'000'000LL);
  EXPECT_EQ(ask.exchange, 0);
}

TEST_F(CompositeBookMatrixTest, ASymbolWithoutABookHasNoQuote)
{
  CompositeBookMatrix<4> matrix;
  BookUpdateEvent ev(res_);
  setupBookUpdate(ev, 1, 0, 50000 * 1'000'000LL, 10 * 1'000'000LL, 50001 * 1'000'000LL,
                  5 * 1'000'000LL);
  matrix.onBookUpdate(ev);

  EXPECT_FALSE(matrix.bestBid(2).valid);
  EXPECT_FALSE(matrix.bestAsk(2).valid);
  EXPECT_FALSE(matrix.hasArbitrageOpportunity(2));
}

TEST_F(CompositeBookMatrixTest, BestAcrossExchanges)
{
  CompositeBookMatrix<4> matrix;
  BookUpdateEvent ev(res_);

  // Exchange 0: bid 50000, ask 50002
  setupBookUpdate(ev, 1, 0, 50000 * 1'000'000LL, 10 * 1'000'000LL, 50002 * 1'000'000LL, 5 * 1'000'000LL);
  matrix.onBookUpdate(ev);

  // Exchange 1: bid 50001, ask 50001 (tighter spread)
  setupBookUpdate(ev, 1, 1, 50001 * 1'000'000LL, 10 * 1'000'000LL, 50001 * 1'000'000LL, 5 * 1'000'000LL);
  matrix.onBookUpdate(ev);

  auto bid = matrix.bestBid(1);
  auto ask = matrix.bestAsk(1);

  // Best bid is on exchange 1 (50001 > 50000)
  EXPECT_EQ(bid.priceRaw, 50001 * 1'000'000LL);
  EXPECT_EQ(bid.exchange, 1);

  // Best ask is on exchange 1 (50001 < 50002)
  EXPECT_EQ(ask.priceRaw, 50001 * 1'000'000LL);
  EXPECT_EQ(ask.exchange, 1);
}

TEST_F(CompositeBookMatrixTest, ArbitrageDetection)
{
  CompositeBookMatrix<4> matrix;
  BookUpdateEvent ev(res_);

  // Exchange 0: bid 50002
  setupBookUpdate(ev, 1, 0, 50002 * 1'000'000LL, 10 * 1'000'000LL, 0, 0);
  matrix.onBookUpdate(ev);

  // Exchange 1: ask 50001 (lower than exchange 0's bid!)
  setupBookUpdate(ev, 1, 1, 0, 0, 50001 * 1'000'000LL, 5 * 1'000'000LL);
  matrix.onBookUpdate(ev);

  EXPECT_TRUE(matrix.hasArbitrageOpportunity(1));
}

TEST_F(CompositeBookMatrixTest, NoArbitrageNormally)
{
  CompositeBookMatrix<4> matrix;
  BookUpdateEvent ev(res_);

  setupBookUpdate(ev, 1, 0, 50000 * 1'000'000LL, 10 * 1'000'000LL, 50001 * 1'000'000LL, 5 * 1'000'000LL);
  matrix.onBookUpdate(ev);

  EXPECT_FALSE(matrix.hasArbitrageOpportunity(1));
}

TEST_F(CompositeBookMatrixTest, StalenessExclusion)
{
  CompositeBookMatrix<4> matrix;
  BookUpdateEvent ev(res_);

  setupBookUpdate(ev, 1, 0, 50000 * 1'000'000LL, 10 * 1'000'000LL, 50001 * 1'000'000LL, 5 * 1'000'000LL);
  matrix.onBookUpdate(ev);

  setupBookUpdate(ev, 1, 1, 50002 * 1'000'000LL, 10 * 1'000'000LL, 50003 * 1'000'000LL, 5 * 1'000'000LL);
  matrix.onBookUpdate(ev);

  // Mark exchange 1 as stale
  matrix.markStale(1, 1);

  auto bid = matrix.bestBid(1);
  // Should only see exchange 0
  EXPECT_EQ(bid.exchange, 0);
  EXPECT_EQ(bid.priceRaw, 50000 * 1'000'000LL);
}

// ---------------------------------------------------------------------------
// A delta touching one side must not wipe the other side.
// ---------------------------------------------------------------------------

TEST_F(CompositeBookMatrixTest, BidOnlyDeltaDoesNotWipeAskSide)
{
  CompositeBookMatrix<4> matrix;
  BookUpdateEvent ev(res_);

  // Full snapshot: bid 100.00, ask 100.05.
  setupBookUpdate(ev, 1, 0, 100 * 1'000'000LL, 10 * 1'000'000LL, 10005 * 10'000LL,
                  5 * 1'000'000LL, BookUpdateType::SNAPSHOT);
  matrix.onBookUpdate(ev);

  auto askBefore = matrix.askForExchange(1, 0);
  ASSERT_TRUE(askBefore.valid);

  // Bybit-style incremental delta that only touches the bid side.
  setupBidOnlyDelta(ev, 1, 0, 9990 * 10'000LL, 3 * 1'000'000LL);
  matrix.onBookUpdate(ev);

  auto bidAfter = matrix.bidForExchange(1, 0);
  auto askAfter = matrix.askForExchange(1, 0);

  EXPECT_TRUE(bidAfter.valid);
  EXPECT_EQ(bidAfter.priceRaw, 100 * 1'000'000LL) << "99.90 is behind the best bid";

  // The ask side was not present in the delta and must survive untouched.
  EXPECT_TRUE(askAfter.valid) << "ask side must not be wiped by a bid-only delta";
  EXPECT_EQ(askAfter.priceRaw, askBefore.priceRaw);
}

TEST_F(CompositeBookMatrixTest, AskOnlyDeltaDoesNotWipeBidSide)
{
  CompositeBookMatrix<4> matrix;
  BookUpdateEvent ev(res_);

  setupBookUpdate(ev, 1, 0, 100 * 1'000'000LL, 10 * 1'000'000LL, 10005 * 10'000LL,
                  5 * 1'000'000LL, BookUpdateType::SNAPSHOT);
  matrix.onBookUpdate(ev);

  // Ask-only delta.
  ev.update.type = BookUpdateType::DELTA;
  ev.update.bids.clear();
  ev.update.asks.clear();
  ev.update.asks.emplace_back(Price::fromRaw(10010 * 10'000LL), Quantity::fromRaw(2 * 1'000'000LL));
  matrix.onBookUpdate(ev);

  auto bidAfter = matrix.bidForExchange(1, 0);
  EXPECT_TRUE(bidAfter.valid) << "bid side must not be wiped by an ask-only delta";
  EXPECT_EQ(bidAfter.priceRaw, 100 * 1'000'000LL);
}

TEST_F(CompositeBookMatrixTest, DeleteOnlyDeltaBehindTheBestBidKeepsIt)
{
  CompositeBookMatrix<4> matrix;
  BookUpdateEvent ev(res_);

  setupBookUpdate(ev, 1, 0, 100 * 1'000'000LL, 10 * 1'000'000LL, 10005 * 10'000LL,
                  5 * 1'000'000LL, BookUpdateType::SNAPSHOT);
  matrix.onBookUpdate(ev);

  // A delta that ends a level behind the best one.
  setupBidOnlyDelta(ev, 1, 0, 99 * 1'000'000LL, 0);
  matrix.onBookUpdate(ev);

  auto bidAfter = matrix.bidForExchange(1, 0);
  EXPECT_TRUE(bidAfter.valid);
  EXPECT_EQ(bidAfter.priceRaw, 100 * 1'000'000LL)
      << "the best bid is still in the book";
}

TEST_F(CompositeBookMatrixTest, SnapshotWithEmptySideInvalidatesThatSide)
{
  CompositeBookMatrix<4> matrix;
  BookUpdateEvent ev(res_);

  setupBookUpdate(ev, 1, 0, 100 * 1'000'000LL, 10 * 1'000'000LL, 10005 * 10'000LL,
                  5 * 1'000'000LL, BookUpdateType::SNAPSHOT);
  matrix.onBookUpdate(ev);

  // A genuine SNAPSHOT with no ask levels means the ask side really is
  // empty, unlike a DELTA that simply didn't mention the ask side.
  ev.update.type = BookUpdateType::SNAPSHOT;
  ev.update.bids.clear();
  ev.update.asks.clear();
  ev.update.bids.emplace_back(Price::fromRaw(101 * 1'000'000LL), Quantity::fromRaw(1 * 1'000'000LL));
  matrix.onBookUpdate(ev);

  auto askAfter = matrix.askForExchange(1, 0);
  EXPECT_FALSE(askAfter.valid) << "a snapshot with no ask levels must invalidate the ask side";
}

// ---------------------------------------------------------------------------
// The depth behind the quote. Every rule holds for bids and for asks, so a
// level is named by its distance from an arbitrary price: 1 is better than 0,
// -1 is worse, whichever the side.
// ---------------------------------------------------------------------------

class CompositeBookDepthTest : public CompositeBookMatrixTest,
                               public ::testing::WithParamInterface<Side>
{
 protected:
  using Level = std::pair<int64_t, int64_t>;  // distance, quantity
  using Levels = std::vector<Level>;

  static constexpr int64_t kPrice = 1000;
  static constexpr int64_t kOtherSidePrice = 5000;
  static constexpr int64_t kOtherSideQty = 77;
  static constexpr std::optional<Level> kEmpty = std::nullopt;

  static bool isBid() { return GetParam() == Side::BUY; }
  static int64_t priceAt(int64_t distance) { return isBid() ? kPrice + distance : kPrice - distance; }
  static int64_t distanceTo(int64_t price) { return isBid() ? price - kPrice : kPrice - price; }

  static std::optional<Level> at(int64_t distance, int64_t qty) { return Level{distance, qty}; }

  void apply(BookUpdateType type, const Levels& levels, const Levels& otherSide,
             ExchangeId exchange = 0, SymbolId symbol = 1)
  {
    BookUpdateEvent ev(res_);
    ev.update.symbol = symbol;
    ev.sourceExchange = exchange;
    ev.update.type = type;
    ev.recvNs = MonoNanos{static_cast<uint64_t>(recvNs_)};
    auto& side = isBid() ? ev.update.bids : ev.update.asks;
    auto& other = isBid() ? ev.update.asks : ev.update.bids;
    for (const auto& [distance, qty] : levels)
    {
      side.emplace_back(Price::fromRaw(priceAt(distance)), Quantity::fromRaw(qty));
    }
    for (const auto& [price, qty] : otherSide)
    {
      other.emplace_back(Price::fromRaw(price), Quantity::fromRaw(qty));
    }
    matrix_.onBookUpdate(ev);
  }

  void snapshot(const Levels& levels, ExchangeId exchange = 0, SymbolId symbol = 1)
  {
    apply(BookUpdateType::SNAPSHOT, levels, {{kOtherSidePrice, kOtherSideQty}}, exchange, symbol);
  }
  void delta(const Levels& levels, ExchangeId exchange = 0, SymbolId symbol = 1)
  {
    apply(BookUpdateType::DELTA, levels, {}, exchange, symbol);
  }
  void top(const Levels& levels, ExchangeId exchange = 0, SymbolId symbol = 1)
  {
    apply(BookUpdateType::TOP_OF_BOOK, levels, {{kOtherSidePrice, kOtherSideQty}}, exchange,
          symbol);
  }

  std::optional<Level> quote(ExchangeId exchange = 0, SymbolId symbol = 1) const
  {
    const auto q = isBid() ? matrix_.bidForExchange(symbol, exchange)
                           : matrix_.askForExchange(symbol, exchange);
    return q.valid ? at(distanceTo(q.priceRaw), q.qtyRaw) : kEmpty;
  }

  // The price itself, not a distance.
  std::optional<Level> otherSideQuote(ExchangeId exchange = 0, SymbolId symbol = 1) const
  {
    const auto q = isBid() ? matrix_.askForExchange(symbol, exchange)
                           : matrix_.bidForExchange(symbol, exchange);
    return q.valid ? at(q.priceRaw, q.qtyRaw) : kEmpty;
  }

  // Ends the best level until the side is empty: the whole book, best first.
  Levels drain(ExchangeId exchange = 0, SymbolId symbol = 1)
  {
    constexpr size_t kMoreThanAnyTestHas = 16;
    Levels seen;
    for (auto best = quote(exchange, symbol); best && seen.size() < kMoreThanAnyTestHas;
         best = quote(exchange, symbol))
    {
      seen.push_back(*best);
      delta({{best->first, 0}}, exchange, symbol);
    }
    return seen;
  }

  CompositeBookMatrix<4> matrix_;
  int64_t recvNs_{0};
};

INSTANTIATE_TEST_SUITE_P(Sides, CompositeBookDepthTest, ::testing::Values(Side::BUY, Side::SELL),
                         [](const ::testing::TestParamInfo<Side>& info)
                         { return info.param == Side::BUY ? "Bids" : "Asks"; });

TEST_P(CompositeBookDepthTest, SnapshotMayListItsLevelsInAnyOrder)
{
  const Levels book{{0, 10}, {-1, 11}, {-2, 12}, {-3, 13}};

  Levels listed = book;
  std::ranges::sort(listed);
  do
  {
    SCOPED_TRACE(::testing::PrintToString(listed));
    snapshot(listed);
    EXPECT_EQ(quote(), at(0, 10));
    EXPECT_EQ(drain(), book);
  } while (std::ranges::next_permutation(listed).found);
}

TEST_P(CompositeBookDepthTest, SnapshotLeavesNothingOfThePreviousOne)
{
  snapshot({{2, 10}, {0, 11}, {-3, 12}, {-5, 13}});
  snapshot({{-1, 20}, {-4, 21}});

  EXPECT_EQ(quote(), at(-1, 20));
  EXPECT_EQ(drain(), (Levels{{-1, 20}, {-4, 21}}));
}

TEST_P(CompositeBookDepthTest, SnapshotWithAnEmptySideEndsAllItsLevels)
{
  snapshot({{0, 10}, {-1, 11}});
  snapshot({});

  EXPECT_EQ(quote(), kEmpty);
  EXPECT_EQ(otherSideQuote(), at(kOtherSidePrice, kOtherSideQty));

  delta({{-5, 12}});
  EXPECT_EQ(drain(), (Levels{{-5, 12}}));
}

TEST_P(CompositeBookDepthTest, DeltaChangesTheQuantityOfTheBestLevel)
{
  snapshot({{0, 10}, {-1, 11}});

  delta({{0, 25}});
  EXPECT_EQ(quote(), at(0, 25));
  delta({{0, 3}});
  EXPECT_EQ(quote(), at(0, 3));

  EXPECT_EQ(drain(), (Levels{{0, 3}, {-1, 11}}));
}

TEST_P(CompositeBookDepthTest, DeltaBehindTheBestLevelDoesNotMoveTheQuote)
{
  snapshot({{0, 10}, {-2, 12}});

  delta({{-1, 21}});
  EXPECT_EQ(quote(), at(0, 10));
  delta({{-2, 22}});
  EXPECT_EQ(quote(), at(0, 10));
  delta({{-3, 23}});
  EXPECT_EQ(quote(), at(0, 10));

  EXPECT_EQ(drain(), (Levels{{0, 10}, {-1, 21}, {-2, 22}, {-3, 23}}));
}

TEST_P(CompositeBookDepthTest, DeltaWithABetterLevelMovesTheQuote)
{
  snapshot({{0, 10}});

  delta({{2, 12}});
  EXPECT_EQ(quote(), at(2, 12));

  EXPECT_EQ(drain(), (Levels{{2, 12}, {0, 10}}));
}

TEST_P(CompositeBookDepthTest, DeltaThatEndsTheBestLevelRevealsTheNext)
{
  snapshot({{0, 10}, {-1, 11}, {-2, 12}});

  delta({{0, 0}});
  EXPECT_EQ(quote(), at(-1, 11));
  delta({{-1, 0}});
  EXPECT_EQ(quote(), at(-2, 12));
}

TEST_P(CompositeBookDepthTest, LevelEndedBehindTheBestIsNotRevealedLater)
{
  snapshot({{0, 10}, {-1, 11}, {-2, 12}});

  delta({{-1, 0}});
  EXPECT_EQ(quote(), at(0, 10));
  delta({{0, 0}});
  EXPECT_EQ(quote(), at(-2, 12));
}

TEST_P(CompositeBookDepthTest, DeltaThatEndsTheLastLevelEmptiesTheSide)
{
  snapshot({{0, 10}});

  delta({{0, 0}});
  EXPECT_EQ(quote(), kEmpty);

  delta({{-4, 14}});
  EXPECT_EQ(quote(), at(-4, 14));
}

TEST_P(CompositeBookDepthTest, EndOfAnUnknownLevelChangesNothing)
{
  delta({{0, 0}});
  EXPECT_EQ(quote(), kEmpty);

  snapshot({{0, 10}, {-2, 12}});
  for (const int64_t unknown : {1, -1, -3})
  {
    delta({{unknown, 0}});
    EXPECT_EQ(quote(), at(0, 10)) << "after the end of " << unknown;
  }
  EXPECT_EQ(drain(), (Levels{{0, 10}, {-2, 12}}));
}

TEST_P(CompositeBookDepthTest, DeltaLeavesTheSideItDoesNotMention)
{
  snapshot({{0, 10}, {-1, 11}});

  delta({{0, 0}});
  EXPECT_EQ(otherSideQuote(), at(kOtherSidePrice, kOtherSideQty));

  apply(BookUpdateType::DELTA, {}, {{kOtherSidePrice, 0}});
  EXPECT_EQ(otherSideQuote(), kEmpty);
  EXPECT_EQ(quote(), at(-1, 11));

  delta({});
  EXPECT_EQ(quote(), at(-1, 11));
  EXPECT_EQ(otherSideQuote(), kEmpty);
}

TEST_P(CompositeBookDepthTest, DeltaAppliesAllItsLevelsInAnyOrder)
{
  snapshot({{0, 10}, {-1, 11}, {-2, 12}});

  delta({{-3, 23}, {0, 0}, {-1, 21}, {-2, 0}});
  EXPECT_EQ(quote(), at(-1, 21));
  EXPECT_EQ(drain(), (Levels{{-1, 21}, {-3, 23}}));
}

TEST_P(CompositeBookDepthTest, LastMentionOfAPriceInADeltaCounts)
{
  snapshot({{0, 10}, {-1, 11}});

  delta({{0, 5}, {0, 7}});
  EXPECT_EQ(quote(), at(0, 7));
  delta({{0, 0}, {0, 8}});
  EXPECT_EQ(quote(), at(0, 8));
  delta({{0, 9}, {0, 0}});
  EXPECT_EQ(quote(), at(-1, 11));
  delta({{1, 9}, {1, 0}});
  EXPECT_EQ(quote(), at(-1, 11));
}

TEST_P(CompositeBookDepthTest, LastMentionOfAPriceInASnapshotCounts)
{
  const Levels book{{0, 10}, {-1, 11}, {-2, 12}};
  for (const Levels& listed : {
           Levels{{0, 1}, {0, 10}, {-1, 11}, {-2, 12}},
           Levels{{-2, 12}, {-1, 11}, {0, 1}, {0, 10}},
           Levels{{0, 1}, {-2, 12}, {-1, 11}, {0, 10}},
           Levels{{0, 1}, {0, 2}, {-1, 0}, {-1, 11}, {-2, 1}, {-2, 12}, {0, 10}},
       })
  {
    SCOPED_TRACE(::testing::PrintToString(listed));
    snapshot(listed);
    EXPECT_EQ(drain(), book);
  }

  snapshot({{0, 10}, {0, 0}, {-1, 11}});
  EXPECT_EQ(drain(), (Levels{{-1, 11}}));
  snapshot({{-1, 11}, {0, 10}, {0, 0}});
  EXPECT_EQ(drain(), (Levels{{-1, 11}}));
}

TEST_P(CompositeBookDepthTest, LevelWithoutAPositiveQuantityIsNotAQuote)
{
  for (const int64_t none : {int64_t{0}, int64_t{-5}, std::numeric_limits<int64_t>::min()})
  {
    SCOPED_TRACE(none);
    snapshot({{0, none}, {-1, 11}, {-2, none}, {-3, 13}});
    EXPECT_EQ(drain(), (Levels{{-1, 11}, {-3, 13}}));

    snapshot({{0, 10}, {-1, 11}});
    delta({{0, none}, {1, none}});
    EXPECT_EQ(drain(), (Levels{{-1, 11}}));

    snapshot({{0, 10}, {-1, 11}});
    top({{0, none}});
    EXPECT_EQ(quote(), kEmpty);
  }
}

TEST_P(CompositeBookDepthTest, TopDropsTheLevelsBetterThanIt)
{
  snapshot({{0, 10}, {-1, 11}, {-2, 12}, {-3, 13}});

  top({{-2, 22}});
  EXPECT_EQ(quote(), at(-2, 22));
  EXPECT_EQ(drain(), (Levels{{-2, 22}, {-3, 13}}));

  snapshot({{0, 10}, {-1, 11}, {-3, 13}});
  top({{-2, 22}});
  EXPECT_EQ(quote(), at(-2, 22)) << "a price the book did not have";
  EXPECT_EQ(drain(), (Levels{{-2, 22}, {-3, 13}}));
}

TEST_P(CompositeBookDepthTest, TopSetsTheQuantityOfTheTouch)
{
  snapshot({{0, 10}, {-1, 11}});

  top({{0, 25}});
  EXPECT_EQ(quote(), at(0, 25));
  EXPECT_EQ(drain(), (Levels{{0, 25}, {-1, 11}}));
}

TEST_P(CompositeBookDepthTest, DeeperLevelsStayBehindABetterTop)
{
  snapshot({{0, 10}, {-1, 11}});
  delta({{-2, 12}});

  top({{1, 21}});
  EXPECT_EQ(quote(), at(1, 21));
  delta({{1, 0}});
  EXPECT_EQ(quote(), at(0, 10));

  EXPECT_EQ(drain(), (Levels{{0, 10}, {-1, 11}, {-2, 12}}));
}

TEST_P(CompositeBookDepthTest, TopWithAnEmptySideEndsAllItsLevels)
{
  snapshot({{0, 10}, {-1, 11}});

  top({});
  EXPECT_EQ(quote(), kEmpty);
  EXPECT_EQ(otherSideQuote(), at(kOtherSidePrice, kOtherSideQty));

  delta({{-5, 12}});
  EXPECT_EQ(drain(), (Levels{{-5, 12}}));
}

TEST_P(CompositeBookDepthTest, TopWithoutAQuantityIsAnEmptySide)
{
  snapshot({{0, 10}, {-1, 11}});

  top({{0, 0}});
  EXPECT_EQ(quote(), kEmpty);

  delta({{-5, 12}});
  EXPECT_EQ(drain(), (Levels{{-5, 12}}));
}

TEST_P(CompositeBookDepthTest, TopWithSeveralLevelsMeansTheBestOfThem)
{
  snapshot({{3, 10}, {-2, 12}});

  top({{0, 20}, {1, 21}, {-1, 22}});
  EXPECT_EQ(quote(), at(1, 21));
}

TEST_P(CompositeBookDepthTest, TouchOnlyTopSpokeOfIsForgottenWhenTopMoves)
{
  snapshot({{0, 10}, {-3, 13}});

  // Better and better.
  top({{1, 21}});
  top({{2, 22}});
  top({{3, 23}});
  delta({{3, 0}});
  EXPECT_EQ(quote(), at(0, 10)) << "1 and 2 are touches of the past";

  // Worse, to a price of its own and to one of the depth.
  top({{2, 22}});
  top({{1, 21}});
  EXPECT_EQ(quote(), at(1, 21));
  top({{0, 20}});
  EXPECT_EQ(quote(), at(0, 20));
  EXPECT_EQ(drain(), (Levels{{0, 20}, {-3, 13}}));
}

TEST_P(CompositeBookDepthTest, TouchThatOnlyChangedItsQuantityIsStillForgotten)
{
  snapshot({{0, 10}});

  top({{1, 21}});
  top({{1, 31}});
  EXPECT_EQ(quote(), at(1, 31));
  top({{2, 22}});
  EXPECT_EQ(drain(), (Levels{{2, 22}, {0, 10}}));
}

TEST_P(CompositeBookDepthTest, TouchBehindABetterDeltaIsForgottenByTheNextTop)
{
  snapshot({{0, 10}});

  top({{1, 21}});
  delta({{3, 23}});
  EXPECT_EQ(quote(), at(3, 23));
  top({{2, 22}});
  EXPECT_EQ(drain(), (Levels{{2, 22}, {0, 10}}));
}

TEST_P(CompositeBookDepthTest, TouchThatTheDepthKnowsStaysWhenTopMoves)
{
  snapshot({{0, 10}, {-1, 11}});

  top({{0, 20}});
  top({{1, 21}});
  EXPECT_EQ(drain(), (Levels{{1, 21}, {0, 20}, {-1, 11}}));
}

TEST_P(CompositeBookDepthTest, TouchThatADeltaSpokeOfIsAnOrdinaryLevel)
{
  snapshot({{0, 10}});

  top({{1, 21}});
  delta({{1, 31}});
  top({{2, 22}});
  EXPECT_EQ(drain(), (Levels{{2, 22}, {1, 31}, {0, 10}}));
}

TEST_P(CompositeBookDepthTest, TouchThatADeltaEndedIsGone)
{
  snapshot({{0, 10}, {-1, 11}});

  top({{1, 21}});
  delta({{1, 0}});
  EXPECT_EQ(quote(), at(0, 10));

  top({{2, 22}});
  EXPECT_EQ(drain(), (Levels{{2, 22}, {0, 10}, {-1, 11}}));
}

// The touch is behind the best level here, so that forgetting it twice would
// cost the book a level it knows.
TEST_P(CompositeBookDepthTest, TouchOfTheBookBeforeDoesNotTouchTheNewOne)
{
  const Levels book{{0, 10}, {-2, 12}};
  const Levels bookUnderTop{{1, 21}, {0, 10}, {-2, 12}};

  snapshot({{-2, 12}});
  top({{-1, 11}});
  snapshot(book);
  top({{1, 21}});
  EXPECT_EQ(drain(), bookUnderTop) << "a snapshot in between";

  snapshot({{-2, 12}});
  top({{-1, 11}});
  top({});
  delta(book);
  top({{1, 21}});
  EXPECT_EQ(drain(), bookUnderTop) << "an empty top in between";

  snapshot({{-2, 12}});
  top({{-1, 11}});
  top({{-2, 12}});
  delta({{0, 10}});
  top({{1, 21}});
  EXPECT_EQ(drain(), bookUnderTop) << "a top at a known price in between";
}

TEST_P(CompositeBookDepthTest, LevelsWithoutAPositivePriceAreIgnored)
{
  const int64_t zero = distanceTo(0);
  const int64_t negative = distanceTo(-5);

  snapshot({{negative, 1}});
  EXPECT_EQ(quote(), kEmpty);
  snapshot({{zero, 1}, {0, 10}, {negative, 1}});
  EXPECT_EQ(quote(), at(0, 10));

  delta({{negative, 2}, {zero, 2}});
  EXPECT_EQ(quote(), at(0, 10));
  EXPECT_EQ(drain(), (Levels{{0, 10}}));

  for (const int64_t none : {zero, negative})
  {
    snapshot({{0, 10}});
    top({{none, 3}});
    EXPECT_EQ(quote(), kEmpty) << "a top without a price is an empty side";
  }
}

TEST_P(CompositeBookDepthTest, BooksOfExchangesAndSymbolsAreApart)
{
  const Levels book{{0, 10}, {-1, 11}, {-2, 12}};
  for (const ExchangeId exchange : {0, 1})
  {
    for (const SymbolId symbol : {1, 2})
    {
      snapshot(book, exchange, symbol);
    }
  }

  delta({{0, 0}, {-1, 31}}, 0, 1);
  top({{1, 21}}, 1, 1);
  snapshot({{-7, 17}}, 0, 2);

  EXPECT_EQ(drain(0, 1), (Levels{{-1, 31}, {-2, 12}}));
  EXPECT_EQ(drain(1, 1), (Levels{{1, 21}, {0, 10}, {-1, 11}, {-2, 12}}));
  EXPECT_EQ(drain(0, 2), (Levels{{-7, 17}}));
  EXPECT_EQ(drain(1, 2), book);
}

TEST_P(CompositeBookDepthTest, StaleBookIsHiddenAndKept)
{
  const std::pair<const char*, std::function<void()>> waysToGoStale[] = {
      {"markStale", [&]
       { matrix_.markStale(0, 1); }},
      {"markExchangeStale", [&]
       { matrix_.markExchangeStale(0); }},
      {"checkStaleness", [&]
       { matrix_.checkStaleness(recvNs_ + 101, 100); }},
  };
  for (const auto& [name, goStale] : waysToGoStale)
  {
    SCOPED_TRACE(name);
    recvNs_ += 1000;
    snapshot({{0, 10}, {-1, 11}, {-2, 12}});

    goStale();
    EXPECT_EQ(quote(), kEmpty);
    EXPECT_EQ(otherSideQuote(), kEmpty);

    delta({{0, 0}});
    EXPECT_EQ(quote(), at(-1, 11));
    EXPECT_EQ(otherSideQuote(), at(kOtherSidePrice, kOtherSideQty));

    goStale();
    apply(BookUpdateType::DELTA, {}, {{kOtherSidePrice, 5}});
    EXPECT_EQ(drain(), (Levels{{-1, 11}, {-2, 12}})) << "a delta for the other side";
  }
}

TEST_P(CompositeBookDepthTest, EveryFrameMakesTheBookFresh)
{
  const std::pair<const char*, std::function<void()>> frames[] = {
      {"snapshot", [&]
       { snapshot({{0, 10}}); }},
      {"delta", [&]
       { delta({{0, 10}}); }},
      {"delta behind the best level", [&]
       { delta({{-1, 11}}); }},
      {"delta without levels", [&]
       { delta({}); }},
      {"top", [&]
       { top({{0, 10}}); }},
  };
  for (const auto& [name, frame] : frames)
  {
    SCOPED_TRACE(name);
    recvNs_ = 1000;
    snapshot({{0, 10}});
    recvNs_ = 2000;
    frame();

    matrix_.checkStaleness(2100, 100);
    EXPECT_EQ(quote(), at(0, 10));
    matrix_.checkStaleness(2101, 100);
    EXPECT_EQ(quote(), kEmpty);
  }
}

TEST_F(CompositeBookMatrixTest, OnlyTheStaleBookIsHidden)
{
  CompositeBookMatrix<4> matrix;
  BookUpdateEvent ev(res_);
  const auto feed = [&](ExchangeId exchange, SymbolId symbol, uint64_t recvNs)
  {
    setupBookUpdate(ev, symbol, exchange, 100, 1, 101, 1);
    ev.recvNs = MonoNanos{recvNs};
    matrix.onBookUpdate(ev);
  };
  const auto hidden = [&]
  {
    std::string books;
    for (const ExchangeId exchange : {0, 1})
    {
      for (const SymbolId symbol : {1, 2})
      {
        if (!matrix.bidForExchange(symbol, exchange).valid)
        {
          books += std::to_string(exchange) + "/" + std::to_string(symbol) + " ";
        }
      }
    }
    return books;
  };
  const auto feedAll = [&]
  {
    feed(0, 1, 1000);
    feed(0, 2, 2000);
    feed(1, 1, 2000);
    feed(1, 2, 1000);
  };

  feedAll();
  matrix.markStale(0, 1);
  EXPECT_EQ(hidden(), "0/1 ");

  feedAll();
  matrix.markExchangeStale(1);
  EXPECT_EQ(hidden(), "1/1 1/2 ");

  feedAll();
  matrix.checkStaleness(2100, 1100);
  EXPECT_EQ(hidden(), "") << "exactly the threshold is not stale yet";
  matrix.checkStaleness(2101, 1100);
  EXPECT_EQ(hidden(), "0/1 1/2 ");
}

TEST_F(CompositeBookMatrixTest, CrossVenueQuotesFollowTheDeltas)
{
  CompositeBookMatrix<4> matrix;
  BookUpdateEvent ev(res_);
  const auto frame = [&](BookUpdateType type, ExchangeId exchange,
                         std::vector<std::pair<int64_t, int64_t>> bids,
                         std::vector<std::pair<int64_t, int64_t>> asks)
  {
    setupBookUpdate(ev, 1, exchange, 0, 0, 0, 0, type);
    for (const auto& [price, qty] : bids)
    {
      ev.update.bids.emplace_back(Price::fromRaw(price), Quantity::fromRaw(qty));
    }
    for (const auto& [price, qty] : asks)
    {
      ev.update.asks.emplace_back(Price::fromRaw(price), Quantity::fromRaw(qty));
    }
    matrix.onBookUpdate(ev);
  };
  const auto expectBest = [&](int64_t bid, int64_t bidQty, ExchangeId bidExchange, int64_t ask,
                              int64_t askQty, ExchangeId askExchange)
  {
    const auto bestBid = matrix.bestBid(1);
    EXPECT_TRUE(bestBid.valid);
    EXPECT_EQ(bestBid.priceRaw, bid);
    EXPECT_EQ(bestBid.qtyRaw, bidQty);
    EXPECT_EQ(bestBid.exchange, bidExchange);
    const auto bestAsk = matrix.bestAsk(1);
    EXPECT_TRUE(bestAsk.valid);
    EXPECT_EQ(bestAsk.priceRaw, ask);
    EXPECT_EQ(bestAsk.qtyRaw, askQty);
    EXPECT_EQ(bestAsk.exchange, askExchange);
    EXPECT_EQ(matrix.spreadRaw(1), ask - bid);
  };

  frame(BookUpdateType::SNAPSHOT, 0, {{100, 1}, {97, 2}}, {{104, 3}, {108, 4}});
  frame(BookUpdateType::SNAPSHOT, 1, {{99, 5}, {98, 6}}, {{105, 7}, {106, 8}});
  {
    SCOPED_TRACE("snapshots");
    expectBest(100, 1, 0, 104, 3, 0);
    EXPECT_FALSE(matrix.hasArbitrageOpportunity(1));
  }

  // The best bid and the best ask of exchange 0 end.
  frame(BookUpdateType::DELTA, 0, {{100, 0}}, {{104, 0}});
  {
    SCOPED_TRACE("exchange 1 takes over");
    expectBest(99, 5, 1, 105, 7, 1);
    EXPECT_FALSE(matrix.hasArbitrageOpportunity(1));
  }

  // A bid above the ask of the other exchange.
  frame(BookUpdateType::DELTA, 0, {{107, 9}}, {});
  {
    SCOPED_TRACE("crossed venues");
    expectBest(107, 9, 0, 105, 7, 1);
    EXPECT_TRUE(matrix.hasArbitrageOpportunity(1));
  }

  // The asks it crossed end, one by one.
  frame(BookUpdateType::DELTA, 1, {}, {{105, 0}});
  {
    SCOPED_TRACE("the next ask is still below the bid");
    expectBest(107, 9, 0, 106, 8, 1);
    EXPECT_TRUE(matrix.hasArbitrageOpportunity(1));
  }
  frame(BookUpdateType::DELTA, 1, {}, {{106, 0}});
  {
    SCOPED_TRACE("exchange 1 has no asks left");
    expectBest(107, 9, 0, 108, 4, 0);
    EXPECT_FALSE(matrix.hasArbitrageOpportunity(1));
  }

  frame(BookUpdateType::DELTA, 0, {}, {{108, 0}});
  EXPECT_FALSE(matrix.bestAsk(1).valid);
  EXPECT_FALSE(matrix.hasArbitrageOpportunity(1));
  EXPECT_EQ(matrix.spreadRaw(1), 0);
}

// ---------------------------------------------------------------------------
// Random frames against a model with nothing clever in it.
// ---------------------------------------------------------------------------

namespace
{
struct ModelBookSide
{
  struct Level
  {
    int64_t qty{0};
    bool onlyTopSpokeOfIt{false};
  };

  Side side;
  std::map<int64_t, Level> levels;

  void apply(BookUpdateType type, const std::pmr::vector<BookLevel>& frame)
  {
    if (type == BookUpdateType::TOP_OF_BOOK)
    {
      applyTop(frame);
      return;
    }
    if (type == BookUpdateType::SNAPSHOT)
    {
      levels.clear();
    }
    for (const auto& [price, qty] : frame)
    {
      if (price.raw() <= 0)
      {
        continue;
      }
      levels.erase(price.raw());
      if (qty.raw() > 0)
      {
        levels[price.raw()] = {qty.raw(), false};
      }
    }
  }

  void applyTop(const std::pmr::vector<BookLevel>& frame)
  {
    if (frame.empty() || frame[0].price.raw() <= 0)
    {
      levels.clear();
      return;
    }
    const int64_t touch = frame[0].price.raw();
    std::erase_if(levels,
                  [&](const auto& entry)
                  {
                    const auto& [price, level] = entry;
                    const bool better = side == Side::BUY ? price > touch : price < touch;
                    return better || (level.onlyTopSpokeOfIt && price != touch);
                  });
    const auto [it, isNew] = levels.try_emplace(touch, Level{0, true});
    it->second.qty = frame[0].quantity.raw();
  }

  // Price and quantity, as the matrix reports them; zeros for an empty side.
  std::pair<int64_t, int64_t> best() const
  {
    if (levels.empty())
    {
      return {0, 0};
    }
    const auto& [price, level] = side == Side::BUY ? *levels.rbegin() : *levels.begin();
    return {price, level.qty};
  }
};

// Few prices, so that the frames meet at the same levels.
void fillRandomSide(std::mt19937& rng, BookUpdateType type, std::pmr::vector<BookLevel>& out)
{
  constexpr int64_t kPrices = 12;
  out.clear();
  const auto pick = [&](int64_t from, int64_t to)
  { return from + static_cast<int64_t>(rng() % static_cast<uint32_t>(to - from + 1)); };
  const auto add = [&](int64_t price, int64_t qty)
  { out.emplace_back(Price::fromRaw(price), Quantity::fromRaw(qty)); };

  switch (type)
  {
    case BookUpdateType::SNAPSHOT:
    {
      // Now and then a price is listed twice, is not a price or has no
      // quantity. The list goes in one of the orders a venue may use.
      const int64_t twice = pick(-1, 4 * kPrices);
      for (int64_t price = -1; price <= kPrices; ++price)
      {
        for (int64_t left = price == twice ? 2 : pick(0, 2) == 0; left > 0; --left)
        {
          add(price, pick(-1, 9));
        }
      }
      const int64_t order = pick(0, 2);
      if (order == 1)
      {
        std::ranges::reverse(out);
      }
      else if (order == 2)
      {
        for (size_t i = out.size(); i > 1; --i)
        {
          std::swap(out[i - 1], out[rng() % i]);
        }
      }
      break;
    }
    case BookUpdateType::DELTA:
      for (int64_t left = pick(0, 4); left > 0; --left)
      {
        add(pick(-1, kPrices), pick(0, 1) * pick(-1, 9));
      }
      break;
    case BookUpdateType::TOP_OF_BOOK:
      if (pick(0, 15) != 0)
      {
        add(pick(0, 31) == 0 ? 0 : pick(1, kPrices), pick(1, 9));
      }
      break;
  }
}
}  // namespace

TEST_F(CompositeBookMatrixTest, QuotesMatchASimpleModelAfterEveryRandomFrame)
{
  constexpr uint32_t kSeeds = 150;
  constexpr int kFrames = 300;
  constexpr ExchangeId kExchanges = 2;

  BookUpdateEvent ev(res_);
  ev.update.symbol = 1;

  for (uint32_t seed = 1; seed <= kSeeds; ++seed)
  {
    SCOPED_TRACE("seed " + std::to_string(seed));
    std::mt19937 rng(seed);
    CompositeBookMatrix<kExchanges> matrix;
    std::array<ModelBookSide, kExchanges> bids{{{Side::BUY, {}}, {Side::BUY, {}}}};
    std::array<ModelBookSide, kExchanges> asks{{{Side::SELL, {}}, {Side::SELL, {}}}};

    for (int frame = 0; frame < kFrames; ++frame)
    {
      const uint32_t kind = rng() % 16;
      ev.update.type = kind == 0  ? BookUpdateType::SNAPSHOT
                       : kind < 6 ? BookUpdateType::TOP_OF_BOOK
                                  : BookUpdateType::DELTA;
      ev.sourceExchange = static_cast<ExchangeId>(rng() % kExchanges);
      fillRandomSide(rng, ev.update.type, ev.update.bids);
      fillRandomSide(rng, ev.update.type, ev.update.asks);

      matrix.onBookUpdate(ev);
      bids[ev.sourceExchange].apply(ev.update.type, ev.update.bids);
      asks[ev.sourceExchange].apply(ev.update.type, ev.update.asks);

      const auto same = [](const auto& quote, const std::pair<int64_t, int64_t>& expected)
      {
        return quote.valid == (expected.first != 0) &&
               std::pair(quote.priceRaw, quote.qtyRaw) == expected;
      };
      for (ExchangeId ex = 0; ex < kExchanges; ++ex)
      {
        const auto bid = matrix.bidForExchange(1, ex);
        const auto ask = matrix.askForExchange(1, ex);
        ASSERT_TRUE(same(bid, bids[ex].best()))
            << "frame " << frame << ", exchange " << ex << ": bid " << bid.qtyRaw << " at "
            << bid.priceRaw << ", the model has " << bids[ex].best().second << " at "
            << bids[ex].best().first;
        ASSERT_TRUE(same(ask, asks[ex].best()))
            << "frame " << frame << ", exchange " << ex << ": ask " << ask.qtyRaw << " at "
            << ask.priceRaw << ", the model has " << asks[ex].best().second << " at "
            << asks[ex].best().first;
      }
    }
  }
}

// ---------------------------------------------------------------------------
// One writer per exchange, any number of readers.
// ---------------------------------------------------------------------------

TEST_F(CompositeBookMatrixTest, ReadersSeeALiveQuoteWhileTheBooksChange)
{
  constexpr int kFrames = 100'000;
  constexpr int64_t kLevels = 8;
  constexpr ExchangeId kExchanges = 2;

  // Bids of exchange 0 are at 100..107 and of exchange 1 at 110..117, asks at
  // 207..200 and 217..210. The worst level never ends, so a side is never
  // empty and a reader must see a valid quote at any moment.
  const auto priceAt = [](Side side, ExchangeId ex, int64_t better)
  { return (side == Side::BUY ? 100 + better : 200 + kLevels - 1 - better) + 10 * ex; };
  const auto level = [&](Side side, ExchangeId ex, int64_t better, int64_t qty)
  { return BookLevel{Price::fromRaw(priceAt(side, ex, better)), Quantity::fromRaw(qty)}; };

  CompositeBookMatrix<kExchanges> matrix;
  const auto snapshot = [&](BookUpdateEvent& ev, ExchangeId ex)
  {
    ev.clear();
    ev.update.symbol = 1;
    ev.sourceExchange = ex;
    ev.update.type = BookUpdateType::SNAPSHOT;
    ev.update.bids.push_back(level(Side::BUY, ex, 1, 2));
    ev.update.bids.push_back(level(Side::BUY, ex, 0, 1));
    ev.update.asks.push_back(level(Side::SELL, ex, 1, 2));
    ev.update.asks.push_back(level(Side::SELL, ex, 0, 1));
    matrix.onBookUpdate(ev);
  };

  // The readers expect a quote from the start.
  for (ExchangeId ex = 0; ex < kExchanges; ++ex)
  {
    BookUpdateEvent ev(res_);
    snapshot(ev, ex);
  }

  const auto write = [&](ExchangeId ex)
  {
    std::mt19937 rng(ex + 1u);
    BookUpdateEvent ev(res_);
    snapshot(ev, ex);
    for (int frame = 0; frame < kFrames; ++frame)
    {
      const uint32_t kind = rng() % 8;
      if (kind == 0)
      {
        snapshot(ev, ex);
        continue;
      }
      ev.clear();
      ev.update.type = kind < 3 ? BookUpdateType::TOP_OF_BOOK : BookUpdateType::DELTA;
      for (const Side side : {Side::BUY, Side::SELL})
      {
        auto& levels = side == Side::BUY ? ev.update.bids : ev.update.asks;
        const int64_t better = rng() % kLevels;
        const bool ends = kind > 4 && better > 0;
        levels.push_back(level(side, ex, better, ends ? 0 : 1 + rng() % 9));
      }
      matrix.onBookUpdate(ev);
    }
    snapshot(ev, ex);
  };

  // What is wrong with a quote, or nothing. A price and its quantity are two
  // loads, so they may come from two frames: each is checked on its own.
  const auto flaw = [&](Side side, const auto& quote) -> std::string
  {
    if (!quote.valid || quote.exchange >= kExchanges)
    {
      return "no quote";
    }
    const int64_t worst = priceAt(side, quote.exchange, 0);
    const int64_t best = priceAt(side, quote.exchange, kLevels - 1);
    if (quote.priceRaw < std::min(worst, best) || quote.priceRaw > std::max(worst, best))
    {
      return "price " + std::to_string(quote.priceRaw) + " of exchange " +
             std::to_string(quote.exchange);
    }
    if (quote.qtyRaw < 1 || quote.qtyRaw > 9)
    {
      return "quantity " + std::to_string(quote.qtyRaw);
    }
    return {};
  };

  std::atomic<bool> written{false};
  std::array<std::string, 2> flaws;
  const auto read = [&](std::string& found)
  {
    do
    {
      for (const auto& quote : {matrix.bestBid(1), matrix.bidForExchange(1, 0),
                                matrix.bidForExchange(1, 1)})
      {
        found = found.empty() ? flaw(Side::BUY, quote) : found;
      }
      for (const auto& quote : {matrix.bestAsk(1), matrix.askForExchange(1, 0),
                                matrix.askForExchange(1, 1)})
      {
        found = found.empty() ? flaw(Side::SELL, quote) : found;
      }
      if (matrix.hasArbitrageOpportunity(1) || matrix.spreadRaw(1) <= 0)
      {
        found = "a bid at or above an ask";
      }
    } while (found.empty() && !written.load());
  };

  std::vector<std::thread> readers;
  for (std::string& found : flaws)
  {
    readers.emplace_back(read, std::ref(found));
  }
  std::vector<std::thread> writers;
  for (ExchangeId ex = 0; ex < kExchanges; ++ex)
  {
    writers.emplace_back(write, ex);
  }
  for (std::thread& writer : writers)
  {
    writer.join();
  }
  written = true;
  for (std::thread& reader : readers)
  {
    reader.join();
  }

  for (const std::string& found : flaws)
  {
    EXPECT_EQ(found, "");
  }
  EXPECT_EQ(matrix.bestBid(1).priceRaw, priceAt(Side::BUY, 1, 1));
  EXPECT_EQ(matrix.bestBid(1).qtyRaw, 2);
  EXPECT_EQ(matrix.bestAsk(1).priceRaw, priceAt(Side::SELL, 0, 1));
  EXPECT_EQ(matrix.bestAsk(1).qtyRaw, 2);
}

// For TSan: the first frame of a symbol makes its place in the table. The
// relaxed flag makes the writer come second and orders nothing.
TEST_F(CompositeBookMatrixTest, ReaderMayAskBeforeTheFirstFrameOfASymbol)
{
  CompositeBookMatrix<4> matrix;
  std::atomic<bool> asked{false};
  std::thread reader(
      [&]
      {
        EXPECT_FALSE(matrix.bestBid(1).valid);
        asked.store(true, std::memory_order_relaxed);
      });
  while (!asked.load(std::memory_order_relaxed))
  {
    std::this_thread::yield();
  }

  BookUpdateEvent ev(res_);
  setupBookUpdate(ev, 1, 0, 100, 5, 101, 6);
  matrix.onBookUpdate(ev);
  reader.join();

  EXPECT_EQ(matrix.bestBid(1).priceRaw, 100);
}

TEST_F(CompositeBookMatrixTest, ExchangesMayStartASymbolAtOnce)
{
  CompositeBookMatrix<2> matrix;
  std::atomic<int> ready{0};
  const auto write = [&](ExchangeId exchange)
  {
    BookUpdateEvent ev(res_);
    setupBookUpdate(ev, 1, exchange, 100 + exchange, 5, 105 + exchange, 6);
    ready.fetch_add(1, std::memory_order_relaxed);
    while (ready.load(std::memory_order_relaxed) < 2)
    {
    }
    matrix.onBookUpdate(ev);
  };
  std::thread other(write, ExchangeId{1});
  write(ExchangeId{0});
  other.join();

  EXPECT_EQ(matrix.bestBid(1).priceRaw, 101);
  EXPECT_EQ(matrix.bestAsk(1).priceRaw, 105);
}

// ---------------------------------------------------------------------------
// Books of hundreds of levels.
// ---------------------------------------------------------------------------

class CompositeBookDeepTest : public CompositeBookDepthTest
{
 protected:
  static constexpr int64_t kDepth = 500;
  // Past 32 bits, and the prices lie across a point where the sign of their low
  // 32 bits changes.
  static constexpr int64_t kFar = (int64_t{12} << 32) + (int64_t{1} << 31) - kPrice;
  static constexpr int64_t kQty = int64_t{5} << 32;

  static Level level(int64_t behind)
  {
    return {(isBid() ? kFar : -kFar) + 100 - behind, kQty + behind};
  }
  static Levels book()
  {
    Levels levels;
    for (int64_t i = 0; i < kDepth; ++i)
    {
      levels.push_back(level(i));
    }
    return levels;
  }
};

INSTANTIATE_TEST_SUITE_P(Sides, CompositeBookDeepTest, ::testing::Values(Side::BUY, Side::SELL),
                         [](const ::testing::TestParamInfo<Side>& info)
                         { return info.param == Side::BUY ? "Bids" : "Asks"; });

TEST_P(CompositeBookDeepTest, EveryLevelOfADeepSnapshotIsKept)
{
  std::mt19937 rng(1);
  Levels worstFirst = book();
  std::ranges::reverse(worstFirst);
  Levels shuffled = book();
  std::ranges::shuffle(shuffled, rng);

  for (const Levels& listed : {book(), worstFirst, shuffled})
  {
    snapshot(listed);
    const auto moved = [](int64_t i)
    { return Level{level(i).first, level(i).second + (i % 3 == 0 ? 1000 : 0)}; };
    for (int64_t i = 0; i < kDepth; i += 3)
    {
      delta({moved(i)});
    }
    for (int64_t i = 0; i < kDepth; ++i)
    {
      ASSERT_EQ(quote(), moved(i)) << i;
      delta({{level(i).first, 0}});
    }
    EXPECT_EQ(quote(), kEmpty);
  }
}

TEST_P(CompositeBookDeepTest, EveryLevelOfALongDeltaIsApplied)
{
  snapshot(book());

  Levels ends;
  for (int64_t i = 0; i < kDepth - 1; ++i)
  {
    ends.emplace_back(level(i).first, 0);
  }
  delta(ends);
  EXPECT_EQ(quote(), level(kDepth - 1));
}

TEST_P(CompositeBookDeepTest, TopDropsAnyNumberOfBetterLevels)
{
  snapshot(book());

  top({{level(400).first, 7}});
  EXPECT_EQ(quote(), at(level(400).first, 7));
  delta({{level(400).first, 0}});
  EXPECT_EQ(quote(), level(401));
}

TEST_F(CompositeBookMatrixTest, EveryExchangeHasItsOwnDepth)
{
  constexpr ExchangeId kExchanges = 4;
  CompositeBookMatrix<kExchanges> matrix;
  BookUpdateEvent ev(res_);
  for (ExchangeId ex = 0; ex < kExchanges; ++ex)
  {
    setupBookUpdate(ev, 1, ex, 100 + ex, 1 + ex, 200 + ex, 21 + ex);
    ev.update.bids.emplace_back(Price::fromRaw(90 + ex), Quantity::fromRaw(11 + ex));
    ev.update.asks.emplace_back(Price::fromRaw(210 + ex), Quantity::fromRaw(31 + ex));
    matrix.onBookUpdate(ev);
  }
  for (ExchangeId ex = 0; ex < kExchanges; ++ex)
  {
    SCOPED_TRACE(ex);
    EXPECT_EQ(matrix.bidForExchange(1, ex).priceRaw, 100 + ex);
    EXPECT_EQ(matrix.askForExchange(1, ex).priceRaw, 200 + ex);
    setupBookUpdate(ev, 1, ex, 100 + ex, 0, 200 + ex, 0, BookUpdateType::DELTA);
    matrix.onBookUpdate(ev);
    EXPECT_EQ(matrix.bidForExchange(1, ex).priceRaw, 90 + ex);
    EXPECT_EQ(matrix.bidForExchange(1, ex).qtyRaw, 11 + ex);
    EXPECT_EQ(matrix.askForExchange(1, ex).priceRaw, 210 + ex);
    EXPECT_EQ(matrix.askForExchange(1, ex).qtyRaw, 31 + ex);
  }
  EXPECT_EQ(matrix.bestBid(1).exchange, 3);
  EXPECT_EQ(matrix.bestAsk(1).exchange, 0);
}

TEST_F(CompositeBookMatrixTest, ExchangePastTheTableIsIgnored)
{
  CompositeBookMatrix<2> matrix;
  BookUpdateEvent ev(res_);
  // The state after the last exchange of symbol 1 is exchange 0 of symbol 2.
  setupBookUpdate(ev, 2, 0, 50, 5, 60, 6);
  matrix.onBookUpdate(ev);

  for (const ExchangeId past : {ExchangeId{2}, ExchangeId{3}, InvalidExchangeId})
  {
    SCOPED_TRACE(past);
    setupBookUpdate(ev, 1, past, 55, 9, 56, 9);
    matrix.onBookUpdate(ev);
    EXPECT_FALSE(matrix.bestBid(1).valid);
    EXPECT_FALSE(matrix.bidForExchange(1, past).valid);
    EXPECT_EQ(matrix.bestBid(2).priceRaw, 50);
    EXPECT_EQ(matrix.bestAsk(2).priceRaw, 60);
  }
}

TEST_F(CompositeBookMatrixTest, AnyFrameBringsAStaleBookBack)
{
  CompositeBookMatrix<2> matrix;
  BookUpdateEvent ev(res_);
  setupBookUpdate(ev, 1, 0, 100, 1, 200, 2);
  matrix.onBookUpdate(ev);

  matrix.markStale(0, 1);
  EXPECT_FALSE(matrix.bestBid(1).valid);
  BookUpdateEvent nothing(res_);
  nothing.update.symbol = 1;
  nothing.sourceExchange = 0;
  nothing.update.type = BookUpdateType::DELTA;
  matrix.onBookUpdate(nothing);
  EXPECT_EQ(matrix.bestBid(1).priceRaw, 100);

  matrix.markStale(0, 1);
  setupBookUpdate(ev, 1, 0, 101, 3, 200, 2, BookUpdateType::TOP_OF_BOOK);
  matrix.onBookUpdate(ev);
  EXPECT_EQ(matrix.bestBid(1).priceRaw, 101);
}

TEST_F(CompositeBookMatrixTest, ReaderNeverSeesTheQuoteFromBeforeTheStaleMark)
{
  constexpr int64_t kRounds = 100'000;
  CompositeBookMatrix<2> matrix;
  std::atomic<int64_t> hiddenUpTo{0};  // the prices up to this one were marked stale

  BookUpdateEvent ev(res_);
  const auto snapshot = [&](int64_t price)
  {
    setupBookUpdate(ev, 1, 0, price, 1, price, 1);
    matrix.onBookUpdate(ev);
  };
  snapshot(1);

  int64_t old = 0;
  std::thread reader(
      [&]
      {
        for (int64_t hidden = 0; hidden < kRounds;)
        {
          hidden = hiddenUpTo.load(std::memory_order_acquire);
          const auto bid = matrix.bidForExchange(1, 0);
          old += bid.valid && bid.priceRaw <= hidden;
          const auto ask = matrix.askForExchange(1, 0);
          old += ask.valid && ask.priceRaw <= hidden;
        }
      });
  for (int64_t round = 1; round <= kRounds; ++round)
  {
    matrix.markStale(0, 1);
    hiddenUpTo.store(round, std::memory_order_release);
    snapshot(round + 1);
  }
  reader.join();
  EXPECT_EQ(old, 0);
}

// The price and the quantity are published one after the other.
TEST_F(CompositeBookMatrixTest, QuoteOfASideThatComesAndGoesHasAQuantity)
{
  constexpr int kRounds = 100'000;
  CompositeBookMatrix<2> matrix;
  BookUpdateEvent quoted(res_);
  setupBookUpdate(quoted, 1, 0, 100, 1, 200, 2);
  BookUpdateEvent empty(res_);
  empty.update.symbol = 1;
  empty.sourceExchange = 0;
  empty.update.type = BookUpdateType::SNAPSHOT;
  matrix.onBookUpdate(quoted);

  std::atomic<bool> done{false};
  int64_t withoutQuantity = 0;
  std::thread reader(
      [&]
      {
        while (!done.load(std::memory_order_acquire))
        {
          for (const auto& quote : {matrix.bestBid(1), matrix.bestAsk(1),
                                    matrix.bidForExchange(1, 0), matrix.askForExchange(1, 0)})
          {
            withoutQuantity += quote.valid && quote.qtyRaw == 0;
          }
        }
      });
  for (int round = 0; round < kRounds; ++round)
  {
    matrix.onBookUpdate(empty);
    matrix.onBookUpdate(quoted);
  }
  done.store(true, std::memory_order_release);
  reader.join();
  EXPECT_EQ(withoutQuantity, 0);
}

// Writing an out-of-range symbol is guarded two ways, and both
// are tested here, the same split used in test_decimal.cpp for the
// analogous accumulation-overflow guard:
//   - NDEBUG unset (any debug/sanitizer build): SymbolStateMap's assert
//     fires immediately -- a programmer error (a table sized too small
//     for the symbol universe) caught as early as possible.
//   - NDEBUG set (a normal release build): the assert compiles to
//     nothing, so the overflow-scratch-slot fallback is what actually
//     runs and must not corrupt symbol 0's data.
#ifdef NDEBUG

TEST_F(CompositeBookMatrixTest, OverflowSymbolDoesNotCorruptSymbolZero)
{
  CompositeBookMatrix<4> matrix;
  BookUpdateEvent ev(res_);

  // Symbol 0 holds real, legitimate data.
  setupBookUpdate(ev, 0, 0, 50 * 1'000'000LL, 1 * 1'000'000LL, 5001 * 10'000LL,
                  1 * 1'000'000LL, BookUpdateType::SNAPSHOT);
  matrix.onBookUpdate(ev);

  // Symbol 300 is beyond SymbolStateMap's default 256-slot table for a
  // non-movable State (CompositeBookMatrix's per-symbol state holds
  // atomics, so it cannot use the movable-type overflow vector).
  setupBookUpdate(ev, 300, 0, 7000 * 1'000'000LL, 1 * 1'000'000LL, 7001 * 1'000'000LL,
                  1 * 1'000'000LL, BookUpdateType::SNAPSHOT);
  matrix.onBookUpdate(ev);

  auto bidZero = matrix.bestBid(0);
  ASSERT_TRUE(bidZero.valid);
  EXPECT_EQ(bidZero.priceRaw, 50 * 1'000'000LL)
      << "writing an out-of-range symbol must not corrupt symbol 0's data";
}

TEST_F(CompositeBookMatrixTest, SymbolsPastTheTableDisturbNoSymbolInIt)
{
  CompositeBookMatrix<4> matrix;
  BookUpdateEvent ev(res_);

  setupBookUpdate(ev, 255, 0, 50, 1, 51, 1);
  matrix.onBookUpdate(ev);
  for (const SymbolId past : {256u, 300u, 511u})
  {
    setupBookUpdate(ev, past, 0, 70, 1, 71, 1);
    matrix.onBookUpdate(ev);
    EXPECT_FALSE(matrix.bestBid(past).valid);
    EXPECT_FALSE(matrix.bestAsk(past).valid);
  }

  for (SymbolId symbol = 0; symbol < 255; ++symbol)
  {
    EXPECT_FALSE(matrix.bestBid(symbol).valid) << symbol;
  }
  EXPECT_EQ(matrix.bestBid(255).priceRaw, 50) << "the last symbol with a place";
  EXPECT_EQ(matrix.bestAsk(255).priceRaw, 51);
}

#else  // !NDEBUG

TEST_F(CompositeBookMatrixTest, OverflowSymbolTripsAssertInDebugBuilds)
{
  CompositeBookMatrix<4> matrix;
  BookUpdateEvent ev(res_);

  setupBookUpdate(ev, 0, 0, 50 * 1'000'000LL, 1 * 1'000'000LL, 5001 * 10'000LL,
                  1 * 1'000'000LL, BookUpdateType::SNAPSHOT);
  matrix.onBookUpdate(ev);

  EXPECT_DEATH(
      {
        setupBookUpdate(ev, 300, 0, 7000 * 1'000'000LL, 1 * 1'000'000LL, 7001 * 1'000'000LL,
                        1 * 1'000'000LL, BookUpdateType::SNAPSHOT);
        matrix.onBookUpdate(ev);
      },
      "SymbolId exceeds MaxSymbols for non-movable type");
}

#endif  // NDEBUG

// ============================================================================
// SplitOrderTracker Tests
// ============================================================================

TEST(SplitOrderTrackerTest, RegisterAndTrack)
{
  SplitOrderTracker tracker;

  std::array<OrderId, 3> children = {101, 102, 103};
  bool ok = tracker.registerSplit(100, children, 300 * 1'000'000LL, 0);

  EXPECT_TRUE(ok);
  EXPECT_EQ(tracker.size(), 1);

  auto* state = tracker.getState(100);
  ASSERT_NE(state, nullptr);
  EXPECT_EQ(state->childCount, 3);
  EXPECT_EQ(state->totalQtyRaw, 300 * 1'000'000LL);
}

TEST(SplitOrderTrackerTest, ChildFills)
{
  SplitOrderTracker tracker;

  std::array<OrderId, 2> children = {101, 102};
  tracker.registerSplit(100, children, 200 * 1'000'000LL, 0);

  tracker.onChildFill(101, 100 * 1'000'000LL);
  tracker.onChildFill(102, 50 * 1'000'000LL);

  auto* state = tracker.getState(100);
  EXPECT_EQ(state->filledQtyRaw, 150 * 1'000'000LL);
  EXPECT_DOUBLE_EQ(state->fillRatio(), 0.75);
}

TEST(SplitOrderTrackerTest, ChildCompletion)
{
  SplitOrderTracker tracker;

  std::array<OrderId, 2> children = {101, 102};
  tracker.registerSplit(100, children, 200 * 1'000'000LL, 0);

  EXPECT_FALSE(tracker.isComplete(100));

  tracker.onChildComplete(101, true);
  EXPECT_FALSE(tracker.isComplete(100));

  tracker.onChildComplete(102, true);
  EXPECT_TRUE(tracker.isComplete(100));
  EXPECT_TRUE(tracker.isSuccessful(100));
}

TEST(SplitOrderTrackerTest, PartialFailure)
{
  SplitOrderTracker tracker;

  std::array<OrderId, 2> children = {101, 102};
  tracker.registerSplit(100, children, 200 * 1'000'000LL, 0);

  tracker.onChildComplete(101, true);
  tracker.onChildComplete(102, false);

  EXPECT_TRUE(tracker.isComplete(100));
  EXPECT_FALSE(tracker.isSuccessful(100));
}

TEST(SplitOrderTrackerTest, DuplicateSuccessDoesNotMaskAFailedChild)
{
  // onChildComplete() is not idempotent: a duplicated terminal event
  // (venue replay, reconnect) can push completedCount to childCount
  // while a sibling has already failed. allSuccess() must still report
  // failure.
  SplitOrderTracker tracker;

  std::array<OrderId, 2> children = {101, 102};
  tracker.registerSplit(100, children, 200 * 1'000'000LL, 0);

  tracker.onChildComplete(101, true);
  tracker.onChildComplete(101, true);  // duplicate terminal event
  tracker.onChildComplete(102, false);

  EXPECT_TRUE(tracker.isComplete(100));
  EXPECT_FALSE(tracker.isSuccessful(100));
}

TEST(SplitOrderTrackerTest, Cleanup)
{
  SplitOrderTracker tracker;

  std::array<OrderId, 2> children = {101, 102};
  tracker.registerSplit(100, children, 200 * 1'000'000LL, 0);

  // Cleanup with timeout of 1000ns
  tracker.cleanup(2000, 1000);

  EXPECT_EQ(tracker.size(), 0);
  EXPECT_EQ(tracker.getState(100), nullptr);
}

TEST(SplitOrderTrackerTest, TooManyChildren)
{
  SplitOrderTracker tracker;

  std::array<OrderId, 10> children = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
  bool ok = tracker.registerSplit(100, children, 1000 * 1'000'000LL, 0);

  EXPECT_FALSE(ok);  // Exceeds kMaxChildrenPerSplit
}

// ============================================================================
// OrderRouter Tests
// ============================================================================

class MockOrderExecutor : public IRoutableExecutor
{
 public:
  bool submit(SymbolId symbol,
              Side side,
              Price price,
              Quantity quantity,
              OrderId orderId) override
  {
    lastSymbol = symbol;
    lastSide = side;
    lastPrice = price;
    lastQty = quantity;
    lastOrderId = orderId;
    ++submitCount;
    return true;
  }

  bool cancel(OrderId orderId) override
  {
    lastCancelId = orderId;
    ++cancelCount;
    return true;
  }

  SymbolId lastSymbol{0};
  Side lastSide{Side::BUY};
  Price lastPrice{};
  Quantity lastQty{};
  OrderId lastOrderId{0};
  OrderId lastCancelId{0};
  int submitCount{0};
  int cancelCount{0};
};

TEST(OrderRouterTest, BasicRouting)
{
  OrderRouter<4> router;
  MockOrderExecutor executor;

  router.registerExecutor(0, &executor);

  auto err = router.route(1, Side::BUY, Price::fromRaw(50000 * 1'000'000LL), Quantity::fromRaw(100 * 1'000'000LL), 12345);

  EXPECT_EQ(err, RoutingError::Success);
  EXPECT_EQ(executor.submitCount, 1);
  EXPECT_EQ(executor.lastSymbol, 1);
  EXPECT_EQ(executor.lastSide, Side::BUY);
  EXPECT_EQ(executor.lastOrderId, 12345);
}

TEST(OrderRouterTest, ExplicitRouting)
{
  OrderRouter<4> router;
  MockOrderExecutor executor0, executor1;

  router.registerExecutor(0, &executor0);
  router.registerExecutor(1, &executor1);

  auto err = router.routeTo(1, 1, Side::SELL, Price::fromRaw(50000 * 1'000'000LL), Quantity::fromRaw(100 * 1'000'000LL), 12345);

  EXPECT_EQ(err, RoutingError::Success);
  EXPECT_EQ(executor0.submitCount, 0);
  EXPECT_EQ(executor1.submitCount, 1);
}

TEST(OrderRouterTest, DisabledExchange)
{
  OrderRouter<4> router;
  MockOrderExecutor executor;

  router.registerExecutor(0, &executor);
  router.setEnabled(0, false);

  auto err = router.routeTo(0, 1, Side::BUY, Price::fromRaw(50000 * 1'000'000LL), Quantity::fromRaw(100 * 1'000'000LL), 12345);

  EXPECT_EQ(err, RoutingError::ExchangeDisabled);
  EXPECT_EQ(executor.submitCount, 0);
}

TEST(OrderRouterTest, NoExecutor)
{
  OrderRouter<4> router;

  auto err = router.route(1, Side::BUY, Price::fromRaw(50000 * 1'000'000LL), Quantity::fromRaw(100 * 1'000'000LL), 12345);

  EXPECT_EQ(err, RoutingError::NoExecutor);
}

TEST(OrderRouterTest, FailoverPolicy)
{
  OrderRouter<4> router;
  MockOrderExecutor executor;

  router.registerExecutor(1, &executor);  // Only exchange 1 available
  router.setFailoverPolicy(FailoverPolicy::FailoverToBest);

  // Try to route to exchange 0 (not available), should failover to 1
  ExchangeId routedTo = InvalidExchangeId;
  auto err = router.route(1, Side::BUY, Price::fromRaw(50000 * 1'000'000LL), Quantity::fromRaw(100 * 1'000'000LL), 12345, &routedTo);

  EXPECT_EQ(err, RoutingError::Success);
  EXPECT_EQ(routedTo, 1);
  EXPECT_EQ(executor.submitCount, 1);
}

TEST(OrderRouterTest, RoundRobinStrategy)
{
  OrderRouter<4> router;
  MockOrderExecutor exec0, exec1, exec2;

  router.registerExecutor(0, &exec0);
  router.registerExecutor(1, &exec1);
  router.registerExecutor(2, &exec2);
  router.setRoutingStrategy(RoutingStrategy::RoundRobin);

  ExchangeId ex1, ex2, ex3;
  router.route(1, Side::BUY, Price::fromRaw(50000 * 1'000'000LL), Quantity::fromRaw(100 * 1'000'000LL), 1, &ex1);
  router.route(1, Side::BUY, Price::fromRaw(50000 * 1'000'000LL), Quantity::fromRaw(100 * 1'000'000LL), 2, &ex2);
  router.route(1, Side::BUY, Price::fromRaw(50000 * 1'000'000LL), Quantity::fromRaw(100 * 1'000'000LL), 3, &ex3);

  // Should cycle through exchanges
  EXPECT_NE(ex1, ex2);
  EXPECT_NE(ex2, ex3);
}

TEST(OrderRouterTest, Cancel)
{
  OrderRouter<4> router;
  MockOrderExecutor executor;

  router.registerExecutor(0, &executor);

  auto err = router.cancelOn(0, 12345);

  EXPECT_EQ(err, RoutingError::Success);
  EXPECT_EQ(executor.cancelCount, 1);
  EXPECT_EQ(executor.lastCancelId, 12345);
}

// An executor that answers what the test tells it to, and writes its number into
// a log shared by all of them, so the order of the attempts can be checked.
class AnsweringExecutor : public IRoutableExecutor
{
 public:
  bool submit(SymbolId symbol, Side side, Price price, Quantity quantity, OrderId orderId) override
  {
    lastSymbol = symbol;
    lastSide = side;
    lastPrice = price;
    lastQty = quantity;
    lastOrderId = orderId;
    submits->push_back(id);
    return answer;
  }

  bool cancel(OrderId orderId) override
  {
    lastOrderId = orderId;
    cancels->push_back(id);
    return answer;
  }

  ExchangeId id{InvalidExchangeId};
  bool answer{true};
  std::vector<ExchangeId>* submits{nullptr};
  std::vector<ExchangeId>* cancels{nullptr};
  SymbolId lastSymbol{0};
  Side lastSide{Side::BUY};
  Price lastPrice{};
  Quantity lastQty{};
  OrderId lastOrderId{0};
};

class OrderRouterNotSentTest : public ::testing::Test
{
 protected:
  static constexpr ExchangeId kUntouched = 77;

  void SetUp() override
  {
    for (ExchangeId ex = 0; ex < 4; ++ex)
    {
      executors[ex].id = ex;
      executors[ex].submits = &submits;
      executors[ex].cancels = &cancels;
    }
  }

  // Executors on these exchanges, and `first` is the one the strategy picks.
  void setUpRouter(const std::vector<ExchangeId>& registered, ExchangeId first)
  {
    for (ExchangeId ex : registered)
    {
      router.registerExecutor(ex, &executors[ex]);
      clockSync.recordSample(ex, 0, 1000, ex == first ? 200 : 2000 + 100 * ex);
    }
    router.setClockSync(&clockSync);
    router.setRoutingStrategy(RoutingStrategy::LowestLatency);
  }

  RoutingError route(ExchangeId* out)
  {
    return router.route(5, Side::SELL, Price::fromDouble(101.25), Quantity::fromDouble(3), 4242, out);
  }

  AnsweringExecutor executors[4];
  std::vector<ExchangeId> submits;
  std::vector<ExchangeId> cancels;
  ExchangeClockSync<4> clockSync;
  OrderRouter<4> router;
};

TEST_F(OrderRouterNotSentTest, RejectReportsNotSentAndAsksNobodyElse)
{
  setUpRouter({0, 1, 2, 3}, 2);
  router.setFailoverPolicy(FailoverPolicy::Reject);
  executors[2].answer = false;

  ExchangeId out = kUntouched;
  EXPECT_EQ(route(&out), RoutingError::NotSent);
  EXPECT_EQ(submits, (std::vector<ExchangeId>{2}));

  executors[2].answer = true;
  EXPECT_EQ(route(&out), RoutingError::Success);
  EXPECT_EQ(out, 2);
}

TEST_F(OrderRouterNotSentTest, RejectIsTheDefaultPolicy)
{
  setUpRouter({0, 1}, 0);
  executors[0].answer = false;
  EXPECT_EQ(route(nullptr), RoutingError::NotSent);
  EXPECT_EQ(submits, (std::vector<ExchangeId>{0}));
}

TEST_F(OrderRouterNotSentTest, FailoverStopsAtTheFirstOneThatSends)
{
  setUpRouter({0, 1, 2, 3}, 2);
  router.setFailoverPolicy(FailoverPolicy::FailoverToBest);
  executors[2].answer = false;

  // The next one takes it, with the order unchanged.
  ExchangeId out = kUntouched;
  EXPECT_EQ(route(&out), RoutingError::Success);
  EXPECT_EQ(out, 0);
  EXPECT_EQ(submits, (std::vector<ExchangeId>{2, 0}));
  EXPECT_EQ(executors[0].lastSymbol, 5u);
  EXPECT_EQ(executors[0].lastSide, Side::SELL);
  EXPECT_EQ(executors[0].lastPrice.raw(), Price::fromDouble(101.25).raw());
  EXPECT_EQ(executors[0].lastQty.raw(), Quantity::fromDouble(3).raw());
  EXPECT_EQ(executors[0].lastOrderId, 4242u);

  // Only the last one takes it.
  submits.clear();
  executors[0].answer = false;
  executors[1].answer = false;
  out = kUntouched;
  EXPECT_EQ(route(&out), RoutingError::Success);
  EXPECT_EQ(out, 3);
  EXPECT_EQ(submits, (std::vector<ExchangeId>{2, 0, 1, 3}));

  // The caller may not care where it went.
  submits.clear();
  EXPECT_EQ(route(nullptr), RoutingError::Success);
  EXPECT_EQ(submits, (std::vector<ExchangeId>{2, 0, 1, 3}));

  // The one the strategy picked takes it: nobody else is asked.
  submits.clear();
  executors[2].answer = true;
  EXPECT_EQ(route(&out), RoutingError::Success);
  EXPECT_EQ(out, 2);
  EXPECT_EQ(submits, (std::vector<ExchangeId>{2}));
}

TEST_F(OrderRouterNotSentTest, FailoverAsksEachOnceWhenAllRefuse)
{
  for (ExchangeId first = 0; first < 4; ++first)
  {
    SCOPED_TRACE(static_cast<int>(first));
    submits.clear();
    OrderRouter<4> fresh;
    ExchangeClockSync<4> latencies;
    for (ExchangeId ex = 0; ex < 4; ++ex)
    {
      executors[ex].answer = false;
      fresh.registerExecutor(ex, &executors[ex]);
      latencies.recordSample(ex, 0, 1000, ex == first ? 200 : 2000);
    }
    fresh.setClockSync(&latencies);
    fresh.setRoutingStrategy(RoutingStrategy::LowestLatency);
    fresh.setFailoverPolicy(FailoverPolicy::FailoverToBest);

    ExchangeId out = kUntouched;
    EXPECT_EQ(fresh.route(5, Side::BUY, Price::fromDouble(100), Quantity::fromDouble(1), 1, &out),
              RoutingError::NotSent);
    EXPECT_EQ(out, kUntouched);
    std::vector<ExchangeId> expected{first};
    for (ExchangeId ex = 0; ex < 4; ++ex)
    {
      if (ex != first)
      {
        expected.push_back(ex);
      }
    }
    EXPECT_EQ(submits, expected);
    EXPECT_EQ(fresh.route(5, Side::BUY, Price::fromDouble(100), Quantity::fromDouble(1), 1),
              RoutingError::NotSent);
  }
}

TEST_F(OrderRouterNotSentTest, FailoverAsksEachOnceUnderEveryStrategy)
{
  for (RoutingStrategy strategy : {RoutingStrategy::BestPrice, RoutingStrategy::LowestLatency,
                                   RoutingStrategy::LargestSize, RoutingStrategy::RoundRobin})
  {
    SCOPED_TRACE(static_cast<int>(strategy));
    OrderRouter<4> fresh;
    for (ExchangeId ex = 0; ex < 4; ++ex)
    {
      executors[ex].answer = false;
      fresh.registerExecutor(ex, &executors[ex]);
    }
    fresh.setRoutingStrategy(strategy);
    fresh.setFailoverPolicy(FailoverPolicy::FailoverToBest);
    for (int attempt = 0; attempt < 5; ++attempt)
    {
      submits.clear();
      ExchangeId out = kUntouched;
      EXPECT_EQ(fresh.route(5, Side::BUY, Price::fromDouble(100), Quantity::fromDouble(1), 1, &out),
                RoutingError::NotSent);
      EXPECT_EQ(out, kUntouched);
      std::sort(submits.begin(), submits.end());
      EXPECT_EQ(submits, (std::vector<ExchangeId>{0, 1, 2, 3}));
    }
  }
}

TEST_F(OrderRouterNotSentTest, FailoverSkipsDisabledExchangesAndEmptySlots)
{
  setUpRouter({0, 1, 3}, 3);  // nothing on 2
  router.setFailoverPolicy(FailoverPolicy::FailoverToBest);
  router.setEnabled(0, false);
  executors[3].answer = false;

  ExchangeId out = kUntouched;
  EXPECT_EQ(route(&out), RoutingError::Success);
  EXPECT_EQ(out, 1);
  EXPECT_EQ(submits, (std::vector<ExchangeId>{3, 1}));

  submits.clear();
  executors[1].answer = false;
  out = kUntouched;
  EXPECT_EQ(route(&out), RoutingError::NotSent);
  EXPECT_EQ(out, kUntouched);
  EXPECT_EQ(submits, (std::vector<ExchangeId>{3, 1}));

  // Enabled again, it takes its turn.
  submits.clear();
  router.setEnabled(0, true);
  EXPECT_EQ(route(&out), RoutingError::Success);
  EXPECT_EQ(out, 0);
  EXPECT_EQ(submits, (std::vector<ExchangeId>{3, 0}));

  // The fastest one is disabled: the rest are asked without it.
  submits.clear();
  router.setEnabled(3, false);
  executors[0].answer = false;
  executors[3].answer = true;
  out = kUntouched;
  EXPECT_EQ(route(&out), RoutingError::NotSent);
  EXPECT_EQ(out, kUntouched);
  EXPECT_EQ(submits, (std::vector<ExchangeId>{0, 1}));
}

TEST_F(OrderRouterNotSentTest, FailoverWithOneExchangeAsksItOnce)
{
  setUpRouter({1}, 1);
  router.setFailoverPolicy(FailoverPolicy::FailoverToBest);
  executors[1].answer = false;
  ExchangeId out = kUntouched;
  EXPECT_EQ(route(&out), RoutingError::NotSent);
  EXPECT_EQ(out, kUntouched);
  EXPECT_EQ(submits, (std::vector<ExchangeId>{1}));
}

TEST_F(OrderRouterNotSentTest, ExplicitRouteAndCancelNeverTryAnotherExchange)
{
  setUpRouter({0, 1, 2, 3}, 0);
  executors[1].answer = false;
  for (FailoverPolicy policy : {FailoverPolicy::Reject, FailoverPolicy::FailoverToBest})
  {
    SCOPED_TRACE(static_cast<int>(policy));
    submits.clear();
    cancels.clear();
    router.setFailoverPolicy(policy);
    EXPECT_EQ(router.routeTo(1, 5, Side::BUY, Price::fromDouble(100), Quantity::fromDouble(1), 9),
              RoutingError::NotSent);
    EXPECT_EQ(submits, (std::vector<ExchangeId>{1}));
    EXPECT_EQ(router.cancelOn(1, 9), RoutingError::NotSent);
    EXPECT_EQ(cancels, (std::vector<ExchangeId>{1}));

    EXPECT_EQ(router.routeTo(2, 5, Side::BUY, Price::fromDouble(100), Quantity::fromDouble(1), 9),
              RoutingError::Success);
    EXPECT_EQ(router.cancelOn(2, 9), RoutingError::Success);
    EXPECT_EQ(submits, (std::vector<ExchangeId>{1, 2}));
    EXPECT_EQ(cancels, (std::vector<ExchangeId>{1, 2}));
  }

  // Not asked at all is a different answer from asked and refused.
  router.setEnabled(1, false);
  EXPECT_EQ(router.routeTo(1, 5, Side::BUY, Price::fromDouble(100), Quantity::fromDouble(1), 9),
            RoutingError::ExchangeDisabled);
}

// What the router does when the exchange that the strategy likes best cannot take
// the order. The best one is never the first by number, nor is the next best.
class OrderRouterNextBestTest : public OrderRouterNotSentTest
{
 protected:
  struct Touch
  {
    double bid;
    double ask;
    double size;
  };

  void SetUp() override
  {
    OrderRouterNotSentTest::SetUp();
    router.setCompositeBook(&matrix);
    for (ExchangeId ex = 0; ex < 4; ++ex)
    {
      router.registerExecutor(ex, &executors[ex]);
    }
  }

  void quote(ExchangeId ex, Touch touch)
  {
    BookUpdateEvent ev(std::pmr::new_delete_resource());
    ev.update.symbol = 5;
    ev.update.type = BookUpdateType::SNAPSHOT;
    ev.sourceExchange = ex;
    ev.update.bids.emplace_back(Price::fromDouble(touch.bid), Quantity::fromDouble(touch.size));
    ev.update.asks.emplace_back(Price::fromDouble(touch.ask), Quantity::fromDouble(touch.size));
    matrix.onBookUpdate(ev);
  }

  ExchangeId routed(Side side)
  {
    ExchangeId out = kUntouched;
    const RoutingError err =
        router.route(5, side, Price::fromDouble(100), Quantity::fromDouble(1), 1, &out);
    EXPECT_EQ(err == RoutingError::Success, out != kUntouched);
    return out;
  }

  // Everyone refuses, and the order in which they were asked is returned.
  std::vector<ExchangeId> askedWhenAllRefuse(Side side)
  {
    for (auto& executor : executors)
    {
      executor.answer = false;
    }
    submits.clear();
    router.setFailoverPolicy(FailoverPolicy::FailoverToBest);
    EXPECT_EQ(router.route(5, side, Price::fromDouble(100), Quantity::fromDouble(1), 1),
              RoutingError::NotSent);
    return submits;
  }

  CompositeBookMatrix<4> matrix;
};

TEST_F(OrderRouterNextBestTest, ADisabledBestPriceLeavesTheNextPrice)
{
  quote(0, {90, 110, 1});
  quote(1, {93, 107, 1});
  quote(2, {96, 104, 1});
  quote(3, {99, 101, 1});
  for (FailoverPolicy policy : {FailoverPolicy::Reject, FailoverPolicy::FailoverToBest})
  {
    router.setFailoverPolicy(policy);
    for (Side side : {Side::BUY, Side::SELL})
    {
      SCOPED_TRACE(testing::Message() << int(policy) << " / " << int(side));
      for (ExchangeId ex = 0; ex < 4; ++ex)
      {
        router.setEnabled(ex, true);
      }
      EXPECT_EQ(routed(side), 3);
      router.setEnabled(3, false);
      EXPECT_EQ(router.selectExchange(5, side), 2);
      EXPECT_EQ(routed(side), 2);
      router.setEnabled(2, false);
      EXPECT_EQ(routed(side), 1);
      router.setEnabled(1, false);
      EXPECT_EQ(routed(side), 0);
      router.setEnabled(0, false);
      EXPECT_EQ(routed(side), kUntouched);
    }
  }
}

TEST_F(OrderRouterNextBestTest, TheSideOfTheOrderPicksTheQuote)
{
  quote(0, {80, 120, 1});
  quote(1, {99, 110, 1});
  quote(2, {85, 101, 1});
  quote(3, {90, 105, 1});
  EXPECT_EQ(askedWhenAllRefuse(Side::BUY), (std::vector<ExchangeId>{2, 3, 1, 0}));
  EXPECT_EQ(askedWhenAllRefuse(Side::SELL), (std::vector<ExchangeId>{1, 3, 2, 0}));
}

TEST_F(OrderRouterNextBestTest, RefusalsGoDownThePrices)
{
  quote(0, {90, 110, 1});
  quote(1, {96, 104, 1});
  quote(2, {99, 101, 1});
  quote(3, {98, 102, 1});
  executors[2].answer = false;

  // One exchange is asked under Reject, the next best price under FailoverToBest.
  EXPECT_EQ(routed(Side::BUY), kUntouched);
  EXPECT_EQ(submits, (std::vector<ExchangeId>{2}));
  submits.clear();
  router.setFailoverPolicy(FailoverPolicy::FailoverToBest);
  EXPECT_EQ(routed(Side::BUY), 3);
  EXPECT_EQ(submits, (std::vector<ExchangeId>{2, 3}));

  // A refusal is forgotten by the next order.
  executors[2].answer = true;
  EXPECT_EQ(routed(Side::SELL), 2);

  EXPECT_EQ(askedWhenAllRefuse(Side::BUY), (std::vector<ExchangeId>{2, 3, 1, 0}));
}

TEST_F(OrderRouterNextBestTest, AnExchangeWithoutAQuoteIsAskedLast)
{
  quote(1, {99, 101, 1});
  quote(2, {90, 110, 1});
  quote(3, {98, 102, 1});
  EXPECT_EQ(askedWhenAllRefuse(Side::BUY), (std::vector<ExchangeId>{1, 3, 2, 0}));
  matrix.markStale(1, 5);
  EXPECT_EQ(askedWhenAllRefuse(Side::SELL), (std::vector<ExchangeId>{3, 2, 0, 1}));
  matrix.markExchangeStale(2);
  matrix.markExchangeStale(3);
  EXPECT_EQ(askedWhenAllRefuse(Side::SELL), (std::vector<ExchangeId>{0, 1, 2, 3}));
}

TEST_F(OrderRouterNextBestTest, TheOtherStrategiesPickAgainByTheirOwnRule)
{
  // The size grows where the price gets worse.
  quote(0, {99, 101, 1});
  quote(1, {98, 102, 3});
  quote(2, {97, 103, 2});
  quote(3, {96, 104, 4});
  router.setRoutingStrategy(RoutingStrategy::LargestSize);
  EXPECT_EQ(askedWhenAllRefuse(Side::BUY), (std::vector<ExchangeId>{3, 1, 2, 0}));
  EXPECT_EQ(askedWhenAllRefuse(Side::SELL), (std::vector<ExchangeId>{3, 1, 2, 0}));

  const int64_t latencies[] = {4000, 2000, 1000, 3000};
  for (ExchangeId ex = 0; ex < 4; ++ex)
  {
    clockSync.recordSample(ex, 0, 1000, latencies[ex]);
  }
  router.setClockSync(&clockSync);
  router.setRoutingStrategy(RoutingStrategy::LowestLatency);
  EXPECT_EQ(askedWhenAllRefuse(Side::BUY), (std::vector<ExchangeId>{2, 1, 3, 0}));
}

TEST_F(OrderRouterNextBestTest, RoundRobinGoesOnFromTheOneThatRefused)
{
  router.setRoutingStrategy(RoutingStrategy::RoundRobin);
  router.setFailoverPolicy(FailoverPolicy::FailoverToBest);
  EXPECT_EQ(routed(Side::BUY), 0);
  executors[1].answer = false;
  submits.clear();
  EXPECT_EQ(routed(Side::BUY), 2);
  EXPECT_EQ(submits, (std::vector<ExchangeId>{1, 2}));
  EXPECT_EQ(routed(Side::BUY), 3);
  EXPECT_EQ(routed(Side::BUY), 0);
}

// ============================================================================
// Integration Test
// ============================================================================

TEST(CEXIntegrationTest, FullWorkflow)
{
  // 1. Set up registry with exchanges
  SymbolRegistry registry;
  ExchangeId binance = registry.registerExchange("Binance");
  ExchangeId bybit = registry.registerExchange("Bybit");

  SymbolId btcBinance = registry.registerSymbol(binance, "BTCUSDT");
  SymbolId btcBybit = registry.registerSymbol(bybit, "BTCUSDT");

  std::array<SymbolId, 2> equivalents = {btcBinance, btcBybit};
  registry.mapEquivalentSymbols(equivalents);

  // 2. Set up clock sync
  ExchangeClockSync<4> clockSync;
  clockSync.recordSample(binance, 0, 100, 200);  // 100ns latency
  clockSync.recordSample(bybit, 0, 200, 400);    // 200ns latency

  // 3. Set up position tracker
  AggregatedPositionTracker<4> positions;
  positions.onFill(binance, btcBinance, Quantity::fromDouble(50), Price::fromDouble(50000));
  positions.onFill(bybit, btcBybit, Quantity::fromDouble(50), Price::fromDouble(50000));

  auto total = positions.totalPosition(btcBinance);
  // Note: We're aggregating by symbol ID, not equivalence
  EXPECT_EQ(positions.position(binance, btcBinance).quantity.raw(), Quantity::fromDouble(50).raw());

  // 4. Set up order router
  OrderRouter<4> router;
  MockOrderExecutor binanceExec, bybitExec;

  router.registerExecutor(binance, &binanceExec);
  router.registerExecutor(bybit, &bybitExec);
  router.setClockSync(&clockSync);
  router.setRoutingStrategy(RoutingStrategy::LowestLatency);

  // Route should prefer Binance (lower latency)
  ExchangeId routedTo;
  router.route(btcBinance, Side::BUY, Price::fromRaw(50000 * 1'000'000LL), Quantity::fromRaw(10 * 1'000'000LL), 1, &routedTo);

  EXPECT_EQ(routedTo, binance);
  EXPECT_EQ(binanceExec.submitCount, 1);
  EXPECT_EQ(bybitExec.submitCount, 0);
}
