/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * The cancel of a conditional order at Bitget. The endpoint takes a list of
 * orders, cancels every conditional order of the symbol when there is none, and
 * answers with the orders it cancelled and the ones it did not, both under the
 * code of success.
 */

#include "fake_venue.h"

#include <gtest/gtest.h>

#include <string>

using namespace lrvx;
using namespace lrvx::test;

namespace
{

using Plan = BitgetPlanRoute;

const std::string kWhy = "The order has been triggered";

// Cancels order 1, which the venue knows as EX-1, and gives `text` as the answer.
void cancelWith(Rig<Plan>& r, const std::string& text)
{
  r.submit(1);
  r.answerCancel(answer(text));
  r.ex->cancelOrder(1);
}

TEST(BitgetStopCancel, TheRequestListsTheOneOrder)
{
  Rig<Plan> r;
  r.submit(1);
  r.answerSubmit(2, held());
  r.submit(2);

  r.ex->cancelOrder(1);
  r.ex->cancelOrder(2);

  const auto cancels = r.cancels();
  ASSERT_EQ(cancels.size(), 2u);
  const std::string common =
      R"({"symbol":"BTCUSDT","productType":"USDT-FUTURES","marginCoin":"USDT",)"
      R"("planType":"normal_plan","orderIdList":[{)";
  EXPECT_EQ(cancels[0].body, common + R"("orderId":"EX-1"}]})");
  EXPECT_EQ(cancels[1].body, common + R"("clientOid":"2"}]})");
  EXPECT_TRUE(r.drain().empty());
  EXPECT_FALSE(r.tracker.isActive(1));
  EXPECT_FALSE(r.tracker.isActive(2));
}

TEST(BitgetStopCancel, AnOrdinaryOrderIsNotSentAsAList)
{
  Rig<BitgetRoute> r;
  r.submit(1);

  r.ex->cancelOrder(1);

  const auto cancels = r.cancels();
  ASSERT_EQ(cancels.size(), 1u);
  EXPECT_EQ(
      cancels[0].body,
      R"({"symbol":"BTCUSDT","productType":"USDT-FUTURES","marginCoin":"USDT","orderId":"EX-1"})");
  EXPECT_FALSE(r.tracker.isActive(1));
}

TEST(BitgetStopCancel, AStopTheVenueDidNotCancelStaysLive)
{
  const std::string refusals[] = {
      Plan::refusal("EX-1", "1", kWhy),
      Plan::refusal("EX-1", "", kWhy),
      Plan::refusal("", "1", kWhy),
      Plan::refusal("EX-7", "7", "another one") + "," + Plan::refusal("EX-1", "1", kWhy),
  };
  for (const auto& refusal : refusals)
  {
    for (const auto& done : {std::string(), Plan::entry("EX-7", "7")})
    {
      SCOPED_TRACE(done + " / " + refusal);
      Rig<Plan> r;
      cancelWith(r, Plan::cancelAnswer(done, refusal));

      expectOnly(r.drain(), OrderEventStatus::REJECTED, 1, "cancel rejected: " + kWhy);
      EXPECT_TRUE(r.tracker.isActive(1));

      // It can be cancelled again.
      r.answerCancel(answer(Plan::cancelled("EX-1", "1")));
      r.ex->cancelOrder(1);
      EXPECT_EQ(r.cancels().size(), 2u);
      EXPECT_EQ(r.drain().size(), 1u);
      EXPECT_EQ(r.tracker.getStatus(1), OrderEventStatus::CANCELED);
    }
  }
}

TEST(BitgetStopCancel, ARefusalWithoutAReasonSaysSo)
{
  for (const auto& refusal : {Plan::entry("EX-1", "1"), Plan::refusal("EX-1", "1", "")})
  {
    SCOPED_TRACE(refusal);
    Rig<Plan> r;
    cancelWith(r, Plan::cancelAnswer("", refusal));

    expectOnly(r.drain(), OrderEventStatus::REJECTED, 1,
               "cancel rejected: the venue did not cancel the order");
    EXPECT_TRUE(r.tracker.isActive(1));
  }
}

TEST(BitgetStopCancel, ARefusedRequestGivesTheReasonOfTheVenue)
{
  Rig<Plan> r;
  cancelWith(r, R"({"code":"43001","msg":"The order does not exist","data":null})");

  const auto events = r.drain();
  ASSERT_EQ(events.size(), 1u);
  EXPECT_EQ(events[0].status, OrderEventStatus::REJECTED);
  EXPECT_EQ(events[0].rejectReason.find("the answer does not name"), std::string::npos)
      << events[0].rejectReason;
  EXPECT_NE(events[0].rejectReason.find("The order does not exist"), std::string::npos)
      << events[0].rejectReason;
  EXPECT_TRUE(r.tracker.isActive(1));
}

TEST(BitgetStopCancel, AStopTheVenueCancelledIsOverWhicheverIdItIsNamedBy)
{
  for (const auto& done : {Plan::entry("EX-1", "1"), Plan::entry("EX-1", ""), Plan::entry("", "1"),
                           Plan::entry("EX-7", "7") + "," + Plan::entry("EX-1", "1")})
  {
    for (const auto& refused : {std::string(), Plan::refusal("EX-8", "8", kWhy)})
    {
      SCOPED_TRACE(done + " / " + refused);
      Rig<Plan> r;
      cancelWith(r, Plan::cancelAnswer(done, refused));

      EXPECT_TRUE(r.drain().empty());
      EXPECT_EQ(r.tracker.getStatus(1), OrderEventStatus::CANCELED);
    }
  }
}

// The venue's id is not known while the submit has no answer.
TEST(BitgetStopCancel, AnEmptyIdNamesNoOrder)
{
  Rig<Plan> r;
  r.answerSubmit(1, held());
  cancelWith(r, Plan::cancelAnswer(Plan::entry("", ""), ""));

  expectOnly(r.drain(), OrderEventStatus::REJECTED, 1,
             "cancel rejected: the answer does not name the order");
  EXPECT_TRUE(r.tracker.isActive(1));
}

TEST(BitgetStopCancel, AnAnswerThatDoesNotNameTheStopIsNotACancel)
{
  const std::string answers[] = {
      Plan::cancelAnswer("", ""),
      Plan::cancelAnswer(Plan::entry("EX-7", "7"), ""),
      Plan::cancelAnswer("", Plan::refusal("EX-7", "7", kWhy)),
      R"({"code":"00000","msg":"success","data":null})",
      R"({"code":"00000","msg":"success","data":{"orderId":"EX-1"}})",
      R"({"code":"00000","msg":"success"})",
      R"({"code":"00000","data":{"successList":null,"failureList":null}})",
  };
  for (const auto& text : answers)
  {
    SCOPED_TRACE(text);
    Rig<Plan> r;
    cancelWith(r, text);

    expectOnly(r.drain(), OrderEventStatus::REJECTED, 1,
               "cancel rejected: the answer does not name the order");
    EXPECT_TRUE(r.tracker.isActive(1));
  }
}

}  // namespace
