/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/execution/live_queue_position_estimator.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <map>
#include <new>
#include <random>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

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
// Blocks taken and not given back.
int64_t gHeld = 0;
}  // namespace

void* operator new(std::size_t size)
{
  void* block = std::malloc(size == 0 ? 1 : size);
  if (block == nullptr)
  {
    throw std::bad_alloc();
  }
  ++gHeld;
  return block;
}
void operator delete(void* p) noexcept
{
  gHeld -= p != nullptr ? 1 : 0;
  std::free(p);
}
void operator delete(void* p, std::size_t) noexcept { operator delete(p); }
#endif

using namespace lrvx;

namespace
{
constexpr SymbolId BTC = 1;
constexpr SymbolId ETH = 2;
constexpr int64_t SEC = 1'000'000'000LL;

const Price kPrice = Price::fromDouble(50000.0);
const Price kBelow = Price::fromDouble(49999.0);

Quantity lots(double q) { return Quantity::fromDouble(q); }

// The queue unit by unit: each unit of a trade takes the first volume in the
// line, the market's or one of ours.
class PlainQueue
{
 public:
  using LevelAt = std::tuple<SymbolId, Side, int64_t>;

  struct Entry
  {
    OrderId id{};
    LevelAt level;
    int64_t quantity{};
    int64_t remaining{};
    int64_t ahead{};
    double confidence{1.0};
    int64_t lastUpdateNs{};
    int64_t hidden{};
  };

  PlainQueue(HiddenOrderPolicy policy, double shrinkFactor)
      : _policy(policy), _shrinkFactor(shrinkFactor)
  {
  }

  void place(const LevelAt& level, OrderId id, int64_t quantity, int64_t levelQty, int64_t tsNs)
  {
    drop(id);
    resize(level, levelQty);
    _line.push_back({.id = id,
                     .level = level,
                     .quantity = quantity,
                     .remaining = quantity,
                     .ahead = levelQty,
                     .lastUpdateNs = tsNs});
  }

  void drop(OrderId id)
  {
    std::erase_if(_line, [&](const Entry& e)
                  { return e.id == id; });
  }

  void filled(OrderId id, int64_t cumulative, int64_t tsNs)
  {
    for (Entry& e : _line)
    {
      e.lastUpdateNs = e.id == id ? tsNs : e.lastUpdateNs;
    }
    std::erase_if(_line, [&](const Entry& e)
                  { return e.id == id && cumulative >= e.quantity; });
  }

  void trade(SymbolId symbol, int64_t priceRaw, int64_t qty, int64_t tsNs, bool flaggedHidden)
  {
    const LevelAt levels[] = {{symbol, Side::BUY, priceRaw}, {symbol, Side::SELL, priceRaw}};
    int64_t hidden = 0;
    if (_policy == HiddenOrderPolicy::TrustTradeFlag && flaggedHidden)
    {
      hidden = qty;
    }
    else if (_policy == HiddenOrderPolicy::InferIfTradeExceedsVisible)
    {
      const int64_t bid = shown(levels[0]);
      const int64_t ask = shown(levels[1]);
      const bool atBid = bid > 0 && (ask == 0 || bid <= ask);
      const int64_t visible = atBid ? bid : ask;
      int64_t all = visible;
      for (const Entry& e : _line)
      {
        all += e.level == levels[atBid ? 0 : 1] ? e.remaining : 0;
      }
      hidden = visible > 0 && qty > all ? qty - visible : 0;
    }
    for (const LevelAt& level : levels)
    {
      for (int64_t unit = 0; unit < qty - hidden; ++unit)
      {
        takeOne(level);
      }
      _market[level] = std::max<int64_t>(0, _market[level] - (qty - hidden));
    }
    std::erase_if(_line, [](const Entry& e)
                  { return e.remaining == 0; });
    for (Entry& e : _line)
    {
      if (e.level == levels[0] || e.level == levels[1])
      {
        e.lastUpdateNs = tsNs;
        e.hidden += hidden;
      }
    }
  }

