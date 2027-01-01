/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * The ledger counts a coin in the quantity units of its instrument, so the same
 * thousand coins are a different number at every qtyScale. Posted as margin they
 * are worth the same money at all of them: in the basket, in what an account may
 * open and withdraw, and in how many of them a liquidation sells.
 */

#include "lrvx-venue/collateral.h"
#include "lrvx-venue/cross_margin.h"
#include "lrvx-venue/ledger.h"
#include "lrvx-venue/messages.h"
#include "lrvx-venue/symbol_scales.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <iterator>
#include <map>
#include <random>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;

namespace
{

constexpr int64_t k1e4 = 10'000;
constexpr int64_t k1e6 = 1'000'000;
constexpr int64_t k1e8 = 100'000'000;
constexpr int64_t k1e10 = 10'000'000'000;
constexpr int64_t k1e12 = 1'000'000'000'000;
constexpr int64_t kScales[] = {1, k1e4, k1e8, k1e10};

constexpr AssetId kMoney = 1;
constexpr AssetId kCoin = 10;
constexpr AssetId kSecondCoin = 20;

constexpr uint64_t kTrader = 1;
constexpr uint64_t kVenue = 9;
constexpr SymbolId kPerp = 100;

constexpr int32_t kNoHaircut = 0;
constexpr int32_t kFifth = 2'000;

// Money, and the price of one coin, in raws.
constexpr int64_t dollars(int64_t whole) { return whole * 100'000'000; }
constexpr int64_t cents(int64_t whole) { return whole * 1'000'000; }

constexpr Amount coins(int64_t whole, int64_t qtyScale)
{
  return static_cast<Amount>(whole) * qtyScale;
}

// Its price has a scale of its own, which says nothing about the collateral.
SymbolConfig spot(SymbolId id, AssetId coin, int64_t qtyScale, int64_t priceScale = k1e6)
{
  SymbolConfig c;
  c.id = id;
  c.priceScale = priceScale;
  c.qtyScale = qtyScale;
  c.baseAsset = coin;
  c.quoteAsset = kMoney;
  return c;
}

SymbolConfig perp(SymbolId id, AssetId coin, int64_t qtyScale)
{
  SymbolConfig c = spot(id, coin, qtyScale);
  c.linearPerp = true;
  return c;
}

SymbolScales tableOf(std::initializer_list<SymbolConfig> instruments)
{
  SymbolScales t;
  for (const SymbolConfig& c : instruments)
  {
    t.add(c);
  }
  return t;
}

SymbolScales coinAt(int64_t qtyScale) { return tableOf({spot(1, kCoin, qtyScale)}); }

std::map<AssetId, Amount> sumsOf(const Ledger& ledger)
{
  std::map<AssetId, Amount> sums;
  ledger.forEachBalance([&](uint64_t, AssetId asset, Amount total)
                        { sums[asset] += total; });
  return sums;
}

// A trader with coins for margin and a venue that buys them.
struct Desk
{
  Desk(SymbolScales scales, int32_t initialBps, int32_t maintenanceBps)
      : schedule(std::move(scales)),
        margin(ledger, kMoney, kVenue, [this](const Liquidation& l)
               { liquidations.push_back(l); })
  {
    schedule.configure(kMoney, dollars(1), kNoHaircut);
    margin.setCollateralSchedule(&schedule);
    margin.configureSymbol(kPerp, initialBps, maintenanceBps);
    ledger.deposit(kVenue, kMoney, dollars(1'000'000));
  }

  void post(AssetId coin, Amount raw, int64_t price, int32_t haircutBps)
  {
    schedule.configure(coin, price, haircutBps);
    ledger.deposit(kTrader, coin, raw);
  }

