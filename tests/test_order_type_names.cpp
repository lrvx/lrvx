/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// The tables of names for order types and order event statuses
// (include/lrvx/execution/order_type_names.h, order_status_names.h).

#include "lrvx/execution/order_status_names.h"
#include "lrvx/execution/order_type_names.h"

#include "lrvx/common.h"
#include "lrvx/execution/events/order_event.h"
#include "lrvx/strategy/signal.h"

#include <gtest/gtest.h>

#include <string>

using lrvx::kOrderTypeNameCount;
using lrvx::orderTypeCodeFromName;
using lrvx::orderTypeNameLower;

TEST(OrderTypeNames, CoverTheWholeEnum)
{
  // If this ever fails, lrvx::OrderType grew a member that
  // order_type_names.h does not know about yet.
  EXPECT_EQ(kOrderTypeNameCount,
            static_cast<std::size_t>(lrvx::OrderType::ICEBERG) + 1);
}

TEST(OrderTypeNames, NamesMatchTheEnum)
{
  EXPECT_STREQ(orderTypeNameLower(0), "limit");
  EXPECT_STREQ(orderTypeNameLower(1), "market");
  EXPECT_STREQ(orderTypeNameLower(2), "stop_market");
  EXPECT_STREQ(orderTypeNameLower(3), "stop_limit");
  EXPECT_STREQ(orderTypeNameLower(4), "tp_market");
  EXPECT_STREQ(orderTypeNameLower(5), "tp_limit");
  EXPECT_STREQ(orderTypeNameLower(6), "trailing_stop");
  EXPECT_STREQ(orderTypeNameLower(7), "iceberg");
  EXPECT_STREQ(orderTypeNameLower(8), "unknown");
}

TEST(OrderTypeNames, EveryNameReadsBackAsItsCode)
{
  for (std::size_t i = 0; i < kOrderTypeNameCount; ++i)
  {
    uint8_t code = 0xFF;
    ASSERT_TRUE(orderTypeCodeFromName(orderTypeNameLower(static_cast<uint8_t>(i)), &code))
        << "name at index " << i;
    EXPECT_EQ(code, i);
  }
}

TEST(OrderTypeNames, CodesAreTheEnumsValues)
{
  uint8_t code = 0xFF;
  ASSERT_TRUE(orderTypeCodeFromName("limit", &code));
  EXPECT_EQ(code, static_cast<uint8_t>(lrvx::OrderType::LIMIT));
  EXPECT_EQ(code, 0);

  ASSERT_TRUE(orderTypeCodeFromName("market", &code));
  EXPECT_EQ(code, static_cast<uint8_t>(lrvx::OrderType::MARKET));
  EXPECT_EQ(code, 1);

  ASSERT_TRUE(orderTypeCodeFromName("stop_market", &code));
  EXPECT_EQ(code, static_cast<uint8_t>(lrvx::OrderType::STOP_MARKET));

  ASSERT_TRUE(orderTypeCodeFromName("stop_limit", &code));
  EXPECT_EQ(code, static_cast<uint8_t>(lrvx::OrderType::STOP_LIMIT));

  ASSERT_TRUE(orderTypeCodeFromName("trailing_stop", &code));
  EXPECT_EQ(code, static_cast<uint8_t>(lrvx::OrderType::TRAILING_STOP));

  ASSERT_TRUE(orderTypeCodeFromName("iceberg", &code));
  EXPECT_EQ(code, static_cast<uint8_t>(lrvx::OrderType::ICEBERG));
}

TEST(OrderTypeNames, UnknownNamesAreRefused)
{
  uint8_t code = 42;
  EXPECT_FALSE(orderTypeCodeFromName("", &code));
  EXPECT_FALSE(orderTypeCodeFromName("LIMIT", &code));   // case-sensitive
  EXPECT_FALSE(orderTypeCodeFromName("cancel", &code));  // a signal, not an order type
  EXPECT_EQ(code, 42) << "unrecognized name must not touch *out";
}

TEST(OrderEventStatusNames, FollowTheEnum)
{
  using Status = lrvx::OrderEventStatus;
  const auto name = [](Status s)
  { return std::string(lrvx::orderEventStatusName(static_cast<uint8_t>(s))); };
  EXPECT_EQ(name(Status::NEW), "NEW");
  EXPECT_EQ(name(Status::SUBMITTED), "SUBMITTED");
  EXPECT_EQ(name(Status::ACCEPTED), "ACCEPTED");
  EXPECT_EQ(name(Status::FILLED), "FILLED");
  EXPECT_EQ(name(Status::REPLACE_REJECTED), "REPLACE_REJECTED");
  EXPECT_EQ(name(Status::REJECTED_RATE_LIMIT), "REJECTED_RATE_LIMIT");
  EXPECT_EQ(name(Status::REPLACED_GAS), "REPLACED_GAS");
  EXPECT_EQ(lrvx::kOrderEventStatusNameCount,
            static_cast<size_t>(Status::REPLACED_GAS) + 1);

  uint8_t code = 0;
  EXPECT_TRUE(lrvx::orderEventStatusCodeFromName("ACCEPTED", &code));
  EXPECT_EQ(code, static_cast<uint8_t>(Status::ACCEPTED));
  EXPECT_FALSE(lrvx::orderEventStatusCodeFromName("PENDING_NEW", &code));
  EXPECT_FALSE(lrvx::orderEventStatusCodeFromName("UNKNOWN", &code));
}

// What a captured trace and the reason for a refusal call a signal.
TEST(SignalTypeNames, FollowTheEnum)
{
  using lrvx::SignalType;
  using lrvx::signalTypeName;
  EXPECT_STREQ(signalTypeName(SignalType::Market), "market");
  EXPECT_STREQ(signalTypeName(SignalType::Limit), "limit");
  EXPECT_STREQ(signalTypeName(SignalType::Cancel), "cancel");
  EXPECT_STREQ(signalTypeName(SignalType::CancelAll), "cancel_all");
  EXPECT_STREQ(signalTypeName(SignalType::Modify), "modify");
  EXPECT_STREQ(signalTypeName(SignalType::StopMarket), "stop_market");
  EXPECT_STREQ(signalTypeName(SignalType::StopLimit), "stop_limit");
  EXPECT_STREQ(signalTypeName(SignalType::TakeProfitMarket), "take_profit_market");
  EXPECT_STREQ(signalTypeName(SignalType::TakeProfitLimit), "take_profit_limit");
  EXPECT_STREQ(signalTypeName(SignalType::TrailingStop), "trailing_stop");
  EXPECT_STREQ(signalTypeName(SignalType::OCO), "oco");
  EXPECT_STREQ(signalTypeName(SignalType::ProvideLiquidity), "provide_liquidity");
  EXPECT_STREQ(signalTypeName(SignalType::WithdrawLiquidity), "withdraw_liquidity");
}