  void show(const LevelAt& level, int64_t levelQty, int64_t tsNs)
  {
    if (levelQty < _market[level])
    {
      for (Entry& e : _line)
      {
        if (e.level == level)
        {
          e.confidence *= _shrinkFactor;
          e.lastUpdateNs = tsNs;
        }
      }
    }
    resize(level, levelQty);
  }

  int64_t market(const LevelAt& level) { return _market[level]; }
  size_t size() const { return _line.size(); }

  const Entry* find(OrderId id) const
  {
    const auto at = std::ranges::find(_line, id, &Entry::id);
    return at == _line.end() ? nullptr : &*at;
  }

 private:
  // Only levels with an order of ours are followed.
  int64_t shown(const LevelAt& level)
  {
    const bool followed = std::ranges::any_of(_line, [&](const Entry& e)
                                              { return e.level == level; });
    return followed ? _market[level] : 0;
  }

  void takeOne(const LevelAt& level)
  {
    for (Entry& e : _line)
    {
      if (e.level != level)
      {
        continue;
      }
      if (e.ahead > 0)
      {
        // Whoever stands further back has that unit in front as well.
        for (Entry& behind : _line)
        {
          behind.ahead -= behind.level == level && behind.ahead > 0 ? 1 : 0;
        }
        return;
      }
      if (e.remaining > 0)
      {
        --e.remaining;
        return;
      }
    }
  }

  void resize(const LevelAt& level, int64_t levelQty)
  {
    const int64_t before = _market[level];
    for (Entry& e : _line)
    {
      if (e.level == level && (levelQty == 0 || levelQty < before))
      {
        e.ahead = levelQty == 0 ? 0 : e.ahead * levelQty / before;
      }
    }
    _market[level] = levelQty;
  }

  HiddenOrderPolicy _policy;
  double _shrinkFactor;
  std::vector<Entry> _line;
  std::map<LevelAt, int64_t> _market;
};
}  // namespace

TEST(LiveQueuePositionEstimator, PlacementCapturesArrivalQueue)
{
  LiveQueuePositionEstimator est;
  est.onOrderPlaced(BTC, Side::BUY, Price::fromDouble(50000.0),
                    /*orderId=*/1, Quantity::fromDouble(0.5),
                    /*levelQtyNow=*/Quantity::fromDouble(2.0),
                    /*tsNs=*/0);

  auto snap = est.snapshot(1);
  ASSERT_TRUE(snap.has_value());
  EXPECT_EQ(snap->orderId, 1u);
  // We arrived behind 2.0 units of resting volume.
  EXPECT_EQ(snap->queueAheadEst.toDouble(), 2.0);
  EXPECT_GT(snap->confidence, 0.99);
}

TEST(LiveQueuePositionEstimator, TradeDeductsQueueAhead)
{
  LiveQueuePositionEstimator est;
  est.onOrderPlaced(BTC, Side::BUY, Price::fromDouble(50000.0),
                    1, Quantity::fromDouble(0.5),
                    Quantity::fromDouble(2.0), 0);

  // 1.0 unit trades through the level — half of the queue ahead
  // of us should be gone.
  est.onTrade(BTC, Price::fromDouble(50000.0), Quantity::fromDouble(1.0), 1 * SEC);

  auto snap = est.snapshot(1);
  ASSERT_TRUE(snap.has_value());
  EXPECT_EQ(snap->queueAheadEst.toDouble(), 1.0);
  // Trade-attributed deductions don't degrade confidence on their
  // own (modulo time decay).
  EXPECT_GT(snap->confidence, 0.95);
}

TEST(LiveQueuePositionEstimator, ProportionalShrinkDropsConfidence)
{
  LiveQueuePositionEstimator est;
  est.setShrinkAttributionFactor(0.5);
  est.onOrderPlaced(BTC, Side::BUY, Price::fromDouble(50000.0),
                    1, Quantity::fromDouble(0.5),
                    Quantity::fromDouble(2.0), 0);

  // Level shrinks from 2.0 -> 1.0 without a trade explaining it ⇒
  // cancellation attribution. Confidence drops by the configured
  // shrink factor.
  est.onLevelUpdate(BTC, Side::BUY, Price::fromDouble(50000.0),
                    Quantity::fromDouble(1.0), 1 * SEC);

  auto snap = est.snapshot(1);
  ASSERT_TRUE(snap.has_value());
  // 0.5 (default decay over 1s of 60s half-life is negligible).
  EXPECT_NEAR(snap->confidence, 0.5, 0.02);
  // Queue-ahead also drops via the proportional-shrink heuristic.
  EXPECT_LT(snap->queueAheadEst.toDouble(), 2.0);
}

