/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/execution/order_group.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <ostream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace lrvx;

namespace
{
constexpr SymbolId BTC = 1;
constexpr SymbolId ETH = 2;
constexpr SymbolId SOL = 3;
constexpr uint8_t BUY = 0;
constexpr uint8_t SELL = 1;

using Kind = OrderGroupAction::Kind;
constexpr Kind CANCEL = Kind::CancelLeg;
constexpr Kind REVERT = Kind::RevertLeg;

Quantity qty(double v) { return Quantity::fromDouble(v); }

// An action with only the fields its kind defines, comparable and printable.
struct Action
{
  Kind kind{CANCEL};
  size_t leg = 0;
  OrderId orderId = 0;
  SymbolId symbol = 0;
  uint8_t side = 0;
  int64_t qtyRaw = 0;

  bool operator==(const Action&) const = default;
};
using Actions = std::vector<Action>;

Action cancel(size_t leg, OrderId orderId) { return {CANCEL, leg, orderId, 0, 0, 0}; }
Action revert(size_t leg, SymbolId symbol, uint8_t side, double amount)
{
  return {REVERT, leg, 0, symbol, side, qty(amount).raw()};
}

std::string describe(const Action& a)
{
  if (a.kind == CANCEL)
  {
    return "cancel(leg " + std::to_string(a.leg) + ", order " + std::to_string(a.orderId) + ")";
  }
  return "revert(leg " + std::to_string(a.leg) + ", symbol " + std::to_string(a.symbol) +
         (a.side == BUY ? ", BUY " : ", SELL ") +
         std::to_string(Quantity::fromRaw(a.qtyRaw).toDouble()) + ")";
}

void PrintTo(const Action& a, std::ostream* os) { *os << describe(a); }

Actions offered(OrderGroup& g, size_t room = std::numeric_limits<size_t>::max())
{
  Actions out;
  for (const auto& a : g.recommendedActions(room))
  {
    if (a.kind == CANCEL)
    {
      out.push_back({CANCEL, a.legIndex, a.orderId, 0, 0, 0});
    }
    else
    {
      out.push_back({REVERT, a.legIndex, 0, a.symbol, a.side, a.qty.raw()});
    }
  }
  return out;
}

// Takes the current list and marks every entry, the way a strategy that
// dispatches by hand does.
Actions dispatchAll(OrderGroup& g)
{
  Actions out = offered(g);
  for (const auto& a : out)
  {
    g.markActionDispatched(a.leg, a.kind);
  }
  return out;
}

// BTC buy 1.0 (order 100) and ETH sell 10.0 (order 101), both submitted.
OrderGroup pairGroup(OrderGroupPolicy policy = OrderGroupPolicy::AllOrNothing)
{
  OrderGroup g(1, policy);
  g.addMarketLeg(BTC, BUY, qty(1.0));
  g.addMarketLeg(ETH, SELL, qty(10.0));
  g.recordSubmit(0, 100);
  g.recordSubmit(1, 101);
  return g;
}

// The same pair before the ids of its orders are known.
OrderGroup pairWithoutIds()
{
  OrderGroup g(1, OrderGroupPolicy::AllOrNothing);
  g.addMarketLeg(BTC, BUY, qty(1.0));
  g.addMarketLeg(ETH, SELL, qty(10.0));
  return g;
}

}  // namespace

// ── AllOrNothing: what is offered ────────────────────────────────

TEST(OrderGroupUnwind, PartFilledThenCancelledLegIsReverted)
{
  auto g = pairGroup();
  g.recordFill(0, qty(0.6));
  g.recordCancel(0);
  g.recordFailure(1);

  EXPECT_EQ(dispatchAll(g), (Actions{revert(0, BTC, SELL, 0.6)}));
  EXPECT_EQ(offered(g), Actions{});
}

TEST(OrderGroupUnwind, PartFilledThenFailedLegIsReverted)
{
  auto g = pairGroup();
  g.recordFill(1, qty(4.0));
  g.recordFailure(1);
  g.recordCancel(0);

  EXPECT_EQ(dispatchAll(g), (Actions{revert(1, ETH, BUY, 4.0)}));
  EXPECT_EQ(offered(g), Actions{});
}

TEST(OrderGroupUnwind, RestingPartFilledLegIsCancelledAndReverted)
{
  auto g = pairGroup();
  g.recordFill(0, qty(0.6));
  g.recordFailure(1);

  EXPECT_EQ(dispatchAll(g), (Actions{cancel(0, 100), revert(0, BTC, SELL, 0.6)}));
  EXPECT_EQ(offered(g), Actions{});

  // The rest filled before the cancel got there.
  g.recordFill(0, qty(1.0));
  EXPECT_EQ(dispatchAll(g), (Actions{revert(0, BTC, SELL, 0.4)}));
  EXPECT_EQ(offered(g), Actions{});
}

TEST(OrderGroupUnwind, AllCancelsComeBeforeAllRevertsInLegOrder)
{
  OrderGroup g(1, OrderGroupPolicy::AllOrNothing);
  g.addMarketLeg(BTC, BUY, qty(1.0));    // filled in full
  g.addMarketLeg(ETH, SELL, qty(10.0));  // filled in part, resting
  g.addMarketLeg(SOL, BUY, qty(5.0));    // cancelled after a part
  g.addMarketLeg(BTC, SELL, qty(2.0));   // resting
  g.addMarketLeg(ETH, BUY, qty(3.0));    // filled in part, resting
  g.addMarketLeg(SOL, SELL, qty(4.0));   // rejected
  g.addMarketLeg(SOL, SELL, qty(4.0));   // not submitted yet
  for (size_t i = 0; i < 6; ++i)
  {
    g.recordSubmit(i, 100 + i);
  }
  g.recordFill(0, qty(1.0));
  g.recordFill(1, qty(4.0));
  g.recordFill(2, qty(2.0));
  g.recordCancel(2);
  g.recordFill(4, qty(0.5));
  g.recordFailure(5);

  EXPECT_EQ(dispatchAll(g),
            (Actions{cancel(1, 101), cancel(3, 103), cancel(4, 104), cancel(6, 0),
                     revert(0, BTC, SELL, 1.0), revert(1, ETH, BUY, 4.0),
                     revert(2, SOL, SELL, 2.0), revert(4, ETH, SELL, 0.5)}));
  EXPECT_EQ(offered(g), Actions{});
}

TEST(OrderGroupUnwind, CancelledLegWithoutFillsUnwindsTheOthers)
{
  auto g = pairGroup();
  g.recordFill(1, qty(10.0));
  g.recordCancel(0);
  EXPECT_EQ(dispatchAll(g), (Actions{revert(1, ETH, BUY, 10.0)}));
  EXPECT_EQ(offered(g), Actions{});
}

TEST(OrderGroupUnwind, FillAboveTheTargetIsRevertedInFull)
{
  auto g = pairGroup();
  g.recordFill(0, qty(1.25));
  g.recordFailure(1);
  EXPECT_EQ(offered(g), (Actions{revert(0, BTC, SELL, 1.25)}));
}

TEST(OrderGroupUnwind, NothingIsOfferedWhileNoLegIsDead)
{
  auto g = pairGroup();
  EXPECT_EQ(offered(g), Actions{});
  g.recordFill(0, qty(0.6));
  EXPECT_EQ(offered(g), Actions{});
  g.recordFill(0, qty(1.0));
  g.recordFill(1, qty(10.0));
  EXPECT_EQ(offered(g), Actions{});
}

TEST(OrderGroupUnwind, UndispatchedActionsAreOfferedAgain)
{
  auto g = pairGroup();
  g.recordFill(0, qty(0.6));
  g.recordFailure(1);
  const Actions both{cancel(0, 100), revert(0, BTC, SELL, 0.6)};
  EXPECT_EQ(offered(g), both);
  EXPECT_EQ(offered(g), both);

  g.markActionDispatched(0, CANCEL);
  EXPECT_EQ(offered(g), (Actions{revert(0, BTC, SELL, 0.6)}));
  g.markActionDispatched(0, REVERT);
  EXPECT_EQ(offered(g), Actions{});
}

TEST(OrderGroupUnwind, RevertMarkedFirstLeavesTheCancel)
{
  auto g = pairGroup();
  g.recordFill(0, qty(0.6));
  g.recordFailure(1);
  ASSERT_EQ(offered(g), (Actions{cancel(0, 100), revert(0, BTC, SELL, 0.6)}));
  g.markActionDispatched(0, REVERT);
  EXPECT_EQ(offered(g), (Actions{cancel(0, 100)}));
}

// ── What a dispatched revert covers ──────────────────────────────

