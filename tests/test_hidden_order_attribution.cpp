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

using namespace lrvx;

namespace
{
constexpr SymbolId BTC = 1;
constexpr SymbolId ETH = 2;
constexpr int64_t SEC = 1'000'000'000LL;
}  // namespace

TEST(HiddenOrderAttribution, IgnoreModePreservesLegacyBehaviour)
{
  LiveQueuePositionEstimator est;
  est.setHiddenOrderPolicy(HiddenOrderPolicy::Ignore);
  est.onOrderPlaced(BTC, Side::BUY, Price::fromDouble(50000.0),
                    /*orderId=*/1, Quantity::fromDouble(0.5),
                    /*levelQtyNow=*/Quantity::fromDouble(2.0), 0);

  est.onTradeWithFlag(BTC, Price::fromDouble(50000.0),
                      Quantity::fromDouble(1.0), 1 * SEC, /*isHidden=*/true);

  auto snap = est.snapshot(1);
  ASSERT_TRUE(snap.has_value());
  // Ignore mode treats flagged trade as visible — queue-ahead drops.
  EXPECT_LT(snap->queueAheadEst.toDouble(), 2.0);
  EXPECT_EQ(snap->hiddenVolumeSeen.toDouble(), 0.0);
}

TEST(HiddenOrderAttribution, TrustTradeFlagSkipsHiddenDeduction)
{
  LiveQueuePositionEstimator est;
  est.setHiddenOrderPolicy(HiddenOrderPolicy::TrustTradeFlag);
  est.onOrderPlaced(BTC, Side::BUY, Price::fromDouble(50000.0), 1,
                    Quantity::fromDouble(0.5), Quantity::fromDouble(2.0), 0);

  // Hidden-flagged trade: queue-ahead unchanged.
  est.onTradeWithFlag(BTC, Price::fromDouble(50000.0),
                      Quantity::fromDouble(1.0), 1 * SEC, /*isHidden=*/true);

  auto snap = est.snapshot(1);
  ASSERT_TRUE(snap.has_value());
  EXPECT_EQ(snap->queueAheadEst.toDouble(), 2.0);
  EXPECT_EQ(snap->hiddenVolumeSeen.toDouble(), 1.0);
}

TEST(HiddenOrderAttribution, TrustTradeFlagDeductsForVisibleTrade)
{
  LiveQueuePositionEstimator est;
  est.setHiddenOrderPolicy(HiddenOrderPolicy::TrustTradeFlag);
  est.onOrderPlaced(BTC, Side::BUY, Price::fromDouble(50000.0), 1,
                    Quantity::fromDouble(0.5), Quantity::fromDouble(2.0), 0);

  est.onTradeWithFlag(BTC, Price::fromDouble(50000.0),
                      Quantity::fromDouble(1.0), 1 * SEC, /*isHidden=*/false);

  auto snap = est.snapshot(1);
  ASSERT_TRUE(snap.has_value());
  EXPECT_LT(snap->queueAheadEst.toDouble(), 2.0);
  EXPECT_EQ(snap->hiddenVolumeSeen.toDouble(), 0.0);
}

TEST(HiddenOrderAttribution, InferModeAttributesExcessTradeToHidden)
{
  LiveQueuePositionEstimator est;
  est.setHiddenOrderPolicy(HiddenOrderPolicy::InferIfTradeExceedsVisible);
  est.onOrderPlaced(BTC, Side::BUY, Price::fromDouble(50000.0), 1,
                    Quantity::fromDouble(0.5), Quantity::fromDouble(2.0), 0);

  // Trade reports 5.0 — visible level total is 2.0. Excess 3.0 is
  // attributed to hidden flow; visible 2.0 deducts queue normally.
  est.onTrade(BTC, Price::fromDouble(50000.0), Quantity::fromDouble(5.0), 1 * SEC);

  auto snap = est.snapshot(1);
  ASSERT_TRUE(snap.has_value());
  EXPECT_EQ(snap->hiddenVolumeSeen.toDouble(), 3.0);
}

TEST(HiddenOrderAttribution, InferModeIgnoresWhenTradeWithinVisible)
{
  LiveQueuePositionEstimator est;
  est.setHiddenOrderPolicy(HiddenOrderPolicy::InferIfTradeExceedsVisible);
  est.onOrderPlaced(BTC, Side::BUY, Price::fromDouble(50000.0), 1,
                    Quantity::fromDouble(0.5), Quantity::fromDouble(2.0), 0);

  // Trade 1.0 < visible 2.0 — nothing to infer.
  est.onTrade(BTC, Price::fromDouble(50000.0), Quantity::fromDouble(1.0), 1 * SEC);

  auto snap = est.snapshot(1);
  ASSERT_TRUE(snap.has_value());
  EXPECT_EQ(snap->hiddenVolumeSeen.toDouble(), 0.0);
}