TEST(LiveQueuePositionEstimator, AShrinkIsSharedAtAnySizeOfTheLevel)
{
  for (const double unit : {0.001, 1.0, 50.0, 1e4, 1e7})
  {
    SCOPED_TRACE(unit);
    LiveQueuePositionEstimator est;
    const Price price = Price::fromDouble(50000.0);
    est.onOrderPlaced(BTC, Side::BUY, price, 1, Quantity::fromDouble(unit),
                      Quantity::fromDouble(100 * unit), 0);
    est.onOrderPlaced(BTC, Side::BUY, price, 2, Quantity::fromDouble(unit),
                      Quantity::fromDouble(300 * unit), 0);
    est.onLevelUpdate(BTC, Side::BUY, price, Quantity::fromDouble(300 * unit), SEC);
    est.onLevelUpdate(BTC, Side::BUY, price, Quantity::fromDouble(260 * unit), SEC);
    // 260 of 300 are left, whoever of us waits there.
    EXPECT_EQ(est.snapshot(1)->queueAheadEst.raw(), Quantity::fromDouble(100 * unit).raw() * 13 / 15);
    EXPECT_EQ(est.snapshot(2)->queueAheadEst.raw(), Quantity::fromDouble(260 * unit).raw());
  }
}

TEST(LiveQueuePositionEstimator, TimeDecayReducesConfidence)
{
  LiveQueuePositionEstimator est;
  est.setConfidenceHalfLifeNs(SEC);  // 1-second half-life

  est.onOrderPlaced(BTC, Side::BUY, Price::fromDouble(50000.0),
                    1, Quantity::fromDouble(0.5),
                    Quantity::fromDouble(2.0), 0);

  // Query 2 seconds later — confidence should be ~0.25 (two half-lives).
  auto snap = est.snapshot(1, /*nowNs=*/2 * SEC);
  ASSERT_TRUE(snap.has_value());
  EXPECT_NEAR(snap->confidence, 0.25, 0.02);
}

TEST(LiveQueuePositionEstimator, OrderRemovedOnCancel)
{
  LiveQueuePositionEstimator est;
  est.onOrderPlaced(BTC, Side::BUY, Price::fromDouble(50000.0),
                    1, Quantity::fromDouble(0.5),
                    Quantity::fromDouble(2.0), 0);
  EXPECT_EQ(est.trackedOrderCount(), 1u);

  est.onOrderCancelled(1, 1 * SEC);
  EXPECT_EQ(est.trackedOrderCount(), 0u);
  EXPECT_FALSE(est.snapshot(1).has_value());
}

TEST(LiveQueuePositionEstimator, OrderRemovedOnFullFill)
{
  LiveQueuePositionEstimator est;
  est.onOrderPlaced(BTC, Side::BUY, Price::fromDouble(50000.0),
                    1, Quantity::fromDouble(0.5),
                    Quantity::fromDouble(2.0), 0);

  // Queue ahead drains and our order fully fills. The tracker's
  // onTrade applies fills to waiting orders; calling onOrderFilled
  // with the cumulative fill triggers removal once total is met.
  est.onTrade(BTC, Price::fromDouble(50000.0), Quantity::fromDouble(2.5), 1 * SEC);
  est.onOrderFilled(1, Quantity::fromDouble(0.5), 1 * SEC);

  EXPECT_FALSE(est.snapshot(1).has_value());
}