TEST(OrderGroupUnwind, FillBetweenOfferAndMarkStaysOutstanding)
{
  auto g = pairGroup();
  g.recordFill(0, qty(0.6));
  g.recordCancel(0);
  g.recordFailure(1);
  ASSERT_EQ(offered(g), (Actions{revert(0, BTC, SELL, 0.6)}));

  g.recordFill(0, qty(0.9));
  g.markActionDispatched(0, REVERT);
  EXPECT_EQ(offered(g), (Actions{revert(0, BTC, SELL, 0.3)}));
}

TEST(OrderGroupUnwind, MarkCoversTheLatestOffer)
{
  auto g = pairGroup();
  g.recordFill(0, qty(0.6));
  g.recordCancel(0);
  g.recordFailure(1);
  ASSERT_EQ(offered(g), (Actions{revert(0, BTC, SELL, 0.6)}));
  g.recordFill(0, qty(0.8));
  ASSERT_EQ(offered(g), (Actions{revert(0, BTC, SELL, 0.8)}));
  g.recordFill(0, qty(0.9));
  g.markActionDispatched(0, REVERT);
  EXPECT_EQ(offered(g), (Actions{revert(0, BTC, SELL, 0.1)}));
}

TEST(OrderGroupUnwind, MarkWithoutAnOfferCoversWhatIsOutstandingNow)
{
  auto g = pairGroup();
  g.recordFill(0, qty(0.6));
  g.recordCancel(0);
  g.recordFailure(1);
  g.markActionDispatched(0, REVERT);
  EXPECT_EQ(offered(g), Actions{});

  g.recordFill(0, qty(0.9));
  EXPECT_EQ(offered(g), (Actions{revert(0, BTC, SELL, 0.3)}));
}

TEST(OrderGroupUnwind, SecondMarkWithoutANewOfferChangesNothing)
{
  auto g = pairGroup();
  g.recordFill(0, qty(0.6));
  g.recordCancel(0);
  g.recordFailure(1);
  ASSERT_EQ(offered(g), (Actions{revert(0, BTC, SELL, 0.6)}));
  g.markActionDispatched(0, REVERT);
  g.markActionDispatched(0, REVERT);
  EXPECT_EQ(offered(g), Actions{});

  g.recordFill(0, qty(0.9));
  g.markActionDispatched(0, REVERT);
  EXPECT_EQ(offered(g), (Actions{revert(0, BTC, SELL, 0.3)}));
}

TEST(OrderGroupUnwind, EachLaterFillIsRevertedOnceForTheDifference)
{
  auto g = pairGroup();
  g.recordFill(0, qty(0.1));
  g.recordCancel(0);
  g.recordFailure(1);
  EXPECT_EQ(dispatchAll(g), (Actions{revert(0, BTC, SELL, 0.1)}));
  g.recordFill(0, qty(0.25));
  EXPECT_EQ(dispatchAll(g), (Actions{revert(0, BTC, SELL, 0.15)}));
  g.recordFill(0, qty(0.25));
  EXPECT_EQ(dispatchAll(g), Actions{});
  g.recordFill(0, qty(1.0));
  EXPECT_EQ(dispatchAll(g), (Actions{revert(0, BTC, SELL, 0.75)}));
  EXPECT_EQ(offered(g), Actions{});
}

TEST(OrderGroupUnwind, MarkOnOneLegDoesNotTouchTheOther)
{
  auto g = pairGroup();
  g.recordFill(0, qty(0.6));
  g.recordCancel(0);
  g.recordFill(1, qty(4.0));
  g.recordFailure(1);
  ASSERT_EQ(offered(g), (Actions{revert(0, BTC, SELL, 0.6), revert(1, ETH, BUY, 4.0)}));
  g.recordFill(0, qty(0.7));
  g.recordFill(1, qty(5.0));
  g.markActionDispatched(1, REVERT);
  EXPECT_EQ(offered(g), (Actions{revert(0, BTC, SELL, 0.7), revert(1, ETH, BUY, 1.0)}));
}

TEST(OrderGroupUnwind, LowerCumulativeFillAfterTheRevertOffersNothing)
{
  auto g = pairGroup();
  g.recordFill(0, qty(0.6));
  g.recordCancel(0);
  g.recordFailure(1);
  ASSERT_EQ(dispatchAll(g), (Actions{revert(0, BTC, SELL, 0.6)}));

  g.recordFill(0, qty(0.5));
  EXPECT_EQ(dispatchAll(g), Actions{});
  g.recordFill(0, qty(0.0));
  EXPECT_EQ(dispatchAll(g), Actions{});
  g.recordFill(0, qty(0.6));
  EXPECT_EQ(dispatchAll(g), Actions{});
  g.recordFill(0, qty(1.0));
  EXPECT_EQ(dispatchAll(g), (Actions{revert(0, BTC, SELL, 0.4)}));
}

TEST(OrderGroupUnwind, LowerCumulativeFillBetweenOfferAndMarkKeepsTheOfferedQuantity)
{
  auto g = pairGroup();
  g.recordFill(0, qty(0.6));
  g.recordCancel(0);
  g.recordFailure(1);
  ASSERT_EQ(offered(g), (Actions{revert(0, BTC, SELL, 0.6)}));
  g.recordFill(0, qty(0.5));
  g.markActionDispatched(0, REVERT);
  EXPECT_EQ(offered(g), Actions{});
  g.recordFill(0, qty(1.0));
  EXPECT_EQ(offered(g), (Actions{revert(0, BTC, SELL, 0.4)}));
}

// ── Unwinding goes on once begun ─────────────────────────────────

TEST(OrderGroupUnwind, GoesOnAfterTheDeadLegTurnsOutFilled)
{
  auto g = pairGroup();
  g.recordFill(0, qty(0.6));
  g.recordCancel(0);
  ASSERT_EQ(dispatchAll(g), (Actions{cancel(1, 101), revert(0, BTC, SELL, 0.6)}));

  g.recordFill(0, qty(1.0));
  ASSERT_EQ(g.leg(0).state, LegState::Filled);
  EXPECT_EQ(dispatchAll(g), (Actions{revert(0, BTC, SELL, 0.4)}));

  // The second order beats its cancel too: no leg is dead any more.
  g.recordFill(1, qty(4.0));
  EXPECT_EQ(dispatchAll(g), (Actions{revert(1, ETH, BUY, 4.0)}));
  g.recordFill(1, qty(10.0));
  ASSERT_EQ(g.leg(1).state, LegState::Filled);
  EXPECT_EQ(dispatchAll(g), (Actions{revert(1, ETH, BUY, 6.0)}));
  EXPECT_EQ(offered(g), Actions{});
}

TEST(OrderGroupUnwind, OneMarkedCancelIsEnoughToGoOn)
{
  auto g = pairGroup();
  g.recordCancel(0);
  ASSERT_EQ(dispatchAll(g), (Actions{cancel(1, 101)}));
  g.recordFill(0, qty(1.0));
  g.recordFill(1, qty(10.0));
  ASSERT_EQ(g.leg(0).state, LegState::Filled);
  ASSERT_EQ(g.leg(1).state, LegState::Filled);
  EXPECT_EQ(dispatchAll(g),
            (Actions{revert(0, BTC, SELL, 1.0), revert(1, ETH, BUY, 10.0)}));
  EXPECT_EQ(offered(g), Actions{});
}

TEST(OrderGroupUnwind, OneMarkedRevertIsEnoughToGoOn)
{
  auto g = pairGroup();
  g.recordFill(0, qty(0.6));
  g.recordCancel(0);
  ASSERT_EQ(offered(g), (Actions{cancel(1, 101), revert(0, BTC, SELL, 0.6)}));
  g.markActionDispatched(0, REVERT);
  g.recordFill(0, qty(1.0));
  EXPECT_EQ(offered(g), (Actions{cancel(1, 101), revert(0, BTC, SELL, 0.4)}));
}

TEST(OrderGroupUnwind, NotBegunWhenTheDeadLegFillsBeforeAnyDispatch)
{
  auto g = pairGroup();
  g.recordCancel(0);
  ASSERT_EQ(offered(g), (Actions{cancel(1, 101)}));  // looked at, not dispatched
  g.recordFill(0, qty(1.0));
  EXPECT_EQ(offered(g), Actions{});
  g.recordFill(1, qty(10.0));
  EXPECT_EQ(offered(g), Actions{});
  EXPECT_EQ(g.state(), OrderGroupState::Filled);
}

TEST(OrderGroupUnwind, ReopenedLegIsCancelledWhileUnwinding)
{
  auto g = pairGroup();
  g.recordFill(0, qty(0.6));
  g.recordCancel(0);
  g.recordFailure(1);
  ASSERT_EQ(dispatchAll(g), (Actions{revert(0, BTC, SELL, 0.6)}));

  // Both legs are open again, neither is dead.
  g.recordSubmit(0, 102);
  g.recordSubmit(1, 103);
  EXPECT_EQ(dispatchAll(g), (Actions{cancel(0, 102), cancel(1, 103)}));
  EXPECT_EQ(offered(g), Actions{});
}

