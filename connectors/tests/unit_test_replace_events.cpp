/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// What a strategy hears of a change of a live order on Bybit and Bitget. Bybit
// amends the order itself; Bitget cancels it and places another one. Either
// way it is one order here: one REPLACED, no CANCELED of an order that works on,
// and every fill once.

#include "fake_venue.h"

#include "lrvx-connectors/execution/venue_order_events.h"
#include "lrvx-connectors/util/safe_parse.h"

#include <lrvx/backtest/modified_order.h>
#include <lrvx/execution/order_price_rule.h>
#include <lrvx/strategy/own_orders.h>

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

using namespace lrvx;
using namespace lrvx::test;

namespace
{

using Status = OrderEventStatus;
using Frames = std::vector<std::string>;

// Strategy::emitModify keeps the id of the order, replaceOrder() may give another.
constexpr OrderId kNewIds[] = {1, 2};

std::string number(double v) { return Quantity::fromDouble(v).toExactString(); }

// The orders channel of Bitget. `traded` is the last fill, `total` all of them.
std::string bitgetFrame(const std::string& exchangeId, const std::string& client,
                        const std::string& status, std::optional<double> traded, double total,
                        const std::string& average = "60000")
{
  std::string fill;
  if (traded)
  {
    fill = R"(,"fillPrice":"60000","tradeId":"7","baseVolume":")" + number(*traded) + R"(")";
  }
  std::string frame =
      BitgetStream::orderFrame(exchangeId, client, status, fill, number(total), "1");
  const std::string field = R"("priceAvg":"60000")";
  return frame.replace(frame.find(field), field.size(), R"("priceAvg":")" + average + R"(")");
}

// "REPLACED 1>2", "PARTIALLY_FILLED 1 +0.3", "CANCELED 1".
std::string describe(const OrderEvent& ev)
{
  const std::string id = std::to_string(ev.order.id);
  switch (ev.status)
  {
    case Status::SUBMITTED:
    case Status::ACCEPTED:
      return "";
    case Status::PARTIALLY_FILLED:
      return "PARTIALLY_FILLED " + id + " +" + number(ev.fillQty.toDouble());
    case Status::FILLED:
      return "FILLED " + id + " +" + number(ev.fillQty.toDouble());
    case Status::CANCELED:
      return "CANCELED " + id;
    case Status::REJECTED:
      return "REJECTED " + id;
    case Status::REPLACED:
      return "REPLACED " + id + ">" + std::to_string(ev.newOrder.id);
    case Status::REPLACE_REJECTED:
      return "REPLACE_REJECTED " + id;
    default:
      return "status " + std::to_string(static_cast<int>(ev.status));
  }
}

// Order 1 for 1, 0.3 of it filled, and a request to make it `newId` for 2. The
// answers wait for the test.
template <typename Stream>
struct Changing : Rig<typename Stream::Route>
{
  using Route = typename Stream::Route;
  static constexpr bool kIsAmend = Route::kKeepsClientIdOnReplace;

  PrivateStream<Stream> stream{this->registry, this->bus, &this->tracker};
  OrderId newId;
  std::size_t seen{0};

  explicit Changing(OrderId newId) : newId(newId)
  {
    this->answerPath(Route::kReplacePath, held());
    this->ex->submitOrder(sized(1, 1));
    fillOld(0.3, 0.3);
    EXPECT_EQ(news(), Frames{"PARTIALLY_FILLED 1 +0.3"});
    replace(newId, 2);
  }

  Order sized(OrderId id, double quantity) const
  {
    Order o = this->order(id);
    o.quantity = Quantity::fromDouble(quantity);
    return o;
  }

  void replace(OrderId id, double quantity) { this->ex->replaceOrder(1, sized(id, quantity)); }

  std::string newClientId() const
  {
    return this->posts(Route::kReplacePath).back().field("newClientOid").value_or("1");
  }

  std::string sentSize() const
  {
    return this->posts(Route::kReplacePath).back().field("qty").value_or("");
  }

  Quantity left() const
  {
    const auto state = this->tracker.get(newId);
    return state ? state->localOrder.quantity - state->filled : Quantity{};
  }

  void send(const Frames& frames)
  {
    for (const std::string& frame : frames)
    {
      stream.send(frame);
    }
  }

  void fillOld(double traded, double total)
  {
    if constexpr (kIsAmend)
    {
      stream.send(BybitStream::orderFrame("EX-1", "1", "PartiallyFilled", number(total)));
    }
    else
    {
      stream.send(bitgetFrame("EX-1", "1", "partially_filled", traded, total));
    }
  }

  void accept(const std::string& exchangeId = kIsAmend ? "EX-1" : "EX-2")
  {
    ASSERT_TRUE(this->venue.answerHeld(answer(Route::accepted(exchangeId))));
  }

  void refuse() { ASSERT_TRUE(this->venue.answerHeld(answer(Route::refused()))); }

  // What was published since the last call, without the events of open orders.
  Frames news()
  {
    Frames out;
    const auto events = this->drain();
    for (; seen < events.size(); ++seen)
    {
      if (std::string text = describe(events[seen]); !text.empty())
      {
        out.push_back(std::move(text));
      }
    }
    return out;
  }

  OrderEvent last(Status status)
  {
    OrderEvent out;
    for (const OrderEvent& ev : this->drain())
    {
      if (ev.status == status)
      {
        out = ev;
      }
    }
    EXPECT_EQ(out.status, status);
    return out;
  }

  // What a strategy that gets the events takes the order to have filled.
  Quantity filledAsHeard(OrderId id)
  {
    OwnOrders orders;
    for (const OrderEvent& ev : this->drain())
    {
      orders.note(ev);
    }
    const auto state = orders.get(id);
    EXPECT_TRUE(state.has_value());
    return state ? state->filled : Quantity{};
  }
};

using OnBitget = Changing<BitgetStream>;
using OnBybit = Changing<BybitStream>;

std::string idText(OrderId id) { return std::to_string(id); }

// 12 in "7-12".
uint64_t serialOf(std::string_view clientOid)
{
  return util::parseUint64(clientOid.substr(clientOid.find('-') + 1)).value_or(0);
}

}  // namespace

template <typename Stream>
class ReplaceEvents : public ::testing::Test
{
};

using Streams = ::testing::Types<BybitStream, BitgetStream>;
TYPED_TEST_SUITE(ReplaceEvents, Streams);

// ----- The answer comes first -----

TYPED_TEST(ReplaceEvents, AnAcceptedChangeIsPublishedOnce)
{
  for (const OrderId newId : kNewIds)
  {
    SCOPED_TRACE("id " + idText(newId));
    Changing<TypeParam> r(newId);
    EXPECT_TRUE(r.news().empty()) << "the venue has not answered";

    r.accept();

    EXPECT_EQ(r.news(), Frames{"REPLACED 1>" + idText(newId)});
    const OrderEvent ev = r.last(Status::REPLACED);
    EXPECT_EQ(ev.order.quantity, Quantity::fromDouble(1));
    EXPECT_EQ(ev.order.filledQuantity, Quantity::fromDouble(0.3));
    // 2 more can fill. The amended order keeps the 0.3 it has, another one starts anew.
    EXPECT_EQ(ev.newOrder.quantity, Quantity::fromDouble(r.kIsAmend ? 2.3 : 2));
    EXPECT_EQ(ev.newOrder.filledQuantity, Quantity::fromDouble(r.kIsAmend ? 0.3 : 0));
  }
}