TEST(HiddenOrderAttribution, InferModeComparesWithWhatEarlierTradesLeft)
{
  LiveQueuePositionEstimator est;
  est.setHiddenOrderPolicy(HiddenOrderPolicy::InferIfTradeExceedsVisible);
  const Price price = Price::fromDouble(50000.0);
  const auto trade = [&](double qty)
  {
    est.onTrade(BTC, price, Quantity::fromDouble(qty), 1 * SEC);
    return est.snapshot(1).value().hiddenVolumeSeen.toDouble();
  };
  est.onOrderPlaced(BTC, Side::BUY, price, 1, Quantity::fromDouble(2.0),
                    Quantity::fromDouble(10.0), 0);

  EXPECT_EQ(trade(8.0), 0.0);
  EXPECT_EQ(trade(5.0), 3.0);  // 2 of the 10 were left, and our 2
  EXPECT_EQ(est.snapshot(1).value().queueAheadEst, Quantity{});

  // Nothing of the level is left but the order itself: the trade is its fill.
  EXPECT_EQ(trade(1.0), 3.0);

  est.onOrderPlaced(BTC, Side::BUY, price, 1, Quantity::fromDouble(2.0),
                    Quantity::fromDouble(10.0), 2 * SEC);
  est.onLevelUpdate(BTC, Side::BUY, price, Quantity::fromDouble(6.0), 2 * SEC);
  EXPECT_EQ(trade(5.0), 0.0);
  EXPECT_EQ(trade(4.0), 3.0);  // 1 of the 6 was left, and our 2
}

// The size given with the order is without the order.
TEST(HiddenOrderAttribution, InferModeTakesATradeThatReachesOurOrderForItsFill)
{
  const Price price = Price::fromDouble(50000.0);
  const auto placed = [&](Side side)
  {
    LiveQueuePositionEstimator est;
    est.setHiddenOrderPolicy(HiddenOrderPolicy::InferIfTradeExceedsVisible);
    est.onOrderPlaced(BTC, side, price, 1, Quantity::fromDouble(5.0),
                      Quantity::fromDouble(10.0), 0);
    return est;
  };
  const auto trade = [&](LiveQueuePositionEstimator& est, double qty)
  {
    est.onTrade(BTC, price, Quantity::fromDouble(qty), 1 * SEC);
    const auto snap = est.snapshot(1);
    return snap ? snap->hiddenVolumeSeen.toDouble() : -1.0;
  };
  for (const Side side : {Side::BUY, Side::SELL})
  {
    auto est = placed(side);
    EXPECT_EQ(trade(est, 8.0), 0.0);
    EXPECT_EQ(trade(est, 5.0), 0.0);   // 2 of the level and 3 of ours
    EXPECT_EQ(trade(est, 2.0), -1.0);  // the rest of ours

    est = placed(side);
    EXPECT_EQ(trade(est, 12.0), 0.0);
    EXPECT_EQ(trade(est, 3.0), -1.0);

    est = placed(side);
    EXPECT_EQ(trade(est, 15.0), -1.0);

    est = placed(side);
    EXPECT_EQ(trade(est, 16.0), 6.0);  // more than all that stood there

    LiveQueuePositionEstimator large;
    large.setHiddenOrderPolicy(HiddenOrderPolicy::InferIfTradeExceedsVisible);
    large.onOrderPlaced(BTC, side, price, 1, Quantity::fromDouble(10.0),
                        Quantity::fromDouble(2.0), 0);
    EXPECT_EQ(trade(large, 5.0), 0.0);
    EXPECT_EQ(trade(large, 7.0), -1.0);
  }
}

TEST(HiddenOrderAttribution, InferModeCountsEveryOrderOfOursAtTheLevel)
{
  LiveQueuePositionEstimator est;
  est.setHiddenOrderPolicy(HiddenOrderPolicy::InferIfTradeExceedsVisible);
  const Price price = Price::fromDouble(50000.0);
  const Quantity level = Quantity::fromDouble(10.0);
  est.onOrderPlaced(BTC, Side::BUY, price, 1, Quantity::fromDouble(1.0), level, 0);
  est.onOrderPlaced(BTC, Side::BUY, price, 2, Quantity::fromDouble(4.0), level, 0);
  est.onOrderPlaced(BTC, Side::BUY, Price::fromDouble(49999.0), 3, Quantity::fromDouble(9.0),
                    level, 0);

  est.onTrade(BTC, price, Quantity::fromDouble(14.0), 1 * SEC);
  EXPECT_FALSE(est.snapshot(1).has_value());
  EXPECT_EQ(est.snapshot(2).value().hiddenVolumeSeen, Quantity{});

  est.onOrderPlaced(BTC, Side::BUY, price, 1, Quantity::fromDouble(1.0), level, 2 * SEC);
  est.onTrade(BTC, price, Quantity::fromDouble(13.0), 3 * SEC);  // 10, 1 and 1 stand there
  EXPECT_EQ(est.snapshot(1).value().hiddenVolumeSeen.toDouble(), 3.0);
  EXPECT_FALSE(est.snapshot(2).has_value());  // it stood before the 10
}