// ── Fills on dead legs, zero fills ───────────────────────────────

TEST(OrderGroupUnwind, LateFillKeepsTheDeadLegDead)
{
  for (const bool failed : {false, true})
  {
    SCOPED_TRACE(failed ? "failed" : "cancelled");
    const LegState dead = failed ? LegState::Failed : LegState::Cancelled;
    auto g = pairGroup();
    failed ? g.recordFailure(0) : g.recordCancel(0);
    g.recordFill(0, qty(0.6));
    EXPECT_EQ(g.leg(0).state, dead);
    EXPECT_EQ(g.leg(0).filledQty.raw(), qty(0.6).raw());
    EXPECT_EQ(offered(g), (Actions{cancel(1, 101), revert(0, BTC, SELL, 0.6)}));

    g.recordFill(0, qty(0.9));
    EXPECT_EQ(g.leg(0).state, dead);
    EXPECT_EQ(g.leg(0).filledQty.raw(), qty(0.9).raw());

    g.recordFill(0, qty(1.0));
    EXPECT_EQ(g.leg(0).state, LegState::Filled);
    EXPECT_EQ(g.leg(0).filledQty.raw(), qty(1.0).raw());
  }
}

TEST(OrderGroupUnwind, ZeroFillDoesNotChangeTheState)
{
  OrderGroup g(1, OrderGroupPolicy::AllOrNothing);
  g.addMarketLeg(BTC, BUY, qty(1.0));
  g.recordFill(0, qty(0.0));
  EXPECT_EQ(g.leg(0).state, LegState::Pending);
  g.recordSubmit(0, 100);
  g.recordFill(0, qty(0.0));
  EXPECT_EQ(g.leg(0).state, LegState::Submitted);
  g.recordCancel(0);
  g.recordFill(0, qty(0.0));
  EXPECT_EQ(g.leg(0).state, LegState::Cancelled);
  g.recordFailure(0);
  g.recordFill(0, qty(0.0));
  EXPECT_EQ(g.leg(0).state, LegState::Failed);
  EXPECT_EQ(g.leg(0).filledQty.raw(), 0);
}

TEST(OrderGroupUnwind, FillsOnOpenLegsMoveTheStateAsBefore)
{
  auto g = pairGroup();
  g.recordFill(0, qty(0.6));
  EXPECT_EQ(g.leg(0).state, LegState::PartiallyFilled);
  g.recordFill(0, qty(1.0));
  EXPECT_EQ(g.leg(0).state, LegState::Filled);
  EXPECT_EQ(g.leg(0).filledQty.raw(), qty(1.0).raw());
}

TEST(OrderGroupUnwind, SubmitOpensADeadLegAgain)
{
  for (const bool failed : {false, true})
  {
    SCOPED_TRACE(failed ? "failed" : "cancelled");
    auto g = pairGroup();
    failed ? g.recordFailure(0) : g.recordCancel(0);
    g.recordSubmit(0, 102);
    EXPECT_EQ(g.leg(0).state, LegState::Submitted);
    EXPECT_EQ(g.leg(0).orderId, 102u);
    // Nothing was dispatched, so nothing has to be unwound.
    EXPECT_EQ(offered(g), Actions{});
  }
}

// ── A cancel belongs to one order ────────────────────────────────

TEST(OrderGroupUnwind, ReplacedOrderGetsItsOwnCancel)
{
  auto g = pairGroup();
  g.recordFill(1, qty(4.0));
  g.recordFailure(0);
  ASSERT_EQ(dispatchAll(g), (Actions{cancel(1, 101), revert(1, ETH, BUY, 4.0)}));

  g.recordReplaceAccepted(1, 101);
  EXPECT_EQ(offered(g), Actions{}) << "the same order id is the same order";

  g.recordReplaceAccepted(1, 202);
  EXPECT_EQ(dispatchAll(g), (Actions{cancel(1, 202)})) << "and the revert is not repeated";
  EXPECT_EQ(offered(g), Actions{});
}

TEST(OrderGroupUnwind, ResubmittedOrderGetsItsOwnCancel)
{
  auto g = pairGroup();
  g.recordFailure(0);
  ASSERT_EQ(dispatchAll(g), (Actions{cancel(1, 101)}));
  g.recordCancel(1);
  ASSERT_EQ(offered(g), Actions{});

  g.recordSubmit(1, 203);
  EXPECT_EQ(dispatchAll(g), (Actions{cancel(1, 203)}));
  EXPECT_EQ(offered(g), Actions{});
}

TEST(OrderGroupUnwind, RepeatedSubmitOfTheOpenOrderChangesNothing)
{
  auto g = pairGroup();
  g.recordFill(0, qty(0.6));
  g.recordSubmit(0, 100);
  EXPECT_EQ(g.leg(0).state, LegState::PartiallyFilled);

  g.recordFailure(1);
  EXPECT_EQ(dispatchAll(g), (Actions{cancel(0, 100), revert(0, BTC, SELL, 0.6)}));
  g.recordSubmit(0, 100);
  EXPECT_EQ(g.leg(0).state, LegState::PartiallyFilled);
  EXPECT_EQ(offered(g), Actions{});
}

TEST(OrderGroupUnwind, ResubmittedLegKeepsItsFills)
{
  auto g = pairGroup();
  g.recordFill(0, qty(0.6));
  g.recordCancel(0);
  g.recordSubmit(0, 202);
  EXPECT_EQ(g.leg(0).filledQty.raw(), qty(0.6).raw());

  g.recordFailure(1);
  EXPECT_EQ(dispatchAll(g), (Actions{cancel(0, 202), revert(0, BTC, SELL, 0.6)}));
  EXPECT_EQ(offered(g), Actions{});
}

// ── A fill reported before the id of its order ───────────────────

TEST(OrderGroupUnwind, IdAfterAFillKeepsTheStateAndTheFill)
{
  for (const double filled : {0.6, 1.0})
  {
    SCOPED_TRACE(filled);
    const auto state = filled < 1.0 ? LegState::PartiallyFilled : LegState::Filled;
    auto g = pairWithoutIds();
    g.recordFill(0, qty(filled));
    g.recordSubmit(0, 100);
    EXPECT_EQ(g.leg(0).state, state);
    EXPECT_EQ(g.leg(0).orderId, 100u);
    EXPECT_EQ(g.leg(0).filledQty.raw(), qty(filled).raw());
    EXPECT_EQ(g.findLegByOrderId(100), 0u);
  }
}

TEST(OrderGroupUnwind, GroupFilledBeforeItsIdsStaysFilled)
{
  auto g = pairWithoutIds();
  g.recordFill(0, qty(1.0));
  g.recordFill(1, qty(10.0));
  ASSERT_EQ(g.state(), OrderGroupState::Filled);
  g.recordSubmit(0, 100);
  g.recordSubmit(1, 101);
  EXPECT_EQ(g.state(), OrderGroupState::Filled);
}

TEST(OrderGroupUnwind, LegFilledBeforeItsIdIsOnlyReverted)
{
  auto g = pairWithoutIds();
  g.recordFill(0, qty(1.0));
  g.recordSubmit(0, 100);
  g.recordFailure(1);
  EXPECT_EQ(dispatchAll(g), (Actions{revert(0, BTC, SELL, 1.0)}));
  EXPECT_EQ(offered(g), Actions{});
}

// The first cancel had no order to name; the order is known only now.
TEST(OrderGroupUnwind, IdAfterAFillGetsItsOwnCancel)
{
  auto g = pairWithoutIds();
  g.recordFill(0, qty(0.6));
  g.recordFailure(1);
  ASSERT_EQ(dispatchAll(g), (Actions{cancel(0, 0), revert(0, BTC, SELL, 0.6)}));
  ASSERT_EQ(offered(g), Actions{});

  g.recordSubmit(0, 100);
  EXPECT_EQ(dispatchAll(g), (Actions{cancel(0, 100)})) << "and the revert is not repeated";
  g.recordSubmit(0, 100);
  EXPECT_EQ(offered(g), Actions{});
}

TEST(OrderGroupUnwind, SubmitOpensADeadLegWithoutAnId)
{
  for (const double filled : {0.0, 0.6})
  {
    for (const bool failed : {false, true})
    {
      SCOPED_TRACE(std::to_string(filled) + (failed ? " failed" : " cancelled"));
      auto g = pairWithoutIds();
      g.recordFill(0, qty(filled));
      failed ? g.recordFailure(0) : g.recordCancel(0);
      g.recordSubmit(0, 100);
      EXPECT_EQ(g.leg(0).state, LegState::Submitted);
      EXPECT_EQ(g.leg(0).orderId, 100u);
      EXPECT_EQ(g.leg(0).filledQty.raw(), qty(filled).raw());
    }
  }
}

