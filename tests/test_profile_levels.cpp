/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/aggregator/custom/footprint_bar.h"
#include "lrvx/aggregator/custom/market_profile.h"
#include "lrvx/aggregator/custom/price_levels.h"
#include "lrvx/aggregator/custom/volume_profile.h"
#include "lrvx/book/events/trade_event.h"
#include "lrvx/common.h"

#include <gtest/gtest.h>
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <map>
#include <new>
#include <numeric>
#include <random>
#include <set>
#include <string>
#include <utility>
#include <vector>

using namespace lrvx;

namespace
{

constexpr SymbolId SYMBOL = 42;
constexpr int64_t kUnit = 100'000'000;
constexpr int64_t kMinuteNs = 60'000'000'000;
constexpr int64_t kPeriodNs = 30 * kMinuteNs;
constexpr size_t kNoIndex = std::numeric_limits<size_t>::max();

// A moment in 2026 that is not on a half-hour boundary.
constexpr int64_t kNow = 1'770'000'000'000'000'000;
static_assert(kNow % kPeriodNs != 0);

Price px(double price) { return Price::fromDouble(price); }

template <typename Profile>
bool tradedIn(const Profile& profile, double price, size_t period)
{
  const auto* level = profile.levelAt(px(price));
  return level && level->hasPeriod(period);
}

TradeEvent makeTrade(double price, double qty, int64_t ns, bool isBuy = true)
{
  TradeEvent event;
  event.trade.symbol = SYMBOL;
  event.trade.price = Price::fromDouble(price);
  event.trade.quantity = Quantity::fromDouble(qty);
  event.trade.isBuy = isBuy;
  event.trade.exchangeTsNs = UnixNanos::fromRaw(ns);
  return event;
}

// ============================================================================
// What the three classes share
// ============================================================================

template <typename Profile>
constexpr bool kIsMarket = requires(Profile profile) { profile.currentPeriod(); };

template <typename Profile>
constexpr bool kIsVolume = requires(Profile profile) { profile.volumeAt(Price{}); };

template <typename Profile>
constexpr size_t kExpectedLevels = 0;
template <size_t Levels>
constexpr size_t kExpectedLevels<VolumeProfile<Levels>> = Levels;
template <size_t Levels>
constexpr size_t kExpectedLevels<FootprintBar<Levels>> = Levels;
template <size_t Levels, size_t Periods>
constexpr size_t kExpectedLevels<MarketProfile<Levels, Periods>> = Levels;

struct Fill
{
  int price;
  int qty;
  int period;
  bool isBuy = true;
};

TradeEvent tradeOf(const Fill& fill)
{
  return makeTrade(fill.price, fill.qty, kNow + fill.period * kPeriodNs, fill.isBuy);
}

// The weight of a level: notional, quantity or the number of periods.
template <typename Profile>
int64_t weightOf(const typename Profile::Level& level)
{
  if constexpr (kIsMarket<Profile>)
  {
    return level.tpoCount;
  }
  else if constexpr (kIsVolume<Profile>)
  {
    return level.volume.raw();
  }
  else
  {
    return level.totalVolume().raw();
  }
}

template <typename Profile>
int64_t weightAt(const Profile& profile, Price price)
{
  if constexpr (kIsVolume<Profile>)
  {
    return profile.volumeAt(price).raw();
  }
  else
  {
    const auto* level = profile.levelAt(price);
    return level ? weightOf<Profile>(*level) : 0;
  }
}

template <typename Profile>
struct Model
{
  std::vector<int> arrival;
  std::map<int, int64_t> weights;
  std::set<std::pair<int, int>> tpos;

  void add(const Fill& fill)
  {
    if (!weights.contains(fill.price))
    {
      arrival.push_back(fill.price);
    }
    int64_t& weight = weights[fill.price];
    if constexpr (kIsMarket<Profile>)
    {
      weight += tpos.emplace(fill.price, fill.period).second ? 1 : 0;
    }
    else if constexpr (kIsVolume<Profile>)
    {
      weight += int64_t{fill.price} * fill.qty * kUnit;
    }
    else
    {
      weight += fill.qty * kUnit;
    }
  }
};

template <typename Profile>
void expectSame(const Profile& profile, const Model<Profile>& model)
{
  ASSERT_EQ(profile.numLevels(), model.arrival.size());
  for (size_t i = 0; i < model.arrival.size(); ++i)
  {
    const int price = model.arrival[i];
    const auto* level = profile.level(i);
    ASSERT_NE(level, nullptr) << "level " << i;
    ASSERT_EQ(level->price, px(price)) << "level " << i;
    ASSERT_EQ(weightOf<Profile>(*level), model.weights.at(price)) << "level " << i;
    ASSERT_EQ(weightAt(profile, px(price)), model.weights.at(price)) << "price " << price;
  }
  EXPECT_EQ(profile.level(model.arrival.size()), nullptr);
  EXPECT_EQ(profile.level(kNoIndex), nullptr);
}

template <typename Profile>
struct Checked
{
  Profile profile;
  Model<Profile> model;

  Checked()
  {
    if constexpr (kIsMarket<Profile>)
    {
      profile.setSessionStart(kNow);
    }
  }

  void add(const Fill& fill)
  {
    profile.addTrade(tradeOf(fill));
    model.add(fill);
  }