TYPED_TEST(ReplaceEvents, ARefusedChangeLeavesTheOrderAlone)
{
  for (const OrderId newId : kNewIds)
  {
    SCOPED_TRACE("id " + idText(newId));
    Changing<TypeParam> r(newId);

    r.refuse();
    r.fillOld(0.1, 0.4);

    EXPECT_EQ(r.news(), (Frames{"REPLACE_REJECTED 1", "PARTIALLY_FILLED 1 +0.1"}));
    const OrderEvent ev = r.last(Status::REPLACE_REJECTED);
    EXPECT_NE(ev.rejectReason.find(TypeParam::Route::kRefusalText), std::string::npos);
    EXPECT_EQ(ev.newOrder.quantity - ev.newOrder.filledQuantity, Quantity::fromDouble(2));
    EXPECT_TRUE(r.tracker.isActive(1));
    EXPECT_EQ(r.tracker.activeOrderCount(), 1u);
  }
}

// Strategy::emitModify knows an id, a price and a size.
TYPED_TEST(ReplaceEvents, WhatAChangeDoesNotGiveIsThatOfTheOrder)
{
  Rig<typename TypeParam::Route> r;
  Order order = r.order(1);
  order.side = Side::SELL;
  order.timeInForce = TimeInForce::GTC;
  order.flags.reduceOnly = true;
  r.ex->submitOrder(order);
  Order change;
  change.id = 1;
  change.price = Price::fromDouble(60000.2);
  change.quantity = Quantity::fromDouble(0.02);

  r.ex->replaceOrder(1, change);

  const auto events = r.drain();
  ASSERT_EQ(events.size(), 1u);
  ASSERT_EQ(events[0].status, Status::REPLACED);
  for (const Order& now : {events[0].newOrder, r.tracker.get(1)->localOrder})
  {
    EXPECT_EQ(now.symbol, order.symbol);
    EXPECT_EQ(now.side, Side::SELL);
    EXPECT_EQ(now.type, order.type);
    EXPECT_EQ(now.timeInForce, order.timeInForce);
    EXPECT_TRUE(now.flags.reduceOnly);
    EXPECT_EQ(now.price, change.price);
    EXPECT_EQ(now.quantity, change.quantity);
  }
}

TYPED_TEST(ReplaceEvents, AReplacedOrderIsNotCancelled)
{
  Changing<TypeParam> r(2);
  r.accept();
  r.news();

  r.ex->cancelOrder(1);

  EXPECT_EQ(r.news(), Frames{"REJECTED 1"});
  EXPECT_EQ(r.last(Status::REJECTED).rejectReason, "cancel rejected: unknown_order");
  EXPECT_TRUE(r.cancels().empty());
  EXPECT_TRUE(r.tracker.isActive(2));
}

TYPED_TEST(ReplaceEvents, AChangeToATriggerOffTheTickIsNotSent)
{
  Rig<typename TypeParam::Route> r;
  Order stop = r.order(1);
  stop.type = OrderType::STOP_MARKET;
  stop.triggerPrice = Price::fromDouble(58000);
  r.ex->submitOrder(stop);

  applyModify(stop, Price::fromDouble(58100.55), stop.quantity);
  r.ex->replaceOrder(1, stop);

  const auto events = r.drain();
  ASSERT_EQ(events.size(), 1u);
  EXPECT_EQ(events[0].status, Status::REPLACE_REJECTED);
  EXPECT_EQ(events[0].rejectReason, kRejectTriggerOffTick);
  EXPECT_TRUE(r.posts(TypeParam::Route::kReplacePath).empty());
}

TYPED_TEST(ReplaceEvents, ASizeThatLeavesNothingToFillIsNotSent)
{
  Changing<TypeParam> r(1);
  r.accept();
  r.news();
  for (const double size : {0.0, -0.1})
  {
    SCOPED_TRACE(size);
    r.replace(1, size);
    EXPECT_EQ(r.news(), Frames{"REPLACE_REJECTED 1"});
    EXPECT_EQ(r.last(Status::REPLACE_REJECTED).rejectReason, "order size is not positive");
    EXPECT_EQ(r.posts(TypeParam::Route::kReplacePath).size(), 1u);
    EXPECT_EQ(r.left(), Quantity::fromDouble(2));
  }
}

// Strategies count ids on, but one that the venue refused is free.
TYPED_TEST(ReplaceEvents, TheIdOfARefusedOrderCanBeGiven)
{
  Rig<typename TypeParam::Route> r;
  r.submit(1);
  r.answerSubmit(2, answer(TypeParam::Route::refused()));
  r.submit(2);

  r.ex->replaceOrder(1, r.order(2));

  const auto events = r.drain();
  ASSERT_EQ(events.size(), 2u);
  EXPECT_EQ(describe(events[0]), "REJECTED 2");
  EXPECT_EQ(describe(events[1]), "REPLACED 1>2");
  EXPECT_TRUE(r.tracker.isActive(2));
  r.ex->cancelOrder(2);
  ASSERT_EQ(r.cancels().size(), 1u);
  EXPECT_EQ(r.cancels()[0].field("orderId"), r.exchangeId(2));
}

// ----- Bybit: the order itself changes -----

// The frames keep the first orderLinkId for good.
TEST(ReplaceEventsBybit, TheOrderIsReportedUnderTheIdItHasNow)
{
  OnBybit r(2);
  r.accept();
  r.send({BybitStream::orderFrame("EX-1", "1", "PartiallyFilled", "0.5"),
          BybitStream::orderFrame("EX-1", "1", "Filled", "2.3")});

  EXPECT_EQ(r.news(), (Frames{"REPLACED 1>2", "PARTIALLY_FILLED 2 +0.2", "FILLED 2 +1.8"}));
}

// The venue's size of an order counts what has filled, a strategy's is what is
// left to fill.
TEST(ReplaceEventsBybit, TheNewSizeIsWhatIsLeftToFill)
{
  OnBybit r(1);
  EXPECT_EQ(r.sentSize(), "2.300000");
  r.accept();
  EXPECT_EQ(r.left(), Quantity::fromDouble(2));

  r.fillOld(0.5, 0.8);
  r.replace(1, 1);

  EXPECT_EQ(r.sentSize(), "1.800000");
  r.accept();
  EXPECT_EQ(r.left(), Quantity::fromDouble(1));
}

// A fill that the request did not count yet is a part of the new size.
TEST(ReplaceEventsBybit, AFillDuringTheChangeCountsTowardTheNewSize)
{
  OnBybit r(1);
  r.fillOld(0.2, 0.5);
  r.accept();

  EXPECT_EQ(r.news(), (Frames{"PARTIALLY_FILLED 1 +0.2", "REPLACED 1>1"}));
  const OrderEvent ev = r.last(Status::REPLACED);
  EXPECT_EQ(ev.newOrder.quantity, Quantity::fromDouble(2.3));
  EXPECT_EQ(ev.newOrder.filledQuantity, Quantity::fromDouble(0.5));
  EXPECT_EQ(r.left(), Quantity::fromDouble(1.8));

  r.send({BybitStream::orderFrame("EX-1", "1", "Filled", "2.3")});
  EXPECT_EQ(r.news(), Frames{"FILLED 1 +1.8"});
  EXPECT_EQ(r.tracker.activeOrderCount(), 0u);
  EXPECT_EQ(r.filledAsHeard(1), Quantity::fromDouble(2.3));
}