TEST(OrderGroupUnwind, NewIdKeepsTheStateOfAFilledLeg)
{
  for (const double filled : {0.6, 1.0})
  {
    SCOPED_TRACE(filled);
    const auto state = filled < 1.0 ? LegState::PartiallyFilled : LegState::Filled;
    auto g = pairGroup();
    g.recordFill(0, qty(filled));
    g.recordSubmit(0, 202);
    EXPECT_EQ(g.leg(0).state, state);
    EXPECT_EQ(g.leg(0).orderId, 202u);
    EXPECT_EQ(g.leg(0).filledQty.raw(), qty(filled).raw());
    EXPECT_EQ(g.findLegByOrderId(202), 0u);
    EXPECT_FALSE(g.findLegByOrderId(100).has_value());
  }
}

TEST(OrderGroupUnwind, NewOrderOnAPartFilledLegIsCancelledUntilItFills)
{
  auto g = pairGroup();
  g.recordFill(0, qty(0.6));
  g.recordFailure(1);
  ASSERT_EQ(dispatchAll(g), (Actions{cancel(0, 100), revert(0, BTC, SELL, 0.6)}));

  g.recordSubmit(0, 202);
  EXPECT_EQ(dispatchAll(g), (Actions{cancel(0, 202)}));
  g.recordSubmit(0, 202);
  EXPECT_EQ(offered(g), Actions{});

  g.recordFill(0, qty(1.0));
  EXPECT_EQ(dispatchAll(g), (Actions{revert(0, BTC, SELL, 0.4)}));
  g.recordSubmit(0, 302);
  EXPECT_EQ(g.leg(0).state, LegState::Filled);
  EXPECT_EQ(offered(g), Actions{}) << "no order of the leg is open";
}

TEST(OrderGroupUnwind, IdOfAFilledLegIsNotCancelled)
{
  for (const OrderId id : {OrderId{100}, OrderId{202}})
  {
    SCOPED_TRACE(id);
    auto g = pairGroup();
    g.recordFill(0, qty(1.0));
    g.recordSubmit(0, id);
    EXPECT_EQ(g.leg(0).state, LegState::Filled);
    EXPECT_EQ(g.leg(0).orderId, id);
    g.recordFailure(1);
    EXPECT_EQ(dispatchAll(g), (Actions{revert(0, BTC, SELL, 1.0)}));
    g.recordSubmit(0, id);
    EXPECT_EQ(offered(g), Actions{});
  }
}

TEST(OrderGroupUnwind, FilledGroupStaysFilledWhenIdsAreReportedAgain)
{
  auto g = pairGroup();
  g.recordFill(0, qty(1.0));
  g.recordFill(1, qty(10.0));
  g.recordSubmit(0, 100);
  g.recordSubmit(1, 203);
  EXPECT_EQ(g.state(), OrderGroupState::Filled);
}

// The second order of the leg fills before its id is known.
TEST(OrderGroupUnwind, IdOfASecondOrderThatHasFilledKeepsTheLegFilled)
{
  auto g = pairGroup();
  g.recordCancel(0);
  g.recordFill(0, qty(1.0));
  ASSERT_EQ(g.leg(0).state, LegState::Filled);
  g.recordSubmit(0, 202);
  EXPECT_EQ(g.leg(0).state, LegState::Filled);
  g.recordFailure(1);
  EXPECT_EQ(dispatchAll(g), (Actions{revert(0, BTC, SELL, 1.0)}));
}

TEST(OrderGroupUnwind, FilledLegThatDiedIsOpenedByANewOrder)
{
  for (const double filled : {0.6, 1.0})
  {
    SCOPED_TRACE(filled);
    auto g = pairGroup();
    g.recordFill(0, qty(filled));
    g.recordCancel(0);
    g.recordSubmit(0, 202);
    EXPECT_EQ(g.leg(0).state, LegState::Submitted);
    g.recordFailure(1);
    EXPECT_EQ(dispatchAll(g), (Actions{cancel(0, 202), revert(0, BTC, SELL, filled)}));
  }
}

TEST(OrderGroupUnwind, ZeroIsNotTheIdOfAnyLeg)
{
  auto g = pairWithoutIds();
  EXPECT_FALSE(g.findLegByOrderId(0).has_value());
  g.recordSubmit(0, 0);
  g.recordSubmit(1, 101);
  EXPECT_FALSE(g.findLegByOrderId(0).has_value());
  EXPECT_EQ(g.findLegByOrderId(101), 1u);
}

TEST(OrderGroupUnwind, OrderSubmittedWithoutAnIdIsCancelledUnlessItHasFilled)
{
  auto g = pairWithoutIds();
  g.recordSubmit(0, 0);
  EXPECT_EQ(g.leg(0).state, LegState::Submitted);
  g.recordFill(1, qty(10.0));
  g.recordSubmit(1, 0);
  EXPECT_EQ(g.leg(1).state, LegState::Filled);
  g.recordFill(0, qty(0.6));
  g.recordSubmit(0, 0);
  EXPECT_EQ(g.leg(0).state, LegState::PartiallyFilled);

  const auto sol = g.addMarketLeg(SOL, BUY, qty(4.0));
  g.recordFailure(sol);
  EXPECT_EQ(dispatchAll(g), (Actions{cancel(0, 0), revert(0, BTC, SELL, 0.6),
                                     revert(1, ETH, BUY, 10.0)}));
  EXPECT_EQ(offered(g), Actions{});
}

TEST(OrderGroupUnwind, LegCancelledBeforeItsSubmitIsCancelledAgainAfterIt)
{
  OrderGroup g(1, OrderGroupPolicy::AllOrNothing);
  g.addMarketLeg(BTC, BUY, qty(1.0));
  g.addMarketLeg(ETH, SELL, qty(10.0));
  g.recordSubmit(0, 100);
  g.recordFailure(0);
  ASSERT_EQ(dispatchAll(g), (Actions{cancel(1, 0)}));
  g.recordSubmit(1, 101);
  EXPECT_EQ(dispatchAll(g), (Actions{cancel(1, 101)}));
  EXPECT_EQ(offered(g), Actions{});
}

TEST(OrderGroupUnwind, OneSidedReplacedOrderGetsItsOwnCancel)
{
  auto g = pairGroup(OrderGroupPolicy::OneSided);
  g.recordFill(0, qty(0.6));
  ASSERT_EQ(dispatchAll(g), (Actions{cancel(1, 101)}));
  g.recordReplaceAccepted(1, 101);
  EXPECT_EQ(offered(g), Actions{});
  g.recordReplaceAccepted(1, 202);
  EXPECT_EQ(dispatchAll(g), (Actions{cancel(1, 202)}));
  g.recordCancel(1);
  g.recordSubmit(1, 203);
  EXPECT_EQ(dispatchAll(g), (Actions{cancel(1, 203)}));
  EXPECT_EQ(offered(g), Actions{});
}

// The strategy sent the cancel of order 101; the replacement was acknowledged
// before the strategy could mark it. The mark is for 101, order 202 is live.
TEST(OrderGroupUnwind, MarkOfTheFormerOrdersCancelLeavesTheNewOrderOffered)
{
  for (const auto policy : {OrderGroupPolicy::AllOrNothing, OrderGroupPolicy::OneSided})
  {
    for (const bool replace : {false, true})
    {
      SCOPED_TRACE(std::string(policy == OrderGroupPolicy::OneSided ? "OneSided" : "AllOrNothing") +
                   (replace ? ", replace" : ", submit"));
      auto g = pairGroup(policy);
      policy == OrderGroupPolicy::OneSided ? g.recordFill(0, qty(1.0)) : g.recordFailure(0);
      ASSERT_EQ(offered(g).back().kind, CANCEL);
      replace ? g.recordReplaceAccepted(1, 202) : g.recordSubmit(1, 202);
      g.markActionDispatched(1, CANCEL);
      EXPECT_EQ(offered(g), (Actions{cancel(1, 202)}));
    }
  }
}

// ── Marking an action itself ─────────────────────────────────────

TEST(OrderGroupUnwind, MarkedActionCoversItsOwnQuantityWhateverWasOfferedSince)
{
  auto g = pairGroup();
  g.recordFill(0, qty(0.6));
  g.recordCancel(0);
  g.recordFailure(1);
  const auto sent = g.recommendedActions();
  ASSERT_EQ(sent.size(), 1u);
  ASSERT_EQ(sent[0].qty.raw(), qty(0.6).raw());

  g.recordFill(0, qty(0.9));
  ASSERT_EQ(offered(g), (Actions{revert(0, BTC, SELL, 0.9)}));
  g.markActionDispatched(sent[0]);
  EXPECT_EQ(offered(g), (Actions{revert(0, BTC, SELL, 0.3)}));
}