TEST(LiveQueuePositionEstimator, ATradeThatFillsTheOrderRemovesIt)
{
  LiveQueuePositionEstimator est;
  est.onOrderPlaced(BTC, Side::BUY, Price::fromDouble(50000.0),
                    1, Quantity::fromDouble(0.5),
                    Quantity::fromDouble(2.0), 0);
  est.onTrade(BTC, Price::fromDouble(50000.0), Quantity::fromDouble(2.4), 1 * SEC);
  EXPECT_TRUE(est.snapshot(1).has_value());
  est.onTrade(BTC, Price::fromDouble(50000.0), Quantity::fromDouble(0.1), 2 * SEC);
  EXPECT_FALSE(est.snapshot(1).has_value());
}

TEST(LiveQueuePositionEstimator, MultipleOrdersTrackedIndependently)
{
  LiveQueuePositionEstimator est;
  est.onOrderPlaced(BTC, Side::BUY, Price::fromDouble(50000.0),
                    1, Quantity::fromDouble(0.5),
                    Quantity::fromDouble(2.0), 0);
  est.onOrderPlaced(BTC, Side::BUY, Price::fromDouble(49999.0),
                    2, Quantity::fromDouble(0.3),
                    Quantity::fromDouble(1.5), 0);

  EXPECT_EQ(est.trackedOrderCount(), 2u);

  // Trade hits only the better-priced level.
  est.onTrade(BTC, Price::fromDouble(50000.0), Quantity::fromDouble(0.5), 1 * SEC);

  auto a = est.snapshot(1);
  auto b = est.snapshot(2);
  ASSERT_TRUE(a.has_value());
  ASSERT_TRUE(b.has_value());
  EXPECT_LT(a->queueAheadEst.toDouble(), 2.0);
  EXPECT_EQ(b->queueAheadEst.toDouble(), 1.5);  // untouched
}

TEST(LiveQueuePositionEstimator, ConfidenceClampedToUnitInterval)
{
  LiveQueuePositionEstimator est;
  est.onOrderPlaced(BTC, Side::BUY, Price::fromDouble(50000.0),
                    1, Quantity::fromDouble(0.5),
                    Quantity::fromDouble(2.0), 0);
  // Many shrinks should not push confidence negative.
  for (int i = 0; i < 100; ++i)
  {
    est.onLevelUpdate(BTC, Side::BUY, Price::fromDouble(50000.0),
                      Quantity::fromDouble(0.0), 1 * SEC);
    est.onLevelUpdate(BTC, Side::BUY, Price::fromDouble(50000.0),
                      Quantity::fromDouble(2.0), 1 * SEC);
  }
  auto snap = est.snapshot(1, 0);
  if (snap.has_value())
  {
    EXPECT_GE(snap->confidence, 0.0);
    EXPECT_LE(snap->confidence, 1.0);
  }
}

TEST(LiveQueuePositionEstimator, APartialFillKeepsTheOrder)
{
  LiveQueuePositionEstimator est;
  // The order is larger than the volume it stands behind.
  est.onOrderPlaced(BTC, Side::BUY, kPrice, 1, lots(5.0), lots(2.0), 0);

  est.onOrderFilled(1, lots(2.0), 1 * SEC);
  ASSERT_TRUE(est.snapshot(1).has_value());
  EXPECT_EQ(est.snapshot(1)->lastUpdateNs, 1 * SEC);
  est.onOrderFilled(1, lots(4.999), 2 * SEC);
  ASSERT_TRUE(est.snapshot(1).has_value());
  EXPECT_EQ(est.snapshot(1)->lastUpdateNs, 2 * SEC);
  EXPECT_EQ(est.trackedOrderCount(), 1u);

  est.onOrderFilled(1, lots(5.0), 3 * SEC);
  EXPECT_FALSE(est.snapshot(1).has_value());
  EXPECT_EQ(est.trackedOrderCount(), 0u);
}