  void clear()
  {
    profile.clear();
    model = {};
  }
};

std::vector<int> shuffledPrices(int first, int count, uint32_t seed)
{
  std::vector<int> prices(static_cast<size_t>(count));
  std::iota(prices.begin(), prices.end(), first);
  std::shuffle(prices.begin(), prices.end(), std::mt19937(seed));
  return prices;
}

template <typename Profile>
class ProfileLevels : public ::testing::Test
{
};

using ProfileTypes =
    ::testing::Types<VolumeProfile<0>, VolumeProfile<1>, VolumeProfile<8>, VolumeProfile<>,
                     FootprintBar<0>, FootprintBar<1>, FootprintBar<8>, FootprintBar<>,
                     MarketProfile<0, 26>, MarketProfile<1, 1>, MarketProfile<8, 4>,
                     MarketProfile<>>;
TYPED_TEST_SUITE(ProfileLevels, ProfileTypes);

TYPED_TEST(ProfileLevels, KeepsEveryLevelBeyondTheExpected)
{
  Checked<TypeParam> checked;
  int period = 0;
  for (const uint32_t seed : {1u, 2u, 3u})
  {
    for (const int price : shuffledPrices(1, 1000, seed))
    {
      checked.add({price, 1 + price % 7, period, price % 3 != 0});
    }
    ++period;
  }

  EXPECT_EQ(checked.profile.numLevels(), 1000u);
  expectSame(checked.profile, checked.model);
}

TYPED_TEST(ProfileLevels, LevelsAreInTheOrderOfTheFirstTrade)
{
  std::vector<int> ascending(300);
  std::iota(ascending.begin(), ascending.end(), 1);
  const std::vector<int> descending(ascending.rbegin(), ascending.rend());

  for (const auto& prices : {ascending, descending, shuffledPrices(1, 300, 7)})
  {
    Checked<TypeParam> checked;
    for (const int price : prices)
    {
      checked.add({price, 1, 0});
    }
    // Trades at known prices do not change the order.
    for (const int price : ascending)
    {
      checked.add({price, 2, 1});
    }
    ASSERT_EQ(checked.model.arrival, prices);
    expectSame(checked.profile, checked.model);
  }
}

TYPED_TEST(ProfileLevels, AnEmptyProfileHasNoLevels)
{
  const TypeParam profile;
  EXPECT_EQ(profile.numLevels(), 0u);
  EXPECT_EQ(profile.level(0), nullptr);
  EXPECT_EQ(profile.level(kNoIndex), nullptr);
  EXPECT_EQ(weightAt(profile, px(100)), 0);
  EXPECT_EQ(weightAt(profile, Price{}), 0);
}

TYPED_TEST(ProfileLevels, FindsKnownUnknownAndOffTickPrices)
{
  TypeParam profile;
  profile.setTickSize(px(0.5));

  for (int session = 0; session < 2; ++session)
  {
    profile.addTrade(makeTrade(100.3, 1, 0));
    profile.addTrade(makeTrade(101.0, 1, 0));
    profile.addTrade(makeTrade(103.99, 1, 0));

    ASSERT_EQ(profile.numLevels(), 3u);
    EXPECT_EQ(profile.level(0)->price, px(100.0));
    EXPECT_EQ(profile.level(1)->price, px(101.0));
    EXPECT_EQ(profile.level(2)->price, px(103.5));

    const int64_t weight = weightOf<TypeParam>(*profile.level(0));
    EXPECT_GT(weight, 0);
    EXPECT_EQ(weightAt(profile, px(100.0)), weight);
    EXPECT_EQ(weightAt(profile, px(100.3)), weight);
    EXPECT_EQ(weightAt(profile, px(100.49)), weight);
    EXPECT_GT(weightAt(profile, px(103.5)), 0);

    EXPECT_EQ(weightAt(profile, px(99.99)), 0);
    EXPECT_EQ(weightAt(profile, px(100.5)), 0);
    EXPECT_EQ(weightAt(profile, px(101.5)), 0);
    EXPECT_EQ(weightAt(profile, px(104.0)), 0);
    EXPECT_EQ(weightAt(profile, Price{}), 0);

    profile.clear();
    EXPECT_EQ(weightAt(profile, px(100.0)), 0);
    EXPECT_EQ(weightAt(profile, px(100.3)), 0);
    EXPECT_EQ(weightAt(profile, px(101.0)), 0);
    EXPECT_EQ(weightAt(profile, px(103.99)), 0);
  }
}

TYPED_TEST(ProfileLevels, ATickOfZeroKeepsEveryPrice)
{
  TypeParam profile;
  profile.setTickSize(px(0.5));
  profile.setTickSize(Price{});
  profile.addTrade(makeTrade(100.3, 1, 0));
  profile.addTrade(makeTrade(100.31, 1, 0));

  ASSERT_EQ(profile.numLevels(), 2u);
  EXPECT_EQ(profile.level(0)->price, px(100.3));
  EXPECT_EQ(profile.level(1)->price, px(100.31));
  EXPECT_GT(weightAt(profile, px(100.3)), 0);
  EXPECT_EQ(weightAt(profile, px(100.305)), 0);
}

TYPED_TEST(ProfileLevels, ClearLeavesNothingAndTheProfileIsReusable)
{
  Checked<TypeParam> checked;
  for (int session = 0; session < 3; ++session)
  {
    const int count = session == 1 ? 5 : 400;
    for (const int price : shuffledPrices(1 + session * 150, count, 11u + session))
    {
      checked.add({price, 3, session});
    }
    expectSame(checked.profile, checked.model);

    const int known = checked.model.arrival.front();
    checked.clear();
    expectSame(checked.profile, checked.model);
    EXPECT_EQ(weightAt(checked.profile, px(known)), 0);
  }
}

TYPED_TEST(ProfileLevels, TheLastPriceDoesNotLeakIntoTheNextSession)
{
  Checked<TypeParam> checked;
  const auto trade = [&](std::initializer_list<int> prices)
  {
    for (const int price : prices)
    {
      checked.add({price, 2, 0});
    }
  };

  trade({10, 11, 12});
  checked.clear();
  trade({12});
  expectSame(checked.profile, checked.model);

  // The last level of the first session was the third one, at 12.
  checked.clear();
  trade({10, 11, 12});
  checked.clear();
  trade({20, 21, 22, 12, 22, 12});
  expectSame(checked.profile, checked.model);

  checked.clear();
  trade({10, 11, 12});
  checked.clear();
  trade({12, 11, 10});
  expectSame(checked.profile, checked.model);
}

TYPED_TEST(ProfileLevels, MatchesTheModelOnRandomTrades)
{
  std::mt19937 rng(20260101);
  Checked<TypeParam> checked;
  int price = 0;
  for (int i = 0; i < 30'000; ++i)
  {
    if (rng() % 3 == 0)
    {
      price = static_cast<int>(rng() % 801) - 400;
    }
    checked.add({price, 1 + static_cast<int>(rng() % 9), static_cast<int>(rng() % 60),
                 rng() % 2 == 0});
    if (i % 7'000 == 6'999)
    {
      expectSame(checked.profile, checked.model);
      checked.clear();
    }
  }
  expectSame(checked.profile, checked.model);
}

TYPED_TEST(ProfileLevels, ACopyIsIndependent)
{
  for (const int count : {3, 500})
  {
    Checked<TypeParam> original;
    for (const int price : shuffledPrices(1, count, 5))
    {
      original.add({price, 1, 0});
    }

    Checked<TypeParam> copy = original;
    Checked<TypeParam> assigned;
    assigned.add({9'999, 1, 0});
    assigned = original;

    for (const int price : shuffledPrices(1, 700, 6))
    {
      original.add({price, 2, 1});
    }
    expectSame(original.profile, original.model);
    expectSame(copy.profile, copy.model);
    expectSame(assigned.profile, assigned.model);

    for (const int price : shuffledPrices(300, 700, 8))
    {
      copy.add({price, 3, 2});
    }
    expectSame(original.profile, original.model);
    expectSame(copy.profile, copy.model);
    expectSame(assigned.profile, assigned.model);

    original.clear();
    expectSame(copy.profile, copy.model);
    expectSame(assigned.profile, assigned.model);
  }
}

TYPED_TEST(ProfileLevels, AMovedToProfileWorks)
{
  for (const int count : {3, 500})
  {
    Checked<TypeParam> source;
    for (const int price : shuffledPrices(1, count, 5))
    {
      source.add({price, 1, 0});
    }

    Checked<TypeParam> moved = std::move(source);
    expectSame(moved.profile, moved.model);
    for (const int price : shuffledPrices(1, 700, 6))
    {
      moved.add({price, 2, 1});
    }
    expectSame(moved.profile, moved.model);

    Checked<TypeParam> assigned;
    assigned.add({9'999, 1, 0});
    assigned = std::move(moved);
    expectSame(assigned.profile, assigned.model);
    assigned.add({9'999, 1, 0});
    expectSame(assigned.profile, assigned.model);

    assigned.clear();
    assigned.add({1, 1, 0});
    expectSame(assigned.profile, assigned.model);
  }
}

TYPED_TEST(ProfileLevels, ProfilesSurviveAGrowingVector)
{
  std::vector<Checked<TypeParam>> bars;
  for (int bar = 0; bar < 20; ++bar)
  {
    bars.emplace_back();
    for (int price = 1; price <= 20; ++price)
    {
      bars.back().add({bar + price, 1 + bar, 0});
    }
  }
  for (const auto& bar : bars)
  {
    expectSame(bar.profile, bar.model);
  }
}

TYPED_TEST(ProfileLevels, NoLevelMovesUpToTheExpectedNumber)
{
  TypeParam profile;
  std::vector<const typename TypeParam::Level*> levels;
  for (size_t i = 0; i < kExpectedLevels<TypeParam>; ++i)
  {
    profile.addTrade(tradeOf({1000 - static_cast<int>(i), 1, 0}));
    levels.push_back(profile.level(i));
  }
  for (size_t i = 0; i < levels.size(); ++i)
  {
    EXPECT_EQ(profile.level(i), levels[i]);
  }
}

// The range of prices that holds 70 % of the weight, by the description: from
// the POC, one occupied level at a time, to the heavier side, down on a tie.
std::pair<int, int> valueAreaByHand(const std::map<int, int64_t>& weights, int poc)
{
  int64_t total = 0;
  for (const auto& [price, weight] : weights)
  {
    total += weight;
  }
  auto low = weights.find(poc);
  auto high = low;
  int64_t inside = low->second;
  while (inside * 10 < total * 7)
  {
    const int64_t below = low == weights.begin() ? 0 : std::prev(low)->second;
    const int64_t above = std::next(high) == weights.end() ? 0 : std::next(high)->second;
    if (below >= above)
    {
      --low;
      inside += below;
    }
    else
    {
      ++high;
      inside += above;
    }
  }
  return {low->first, high->first};
}

int pocByHand(const std::map<int, int64_t>& weights, const std::vector<int>& arrival)
{
  int poc = arrival.front();
  for (const int price : arrival)
  {
    if (weights.at(price) > weights.at(poc))
    {
      poc = price;
    }
  }
  return poc;
}

template <typename Profile>
void expectValueArea(const Profile& profile, double low, double high)
{
  EXPECT_EQ(profile.valueAreaLow(), px(low));
  EXPECT_EQ(profile.valueAreaHigh(), px(high));
}

// ============================================================================
// VolumeProfile
// ============================================================================

// A trade of the given notional.
template <size_t Levels>
void addNotional(VolumeProfile<Levels>& profile, double price, double notional)
{
  profile.addTrade(makeTrade(price, notional / price, 0));
}

TEST(VolumeProfileLevels, TotalsAreTheSumOverTheLevels)
{
  VolumeProfile<16> profile;
  std::mt19937 rng(3);
  Volume total{};
  Volume buys{};
  for (int i = 0; i < 20'000; ++i)
  {
    TradeEvent trade = makeTrade(0, 0, 0, rng() % 2 == 0);
    trade.trade.price = Price::fromRaw(60'000 * kUnit + static_cast<int64_t>(rng() % 3'000));
    trade.trade.quantity = Quantity::fromRaw(1 + static_cast<int64_t>(rng() % 500'000'000));
    profile.addTrade(trade);

    const Volume notional = trade.trade.quantity * trade.trade.price;
    total += notional;
    if (trade.trade.isBuy)
    {
      buys += notional;
    }
  }

  ASSERT_GT(profile.numLevels(), 2'900u);
  Volume levelTotal{};
  Volume levelBuys{};
  Volume levelDelta{};
  for (size_t i = 0; i < profile.numLevels(); ++i)
  {
    const auto* level = profile.level(i);
    EXPECT_EQ(level->buyVolume + level->sellVolume(), level->volume);
    EXPECT_EQ(level->buyVolume - level->sellVolume(), level->delta());
    levelTotal += level->volume;
    levelBuys += level->buyVolume;
    levelDelta += level->delta();
  }
  EXPECT_EQ(levelTotal, total);
  EXPECT_EQ(profile.totalVolume(), total);
  EXPECT_EQ(levelBuys, buys);
  EXPECT_EQ(levelDelta, profile.totalDelta());
  EXPECT_EQ(profile.totalDelta(), buys - (total - buys));
}

TEST(VolumeProfileLevels, VolumeIsCountedAtThePriceOfTheTrade)
{
  VolumeProfile<> profile;
  profile.setTickSize(px(1));
  profile.addTrade(makeTrade(100.5, 2, 0, true));
  profile.addTrade(makeTrade(100.25, 4, 0, false));

  ASSERT_EQ(profile.numLevels(), 1u);
  EXPECT_EQ(profile.level(0)->price, px(100));
  EXPECT_EQ(profile.level(0)->buyVolume, Volume::fromDouble(201));
  EXPECT_EQ(profile.level(0)->sellVolume(), Volume::fromDouble(401));
  EXPECT_EQ(profile.volumeAt(px(100)), Volume::fromDouble(602));
  EXPECT_EQ(profile.totalVolume(), Volume::fromDouble(602));
}

TEST(VolumeProfileLevels, ClearResetsTheTotals)
{
  VolumeProfile<4> profile;
  for (int price = 1; price <= 50; ++price)
  {
    profile.addTrade(makeTrade(price, 1, 0, price % 2 == 0));
  }
  profile.clear();

  EXPECT_EQ(profile.numLevels(), 0u);
  EXPECT_EQ(profile.totalVolume(), Volume{});
  EXPECT_EQ(profile.totalDelta(), Volume{});
  EXPECT_EQ(profile.poc(), Price{});
  expectValueArea(profile, 0, 0);

  profile.addTrade(makeTrade(50, 2, 0, false));
  EXPECT_EQ(profile.totalVolume(), Volume::fromDouble(100));
  EXPECT_EQ(profile.totalDelta(), Volume::fromDouble(-100));
  EXPECT_EQ(profile.poc(), px(50));
  expectValueArea(profile, 50, 50);
}

TEST(VolumeProfileLevels, PocIsTheFirstOfEqualLevels)
{
  VolumeProfile<2> profile;
  addNotional(profile, 40, 200);
  addNotional(profile, 100, 400);
  addNotional(profile, 50, 400);
  addNotional(profile, 80, 400);
  EXPECT_EQ(profile.poc(), px(100));

  addNotional(profile, 50, 100);
  EXPECT_EQ(profile.poc(), px(50));

  addNotional(profile, 100, 100);
  EXPECT_EQ(profile.poc(), px(100));
}

TEST(VolumeProfileLevels, PocIsFoundAmongTheLateLevels)
{
  VolumeProfile<> profile;
  for (int price = 1000; price < 2000; ++price)
  {
    profile.addTrade(makeTrade(price, 1, 0));
  }
  profile.addTrade(makeTrade(1900, 1, 0));
  EXPECT_EQ(profile.poc(), px(1900));
}

TEST(VolumeProfileLevels, ValueAreaOfAnEmptyAndOfAOneLevelProfile)
{
  VolumeProfile<> profile;
  EXPECT_EQ(profile.poc(), Price{});
  expectValueArea(profile, 0, 0);

  profile.addTrade(makeTrade(77, 3, 0));
  EXPECT_EQ(profile.poc(), px(77));
  expectValueArea(profile, 77, 77);
}

TEST(VolumeProfileLevels, ValueAreaStartsAtTheFirstOfEqualPocs)
{
  VolumeProfile<> profile;
  addNotional(profile, 125, 400);
  addNotional(profile, 50, 400);
  addNotional(profile, 100, 10);
  addNotional(profile, 160, 350);
  addNotional(profile, 200, 300);
  EXPECT_EQ(profile.poc(), px(125));
  // 400 + 350 + 300 of 1460 is 71.9 %.
  expectValueArea(profile, 125, 200);
}

TEST(VolumeProfileLevels, ValueAreaGrowsToTheHeavierNeighbour)
{
  VolumeProfile<> up;
  addNotional(up, 100, 500);
  addNotional(up, 80, 100);
  addNotional(up, 125, 200);
  addNotional(up, 50, 100);
  addNotional(up, 160, 100);
  expectValueArea(up, 100, 125);

  VolumeProfile<> down;
  addNotional(down, 100, 500);
  addNotional(down, 80, 200);
  addNotional(down, 125, 100);
  addNotional(down, 50, 100);
  addNotional(down, 160, 100);
  expectValueArea(down, 80, 100);
}

TEST(VolumeProfileLevels, ValueAreaGrowsDownOnATie)
{
  VolumeProfile<> profile;
  addNotional(profile, 125, 200);
  addNotional(profile, 100, 500);
  addNotional(profile, 80, 200);
  addNotional(profile, 160, 100);
  expectValueArea(profile, 80, 100);
}

TEST(VolumeProfileLevels, ValueAreaGrowsPastTheEdgeOfTheProfile)
{
  VolumeProfile<> atTheLow;
  addNotional(atTheLow, 100, 400);
  addNotional(atTheLow, 125, 300);
  addNotional(atTheLow, 160, 300);
  expectValueArea(atTheLow, 100, 125);

  VolumeProfile<> atTheHigh;
  addNotional(atTheHigh, 160, 350);
  addNotional(atTheHigh, 125, 300);
  addNotional(atTheHigh, 100, 300);
  addNotional(atTheHigh, 80, 50);
  expectValueArea(atTheHigh, 100, 160);
}

TEST(VolumeProfileLevels, ValueAreaStopsAtSeventyPercent)
{
  VolumeProfile<> exact;
  addNotional(exact, 100, 700);
  addNotional(exact, 125, 300);
  expectValueArea(exact, 100, 100);

  VolumeProfile<> less;
  addNotional(less, 100, 699);
  addNotional(less, 125, 301);
  expectValueArea(less, 100, 125);
}

TEST(VolumeProfileLevels, ValueAreaMatchesTheModelOnRandomProfiles)
{
  // Prices that divide one number: equal notionals are then exact and common.
  constexpr int kNotional = 720'720;
  std::vector<int> divisors;
  for (int price = 1; price <= kNotional; ++price)
  {
    if (kNotional % price == 0)
    {
      divisors.push_back(price);
    }
  }
  ASSERT_EQ(divisors.size(), 240u);

  for (uint32_t seed = 0; seed < 400; ++seed)
  {
    SCOPED_TRACE(seed);
    std::mt19937 rng(seed);
    std::shuffle(divisors.begin(), divisors.end(), rng);
    const size_t count = 1 + rng() % (seed % 2 == 0 ? 8 : divisors.size());
    const int heaviest = 1 + static_cast<int>(rng() % 6);

    std::vector<int> trades;
    for (size_t i = 0; i < count; ++i)
    {
      trades.insert(trades.end(), 1 + rng() % static_cast<uint32_t>(heaviest), divisors[i]);
    }
    std::shuffle(trades.begin(), trades.end(), rng);

    VolumeProfile<32> profile;
    std::map<int, int64_t> weights;
    std::vector<int> arrival;
    for (const int price : trades)
    {
      profile.addTrade(makeTrade(price, kNotional / price, 0, rng() % 2 == 0));
      if (++weights[price] == 1)
      {
        arrival.push_back(price);
      }
    }

    const int poc = pocByHand(weights, arrival);
    const auto [low, high] = valueAreaByHand(weights, poc);
    ASSERT_EQ(profile.numLevels(), count);
    ASSERT_EQ(profile.poc(), px(poc));
    ASSERT_EQ(profile.valueAreaLow(), px(low));
    ASSERT_EQ(profile.valueAreaHigh(), px(high));
    ASSERT_LE(profile.valueAreaLow(), profile.poc());
    ASSERT_GE(profile.valueAreaHigh(), profile.poc());
  }
}

// ============================================================================
// FootprintBar
// ============================================================================

TEST(FootprintBarLevels, TotalsAreTheSumOverTheLevels)
{
  FootprintBar<> footprint;
  std::mt19937 rng(4);
  int64_t bids = 0;
  int64_t asks = 0;
  for (int i = 0; i < 20'000; ++i)
  {
    TradeEvent trade = makeTrade(1 + static_cast<double>(rng() % 1'000), 0, 0, rng() % 2 == 0);
    trade.trade.quantity = Quantity::fromRaw(1 + static_cast<int64_t>(rng() % 500'000'000));
    footprint.addTrade(trade);
    (trade.trade.isBuy ? asks : bids) += trade.trade.quantity.raw();
  }

  ASSERT_EQ(footprint.numLevels(), 1'000u);
  int64_t levelBids = 0;
  int64_t levelAsks = 0;
  for (size_t i = 0; i < footprint.numLevels(); ++i)
  {
    const auto* level = footprint.level(i);
    EXPECT_EQ(footprint.levelAt(level->price), level);
    levelBids += level->bidVolume.raw();
    levelAsks += level->askVolume.raw();
  }
  EXPECT_EQ(levelBids, bids);
  EXPECT_EQ(levelAsks, asks);
  EXPECT_EQ(footprint.totalVolume().raw(), bids + asks);
  EXPECT_EQ(footprint.totalDelta().raw(), asks - bids);
}

TEST(FootprintBarLevels, KeyLevelsAreFoundAmongTheLateLevels)
{
  FootprintBar<> footprint;
  for (int price = 1; price <= 300; ++price)
  {
    footprint.addTrade(makeTrade(price, 1, 0, true));
    footprint.addTrade(makeTrade(price, 1, 0, false));
  }
  footprint.addTrade(makeTrade(250, 5, 0, true));
  footprint.addTrade(makeTrade(270, 6, 0, false));
  EXPECT_EQ(footprint.highestBuyingPressure(), px(250));
  EXPECT_EQ(footprint.highestSellingPressure(), px(270));
  EXPECT_EQ(footprint.strongestImbalance(), px(270));
}

TEST(FootprintBarLevels, ClearResetsTheTotals)
{
  FootprintBar<4> footprint;
  for (int price = 1; price <= 50; ++price)
  {
    footprint.addTrade(makeTrade(price, 1, 0, price % 5 == 0));
  }
  footprint.clear();

  EXPECT_EQ(footprint.numLevels(), 0u);
  EXPECT_EQ(footprint.totalVolume(), Quantity{});
  EXPECT_EQ(footprint.totalDelta(), Quantity{});
  EXPECT_EQ(footprint.levelAt(px(50)), nullptr);
  EXPECT_EQ(footprint.highestBuyingPressure(), Price{});
  EXPECT_EQ(footprint.highestSellingPressure(), Price{});
  EXPECT_EQ(footprint.strongestImbalance(), Price{});

  footprint.addTrade(makeTrade(50, 2, 0, false));
  ASSERT_NE(footprint.levelAt(px(50)), nullptr);
  EXPECT_EQ(footprint.levelAt(px(50))->bidVolume, Quantity::fromDouble(2));
  EXPECT_EQ(footprint.levelAt(px(50))->askVolume, Quantity{});
}

// Buys and sells at one price.
void addSides(FootprintBar<>& footprint, double price, double buys, double sells)
{
  footprint.addTrade(makeTrade(price, buys, 0, true));
  footprint.addTrade(makeTrade(price, sells, 0, false));
}

TEST(FootprintBarLevels, ImbalanceRatioIsTheShareOfTheBuys)
{
  FootprintBar<> footprint;
  addSides(footprint, 100, 3, 1);
  addSides(footprint, 101, 0, 2);
  addSides(footprint, 102, 2, 0);
  addSides(footprint, 103, 0, 0);
  EXPECT_DOUBLE_EQ(footprint.levelAt(px(100))->imbalanceRatio(), 0.75);
  EXPECT_DOUBLE_EQ(footprint.levelAt(px(101))->imbalanceRatio(), 0.0);
  EXPECT_DOUBLE_EQ(footprint.levelAt(px(102))->imbalanceRatio(), 1.0);
  EXPECT_DOUBLE_EQ(footprint.levelAt(px(103))->imbalanceRatio(), 0.0);
}

TEST(FootprintBarLevels, PressureIsTheVolumeOfOneSide)
{
  // The most buys and the most sells are at 100, where they nearly cancel out.
  FootprintBar<> footprint;
  addSides(footprint, 99, 1, 5);
  addSides(footprint, 100, 10, 9);
  addSides(footprint, 101, 6, 1);
  EXPECT_EQ(footprint.highestBuyingPressure(), px(100));
  EXPECT_EQ(footprint.highestSellingPressure(), px(100));
}

TEST(FootprintBarLevels, StrongestImbalanceIsAtLeastTheThreshold)
{
  FootprintBar<> below;
  addSides(below, 100, 69, 31);
  addSides(below, 101, 31, 69);
  EXPECT_EQ(below.strongestImbalance(), Price{});
  EXPECT_NE(below.strongestImbalance(0.6), Price{});

  for (const bool isBuy : {true, false})
  {
    FootprintBar<> exact;
    addSides(exact, 100, isBuy ? 70 : 30, isBuy ? 30 : 70);
    EXPECT_EQ(exact.strongestImbalance(), px(100));
    EXPECT_EQ(exact.strongestImbalance(0.71), Price{});
  }
}

TEST(FootprintBarLevels, TheThresholdIsTheSameForBuysAndSells)
{
  for (const int heavier : {51, 55, 60, 65, 70, 75, 80, 85, 90, 95, 99, 100})
  {
    const double share = heavier / 100.0;
    for (const bool isBuy : {true, false})
    {
      FootprintBar<> footprint;
      addSides(footprint, 100, isBuy ? heavier : 100 - heavier, isBuy ? 100 - heavier : heavier);
      EXPECT_EQ(footprint.strongestImbalance(share), px(100)) << heavier << " " << isBuy;
      EXPECT_EQ(footprint.strongestImbalance(share + 0.001), Price{}) << heavier << " " << isBuy;
    }
  }

  // 69 % of buys and 69 % of sells are equal, whichever comes first.
  FootprintBar<> buysFirst;
  addSides(buysFirst, 100, 69, 31);
  addSides(buysFirst, 101, 31, 69);
  EXPECT_EQ(buysFirst.strongestImbalance(0.6), px(100));
  FootprintBar<> sellsFirst;
  addSides(sellsFirst, 101, 31, 69);
  addSides(sellsFirst, 100, 69, 31);
  EXPECT_EQ(sellsFirst.strongestImbalance(0.6), px(101));
}

TEST(FootprintBarLevels, EqualSidesAreNoImbalance)
{
  FootprintBar<> footprint;
  addSides(footprint, 100, 5, 5);
  EXPECT_EQ(footprint.strongestImbalance(0.5), Price{});
  EXPECT_EQ(footprint.strongestImbalance(0.0), Price{});
}

TEST(FootprintBarLevels, StrongestImbalanceIsTheFirstOfEqualLevels)
{
  FootprintBar<> footprint;
  addSides(footprint, 100, 8, 2);
  addSides(footprint, 102, 5, 0);
  addSides(footprint, 101, 9, 0);
  addSides(footprint, 103, 0, 7);
  EXPECT_EQ(footprint.strongestImbalance(), px(102));
}

TEST(FootprintBarLevels, ALevelWithoutVolumeHasNoImbalance)
{
  FootprintBar<> footprint;
  footprint.addTrade(makeTrade(99, 0, 0));
  EXPECT_EQ(footprint.numLevels(), 1u);
  EXPECT_EQ(footprint.strongestImbalance(0.5), Price{});

  addSides(footprint, 100, 3, 1);
  EXPECT_EQ(footprint.strongestImbalance(), px(100));
}

// ============================================================================
// PriceLevels: a level that could not be made
// ============================================================================

struct FailingLevel
{
  static inline bool fails = false;

  Price price{};

  FailingLevel()
  {
    if (fails)
    {
      throw std::bad_alloc();
    }
  }
};

TEST(PriceLevelsTest, ALevelThatCouldNotBeMadeLeavesTheOthersAsTheyWere)
{
  for (const size_t expected : {size_t{0}, size_t{3}, size_t{16}})
  {
    PriceLevels<FailingLevel> levels(expected);
    for (const double price : {10.0, 30.0, 20.0})
    {
      levels.at(px(price));
    }

    FailingLevel::fails = true;
    EXPECT_THROW(levels.at(px(15)), std::bad_alloc);
    EXPECT_THROW(levels.at(px(40)), std::bad_alloc);
    FailingLevel::fails = false;

    ASSERT_EQ(levels.size(), 3u);
    EXPECT_EQ(levels.find(px(15)), nullptr);
    EXPECT_EQ(levels.find(px(40)), nullptr);
    EXPECT_EQ(levels.at(px(20)).price, px(20));
    EXPECT_EQ(levels.at(px(15)).price, px(15));
    ASSERT_EQ(levels.size(), 4u);
    EXPECT_EQ(levels.byPrice(0).price, px(10));
    EXPECT_EQ(levels.byPrice(1).price, px(15));
    EXPECT_EQ(levels.byPrice(2).price, px(20));
    EXPECT_EQ(levels.byPrice(3).price, px(30));
  }
}

// ============================================================================
// MarketProfile: periods
// ============================================================================

template <typename Profile>
class MarketPeriods : public ::testing::Test
{
 protected:
  // The session starts at kNow.
  void add(double price, int period, int64_t offsetNs = 0)
  {
    profile.addTrade(makeTrade(price, 1, kNow + period * kPeriodNs + offsetNs));
  }

  void SetUp() override { profile.setSessionStart(kNow); }

  Profile profile;
};

using MarketTypes = ::testing::Types<MarketProfile<>, MarketProfile<256, 1>, MarketProfile<256, 2>,
                                     MarketProfile<256, 48>, MarketProfile<1, 64>,
                                     MarketProfile<4, 500>>;
TYPED_TEST_SUITE(MarketPeriods, MarketTypes);

TYPED_TEST(MarketPeriods, ARoundTheClockSessionIsKeptWhole)
{
  for (int period = 0; period < 48; ++period)
  {
    this->add(100, period);
    this->add(200 + period, period, kPeriodNs - 1);
    EXPECT_EQ(this->profile.currentPeriod(), static_cast<size_t>(period));
  }

  EXPECT_EQ(this->profile.numLevels(), 49u);
  EXPECT_EQ(this->profile.tpoCountAt(px(100)), 48u);
  EXPECT_EQ(this->profile.poc(), px(100));
  for (int period = 0; period < 48; ++period)
  {
    const auto* own = this->profile.levelAt(px(200 + period));
    ASSERT_NE(own, nullptr);
    EXPECT_TRUE(own->isSinglePrint());
    for (int other = 0; other < 60; ++other)
    {
      ASSERT_EQ(own->hasPeriod(static_cast<size_t>(other)), other == period);
      ASSERT_EQ(tradedIn(this->profile, 100, static_cast<size_t>(other)), other < 48);
    }
  }
}

TYPED_TEST(MarketPeriods, SeveralHundredPeriodsInAnyOrder)
{
  // Every third period does not trade, and each of the others trades twice.
  std::vector<int> periods;
  for (int period = 0; period < 700; ++period)
  {
    if (period % 3 != 1)
    {
      periods.insert(periods.end(), 2, period);
    }
  }
  std::shuffle(periods.begin(), periods.end(), std::mt19937(9));

  int latest = 0;
  for (const int period : periods)
  {
    this->add(100, period, period);
    latest = std::max(latest, period);
    ASSERT_EQ(this->profile.currentPeriod(), static_cast<size_t>(latest));
  }

  const auto* level = this->profile.levelAt(px(100));
  ASSERT_NE(level, nullptr);
  EXPECT_EQ(level->tpoCount, periods.size() / 2);
  for (int period = 0; period < 700; ++period)
  {
    ASSERT_EQ(level->hasPeriod(static_cast<size_t>(period)), period % 3 != 1) << period;
  }
  EXPECT_FALSE(level->hasPeriod(700));
  EXPECT_FALSE(level->hasPeriod(kNoIndex));
}

TYPED_TEST(MarketPeriods, APeriodCountsOnceAtALevel)
{
  for (const int period : {0, 1, 25, 26, 47, 600})
  {
    const uint32_t before = this->profile.tpoCountAt(px(100));
    for (int i = 0; i < 5; ++i)
    {
      this->add(100, period, i * kMinuteNs);
      this->add(101, period, i * kMinuteNs);
    }
    EXPECT_EQ(this->profile.tpoCountAt(px(100)), before + 1) << period;
  }
  EXPECT_FALSE(this->profile.levelAt(px(100))->isSinglePrint());
}

TYPED_TEST(MarketPeriods, InitialBalanceIsTheRangeOfTheFirstTwoPeriods)
{
  this->add(100, 0);
  this->add(105, 0);
  this->add(98, 1);
  this->add(103, 1);
  this->add(90, 2);
  this->add(120, 2);
  this->add(80, 60);
  this->add(130, 60);
  EXPECT_EQ(this->profile.initialBalanceLow(), px(98));
  EXPECT_EQ(this->profile.initialBalanceHigh(), px(105));
  EXPECT_EQ(this->profile.lowPrice(), px(80));
  EXPECT_EQ(this->profile.highPrice(), px(130));

  // A late level becomes a part of it when a trade of the period B comes late.
  this->add(120, 1);
  EXPECT_EQ(this->profile.initialBalanceHigh(), px(120));
}

TYPED_TEST(MarketPeriods, InitialBalanceOfOnePeriod)
{
  this->add(100, 1);
  this->add(102, 1);
  this->add(110, 2);
  EXPECT_EQ(this->profile.initialBalanceLow(), px(100));
  EXPECT_EQ(this->profile.initialBalanceHigh(), px(102));

  this->profile.clear();
  this->add(50, 0);
  this->add(40, 2);
  EXPECT_EQ(this->profile.initialBalanceLow(), px(50));
  EXPECT_EQ(this->profile.initialBalanceHigh(), px(50));
}

TYPED_TEST(MarketPeriods, NoInitialBalanceWithoutTradesInTheFirstTwoPeriods)
{
  EXPECT_EQ(this->profile.initialBalanceLow(), Price{});
  EXPECT_EQ(this->profile.initialBalanceHigh(), Price{});

  this->add(100, 2);
  this->add(105, 30);
  EXPECT_EQ(this->profile.initialBalanceLow(), Price{});
  EXPECT_EQ(this->profile.initialBalanceHigh(), Price{});
  EXPECT_EQ(this->profile.lowPrice(), px(100));
  EXPECT_EQ(this->profile.highPrice(), px(105));
}

TYPED_TEST(MarketPeriods, PoorHighAndLowInLatePeriods)
{
  this->add(100, 0);
  this->add(100, 1);
  EXPECT_FALSE(this->profile.isPoorHigh());
  EXPECT_FALSE(this->profile.isPoorLow());

  this->add(110, 40);
  this->add(90, 41);
  EXPECT_TRUE(this->profile.isPoorHigh());
  EXPECT_TRUE(this->profile.isPoorLow());

  this->add(110, 45);
  EXPECT_FALSE(this->profile.isPoorHigh());
  EXPECT_TRUE(this->profile.isPoorLow());
}

TYPED_TEST(MarketPeriods, ClearForgetsLatePeriods)
{
  this->add(100, 3);
  this->add(100, 300);
  this->profile.clear();
  EXPECT_EQ(this->profile.currentPeriod(), 0u);
  EXPECT_EQ(this->profile.tpoCountAt(px(100)), 0u);

  this->add(100, 2);
  const auto* level = this->profile.levelAt(px(100));
  ASSERT_NE(level, nullptr);
  EXPECT_EQ(level->tpoCount, 1u);
  EXPECT_TRUE(level->hasPeriod(2));
  EXPECT_FALSE(level->hasPeriod(3));
  EXPECT_FALSE(level->hasPeriod(300));
  EXPECT_EQ(this->profile.currentPeriod(), 2u);
}

TYPED_TEST(MarketPeriods, ACopyKeepsItsLatePeriods)
{
  this->add(100, 0);
  this->add(100, 600);
  TypeParam copy = this->profile;
  this->add(100, 601);
  copy.addTrade(makeTrade(100, 1, kNow + 602 * kPeriodNs));

  const auto* mine = this->profile.levelAt(px(100));
  const auto* theirs = copy.levelAt(px(100));
  EXPECT_EQ(mine->tpoCount, 3u);
  EXPECT_EQ(theirs->tpoCount, 3u);
  EXPECT_TRUE(mine->hasPeriod(600));
  EXPECT_TRUE(theirs->hasPeriod(600));
  EXPECT_TRUE(mine->hasPeriod(601));
  EXPECT_FALSE(theirs->hasPeriod(601));
  EXPECT_FALSE(mine->hasPeriod(602));
  EXPECT_TRUE(theirs->hasPeriod(602));
}

TEST(MarketProfileLevels, PeriodLetters)
{
  const std::string letters = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
  for (size_t period = 0; period < letters.size(); ++period)
  {
    EXPECT_EQ(MarketProfile<>::periodLetter(period), letters[period]) << period;
  }
  EXPECT_EQ(MarketProfile<>::periodLetter(52), '?');
  EXPECT_EQ(MarketProfile<>::periodLetter(1'000), '?');
  EXPECT_EQ(MarketProfile<>::periodLetter(kNoIndex), '?');
}

TEST(MarketProfileLevels, SinglePrintsBeyondTheExpectedLevels)
{
  MarketProfile<4, 26> profile;
  std::vector<Price> expected;
  for (const int price : shuffledPrices(1, 600, 12))
  {
    profile.addTrade(makeTrade(price, 1, kNow));
    if (price % 4 == 0)
    {
      profile.addTrade(makeTrade(price, 1, kNow + kPeriodNs));
    }
    else
    {
      expected.push_back(px(price));
    }
  }

  const auto [count, prices] = profile.singlePrints();
  ASSERT_EQ(count, expected.size());
  ASSERT_GE(prices.size(), count);
  std::vector<Price> found(prices.begin(), prices.begin() + static_cast<std::ptrdiff_t>(count));
  std::sort(found.begin(), found.end());
  std::sort(expected.begin(), expected.end());
  EXPECT_EQ(found, expected);
}

TEST(MarketProfileLevels, NoSinglePrintsInAnEmptyProfile)
{
  const MarketProfile<> profile;
  EXPECT_EQ(profile.singlePrints().first, 0u);
  EXPECT_FALSE(profile.isPoorHigh());
  EXPECT_FALSE(profile.isPoorLow());
  EXPECT_EQ(profile.highPrice(), Price{});
  EXPECT_EQ(profile.lowPrice(), Price{});
  EXPECT_EQ(profile.currentPeriod(), 0u);
}

TEST(MarketProfileLevels, ATradeFromBeforeTheEpochIsBeforeTheStart)
{
  MarketProfile<> profile;
  profile.setSessionStart(static_cast<uint64_t>(kNow));
  profile.addTrade(makeTrade(100, 1, kNow));
  for (const int64_t ns : {int64_t{-1}, -kNow, std::numeric_limits<int64_t>::min()})
  {
    profile.addTrade(makeTrade(105, 1, ns));
  }
  EXPECT_EQ(profile.numLevels(), 1u);
  EXPECT_EQ(profile.currentPeriod(), 0u);
}

TEST(MarketProfileLevels, WithoutAStartATradeFromBeforeTheEpochIsInTheFirstPeriod)
{
  MarketProfile<> profile;
  profile.addTrade(makeTrade(100, 1, kNow));
  profile.addTrade(makeTrade(105, 1, std::numeric_limits<int64_t>::min()));
  EXPECT_TRUE(tradedIn(profile, 105, 0));
  EXPECT_EQ(profile.currentPeriod(), 0u);

  // As the first trade it is so far from the next one that int64_t cannot hold
  // the distance.
  MarketProfile<> first;
  first.addTrade(makeTrade(100, 1, std::numeric_limits<int64_t>::min()));
  EXPECT_TRUE(tradedIn(first, 100, 0));
  first.addTrade(makeTrade(105, 1, kNow));
  constexpr uint64_t kLowest = uint64_t{1} << 63;
  const uint64_t firstPeriodNs = kLowest - kLowest % kPeriodNs;
  EXPECT_EQ(first.currentPeriod(), (static_cast<uint64_t>(kNow) + firstPeriodNs) / kPeriodNs);
}

TEST(MarketProfileLevels, TakingTheStartAwayKeepsThePeriods)
{
  MarketProfile<> profile;
  profile.setSessionStart(static_cast<uint64_t>(kNow));
  profile.addTrade(makeTrade(100, 1, kNow));
  profile.setSessionStart(0);
  profile.addTrade(makeTrade(101, 1, kNow + kPeriodNs));
  profile.addTrade(makeTrade(102, 1, kNow - kPeriodNs));
  EXPECT_TRUE(tradedIn(profile, 101, 1));
  EXPECT_TRUE(tradedIn(profile, 102, 0));
  EXPECT_EQ(profile.currentPeriod(), 1u);

  // After clear() the first trade starts the session again.
  profile.clear();
  profile.addTrade(makeTrade(100, 1, kNow + 10 * kPeriodNs));
  EXPECT_EQ(profile.currentPeriod(), 0u);
}

TEST(MarketProfileLevels, AnEmptyProfileWithoutMemoryHasNoExtremes)
{
  const MarketProfile<0> profile;
  EXPECT_FALSE(profile.isPoorHigh());
  EXPECT_FALSE(profile.isPoorLow());
  EXPECT_EQ(profile.highPrice(), Price{});
  EXPECT_EQ(profile.lowPrice(), Price{});
}

// ============================================================================
// MarketProfile: the start of the session
// ============================================================================

TEST(MarketProfileSession, PeriodsAreCountedFromTheExplicitStart)
{
  MarketProfile<> profile;
  profile.setSessionStart(kNow);
  profile.addTrade(makeTrade(1, 1, kNow));
  profile.addTrade(makeTrade(2, 1, kNow + kPeriodNs - 1));
  profile.addTrade(makeTrade(3, 1, kNow + kPeriodNs));
  profile.addTrade(makeTrade(4, 1, kNow + 40 * kPeriodNs));

  EXPECT_TRUE(tradedIn(profile, 1, 0));
  EXPECT_TRUE(tradedIn(profile, 2, 0));
  EXPECT_TRUE(tradedIn(profile, 3, 1));
  EXPECT_TRUE(tradedIn(profile, 4, 40));
  EXPECT_EQ(profile.currentPeriod(), 40u);
}

TEST(MarketProfileSession, TradesBeforeTheExplicitStartChangeNothing)
{
  MarketProfile<> profile;
  profile.setSessionStart(kNow);
  for (const int64_t early : {int64_t{0}, kNow - 100 * kPeriodNs, kNow - 1})
  {
    profile.addTrade(makeTrade(50, 1, early));
  }
  EXPECT_EQ(profile.numLevels(), 0u);
  EXPECT_EQ(profile.currentPeriod(), 0u);
  EXPECT_EQ(profile.poc(), Price{});
  EXPECT_EQ(profile.highPrice(), Price{});
  EXPECT_EQ(profile.initialBalanceHigh(), Price{});

  profile.addTrade(makeTrade(100, 1, kNow + kPeriodNs));
  profile.addTrade(makeTrade(101, 1, kNow + 2 * kPeriodNs));
  profile.addTrade(makeTrade(100, 1, kNow + 2 * kPeriodNs));
  for (const double price : {50.0, 100.0, 101.0, 150.0})
  {
    profile.addTrade(makeTrade(price, 1, kNow - 1));
    profile.addTrade(makeTrade(price, 1, kNow - 30 * kPeriodNs));
  }

  EXPECT_EQ(profile.numLevels(), 2u);
  EXPECT_EQ(profile.currentPeriod(), 2u);
  EXPECT_EQ(profile.tpoCountAt(px(100)), 2u);
  EXPECT_EQ(profile.tpoCountAt(px(101)), 1u);
  EXPECT_FALSE(tradedIn(profile, 100, 0));
  EXPECT_EQ(profile.levelAt(px(50)), nullptr);
  EXPECT_EQ(profile.lowPrice(), px(100));
  EXPECT_EQ(profile.highPrice(), px(101));
  EXPECT_EQ(profile.initialBalanceLow(), px(100));
  EXPECT_EQ(profile.initialBalanceHigh(), px(100));
  EXPECT_TRUE(profile.isPoorHigh());
  EXPECT_FALSE(profile.isPoorLow());
}

TEST(MarketProfileSession, WithoutAStartPeriodsAreMultiplesOfTheDurationSinceTheEpoch)
{
  for (const int minutes : {1, 7, 30, 45, 60, 1'440})
  {
    for (const bool explicitZero : {false, true})
    {
      SCOPED_TRACE(minutes);
      const int64_t durationNs = minutes * kMinuteNs;
      const int64_t boundary = kNow / durationNs * durationNs;

      MarketProfile<> profile;
      profile.setPeriodDuration(std::chrono::minutes(minutes));
      if (explicitZero)
      {
        profile.setSessionStart(0);
      }
      profile.addTrade(makeTrade(1, 1, kNow));
      EXPECT_EQ(profile.currentPeriod(), 0u);
      profile.addTrade(makeTrade(2, 1, boundary));
      profile.addTrade(makeTrade(3, 1, boundary + durationNs - 1));
      EXPECT_EQ(profile.currentPeriod(), 0u);
      profile.addTrade(makeTrade(4, 1, boundary + durationNs));
      EXPECT_EQ(profile.currentPeriod(), 1u);
      profile.addTrade(makeTrade(5, 1, boundary + 30 * durationNs));
      EXPECT_EQ(profile.currentPeriod(), 30u);

      ASSERT_EQ(profile.numLevels(), 5u);
      EXPECT_TRUE(tradedIn(profile, 1, 0));
      EXPECT_TRUE(tradedIn(profile, 2, 0));
      EXPECT_TRUE(tradedIn(profile, 3, 0));
      EXPECT_TRUE(tradedIn(profile, 4, 1));
      EXPECT_TRUE(tradedIn(profile, 5, 30));
    }
  }
}

TEST(MarketProfileSession, WithoutAStartAnEarlierTradeIsInTheFirstPeriod)
{
  MarketProfile<> profile;
  profile.addTrade(makeTrade(100, 1, kNow));
  profile.addTrade(makeTrade(101, 1, kNow + kPeriodNs));
  profile.addTrade(makeTrade(90, 1, kNow - kPeriodNs));
  profile.addTrade(makeTrade(80, 1, kNow - 500 * kPeriodNs));

  ASSERT_EQ(profile.numLevels(), 4u);
  EXPECT_EQ(profile.currentPeriod(), 1u);
  EXPECT_TRUE(tradedIn(profile, 90, 0));
  EXPECT_TRUE(tradedIn(profile, 80, 0));
  EXPECT_EQ(profile.tpoCountAt(px(80)), 1u);
  EXPECT_EQ(profile.initialBalanceLow(), px(80));

  // The earlier trades did not move the boundaries.
  profile.addTrade(makeTrade(102, 1, kNow + 2 * kPeriodNs));
  EXPECT_TRUE(tradedIn(profile, 102, 2));
}

TEST(MarketProfileSession, WithoutAStartClearBeginsTheSessionAgain)
{
  constexpr int64_t kDayNs = 1'440 * kMinuteNs;
  MarketProfile<> profile;
  for (const int64_t day : {0, 1, 7, -3})
  {
    SCOPED_TRACE(day);
    const int64_t first = kNow + day * kDayNs + 11 * kMinuteNs;
    const int64_t boundary = first / kPeriodNs * kPeriodNs;
    profile.addTrade(makeTrade(100, 1, first));
    EXPECT_EQ(profile.currentPeriod(), 0u);
    profile.addTrade(makeTrade(101, 1, boundary + kPeriodNs));
    EXPECT_EQ(profile.currentPeriod(), 1u);
    profile.addTrade(makeTrade(102, 1, boundary + 47 * kPeriodNs));
    EXPECT_EQ(profile.currentPeriod(), 47u);
    EXPECT_EQ(profile.initialBalanceLow(), px(100));
    EXPECT_EQ(profile.initialBalanceHigh(), px(101));
    profile.clear();
    EXPECT_EQ(profile.currentPeriod(), 0u);
  }
}

TEST(MarketProfileSession, AnExplicitStartStaysAfterClear)
{
  MarketProfile<> profile;
  profile.setSessionStart(kNow);
  profile.addTrade(makeTrade(100, 1, kNow + 5 * kPeriodNs));
  profile.clear();

  profile.addTrade(makeTrade(100, 1, kNow - 1));
  EXPECT_EQ(profile.numLevels(), 0u);

  profile.addTrade(makeTrade(100, 1, kNow + 48 * kPeriodNs));
  EXPECT_EQ(profile.currentPeriod(), 48u);
  EXPECT_TRUE(tradedIn(profile, 100, 48));
  EXPECT_EQ(profile.initialBalanceHigh(), Price{});
}

TEST(MarketProfileSession, ANewStartIsUsedAfterClear)
{
  for (const bool startFirst : {false, true})
  {
    MarketProfile<> profile;
    profile.setSessionStart(kNow);
    profile.addTrade(makeTrade(100, 1, kNow + 5 * kPeriodNs));

    const int64_t next = kNow + 48 * kPeriodNs + kMinuteNs;
    if (startFirst)
    {
      profile.setSessionStart(next);
      profile.clear();
    }
    else
    {
      profile.clear();
      profile.setSessionStart(next);
    }
    profile.addTrade(makeTrade(99, 1, next - 1));
    EXPECT_EQ(profile.numLevels(), 0u);
    profile.addTrade(makeTrade(100, 1, next + kPeriodNs - 1));
    EXPECT_EQ(profile.currentPeriod(), 0u);
    profile.addTrade(makeTrade(100, 1, next + kPeriodNs));
    EXPECT_EQ(profile.currentPeriod(), 1u);
  }
}

TEST(MarketProfileSession, APeriodDurationOfZeroIsOnePeriod)
{
  MarketProfile<> profile;
  profile.setPeriodDuration(std::chrono::minutes(0));
  for (int i = 0; i < 100; ++i)
  {
    profile.addTrade(makeTrade(100 + i % 2, 1, kNow + i * kPeriodNs));
  }
  EXPECT_EQ(profile.currentPeriod(), 0u);
  EXPECT_EQ(profile.tpoCountAt(px(100)), 1u);
  EXPECT_EQ(profile.tpoCountAt(px(101)), 1u);
  EXPECT_EQ(profile.initialBalanceLow(), px(100));
  EXPECT_EQ(profile.initialBalanceHigh(), px(101));

  profile.clear();
  profile.setSessionStart(kNow);
  profile.addTrade(makeTrade(100, 1, kNow - 1));
  EXPECT_EQ(profile.numLevels(), 0u);
  profile.addTrade(makeTrade(100, 1, kNow + 10 * kPeriodNs));
  EXPECT_EQ(profile.currentPeriod(), 0u);
  EXPECT_EQ(profile.numLevels(), 1u);
}

// ============================================================================
// MarketProfile: prices at and below zero
// ============================================================================

template <size_t Levels, size_t Periods>
void addPeriod(MarketProfile<Levels, Periods>& profile, int period, std::vector<double> prices)
{
  for (const double price : prices)
  {
    profile.addTrade(makeTrade(price, 1, period * kPeriodNs));
  }
}

TEST(MarketProfilePrices, HighAndLowWithNegativePrices)
{
  MarketProfile<> profile;
  addPeriod(profile, 0, {-5, -9, -2, -7});
  EXPECT_EQ(profile.highPrice(), px(-2));
  EXPECT_EQ(profile.lowPrice(), px(-9));
  EXPECT_EQ(profile.initialBalanceHigh(), px(-2));
  EXPECT_EQ(profile.initialBalanceLow(), px(-9));
  EXPECT_TRUE(profile.isPoorHigh());
  EXPECT_TRUE(profile.isPoorLow());

  addPeriod(profile, 1, {-9});
  EXPECT_TRUE(profile.isPoorHigh());
  EXPECT_FALSE(profile.isPoorLow());

  addPeriod(profile, 2, {-2, -20});
  EXPECT_FALSE(profile.isPoorHigh());
  EXPECT_TRUE(profile.isPoorLow());
  EXPECT_EQ(profile.lowPrice(), px(-20));
  EXPECT_EQ(profile.initialBalanceLow(), px(-9));
}

TEST(MarketProfilePrices, ZeroIsAPriceOfTheInitialBalance)
{
  std::vector<double> above{0, 3, 5};
  do
  {
    MarketProfile<> profile;
    addPeriod(profile, 0, above);
    addPeriod(profile, 2, {-4, 9});
    EXPECT_EQ(profile.initialBalanceLow(), Price{});
    EXPECT_EQ(profile.initialBalanceHigh(), px(5));
  } while (std::next_permutation(above.begin(), above.end()));

  std::vector<double> below{-5, -3, 0};
  do
  {
    MarketProfile<> profile;
    addPeriod(profile, 0, {below[0], below[1]});
    addPeriod(profile, 1, {below[2]});
    addPeriod(profile, 2, {-9, 4});
    EXPECT_EQ(profile.initialBalanceLow(), px(-5));
    EXPECT_EQ(profile.initialBalanceHigh(), Price{});
  } while (std::next_permutation(below.begin(), below.end()));
}

TEST(MarketProfilePrices, ZeroIsAHighAndALow)
{
  MarketProfile<> high;
  addPeriod(high, 0, {-1, 0, -2});
  addPeriod(high, 1, {-1, -2});
  EXPECT_EQ(high.highPrice(), Price{});
  EXPECT_EQ(high.lowPrice(), px(-2));
  EXPECT_TRUE(high.isPoorHigh());
  EXPECT_FALSE(high.isPoorLow());

  MarketProfile<> low;
  addPeriod(low, 0, {2, 0, 1});
  addPeriod(low, 1, {1, 2});
  EXPECT_EQ(low.highPrice(), px(2));
  EXPECT_EQ(low.lowPrice(), Price{});
  EXPECT_FALSE(low.isPoorHigh());
  EXPECT_TRUE(low.isPoorLow());

  ASSERT_NE(low.levelAt(Price{}), nullptr);
  EXPECT_EQ(low.tpoCountAt(Price{}), 1u);
}

// ============================================================================
// MarketProfile: POC and value area
// ============================================================================

// `count` TPOs at one price.
template <size_t Levels, size_t Periods>
void addTpos(MarketProfile<Levels, Periods>& profile, double price, int count)
{
  for (int period = 0; period < count; ++period)
  {
    profile.addTrade(makeTrade(price, 1, period * kPeriodNs));
  }
}

TEST(MarketProfileValueArea, PocIsTheFirstOfEqualLevels)
{
  MarketProfile<2, 4> profile;
  addTpos(profile, 95, 10);
  addTpos(profile, 105, 40);
  addTpos(profile, 100, 40);
  addTpos(profile, 110, 40);
  EXPECT_EQ(profile.poc(), px(105));

  addTpos(profile, 100, 41);
  EXPECT_EQ(profile.poc(), px(100));
}

TEST(MarketProfileValueArea, EmptyAndOneLevel)
{
  MarketProfile<> profile;
  EXPECT_EQ(profile.poc(), Price{});
  expectValueArea(profile, 0, 0);

  addTpos(profile, -3, 1);
  EXPECT_EQ(profile.poc(), px(-3));
  expectValueArea(profile, -3, -3);
}

TEST(MarketProfileValueArea, StartsAtTheFirstOfEqualPocs)
{
  MarketProfile<> profile;
  addTpos(profile, 110, 40);
  addTpos(profile, 100, 40);
  addTpos(profile, 105, 1);
  addTpos(profile, 111, 35);
  addTpos(profile, 112, 30);
  EXPECT_EQ(profile.poc(), px(110));
  // 40 + 35 + 30 of 146 is 71.9 %.
  expectValueArea(profile, 110, 112);
}

TEST(MarketProfileValueArea, GrowsToTheHeavierNeighbourAndDownOnATie)
{
  MarketProfile<> up;
  addTpos(up, 100, 50);
  addTpos(up, 101, 20);
  addTpos(up, 99, 10);
  addTpos(up, 98, 20);
  expectValueArea(up, 100, 101);

  MarketProfile<> tie;
  addTpos(tie, 101, 20);
  addTpos(tie, 100, 50);
  addTpos(tie, 99, 20);
  addTpos(tie, 102, 10);
  expectValueArea(tie, 99, 100);
}

TEST(MarketProfileValueArea, MatchesTheModelOnRandomProfiles)
{
  for (uint32_t seed = 0; seed < 150; ++seed)
  {
    SCOPED_TRACE(seed);
    std::mt19937 rng(seed);
    auto prices = shuffledPrices(-40, 81, seed);
    prices.resize(1 + rng() % (seed % 2 == 0 ? 6 : prices.size()));

    // Twenties of TPOs at every level: no area then ends within one TPO of 70 %.
    std::vector<std::pair<int, int>> trades;
    for (const int price : prices)
    {
      const int first = static_cast<int>(rng() % 20);
      const int count = 20 * (1 + static_cast<int>(rng() % 4));
      for (int period = first; period < first + count; ++period)
      {
        trades.emplace_back(price, period);
      }
    }
    std::shuffle(trades.begin(), trades.end(), rng);

    MarketProfile<16, 26> profile;
    profile.setSessionStart(kNow);
    std::map<int, int64_t> weights;
    std::vector<int> arrival;
    for (const auto& [price, period] : trades)
    {
      profile.addTrade(makeTrade(price, 1, kNow + period * kPeriodNs + rng() % kMinuteNs));
      if (++weights[price] == 1)
      {
        arrival.push_back(price);
      }
    }

    const int poc = pocByHand(weights, arrival);
    const auto [low, high] = valueAreaByHand(weights, poc);
    ASSERT_EQ(profile.numLevels(), prices.size());
    ASSERT_EQ(profile.poc(), px(poc));
    ASSERT_EQ(profile.valueAreaLow(), px(low));
    ASSERT_EQ(profile.valueAreaHigh(), px(high));
    ASSERT_LE(profile.valueAreaLow(), profile.poc());
    ASSERT_GE(profile.valueAreaHigh(), profile.poc());
  }
}

TEST(MarketProfileValueArea, HoldsAtLeastSeventyPercentOfTheTpos)
{
  // Of 5 TPOs, 3 are 60 % and 4 are 80 %.
  MarketProfile<> small;
  addTpos(small, 100, 3);
  addTpos(small, 101, 1);
  addTpos(small, 102, 1);
  expectValueArea(small, 100, 101);

  // Of 6 TPOs, 4 are 66.7 % and 5 are 83.3 %.
  MarketProfile<> six;
  addTpos(six, 100, 4);
  addTpos(six, 101, 1);
  addTpos(six, 102, 1);
  expectValueArea(six, 100, 101);

  // Of 90 TPOs, 62 are 68.9 % and 63 are 70 %.
  MarketProfile<> exact;
  addTpos(exact, 100, 62);
  for (int price = 101; price <= 128; ++price)
  {
    addTpos(exact, price, 1);
  }
  expectValueArea(exact, 100, 101);
}

}  // namespace
