/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "fake_venue.h"

#include <gtest/gtest.h>

#include <string>

using namespace lrvx;
using namespace lrvx::test;

namespace
{

// Order 1 for 3 fills 2, and a modify puts a new order for 3 in its place. The
// venue counts the fills of that one from zero.
struct ModifiedAfterAFill
{
  Rig<BitgetRoute> rig;
  PrivateStream<BitgetStream> stream{rig.registry, rig.bus, &rig.tracker};
  std::string client;

  explicit ModifiedAfterAFill(OrderId next)
  {
    rig.ex->submitOrder(forThree(1));
    stream.send(BitgetStream::fillFrame("EX-1", "1", 2, 2, 3));
    rig.answerPath(BitgetRoute::kReplacePath, answer(BitgetRoute::accepted("EX-2")));
    rig.ex->replaceOrder(1, forThree(next));
    client = rig.posts(BitgetRoute::kReplacePath).at(0).field("newClientOid").value_or("");
    stream.send(BitgetStream::endFrame("EX-1", "1", OrderEventStatus::CANCELED));
    stream.send(BitgetStream::openFrame("EX-2", client));
  }

  Order forThree(OrderId id) const
  {
    Order order = rig.order(id);
    order.quantity = Quantity::fromDouble(3);
    return order;
  }

  // What a position built from the events would hold.
  double published()
  {
    double sum = 0;
    for (const OrderEvent& ev : rig.drain())
    {
      if (ev.status == OrderEventStatus::PARTIALLY_FILLED || ev.status == OrderEventStatus::FILLED)
      {
        sum += ev.fillQty.toDouble();
      }
    }
    return sum;
  }
};

// The id of the order a strategy modifies stays, replaceOrder may give a new one.
class BitgetModifyFills : public ::testing::TestWithParam<OrderId>
{
};

INSTANTIATE_TEST_SUITE_P(Ids, BitgetModifyFills, ::testing::Values(1, 2),
                         [](const auto& info)
                         {
                           return info.param == 1 ? "TheSameId" : "ANewId";
                         });

}  // namespace

TEST_P(BitgetModifyFills, EveryFillAfterAModifyIsPublished)
{
  ModifiedAfterAFill v(GetParam());
  v.stream.send(BitgetStream::fillFrame("EX-2", v.client, 1, 1, 3));
  v.stream.send(BitgetStream::fillFrame("EX-2", v.client, 2, 3, 3));
  EXPECT_EQ(v.published(), 5);
}

TEST_P(BitgetModifyFills, AFillSmallerThanTheOneBeforeTheModifyIsPublished)
{
  ModifiedAfterAFill v(GetParam());
  v.stream.send(BitgetStream::fillFrame("EX-2", v.client, 1, 1, 3));
  v.stream.send(BitgetStream::endFrame("EX-2", v.client, OrderEventStatus::CANCELED));
  EXPECT_EQ(v.published(), 3);
}

TEST_P(BitgetModifyFills, AFillAsLargeAsTheOneBeforeTheModifyIsPublished)
{
  ModifiedAfterAFill v(GetParam());
  v.stream.send(BitgetStream::fillFrame("EX-2", v.client, 2, 2, 3));
  EXPECT_EQ(v.published(), 4);
}

// A repeat of the same report is still one fill.
TEST_P(BitgetModifyFills, ARepeatedReportAfterAModifyAddsNothing)
{
  ModifiedAfterAFill v(GetParam());
  v.stream.send(BitgetStream::fillFrame("EX-2", v.client, 3, 3, 3));
  v.stream.send(BitgetStream::fillFrame("EX-2", v.client, 3, 3, 3));
  EXPECT_EQ(v.published(), 5);
}