TEST(LiveQueuePositionEstimator, AReportedFillUpToTheQuantityDropsTheOrder)
{
  for (const double reported : {0.5, 0.6})
  {
    SCOPED_TRACE(reported);
    LiveQueuePositionEstimator est;
    // The volume at the level says nothing about the size of the order.
    est.onOrderPlaced(BTC, Side::BUY, kPrice, 1, lots(0.5), lots(100.0), 0);
    est.onOrderPlaced(BTC, Side::BUY, kPrice, 2, lots(0.5), lots(100.0), 0);
    est.onOrderFilled(1, lots(reported), SEC);
    EXPECT_FALSE(est.snapshot(1).has_value());
    EXPECT_TRUE(est.snapshot(2).has_value());
    EXPECT_EQ(est.trackedOrderCount(), 1u);
  }
}

TEST(LiveQueuePositionEstimator, APartialFillAtAnEmptyLevelKeepsTheOrder)
{
  LiveQueuePositionEstimator est;
  est.onOrderPlaced(BTC, Side::BUY, kPrice, 1, lots(1.0), lots(0.0), 0);
  est.onOrderFilled(1, lots(0.25), SEC);
  EXPECT_TRUE(est.snapshot(1).has_value());
  EXPECT_EQ(est.trackedOrderCount(), 1u);
}

TEST(LiveQueuePositionEstimator, AnOrderTheTradesFilledIsNoLongerCounted)
{
  LiveQueuePositionEstimator est;
  est.onOrderPlaced(BTC, Side::BUY, kPrice, 1, lots(0.5), lots(2.0), 0);
  est.onTrade(BTC, kPrice, lots(2.25), 1 * SEC);
  EXPECT_EQ(est.trackedOrderCount(), 1u);
  est.onTrade(BTC, kPrice, lots(0.25), 2 * SEC);
  EXPECT_EQ(est.trackedOrderCount(), 0u);

  // The report of the fill comes after the trade.
  est.onOrderFilled(1, lots(0.5), 2 * SEC);
  est.onOrderCancelled(1, 2 * SEC);
  EXPECT_EQ(est.trackedOrderCount(), 0u);
}

TEST(LiveQueuePositionEstimator, FilledOrdersAreNotKept)
{
  LiveQueuePositionEstimator est;
  est.onOrderPlaced(BTC, Side::BUY, kBelow, 1'000'000, lots(1.0), lots(1.0), 0);
  for (OrderId id = 1; id <= 3000; ++id)
  {
    const Side side = id % 2 == 0 ? Side::BUY : Side::SELL;
    est.onOrderPlaced(BTC, side, kPrice, id, lots(0.5), lots(2.0), 0);
    ASSERT_EQ(est.trackedOrderCount(), 2u);
    switch (id % 3)
    {
      case 0:
        est.onTrade(BTC, kPrice, lots(2.5), SEC);
        break;
      case 1:
        est.onOrderFilled(id, lots(0.5), SEC);
        break;
      default:
        est.onOrderCancelled(id, SEC);
        break;
    }
    ASSERT_EQ(est.trackedOrderCount(), 1u);
  }
  EXPECT_TRUE(est.snapshot(1'000'000).has_value());
}

TEST(LiveQueuePositionEstimator, AnOrderPlacedAgainStartsOver)
{
  LiveQueuePositionEstimator est;
  est.setHiddenOrderPolicy(HiddenOrderPolicy::TrustTradeFlag);
  est.onOrderPlaced(BTC, Side::BUY, kPrice, 1, lots(5.0), lots(2.0), 0);
  est.onLevelUpdate(BTC, Side::BUY, kPrice, lots(1.0), 1 * SEC);
  est.onTradeWithFlag(BTC, kPrice, lots(1.0), 2 * SEC, /*isHidden=*/true);

  est.onOrderPlaced(ETH, Side::SELL, kBelow, 1, lots(0.5), lots(3.0), 3 * SEC);
  EXPECT_EQ(est.trackedOrderCount(), 1u);
  const auto snap = est.snapshot(1);
  ASSERT_TRUE(snap.has_value());
  EXPECT_EQ(snap->queueAheadEst, lots(3.0));
  EXPECT_EQ(snap->confidence, 1.0);
  EXPECT_EQ(snap->lastUpdateNs, 3 * SEC);
  EXPECT_EQ(snap->hiddenVolumeSeen, lots(0.0));

  // Nothing at the place it left is about it any more.
  est.onTradeWithFlag(BTC, kPrice, lots(9.0), 4 * SEC, /*isHidden=*/true);
  est.onTrade(BTC, kPrice, lots(9.0), 5 * SEC);
  est.onLevelUpdate(BTC, Side::BUY, kPrice, lots(0.0), 6 * SEC);
  EXPECT_EQ(est.snapshot(1)->lastUpdateNs, 3 * SEC);
  EXPECT_EQ(est.snapshot(1)->hiddenVolumeSeen, lots(0.0));

  est.onTrade(ETH, kBelow, lots(1.0), 7 * SEC);
  EXPECT_EQ(est.snapshot(1)->lastUpdateNs, 7 * SEC);
  EXPECT_EQ(est.snapshot(1)->queueAheadEst, lots(2.0));

  // The new quantity is the one a fill is measured against.
  est.onOrderFilled(1, lots(0.5), 8 * SEC);
  EXPECT_EQ(est.trackedOrderCount(), 0u);
}