TEST(OrderGroupUnwind, MarkedCancelOfAFormerOrderLeavesTheNewOrderOffered)
{
  for (const auto policy : {OrderGroupPolicy::AllOrNothing, OrderGroupPolicy::OneSided})
  {
    for (const bool replace : {false, true})
    {
      SCOPED_TRACE(std::string(policy == OrderGroupPolicy::OneSided ? "OneSided" : "AllOrNothing") +
                   (replace ? ", replace" : ", submit"));
      auto g = pairGroup(policy);
      policy == OrderGroupPolicy::OneSided ? g.recordFill(0, qty(1.0)) : g.recordFailure(0);
      const auto sent = g.recommendedActions();
      ASSERT_EQ(sent.size(), 1u);
      ASSERT_EQ(sent[0].orderId, 101u);

      replace ? g.recordReplaceAccepted(1, 202) : g.recordSubmit(1, 202);
      ASSERT_EQ(offered(g), (Actions{cancel(1, 202)}));
      g.markActionDispatched(sent[0]);
      EXPECT_EQ(offered(g), (Actions{cancel(1, 202)}));

      g.markActionDispatched(g.recommendedActions().at(0));
      EXPECT_EQ(offered(g), Actions{});
    }
  }
}

TEST(OrderGroupUnwind, MarkedActionBeginsTheUnwind)
{
  auto g = pairGroup();
  g.recordCancel(0);
  const auto sent = g.recommendedActions();
  ASSERT_EQ(sent.size(), 1u);
  g.markActionDispatched(sent[0]);
  g.recordFill(0, qty(1.0));
  ASSERT_EQ(g.leg(0).state, LegState::Filled);
  EXPECT_EQ(g.state(), OrderGroupState::Reverting);
  EXPECT_EQ(offered(g), (Actions{revert(0, BTC, SELL, 1.0)}));
}

// A strategy that marks the action it sent and then the leg by kind must not
// cover the same offer twice: the fill that came in between would be lost.
TEST(OrderGroupUnwind, MarkedRevertIsTakenOutOfTheOffer)
{
  auto g = pairGroup();
  g.recordFill(0, qty(0.6));
  g.recordCancel(0);
  g.recordFill(1, qty(4.0));
  g.recordFailure(1);
  const auto sent = g.recommendedActions();
  ASSERT_EQ(sent.size(), 2u);
  ASSERT_EQ(sent[0].qty.raw(), qty(0.6).raw());

  g.recordFill(0, qty(0.9));
  g.recordFill(1, qty(5.0));
  g.markActionDispatched(sent[0]);
  g.markActionDispatched(0, REVERT);
  g.markActionDispatched(0, REVERT);
  EXPECT_EQ(offered(g), (Actions{revert(0, BTC, SELL, 0.3), revert(1, ETH, BUY, 5.0)}));
}

TEST(OrderGroupUnwind, MarkedRevertLeavesTheOtherLegsOffer)
{
  auto g = pairGroup();
  g.recordFill(0, qty(0.6));
  g.recordCancel(0);
  g.recordFill(1, qty(4.0));
  g.recordFailure(1);
  const auto sent = g.recommendedActions();
  ASSERT_EQ(sent.size(), 2u);

  g.recordFill(1, qty(5.0));
  g.markActionDispatched(sent[0]);
  g.markActionDispatched(1, REVERT);
  EXPECT_EQ(offered(g), (Actions{revert(1, ETH, BUY, 1.0)}));
}

TEST(OrderGroupUnwind, MarkedRevertOfTheSecondLegLeavesTheFirstLegsOffer)
{
  auto g = pairGroup();
  g.recordFill(0, qty(0.6));
  g.recordCancel(0);
  g.recordFill(1, qty(4.0));
  g.recordFailure(1);
  const auto sent = g.recommendedActions();
  ASSERT_EQ(sent.size(), 2u);

  g.markActionDispatched(sent[1]);
  g.markActionDispatched(0, REVERT);
  EXPECT_EQ(offered(g), Actions{});
}

// A fill that arrives before the submit is recorded: the leg has no order id
// yet, so its cancel and its revert differ only in their kind.
TEST(OrderGroupUnwind, MarkedRevertLeavesTheCancelOfALegWithoutAnOrderId)
{
  OrderGroup g(1, OrderGroupPolicy::AllOrNothing);
  g.addMarketLeg(BTC, BUY, qty(1.0));
  g.addMarketLeg(ETH, SELL, qty(10.0));
  g.recordFill(0, qty(0.6));
  g.recordFailure(1);
  const auto sent = g.recommendedActions();
  ASSERT_EQ(offered(g), (Actions{cancel(0, 0), revert(0, BTC, SELL, 0.6)}));

  g.markActionDispatched(sent.at(1));
  g.markActionDispatched(0, CANCEL);
  EXPECT_EQ(offered(g), Actions{});
}

TEST(OrderGroupUnwind, RevertMarkedTwiceDoesNotCoverALaterFill)
{
  auto g = pairGroup();
  g.recordFill(0, qty(0.6));
  g.recordCancel(0);
  const auto sent = g.recommendedActions();
  ASSERT_EQ(sent.size(), 2u);
  ASSERT_EQ(sent[1].kind, REVERT);
  g.markActionDispatched(sent[1]);
  g.markActionDispatched(sent[1]);
  g.recordFill(0, qty(0.9));
  EXPECT_EQ(offered(g), (Actions{cancel(1, 101), revert(0, BTC, SELL, 0.3)}));
}

TEST(OrderGroupUnwind, MarkOfAnUnknownLegThrowsAndMarksNothing)
{
  auto g = pairGroup();
  g.recordFill(0, qty(1.0));
  g.recordFailure(1);
  auto action = g.recommendedActions().at(0);
  action.legIndex = 2;
  EXPECT_THROW(g.markActionDispatched(2, CANCEL), std::out_of_range);
  EXPECT_THROW(g.markActionDispatched(2, REVERT), std::out_of_range);
  EXPECT_THROW(g.markActionDispatched(action), std::out_of_range);
  EXPECT_EQ(offered(g), (Actions{revert(0, BTC, SELL, 1.0)}));
}

TEST(OrderGroupUnwind, MarkedRevertOfAnOlderListShrinksTheOffer)
{
  auto g = pairGroup();
  g.recordFill(0, qty(0.6));
  g.recordCancel(0);
  g.recordFill(1, qty(4.0));
  g.recordFailure(1);
  const auto older = g.recommendedActions();
  ASSERT_EQ(older.size(), 2u);
  g.recordFill(0, qty(0.8));
  ASSERT_EQ(offered(g), (Actions{revert(0, BTC, SELL, 0.8), revert(1, ETH, BUY, 4.0)}));

  // 0.2 of the latest offer are left for the mark by kind, 0.1 filled since.
  g.recordFill(0, qty(0.9));
  g.recordFill(1, qty(5.0));
  g.markActionDispatched(older[0]);
  g.markActionDispatched(0, REVERT);
  EXPECT_EQ(g.leg(0).revertedQty.raw(), qty(0.8).raw());
  EXPECT_EQ(g.leg(1).revertedQty.raw(), 0);
  g.markActionDispatched(0, REVERT);
  g.markActionDispatched(1, REVERT);
  EXPECT_EQ(offered(g), (Actions{revert(0, BTC, SELL, 0.1), revert(1, ETH, BUY, 1.0)}));
}

TEST(OrderGroupUnwind, MarkedCancelIsTakenOutOfTheOffer)
{
  auto g = pairGroup();
  g.recordFill(1, qty(4.0));
  g.recordFailure(0);
  const auto sent = g.recommendedActions();
  ASSERT_EQ(sent.size(), 2u);
  ASSERT_EQ(sent[0].kind, CANCEL);
  g.markActionDispatched(sent[0]);
  g.markActionDispatched(1, CANCEL);
  EXPECT_EQ(offered(g), (Actions{revert(1, ETH, BUY, 4.0)}));
}

// The exchange reuses the id: the second order is a new one with its own
// cancel, which the offer of the first does not cover.
TEST(OrderGroupUnwind, MarkedCancelDoesNotCoverTheNextOrderWithTheSameId)
{
  auto g = pairGroup();
  g.recordFailure(0);
  const auto sent = g.recommendedActions();
  ASSERT_EQ(sent.size(), 1u);
  g.markActionDispatched(sent[0]);
  g.recordCancel(1);
  g.recordSubmit(1, 101);
  g.markActionDispatched(1, CANCEL);
  EXPECT_EQ(offered(g), (Actions{cancel(1, 101)}));
}

