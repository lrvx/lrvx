/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// PositionTracker keeps the cost basis and the realised PnL in double:
// avgEntryPrice() accumulates quantity and notional as doubles, addLot()
// recomputes the average basis through Price::fromDouble on every fill, and
// closePosition() computes the per-lot PnL as
// `(closePrice.toDouble() - lot.price.toDouble()) * qty.toDouble()`.
//
// Every one of those steps is a rounding step, so the book drifts off the
// value the fixed-point types were chosen to guarantee, and the amount of
// drift depends on the compiler, on FMA contraction and on the order the
// lots happen to be in. The tests below assert exact raws over sequences
// where the drift is visible; the arithmetic they describe is exactly
// representable in the 1e-8 fixed point, so an implementation that stays in
// Decimal produces the expected raw with nothing to round.
//
// Prices here sit above 1e8 raw units of magnitude on purpose: that is where
// a double stops being able to hold eight decimals of an already large price,
// which is precisely the condition the fixed-point types exist for.

#include "lrvx/execution/order.h"
#include "lrvx/position/position_tracker.h"

#include "support/cost_model.h"

#include <gtest/gtest.h>

#include <limits>
#include <random>
#include <string>
#include <type_traits>

using namespace lrvx;

namespace
{

constexpr SymbolId SYM = 7;

// 61'234'567.89012345 -- eight decimals on a price whose raw no longer fits a
// double mantissa.
constexpr int64_t kOpenPriceRaw = 6'123'456'789'012'345;
// 98'765'432.10987654
constexpr int64_t kClosePriceRaw = 9'876'543'210'987'654;
// 61'876'543.21098765
constexpr int64_t kNearClosePriceRaw = 6'187'654'321'098'765;

void fill(PositionTracker& t, Side side, int64_t priceRaw, int64_t qtyRaw)
{
  Order o{};
  o.symbol = SYM;
  o.side = side;
  o.price = Price::fromRaw(priceRaw);
  o.quantity = Quantity::fromRaw(qtyRaw);
  t.onOrderFilled(o, Quantity::fromRaw(qtyRaw), Price::fromRaw(priceRaw));
}

}  // namespace

