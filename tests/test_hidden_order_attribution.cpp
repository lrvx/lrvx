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
    // Too large for the visible part of the trade to fill them.
    const Quantity qty = Quantity::fromDouble(10.0);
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