TEST(LiveQueuePositionEstimator, AnOrderPlacedAgainAtItsPriceGoesToTheBack)
{
  LiveQueuePositionEstimator est;
  est.onOrderPlaced(BTC, Side::BUY, kPrice, 1, lots(1.0), lots(2.0), 0);
  est.onOrderPlaced(BTC, Side::BUY, kPrice, 2, lots(1.0), lots(2.0), 0);
  est.onOrderPlaced(BTC, Side::BUY, kPrice, 1, lots(1.0), lots(2.0), SEC);
  EXPECT_EQ(est.trackedOrderCount(), 2u);

  est.onTrade(BTC, kPrice, lots(3.0), 2 * SEC);
  EXPECT_TRUE(est.snapshot(1).has_value());
  EXPECT_FALSE(est.snapshot(2).has_value());
}

TEST(LiveQueuePositionEstimator, ATradeUpdatesTheOrdersAtItsPriceAndSymbolOnly)
{
  LiveQueuePositionEstimator est;
  est.onOrderPlaced(BTC, Side::BUY, kPrice, 1, lots(1.0), lots(9.0), 1);
  est.onOrderPlaced(BTC, Side::SELL, kPrice, 2, lots(1.0), lots(9.0), 2);
  est.onOrderPlaced(BTC, Side::BUY, kBelow, 3, lots(1.0), lots(9.0), 3);
  est.onOrderPlaced(ETH, Side::BUY, kPrice, 4, lots(1.0), lots(9.0), 4);

  est.onTrade(BTC, kPrice, lots(1.0), SEC);
  EXPECT_EQ(est.snapshot(1)->lastUpdateNs, SEC);
  EXPECT_EQ(est.snapshot(2)->lastUpdateNs, SEC);
  EXPECT_EQ(est.snapshot(3)->lastUpdateNs, 3);
  EXPECT_EQ(est.snapshot(4)->lastUpdateNs, 4);
}

TEST(LiveQueuePositionEstimator, ACancellationUpdatesTheOrdersOfItsLevelOnly)
{
  LiveQueuePositionEstimator est;
  est.setShrinkAttributionFactor(0.5);
  est.onOrderPlaced(BTC, Side::BUY, kPrice, 1, lots(1.0), lots(8.0), 1);
  est.onOrderPlaced(BTC, Side::SELL, kPrice, 2, lots(1.0), lots(8.0), 2);
  est.onOrderPlaced(BTC, Side::BUY, kBelow, 3, lots(1.0), lots(8.0), 3);
  est.onOrderPlaced(ETH, Side::BUY, kPrice, 4, lots(1.0), lots(8.0), 4);

  est.onLevelUpdate(BTC, Side::BUY, kPrice, lots(4.0), SEC);
  EXPECT_EQ(est.snapshot(1)->lastUpdateNs, SEC);
  EXPECT_EQ(est.snapshot(1)->confidence, 0.5);
  for (const OrderId other : {2, 3, 4})
  {
    SCOPED_TRACE(other);
    EXPECT_EQ(est.snapshot(other)->lastUpdateNs, static_cast<int64_t>(other));
    EXPECT_EQ(est.snapshot(other)->confidence, 1.0);
    EXPECT_EQ(est.snapshot(other)->queueAheadEst, lots(8.0));
  }
}