// No stream reports to the tracker: what has filled is not known here, and the
// order can come out smaller than asked for, never larger.
TEST(ReplaceEventsBybit, WithoutTheStreamTheSizeIsSentAsGiven)
{
  Rig<OnBybit::Route> r;
  PrivateStream<BybitStream> stream{r.registry, r.bus, nullptr};
  r.ex->submitOrder(r.order(1));
  stream.send(BybitStream::orderFrame("EX-1", "1", "PartiallyFilled", "0.3"));
  Order changed = r.order(1);
  changed.quantity = Quantity::fromDouble(2);

  r.ex->replaceOrder(1, changed);

  EXPECT_EQ(r.posts(OnBybit::Route::kReplacePath).back().field("qty"),
            std::optional<std::string>("2.000000"));
  r.drain();
  EXPECT_EQ(r.eventsOf(1).back().status, Status::REPLACED);
  EXPECT_EQ(r.eventsOf(1).back().newOrder.quantity, Quantity::fromDouble(2));
}

// The lot can be one the caller declared, coarser than the venue's step.
TEST(ReplaceEventsBybit, TheLotIsCheckedOnTheSizeAskedFor)
{
  OnBybit r(1);
  r.accept();
  r.registry.applyVenueLot(r.sym, Quantity::fromDouble(0.5));
  r.news();

  r.replace(1, 1.5);
  EXPECT_EQ(r.sentSize(), "1.800000");
  r.accept();
  EXPECT_EQ(r.news(), Frames{"REPLACED 1>1"});

  r.replace(1, 1.2);
  EXPECT_EQ(r.news(), Frames{"REPLACE_REJECTED 1"});
  EXPECT_EQ(r.last(Status::REPLACE_REJECTED).rejectReason, kRejectQuantityOffLot);
}

TEST(ReplaceEventsBybit, AnOrderThatIsOverBeforeTheAnswerIsNotReplaced)
{
  for (const OrderId newId : kNewIds)
  {
    SCOPED_TRACE("id " + idText(newId));
    OnBybit r(newId);
    r.send({BybitStream::endFrame("EX-1", "1", Status::CANCELED)});
    EXPECT_EQ(r.news(), Frames{"CANCELED 1"});

    r.accept();

    EXPECT_EQ(r.news(), Frames{"REPLACE_REJECTED 1"});
    EXPECT_EQ(r.last(Status::REPLACE_REJECTED).newOrder.id, newId);
    EXPECT_EQ(r.tracker.activeOrderCount(), 0u);
    EXPECT_EQ(r.tracker.totalOrderCount(), 1u);
  }
}

// A modify of a strategy gives an order the price it works at: a stop that fills
// at market has its trigger, a stop-limit its limit.
TEST(ReplaceEventsBybit, AChangedStopWaitsForItsNewPrice)
{
  using Sent = std::optional<std::string>;
  for (const OrderType type : {OrderType::STOP_MARKET, OrderType::TAKE_PROFIT_MARKET,
                               OrderType::STOP_LIMIT, OrderType::TAKE_PROFIT_LIMIT})
  {
    SCOPED_TRACE("type " + std::to_string(static_cast<int>(type)));
    const bool atMarket = worksAtTrigger(type);
    Rig<OnBybit::Route> r;
    Order stop = r.order(1);
    stop.type = type;
    stop.triggerPrice = Price::fromDouble(58000);
    stop.price = atMarket ? Price{} : Price::fromDouble(57990);
    r.ex->submitOrder(stop);

    const auto change = [&](double price, double quantity)
    {
      applyModify(stop, Price::fromDouble(price), Quantity::fromDouble(quantity));
      r.ex->replaceOrder(1, stop);
      r.drain();
      return r.posts(OnBybit::Route::kReplacePath).back();
    };

    // At its first change a stop that fills at market is told the trigger it has.
    const auto same = change(atMarket ? 58000 : 57990, 2);
    EXPECT_EQ(same.field("triggerPrice"), atMarket ? Sent("58000.000000") : Sent());

    const auto moved = change(58100.5, 2);
    EXPECT_EQ(moved.field("qty"), Sent("2.000000"));
    EXPECT_EQ(moved.field("triggerPrice"), atMarket ? Sent("58100.500000") : Sent());
    EXPECT_EQ(moved.field("price"), atMarket ? Sent() : Sent("58100.500000"));
    EXPECT_EQ(workingPrice(r.eventsOf(1).back().newOrder), Price::fromDouble(58100.5));
    EXPECT_EQ(workingPrice(r.tracker.get(1)->localOrder), Price::fromDouble(58100.5));

    const auto resized = change(58100.5, 3);
    EXPECT_EQ(resized.field("qty"), Sent("3.000000"));
    EXPECT_EQ(resized.field("triggerPrice"), moved.field("triggerPrice"));
    EXPECT_EQ(resized.field("price"), moved.field("price"));
    EXPECT_EQ(r.posts(OnBybit::Route::kReplacePath).size(), 3u);

    change(58100.55, 3);
    EXPECT_EQ(r.posts(OnBybit::Route::kReplacePath).size(), 3u);
    EXPECT_EQ(r.eventsOf(1).back().status, Status::REPLACE_REJECTED);
    EXPECT_EQ(r.eventsOf(1).back().rejectReason,
              atMarket ? kRejectTriggerOffTick : kRejectPriceOffTick);
  }
}

// An executor of its own can be given a stop-limit with both prices changed.
TEST(ReplaceEventsBybit, BothPricesOfAStopLimitCanChange)
{
  Rig<OnBybit::Route> r;
  Order stop = r.order(1);
  stop.type = OrderType::STOP_LIMIT;
  stop.triggerPrice = Price::fromDouble(58000);
  r.ex->submitOrder(stop);

  stop.triggerPrice = Price::fromDouble(58200);
  stop.price = Price::fromDouble(58190);
  r.ex->replaceOrder(1, stop);

  const auto sent = r.posts(OnBybit::Route::kReplacePath).back();
  EXPECT_EQ(sent.field("triggerPrice"), std::optional<std::string>("58200.000000"));
  EXPECT_EQ(sent.field("price"), std::optional<std::string>("58190.000000"));
}

// The trigger the order has at the venue is the one that was asked for last,
// also when it is not known here what has become of the change before.
TEST(ReplaceEventsBybit, ATriggerThatIsPutBackIsSent)
{
  for (const OrderType type : {OrderType::STOP_MARKET, OrderType::STOP_LIMIT})
  {
    for (const OrderId newId : kNewIds)
    {
      for (const bool isLost : {false, true})
      {
        SCOPED_TRACE("type " + std::to_string(static_cast<int>(type)) + " id " + idText(newId) +
                     (isLost ? " lost" : " on its way"));
        Rig<OnBybit::Route> r;
        r.answerPath(OnBybit::Route::kReplacePath, held());
        Order stop = r.order(1);
        stop.type = type;
        stop.triggerPrice = Price::fromDouble(58000);
        r.ex->submitOrder(stop);
        const auto change = [&](OrderId from, OrderId to, double trigger)
        {
          stop.id = to;
          stop.triggerPrice = Price::fromDouble(trigger);
          r.ex->replaceOrder(from, stop);
          return r.posts(OnBybit::Route::kReplacePath).back().field("triggerPrice");
        };
        const auto accept = [&]
        {
          r.venue.answerHeld(answer(OnBybit::Route::accepted("EX-1")));
        };

        EXPECT_EQ(change(1, 1, 58100), "58100.000000");
        if (isLost)
        {
          r.venue.answerHeld(error("Operation timed out"));
        }
        EXPECT_EQ(change(1, newId, 58000), "58000.000000");
        if (!isLost)
        {
          accept();
        }
        accept();
        EXPECT_EQ(r.tracker.get(newId)->localOrder.triggerPrice, Price::fromDouble(58000));
        EXPECT_EQ(change(newId, newId, 58000), "58000.000000");
      }
    }
  }
}