  // One contract bought at half a million, and the mark falls by `loss`.
  void lose(int64_t loss)
  {
    margin.applyFill(kTrader, kPerp, Side::BUY, k1e8, dollars(500'000));
    margin.setMark(kPerp, Price::fromRaw(dollars(500'000) - loss));
  }

  Amount money() const { return ledger.total(kTrader, kMoney); }
  Amount left(AssetId coin) const { return ledger.total(kTrader, coin); }
  Amount sold(AssetId coin) const { return ledger.total(kVenue, coin); }
  Amount venueEarned() const { return ledger.total(kVenue, kMoney) - dollars(1'000'000); }

  Ledger ledger;
  CollateralSchedule schedule;
  std::vector<Liquidation> liquidations;
  CrossMarginManager margin;
};

static_assert(!std::is_default_constructible_v<CollateralSchedule>);
static_assert(std::is_constructible_v<CollateralSchedule, SymbolScales>);
static_assert(!std::is_convertible_v<SymbolScales, CollateralSchedule>);

// ---- what a balance is worth ----

TEST(CollateralScaleValue, CoinsAreWorthTheSameMoneyAtEveryScale)
{
  struct Case
  {
    int64_t coins;
    int64_t price;
    int32_t haircutBps;
    int64_t value;
  };
  for (const Case& c : {
           Case{1'000, dollars(1), kNoHaircut, dollars(1'000)},
           Case{1'000, dollars(1), kFifth, dollars(800)},
           Case{1'000, cents(1), kNoHaircut, dollars(10)},
           Case{1'000, cents(1), kFifth, dollars(8)},
           Case{3, dollars(100'000), kNoHaircut, dollars(300'000)},
           Case{3, dollars(100'000), kFifth, dollars(240'000)},
           Case{7, dollars(2'500), 1'500, dollars(14'875)},
           Case{7, dollars(2'500), 10'000, 0},
           Case{0, dollars(2'500), kFifth, 0},
       })
  {
    for (const int64_t scale : kScales)
    {
      SCOPED_TRACE(std::to_string(c.coins) + " coins at " + std::to_string(c.price) +
                   ", haircut " + std::to_string(c.haircutBps) + ", qtyScale " +
                   std::to_string(scale));
      CollateralSchedule schedule(coinAt(scale));
      schedule.configure(kCoin, c.price, c.haircutBps);
      EXPECT_EQ(schedule.value(kCoin, coins(c.coins, scale)), c.value);

      schedule.configure(kCoin, dollars(77), c.haircutBps);
      schedule.setPrice(kCoin, c.price);
      EXPECT_EQ(schedule.value(kCoin, coins(c.coins, scale)), c.value);
    }
  }
}

TEST(CollateralScaleValue, OneRawUnitIsWorthItsPartOfTheCoin)
{
  struct Case
  {
    int64_t scale;
    int64_t whole;
    int64_t withHaircut;
  };
  for (const Case& c : {Case{1, 10'000'000'000'000, 8'000'000'000'000},
                        Case{k1e4, 1'000'000'000, 800'000'000},
                        Case{k1e8, 100'000, 80'000},
                        Case{k1e10, 1'000, 800}})
  {
    SCOPED_TRACE(c.scale);
    CollateralSchedule schedule(coinAt(c.scale));
    schedule.configure(kCoin, dollars(100'000), kNoHaircut);
    EXPECT_EQ(schedule.value(kCoin, 1), c.whole);
    EXPECT_EQ(schedule.value(kCoin, -1), -c.whole);
    schedule.configure(kCoin, dollars(100'000), kFifth);
    EXPECT_EQ(schedule.value(kCoin, 1), c.withHaircut);
    EXPECT_EQ(schedule.value(kCoin, -1), -c.whole);
  }
}

TEST(CollateralScaleValue, ThePriceScaleOfTheInstrumentChangesNothing)
{
  for (const int64_t priceScale : {k1e6, k1e8, k1e12})
  {
    for (const int64_t scale : kScales)
    {
      SCOPED_TRACE("priceScale " + std::to_string(priceScale) + ", qtyScale " +
                   std::to_string(scale));
      CollateralSchedule schedule(tableOf({spot(1, kCoin, scale, priceScale)}));
      schedule.configure(kCoin, dollars(25), kFifth);
      EXPECT_EQ(schedule.value(kCoin, coins(40, scale)), dollars(800));
    }
  }
}

TEST(CollateralScaleValue, ReservedCoinsAreOwnedButNotFree)
{
  for (const int64_t scale : kScales)
  {
    SCOPED_TRACE(scale);
    Ledger ledger;
    ledger.deposit(kTrader, kCoin, coins(10, scale));
    ASSERT_TRUE(ledger.reserve(kTrader, kCoin, coins(4, scale)));

    CollateralSchedule schedule(coinAt(scale));
    schedule.configure(kCoin, dollars(50), kNoHaircut);
    EXPECT_EQ(schedule.portfolioValue(ledger, kTrader), dollars(500));
    EXPECT_EQ(schedule.freeValue(ledger, kTrader), dollars(300));

    schedule.configure(kCoin, dollars(50), kFifth);
    EXPECT_EQ(schedule.portfolioValue(ledger, kTrader), dollars(400));
    EXPECT_EQ(schedule.freeValue(ledger, kTrader), dollars(240));
  }
}

TEST(CollateralScaleValue, ABasketAddsCoinsOfDifferentScalesAndMoney)
{
  struct Holding
  {
    int64_t coins;
    int64_t reserved;
    int64_t price;
    int32_t haircutBps;
  };
  const Holding holdings[] = {
      {3, 1, dollars(100), kNoHaircut},  // 300, 200 of it free
      {50, 10, dollars(20), 1'000},      // 900, 720
      {2, 1, dollars(30'000), kFifth},   // 48'000, 24'000
      {1'000, 400, dollars(1), 5'000},   // 500, 300
  };
  for (size_t turn = 0; turn < 4; ++turn)
  {
    SCOPED_TRACE("the first coin at " + std::to_string(kScales[turn]));
    SymbolScales scales;
    Ledger ledger;
    for (size_t i = 0; i < 4; ++i)
    {
      const int64_t scale = kScales[(i + turn) % 4];
      const auto coin = static_cast<AssetId>(kCoin + i);
      scales.add(spot(static_cast<SymbolId>(1 + i), coin, scale));
      ledger.deposit(kTrader, coin, coins(holdings[i].coins, scale));
      ASSERT_TRUE(ledger.reserve(kTrader, coin, coins(holdings[i].reserved, scale)));
    }
    ledger.deposit(kTrader, kMoney, dollars(1'234));
    ASSERT_TRUE(ledger.reserve(kTrader, kMoney, dollars(234)));

    CollateralSchedule schedule(scales);
    schedule.configure(kMoney, dollars(1), kNoHaircut);
    for (size_t i = 0; i < 4; ++i)
    {
      schedule.configure(static_cast<AssetId>(kCoin + i), holdings[i].price,
                         holdings[i].haircutBps);
    }
    EXPECT_EQ(schedule.portfolioValue(ledger, kTrader), dollars(50'934));
    EXPECT_EQ(schedule.freeValue(ledger, kTrader), dollars(26'220));
  }
}

TEST(CollateralScaleValue, ACoinWithoutASpotInstrumentIsCountedAtOneHundredMillion)
{
  constexpr AssetId kUnlisted = 77;
  constexpr AssetId kOnlyPerpetual = 78;
  for (const int64_t scale : {int64_t{1}, k1e4, k1e10})
  {
    SCOPED_TRACE(scale);
    CollateralSchedule schedule(
        tableOf({spot(1, kCoin, scale), perp(2, kOnlyPerpetual, scale)}));
    for (const AssetId coin : {kUnlisted, kOnlyPerpetual})
    {
      SCOPED_TRACE(coin);
      schedule.configure(coin, dollars(10), kFifth);
      EXPECT_EQ(schedule.value(coin, 500'000'000), dollars(40));
      EXPECT_EQ(schedule.value(coin, -500'000'000), -dollars(50));
    }
  }
}

TEST(CollateralScaleValue, TwoScalesOfOneCoinAreRefusedByTheTable)
{
  for (const int64_t scale : kScales)
  {
    for (const int64_t other : kScales)
    {
      if (other == scale)
      {
        continue;
      }
      SCOPED_TRACE(std::to_string(scale) + " and " + std::to_string(other));
      SymbolScales scales = coinAt(scale);
      EXPECT_THROW(scales.add(spot(2, kCoin, other)), std::invalid_argument);

      CollateralSchedule schedule(scales);
      schedule.configure(kCoin, dollars(10), kNoHaircut);
      EXPECT_EQ(schedule.value(kCoin, coins(5, scale)), dollars(50));
    }
  }
}

TEST(CollateralScaleValue, AtOneHundredMillionItIsBalanceTimesPriceLessTheHaircut)
{
  std::mt19937_64 random(20'240'517);
  CollateralSchedule unlisted{SymbolScales{}};
  CollateralSchedule listed(coinAt(k1e8));
  for (int i = 0; i < 5'000; ++i)
  {
    // Every size from one raw to ten billion coins.
    const auto size = static_cast<int64_t>((random() % 1'000'000'000'000'000'000) >> (random() % 60));
    const int64_t balance = random() % 2 == 0 ? size : -size;
    const auto price = static_cast<int64_t>((random() % 1'000'000'000'000'000) >> (random() % 50));
    const auto haircutBps = static_cast<int32_t>(random() % 10'001);

    __int128 expected = static_cast<__int128>(balance) * price / 100'000'000;
    if (expected > 0)
    {
      expected = expected * (10'000 - haircutBps) / 10'000;
    }
    unlisted.configure(kCoin, price, haircutBps);
    listed.configure(kCoin, price, haircutBps);
    ASSERT_EQ(unlisted.value(kCoin, balance), expected)
        << balance << " at " << price << ", haircut " << haircutBps;
    ASSERT_EQ(listed.value(kCoin, balance), expected)
        << balance << " at " << price << ", haircut " << haircutBps;
  }
}

// ---- what an account may do with it ----

TEST(CollateralScaleMargin, ADebtInCoinsIsOwedInFull)
{
  for (const int64_t scale : kScales)
  {
    SCOPED_TRACE(scale);
    Desk desk(coinAt(scale), 6'000, 5'000);
    desk.ledger.deposit(kTrader, kMoney, dollars(500'000));
    desk.post(kCoin, -coins(3, scale), dollars(100'000), kFifth);

    EXPECT_EQ(desk.schedule.value(kCoin, -coins(3, scale)), -dollars(300'000));
    EXPECT_EQ(desk.schedule.portfolioValue(desk.ledger, kTrader), dollars(200'000));
    EXPECT_EQ(desk.schedule.freeValue(desk.ledger, kTrader), dollars(200'000));
    EXPECT_EQ(desk.margin.equity(kTrader), dollars(200'000));
    EXPECT_EQ(desk.margin.withdrawable(kTrader), dollars(200'000));

    desk.margin.applyFill(kTrader, kPerp, Side::BUY, k1e8, dollars(1'000));
    EXPECT_EQ(desk.margin.withdrawable(kTrader), dollars(199'400));
    EXPECT_TRUE(desk.margin.canWithdraw(kTrader, dollars(199'400)));
    EXPECT_FALSE(desk.margin.canWithdraw(kTrader, dollars(199'400) + 1));
  }
}

TEST(CollateralScaleMargin, CoinsBackAsMuchAsTheyAreWorthAndNoMore)
{
  for (const int64_t scale : kScales)
  {
    SCOPED_TRACE(scale);
    Desk desk(coinAt(scale), 1'000, 500);
    desk.post(kCoin, coins(1'000, scale), dollars(1), kFifth);

    EXPECT_EQ(desk.margin.equity(kTrader), dollars(800));
    EXPECT_EQ(desk.margin.withdrawable(kTrader), dollars(800));
    for (const Side side : {Side::BUY, Side::SELL})
    {
      EXPECT_TRUE(desk.margin.canOpen(kTrader, kPerp, side, 80 * k1e8, dollars(100)));
      EXPECT_FALSE(desk.margin.canOpen(kTrader, kPerp, side, 80 * k1e8 + 1, dollars(100)));
    }
  }
}

TEST(CollateralScaleMargin, AnAccountWithEnoughCoinsIsLeftAlone)
{
  for (const int64_t scale : kScales)
  {
    SCOPED_TRACE(scale);
    Desk desk(coinAt(scale), 1'000, 500);
    desk.post(kCoin, coins(1'000, scale), dollars(1), kNoHaircut);
    desk.margin.applyFill(kTrader, kPerp, Side::BUY, 10 * k1e8, dollars(100));
    desk.margin.setMark(kPerp, Price::fromRaw(dollars(50)));

    EXPECT_TRUE(desk.liquidations.empty());
    EXPECT_EQ(desk.margin.equity(kTrader), dollars(500));
    EXPECT_EQ(desk.margin.positionQty(kTrader, kPerp), 10 * k1e8);
    EXPECT_EQ(desk.left(kCoin), coins(1'000, scale));
    EXPECT_EQ(desk.money(), 0);
  }
}

TEST(CollateralScaleMargin, AnAccountWithTooFewCoinsIsLiquidated)
{
  for (const int64_t scale : kScales)
  {
    SCOPED_TRACE(scale);
    Desk desk(coinAt(scale), 1'000, 500);
    desk.post(kCoin, coins(100, scale), dollars(1), kNoHaircut);
    desk.margin.applyFill(kTrader, kPerp, Side::BUY, 10 * k1e8, dollars(100));
    EXPECT_EQ(desk.margin.equity(kTrader), dollars(100));

    desk.margin.setMark(kPerp, Price::fromRaw(dollars(94)));  // 40 left, 47 needed
    ASSERT_EQ(desk.liquidations.size(), 1u);
    EXPECT_EQ(desk.liquidations[0].account, kTrader);
    EXPECT_EQ(desk.liquidations[0].symbol, kPerp);
    EXPECT_EQ(desk.liquidations[0].qty.raw(), 10 * k1e8);
    EXPECT_FALSE(desk.liquidations[0].bankrupt);
    EXPECT_EQ(desk.margin.positionQty(kTrader, kPerp), 0);
    EXPECT_EQ(desk.left(kCoin), coins(40, scale));
    EXPECT_EQ(desk.sold(kCoin), coins(60, scale));
    EXPECT_EQ(desk.money(), 0);
    EXPECT_EQ(desk.venueEarned(), 0);
  }
}

// ---- how many coins a liquidation sells ----

TEST(CollateralScaleSale, SellsTheCoinsThatCoverTheLossAndInsuranceTakesTheRest)
{
  struct Case
  {
    int64_t loss;
    int64_t sold;
    int64_t left;
    bool bankrupt;
  };
  // Three coins, 80'000 each after the haircut.
  for (const Case& c : {Case{dollars(160'000), 2, 1, false}, Case{dollars(240'000), 3, 0, false},
                        Case{dollars(300'000), 3, 0, true}})
  {
    for (const int64_t scale : kScales)
    {
      SCOPED_TRACE("loss " + std::to_string(c.loss) + ", qtyScale " + std::to_string(scale));
      Desk desk(coinAt(scale), 6'000, 5'000);
      desk.post(kCoin, coins(3, scale), dollars(100'000), kFifth);
      const auto before = sumsOf(desk.ledger);
      desk.lose(c.loss);

      EXPECT_EQ(desk.sold(kCoin), coins(c.sold, scale));
      EXPECT_EQ(desk.left(kCoin), coins(c.left, scale));
      EXPECT_EQ(desk.money(), 0);
      EXPECT_EQ(desk.venueEarned(), 0);
      EXPECT_EQ(sumsOf(desk.ledger), before);
      ASSERT_EQ(desk.liquidations.size(), 1u);
      EXPECT_EQ(desk.liquidations[0].bankrupt, c.bankrupt);
    }
  }
}

// The loss is 230'003.00012345, which no scale divides into whole raw units.
constexpr int64_t kUnevenLoss = 23'000'300'012'345;

TEST(CollateralScaleSale, TheLastUnitIsSoldWholeAndItsRestIsPaidInMoney)
{
  struct Case
  {
    int64_t scale;
    int64_t sold;
    int64_t money;
  };
  // One raw unit is worth 80'000, 8, 0.0008 and 0.000008 after the haircut.
  for (const Case& c : {Case{1, 3, 999'699'987'655}, Case{k1e4, 28'751, 499'987'655},
                        Case{k1e8, 287'503'751, 67'655}, Case{k1e10, 28'750'375'016, 455}})
  {
    SCOPED_TRACE(c.scale);
    Desk desk(coinAt(c.scale), 6'000, 5'000);
    desk.post(kCoin, coins(3, c.scale), dollars(100'000), kFifth);
    const auto before = sumsOf(desk.ledger);
    desk.lose(kUnevenLoss);

    EXPECT_EQ(desk.sold(kCoin), c.sold);
    EXPECT_EQ(desk.left(kCoin), coins(3, c.scale) - c.sold);
    EXPECT_EQ(desk.money(), c.money);
    EXPECT_EQ(desk.venueEarned(), -c.money);
    EXPECT_EQ(sumsOf(desk.ledger), before);
    ASSERT_EQ(desk.liquidations.size(), 1u);
    EXPECT_FALSE(desk.liquidations[0].bankrupt);
  }
}

TEST(CollateralScaleSale, TheUnitsSoldAreTheFewestThatCoverTheLoss)
{
  std::mt19937_64 rng(7);
  const auto upTo = [&rng](int64_t most)
  { return std::uniform_int_distribution<int64_t>(1, most)(rng); };
  for (int i = 0; i < 20'000; ++i)
  {
    const int64_t scale = kScales[static_cast<size_t>(i) % std::size(kScales)];
    CollateralSchedule schedule(coinAt(scale));
    schedule.configure(kCoin, upTo(i % 3 == 0 ? 1'000 : dollars(100'000)),
                       static_cast<int32_t>(upTo(9'999)));
    const Amount balance = static_cast<Amount>(upTo(1'000'000'000)) * upTo(scale);
    const Amount worth = schedule.value(kCoin, balance);
    if (worth == 0)
    {
      continue;
    }
    const Amount loss = worth < 1'000 || i % 5 == 0 ? worth : worth / upTo(1'000);
    const Amount units = schedule.unitsWorth(kCoin, loss);
    ASSERT_GT(units, 0) << i;
    ASSERT_LE(units, balance) << i;
    ASSERT_GE(schedule.value(kCoin, units), loss) << i;
    ASSERT_LT(schedule.value(kCoin, units - 1), loss) << i;
  }
}

TEST(CollateralScaleSale, TheSecondCoinCoversWhatTheFirstCannot)
{
  struct Case
  {
    int64_t scale;
    int64_t sold;
    int64_t money;
  };
  // The one first coin brings 80'000. The rest, 150'003.00012345, is sold in
  // raw units of the second worth 400, 0.04, 0.000004 and 0.00000004.
  const Case second[] = {{1, 376, 39'699'987'655},
                         {k1e4, 3'750'076, 3'987'655},
                         {k1e8, 37'500'750'031, 55},
                         {k1e10, 3'750'075'003'087, 3}};
  for (const int64_t first : kScales)
  {
    for (const Case& c : second)
    {
      SCOPED_TRACE(std::to_string(first) + " and " + std::to_string(c.scale));
      Desk desk(tableOf({spot(1, kCoin, first), spot(2, kSecondCoin, c.scale)}), 6'000, 5'000);
      desk.post(kCoin, coins(1, first), dollars(100'000), kFifth);
      desk.post(kSecondCoin, coins(500, c.scale), dollars(500), kFifth);
      const auto before = sumsOf(desk.ledger);
      desk.lose(kUnevenLoss);

      EXPECT_EQ(desk.sold(kCoin), coins(1, first));
      EXPECT_EQ(desk.left(kCoin), 0);
      EXPECT_EQ(desk.sold(kSecondCoin), c.sold);
      EXPECT_EQ(desk.left(kSecondCoin), coins(500, c.scale) - c.sold);
      EXPECT_EQ(desk.money(), c.money);
      EXPECT_EQ(desk.venueEarned(), -c.money);
      EXPECT_EQ(sumsOf(desk.ledger), before);
      ASSERT_EQ(desk.liquidations.size(), 1u);
      EXPECT_FALSE(desk.liquidations[0].bankrupt);
    }
  }
}

TEST(CollateralScaleSale, TheSecondCoinIsKeptWhenTheFirstIsEnough)
{
  for (const int64_t scale : kScales)
  {
    SCOPED_TRACE(scale);
    Desk desk(tableOf({spot(1, kCoin, scale), spot(2, kSecondCoin, k1e4)}), 6'000, 5'000);
    desk.post(kCoin, coins(3, scale), dollars(100'000), kFifth);
    desk.post(kSecondCoin, coins(10, k1e4), dollars(250), kFifth);
    desk.lose(kUnevenLoss);

    ASSERT_EQ(desk.liquidations.size(), 1u);
    EXPECT_GT(desk.sold(kCoin), 0);
    EXPECT_EQ(desk.left(kSecondCoin), coins(10, k1e4));
    EXPECT_EQ(desk.sold(kSecondCoin), 0);
  }
}

TEST(CollateralScaleSale, ReservedCoinsAreNotSold)
{
  for (const int64_t scale : kScales)
  {
    SCOPED_TRACE(scale);
    Desk desk(coinAt(scale), 6'000, 5'000);
    desk.post(kCoin, coins(5, scale), dollars(100'000), kFifth);
    ASSERT_TRUE(desk.ledger.reserve(kTrader, kCoin, coins(2, scale)));
    const auto before = sumsOf(desk.ledger);
    desk.lose(dollars(300'000));

    EXPECT_EQ(desk.sold(kCoin), coins(3, scale));
    EXPECT_EQ(desk.ledger.available(kTrader, kCoin), 0);
    EXPECT_EQ(desk.ledger.reserved(kTrader, kCoin), coins(2, scale));
    EXPECT_EQ(desk.money(), 0);
    EXPECT_EQ(sumsOf(desk.ledger), before);
    ASSERT_EQ(desk.liquidations.size(), 1u);
    EXPECT_TRUE(desk.liquidations[0].bankrupt);
  }
}

// ---- large numbers ----

// A hundred trillion in coins: in raws of 1e10 the balance alone is past 64
// bits, and its product with a loss in money is past 128.
constexpr int64_t kBillion = 1'000'000'000;

TEST(CollateralScaleLarge, ABillionCoinsAreWorthWhatTheyCost)
{
  for (const int64_t scale : kScales)
  {
    SCOPED_TRACE(scale);
    Desk desk(coinAt(scale), 6'000, 5'000);
    desk.post(kCoin, coins(kBillion, scale), dollars(100'000), kNoHaircut);
    EXPECT_EQ(desk.margin.equity(kTrader), static_cast<Amount>(dollars(100'000)) * kBillion);
    EXPECT_EQ(desk.schedule.value(kCoin, -coins(kBillion, scale)),
              -static_cast<Amount>(dollars(100'000)) * kBillion);

    desk.schedule.configure(kCoin, dollars(100'000), kFifth);
    EXPECT_EQ(desk.margin.equity(kTrader), static_cast<Amount>(dollars(80'000)) * kBillion);
  }
}

TEST(CollateralScaleLarge, ASaleOutOfABillionCoinsIsExact)
{
  struct Case
  {
    int64_t fall;
    int64_t scale;
    int64_t sold;
    int64_t money;
  };
  constexpr int64_t kContracts = kBillion + 1;
  constexpr int64_t kDollar = dollars(1);
  constexpr int64_t kFortyThousand = dollars(40'000) + 1;  // and one raw
  for (const Case& c : {
           // A loss of a billion and one.
           Case{kDollar, 1, 12'501, 7'999'900'000'000},
           Case{kDollar, k1e4, 125'000'001, 700'000'000},
           Case{kDollar, k1e8, 1'250'000'001'250, 0},
           Case{kDollar, k1e10, 125'000'000'125'000, 0},
           // A loss of 40'000'000'040'010.00000001, half of the basket.
           Case{kFortyThousand, 1, 500'000'001, 3'998'999'999'999},
           Case{kFortyThousand, k1e4, 5'000'000'005'002, 599'999'999},
           Case{kFortyThousand, k1e8, 50'000'000'050'012'501, 79'999},
           Case{kFortyThousand, k1e10, 5'000'000'005'001'250'001, 799},
       })
  {
    SCOPED_TRACE("fall " + std::to_string(c.fall) + ", qtyScale " + std::to_string(c.scale));
    Desk desk(coinAt(c.scale), 6'000, 5'000);
    desk.margin.configureSymbol(kPerp, 6'000, 5'000, k1e8, 1);
    desk.post(kCoin, coins(kBillion, c.scale), dollars(100'000), kFifth);
    const auto before = sumsOf(desk.ledger);
    desk.margin.applyFill(kTrader, kPerp, Side::BUY, kContracts, dollars(200'000));
    desk.margin.setMark(kPerp, Price::fromRaw(dollars(200'000) - c.fall));

    EXPECT_EQ(desk.sold(kCoin), c.sold);
    EXPECT_EQ(desk.left(kCoin), coins(kBillion, c.scale) - c.sold);
    EXPECT_EQ(desk.money(), c.money);
    EXPECT_EQ(desk.venueEarned(), -c.money);
    EXPECT_EQ(sumsOf(desk.ledger), before);
    ASSERT_EQ(desk.liquidations.size(), 1u);
    EXPECT_FALSE(desk.liquidations[0].bankrupt);
  }
}

}  // namespace