TEST(HiddenOrderAttribution, ConfidenceUnchangedUnderHiddenAttribution)
{
  LiveQueuePositionEstimator est;
  est.setHiddenOrderPolicy(HiddenOrderPolicy::TrustTradeFlag);
  est.onOrderPlaced(BTC, Side::BUY, Price::fromDouble(50000.0), 1,
                    Quantity::fromDouble(0.5), Quantity::fromDouble(2.0), 0);

  // Hidden trade — should NOT trigger proportional-shrink confidence
  // hit (we know what happened).
  est.onTradeWithFlag(BTC, Price::fromDouble(50000.0),
                      Quantity::fromDouble(1.0), 1 * SEC, /*isHidden=*/true);

  auto snap = est.snapshot(1, 1 * SEC);
  ASSERT_TRUE(snap.has_value());
  EXPECT_GT(snap->confidence, 0.95);
}

TEST(HiddenOrderAttribution, AccumulatesHiddenAcrossMultipleTrades)
{
  LiveQueuePositionEstimator est;
  est.setHiddenOrderPolicy(HiddenOrderPolicy::TrustTradeFlag);
  est.onOrderPlaced(BTC, Side::BUY, Price::fromDouble(50000.0), 1,
                    Quantity::fromDouble(0.5), Quantity::fromDouble(2.0), 0);

  est.onTradeWithFlag(BTC, Price::fromDouble(50000.0),
                      Quantity::fromDouble(0.5), 1 * SEC, true);
  est.onTradeWithFlag(BTC, Price::fromDouble(50000.0),
                      Quantity::fromDouble(0.3), 2 * SEC, true);
  est.onTradeWithFlag(BTC, Price::fromDouble(50000.0),
                      Quantity::fromDouble(0.2), 3 * SEC, true);

  auto snap = est.snapshot(1, 3 * SEC);
  ASSERT_TRUE(snap.has_value());
  EXPECT_NEAR(snap->hiddenVolumeSeen.toDouble(), 1.0, 1e-9);
}

TEST(HiddenOrderAttribution, HiddenVolumeGoesToTheOrdersAtTheTradeOnly)
{
  for (const HiddenOrderPolicy policy :
       {HiddenOrderPolicy::TrustTradeFlag, HiddenOrderPolicy::InferIfTradeExceedsVisible})
  {
    SCOPED_TRACE(static_cast<int>(policy));
    LiveQueuePositionEstimator est;
    est.setHiddenOrderPolicy(policy);
    const Price price = Price::fromDouble(50000.0);
    const Price below = Price::fromDouble(49999.0);
    const Quantity qty = Quantity::fromDouble(1.0);
    const Quantity shown = Quantity::fromDouble(2.0);
    est.onOrderPlaced(BTC, Side::BUY, price, 1, qty, shown, 1);
    est.onOrderPlaced(BTC, Side::SELL, price, 2, qty, shown, 2);
    est.onOrderPlaced(BTC, Side::BUY, below, 3, qty, shown, 3);
    est.onOrderPlaced(ETH, Side::BUY, price, 4, qty, shown, 4);

    est.onTradeWithFlag(BTC, price, Quantity::fromDouble(5.0), 1 * SEC, /*isHidden=*/true);

    const Quantity hidden =
        Quantity::fromDouble(policy == HiddenOrderPolicy::TrustTradeFlag ? 5.0 : 3.0);
    EXPECT_EQ(est.snapshot(1)->hiddenVolumeSeen, hidden);
    EXPECT_EQ(est.snapshot(1)->lastUpdateNs, 1 * SEC);
    EXPECT_EQ(est.snapshot(2)->hiddenVolumeSeen, hidden);
    EXPECT_EQ(est.snapshot(2)->lastUpdateNs, 1 * SEC);
    EXPECT_EQ(est.snapshot(3)->hiddenVolumeSeen, Quantity{});
    EXPECT_EQ(est.snapshot(3)->lastUpdateNs, 3);
    EXPECT_EQ(est.snapshot(4)->hiddenVolumeSeen, Quantity{});
    EXPECT_EQ(est.snapshot(4)->lastUpdateNs, 4);
  }
}

TEST(HiddenOrderAttribution, AHiddenTradeNeverFillsTheOrder)
{
  LiveQueuePositionEstimator est;
  est.setHiddenOrderPolicy(HiddenOrderPolicy::TrustTradeFlag);
  const Price price = Price::fromDouble(50000.0);
  est.onOrderPlaced(BTC, Side::BUY, price, 1, Quantity::fromDouble(0.5), Quantity::fromDouble(2.0),
                    0);
  est.onTradeWithFlag(BTC, price, Quantity::fromDouble(100.0), 1 * SEC, /*isHidden=*/true);
  EXPECT_EQ(est.trackedOrderCount(), 1u);
  EXPECT_EQ(est.snapshot(1)->hiddenVolumeSeen, Quantity::fromDouble(100.0));
}