TEST(OrderGroupUnwind, MarkedCancelOfAFormerOrderKeepsTheOfferOfTheNewOne)
{
  for (const auto policy : {OrderGroupPolicy::AllOrNothing, OrderGroupPolicy::OneSided})
  {
    SCOPED_TRACE(policy == OrderGroupPolicy::OneSided ? "OneSided" : "AllOrNothing");
    auto g = pairGroup(policy);
    policy == OrderGroupPolicy::OneSided ? g.recordFill(0, qty(1.0)) : g.recordFailure(0);
    const auto former = g.recommendedActions();
    ASSERT_EQ(former.size(), 1u);
    g.recordReplaceAccepted(1, 202);
    ASSERT_EQ(offered(g), (Actions{cancel(1, 202)}));

    g.markActionDispatched(former[0]);
    g.markActionDispatched(1, CANCEL);  // the new order's cancel is still offered
    EXPECT_EQ(offered(g), Actions{});
  }
}

// ── A list cut to its first actions ──────────────────────────────

TEST(OrderGroupUnwind, CutListReturnsTheFirstActions)
{
  auto g = pairGroup();
  g.recordFill(0, qty(0.6));
  g.recordFill(1, qty(4.0));
  g.recordFailure(1);
  const Actions all{cancel(0, 100), revert(0, BTC, SELL, 0.6), revert(1, ETH, BUY, 4.0)};
  EXPECT_EQ(offered(g), all);
  for (size_t room = 0; room <= 4; ++room)
  {
    SCOPED_TRACE(room);
    EXPECT_EQ(offered(g, room), Actions(all.begin(), all.begin() + std::min<size_t>(room, 3)));
  }
}

TEST(OrderGroupUnwind, MarkCoversOnlyWhatTheCutListHeld)
{
  auto g = pairGroup();
  g.recordFill(0, qty(0.6));
  g.recordFill(1, qty(4.0));
  g.recordFailure(1);
  ASSERT_EQ(offered(g, 2), (Actions{cancel(0, 100), revert(0, BTC, SELL, 0.6)}));
  g.markActionDispatched(1, REVERT);
  g.markActionDispatched(0, REVERT);
  EXPECT_EQ(offered(g), (Actions{cancel(0, 100), revert(1, ETH, BUY, 4.0)}));

  ASSERT_EQ(offered(g, 1), (Actions{cancel(0, 100)}));
  g.markActionDispatched(1, REVERT);
  g.markActionDispatched(0, CANCEL);
  EXPECT_EQ(offered(g), (Actions{revert(1, ETH, BUY, 4.0)}));

  ASSERT_EQ(offered(g, 0), Actions{});
  g.markActionDispatched(1, REVERT);
  EXPECT_EQ(offered(g), (Actions{revert(1, ETH, BUY, 4.0)}));
}

// ── OneSided ─────────────────────────────────────────────────────

namespace
{
OrderGroup oneSidedTrio()
{
  OrderGroup g(1, OrderGroupPolicy::OneSided);
  g.addLimitLeg(BTC, BUY, Price::fromDouble(50000.0), qty(1.0));
  g.addLimitLeg(ETH, SELL, Price::fromDouble(3000.0), qty(10.0));
  g.addLimitLeg(SOL, BUY, Price::fromDouble(150.0), qty(5.0));
  for (size_t i = 0; i < 3; ++i)
  {
    g.recordSubmit(i, 200 + i);
  }
  return g;
}
}  // namespace

TEST(OrderGroupUnwind, OneSidedCancelsAPartFilledSecondLeg)
{
  auto g = oneSidedTrio();
  g.recordFill(0, qty(0.5));
  g.recordFill(1, qty(4.0));
  EXPECT_EQ(dispatchAll(g), (Actions{cancel(1, 201), cancel(2, 202)}));
  EXPECT_EQ(offered(g), Actions{});

  // Later fills on either leg ask for nothing more.
  g.recordFill(0, qty(1.0));
  g.recordFill(1, qty(5.0));
  EXPECT_EQ(offered(g), Actions{});
}

TEST(OrderGroupUnwind, OneSidedCancelsTheNewOrderOfAPartFilledLegUntilItFills)
{
  auto g = pairGroup(OrderGroupPolicy::OneSided);
  g.recordFill(0, qty(1.0));
  g.recordFill(1, qty(4.0));
  ASSERT_EQ(dispatchAll(g), (Actions{cancel(1, 101)}));
  g.recordSubmit(0, 202);
  EXPECT_EQ(offered(g), Actions{});
  g.recordSubmit(1, 203);
  EXPECT_EQ(dispatchAll(g), (Actions{cancel(1, 203)}));
  g.recordFill(1, qty(10.0));
  g.recordSubmit(1, 303);
  EXPECT_EQ(offered(g), Actions{});
}

TEST(OrderGroupUnwind, OneSidedKeepsTheLegThatFilledFirst)
{
  auto g = oneSidedTrio();
  g.recordFill(2, qty(0.5));
  g.recordFill(0, qty(1.0));
  g.recordFill(1, qty(4.0));
  EXPECT_EQ(offered(g), (Actions{cancel(1, 201)})) << "leg 0 is filled, leg 2 is kept";
}

TEST(OrderGroupUnwind, OneSidedZeroFillDoesNotChooseALeg)
{
  auto g = oneSidedTrio();
  g.recordFill(0, qty(0.0));
  EXPECT_EQ(offered(g), Actions{});
  g.recordFill(1, qty(4.0));
  EXPECT_EQ(offered(g), (Actions{cancel(0, 200), cancel(2, 202)}));
}

TEST(OrderGroupUnwind, OneSidedGoesOnWhenTheKeptLegDies)
{
  for (const bool failed : {false, true})
  {
    SCOPED_TRACE(failed ? "failed" : "cancelled");
    auto g = oneSidedTrio();
    g.recordFill(0, qty(0.5));
    failed ? g.recordFailure(0) : g.recordCancel(0);
    EXPECT_EQ(dispatchAll(g), (Actions{cancel(1, 201), cancel(2, 202)}));

    // A leg opened afterwards is still not the kept one.
    g.recordCancel(1);
    g.recordSubmit(1, 301);
    EXPECT_EQ(dispatchAll(g), (Actions{cancel(1, 301)}));
    EXPECT_EQ(offered(g), Actions{});
  }
}

TEST(OrderGroupUnwind, OneSidedLateFillOnACancelledLegChoosesIt)
{
  auto g = oneSidedTrio();
  g.recordCancel(1);
  EXPECT_EQ(offered(g), Actions{});
  g.recordFill(1, qty(4.0));
  EXPECT_EQ(g.leg(1).state, LegState::Cancelled);
  EXPECT_EQ(offered(g), (Actions{cancel(0, 200), cancel(2, 202)}));
}

TEST(OrderGroupUnwind, OneSidedNeverRevertsAndIgnoresFailuresWithoutAFill)
{
  auto g = oneSidedTrio();
  g.recordFailure(0);
  g.recordCancel(1);
  EXPECT_EQ(offered(g), Actions{});
  g.recordFill(2, qty(5.0));
  EXPECT_EQ(offered(g), Actions{});
}

// ── state() ──────────────────────────────────────────────────────

namespace
{
enum class Put : uint8_t
{
  Pending,
  Open,
  Part,
  Full,
  Cancelled,      // nothing filled
  PartCancelled,  // a part filled, then cancelled
  Failed,         // nothing filled
  PartFailed,
};

constexpr std::array<Put, 8> kPuts{Put::Pending, Put::Open, Put::Part, Put::Full,
                                   Put::Cancelled, Put::PartCancelled, Put::Failed, Put::PartFailed};

const char* name(Put p)
{
  static const char* const names[] = {"pending", "open", "part", "full",
                                      "cancelled", "part+cancelled", "failed", "part+failed"};
  return names[static_cast<size_t>(p)];
}

void put(OrderGroup& g, size_t leg, Put p)
{
  if (p == Put::Pending)
  {
    return;
  }
  g.recordSubmit(leg, 100 + leg);
  if (p == Put::Part || p == Put::PartCancelled || p == Put::PartFailed)
  {
    g.recordFill(leg, qty(0.5));
  }
  if (p == Put::Full)
  {
    g.recordFill(leg, qty(1.0));
  }
  if (p == Put::Cancelled || p == Put::PartCancelled)
  {
    g.recordCancel(leg);
  }
  if (p == Put::Failed || p == Put::PartFailed)
  {
    g.recordFailure(leg);
  }
}

// One row per leg 0, one letter per leg 1, both in the order of kPuts:
// P Pending, S Submitted, p PartiallyFilled, F Filled, C Cancelled,
// R Reverting, X Failed.
using StateTable = std::array<const char*, kPuts.size()>;

char letter(OrderGroupState s) { return "PSpFCRX"[static_cast<size_t>(s)]; }

void expectStates(OrderGroupPolicy policy, const StateTable& table)
{
  for (size_t a = 0; a < kPuts.size(); ++a)
  {
    for (size_t b = 0; b < kPuts.size(); ++b)
    {
      OrderGroup g(1, policy);
      g.addMarketLeg(BTC, BUY, qty(1.0));
      g.addMarketLeg(ETH, SELL, qty(1.0));
      put(g, 0, kPuts[a]);
      put(g, 1, kPuts[b]);
      EXPECT_EQ(letter(g.state()), table[a][b])
          << "leg 0 " << name(kPuts[a]) << ", leg 1 " << name(kPuts[b]);
    }
  }
}
}  // namespace

