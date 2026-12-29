/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// The two conversions between a signal and an order. Every field a test sets
// has a value of its own, so a field that is lost or lands in another one shows.

#include "lrvx/strategy/signal_order.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace
{

using namespace lrvx;

constexpr SymbolId kSymbol = 17;
constexpr OrderId kId = (OrderId{3} << 32) + 9;
const Price kPrice = Price::fromDouble(101.5);
const Price kTrigger = Price::fromDouble(99.25);
const Price kTrailingOffset = Price::fromDouble(1.75);
constexpr int32_t kCallbackBps = 125;
const Quantity kQuantity = Quantity::fromDouble(2.5);

const std::vector<std::pair<SignalType, OrderType>> kOrderSignals = {
    {SignalType::Market, OrderType::MARKET},
    {SignalType::Limit, OrderType::LIMIT},
    {SignalType::StopMarket, OrderType::STOP_MARKET},
    {SignalType::StopLimit, OrderType::STOP_LIMIT},
    {SignalType::TakeProfitMarket, OrderType::TAKE_PROFIT_MARKET},
    {SignalType::TakeProfitLimit, OrderType::TAKE_PROFIT_LIMIT},
    {SignalType::TrailingStop, OrderType::TRAILING_STOP},
};

struct Terms
{
  TimeInForce timeInForce;
  bool reduceOnly;
  bool postOnly;
};

// The flags are set one at a time: with both on, one read for the other passes.
const std::vector<Terms> kTerms = {
    {TimeInForce::GTC, false, false},
    {TimeInForce::IOC, true, false},
    {TimeInForce::FOK, false, true},
    {TimeInForce::GTD, true, true},
    {TimeInForce::POST_ONLY, false, true},
};

Signal fullSignal(SignalType type, const Terms& terms)
{
  Signal signal;
  signal.type = type;
  signal.symbol = kSymbol;
  signal.side = Side::SELL;
  signal.price = kPrice;
  signal.quantity = kQuantity;
  signal.orderId = kId;
  signal.triggerPrice = kTrigger;
  signal.trailingOffset = kTrailingOffset;
  signal.trailingCallbackRate = kCallbackBps;
  signal.timeInForce = terms.timeInForce;
  signal.reduceOnly = terms.reduceOnly;
  signal.postOnly = terms.postOnly;
  return signal;
}

Order fullOrder(OrderType type, const Terms& terms)
{
  Order order;
  order.type = type;
  order.symbol = kSymbol;
  order.side = Side::SELL;
  order.price = kPrice;
  order.quantity = kQuantity;
  order.id = kId;
  order.triggerPrice = kTrigger;
  order.trailingOffset = kTrailingOffset;
  order.trailingCallbackRate = kCallbackBps;
  order.timeInForce = terms.timeInForce;
  order.flags.reduceOnly = terms.reduceOnly ? 1 : 0;
  order.flags.postOnly = terms.postOnly ? 1 : 0;
  return order;
}

void expectSame(const Order& actual, const Order& expected)
{
  EXPECT_EQ(actual.type, expected.type);
  EXPECT_EQ(actual.id, expected.id);
  EXPECT_EQ(actual.symbol, expected.symbol);
  EXPECT_EQ(actual.side, expected.side);
  EXPECT_EQ(actual.price, expected.price);
  EXPECT_EQ(actual.quantity, expected.quantity);
  EXPECT_EQ(actual.filledQuantity, expected.filledQuantity);
  EXPECT_EQ(actual.triggerPrice, expected.triggerPrice);
  EXPECT_EQ(actual.trailingOffset, expected.trailingOffset);
  EXPECT_EQ(actual.trailingCallbackRate, expected.trailingCallbackRate);
  EXPECT_EQ(actual.timeInForce, expected.timeInForce);
  EXPECT_EQ(actual.flags.reduceOnly, expected.flags.reduceOnly);
  EXPECT_EQ(actual.flags.postOnly, expected.flags.postOnly);
  EXPECT_EQ(actual.flags.closePosition, expected.flags.closePosition);
  EXPECT_EQ(actual.flags.holdSide, expected.flags.holdSide);
}

void expectSame(const Signal& actual, const Signal& expected)
{
  EXPECT_EQ(actual.type, expected.type);
  EXPECT_EQ(actual.orderId, expected.orderId);
  EXPECT_EQ(actual.symbol, expected.symbol);
  EXPECT_EQ(actual.side, expected.side);
  EXPECT_EQ(actual.price, expected.price);
  EXPECT_EQ(actual.quantity, expected.quantity);
  EXPECT_EQ(actual.triggerPrice, expected.triggerPrice);
  EXPECT_EQ(actual.trailingOffset, expected.trailingOffset);
  EXPECT_EQ(actual.trailingCallbackRate, expected.trailingCallbackRate);
  EXPECT_EQ(actual.timeInForce, expected.timeInForce);
  EXPECT_EQ(actual.reduceOnly, expected.reduceOnly);
  EXPECT_EQ(actual.postOnly, expected.postOnly);
  EXPECT_EQ(actual.newPrice, expected.newPrice);
  EXPECT_EQ(actual.newQuantity, expected.newQuantity);
  EXPECT_EQ(actual.linkedOrderId, expected.linkedOrderId);
}

}  // namespace

TEST(SignalOrder, ASignalAndTheOrderItAsksForCarryTheSameFields)
{
  for (const auto& [signalType, orderType] : kOrderSignals)
  {
    for (const Terms& terms : kTerms)
    {
      SCOPED_TRACE(std::string(signalTypeName(signalType)) + ", time in force " +
                   std::to_string(static_cast<int>(terms.timeInForce)));
      expectSame(orderFromSignal(fullSignal(signalType, terms)), fullOrder(orderType, terms));
      expectSame(signalFromOrder(fullOrder(orderType, terms)), fullSignal(signalType, terms));
    }
  }
}

TEST(SignalOrder, AnIcebergComesBackAsALimitSignalForItsWholeQuantity)
{
  Order iceberg = fullOrder(OrderType::ICEBERG, kTerms[1]);
  iceberg.visibleQuantity = Quantity::fromDouble(0.5);
  expectSame(signalFromOrder(iceberg), fullSignal(SignalType::Limit, kTerms[1]));
}

TEST(SignalOrder, ASignalThatAsksForNoSingleOrderComesBackAsAMarketOrder)
{
  for (const SignalType type :
       {SignalType::Cancel, SignalType::CancelAll, SignalType::Modify, SignalType::OCO,
        SignalType::ProvideLiquidity, SignalType::WithdrawLiquidity})
  {
    SCOPED_TRACE(signalTypeName(type));
    expectSame(orderFromSignal(fullSignal(type, kTerms[0])),
               fullOrder(OrderType::MARKET, kTerms[0]));
  }
}

TEST(SignalOrder, TheFirstOcoLegIsALimitOrderAtTheSignalsPriceWithNoTrigger)
{
  for (const Terms& terms : kTerms)
  {
    SCOPED_TRACE("time in force " + std::to_string(static_cast<int>(terms.timeInForce)));
    Signal oco = Signal::oco(kSymbol, Side::SELL, kPrice, kTrigger, kQuantity, kId);
    oco.timeInForce = terms.timeInForce;
    oco.reduceOnly = terms.reduceOnly;
    oco.postOnly = terms.postOnly;

    Order expected = fullOrder(OrderType::LIMIT, terms);
    expected.triggerPrice = Price{};
    expected.trailingOffset = Price{};
    expected.trailingCallbackRate = 0;
    expectSame(firstOcoLeg(oco), expected);
  }
}