TEST(LiveQueuePositionEstimator, MatchesAPlainQueueUnderRandomEvents)
{
  constexpr HiddenOrderPolicy kHidden[] = {HiddenOrderPolicy::Ignore,
                                           HiddenOrderPolicy::TrustTradeFlag,
                                           HiddenOrderPolicy::InferIfTradeExceedsVisible};
  constexpr OrderId kIds = 8;
  const std::vector<PlainQueue::LevelAt> levels{
      {BTC, Side::BUY, kPrice.raw()},
      {BTC, Side::SELL, kPrice.raw()},
      {BTC, Side::BUY, kBelow.raw()},
      {ETH, Side::BUY, kPrice.raw()},
  };
  std::mt19937_64 rng(7);
  const auto pick = [&](int64_t lo, int64_t hi)
  { return std::uniform_int_distribution<int64_t>(lo, hi)(rng); };

  for (int run = 0; run < 300; ++run)
  {
    const HiddenOrderPolicy policy = kHidden[run % 3];
    LiveQueuePositionEstimator est;
    est.setHiddenOrderPolicy(policy);
    est.setShrinkAttributionFactor(0.5);
    PlainQueue model(policy, 0.5);
    for (int64_t now = 1; now <= 200; ++now)
    {
      SCOPED_TRACE("run " + std::to_string(run) + ", step " + std::to_string(now));
      const auto& level = levels[pick(0, 3)];
      const auto& [symbol, side, priceRaw] = level;
      const Price price = Price::fromRaw(priceRaw);
      const OrderId id = static_cast<OrderId>(pick(1, kIds));
      const int64_t event = pick(0, 9);
      if (event < 3)
      {
        const int64_t qty = pick(1, 6);
        const int64_t shown = model.market(level) + pick(0, 5);
        est.onOrderPlaced(symbol, side, price, id, Quantity::fromRaw(qty),
                          Quantity::fromRaw(shown), now);
        model.place(level, id, qty, shown, now);
      }
      else if (event < 4)
      {
        est.onOrderCancelled(id, now);
        model.drop(id);
      }
      else if (event < 5)
      {
        const int64_t cumulative = pick(1, 7);
        est.onOrderFilled(id, Quantity::fromRaw(cumulative), now);
        model.filled(id, cumulative, now);
      }
      else if (event < 8)
      {
        const int64_t qty = pick(1, 9);
        const bool hidden = pick(0, 1) == 1;
        est.onTradeWithFlag(symbol, price, Quantity::fromRaw(qty), now, hidden);
        model.trade(symbol, priceRaw, qty, now, hidden);
      }
      else if (model.market(level) > 0 || pick(0, 1) == 1)
      {
        const int64_t shown = pick(0, 12);
        est.onLevelUpdate(symbol, side, price, Quantity::fromRaw(shown), now);
        model.show(level, shown, now);
      }

      ASSERT_EQ(est.trackedOrderCount(), model.size());
      for (OrderId other = 1; other <= kIds; ++other)
      {
        SCOPED_TRACE("order " + std::to_string(other));
        const PlainQueue::Entry* expected = model.find(other);
        const auto snap = est.snapshot(other);
        ASSERT_EQ(snap.has_value(), expected != nullptr);
        if (expected != nullptr)
        {
          ASSERT_EQ(snap->queueAheadEst.raw(), expected->ahead);
          ASSERT_EQ(snap->confidence, expected->confidence);
          ASSERT_EQ(snap->lastUpdateNs, expected->lastUpdateNs);
          ASSERT_EQ(snap->hiddenVolumeSeen.raw(), expected->hidden);
        }
      }
    }
  }
}