TEST(OrderGroupUnwind, StateOfEveryPairAllOrNothing)
{
  const StateTable table{
      "PPPPRRRR",  // pending
      "PSSpRRRR",  // open
      "PSSpRRRR",  // part
      "PppFRRRR",  // full
      "RRRRCRRR",  // cancelled
      "RRRRRRRR",  // part+cancelled
      "RRRRRRRR",  // failed
      "RRRRRRRR",  // part+failed
  };
  expectStates(OrderGroupPolicy::AllOrNothing, table);
}

TEST(OrderGroupUnwind, StateOfEveryPairOtherPoliciesIsUnchanged)
{
  const StateTable table{
      "PPPPPPPP",  // pending
      "PSSppppp",  // open
      "PSSppppp",  // part
      "PppFpppp",  // full
      "PpppCCCC",  // cancelled
      "PpppCCCC",  // part+cancelled
      "PpppCCXX",  // failed
      "PpppCCXX",  // part+failed
  };
  {
    SCOPED_TRACE("BestEffort");
    expectStates(OrderGroupPolicy::BestEffort, table);
  }
  {
    SCOPED_TRACE("OneSided");
    expectStates(OrderGroupPolicy::OneSided, table);
  }
}

TEST(OrderGroupUnwind, StateOfASingleLegGroup)
{
  const auto stateOf = [](Put p)
  {
    OrderGroup g(1, OrderGroupPolicy::AllOrNothing);
    g.addMarketLeg(BTC, BUY, qty(1.0));
    put(g, 0, p);
    return g.state();
  };
  EXPECT_EQ(stateOf(Put::Pending), OrderGroupState::Pending);
  EXPECT_EQ(stateOf(Put::Open), OrderGroupState::Submitted);
  EXPECT_EQ(stateOf(Put::Full), OrderGroupState::Filled);
  EXPECT_EQ(stateOf(Put::Cancelled), OrderGroupState::Cancelled);
  EXPECT_EQ(stateOf(Put::PartCancelled), OrderGroupState::Reverting);
  EXPECT_EQ(stateOf(Put::Failed), OrderGroupState::Reverting);
}

TEST(OrderGroupUnwind, StateStaysRevertingWhileTheUnwindRuns)
{
  auto g = pairGroup();
  g.recordFill(0, qty(0.6));
  g.recordCancel(0);
  EXPECT_EQ(g.state(), OrderGroupState::Reverting);
  dispatchAll(g);
  EXPECT_EQ(g.state(), OrderGroupState::Reverting);
  g.recordCancel(1);
  EXPECT_EQ(g.state(), OrderGroupState::Reverting);
}

// ── Every order of events against a model of the exchange ────────

namespace
{
enum class Event : uint8_t
{
  Submit,
  FillPart,
  FillAll,
  Cancel,
  Fail,
};
using Script = std::vector<Event>;

struct Step
{
  size_t leg;
  Event event;
};

// Every way one leg gets to {nothing, a part, all} filled x {open, cancelled,
// failed}, fills reported after the end of the order included, plus the leg
// that is never submitted.
std::vector<Script> legScripts()
{
  std::vector<Script> out{{}};
  const std::vector<Script> fills{
      {}, {Event::FillPart}, {Event::FillAll}, {Event::FillPart, Event::FillAll}};
  for (const auto& f : fills)
  {
    Script open{Event::Submit};
    open.insert(open.end(), f.begin(), f.end());
    out.push_back(open);
    for (const Event end : {Event::Cancel, Event::Fail})
    {
      for (size_t at = 1; at <= open.size(); ++at)
      {
        Script s = open;
        s.insert(s.begin() + static_cast<std::ptrdiff_t>(at), end);
        out.push_back(s);
      }
    }
  }
  return out;
}

void interleave(const Script& a, const Script& b, size_t i, size_t j, std::vector<Step>& steps,
                const std::function<void(const std::vector<Step>&)>& visit)
{
  if (i == a.size() && j == b.size())
  {
    visit(steps);
    return;
  }
  if (i < a.size())
  {
    steps.push_back({0, a[i]});
    interleave(a, b, i + 1, j, steps, visit);
    steps.pop_back();
  }
  if (j < b.size())
  {
    steps.push_back({1, b[j]});
    interleave(a, b, i, j + 1, steps, visit);
    steps.pop_back();
  }
}

void forEveryOrderOfEvents(const std::function<void(const std::vector<Step>&)>& visit)
{
  const auto scripts = legScripts();
  std::vector<Step> steps;
  for (const auto& a : scripts)
  {
    for (const auto& b : scripts)
    {
      interleave(a, b, 0, 0, steps, visit);
    }
  }
}

// When the exchange confirms a cancel the group asked for.
enum class Confirm : uint8_t
{
  AtOnce,  // before the strategy marks the action
  AtEnd,   // after every other event
};

// Two legs, the orders behind them and the position they leave. Events move
// the exchange and are reported to the group; recommended actions are executed
// on the exchange. The first broken rule is kept in `problem`.
class Exchange
{
 public:
  Exchange(OrderGroupPolicy policy, Confirm confirm)
      : _policy(policy), _confirm(confirm), _group(1, policy)
  {
    _group.addMarketLeg(BTC, BUY, _legs[0].target);
    _group.addMarketLeg(ETH, SELL, _legs[1].target);
  }

  const std::string& problem() const { return _problem; }

  void report(const Step& step)
  {
    Leg& leg = _legs[step.leg];
    switch (step.event)
    {
      case Event::Submit:
        leg.orderId = 100 + step.leg;
        leg.live = true;
        leg.groupSeesOpen = true;
        leg.cancelSent = false;
        _group.recordSubmit(step.leg, leg.orderId);
        break;
      case Event::FillPart:
        fill(step.leg, leg.part);
        break;
      case Event::FillAll:
        fill(step.leg, leg.target);
        leg.live = false;
        leg.groupSeesOpen = false;
        leg.dead = false;
        break;
      case Event::Cancel:
        die(leg);
        _group.recordCancel(step.leg);
        break;
      case Event::Fail:
        die(leg);
        _group.recordFailure(step.leg);
        break;
    }
  }

  std::vector<OrderGroupAction> offer()
  {
    auto actions = _group.recommendedActions();
    if (!actions.empty() && !active())
    {
      fail("an action without a reason");
    }
    bool revertSeen = false;
    size_t previousLeg = 0;
    for (size_t i = 0; i < actions.size(); ++i)
    {
      const auto& a = actions[i];
      const bool isRevert = a.kind == REVERT;
      if (revertSeen && !isRevert)
      {
        fail("a cancel after a revert");
      }
      if (i > 0 && isRevert == revertSeen && a.legIndex <= previousLeg)
      {
        fail("legs out of order");
      }
      revertSeen = isRevert;
      previousLeg = a.legIndex;
    }
    return actions;
  }

  void execute(const OrderGroupAction& a)
  {
    Leg& leg = _legs[a.legIndex];
    if (a.kind == CANCEL)
    {
      if (a.orderId != leg.orderId)
      {
        fail("cancel of another order");
      }
      if (leg.cancelSent)
      {
        fail("an order cancelled twice");
      }
      if (!leg.groupSeesOpen)
      {
        fail("cancel of an order known to be closed");
      }
      if (_policy == OrderGroupPolicy::OneSided && _kept == static_cast<int>(a.legIndex))
      {
        fail("cancel of the kept leg");
      }
      leg.cancelSent = true;
      leg.confirmDue = leg.live;
      leg.live = false;
      if (_confirm == Confirm::AtOnce)
      {
        confirm(a.legIndex);
      }
      return;
    }
    if (_policy != OrderGroupPolicy::AllOrNothing)
    {
      fail("a revert under this policy");
    }
    if (a.symbol != leg.symbol || a.side == leg.side)
    {
      fail("revert of the wrong symbol or side");
    }
    if (a.qty.raw() <= 0)
    {
      fail("revert of nothing");
    }
    leg.reverted += a.qty.raw();
    trade(a.symbol, a.side, a.qty.raw());
    if (leg.reverted > leg.filled)
    {
      fail("reverted more than was filled");
    }
  }

  void mark(const OrderGroupAction& a)
  {
    _group.markActionDispatched(a.legIndex, a.kind);
    _begun = true;
  }

  // Dispatches until the group is satisfied, then checks that it had reason to be.
  void dispatch()
  {
    for (int round = 0; round < 4; ++round)
    {
      const auto actions = offer();
      if (actions.empty())
      {
        checkSettled();
        return;
      }
      for (const auto& a : actions)
      {
        execute(a);
        mark(a);
      }
    }
    fail("the same actions again and again");
  }