// A thousand buys of 0.1 at one price. The weighted average of a single price
// is that price, whatever the weights; the double accumulation in
// avgEntryPrice() returns something else.
TEST(PositionTrackerFixedPoint, AvgEntryPriceIsExactAfterAThousandIdenticalFills)
{
  PositionTracker tracker(1, CostBasisMethod::FIFO);

  for (int i = 0; i < 1000; ++i)
  {
    fill(tracker, Side::BUY, kOpenPriceRaw, 10'000'000);  // 0.1
  }

  EXPECT_EQ(tracker.getPosition(SYM).raw(), 10'000'000'000);  // 100.0
  EXPECT_EQ(tracker.getAvgEntryPrice(SYM).raw(), kOpenPriceRaw);

  auto reported = tracker.getAverageEntryPrice(SYM);
  ASSERT_TRUE(reported.has_value());
  EXPECT_EQ(reported->raw(), kOpenPriceRaw);
}

// FIFO realisation over a thousand lots. Each lot realises exactly
// (close - open) * 1.0, which is the raw difference of the two prices; the
// total is a thousand times that and has no rounding in it at all.
TEST(PositionTrackerFixedPoint, RealizedPnlIsExactAcrossAThousandLots)
{
  PositionTracker tracker(1, CostBasisMethod::FIFO);

  for (int i = 0; i < 1000; ++i)
  {
    fill(tracker, Side::BUY, kOpenPriceRaw, 100'000'000);  // 1.0
  }
  fill(tracker, Side::SELL, kClosePriceRaw, 100'000'000'000);  // 1000.0

  EXPECT_EQ(tracker.getPosition(SYM).raw(), 0);

  const int64_t perLot = kClosePriceRaw - kOpenPriceRaw;
  const int64_t expected = perLot * 1000;
  EXPECT_EQ(tracker.getRealizedPnl(SYM).raw(), expected);
  EXPECT_EQ(tracker.getTotalRealizedPnl().raw(), expected);
}

// AVERAGE cost basis keeps one running average, which every fill goes into. The
// rounding of it must not build up from fill to fill.
TEST(PositionTrackerFixedPoint, AverageCostBasisStaysExactAcrossAThousandFills)
{
  PositionTracker tracker(1, CostBasisMethod::AVERAGE);

  for (int i = 0; i < 1000; ++i)
  {
    fill(tracker, Side::BUY, kOpenPriceRaw, 10'000'000);  // 0.1
  }

  EXPECT_EQ(tracker.getPosition(SYM).raw(), 10'000'000'000);  // 100.0
  EXPECT_EQ(tracker.getAvgEntryPrice(SYM).raw(), kOpenPriceRaw);
}

// The drifted basis is then realised: the error in the cost basis is
// multiplied by the closing quantity and lands in realised PnL.
TEST(PositionTrackerFixedPoint, AverageModeRealizedPnlIsExact)
{
  PositionTracker tracker(1, CostBasisMethod::AVERAGE);

  for (int i = 0; i < 1000; ++i)
  {
    fill(tracker, Side::BUY, kOpenPriceRaw, 10'000'000);  // 0.1
  }
  fill(tracker, Side::SELL, kNearClosePriceRaw, 10'000'000'000);  // 100.0

  EXPECT_EQ(tracker.getPosition(SYM).raw(), 0);

  const int64_t expected = (kNearClosePriceRaw - kOpenPriceRaw) * 100;
  EXPECT_EQ(tracker.getRealizedPnl(SYM).raw(), expected);
}

// A short opened and covered: the sign path realises the same magnitude with
// the opposite sign, and it has to be exact too.
TEST(PositionTrackerFixedPoint, ShortRealizedPnlIsExactAcrossAThousandLots)
{
  PositionTracker tracker(1, CostBasisMethod::FIFO);

  for (int i = 0; i < 1000; ++i)
  {
    fill(tracker, Side::SELL, kClosePriceRaw, 100'000'000);  // 1.0
  }
  fill(tracker, Side::BUY, kOpenPriceRaw, 100'000'000'000);  // 1000.0

  EXPECT_EQ(tracker.getPosition(SYM).raw(), 0);

  const int64_t expected = (kClosePriceRaw - kOpenPriceRaw) * 1000;
  EXPECT_EQ(tracker.getRealizedPnl(SYM).raw(), expected);
}

// Realised PnL is money, not a price: it is a quantity times a price
// difference, so it belongs in the notional type the rest of the engine uses
// for that product (Quantity * Price -> Volume). Typing it as Price lets it
// be compared against, assigned to and added to an actual price without a
// single diagnostic.
//
// needs: Volume PositionTracker::getRealizedPnl(SymbolId) const
// needs: Volume PositionTracker::getTotalRealizedPnl() const
//
// Stated as a type check rather than a direct call so this file still
// compiles against the current signature and fails at run time, the way the
// rest of the suite does. Every other assertion in this file goes through
// raw() and is unaffected by the change.
TEST(PositionTrackerFixedPoint, RealizedPnlIsMoneyTyped)
{
  using PerSymbol = decltype(std::declval<const PositionTracker&>().getRealizedPnl(SYM));
  using Total = decltype(std::declval<const PositionTracker&>().getTotalRealizedPnl());

  EXPECT_TRUE((std::is_same_v<Volume, std::remove_cvref_t<PerSymbol>>))
      << "getRealizedPnl returns a price type; realised PnL is a notional";
  EXPECT_TRUE((std::is_same_v<Volume, std::remove_cvref_t<Total>>))
      << "getTotalRealizedPnl returns a price type; realised PnL is a notional";
}

// An average price need not be representable at 1e-8, so one division has to
// round -- and which way it rounds is a decision, not an accident. Truncation
// is the one that never invents basis the account did not pay: a long's
// average entry is reported at or below what it really was, so realised PnL is
// never flattered. Every sequence above is built from a single repeated price,
// where the remainder is zero and the direction of that division is invisible;
// these two put a real remainder under it, one either side of the half.
TEST(PositionTrackerFixedPoint, AverageEntryPriceTruncatesTheUnrepresentableTail)
{
  // 1.0 at 100.00000000 and 2.0 at 100.00000001: the true average is
  // 100.000000006666..., which is 10'000'000'000 truncated and
  // 10'000'000'001 rounded either up or to nearest.
  {
    PositionTracker tracker(1, CostBasisMethod::FIFO);
    fill(tracker, Side::BUY, 10'000'000'000, 100'000'000);
    fill(tracker, Side::BUY, 10'000'000'001, 200'000'000);
    EXPECT_EQ(tracker.getAvgEntryPrice(SYM).raw(), 10'000'000'000);
  }

  // 2.0 at 100.00000000 and 1.0 at 100.00000001: 100.000000003333..., which
  // truncates and rounds-to-nearest to 10'000'000'000 but rounds up to
  // 10'000'000'001.
  {
    PositionTracker tracker(1, CostBasisMethod::FIFO);
    fill(tracker, Side::BUY, 10'000'000'000, 200'000'000);
    fill(tracker, Side::BUY, 10'000'000'001, 100'000'000);
    EXPECT_EQ(tracker.getAvgEntryPrice(SYM).raw(), 10'000'000'000);
  }

  // The same tail under the AVERAGE basis, where it is folded back into the
  // stored lot rather than computed on demand.
  {
    PositionTracker tracker(1, CostBasisMethod::AVERAGE);
    fill(tracker, Side::BUY, 10'000'000'000, 100'000'000);
    fill(tracker, Side::BUY, 10'000'000'001, 200'000'000);
    EXPECT_EQ(tracker.getAvgEntryPrice(SYM).raw(), 10'000'000'000);
  }
}

// A short under the AVERAGE basis. The sign flip on realisation belongs to the
// direction of the position, not to the cost-basis method, and the two are
// independent settings: the tests above cover AVERAGE with a long and a short
// under FIFO, and neither says anything about this combination.
TEST(PositionTrackerFixedPoint, AverageModeShortRealisesWithTheRightSign)
{
  const int64_t magnitude = (kClosePriceRaw - kOpenPriceRaw) * 100;

  // Sold high, covered low: a profit.
  {
    PositionTracker tracker(1, CostBasisMethod::AVERAGE);
    for (int i = 0; i < 1000; ++i)
    {
      fill(tracker, Side::SELL, kClosePriceRaw, 10'000'000);  // 0.1
    }
    EXPECT_EQ(tracker.getPosition(SYM).raw(), -10'000'000'000);
    EXPECT_EQ(tracker.getAvgEntryPrice(SYM).raw(), kClosePriceRaw);

    fill(tracker, Side::BUY, kOpenPriceRaw, 10'000'000'000);  // 100.0
    EXPECT_EQ(tracker.getPosition(SYM).raw(), 0);
    EXPECT_EQ(tracker.getRealizedPnl(SYM).raw(), magnitude);
    EXPECT_GT(tracker.getRealizedPnl(SYM).raw(), 0);
  }

  // Sold low, covered high: the same magnitude, the other sign.
  {
    PositionTracker tracker(2, CostBasisMethod::AVERAGE);
    for (int i = 0; i < 1000; ++i)
    {
      fill(tracker, Side::SELL, kOpenPriceRaw, 10'000'000);
    }
    fill(tracker, Side::BUY, kClosePriceRaw, 10'000'000'000);
    EXPECT_EQ(tracker.getPosition(SYM).raw(), 0);
    EXPECT_EQ(tracker.getRealizedPnl(SYM).raw(), -magnitude);
    EXPECT_LT(tracker.getRealizedPnl(SYM).raw(), 0);
  }
}

// The price difference on realisation is guarded against int64 overflow, and
// the guard is not decorative: a feed that hands the book a negative price --
// a sign-flipped field, a spread instrument, a parser that lost a minus -- can
// make `close - entry` exceed the range it is computed in. Saturating keeps
// the sign of the real answer; wrapping turns a profit into a loss, which is
// the one outcome a risk check must never be handed.
//
// Only meaningful where the checks compile out into saturation. With
// LRVX_SCALE_CHECKS on, the same input asserts instead, which is the other
// correct answer and not something a test can assert about.
#if !LRVX_SCALE_CHECKS
TEST(PositionTrackerFixedPoint, RealisationSaturatesAtTheInt64Boundary)
{
  PositionTracker tracker(1, CostBasisMethod::FIFO);

  fill(tracker, Side::BUY, -9'000'000'000'000'000'000, 100'000'000);  // 1.0
  fill(tracker, Side::SELL, 9'000'000'000'000'000'000, 100'000'000);

  EXPECT_EQ(tracker.getPosition(SYM).raw(), 0);
  EXPECT_EQ(tracker.getRealizedPnl(SYM).raw(), std::numeric_limits<int64_t>::max());
  EXPECT_GT(tracker.getRealizedPnl(SYM).raw(), 0) << "a wrapped difference reports a loss";
}
#endif

// Control: the same arithmetic at a magnitude a double still holds exactly.
// Green before the fix and after it -- if this one ever goes red the change
// broke plain position keeping, not just the exactness.
TEST(PositionTrackerFixedPoint, ModestPriceRoundTripIsExactToday)
{
  PositionTracker tracker(1, CostBasisMethod::FIFO);

  fill(tracker, Side::BUY, 10'000'000'000, 100'000'000);           // 100.0 x 1.0
  fill(tracker, Side::BUY, 10'200'000'000, 100'000'000);           // 102.0 x 1.0
  EXPECT_EQ(tracker.getAvgEntryPrice(SYM).raw(), 10'100'000'000);  // 101.0

  fill(tracker, Side::SELL, 11'000'000'000, 200'000'000);  // 110.0 x 2.0
  EXPECT_EQ(tracker.getPosition(SYM).raw(), 0);
  EXPECT_EQ(tracker.getRealizedPnl(SYM).raw(), 1'800'000'000);  // 18.0
}

// A million coins at 0.00001234, then a thousand times as many at 0.00001300.
// Each of the small buys moves the average by less than the last decimal of a
// price: 1 * 1234 + 1000 * 1300 = 1001 * 1299 + 935.
TEST(PositionTrackerFixedPoint, SmallFillsMoveTheAverageOfACheapCoin)
{
  constexpr int64_t million = 100'000'000'000'000;
  for (const Side side : {Side::BUY, Side::SELL})
  {
    SCOPED_TRACE(side == Side::BUY ? "long" : "short");
    PositionTracker tracker(1, CostBasisMethod::AVERAGE);
    fill(tracker, side, 1234, million);
    for (int i = 0; i < 1000; ++i)
    {
      fill(tracker, side, 1300, million);
    }
    EXPECT_EQ(tracker.getAvgEntryPrice(SYM).raw(), 1299);

    // 1001 * 2000 - 1301234 = 700766 raws for each million.
    fill(tracker, side == Side::BUY ? Side::SELL : Side::BUY, 2000, 1001 * million);
    EXPECT_EQ(tracker.getPosition(SYM).raw(), 0);
    EXPECT_EQ(tracker.getRealizedPnl(SYM).raw(),
              side == Side::BUY ? 700'766'000'000 : -700'766'000'000);
  }
}

// 4 million coins have cost 5134 for each million, and 4 * 1283 = 5132. The
// two left over are shared out between the halves.
TEST(PositionTrackerFixedPoint, TheHalvesOfAnAveragePositionBringWhatTheWholeDoes)
{
  constexpr int64_t million = 100'000'000'000'000;
  PositionTracker tracker(1, CostBasisMethod::AVERAGE);
  fill(tracker, Side::BUY, 1234, million);
  fill(tracker, Side::BUY, 1300, 3 * million);
  EXPECT_EQ(tracker.getAvgEntryPrice(SYM).raw(), 1283);

  fill(tracker, Side::SELL, 1300, 2 * million);
  EXPECT_EQ(tracker.getAvgEntryPrice(SYM).raw(), 1283);
  EXPECT_EQ(tracker.getRealizedPnl(SYM).raw(), 33'000'000);
  fill(tracker, Side::SELL, 1300, 2 * million);
  EXPECT_EQ(tracker.getRealizedPnl(SYM).raw(), 66'000'000);
}

// The short that a large sell leaves was sold at the price of that sell alone.
TEST(PositionTrackerFixedPoint, AFlipLeavesNothingOfTheOldAverage)
{
  constexpr int64_t million = 100'000'000'000'000;
  PositionTracker tracker(1, CostBasisMethod::AVERAGE);
  fill(tracker, Side::BUY, 1234, million);
  fill(tracker, Side::BUY, 1300, 3 * million);

  fill(tracker, Side::SELL, 1300, 6 * million);
  EXPECT_EQ(tracker.getPosition(SYM).raw(), -2 * million);
  EXPECT_EQ(tracker.getAvgEntryPrice(SYM).raw(), 1300);
  EXPECT_EQ(tracker.getRealizedPnl(SYM).raw(), 66'000'000);

  // 2 * 1300 + 1301 = 3 * 1300 + 1, bought back at 1290.
  fill(tracker, Side::SELL, 1301, million);
  EXPECT_EQ(tracker.getAvgEntryPrice(SYM).raw(), 1300);
  fill(tracker, Side::BUY, 1290, 3 * million);
  EXPECT_EQ(tracker.getRealizedPnl(SYM).raw(), 66'000'000 + 31'000'000);
}

#if LRVX_HAS_NATIVE_INT128

namespace
{

// Every answer after every fill, against the position as the model has it.
template <class Model>
void expectFillsToAgree(CostBasisMethod method, const Model& start)
{
  for (const test_cost::FillSizes& sizes : test_cost::kFillSizes)
  {
    for (uint64_t seed = 1; seed <= 20; ++seed)
    {
      SCOPED_TRACE(std::string(sizes.name) + ", seed " + std::to_string(seed));
      std::mt19937_64 rng(seed);
      PositionTracker tracker(1, method);
      Model model = start;
      test_cost::PositionCost size;
      int64_t realized = 0;
      for (int step = 0; step < 300; ++step)
      {
        const test_cost::CostFill next = test_cost::someFill(rng, sizes, size);
        size.fill(next.side, next.price, next.quantity);
        realized += model.fill(next.side, next.price, next.quantity);
        fill(tracker, next.side, next.price, next.quantity);

        ASSERT_EQ(tracker.getPosition(SYM).raw(), model.position()) << "step " << step;
        ASSERT_EQ(tracker.getAvgEntryPrice(SYM).raw(), model.average()) << "step " << step;
        ASSERT_EQ(tracker.getRealizedPnl(SYM).raw(), realized) << "step " << step;

        const PositionSnapshot pair = tracker.positionSnapshot(SYM);
        ASSERT_EQ(pair.position.raw(), model.position()) << "step " << step;
        ASSERT_EQ(pair.avgEntryPrice.value_or(Price{}).raw(), model.average()) << "step " << step;
      }
    }
  }
}

}  // namespace

TEST(PositionTrackerFixedPoint, AverageModeIsTheWholeCostOfThePosition)
{
  expectFillsToAgree(CostBasisMethod::AVERAGE, test_cost::PositionCost{});
}

TEST(PositionTrackerFixedPoint, LotsAreClosedAtTheirOwnPrices)
{
  expectFillsToAgree(CostBasisMethod::FIFO, test_cost::PositionLots{.newestFirst = false});
  expectFillsToAgree(CostBasisMethod::LIFO, test_cost::PositionLots{.newestFirst = true});
}

#endif  // LRVX_HAS_NATIVE_INT128