// 6 of the 10 ahead of the first order were cancelled. The level size given
// with a second order is the first to show it.
TEST(LiveQueuePositionEstimator, ACancelShownByAPlacementCostsConfidenceLikeAnyOther)
{
  LiveQueuePositionEstimator byUpdate, byPlacement;
  for (auto* e : {&byUpdate, &byPlacement})
  {
    e->setConfidenceHalfLifeNs(0);
    e->onOrderPlaced(BTC, Side::BUY, kPrice, 1, lots(1), lots(10), 100);
  }
  byUpdate.onLevelUpdate(BTC, Side::BUY, kPrice, lots(4), 200);
  byUpdate.onOrderPlaced(BTC, Side::BUY, kPrice, 2, lots(1), lots(4), 200);
  byPlacement.onOrderPlaced(BTC, Side::BUY, kPrice, 2, lots(1), lots(4), 200);
  byPlacement.onLevelUpdate(BTC, Side::BUY, kPrice, lots(4), 201);

  const auto a = byUpdate.snapshot(1), b = byPlacement.snapshot(1);
  ASSERT_TRUE(a && b);
  EXPECT_EQ(b->queueAheadEst.toDouble(), a->queueAheadEst.toDouble());
  EXPECT_DOUBLE_EQ(b->confidence, a->confidence);
  EXPECT_EQ(b->lastUpdateNs, a->lastUpdateNs);
}

TEST(LiveQueuePositionEstimator, TheDecayIsMeasuredFromThePlacement)
{
  // Two years into the epoch, as a feed would stamp it.
  constexpr int64_t kPlaced = 63'072'000 * SEC;
  LiveQueuePositionEstimator est;
  est.setConfidenceHalfLifeNs(SEC);
  est.onOrderPlaced(BTC, Side::BUY, kPrice, 1, lots(0.5), lots(2.0), kPlaced);
  EXPECT_EQ(est.snapshot(1, kPlaced)->confidence, 1.0);
  EXPECT_NEAR(est.snapshot(1, kPlaced + SEC)->confidence, 0.5, 1e-6);
  EXPECT_NEAR(est.snapshot(1, kPlaced + 2 * SEC)->confidence, 0.25, 1e-6);

  // Placed again, it starts from there.
  est.onOrderPlaced(BTC, Side::BUY, kPrice, 1, lots(0.5), lots(2.0), kPlaced + 10 * SEC);
  EXPECT_NEAR(est.snapshot(1, kPlaced + 11 * SEC)->confidence, 0.5, 1e-6);
}

#if !LRVX_TEST_UNDER_SANITIZER
// Whatever is kept of an order that is over, a trade at its price walks past.
TEST(LiveQueuePositionEstimator, NothingIsKeptOfOrdersThatAreOver)
{
  using End = std::function<void(LiveQueuePositionEstimator&, OrderId, Price)>;
  const std::pair<const char*, End> ends[] = {
      {"trade", [](auto& est, OrderId, Price at)
       { est.onTrade(BTC, at, lots(2.5), SEC); }},
      {"fill", [](auto& est, OrderId id, Price)
       { est.onOrderFilled(id, lots(0.5), SEC); }},
      {"cancel", [](auto& est, OrderId id, Price)
       { est.onOrderCancelled(id, SEC); }},
  };
  for (const auto& [name, end] : ends)
  {
    for (const bool ownPrice : {false, true})
    {
      SCOPED_TRACE(std::string(name) + (ownPrice ? ", each at a price of its own" : ", one price"));
      LiveQueuePositionEstimator est;
      OrderId id = 0;
      const auto rounds = [&]
      {
        for (int i = 0; i < 1000; ++i)
        {
          ++id;
          const Price at = Price::fromRaw(kPrice.raw() + (ownPrice ? static_cast<int64_t>(id) : 0));
          est.onOrderPlaced(BTC, Side::BUY, at, id, lots(0.5), lots(2.0), 0);
          end(est, id, at);
          est.onLevelUpdate(BTC, Side::BUY, at, lots(0.0), SEC);
        }
      };
      // The first rounds size the tables.
      rounds();
      const int64_t before = gHeld;
      rounds();
      const int64_t after = gHeld;
      EXPECT_EQ(after, before);
      EXPECT_EQ(est.trackedOrderCount(), 0u);
    }
  }
}
#endif