  void finish()
  {
    dispatch();
    for (size_t i = 0; i < _legs.size(); ++i)
    {
      confirm(i);
    }
    dispatch();
  }

 private:
  struct Leg
  {
    SymbolId symbol;
    uint8_t side;
    Quantity part;
    Quantity target;
    OrderId orderId = 0;
    int64_t filled = 0;
    int64_t reverted = 0;
    bool live = false;          // the exchange can still fill the order
    bool groupSeesOpen = true;  // by the events reported so far; pending counts
    bool dead = false;          // cancelled or failed, and not completed since
    bool cancelSent = false;    // for the current order
    bool confirmDue = false;
  };

  static void die(Leg& leg)
  {
    leg.live = false;
    leg.groupSeesOpen = false;
    leg.dead = true;
    leg.confirmDue = false;
  }

  void confirm(size_t legIdx)
  {
    if (_legs[legIdx].confirmDue)
    {
      die(_legs[legIdx]);
      _group.recordCancel(legIdx);
    }
  }

  void fill(size_t legIdx, Quantity cumulative)
  {
    Leg& leg = _legs[legIdx];
    trade(leg.symbol, leg.side, cumulative.raw() - leg.filled);
    leg.filled = cumulative.raw();
    if (leg.filled == leg.target.raw())
    {
      leg.confirmDue = false;  // completed: the exchange has nothing to cancel
    }
    if (_kept < 0)
    {
      _kept = static_cast<int>(legIdx);
    }
    _group.recordFill(legIdx, cumulative);
  }

  void trade(SymbolId symbol, uint8_t side, int64_t raw)
  {
    _position[symbol == BTC ? 0 : 1] += side == BUY ? raw : -raw;
  }

  bool active() const
  {
    switch (_policy)
    {
      case OrderGroupPolicy::AllOrNothing:
        return _begun || _legs[0].dead || _legs[1].dead;
      case OrderGroupPolicy::OneSided:
        return _kept >= 0;
      case OrderGroupPolicy::BestEffort:
        break;
    }
    return false;
  }

  void checkSettled()
  {
    if (!active())
    {
      return;
    }
    for (size_t i = 0; i < _legs.size(); ++i)
    {
      const bool kept = _policy == OrderGroupPolicy::OneSided && _kept == static_cast<int>(i);
      if (_legs[i].live && !kept)
      {
        fail("order " + std::to_string(_legs[i].orderId) + " left open");
      }
    }
    if (_policy == OrderGroupPolicy::AllOrNothing && (_position[0] != 0 || _position[1] != 0))
    {
      fail("position left open: BTC " +
           std::to_string(Quantity::fromRaw(_position[0]).toDouble()) + ", ETH " +
           std::to_string(Quantity::fromRaw(_position[1]).toDouble()));
    }
  }

  void fail(std::string what)
  {
    if (_problem.empty())
    {
      _problem = std::move(what);
    }
  }

  OrderGroupPolicy _policy;
  Confirm _confirm;
  OrderGroup _group;
  std::array<Leg, 2> _legs{Leg{BTC, BUY, qty(0.6), qty(1.0)},
                           Leg{ETH, SELL, qty(4.0), qty(10.0)}};
  std::array<int64_t, 2> _position{};
  int _kept = -1;  // OneSided: the leg with the first fill
  bool _begun = false;
  std::string _problem;
};

std::string describe(const std::vector<Step>& steps)
{
  static const char* const names[] = {"submit", "part", "all", "cancel", "fail"};
  std::string out;
  for (const auto& s : steps)
  {
    out += (out.empty() ? "" : " ") + std::to_string(s.leg) + ":" +
           names[static_cast<size_t>(s.event)];
  }
  return out;
}

// Counts the runs and keeps the first few broken ones for the message.
class Tally
{
 public:
  void add(const Exchange& exchange, const std::vector<Step>& steps, const std::string& how)
  {
    ++runs;
    if (exchange.problem().empty())
    {
      return;
    }
    if (++broken <= 5)
    {
      examples += "\n  [" + describe(steps) + "] " + how + ": " + exchange.problem();
    }
  }

  size_t runs = 0;
  size_t broken = 0;
  std::string examples;
};

constexpr size_t kOrdersOfEvents = 9655;

const char* name(Confirm c)
{
  return c == Confirm::AtOnce ? "cancels confirmed at once" : "cancels confirmed at the end";
}

void dispatchAfterEveryEvent(OrderGroupPolicy policy)
{
  for (const auto confirm : {Confirm::AtOnce, Confirm::AtEnd})
  {
    SCOPED_TRACE(name(confirm));
    Tally tally;
    forEveryOrderOfEvents(
        [&](const std::vector<Step>& steps)
        {
          Exchange exchange(policy, confirm);
          for (const auto& s : steps)
          {
            exchange.report(s);
            exchange.dispatch();
          }
          exchange.finish();
          tally.add(exchange, steps, "dispatched after every event");
        });
    EXPECT_EQ(tally.runs, kOrdersOfEvents);
    EXPECT_EQ(tally.broken, 0u) << tally.examples;
  }
}

void dispatchAtTheEnd(OrderGroupPolicy policy)
{
  Tally tally;
  forEveryOrderOfEvents(
      [&](const std::vector<Step>& steps)
      {
        Exchange exchange(policy, Confirm::AtEnd);
        for (const auto& s : steps)
        {
          exchange.report(s);
        }
        exchange.finish();
        tally.add(exchange, steps, "dispatched at the end");
      });
  EXPECT_EQ(tally.runs, kOrdersOfEvents);
  EXPECT_EQ(tally.broken, 0u) << tally.examples;
}

// The strategy reads the list and sends the orders; the next fill, cancel or
// rejection arrives before it marks them.
void eventBetweenOfferAndMark(OrderGroupPolicy policy)
{
  Tally tally;
  forEveryOrderOfEvents(
      [&](const std::vector<Step>& steps)
      {
        Exchange exchange(policy, Confirm::AtEnd);
        std::vector<OrderGroupAction> sent;
        const auto markSent = [&]
        {
          for (const auto& a : sent)
          {
            exchange.mark(a);
          }
          sent.clear();
        };
        for (const auto& s : steps)
        {
          if (s.event == Event::Submit)
          {
            markSent();
          }
          exchange.report(s);
          markSent();
          sent = exchange.offer();
          for (const auto& a : sent)
          {
            exchange.execute(a);
          }
        }
        markSent();
        exchange.finish();
        tally.add(exchange, steps, "marked after the next event");
      });
  EXPECT_EQ(tally.runs, kOrdersOfEvents);
  EXPECT_EQ(tally.broken, 0u) << tally.examples;
}
}  // namespace

TEST(OrderGroupUnwindTable, AllOrNothingDispatchedAfterEveryEvent)
{
  dispatchAfterEveryEvent(OrderGroupPolicy::AllOrNothing);
}

TEST(OrderGroupUnwindTable, AllOrNothingDispatchedAtTheEnd)
{
  dispatchAtTheEnd(OrderGroupPolicy::AllOrNothing);
}

// One early dispatch at every possible moment, the rest at the end.
TEST(OrderGroupUnwindTable, AllOrNothingDispatchedOnceInBetween)
{
  Tally tally;
  forEveryOrderOfEvents(
      [&](const std::vector<Step>& steps)
      {
        for (size_t early = 0; early + 1 < steps.size(); ++early)
        {
          Exchange exchange(OrderGroupPolicy::AllOrNothing, Confirm::AtEnd);
          for (size_t i = 0; i < steps.size(); ++i)
          {
            exchange.report(steps[i]);
            if (i == early)
            {
              exchange.dispatch();
            }
          }
          exchange.finish();
          tally.add(exchange, steps, "dispatched after event " + std::to_string(early));
        }
      });
  EXPECT_EQ(tally.broken, 0u) << "of " << tally.runs << tally.examples;
}

TEST(OrderGroupUnwindTable, AllOrNothingEventBetweenOfferAndMark)
{
  eventBetweenOfferAndMark(OrderGroupPolicy::AllOrNothing);
}

TEST(OrderGroupUnwindTable, OneSidedCancelsEveryOtherOrderOnce)
{
  dispatchAfterEveryEvent(OrderGroupPolicy::OneSided);
  dispatchAtTheEnd(OrderGroupPolicy::OneSided);
}

TEST(OrderGroupUnwindTable, OneSidedEventBetweenOfferAndMark)
{
  eventBetweenOfferAndMark(OrderGroupPolicy::OneSided);
}

TEST(OrderGroupUnwindTable, BestEffortNeverRecommendsAnything)
{
  dispatchAfterEveryEvent(OrderGroupPolicy::BestEffort);
}