// After the trigger the order works on as a limit order, and the venue takes no
// trigger for it.
TEST(ReplaceEventsBybit, AStopLimitThatHasTriggeredCanStillGetAnotherPrice)
{
  const auto frame = [](const char* status, const char* filled = "0")
  {
    return BybitStream::orderFrame("EX-1", "1", status, filled);
  };
  const Frames reports[] = {
      {frame("Triggered"), frame("New")},
      {frame("Triggered")},
      {frame("Untriggered"), frame("New")},
      {frame("PartiallyFilled", "0.3")},
  };
  for (const OrderType type : {OrderType::STOP_LIMIT, OrderType::TAKE_PROFIT_LIMIT})
  {
    for (const OrderId newId : kNewIds)
    {
      for (const Frames& report : reports)
      {
        for (const bool isLost : {false, true})
        {
          SCOPED_TRACE("type " + std::to_string(static_cast<int>(type)) + " id " + idText(newId) +
                       " " + report.back() + (isLost ? " lost" : ""));
          Rig<OnBybit::Route> r;
          PrivateStream<BybitStream> stream{r.registry, r.bus, &r.tracker};
          r.answerPath(OnBybit::Route::kReplacePath, held());
          Order stop = r.order(1);
          stop.type = type;
          stop.quantity = Quantity::fromDouble(1);
          stop.triggerPrice = Price::fromDouble(58000);
          r.ex->submitOrder(stop);
          OrderId id = 1;
          const auto change = [&](OrderId to, double trigger, double price)
          {
            stop.id = to;
            stop.triggerPrice = Price::fromDouble(trigger);
            stop.price = Price::fromDouble(price);
            r.ex->replaceOrder(id, stop);
            const auto sent = r.posts(OnBybit::Route::kReplacePath).back();
            EXPECT_EQ(sent.field("price"), std::to_string(price));
            return sent.field("triggerPrice");
          };
          const auto accept = [&]
          {
            r.venue.answerHeld(answer(OnBybit::Route::accepted("EX-1")));
          };
          EXPECT_EQ(change(1, 58100, 57990), "58100.000000");
          if (isLost)
          {
            r.venue.answerHeld(error("Operation timed out"));
          }
          else
          {
            accept();
          }

          for (const std::string& text : report)
          {
            stream.send(text);
          }

          EXPECT_EQ(change(newId, 58100, 57900), std::nullopt);
          accept();
          id = newId;
          ASSERT_TRUE(r.tracker.isActive(id));
          EXPECT_EQ(r.tracker.get(id)->localOrder.triggerPrice,
                    Price::fromDouble(isLost ? 58000 : 58100));
          EXPECT_EQ(change(id, r.tracker.get(id)->localOrder.triggerPrice.toDouble(), 57800),
                    std::nullopt);
          accept();
          // This one is for the venue to refuse, each time.
          for (int i = 0; i < 2; ++i)
          {
            EXPECT_EQ(change(id, 58200, 57800), "58200.000000");
            r.venue.answerHeld(answer(OnBybit::Route::refused()));
          }
          EXPECT_EQ(change(id, 0, 57700), std::nullopt);
        }
      }
    }
  }
}

// It is still waiting: its trigger can have got lost on the way.
TEST(ReplaceEventsBybit, AStopLimitThatWaitsIsToldItsTrigger)
{
  for (const Frames& report :
       {Frames{"Untriggered"}, Frames{"New"}, Frames{"Untriggered", "Untriggered"}})
  {
    SCOPED_TRACE(report.back() + std::to_string(report.size()));
    Rig<OnBybit::Route> r;
    PrivateStream<BybitStream> stream{r.registry, r.bus, &r.tracker};
    r.answerPath(OnBybit::Route::kReplacePath, held());
    Order stop = r.order(1);
    stop.type = OrderType::STOP_LIMIT;
    stop.triggerPrice = Price::fromDouble(58100);
    r.ex->submitOrder(stop);
    stop.triggerPrice = Price::fromDouble(58000);
    r.ex->replaceOrder(1, stop);
    r.venue.answerHeld(error("Operation timed out"));
    for (const std::string& status : report)
    {
      stream.send(BybitStream::orderFrame("EX-1", "1", status, "0"));
    }

    r.ex->replaceOrder(1, stop);

    EXPECT_EQ(r.posts(OnBybit::Route::kReplacePath).back().field("triggerPrice"), "58000.000000");
  }
}

// A change that does not name a trigger leaves it, whichever answer comes first.
TEST(ReplaceEventsBybit, AChangeWithoutATriggerKeepsTheOneTheOrderHas)
{
  for (const OrderType type : {OrderType::STOP_MARKET, OrderType::STOP_LIMIT})
  {
    for (const bool isLastAnsweredFirst : {false, true})
    {
      SCOPED_TRACE("type " + std::to_string(static_cast<int>(type)) +
                   (isLastAnsweredFirst ? " last first" : " in order"));
      Rig<OnBybit::Route> r;
      Order stop = r.order(1);
      stop.type = type;
      stop.triggerPrice = Price::fromDouble(58000);
      r.ex->submitOrder(stop);

      std::vector<Order> changes(2, stop);
      changes[0].triggerPrice = Price::fromDouble(58100);
      changes[1].triggerPrice = Price{};
      if (isLastAnsweredFirst)
      {
        std::swap(changes[0], changes[1]);
      }
      r.answerPath(OnBybit::Route::kReplacePath, held());
      r.ex->replaceOrder(1, changes[0]);
      r.ex->replaceOrder(1, changes[1]);
      const auto sent = r.posts(OnBybit::Route::kReplacePath);
      ASSERT_EQ(sent.size(), 2u);
      EXPECT_EQ(sent[isLastAnsweredFirst].field("triggerPrice"), "58100.000000");
      EXPECT_EQ(sent[!isLastAnsweredFirst].field("triggerPrice"), std::nullopt);

      for (int i = 0; i < 2; ++i)
      {
        EXPECT_TRUE(r.venue.answerHeld(answer(OnBybit::Route::accepted("EX-1")),
                                       isLastAnsweredFirst ? r.venue.heldCount() - 1 : 0));
      }
      EXPECT_EQ(r.tracker.get(1)->localOrder.triggerPrice, Price::fromDouble(58100));
    }
  }
}

// The venue has changed the order, and its new id went to another one meanwhile.
TEST(ReplaceEventsBybit, AnOrderWhoseNewIdIsTakenChangesUnderItsOwn)
{
  Rig<OnBybit::Route> r;
  r.answerPath(OnBybit::Route::kReplacePath, held());
  r.submit(1);
  Order bigger = r.order(2);
  bigger.quantity = Quantity::fromDouble(2);
  r.ex->replaceOrder(1, bigger);
  r.submit(2);
  r.drain();
  testing::internal::CaptureStdout();
  r.venue.answerHeld(answer(OnBybit::Route::accepted("EX-1")));
  constexpr const char* kWarning = "Duplicate orderId=2 on replace of orderId=1";
  EXPECT_NE(testing::internal::GetCapturedStdout().find(kWarning), std::string::npos);

  const auto events = r.drain();
  ASSERT_EQ(events.size(), 1u);
  EXPECT_EQ(describe(events[0]), "REPLACED 1>1");
  EXPECT_EQ(events[0].newOrder.quantity, Quantity::fromDouble(2));
  EXPECT_EQ(r.tracker.get(1)->localOrder.quantity, Quantity::fromDouble(2));
  EXPECT_EQ(r.tracker.get(1)->exchangeOrderId, "EX-1");
  EXPECT_EQ(r.tracker.get(2)->localOrder.quantity, r.order(2).quantity);
  EXPECT_EQ(r.tracker.activeOrderCount(), 2u);

  // Its own id is nobody else's.
  testing::internal::CaptureStdout();
  r.ex->replaceOrder(1, r.order(1));
  r.venue.answerHeld(answer(OnBybit::Route::accepted("EX-1")));
  EXPECT_EQ(testing::internal::GetCapturedStdout().find("Duplicate"), std::string::npos);
  EXPECT_EQ(describe(r.drain().back()), "REPLACED 1>1");
}

// ----- Bitget: another order in the place of the first -----

// The venue reports both orders, and its answer can come before, between and
// after the reports.
TEST(ReplaceEventsBitget, AChangeIsOneOrderWhateverComesFirst)
{
  constexpr std::size_t kAnswer = std::numeric_limits<std::size_t>::max();
  const std::vector<std::vector<std::size_t>> sequences = {
      {kAnswer, 0, 1, 2}, {0, kAnswer, 1, 2}, {0, 1, kAnswer, 2}, {0, 1, 2, kAnswer},
      {kAnswer, 1, 0, 2}, {1, kAnswer, 0, 2}, {1, 0, kAnswer, 2}, {1, 0, 2, kAnswer},
      {kAnswer, 1, 2, 0}, {1, kAnswer, 2, 0}, {1, 2, kAnswer, 0}, {1, 2, 0, kAnswer}};
  for (const OrderId newId : kNewIds)
  {
    for (const auto& sequence : sequences)
    {
      OnBitget r(newId);
      const std::string client = r.newClientId();
      const std::string frames[] = {
          bitgetFrame("EX-1", "1", "canceled", std::nullopt, 0.3),
          bitgetFrame("EX-2", client, "live", std::nullopt, 0),
          bitgetFrame("EX-2", client, "partially_filled", 0.2, 0.2),
      };
      std::string order = "id " + idText(newId);
      for (const std::size_t step : sequence)
      {
        order += step == kAnswer ? " answer" : " " + std::to_string(step);
        step == kAnswer ? r.accept() : r.send({frames[step]});
      }
      SCOPED_TRACE(order);

      const std::string id = idText(newId);
      EXPECT_EQ(r.news(), (Frames{"REPLACED 1>" + id, "PARTIALLY_FILLED " + id + " +0.2"}));
      EXPECT_EQ(r.tracker.activeOrderCount(), 1u);
      ASSERT_TRUE(r.tracker.isActive(newId));
      EXPECT_EQ(r.exchangeId(newId), "EX-2");
      EXPECT_EQ(r.tracker.get(newId)->filled, Quantity::fromDouble(0.2));
      EXPECT_EQ(r.tracker.get(newId)->localOrder.quantity, Quantity::fromDouble(2));
    }
  }
}

// What the first order filled is news after it was replaced too, and comes as
// a part: the order of the strategy works on.
TEST(ReplaceEventsBitget, ALateFillOfTheReplacedOrderIsPublished)
{
  for (const OrderId newId : kNewIds)
  {
    SCOPED_TRACE("id " + idText(newId));
    OnBitget r(newId);
    EXPECT_FALSE(r.last(Status::PARTIALLY_FILLED).isOfEarlierOrder);
    r.accept();
    r.news();

    const std::string late = bitgetFrame("EX-1", "1", "partially_filled", 0.1, 0.4);
    r.send({late, late, bitgetFrame("EX-1", "1", "filled", 0.6, 1)});

    EXPECT_EQ(r.news(), (Frames{"PARTIALLY_FILLED 1 +0.1", "PARTIALLY_FILLED 1 +0.6"}));
    EXPECT_EQ(r.last(Status::PARTIALLY_FILLED).isOfEarlierOrder, newId == 1);
    EXPECT_TRUE(r.tracker.isActive(newId));
    EXPECT_EQ(r.tracker.get(newId)->filled, Quantity{});
    EXPECT_EQ(r.filledAsHeard(newId), Quantity{});

    r.send({bitgetFrame("EX-2", r.newClientId(), "partially_filled", 0.2, 0.2)});
    EXPECT_FALSE(r.last(Status::PARTIALLY_FILLED).isOfEarlierOrder);
    EXPECT_EQ(r.filledAsHeard(newId), Quantity::fromDouble(0.2));
  }
}

// The cancel of the first order can be the first to tell of its last fill.
TEST(ReplaceEventsBitget, AFillThatOnlyTheEndReportsIsPublished)
{
  for (const OrderId newId : kNewIds)
  {
    for (const bool isAnswered : {false, true})
    {
      SCOPED_TRACE("id " + idText(newId) + (isAnswered ? ", answered" : ""));
      OnBitget r(newId);
      if (isAnswered)
      {
        r.accept();
      }
      r.send({bitgetFrame("EX-1", "1", "canceled", std::nullopt, 0.5, "60004")});
      if (!isAnswered)
      {
        r.accept();
      }

      const std::string replaced = "REPLACED 1>" + idText(newId);
      const std::string fill = "PARTIALLY_FILLED 1 +0.2";
      EXPECT_EQ(r.news(), isAnswered ? (Frames{replaced, fill}) : (Frames{fill, replaced}));
      // 0.3 at 60000 and 0.2 at 60010 are 0.5 at 60004.
      EXPECT_EQ(r.last(Status::PARTIALLY_FILLED).fillPrice, Price::fromDouble(60010));
    }
  }
}

// A push can have the count of a fill and no price for it; the next one with a
// price publishes the fill, and by then the order may be another one.
TEST(ReplaceEventsBitget, AFillWithoutAPriceIsPublishedOnceItHasOne)
{
  for (const OrderId newId : kNewIds)
  {
    SCOPED_TRACE("id " + idText(newId));
    OnBitget r(newId);
    r.send({bitgetFrame("EX-1", "1", "partially_filled", std::nullopt, 0.5)});
    EXPECT_TRUE(r.news().empty());
    r.accept();
    EXPECT_EQ(r.news(), Frames{"REPLACED 1>" + idText(newId)});

    r.send({bitgetFrame("EX-1", "1", "canceled", std::nullopt, 0.5, "60004")});

    EXPECT_EQ(r.news(), Frames{"PARTIALLY_FILLED 1 +0.2"});
    EXPECT_EQ(r.tracker.get(newId)->filled, Quantity{});
  }
}

TEST(ReplaceEventsBitget, TheEndOfAnOrderThatWasNotReplacedComesAfterTheRefusal)
{
  for (const OrderId newId : kNewIds)
  {
    SCOPED_TRACE("id " + idText(newId));
    OnBitget r(newId);
    r.send({bitgetFrame("EX-1", "1", "canceled", std::nullopt, 0.3)});
    EXPECT_TRUE(r.news().empty()) << "a cancel or the change, only the answer tells";

    r.refuse();

    EXPECT_EQ(r.news(), (Frames{"REPLACE_REJECTED 1", "CANCELED 1"}));
    EXPECT_EQ(r.tracker.getStatus(1), Status::CANCELED);
    EXPECT_EQ(r.tracker.activeOrderCount(), 0u);
  }
}

// The order that was replaced can be reported again when all of it is known.
TEST(ReplaceEventsBitget, AnEndThatAddsNoFillIsNotPublishedOfTheReplacedOrder)
{
  for (const OrderId newId : kNewIds)
  {
    SCOPED_TRACE("id " + idText(newId));
    OnBitget r(newId);
    r.accept();
    EXPECT_EQ(r.news(), Frames{"REPLACED 1>" + idText(newId)});
    r.send({bitgetFrame("EX-1", "1", "partially_filled", 0.7, 1),
            bitgetFrame("EX-1", "1", "filled", 0.7, 1)});
    EXPECT_EQ(r.news(), Frames{"PARTIALLY_FILLED 1 +0.7"});
  }
}

TEST(ReplaceEventsBitget, AFilledOrderIsReportedAtOnce)
{
  for (const OrderId newId : kNewIds)
  {
    SCOPED_TRACE("id " + idText(newId));
    OnBitget r(newId);
    r.send({bitgetFrame("EX-1", "1", "filled", 0.7, 1)});
    EXPECT_EQ(r.news(), Frames{"FILLED 1 +0.7"});

    r.refuse();

    EXPECT_EQ(r.news(), Frames{"REPLACE_REJECTED 1"});
    EXPECT_EQ(r.tracker.getStatus(1), Status::FILLED);
  }
}

TEST(ReplaceEventsBitget, EachChangeUnderTheSameIdHasAClientIdOfItsOwn)
{
  OnBitget r(1);
  r.accept("EX-2");
  r.replace(1, 3);
  r.accept("EX-3");

  const auto sent = r.posts(BitgetRoute::kReplacePath);
  ASSERT_EQ(sent.size(), 2u);
  const std::string first = sent[0].field("newClientOid").value_or("");
  const std::string second = sent[1].field("newClientOid").value_or("");
  const uint64_t serial = serialOf(first);
  EXPECT_EQ(first, replacementClientOrderId(1, serial));
  EXPECT_EQ(second, replacementClientOrderId(1, serial + 1));
  EXPECT_EQ(sent[1].field("orderId"), "EX-2");
  EXPECT_EQ(r.news(), (Frames{"REPLACED 1>1", "REPLACED 1>1"}));
  EXPECT_EQ(r.exchangeId(1), "EX-3");

  r.send({bitgetFrame("EX-2", first, "canceled", std::nullopt, 0),
          bitgetFrame("EX-3", second, "filled", 3, 3)});
  EXPECT_EQ(r.news(), Frames{"FILLED 1 +3"});
}

// A strategy counts its ids from the same one in each run, and an order of the
// run before can still be there.
TEST(ReplaceEventsBitget, AnotherRunGivesOtherClientIds)
{
  const auto now = []
  {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::system_clock::now().time_since_epoch())
                                     .count());
  };
  const uint64_t before = now();
  OnBitget r(1);
  const uint64_t serial = serialOf(r.newClientId());
  EXPECT_GT(serial, before);
  EXPECT_LE(serial, now() + 1);
}

// ----- Bitget: a cancel while the change is on its way -----

TEST(ReplaceEventsBitget, ACancelAlsoCancelsTheReplacement)
{
  for (const OrderId newId : kNewIds)
  {
    for (const bool isCancelTaken : {true, false})
    {
      for (const bool isEndFirst : {true, false})
      {
        SCOPED_TRACE("id " + idText(newId) + (isCancelTaken ? ", taken" : ", refused") +
                     (isEndFirst ? ", the end is first" : ""));
        OnBitget r(newId);
        const Frames end = {bitgetFrame("EX-1", "1", "canceled", std::nullopt, 0.3)};
        r.answerCancel(
            answer(isCancelTaken ? BitgetRoute::cancelled("EX-1") : BitgetRoute::refused()));
        r.ex->cancelOrder(1);
        r.answerCancel(answer(BitgetRoute::cancelled("EX-2")));

        r.send(isEndFirst ? end : Frames{});
        r.accept();
        r.send(isEndFirst ? Frames{} : end);

        const auto cancels = r.cancels();
        ASSERT_EQ(cancels.size(), 2u);
        EXPECT_EQ(cancels[0].field("orderId"), "EX-1");
        EXPECT_EQ(cancels[1].field("orderId"), "EX-2");
        r.send({bitgetFrame("EX-2", r.newClientId(), "canceled", std::nullopt, 0)});
        const std::string id = idText(newId);
        EXPECT_EQ(r.news(), (Frames{"REPLACED 1>" + id, "CANCELED " + id}));
        EXPECT_EQ(r.tracker.activeOrderCount(), 0u);
      }
    }
  }
}

TEST(ReplaceEventsBitget, ACancelRefusedForTheChangeIsSentAgainWhenThatIsRefused)
{
  OnBitget r(1);
  r.answerCancel(answer(BitgetRoute::refused()));
  r.ex->cancelOrder(1);
  EXPECT_TRUE(r.news().empty()) << "the cancel is not over yet";

  r.refuse();

  EXPECT_EQ(r.cancels().size(), 2u);
  EXPECT_EQ(r.news(), (Frames{"REPLACE_REJECTED 1", "REJECTED 1"}));
  EXPECT_TRUE(r.tracker.isActive(1));
}

TEST(ReplaceEventsBitget, ACancelOfTheNewOrderWaitsForTheAnswer)
{
  for (const bool isTaken : {true, false})
  {
    SCOPED_TRACE(isTaken ? "accepted" : "refused");
    OnBitget r(2);

    r.ex->cancelOrder(2);
    EXPECT_TRUE(r.cancels().empty());
    EXPECT_TRUE(r.news().empty());
    isTaken ? r.accept() : r.refuse();

    if (isTaken)
    {
      ASSERT_EQ(r.cancels().size(), 1u);
      EXPECT_EQ(r.cancels()[0].field("orderId"), "EX-2");
      EXPECT_EQ(r.news(), Frames{"REPLACED 1>2"});
      EXPECT_EQ(r.tracker.activeOrderCount(), 0u);
    }
    else
    {
      EXPECT_TRUE(r.cancels().empty());
      EXPECT_EQ(r.news(), (Frames{"REPLACE_REJECTED 1", "REJECTED 2"}));
      EXPECT_TRUE(r.tracker.isActive(1));
    }
  }
}

TEST(ReplaceEventsBitget, AListenerCanDropTheExecutor)
{
  OnBitget r(2);
  r.ex->cancelOrder(1);
  r.events.setHook(
      [&](const OrderEvent& ev)
      {
        if (ev.status == Status::REPLACED)
        {
          r.ex.reset();
        }
      });

  r.accept();

  EXPECT_EQ(r.news(), Frames{"REPLACED 1>2"});
  EXPECT_EQ(r.ex, nullptr);
}

// ----- Bitget: the answer to the change is lost -----

TEST(ReplaceEventsBitget, AChangeWithALostAnswerIsAskedAbout)
{
  for (const OrderId newId : kNewIds)
  {
    for (const bool isThere : {true, false})
    {
      SCOPED_TRACE("id " + idText(newId) + (isThere ? ", carried out" : ", not there"));
      OnBitget r(newId);
      const std::string client = r.newClientId();
      r.answerLookup(newId, isThere ? answer(BitgetRoute::found({"EX-2", client, unixMsNow()}))
                                    : BitgetRoute::absents().front());

      ASSERT_TRUE(r.venue.answerHeld(error("Operation timed out")));
      ASSERT_TRUE(eventually(
          [&]
          {
            return !r.tracker.isReplacePending(client);
          }));

      const auto asked = r.lookups(newId);
      ASSERT_FALSE(asked.empty());
      expectQuery(asked[0], {{"clientOid", client}, {"symbol", "BTCUSDT"}});
      EXPECT_TRUE(eventually(
          [&]
          {
            return r.drain().size() > 1;
          }));
      const std::string id = idText(newId);
      EXPECT_EQ(r.news(), Frames{isThere ? "REPLACED 1>" + id : "REPLACE_REJECTED 1"});
      EXPECT_EQ(r.tracker.activeOrderCount(), 1u);
      EXPECT_EQ(r.exchangeId(isThere ? newId : 1), isThere ? "EX-2" : "EX-1");
      EXPECT_EQ(r.posts(BitgetRoute::kReplacePath).size(), 1u) << "it is never sent twice";
    }
  }
}

TEST(ReplaceEventsBitget, AReportOfTheNewOrderAnswersForALostAnswer)
{
  for (const OrderId newId : kNewIds)
  {
    SCOPED_TRACE("id " + idText(newId));
    OnBitget r(newId);
    ASSERT_TRUE(r.venue.answerHeld(error("Operation timed out")));
    ASSERT_TRUE(r.askedTimes(newId, 2));

    r.send({bitgetFrame("EX-1", "1", "canceled", std::nullopt, 0.3),
            bitgetFrame("EX-2", r.newClientId(), "partially_filled", 0.2, 0.2)});

    const std::string id = idText(newId);
    EXPECT_EQ(r.news(), (Frames{"REPLACED 1>" + id, "PARTIALLY_FILLED " + id + " +0.2"}));
    const std::size_t asked = r.rounds(newId);
    r.passRounds();
    EXPECT_LE(r.rounds(newId), asked + 1) << "there is nothing left to ask";
  }
}

// The venue has the new order, and the strategy has heard of it.
TEST(ReplaceEventsBitget, ARefusalAfterAReportOfTheNewOrderIsNotPublished)
{
  for (const OrderId newId : kNewIds)
  {
    SCOPED_TRACE("id " + idText(newId));
    OnBitget r(newId);
    r.send({bitgetFrame("EX-2", r.newClientId(), "partially_filled", 0.2, 0.2)});
    EXPECT_EQ(r.news().size(), 2u);

    r.refuse();

    EXPECT_TRUE(r.news().empty());
    EXPECT_TRUE(r.tracker.isActive(newId));
  }
}

// The cancel went for the first order, and the report is all that tells of the
// second.
TEST(ReplaceEventsBitget, ACancelReachesTheNewOrderOfALostAnswer)
{
  for (const OrderId newId : kNewIds)
  {
    SCOPED_TRACE("id " + idText(newId));
    OnBitget r(newId);
    r.ex->cancelOrder(1);
    ASSERT_EQ(r.cancels().size(), 1u);
    ASSERT_TRUE(r.venue.answerHeld(error("Operation timed out")));

    r.send({bitgetFrame("EX-2", r.newClientId(), "live", std::nullopt, 0)});

    ASSERT_TRUE(eventually(
        [&]
        {
          return r.cancels().size() == 2;
        }));
    EXPECT_EQ(r.cancels().back().field("orderId"), std::optional<std::string>("EX-2"));
  }
}

// The venue may date the new order as the one it took the place of, and then the
// age does not tell it from one of an earlier run.
TEST(ReplaceEventsBitget, AnOldOrderWithTheSameClientIdIsNoAnswer)
{
  OnBitget r(1);
  r.answerLookup(1, answer(BitgetRoute::found({"EX-old", r.newClientId(), 1700000000000})));
  ASSERT_TRUE(r.venue.answerHeld(error("Operation timed out")));

  ASSERT_TRUE(r.askedTimes(1, 4));

  EXPECT_TRUE(r.news().empty());
  EXPECT_TRUE(r.tracker.isReplacePending(r.newClientId()));
  EXPECT_EQ(r.exchangeId(1), "EX-1");
}

// ----- Bitget: the ends of an order -----

TEST(BitgetOrderEnds, AFilledThatAddsNoFillIsPublishedOnce)
{
  Rig<BitgetRoute> r;
  PrivateStream<BitgetStream> stream(r.registry, r.bus, &r.tracker);
  r.submit(1);
  // All of it is reported as a part first.
  stream.send(bitgetFrame("EX-1", "1", "partially_filled", 1, 1));
  const std::string full = bitgetFrame("EX-1", "1", "filled", 1, 1);
  stream.send(full);
  stream.send(full);

  const auto events = r.drain();
  ASSERT_EQ(events.size(), 2u);
  EXPECT_EQ(describe(events[0]), "PARTIALLY_FILLED 1 +1");
  EXPECT_EQ(describe(events[1]), "FILLED 1 +0");
  EXPECT_EQ(r.tracker.getStatus(1), Status::FILLED);
}

// There is nothing in it that would need a price.
TEST(BitgetOrderEnds, AFilledThatAddsNoFillNeedsNoPrice)
{
  Rig<BitgetRoute> r;
  PrivateStream<BitgetStream> stream(r.registry, r.bus, &r.tracker);
  r.submit(1);
  stream.send(bitgetFrame("EX-1", "1", "partially_filled", 1, 1));
  stream.send(bitgetFrame("EX-1", "1", "filled", std::nullopt, 1));

  const auto events = r.drain();
  ASSERT_EQ(events.size(), 2u);
  EXPECT_EQ(describe(events[1]), "FILLED 1 +0");
}

// An order of an earlier run can have had the same client id.
TEST(BitgetOrderEnds, EachVenueOrderHasFillsOfItsOwn)
{
  Rig<BitgetRoute> r;
  PrivateStream<BitgetStream> stream(r.registry, r.bus, nullptr);
  stream.send(bitgetFrame("EX-1", "1", "partially_filled", 0.5, 0.5));
  stream.send(bitgetFrame("EX-2", "1", "partially_filled", 0.3, 0.3));

  const auto events = r.drain();
  ASSERT_EQ(events.size(), 2u);
  EXPECT_EQ(describe(events[0]), "PARTIALLY_FILLED 1 +0.5");
  EXPECT_EQ(describe(events[1]), "PARTIALLY_FILLED 1 +0.3");
}

struct Warnings final : ILogger
{
  std::vector<std::string> heard;

  void info(std::string_view) override {}
  void warn(std::string_view text) override { heard.emplace_back(text); }
  void error(std::string_view) override {}
};

TEST(BitgetOrderEnds, ACancelThatBringsAFillPublishesItFirst)
{
  struct Case
  {
    const char* name;
    std::optional<double> traded;
    const char* average;
    Frames published;
    Frames warnings{};
  };
  // There is no price to publish the fill at.
  const Frames unpriced{
      "[Bitget] Order EX-1 is canceled and has filled 0.2 more than was published, at a price the "
      "venue does not give: this fill is not in the position"};
  const Case cases[] = {
      {"with an average", std::nullopt, "60004", {"PARTIALLY_FILLED 1 +0.2", "CANCELED 1"}},
      {"with the last fill", 0.2, "", {"PARTIALLY_FILLED 1 +0.2", "CANCELED 1"}},
      {"with neither", std::nullopt, "", {"CANCELED 1"}, unpriced},
      {"with an average of zero", std::nullopt, "0", {"CANCELED 1"}, unpriced},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.name);
    Rig<BitgetRoute> r;
    const auto log = std::make_shared<Warnings>();
    PrivateStream<BitgetStream> stream(r.registry, r.bus, &r.tracker, log);
    r.submit(1);
    stream.send(bitgetFrame("EX-1", "1", "partially_filled", 0.3, 0.3));
    const std::string end = bitgetFrame("EX-1", "1", "canceled", c.traded, 0.5, c.average);
    stream.send(end);

    Frames published;
    for (const OrderEvent& ev : r.drain())
    {
      published.push_back(describe(ev));
      EXPECT_TRUE(ev.status != Status::CANCELED || ev.fillQty.isZero());
    }
    Frames expected{"PARTIALLY_FILLED 1 +0.3"};
    expected.insert(expected.end(), c.published.begin(), c.published.end());
    EXPECT_EQ(published, expected);
    EXPECT_EQ(log->heard, c.warnings);
    EXPECT_EQ(r.tracker.get(1)->filled, Quantity::fromDouble(0.5));
  }
}

// The last fill can be in the report of the end again.
TEST(BitgetOrderEnds, ACancelThatBringsNoFillHasNone)
{
  for (const bool isFillRepeated : {false, true})
  {
    SCOPED_TRACE(isFillRepeated ? "the fill again" : "no price at all");
    Rig<BitgetRoute> r;
    const auto log = std::make_shared<Warnings>();
    PrivateStream<BitgetStream> stream(r.registry, r.bus, &r.tracker, log);
    r.submit(1);
    stream.send(bitgetFrame("EX-1", "1", "partially_filled", 0.3, 0.3));
    stream.send(isFillRepeated ? bitgetFrame("EX-1", "1", "canceled", 0.3, 0.3)
                               : bitgetFrame("EX-1", "1", "canceled", std::nullopt, 0.3, ""));

    const auto events = r.drain();
    ASSERT_EQ(events.size(), 2u);
    EXPECT_EQ(describe(events[1]), "CANCELED 1");
    EXPECT_EQ(events[1].fillQty, Quantity{});
    EXPECT_EQ(events[1].order.filledQuantity, Quantity::fromDouble(0.3));
    EXPECT_EQ(log->heard, Frames{});
  }
}

// ----- A tracker that no stream reports to -----

TYPED_TEST(ReplaceEvents, AFillingTrackerThatHearsNothingIsReportedOnce)
{
  constexpr const char* kWarning = "no private stream reports to it";
  for (const bool hears : {false, true})
  {
    SCOPED_TRACE(hears ? "with the stream" : "without the stream");
    Rig<typename TypeParam::Route> r(8);
    PrivateStream<TypeParam> stream(r.registry, r.bus, hears ? &r.tracker : nullptr);
    Order first = r.order(1);
    first.quantity = Quantity::fromDouble(2);
    r.ex->submitOrder(first);
    stream.send(TypeParam::fillFrame("EX-1", "1", 1, 1, 2));

    testing::internal::CaptureStdout();
    r.submit(2);
    r.submit(3);
    EXPECT_EQ(testing::internal::GetCapturedStdout().find(kWarning), std::string::npos)
        << "three of eight is less than half";
    testing::internal::CaptureStdout();
    r.submit(4);
    EXPECT_EQ(testing::internal::GetCapturedStdout().find(kWarning) == std::string::npos, hears);
    testing::internal::CaptureStdout();
    for (OrderId id = 5; id <= 8; ++id)
    {
      r.submit(id);
    }
    EXPECT_EQ(testing::internal::GetCapturedStdout().find(kWarning), std::string::npos)
        << "once is enough";
  }
}

// Finished orders make room for new ones.
TYPED_TEST(ReplaceEvents, AHistoryOfFinishedOrdersIsNotReported)
{
  Rig<typename TypeParam::Route> r(8);
  testing::internal::CaptureStdout();
  for (OrderId id = 1; id <= 8; ++id)
  {
    r.submit(id);
    r.ex->cancelOrder(id);
  }
  EXPECT_EQ(testing::internal::GetCapturedStdout().find("no private stream reports to it"),
            std::string::npos);
  EXPECT_EQ(r.tracker.activeOrderCount(), 0u);
}

// ----- What goes out -----

// The change is told of in the report that is the first of the new order.
TEST(VenueOrderEvents, AReplacedOrderHasTheTimesOfTheReport)
{
  Rig<BitgetRoute> r;
  r.submit(1);
  ASSERT_TRUE(r.tracker.onPendingReplace(1, r.order(2), "2"));
  OrderEvent ev;
  ev.status = Status::ACCEPTED;
  ev.order = r.order(2);
  ev.recvNs = MonoNanos::fromRaw(5);
  ev.exchangeTsNs = UnixNanos::fromRaw(6);

  publishVenueEvent(&r.tracker, r.bus, {"EX-2", 2, "2"}, ev);

  const auto events = r.drain();
  ASSERT_EQ(events.size(), 2u);
  EXPECT_EQ(describe(events[0]), "REPLACED 1>2");
  for (const OrderEvent& out : events)
  {
    EXPECT_EQ(out.recvNs, ev.recvNs);
    EXPECT_EQ(out.exchangeTsNs, ev.exchangeTsNs);
    EXPECT_NE(out.publishNs, MonoNanos{});
  }
}

TYPED_TEST(ReplaceEvents, AnAnsweredChangeHasTheTimeItWasPublished)
{
  Changing<TypeParam> r(1);
  r.accept();
  EXPECT_NE(r.last(Status::REPLACED).publishNs, MonoNanos{});
}

// The venue changes the price and the size, and the rest stays.
TEST(VenueOrderEvents, AReplacementIsTheOrderWithAnotherPriceAndSize)
{
  Order current;
  current.id = 1;
  current.symbol = 3;
  current.side = Side::SELL;
  current.type = OrderType::STOP_LIMIT;
  current.timeInForce = TimeInForce::POST_ONLY;
  current.flags.reduceOnly = 1;
  current.triggerPrice = Price::fromDouble(90);
  current.price = Price::fromDouble(100);
  current.quantity = Quantity::fromDouble(1);
  Order asked;
  asked.id = 2;
  asked.price = Price::fromDouble(101);
  asked.quantity = Quantity::fromDouble(2);

  const Order order = replacementOf(current, asked);

  EXPECT_EQ(order.id, 2u);
  EXPECT_EQ(order.price, asked.price);
  EXPECT_EQ(order.quantity, asked.quantity);
  EXPECT_EQ(order.symbol, current.symbol);
  EXPECT_EQ(order.side, current.side);
  EXPECT_EQ(order.type, current.type);
  EXPECT_EQ(order.timeInForce, current.timeInForce);
  EXPECT_EQ(order.flags.reduceOnly, 1);
  EXPECT_EQ(order.triggerPrice, current.triggerPrice);

  asked.triggerPrice = Price::fromDouble(91);
  EXPECT_EQ(replacementOf(current, asked).triggerPrice, asked.triggerPrice);
  current.type = OrderType::LIMIT;
  current.triggerPrice = Price{};
  EXPECT_TRUE(replacementOf(current, asked).triggerPrice.isZero());
}

// ----- The names -----

TEST(ClientOrderIds, ATextGivesTheIdItWasMadeOf)
{
  EXPECT_EQ(replacementClientOrderId(7, 12), "7-12");
  for (const OrderId id :
       {OrderId{1}, OrderId{(7ULL << 32) + 5}, std::numeric_limits<OrderId>::max()})
  {
    EXPECT_EQ(parseClientOrderId(std::to_string(id)), std::optional<OrderId>(id));
    EXPECT_EQ(parseClientOrderId(replacementClientOrderId(id, 3)), std::optional<OrderId>(id));
  }
  for (const char* other :
       {"", "-", "7-", "-1", "7-a", "a-1", "7-1-2", "7 ", "web_7", "0x7", "18446744073709551616"})
  {
    EXPECT_FALSE(parseClientOrderId(other).has_value()) << "'" << other << "'";
  }
}
