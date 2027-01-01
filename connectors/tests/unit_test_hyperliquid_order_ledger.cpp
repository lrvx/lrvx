/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * HyperliquidOrderLedger: an execution is reported both by the order request's
 * answer (a total at an average price) and by the user stream (single fills
 * with trade ids, replayed after each resubscribe). These tests pin the
 * quantity, price and cumulative of every increment, and that the published
 * quantities sum to what the order filled in any arrival order.
 */

#include "lrvx-connectors/hyperliquid/hyperliquid_order_ledger.h"

#include <lrvx/common.h>
#include <lrvx/execution/order.h>
#include <lrvx/execution/order_tracker.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <vector>

using namespace lrvx;

namespace
{

using Increment = HyperliquidOrderLedger::Increment;
using Clock = HyperliquidOrderLedger::Clock;
using std::chrono::hours;
using std::chrono::milliseconds;
using std::chrono::seconds;

// Decimal text to a raw value at the 1e8 scale, exactly.
constexpr int64_t raw8(std::string_view text)
{
  size_t i = 0;
  bool negative = false;
  if (!text.empty() && text[0] == '-')
  {
    negative = true;
    i = 1;
  }
  int64_t whole = 0;
  for (; i < text.size() && text[i] != '.'; ++i)
  {
    whole = whole * 10 + (text[i] - '0');
  }
  int64_t fraction = 0;
  int digits = 0;
  if (i < text.size())
  {
    for (++i; i < text.size(); ++i)
    {
      fraction = fraction * 10 + (text[i] - '0');
      ++digits;
    }
  }
  for (; digits < 8; ++digits)
  {
    fraction *= 10;
  }
  const int64_t raw = whole * 100'000'000 + fraction;
  return negative ? -raw : raw;
}

static_assert(raw8("0.4") == 40'000'000);
static_assert(raw8("105") == 10'500'000'000);
static_assert(raw8("100.00000001") == 10'000'000'001);
static_assert(raw8("-1.5") == -150'000'000);

Quantity qty(std::string_view text) { return Quantity::fromRaw(raw8(text)); }
Price px(std::string_view text) { return Price::fromRaw(raw8(text)); }

Order makeOrder(OrderId id, std::string_view quantity, Side side = Side::BUY,
                std::string_view price = "100")
{
  Order order;
  order.id = id;
  order.side = side;
  order.price = px(price);
  order.quantity = qty(quantity);
  order.type = OrderType::LIMIT;
  order.symbol = 7;
  order.clientOrderId = id + 9000;
  order.strategyId = 3;
  order.accountId = 11;
  return order;
}

std::string cloidOf(uint64_t n)
{
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out = "0x00000000000000000000000000000000";
  for (size_t pos = out.size(); pos > 2 && n != 0; n >>= 4)
  {
    out[--pos] = kHex[n & 0xF];
  }
  return out;
}

// The copy a lookup gives is the order as registered, filledQuantity
// included: the ledger does not keep it current.
::testing::AssertionResult isOrder(const std::optional<Order>& got, const Order& want)
{
  if (!got)
  {
    return ::testing::AssertionFailure() << "no order, expected id " << want.id;
  }
  if (got->id != want.id || got->side != want.side || got->price != want.price ||
      got->quantity != want.quantity || got->type != want.type || got->symbol != want.symbol ||
      got->clientOrderId != want.clientOrderId || got->filledQuantity != want.filledQuantity ||
      got->strategyId != want.strategyId || got->accountId != want.accountId)
  {
    return ::testing::AssertionFailure()
           << "got order id " << got->id << " price raw " << got->price.raw() << " quantity raw "
           << got->quantity.raw() << " filled raw " << got->filledQuantity.raw() << " symbol "
           << got->symbol << " clientOrderId " << got->clientOrderId << ", expected id " << want.id
           << " price raw " << want.price.raw() << " quantity raw " << want.quantity.raw()
           << " filled raw " << want.filledQuantity.raw() << " symbol " << want.symbol
           << " clientOrderId " << want.clientOrderId;
  }
  return ::testing::AssertionSuccess();
}

::testing::AssertionResult adds(const std::optional<Increment>& got, std::string_view quantity,
                                std::string_view price, std::string_view cumulative, bool complete)
{
  if (!got)
  {
    return ::testing::AssertionFailure()
           << "no increment, expected " << quantity << " at " << price;
  }
  if (got->qty.raw() != raw8(quantity) || got->price.raw() != raw8(price) ||
      got->cumulative.raw() != raw8(cumulative) || got->complete != complete)
  {
    return ::testing::AssertionFailure()
           << "got qty raw " << got->qty.raw() << " price raw " << got->price.raw()
           << " cumulative raw " << got->cumulative.raw() << " complete " << got->complete
           << ", expected qty " << quantity << " (raw " << raw8(quantity) << ") price " << price
           << " (raw " << raw8(price) << ") cumulative " << cumulative << " (raw "
           << raw8(cumulative) << ") complete " << complete;
  }
  return ::testing::AssertionSuccess();
}

::testing::AssertionResult addsNothing(const std::optional<Increment>& got)
{
  if (got)
  {
    return ::testing::AssertionFailure()
           << "expected no increment, got qty raw " << got->qty.raw() << " price raw "
           << got->price.raw() << " cumulative raw " << got->cumulative.raw();
  }
  return ::testing::AssertionSuccess();
}

}  // namespace

TEST(HyperliquidOrderLedger, RegisteredOrderIsFoundByCloid)
{
  HyperliquidOrderLedger ledger;
  EXPECT_EQ(ledger.size(), 0u);

  const Order order = makeOrder(1001, "2.5", Side::SELL, "64000.5");
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), order));

  EXPECT_EQ(ledger.size(), 1u);
  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(1)), order));
  EXPECT_TRUE(isOrder(ledger.find(cloidOf(1), 0), order));
  EXPECT_EQ(ledger.published(1001), Quantity{});
}

TEST(HyperliquidOrderLedger, BoundOidResolvesTheOrder)
{
  HyperliquidOrderLedger ledger;
  const Order order = makeOrder(1001, "2.5");
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), order));

  EXPECT_FALSE(ledger.findByOid(77123456789ULL).has_value());
  EXPECT_FALSE(ledger.find("", 77123456789ULL).has_value());

  EXPECT_TRUE(ledger.bindOid(cloidOf(1), 77123456789ULL));

  EXPECT_TRUE(isOrder(ledger.findByOid(77123456789ULL), order));
  EXPECT_TRUE(isOrder(ledger.find("", 77123456789ULL), order));
  EXPECT_TRUE(isOrder(ledger.find(cloidOf(1), 77123456789ULL), order));
  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(1)), order));
  EXPECT_EQ(ledger.size(), 1u);

  // The same answer heard twice: the oid is bound to this order, not to
  // another, so it is not refused, and nothing changes.
  EXPECT_TRUE(ledger.bindOid(cloidOf(1), 77123456789ULL));
  EXPECT_TRUE(isOrder(ledger.findByOid(77123456789ULL), order));
  EXPECT_EQ(ledger.size(), 1u);
}

// A cloid may be bound to more than one oid; each of them resolves its order.
TEST(HyperliquidOrderLedger, EveryOidBoundToACloidResolvesItsOrder)
{
  HyperliquidOrderLedger ledger;
  const Order order = makeOrder(1001, "2.5");
  const Order other = makeOrder(1002, "1");
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), order));
  ASSERT_TRUE(ledger.registerOrder(cloidOf(2), other));

  EXPECT_TRUE(ledger.bindOid(cloidOf(1), 501));
  EXPECT_TRUE(ledger.bindOid(cloidOf(2), 502));
  EXPECT_TRUE(ledger.bindOid(cloidOf(1), 601));
  EXPECT_TRUE(ledger.bindOid(cloidOf(1), 701));

  for (uint64_t oid : {501u, 601u, 701u})
  {
    EXPECT_TRUE(isOrder(ledger.findByOid(oid), order)) << oid;
    EXPECT_TRUE(isOrder(ledger.find("", oid), order)) << oid;
    EXPECT_TRUE(isOrder(ledger.find(cloidOf(77), oid), order)) << oid;
  }
  EXPECT_TRUE(isOrder(ledger.findByOid(502), other));
  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(1)), order));
  EXPECT_EQ(ledger.size(), 2u);

  // An old oid heard again is still this order's.
  EXPECT_TRUE(ledger.bindOid(cloidOf(1), 501));
  EXPECT_TRUE(isOrder(ledger.findByOid(501), order));
  EXPECT_TRUE(isOrder(ledger.findByOid(701), order));
  EXPECT_EQ(ledger.size(), 2u);
}

TEST(HyperliquidOrderLedger, OidBoundToOneOrderIsRefusedToAnother)
{
  HyperliquidOrderLedger ledger;
  const Order first = makeOrder(1001, "1");
  const Order second = makeOrder(1002, "3", Side::SELL, "250");
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), first));
  ASSERT_TRUE(ledger.registerOrder(cloidOf(2), second));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 601));
  ASSERT_TRUE(ledger.bindOid(cloidOf(2), 502));

  EXPECT_FALSE(ledger.bindOid(cloidOf(2), 501));
  EXPECT_FALSE(ledger.bindOid(cloidOf(2), 601));
  EXPECT_FALSE(ledger.bindOid(cloidOf(1), 502));

  // Nothing moved: each oid answers for the order it was first bound to, and
  // the refused order kept its own.
  EXPECT_TRUE(isOrder(ledger.findByOid(501), first));
  EXPECT_TRUE(isOrder(ledger.findByOid(601), first));
  EXPECT_TRUE(isOrder(ledger.findByOid(502), second));
  EXPECT_TRUE(isOrder(ledger.find("", 601), first));
  EXPECT_TRUE(isOrder(ledger.find(cloidOf(2), 501), first));

  // A refusal blocks nothing else: both orders can still gain new oids.
  EXPECT_TRUE(ledger.bindOid(cloidOf(2), 602));
  EXPECT_TRUE(ledger.bindOid(cloidOf(1), 701));
  EXPECT_TRUE(isOrder(ledger.findByOid(602), second));
  EXPECT_TRUE(isOrder(ledger.findByOid(701), first));

  // A finished order that is still remembered keeps its oids too.
  ledger.complete(1001, Clock::now());
  EXPECT_FALSE(ledger.bindOid(cloidOf(2), 501));
  EXPECT_TRUE(isOrder(ledger.findByOid(501), first));
}

// The copy is the order as registered: what was published moves
// published(), not the copy's filledQuantity.
TEST(HyperliquidOrderLedger, LookupGivesTheOrderAsRegistered)
{
  HyperliquidOrderLedger ledger;
  Order order = makeOrder(1001, "2", Side::SELL, "101.5");
  order.filledQuantity = qty("0.125");
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), order));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));

  ASSERT_TRUE(
      adds(ledger.onInlineTotal(1001, qty("0.5"), px("101.5")), "0.5", "101.5", "0.5", false));
  ASSERT_TRUE(addsNothing(ledger.onStreamFill(1001, 9001, qty("0.5"), px("101.5"))));
  ASSERT_TRUE(
      adds(ledger.onStreamFill(1001, 9002, qty("0.75"), px("102")), "0.75", "102", "1.25", false));
  EXPECT_EQ(ledger.published(1001), qty("1.25"));

  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(1)), order));
  EXPECT_TRUE(isOrder(ledger.findByOid(501), order));
  EXPECT_TRUE(isOrder(ledger.find(cloidOf(1), 501), order));
  EXPECT_EQ(ledger.findByOid(501)->filledQuantity, qty("0.125"));

  ledger.complete(1001, Clock::now());
  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(1)), order));
}

// An oid names exactly one order; after a modify a cloid names only the
// newest one. So a bound oid decides.
TEST(HyperliquidOrderLedger, FindPrefersABoundOidOverADisagreeingCloid)
{
  HyperliquidOrderLedger ledger;
  const Order first = makeOrder(1001, "1");
  const Order second = makeOrder(1002, "3", Side::SELL, "250");
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), first));
  ASSERT_TRUE(ledger.registerOrder(cloidOf(2), second));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
  ASSERT_TRUE(ledger.bindOid(cloidOf(2), 502));

  EXPECT_TRUE(isOrder(ledger.find(cloidOf(1), 502), second));
  EXPECT_TRUE(isOrder(ledger.find(cloidOf(2), 501), first));
  EXPECT_TRUE(isOrder(ledger.find(cloidOf(1), 501), first));
  EXPECT_TRUE(isOrder(ledger.find(cloidOf(2), 502), second));
}

TEST(HyperliquidOrderLedger, FindFallsBackToTheCloidWhenTheOidIsUnbound)
{
  HyperliquidOrderLedger ledger;
  const Order first = makeOrder(1001, "1");
  const Order second = makeOrder(1002, "3", Side::SELL, "250");
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), first));
  ASSERT_TRUE(ledger.registerOrder(cloidOf(2), second));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));

  // Bound to nothing at all: the first order already has an oid of its own,
  // so an unknown one is not its; the second has none yet.
  EXPECT_FALSE(ledger.find(cloidOf(1), 999999).has_value());
  EXPECT_TRUE(isOrder(ledger.find(cloidOf(1), 0), first));
  EXPECT_TRUE(isOrder(ledger.find(cloidOf(2), 999999), second));
  // The second order has no oid yet; its own oid-to-be is unbound.
  EXPECT_TRUE(isOrder(ledger.find(cloidOf(2), 502), second));
  EXPECT_TRUE(isOrder(ledger.find(cloidOf(2), 0), second));
  // An unbound oid with an unknown cloid, or none, resolves nothing.
  EXPECT_FALSE(ledger.find(cloidOf(77), 999999).has_value());
  EXPECT_FALSE(ledger.find("", 502).has_value());
}

// The stream can report a fill before the order's answer bound its oid: the
// fill carries both ids and resolves by the cloid, and once the answer binds
// the oid both ids agree.
TEST(HyperliquidOrderLedger, FillReportedBeforeTheOidIsBoundResolvesByCloid)
{
  HyperliquidOrderLedger ledger;
  const Order order = makeOrder(1001, "1");
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), order));

  const auto resolved = ledger.find(cloidOf(1), 501);
  ASSERT_TRUE(isOrder(resolved, order));
  EXPECT_FALSE(ledger.findByOid(501).has_value());
  EXPECT_TRUE(adds(ledger.onStreamFill(resolved->id, 9001, qty("0.25"), px("100")), "0.25", "100",
                   "0.25", false));

  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
  EXPECT_TRUE(isOrder(ledger.find(cloidOf(1), 501), order));
  EXPECT_TRUE(isOrder(ledger.find("", 501), order));
  EXPECT_TRUE(isOrder(ledger.findByOid(501), order));
  // The answer's total then adds only what the stream had not published.
  EXPECT_TRUE(adds(ledger.onInlineTotal(1001, qty("1"), px("100")), "0.75", "100", "1", true));
}

TEST(HyperliquidOrderLedger, FindFallsBackToTheOidWhenTheCloidIsUnknownOrAbsent)
{
  HyperliquidOrderLedger ledger;
  const Order first = makeOrder(1001, "1");
  const Order second = makeOrder(1002, "3");
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), first));
  ASSERT_TRUE(ledger.registerOrder(cloidOf(2), second));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
  ASSERT_TRUE(ledger.bindOid(cloidOf(2), 502));

  EXPECT_TRUE(isOrder(ledger.find(cloidOf(77), 502), second));
  EXPECT_TRUE(isOrder(ledger.find("", 501), first));
  EXPECT_TRUE(isOrder(ledger.find(std::string_view{}, 502), second));
}

TEST(HyperliquidOrderLedger, UnknownLookupsGiveNothing)
{
  HyperliquidOrderLedger ledger;

  EXPECT_FALSE(ledger.findByCloid(cloidOf(1)).has_value());
  EXPECT_FALSE(ledger.findByOid(501).has_value());
  EXPECT_FALSE(ledger.find(cloidOf(1), 501).has_value());
  EXPECT_FALSE(ledger.find("", 0).has_value());

  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1001, "1")));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));

  EXPECT_FALSE(ledger.findByCloid(cloidOf(2)).has_value());
  EXPECT_FALSE(ledger.findByCloid("").has_value());
  EXPECT_FALSE(ledger.findByOid(502).has_value());
  EXPECT_FALSE(ledger.find(cloidOf(2), 502).has_value());
  EXPECT_FALSE(ledger.find("", 502).has_value());
  // The engine's order id is not the venue's.
  EXPECT_FALSE(ledger.findByOid(1001).has_value());
}

// An order whose venue id has not been heard yet has no venue id: it must not
// answer to the zero an unbound entry carries.
TEST(HyperliquidOrderLedger, UnboundOrderIsNotFoundUnderOidZero)
{
  HyperliquidOrderLedger ledger;
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1001, "1")));

  EXPECT_FALSE(ledger.findByOid(0).has_value());
  EXPECT_FALSE(ledger.find("", 0).has_value());
  EXPECT_FALSE(ledger.find(cloidOf(2), 0).has_value());
}

TEST(HyperliquidOrderLedger, DuplicateCloidIsRefusedAndTheFirstRegistrationStands)
{
  HyperliquidOrderLedger ledger;
  const Order first = makeOrder(1001, "1", Side::BUY, "100");
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), first));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
  ASSERT_TRUE(
      adds(ledger.onInlineTotal(1001, qty("0.25"), px("100")), "0.25", "100", "0.25", false));

  const Order intruder = makeOrder(1002, "9", Side::SELL, "777");
  EXPECT_FALSE(ledger.registerOrder(cloidOf(1), intruder));

  EXPECT_EQ(ledger.size(), 1u);
  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(1)), first));
  EXPECT_TRUE(isOrder(ledger.findByOid(501), first));
  EXPECT_EQ(ledger.published(1001), qty("0.25"));

  // The refused order was not registered under its own id either.
  EXPECT_EQ(ledger.published(1002), Quantity{});
  EXPECT_TRUE(addsNothing(ledger.onInlineTotal(1002, qty("1"), px("777"))));
  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1002, 1, qty("1"), px("777"))));

  // And the first one still counts from where it was.
  EXPECT_TRUE(adds(ledger.onInlineTotal(1001, qty("1"), px("100")), "0.75", "100", "1", true));
}

TEST(HyperliquidOrderLedger, DuplicateOrderIdIsRefusedAndTheFirstRegistrationStands)
{
  HyperliquidOrderLedger ledger;
  const Order first = makeOrder(1001, "1", Side::BUY, "100");
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), first));
  ASSERT_TRUE(
      adds(ledger.onStreamFill(1001, 41, qty("0.25"), px("100")), "0.25", "100", "0.25", false));

  Order intruder = makeOrder(1001, "9", Side::SELL, "777");
  EXPECT_FALSE(ledger.registerOrder(cloidOf(2), intruder));

  EXPECT_EQ(ledger.size(), 1u);
  EXPECT_FALSE(ledger.findByCloid(cloidOf(2)).has_value());
  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(1)), first));
  EXPECT_EQ(ledger.published(1001), qty("0.25"));

  // Binding through the refused cloid reaches nothing.
  EXPECT_FALSE(ledger.bindOid(cloidOf(2), 502));
  EXPECT_FALSE(ledger.findByOid(502).has_value());

  // The first registration kept its quantity (complete at 1, not at 9) and
  // its trade ids.
  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1001, 41, qty("0.25"), px("100"))));
  EXPECT_TRUE(
      adds(ledger.onStreamFill(1001, 42, qty("0.75"), px("101")), "0.75", "101", "1", true));
}

TEST(HyperliquidOrderLedger, BindOidForUnknownCloidIsRefused)
{
  HyperliquidOrderLedger ledger;
  EXPECT_FALSE(ledger.bindOid(cloidOf(1), 501));

  EXPECT_EQ(ledger.size(), 0u);
  EXPECT_FALSE(ledger.findByOid(501).has_value());
  EXPECT_FALSE(ledger.findByCloid(cloidOf(1)).has_value());

  const Order order = makeOrder(1001, "1");
  ASSERT_TRUE(ledger.registerOrder(cloidOf(2), order));
  EXPECT_FALSE(ledger.bindOid(cloidOf(1), 501));
  EXPECT_FALSE(ledger.bindOid("", 501));
  EXPECT_FALSE(ledger.findByOid(501).has_value());
  EXPECT_EQ(ledger.size(), 1u);

  // The refused calls left nothing behind that would block the real one.
  EXPECT_TRUE(ledger.bindOid(cloidOf(2), 501));
  EXPECT_TRUE(isOrder(ledger.findByOid(501), order));
}

TEST(HyperliquidOrderLedger, CloidTextIsCopied)
{
  HyperliquidOrderLedger ledger;
  const Order order = makeOrder(1001, "1");
  {
    std::string scratch = cloidOf(1);
    ASSERT_TRUE(ledger.registerOrder(scratch, order));
    ASSERT_TRUE(ledger.bindOid(scratch, 501));
    std::fill(scratch.begin(), scratch.end(), 'z');
  }

  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(1)), order));
  EXPECT_TRUE(isOrder(ledger.findByOid(501), order));
  EXPECT_FALSE(ledger.findByCloid(std::string(cloidOf(1).size(), 'z')).has_value());
}

TEST(HyperliquidOrderLedger, InlineTotalPublishesTheTotalAtAvgPx)
{
  HyperliquidOrderLedger ledger;
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1001, "1")));

  EXPECT_TRUE(adds(ledger.onInlineTotal(1001, qty("0.3"), px("100")), "0.3", "100", "0.3", false));
  EXPECT_EQ(ledger.published(1001), qty("0.3"));
}

// With nothing published before, the price that makes the totals agree is
// avgPx itself. A price recovered by dividing the truncated notional back by
// the size is one digit short for these inputs (0.3 * 100.00000001 loses its
// last digit), and that is not the venue's price.
TEST(HyperliquidOrderLedger, FirstInlineTotalCarriesAvgPxToTheLastDigit)
{
  HyperliquidOrderLedger ledger;
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1001, "1")));
  ASSERT_TRUE(ledger.registerOrder(cloidOf(2), makeOrder(1002, "1")));
  ASSERT_TRUE(ledger.registerOrder(cloidOf(3), makeOrder(1003, "1")));

  EXPECT_TRUE(adds(ledger.onInlineTotal(1001, qty("0.3"), px("100.00000001")), "0.3",
                   "100.00000001", "0.3", false));
  EXPECT_TRUE(adds(ledger.onInlineTotal(1002, qty("0.00007"), px("64123.45678901")), "0.00007",
                   "64123.45678901", "0.00007", false));
  EXPECT_TRUE(adds(ledger.onInlineTotal(1003, qty("0.00000003"), px("0.00012345")), "0.00000003",
                   "0.00012345", "0.00000003", false));
}

TEST(HyperliquidOrderLedger, LargerInlineTotalPublishesOnlyTheDifference)
{
  HyperliquidOrderLedger ledger;
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1001, "1")));

  ASSERT_TRUE(adds(ledger.onInlineTotal(1001, qty("0.3"), px("100")), "0.3", "100", "0.3", false));
  EXPECT_TRUE(adds(ledger.onInlineTotal(1001, qty("0.7"), px("100")), "0.4", "100", "0.7", false));
  EXPECT_EQ(ledger.published(1001), qty("0.7"));
}

// 0.3 went out at 100. A total of 0.7 averaging 104 is a notional of 72.8, so
// the 0.4 it adds carries 42.8: a price of 107, not 104.
TEST(HyperliquidOrderLedger, LargerInlineTotalAtAnotherAverageIsPricedToAgree)
{
  HyperliquidOrderLedger ledger;
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1001, "1")));

  ASSERT_TRUE(adds(ledger.onInlineTotal(1001, qty("0.3"), px("100")), "0.3", "100", "0.3", false));
  EXPECT_TRUE(adds(ledger.onInlineTotal(1001, qty("0.7"), px("104")), "0.4", "107", "0.7", false));
  // 1.0 averaging 105.2 is 105.2; 72.8 is out; the last 0.3 carries 32.4.
  EXPECT_TRUE(adds(ledger.onInlineTotal(1001, qty("1"), px("105.2")), "0.3", "108", "1", true));
  EXPECT_EQ(ledger.published(1001), qty("1"));
}

TEST(HyperliquidOrderLedger, RepeatedOrSmallerInlineTotalAddsNothing)
{
  HyperliquidOrderLedger ledger;
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1001, "1")));
  ASSERT_TRUE(adds(ledger.onInlineTotal(1001, qty("0.6"), px("100")), "0.6", "100", "0.6", false));

  EXPECT_TRUE(addsNothing(ledger.onInlineTotal(1001, qty("0.6"), px("100"))));
  EXPECT_TRUE(addsNothing(ledger.onInlineTotal(1001, qty("0.6"), px("123"))));
  EXPECT_TRUE(addsNothing(ledger.onInlineTotal(1001, qty("0.59999999"), px("100"))));
  EXPECT_TRUE(addsNothing(ledger.onInlineTotal(1001, qty("0.2"), px("100"))));
  EXPECT_EQ(ledger.published(1001), qty("0.6"));

  // Nothing above moved the mark or the notional: one more digit of size is
  // one more digit published, and 1.0 at 100 leaves 0.4 at 100.
  EXPECT_TRUE(adds(ledger.onInlineTotal(1001, qty("1"), px("100")), "0.4", "100", "1", true));
}

TEST(HyperliquidOrderLedger, InlineIsCompleteExactlyWhenCumulativeReachesTheOrderQuantity)
{
  HyperliquidOrderLedger ledger;
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1001, "1")));
  ASSERT_TRUE(ledger.registerOrder(cloidOf(2), makeOrder(1002, "1")));
  ASSERT_TRUE(ledger.registerOrder(cloidOf(3), makeOrder(1003, "0.5")));

  EXPECT_TRUE(adds(ledger.onInlineTotal(1001, qty("0.99999999"), px("100")), "0.99999999", "100",
                   "0.99999999", false));
  EXPECT_TRUE(
      adds(ledger.onInlineTotal(1001, qty("1"), px("100")), "0.00000001", "100", "1", true));

  EXPECT_TRUE(adds(ledger.onInlineTotal(1002, qty("1"), px("100")), "1", "100", "1", true));

  // Past the order's quantity is still "reached".
  EXPECT_TRUE(
      adds(ledger.onInlineTotal(1003, qty("0.75"), px("100")), "0.75", "100", "0.75", true));
}

TEST(HyperliquidOrderLedger, InlineRejectsNonPositiveSizeOrPrice)
{
  HyperliquidOrderLedger ledger;
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1001, "1")));

  EXPECT_TRUE(addsNothing(ledger.onInlineTotal(1001, qty("0"), px("100"))));
  EXPECT_TRUE(addsNothing(ledger.onInlineTotal(1001, qty("-0.5"), px("100"))));
  EXPECT_TRUE(addsNothing(ledger.onInlineTotal(1001, qty("0.5"), px("0"))));
  EXPECT_TRUE(addsNothing(ledger.onInlineTotal(1001, qty("0.5"), px("-100"))));
  EXPECT_TRUE(addsNothing(ledger.onInlineTotal(1001, qty("-0.5"), px("-100"))));
  EXPECT_EQ(ledger.published(1001), Quantity{});

  // The rejected answers left no mark.
  EXPECT_TRUE(adds(ledger.onInlineTotal(1001, qty("0.5"), px("100")), "0.5", "100", "0.5", false));

  // Nor do they after something was published.
  EXPECT_TRUE(addsNothing(ledger.onInlineTotal(1001, qty("1"), px("0"))));
  EXPECT_TRUE(addsNothing(ledger.onInlineTotal(1001, qty("1"), px("-1"))));
  EXPECT_EQ(ledger.published(1001), qty("0.5"));
  EXPECT_TRUE(adds(ledger.onInlineTotal(1001, qty("1"), px("100")), "0.5", "100", "1", true));
}

TEST(HyperliquidOrderLedger, InlineForUnknownOrderAddsNothing)
{
  HyperliquidOrderLedger ledger;
  EXPECT_TRUE(addsNothing(ledger.onInlineTotal(1001, qty("1"), px("100"))));
  EXPECT_EQ(ledger.published(1001), Quantity{});
  EXPECT_EQ(ledger.size(), 0u);

  // An answer heard before registration is not remembered.
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1001, "1")));
  EXPECT_EQ(ledger.published(1001), Quantity{});
  EXPECT_TRUE(addsNothing(ledger.onInlineTotal(1002, qty("1"), px("100"))));
  EXPECT_TRUE(adds(ledger.onInlineTotal(1001, qty("1"), px("100")), "1", "100", "1", true));
}

TEST(HyperliquidOrderLedger, StreamFillsAddTheirSizeAtTheirOwnPrice)
{
  HyperliquidOrderLedger ledger;
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1001, "1")));

  EXPECT_TRUE(
      adds(ledger.onStreamFill(1001, 9001, qty("0.25"), px("100")), "0.25", "100", "0.25", false));
  EXPECT_EQ(ledger.published(1001), qty("0.25"));

  // Same size, another trade: a second execution, not a repeat.
  EXPECT_TRUE(
      adds(ledger.onStreamFill(1001, 9002, qty("0.25"), px("100")), "0.25", "100", "0.5", false));
  EXPECT_EQ(ledger.published(1001), qty("0.5"));

  EXPECT_TRUE(adds(ledger.onStreamFill(1001, 9003, qty("0.125"), px("101.5")), "0.125", "101.5",
                   "0.625", false));
  EXPECT_TRUE(adds(ledger.onStreamFill(1001, 9004, qty("0.375"), px("99.25")), "0.375", "99.25",
                   "1", true));
  EXPECT_EQ(ledger.published(1001), qty("1"));
}

TEST(HyperliquidOrderLedger, RepeatedTradeIdAddsNothing)
{
  HyperliquidOrderLedger ledger;
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1001, "1")));

  ASSERT_TRUE(
      adds(ledger.onStreamFill(1001, 9001, qty("0.25"), px("100")), "0.25", "100", "0.25", false));
  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1001, 9001, qty("0.25"), px("100"))));
  EXPECT_EQ(ledger.published(1001), qty("0.25"));

  ASSERT_TRUE(
      adds(ledger.onStreamFill(1001, 9002, qty("0.25"), px("101")), "0.25", "101", "0.5", false));

  // The snapshot after a resubscribe, twice over.
  for (int replay = 0; replay < 2; ++replay)
  {
    EXPECT_TRUE(addsNothing(ledger.onStreamFill(1001, 9001, qty("0.25"), px("100"))));
    EXPECT_TRUE(addsNothing(ledger.onStreamFill(1001, 9002, qty("0.25"), px("101"))));
  }
  // The trade id decides, not what came with it.
  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1001, 9001, qty("0.4"), px("150"))));
  EXPECT_EQ(ledger.published(1001), qty("0.5"));

  // The repeats did not advance the stream's own total: the next real fill
  // is published whole.
  EXPECT_TRUE(
      adds(ledger.onStreamFill(1001, 9003, qty("0.5"), px("102")), "0.5", "102", "1", true));
  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1001, 9003, qty("0.5"), px("102"))));
  EXPECT_EQ(ledger.published(1001), qty("1"));
}

// A trade id is remembered per order. The venue derives it from the two
// order ids of a trade, so both legs of a self-trade carry the same one.
TEST(HyperliquidOrderLedger, SameTradeIdOnTwoOrdersCountsForEach)
{
  HyperliquidOrderLedger ledger;
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1001, "1", Side::BUY)));
  ASSERT_TRUE(ledger.registerOrder(cloidOf(2), makeOrder(1002, "1", Side::SELL)));

  EXPECT_TRUE(
      adds(ledger.onStreamFill(1001, 9001, qty("0.5"), px("100")), "0.5", "100", "0.5", false));
  EXPECT_TRUE(
      adds(ledger.onStreamFill(1002, 9001, qty("0.5"), px("100")), "0.5", "100", "0.5", false));
  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1001, 9001, qty("0.5"), px("100"))));
  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1002, 9001, qty("0.5"), px("100"))));
  EXPECT_EQ(ledger.published(1001), qty("0.5"));
  EXPECT_EQ(ledger.published(1002), qty("0.5"));
}

TEST(HyperliquidOrderLedger, StreamRejectsNonPositiveSizeOrPrice)
{
  HyperliquidOrderLedger ledger;
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1001, "1")));

  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1001, 9001, qty("0"), px("100"))));
  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1001, 9002, qty("-0.25"), px("100"))));
  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1001, 9003, qty("0.25"), px("0"))));
  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1001, 9004, qty("0.25"), px("-100"))));
  EXPECT_EQ(ledger.published(1001), Quantity{});

  // A rejected report is not a fill: it neither moved the stream's total nor
  // used up its trade id.
  EXPECT_TRUE(
      adds(ledger.onStreamFill(1001, 9003, qty("0.25"), px("100")), "0.25", "100", "0.25", false));
  EXPECT_TRUE(
      adds(ledger.onStreamFill(1001, 9002, qty("0.75"), px("101")), "0.75", "101", "1", true));
  EXPECT_EQ(ledger.published(1001), qty("1"));
}

TEST(HyperliquidOrderLedger, StreamForUnknownOrderAddsNothing)
{
  HyperliquidOrderLedger ledger;
  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1001, 9001, qty("0.5"), px("100"))));
  EXPECT_EQ(ledger.published(1001), Quantity{});
  EXPECT_EQ(ledger.size(), 0u);

  // Nothing was remembered for the id: once registered, the same trade id
  // is a first sight.
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1001, "1")));
  EXPECT_TRUE(
      adds(ledger.onStreamFill(1001, 9001, qty("0.5"), px("100")), "0.5", "100", "0.5", false));
}

TEST(HyperliquidOrderLedger, StreamIsCompleteOnceCumulativeReachesTheOrderQuantity)
{
  HyperliquidOrderLedger ledger;
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1001, "1")));

  EXPECT_TRUE(adds(ledger.onStreamFill(1001, 1, qty("0.99999999"), px("100")), "0.99999999", "100",
                   "0.99999999", false));
  EXPECT_TRUE(adds(ledger.onStreamFill(1001, 2, qty("0.00000001"), px("100")), "0.00000001", "100",
                   "1", true));
  // A fill past the order's quantity still reports what it adds.
  EXPECT_TRUE(adds(ledger.onStreamFill(1001, 3, qty("0.5"), px("100")), "0.5", "100", "1.5", true));
  EXPECT_EQ(ledger.published(1001), qty("1.5"));
}

TEST(HyperliquidOrderLedger, StreamReplayOfAnInlineFillAddsNothing)
{
  HyperliquidOrderLedger ledger;
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1001, "1")));

  ASSERT_TRUE(adds(ledger.onInlineTotal(1001, qty("1"), px("100")), "1", "100", "1", true));

  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1001, 9001, qty("1"), px("100"))));
  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1001, 9001, qty("1"), px("100"))));
  EXPECT_EQ(ledger.published(1001), qty("1"));
}

TEST(HyperliquidOrderLedger, StreamReplayOfSeveralInlineFillsAddsNothing)
{
  HyperliquidOrderLedger ledger;
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1001, "2")));

  // 0.2 at 100, 0.3 at 102, 0.5 at 103: 102.1 in all.
  ASSERT_TRUE(adds(ledger.onInlineTotal(1001, qty("1"), px("102.1")), "1", "102.1", "1", false));

  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1001, 9001, qty("0.2"), px("100"))));
  EXPECT_EQ(ledger.published(1001), qty("1"));
  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1001, 9002, qty("0.3"), px("102"))));
  EXPECT_EQ(ledger.published(1001), qty("1"));
  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1001, 9003, qty("0.5"), px("103"))));
  EXPECT_EQ(ledger.published(1001), qty("1"));

  // The snapshot after a resubscribe.
  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1001, 9001, qty("0.2"), px("100"))));
  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1001, 9002, qty("0.3"), px("102"))));
  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1001, 9003, qty("0.5"), px("103"))));
  EXPECT_TRUE(addsNothing(ledger.onInlineTotal(1001, qty("1"), px("102.1"))));
  EXPECT_EQ(ledger.published(1001), qty("1"));

  // What rests and fills later is the stream's alone, and is whole.
  EXPECT_TRUE(
      adds(ledger.onStreamFill(1001, 9004, qty("0.4"), px("104")), "0.4", "104", "1.4", false));
  EXPECT_TRUE(
      adds(ledger.onStreamFill(1001, 9005, qty("0.6"), px("105")), "0.6", "105", "2", true));
  EXPECT_EQ(ledger.published(1001), qty("2"));
}

// 0.4 at 100 is out (40). The answer says 1.0 averaging 103 (103): the 0.6 it
// adds carries 63, a price of 105.
TEST(HyperliquidOrderLedger, InlineAfterStreamPublishesTheRemainderAtTheAgreeingPrice)
{
  HyperliquidOrderLedger ledger;
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1001, "1")));

  ASSERT_TRUE(
      adds(ledger.onStreamFill(1001, 9001, qty("0.4"), px("100")), "0.4", "100", "0.4", false));
  EXPECT_TRUE(adds(ledger.onInlineTotal(1001, qty("1"), px("103")), "0.6", "105", "1", true));
  EXPECT_EQ(ledger.published(1001), qty("1"));

  // The stream then reports the fill the answer had counted, and replays.
  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1001, 9002, qty("0.6"), px("105"))));
  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1001, 9001, qty("0.4"), px("100"))));
  EXPECT_TRUE(addsNothing(ledger.onInlineTotal(1001, qty("1"), px("103"))));
  EXPECT_EQ(ledger.published(1001), qty("1"));
}

// Three stream fills (0.1 at 99, 0.2 at 100, 0.3 at 101: 60.2 out), then an
// answer of 1.0 averaging 100.6: the 0.4 it adds carries 40.4, a price of 101.
TEST(HyperliquidOrderLedger, InlineAfterSeveralStreamFillsAgreesWithAllOfThem)
{
  HyperliquidOrderLedger ledger;
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1001, "1")));

  ASSERT_TRUE(adds(ledger.onStreamFill(1001, 1, qty("0.1"), px("99")), "0.1", "99", "0.1", false));
  ASSERT_TRUE(
      adds(ledger.onStreamFill(1001, 2, qty("0.2"), px("100")), "0.2", "100", "0.3", false));
  ASSERT_TRUE(
      adds(ledger.onStreamFill(1001, 3, qty("0.3"), px("101")), "0.3", "101", "0.6", false));

  EXPECT_TRUE(adds(ledger.onInlineTotal(1001, qty("1"), px("100.6")), "0.4", "101", "1", true));
}

TEST(HyperliquidOrderLedger, InlineTotalTheStreamAlreadyCoveredAddsNothing)
{
  HyperliquidOrderLedger ledger;
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1001, "2")));

  ASSERT_TRUE(
      adds(ledger.onStreamFill(1001, 9001, qty("0.4"), px("100")), "0.4", "100", "0.4", false));
  ASSERT_TRUE(
      adds(ledger.onStreamFill(1001, 9002, qty("0.6"), px("105")), "0.6", "105", "1", false));

  EXPECT_TRUE(addsNothing(ledger.onInlineTotal(1001, qty("1"), px("103"))));
  EXPECT_TRUE(addsNothing(ledger.onInlineTotal(1001, qty("0.4"), px("100"))));
  EXPECT_EQ(ledger.published(1001), qty("1"));

  // The stream ran ahead of the answer: a later fill is still whole.
  EXPECT_TRUE(adds(ledger.onStreamFill(1001, 9003, qty("1"), px("106")), "1", "106", "2", true));
}

TEST(HyperliquidOrderLedger, StreamFillThenInlineCoveringItAndTheNextThenBothOnTheStream)
{
  HyperliquidOrderLedger ledger;
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1001, "2")));

  // A on the stream.
  ASSERT_TRUE(
      adds(ledger.onStreamFill(1001, 9001, qty("0.4"), px("100")), "0.4", "100", "0.4", false));
  // The answer counts A and B (0.6 at 105).
  ASSERT_TRUE(adds(ledger.onInlineTotal(1001, qty("1"), px("103")), "0.6", "105", "1", false));
  // B on the stream: counted.
  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1001, 9002, qty("0.6"), px("105"))));
  EXPECT_EQ(ledger.published(1001), qty("1"));
  // C on the stream: new.
  EXPECT_TRUE(
      adds(ledger.onStreamFill(1001, 9003, qty("0.5"), px("106")), "0.5", "106", "1.5", false));
  EXPECT_EQ(ledger.published(1001), qty("1.5"));

  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1001, 9001, qty("0.4"), px("100"))));
  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1001, 9002, qty("0.6"), px("105"))));
  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1001, 9003, qty("0.5"), px("106"))));
  EXPECT_TRUE(addsNothing(ledger.onInlineTotal(1001, qty("1"), px("103"))));
  EXPECT_EQ(ledger.published(1001), qty("1.5"));
}

// Why the stream must report every fill: a fill the answer counted and the
// stream never reports holds back that much of every later fill. The order
// filled A (0.5 at 100), B (0.3 at 100) and C (0.4 at 108); the answer
// counted A.
TEST(HyperliquidOrderLedger, CountedFillTheStreamNeverReportsHoldsBackLaterFills)
{
  // The stream as the header requires it: A, then B and C.
  {
    HyperliquidOrderLedger ledger;
    ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1001, "1.2")));
    ASSERT_TRUE(
        adds(ledger.onInlineTotal(1001, qty("0.5"), px("100")), "0.5", "100", "0.5", false));
    EXPECT_TRUE(addsNothing(ledger.onStreamFill(1001, 1, qty("0.5"), px("100"))));
    EXPECT_TRUE(
        adds(ledger.onStreamFill(1001, 2, qty("0.3"), px("100")), "0.3", "100", "0.8", false));
    EXPECT_TRUE(
        adds(ledger.onStreamFill(1001, 3, qty("0.4"), px("108")), "0.4", "108", "1.2", true));
    EXPECT_EQ(ledger.published(1001), qty("1.2"));
  }

  // A stream that lost A: B stays under the 0.5 published, C takes the
  // stream's total to 0.7 and only 0.2 of it goes out. 0.7 is published for
  // 1.2 filled, short by A's 0.5, and the order never reports complete.
  {
    HyperliquidOrderLedger ledger;
    ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1001, "1.2")));
    ASSERT_TRUE(
        adds(ledger.onInlineTotal(1001, qty("0.5"), px("100")), "0.5", "100", "0.5", false));
    EXPECT_TRUE(addsNothing(ledger.onStreamFill(1001, 2, qty("0.3"), px("100"))));
    EXPECT_TRUE(
        adds(ledger.onStreamFill(1001, 3, qty("0.4"), px("108")), "0.2", "108", "0.7", false));
    EXPECT_EQ(ledger.published(1001), qty("0.7"));
  }
}

// The stream's total at the published mark exactly is "at or below": nothing.
TEST(HyperliquidOrderLedger, StreamRunningTotalEqualToPublishedAddsNothing)
{
  HyperliquidOrderLedger ledger;
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1001, "1")));

  ASSERT_TRUE(adds(ledger.onInlineTotal(1001, qty("0.5"), px("100")), "0.5", "100", "0.5", false));
  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1001, 1, qty("0.2"), px("100"))));
  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1001, 2, qty("0.3"), px("100"))));
  EXPECT_EQ(ledger.published(1001), qty("0.5"));
  EXPECT_TRUE(adds(ledger.onStreamFill(1001, 3, qty("0.00000001"), px("100")), "0.00000001", "100",
                   "0.50000001", false));
}

// 0.5 at 200 is out (100). An answer of 1.0 averaging 90 (90) would need the
// other 0.5 to carry -10.
TEST(HyperliquidOrderLedger, NegativeAgreeingPriceFallsBackToAvgPx)
{
  HyperliquidOrderLedger ledger;
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1001, "1")));

  ASSERT_TRUE(
      adds(ledger.onStreamFill(1001, 1, qty("0.5"), px("200")), "0.5", "200", "0.5", false));
  EXPECT_TRUE(adds(ledger.onInlineTotal(1001, qty("1"), px("90")), "0.5", "90", "1", true));
  EXPECT_EQ(ledger.published(1001), qty("1"));
}

// 100 is out, the answer's notional is 100: the other 0.5 would be free.
TEST(HyperliquidOrderLedger, ZeroAgreeingPriceFallsBackToAvgPx)
{
  HyperliquidOrderLedger ledger;
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1001, "1")));

  ASSERT_TRUE(
      adds(ledger.onStreamFill(1001, 1, qty("0.5"), px("200")), "0.5", "200", "0.5", false));
  EXPECT_TRUE(adds(ledger.onInlineTotal(1001, qty("1"), px("100")), "0.5", "100", "1", true));
}

// 100 is out, the answer's notional is 100.5: the other 0.5 carries 0.5, a
// price of 1. Far from avgPx, but positive, so it is the price.
TEST(HyperliquidOrderLedger, SmallPositiveAgreeingPriceIsUsed)
{
  HyperliquidOrderLedger ledger;
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1001, "1")));
  ASSERT_TRUE(ledger.registerOrder(cloidOf(2), makeOrder(1002, "1")));

  ASSERT_TRUE(
      adds(ledger.onStreamFill(1001, 1, qty("0.5"), px("200")), "0.5", "200", "0.5", false));
  EXPECT_TRUE(adds(ledger.onInlineTotal(1001, qty("1"), px("100.5")), "0.5", "1", "1", true));

  // And one digit above nothing: 0.5 carrying 0.00000001 is a price of
  // 0.00000002.
  ASSERT_TRUE(
      adds(ledger.onStreamFill(1002, 1, qty("0.5"), px("200")), "0.5", "200", "0.5", false));
  EXPECT_TRUE(adds(ledger.onInlineTotal(1002, qty("1"), px("100.00000001")), "0.5", "0.00000002",
                   "1", true));
}

// After the fallback the notional out is what was published (0.5 at 200 and
// 0.5 at 90: 145), not the answer's 90. A later total of 2.0 averaging 95
// (190) leaves 1.0 carrying 45.
TEST(HyperliquidOrderLedger, NotionalAfterTheFallbackIsWhatWasPublished)
{
  HyperliquidOrderLedger ledger;
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1001, "2")));

  ASSERT_TRUE(
      adds(ledger.onStreamFill(1001, 1, qty("0.5"), px("200")), "0.5", "200", "0.5", false));
  ASSERT_TRUE(adds(ledger.onInlineTotal(1001, qty("1"), px("90")), "0.5", "90", "1", false));
  EXPECT_TRUE(adds(ledger.onInlineTotal(1001, qty("2"), px("95")), "1", "45", "2", true));
}

namespace
{

constexpr int64_t kVolumeUnit = 100'000'000;

struct TrueFill
{
  uint64_t tid{0};
  Quantity sz{};
  Price px{};
};

struct Step
{
  bool inlineTotal{false};
  // A fill's index on the stream; the number of fills an answer counts.
  size_t index{0};
};

// Quantity raw times price raw: the notional with nothing rounded away. The
// generators below keep every sum of these inside int64.
int64_t exactNotional(Quantity q, Price p) { return checkedMulI64(q.raw(), p.raw()); }

// A model of one order checked against the ledger. Quantities are exact; a
// stream increment's price is the fill's. After an answer, everything
// published averages avgPx to a few units of the notional's last digit per
// increment, since the ledger keeps its notional as a truncated Volume.
class Shadow
{
 public:
  Shadow(HyperliquidOrderLedger& ledger, const Order& order) : _ledger(ledger), _order(order) {}

  void stream(const TrueFill& fill)
  {
    const auto got = _ledger.onStreamFill(_order.id, fill.tid, fill.sz, fill.px);

    int64_t expected = 0;
    if (_tids.insert(fill.tid).second)
    {
      _streamRaw += fill.sz.raw();
      expected = std::max<int64_t>(0, _streamRaw - _publishedRaw);
    }
    if (checkQuantity(got, expected))
    {
      EXPECT_EQ(got->price.raw(), fill.px.raw());
      _notional += exactNotional(got->qty, got->price);
    }
    checkPublished();
  }

  void inlineTotal(Quantity total, Price avgPx)
  {
    const int64_t before = _publishedRaw;
    const int incrementsBefore = _increments;
    const auto got = _ledger.onInlineTotal(_order.id, total, avgPx);

    const int64_t expected = std::max<int64_t>(0, total.raw() - before);
    if (checkQuantity(got, expected))
    {
      if (before == 0)
      {
        EXPECT_EQ(got->price.raw(), avgPx.raw()) << "nothing was published before";
      }
      const int64_t target = exactNotional(total, avgPx);
      const int64_t gap = target - _notional;
      const int64_t slack = (2 * incrementsBefore + 2) * kVolumeUnit + total.raw();
      const int64_t carried = exactNotional(got->qty, got->price);
      const int64_t off = _notional + carried - target;
      const bool agrees = off >= -(slack + expected) && off <= slack + expected;
      const bool isAvgPx = got->price == avgPx;
      if (gap > slack + expected)
      {
        EXPECT_TRUE(agrees) << "published notional is off the answer's by " << off
                            << " (1e-16 units), price raw " << got->price.raw() << ", avgPx raw "
                            << avgPx.raw();
      }
      else if (gap < -slack)
      {
        EXPECT_TRUE(isAvgPx) << "no positive price agrees, expected avgPx raw " << avgPx.raw()
                             << ", got " << got->price.raw();
      }
      else
      {
        EXPECT_TRUE(agrees || isAvgPx) << "price raw " << got->price.raw();
      }
      _notional += carried;
    }
    checkPublished();
  }

  int64_t publishedRaw() const { return _publishedRaw; }
  int64_t summedRaw() const { return _summedRaw; }
  int64_t notional() const { return _notional; }
  int increments() const { return _increments; }
  int completeIncrements() const { return _completeIncrements; }
  bool lastIncrementWasComplete() const { return _lastComplete; }

 private:
  // True when an increment was expected and came, with the model advanced.
  bool checkQuantity(const std::optional<Increment>& got, int64_t expected)
  {
    if (expected == 0)
    {
      EXPECT_TRUE(addsNothing(got));
      return false;
    }
    EXPECT_TRUE(got.has_value()) << "expected an increment of raw " << expected;
    if (!got)
    {
      return false;
    }
    EXPECT_GT(got->qty.raw(), 0);
    EXPECT_GT(got->price.raw(), 0);
    EXPECT_EQ(got->qty.raw(), expected);
    _publishedRaw += expected;
    _summedRaw += got->qty.raw();
    ++_increments;
    EXPECT_EQ(got->cumulative.raw(), _publishedRaw);
    _lastComplete = _publishedRaw >= _order.quantity.raw();
    EXPECT_EQ(got->complete, _lastComplete);
    if (got->complete)
    {
      ++_completeIncrements;
    }
    return true;
  }

  void checkPublished() { EXPECT_EQ(_ledger.published(_order.id).raw(), _publishedRaw); }

  HyperliquidOrderLedger& _ledger;
  Order _order;
  std::unordered_set<uint64_t> _tids;
  int64_t _publishedRaw{0};
  int64_t _streamRaw{0};
  int64_t _summedRaw{0};
  int64_t _notional{0};
  int _increments{0};
  int _completeIncrements{0};
  bool _lastComplete{false};
};

struct Scenario
{
  std::vector<TrueFill> fills;
  std::vector<int64_t> prefixQtyRaw;    // [k]: the first k fills
  std::vector<int64_t> prefixNotional;  // [k]: exact
  std::vector<Step> steps;
};

// rng() % n and not a distribution: the sequence is then the same on every
// standard library.
uint64_t pick(std::mt19937_64& rng, uint64_t lo, uint64_t hi) { return lo + rng() % (hi - lo + 1); }

// At most 8 fills of at most 0.5 at under 110: every notional sum stays
// under 4e8 * 1.1e10, inside int64.
Scenario makeScenario(std::mt19937_64& rng, bool streamInFillOrder)
{
  Scenario s;
  const size_t n = pick(rng, 1, 8);
  const bool coarse = pick(rng, 0, 1) == 0;

  std::unordered_set<uint64_t> usedTids;
  s.prefixQtyRaw.push_back(0);
  s.prefixNotional.push_back(0);
  for (size_t i = 0; i < n; ++i)
  {
    TrueFill f;
    do
    {
      f.tid = rng() >> 14;
    } while (!usedTids.insert(f.tid).second);
    if (coarse)
    {
      // Hundredths, a handful of prices: equal sizes and equal prices occur.
      f.sz = Quantity::fromRaw(static_cast<int64_t>(pick(rng, 1, 50)) * 1'000'000);
      f.px = Price::fromRaw(static_cast<int64_t>(pick(rng, 198, 202)) * 50'000'000);
    }
    else
    {
      f.sz = Quantity::fromRaw(static_cast<int64_t>(pick(rng, 1, 50'000)) * 1'000);
      f.px = Price::fromRaw(static_cast<int64_t>(pick(rng, 9'000'000'000ULL, 10'999'999'999ULL)));
    }
    s.fills.push_back(f);
    s.prefixQtyRaw.push_back(s.prefixQtyRaw.back() + f.sz.raw());
    s.prefixNotional.push_back(s.prefixNotional.back() + exactNotional(f.sz, f.px));
  }

  std::vector<size_t> order(n);
  for (size_t i = 0; i < n; ++i)
  {
    order[i] = i;
  }
  if (!streamInFillOrder)
  {
    for (size_t i = n; i > 1; --i)
    {
      std::swap(order[i - 1], order[pick(rng, 0, i - 1)]);
    }
  }
  for (size_t i : order)
  {
    s.steps.push_back({false, i});
  }

  // Repeats. In fill order a repeat is a replay: it follows the report it
  // repeats. In random order it lands anywhere.
  const size_t repeats = pick(rng, 0, 2 * n);
  for (size_t r = 0; r < repeats; ++r)
  {
    const size_t at = pick(rng, 1, s.steps.size());
    const size_t which =
        streamInFillOrder ? s.steps[pick(rng, 0, at - 1)].index : pick(rng, 0, n - 1);
    s.steps.insert(s.steps.begin() + static_cast<std::ptrdiff_t>(at), Step{false, which});
  }

  const size_t answers = pick(rng, 0, 3);
  for (size_t a = 0; a < answers; ++a)
  {
    const size_t at = pick(rng, 0, s.steps.size());
    s.steps.insert(s.steps.begin() + static_cast<std::ptrdiff_t>(at), Step{true, pick(rng, 1, n)});
  }
  return s;
}

// The venue's average for the first k fills, cut to the price's last digit.
Price averageOfPrefix(const Scenario& s, size_t k)
{
  return Price::fromRaw(s.prefixNotional[k] / s.prefixQtyRaw[k]);
}

void runScenario(const Scenario& s, bool checkTrueNotional)
{
  HyperliquidOrderLedger ledger;
  Order order = makeOrder(4242, "1");
  order.quantity = Quantity::fromRaw(s.prefixQtyRaw.back());
  ASSERT_TRUE(ledger.registerOrder(cloidOf(4242), order));

  Shadow shadow(ledger, order);
  for (size_t i = 0; i < s.steps.size(); ++i)
  {
    SCOPED_TRACE("step " + std::to_string(i));
    const Step& step = s.steps[i];
    if (step.inlineTotal)
    {
      shadow.inlineTotal(Quantity::fromRaw(s.prefixQtyRaw[step.index]),
                         averageOfPrefix(s, step.index));
    }
    else
    {
      shadow.stream(s.fills[step.index]);
    }
    if (::testing::Test::HasFailure())
    {
      return;
    }
  }

  const int64_t totalRaw = s.prefixQtyRaw.back();
  EXPECT_EQ(shadow.summedRaw(), totalRaw);
  EXPECT_EQ(shadow.publishedRaw(), totalRaw);
  EXPECT_EQ(ledger.published(order.id).raw(), totalRaw);
  EXPECT_EQ(shadow.completeIncrements(), 1);
  EXPECT_TRUE(shadow.lastIncrementWasComplete());

  if (checkTrueNotional)
  {
    const int64_t off = shadow.notional() - s.prefixNotional.back();
    const int64_t room = (2 * shadow.increments() + 2) * kVolumeUnit + 3 * totalRaw;
    EXPECT_LE(off, room);
    EXPECT_GE(off, -room);
  }
}

}  // namespace

// The stream in any order, with repeats, and answers that count the first k
// fills arriving at any point. The stream keeps fills in order; the sum does
// not depend on it. Each trade id is delivered at least once, so the
// quantities published sum to what the order filled, exactly.
TEST(HyperliquidOrderLedgerSumRule, PublishedQuantitiesSumToTheFilledTotalInAnyOrder)
{
  std::mt19937_64 rng(0x48594c4544474552ULL);
  for (int run = 0; run < 600; ++run)
  {
    SCOPED_TRACE("run " + std::to_string(run));
    runScenario(makeScenario(rng, false), false);
    if (::testing::Test::HasFailure())
    {
      return;
    }
  }
}

// The stream as the venue sends it: fills in the order they happened, with
// replays of earlier ones. Here every increment is a whole fill at its price
// or an answer's remainder, so the notional published is the notional
// filled, to a few units of its last digit per increment.
TEST(HyperliquidOrderLedgerSumRule, PublishedNotionalIsTheFilledNotionalWhenTheStreamIsInFillOrder)
{
  std::mt19937_64 rng(0x4f52444552533031ULL);
  for (int run = 0; run < 600; ++run)
  {
    SCOPED_TRACE("run " + std::to_string(run));
    runScenario(makeScenario(rng, true), true);
    if (::testing::Test::HasFailure())
    {
      return;
    }
  }
}

TEST(HyperliquidOrderLedger, CompletedOrderStaysResolvableAndKeepsDeduplicating)
{
  HyperliquidOrderLedger ledger;
  const Order order = makeOrder(1001, "1");
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), order));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
  ASSERT_TRUE(adds(ledger.onInlineTotal(1001, qty("1"), px("102")), "1", "102", "1", true));

  ledger.complete(1001, Clock::now());

  EXPECT_EQ(ledger.size(), 1u);
  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(1)), order));
  EXPECT_TRUE(isOrder(ledger.findByOid(501), order));
  EXPECT_TRUE(isOrder(ledger.find(cloidOf(1), 501), order));
  EXPECT_EQ(ledger.published(1001), qty("1"));

  // The stream's report of what the answer counted arrives after the order
  // finished.
  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1001, 9001, qty("0.4"), px("100"))));
  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1001, 9002, qty("0.6"), px("103.33333333"))));
  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1001, 9001, qty("0.4"), px("100"))));
  EXPECT_TRUE(addsNothing(ledger.onInlineTotal(1001, qty("1"), px("102"))));
  EXPECT_EQ(ledger.published(1001), qty("1"));

  // A finished order is still registered.
  EXPECT_FALSE(ledger.registerOrder(cloidOf(1), makeOrder(1002, "1")));
  EXPECT_FALSE(ledger.registerOrder(cloidOf(2), makeOrder(1001, "1")));
  EXPECT_EQ(ledger.size(), 1u);
}

// A cancelled order's last fill can be reported after the cancel: the entry
// is kept for exactly that, and the fill counts.
TEST(HyperliquidOrderLedger, FillReportedAfterCompletionStillCounts)
{
  HyperliquidOrderLedger ledger;
  const auto t0 = Clock::now();
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1001, "1")));
  ASSERT_TRUE(adds(ledger.onInlineTotal(1001, qty("0.4"), px("100")), "0.4", "100", "0.4", false));

  ledger.complete(1001, t0);

  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1001, 9001, qty("0.4"), px("100"))));
  EXPECT_TRUE(
      adds(ledger.onStreamFill(1001, 9002, qty("0.1"), px("101")), "0.1", "101", "0.5", false));
  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1001, 9002, qty("0.1"), px("101"))));
  EXPECT_EQ(ledger.published(1001), qty("0.5"));

  // And the other way round: the stream first, the answer after the order
  // finished.
  ASSERT_TRUE(ledger.registerOrder(cloidOf(2), makeOrder(1002, "1")));
  ASSERT_TRUE(
      adds(ledger.onStreamFill(1002, 9001, qty("0.4"), px("100")), "0.4", "100", "0.4", false));
  ledger.complete(1002, t0 + seconds{1});
  EXPECT_TRUE(adds(ledger.onInlineTotal(1002, qty("1"), px("103")), "0.6", "105", "1", true));
}

// A retention of a minute. Each eviction runs at a completion, against the
// time it is given; the checks stay clear of the exact boundary.
TEST(HyperliquidOrderLedger, FinishedOrderIsKeptForTheRetentionAndForgottenAfterIt)
{
  HyperliquidOrderLedger ledger(seconds{60}, 1000);
  const auto t0 = Clock::now();
  std::vector<Order> orders;
  for (uint64_t i = 1; i <= 5; ++i)
  {
    orders.push_back(makeOrder(1000 + i, "1"));
    ASSERT_TRUE(ledger.registerOrder(cloidOf(i), orders.back()));
    ASSERT_TRUE(ledger.bindOid(cloidOf(i), 500 + i));
  }
  ASSERT_TRUE(adds(ledger.onInlineTotal(1001, qty("0.5"), px("100")), "0.5", "100", "0.5", false));
  ASSERT_TRUE(
      adds(ledger.onStreamFill(1002, 9002, qty("0.25"), px("100")), "0.25", "100", "0.25", false));

  ledger.complete(1001, t0);
  ledger.complete(1002, t0 + seconds{20});
  // 59 s after the first finished: inside the retention, nothing goes.
  ledger.complete(1003, t0 + seconds{59});

  EXPECT_EQ(ledger.size(), 5u);
  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(1)), orders[0]));
  EXPECT_TRUE(isOrder(ledger.findByOid(501), orders[0]));
  EXPECT_EQ(ledger.published(1001), qty("0.5"));
  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1001, 9001, qty("0.5"), px("100"))));

  // 61 s after: the first is gone. The second (41 s) and third (2 s) stay.
  ledger.complete(1004, t0 + seconds{61});

  EXPECT_EQ(ledger.size(), 4u);
  EXPECT_FALSE(ledger.findByCloid(cloidOf(1)).has_value());
  EXPECT_FALSE(ledger.findByOid(501).has_value());
  EXPECT_FALSE(ledger.find(cloidOf(1), 501).has_value());
  EXPECT_FALSE(ledger.find("", 501).has_value());
  EXPECT_EQ(ledger.published(1001), Quantity{});
  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1001, 9009, qty("0.25"), px("100"))));
  EXPECT_TRUE(addsNothing(ledger.onInlineTotal(1001, qty("1"), px("100"))));
  EXPECT_FALSE(ledger.bindOid(cloidOf(1), 601));
  EXPECT_FALSE(ledger.findByOid(601).has_value());
  EXPECT_EQ(ledger.size(), 4u);

  for (uint64_t i = 2; i <= 5; ++i)
  {
    EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(i)), orders[i - 1])) << i;
    EXPECT_TRUE(isOrder(ledger.findByOid(500 + i), orders[i - 1])) << i;
  }
  EXPECT_EQ(ledger.published(1002), qty("0.25"));
  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1002, 9002, qty("0.25"), px("100"))));

  // Everything past the retention goes in one eviction: at 200 s the
  // second, third and fourth all do, and the order finishing then stays.
  ledger.complete(1005, t0 + seconds{200});

  EXPECT_EQ(ledger.size(), 1u);
  for (uint64_t i = 2; i <= 4; ++i)
  {
    EXPECT_FALSE(ledger.findByCloid(cloidOf(i)).has_value()) << i;
    EXPECT_FALSE(ledger.findByOid(500 + i).has_value()) << i;
    EXPECT_EQ(ledger.published(1000 + i), Quantity{}) << i;
  }
  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(5)), orders[4]));
  EXPECT_TRUE(isOrder(ledger.findByOid(505), orders[4]));
}

// The retention is what protects an order whose fills are still to come: a
// burst of cancels after it, however long, does not push it out.
TEST(HyperliquidOrderLedger, BurstOfCompletionsInsideTheRetentionPushesNothingOut)
{
  constexpr int kBurst = 5000;
  HyperliquidOrderLedger ledger(seconds{3600}, 100'000);
  const auto t0 = Clock::now();

  const Order order = makeOrder(1, "1");
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), order));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
  ASSERT_TRUE(adds(ledger.onInlineTotal(1, qty("0.4"), px("100")), "0.4", "100", "0.4", false));
  ledger.complete(1, t0);

  for (int i = 0; i < kBurst; ++i)
  {
    const OrderId id = 10'000 + static_cast<OrderId>(i);
    ASSERT_TRUE(ledger.registerOrder(cloidOf(id), makeOrder(id, "1")));
    ledger.complete(id, t0 + milliseconds{10 * (i + 1)});
  }

  EXPECT_EQ(ledger.size(), 1u + kBurst);
  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(1)), order));
  EXPECT_TRUE(isOrder(ledger.findByOid(501), order));
  EXPECT_TRUE(ledger.findByCloid(cloidOf(10'000)).has_value());
  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1, 9001, qty("0.4"), px("100"))));
  EXPECT_TRUE(
      adds(ledger.onStreamFill(1, 9002, qty("0.1"), px("101")), "0.1", "101", "0.5", false));
}

// Past maxFinished the longest finished go, inside the retention.
TEST(HyperliquidOrderLedger, PastTheHardBoundTheLongestFinishedGo)
{
  HyperliquidOrderLedger ledger(hours{24}, 3);
  const auto t0 = Clock::now();
  std::vector<Order> orders;
  for (uint64_t i = 1; i <= 5; ++i)
  {
    orders.push_back(makeOrder(1000 + i, "1"));
    ASSERT_TRUE(ledger.registerOrder(cloidOf(i), orders.back()));
    ASSERT_TRUE(ledger.bindOid(cloidOf(i), 500 + i));
  }
  ASSERT_TRUE(adds(ledger.onInlineTotal(1001, qty("0.5"), px("100")), "0.5", "100", "0.5", false));
  ASSERT_TRUE(
      adds(ledger.onStreamFill(1002, 9002, qty("0.25"), px("100")), "0.25", "100", "0.25", false));

  ledger.complete(1001, t0);
  ledger.complete(1002, t0 + seconds{1});
  ledger.complete(1003, t0 + seconds{2});

  // Three finished, a bound of three: all kept.
  EXPECT_EQ(ledger.size(), 5u);
  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(1)), orders[0]));
  EXPECT_EQ(ledger.published(1001), qty("0.5"));

  ledger.complete(1004, t0 + seconds{3});

  EXPECT_EQ(ledger.size(), 4u);
  EXPECT_FALSE(ledger.findByCloid(cloidOf(1)).has_value());
  EXPECT_FALSE(ledger.findByOid(501).has_value());
  EXPECT_FALSE(ledger.find(cloidOf(1), 501).has_value());
  EXPECT_EQ(ledger.published(1001), Quantity{});
  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1001, 9001, qty("0.5"), px("100"))));
  for (uint64_t i = 2; i <= 5; ++i)
  {
    EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(i)), orders[i - 1])) << i;
    EXPECT_TRUE(isOrder(ledger.findByOid(500 + i), orders[i - 1])) << i;
  }
  EXPECT_EQ(ledger.published(1002), qty("0.25"));
  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1002, 9002, qty("0.25"), px("100"))));

  ledger.complete(1005, t0 + seconds{4});
  EXPECT_EQ(ledger.size(), 3u);
  EXPECT_FALSE(ledger.findByCloid(cloidOf(2)).has_value());
  EXPECT_FALSE(ledger.findByOid(502).has_value());
  EXPECT_TRUE(ledger.findByCloid(cloidOf(3)).has_value());
}

// An evicted order leaves no mapping behind, under any of its oids: the oids
// can be bound again, and an engine id registered again under a new cloid is
// not reached through the old cloid.
TEST(HyperliquidOrderLedger, EvictionReleasesTheCloidAndEveryOid)
{
  HyperliquidOrderLedger ledger(seconds{60}, 1000);
  const auto t0 = Clock::now();
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1001, "1")));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 601));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 701));
  ASSERT_TRUE(adds(ledger.onInlineTotal(1001, qty("1"), px("100")), "1", "100", "1", true));
  const Order live = makeOrder(1002, "1");
  ASSERT_TRUE(ledger.registerOrder(cloidOf(2), live));
  ASSERT_TRUE(ledger.registerOrder(cloidOf(3), makeOrder(1003, "1")));

  ledger.complete(1001, t0);
  ledger.complete(1003, t0 + seconds{61});

  EXPECT_EQ(ledger.size(), 2u);
  for (uint64_t oid : {501u, 601u, 701u})
  {
    EXPECT_FALSE(ledger.findByOid(oid).has_value()) << oid;
    EXPECT_FALSE(ledger.find("", oid).has_value()) << oid;
  }

  EXPECT_TRUE(ledger.bindOid(cloidOf(2), 601));
  EXPECT_TRUE(ledger.bindOid(cloidOf(2), 701));
  EXPECT_TRUE(isOrder(ledger.findByOid(601), live));
  EXPECT_TRUE(isOrder(ledger.findByOid(701), live));
  EXPECT_FALSE(ledger.findByOid(501).has_value());

  const Order again = makeOrder(1001, "3", Side::SELL, "90");
  ASSERT_TRUE(ledger.registerOrder(cloidOf(9), again));
  EXPECT_FALSE(ledger.findByCloid(cloidOf(1)).has_value());
  EXPECT_FALSE(ledger.find(cloidOf(1), 0).has_value());
  EXPECT_FALSE(ledger.findByOid(501).has_value());
  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(9)), again));
  EXPECT_EQ(ledger.published(1001), Quantity{});
  EXPECT_TRUE(adds(ledger.onInlineTotal(1001, qty("1"), px("90")), "1", "90", "1", false));
}

TEST(HyperliquidOrderLedger, CompletingAgainNeitherCountsTwiceNorRestartsTheClock)
{
  const auto t0 = Clock::now();

  // Against the bound: an order saying it finished six times is one
  // finished order, and saying so again does not make it the newest.
  {
    HyperliquidOrderLedger ledger(hours{24}, 2);
    std::vector<Order> orders;
    for (uint64_t i = 1; i <= 3; ++i)
    {
      orders.push_back(makeOrder(1000 + i, "1"));
      ASSERT_TRUE(ledger.registerOrder(cloidOf(i), orders.back()));
    }
    ASSERT_TRUE(adds(ledger.onInlineTotal(1001, qty("1"), px("100")), "1", "100", "1", true));

    for (int i = 0; i < 6; ++i)
    {
      ledger.complete(1001, t0 + seconds{i});
    }
    EXPECT_EQ(ledger.size(), 3u);
    EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(1)), orders[0]));
    EXPECT_EQ(ledger.published(1001), qty("1"));

    for (int i = 0; i < 6; ++i)
    {
      ledger.complete(1002, t0 + seconds{10 + i});
    }
    EXPECT_EQ(ledger.size(), 3u);
    EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(1)), orders[0]));
    EXPECT_TRUE(addsNothing(ledger.onStreamFill(1001, 9001, qty("1"), px("100"))));

    ledger.complete(1001, t0 + seconds{20});
    ledger.complete(1003, t0 + seconds{21});
    EXPECT_EQ(ledger.size(), 2u);
    EXPECT_FALSE(ledger.findByCloid(cloidOf(1)).has_value());
    EXPECT_EQ(ledger.published(1001), Quantity{});
    EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(2)), orders[1]));
    EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(3)), orders[2]));
  }

  // Against the retention: the clock started at the first call. Restarted
  // at 50 s, the order would be 20 s old at 70 s and kept.
  {
    HyperliquidOrderLedger ledger(seconds{60}, 1000);
    ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(2001, "1")));
    ASSERT_TRUE(ledger.registerOrder(cloidOf(2), makeOrder(2002, "1")));

    ledger.complete(2001, t0);
    ledger.complete(2001, t0 + seconds{50});
    EXPECT_EQ(ledger.size(), 2u);
    ledger.complete(2002, t0 + seconds{70});

    EXPECT_EQ(ledger.size(), 1u);
    EXPECT_FALSE(ledger.findByCloid(cloidOf(1)).has_value());
    EXPECT_TRUE(ledger.findByCloid(cloidOf(2)).has_value());
  }

  // A repeated call is still a call to complete(), and eviction runs in it:
  // at 65 s the first order (finished at 0 s) goes, the second (10 s) stays.
  {
    HyperliquidOrderLedger ledger(seconds{60}, 1000);
    ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(3001, "1")));
    ASSERT_TRUE(ledger.registerOrder(cloidOf(2), makeOrder(3002, "1")));

    ledger.complete(3001, t0);
    ledger.complete(3002, t0 + seconds{10});
    ledger.complete(3002, t0 + seconds{65});

    EXPECT_EQ(ledger.size(), 1u);
    EXPECT_FALSE(ledger.findByCloid(cloidOf(1)).has_value());
    EXPECT_TRUE(ledger.findByCloid(cloidOf(2)).has_value());
  }
}

TEST(HyperliquidOrderLedger, CompletingAnUnknownOrderChangesNothing)
{
  HyperliquidOrderLedger ledger(hours{24}, 2);
  const auto t0 = Clock::now();
  const Order order = makeOrder(1001, "1");
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), order));
  ASSERT_TRUE(adds(ledger.onInlineTotal(1001, qty("0.5"), px("100")), "0.5", "100", "0.5", false));
  ledger.complete(1001, t0);

  for (OrderId unknown = 2000; unknown < 2010; ++unknown)
  {
    ledger.complete(unknown, t0 + seconds{1});
  }

  EXPECT_EQ(ledger.size(), 1u);
  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(1)), order));
  EXPECT_EQ(ledger.published(1001), qty("0.5"));
  EXPECT_EQ(ledger.published(2000), Quantity{});

  // An id completed before it was registered is registered live.
  ASSERT_TRUE(ledger.registerOrder(cloidOf(2), makeOrder(2000, "1")));
  EXPECT_TRUE(adds(ledger.onInlineTotal(2000, qty("1"), px("100")), "1", "100", "1", true));
  EXPECT_EQ(ledger.size(), 2u);
  ASSERT_TRUE(ledger.registerOrder(cloidOf(3), makeOrder(3000, "1")));
  ASSERT_TRUE(ledger.registerOrder(cloidOf(4), makeOrder(4000, "1")));
  ledger.complete(3000, t0 + seconds{2});
  ledger.complete(4000, t0 + seconds{3});
  EXPECT_EQ(ledger.size(), 3u);
  EXPECT_TRUE(ledger.findByCloid(cloidOf(2)).has_value());
}

// Live orders are never evicted, by age or by the bound: these two were
// registered long before everything else finished, past the retention.
TEST(HyperliquidOrderLedger, LiveOrdersAreNeverEvicted)
{
  constexpr size_t kBound = 4;
  HyperliquidOrderLedger ledger(seconds{60}, kBound);
  const auto t0 = Clock::now();

  const Order early = makeOrder(1, "2");
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), early));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
  ASSERT_TRUE(
      adds(ledger.onStreamFill(1, 9001, qty("0.5"), px("100")), "0.5", "100", "0.5", false));

  const Order mid = makeOrder(2, "2");
  size_t live = 1;
  for (uint64_t i = 0; i < 200; ++i)
  {
    if (i == 100)
    {
      ASSERT_TRUE(ledger.registerOrder(cloidOf(2), mid));
      ASSERT_TRUE(ledger.bindOid(cloidOf(2), 502));
      ASSERT_TRUE(
          adds(ledger.onInlineTotal(2, qty("0.75"), px("100")), "0.75", "100", "0.75", false));
      live = 2;
    }
    const OrderId id = 10'000 + i;
    ASSERT_TRUE(ledger.registerOrder(cloidOf(id), makeOrder(id, "1")));
    ASSERT_TRUE(ledger.bindOid(cloidOf(id), 20'000 + i));
    ASSERT_TRUE(adds(ledger.onStreamFill(id, 9001, qty("1"), px("100")), "1", "100", "1", true));
    ledger.complete(id, t0 + seconds{static_cast<int64_t>(i)});
    ASSERT_EQ(ledger.size(), live + std::min<size_t>(i + 1, kBound)) << i;
  }

  EXPECT_EQ(ledger.size(), 2u + kBound);

  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(1)), early));
  EXPECT_TRUE(isOrder(ledger.findByOid(501), early));
  EXPECT_EQ(ledger.published(1), qty("0.5"));
  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1, 9001, qty("0.5"), px("100"))));
  EXPECT_TRUE(adds(ledger.onStreamFill(1, 9002, qty("0.5"), px("101")), "0.5", "101", "1", false));

  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(2)), mid));
  EXPECT_TRUE(isOrder(ledger.findByOid(502), mid));
  EXPECT_EQ(ledger.published(2), qty("0.75"));
  EXPECT_TRUE(addsNothing(ledger.onStreamFill(2, 9001, qty("0.75"), px("100"))));

  // Of the finished ones the last kBound are left, by both ids.
  for (uint64_t i = 0; i < 200; ++i)
  {
    const OrderId id = 10'000 + i;
    const bool kept = i >= 200 - kBound;
    EXPECT_EQ(ledger.findByCloid(cloidOf(id)).has_value(), kept) << i;
    EXPECT_EQ(ledger.findByOid(20'000 + i).has_value(), kept) << i;
    EXPECT_EQ(ledger.published(id), kept ? qty("1") : Quantity{}) << i;
  }

  // A day later the finished ones have all expired; the live ones have not.
  ASSERT_TRUE(ledger.registerOrder(cloidOf(3), makeOrder(3, "1")));
  ledger.complete(3, t0 + hours{24});
  EXPECT_EQ(ledger.size(), 3u);
  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(1)), early));
  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(2)), mid));
  EXPECT_TRUE(ledger.findByCloid(cloidOf(3)).has_value());
}

// Orders finish in another order than they were registered: the bound goes
// by completion.
TEST(HyperliquidOrderLedger, HardBoundIsOrderedByCompletionNotRegistration)
{
  HyperliquidOrderLedger ledger(hours{24}, 2);
  const auto t0 = Clock::now();
  for (uint64_t i = 1; i <= 4; ++i)
  {
    ASSERT_TRUE(ledger.registerOrder(cloidOf(i), makeOrder(1000 + i, "1")));
  }

  ledger.complete(1003, t0);
  ledger.complete(1001, t0 + seconds{1});
  ledger.complete(1004, t0 + seconds{2});

  EXPECT_FALSE(ledger.findByCloid(cloidOf(3)).has_value());
  EXPECT_TRUE(ledger.findByCloid(cloidOf(1)).has_value());
  EXPECT_TRUE(ledger.findByCloid(cloidOf(4)).has_value());
  EXPECT_TRUE(ledger.findByCloid(cloidOf(2)).has_value());
  EXPECT_EQ(ledger.size(), 3u);
}

// A bound of none: a finished order goes at once, retention or not.
TEST(HyperliquidOrderLedger, MaxFinishedOfZeroForgetsAFinishedOrderAtOnce)
{
  HyperliquidOrderLedger ledger(hours{24}, 0);
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1001, "1")));
  ASSERT_TRUE(ledger.registerOrder(cloidOf(2), makeOrder(1002, "1")));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
  ASSERT_TRUE(adds(ledger.onInlineTotal(1001, qty("1"), px("100")), "1", "100", "1", true));

  ledger.complete(1001, Clock::now());

  EXPECT_EQ(ledger.size(), 1u);
  EXPECT_FALSE(ledger.findByCloid(cloidOf(1)).has_value());
  EXPECT_FALSE(ledger.findByOid(501).has_value());
  EXPECT_EQ(ledger.published(1001), Quantity{});
  EXPECT_TRUE(ledger.findByCloid(cloidOf(2)).has_value());
}

TEST(HyperliquidOrderLedger, ReplaceHandsTheCloidToTheReplacementAndKeepsTheOldOidsOnTheOld)
{
  HyperliquidOrderLedger ledger;
  const Order old = makeOrder(1001, "1", Side::BUY, "100");
  const Order other = makeOrder(1003, "1");
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), old));
  ASSERT_TRUE(ledger.registerOrder(cloidOf(2), other));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 511));
  ASSERT_TRUE(
      adds(ledger.onInlineTotal(1001, qty("0.25"), px("100")), "0.25", "100", "0.25", false));

  const Order replacement = makeOrder(1002, "0.75", Side::BUY, "101");
  ASSERT_TRUE(ledger.replaceOrder(cloidOf(1), replacement, Clock::now()));

  EXPECT_EQ(ledger.size(), 3u);
  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(1)), replacement));
  for (uint64_t oid : {501u, 511u})
  {
    EXPECT_TRUE(isOrder(ledger.findByOid(oid), old)) << oid;
    EXPECT_TRUE(isOrder(ledger.find(cloidOf(1), oid), old)) << oid;
    EXPECT_TRUE(isOrder(ledger.find("", oid), old)) << oid;
  }
  // Without a bound oid the cloid speaks, and it names the replacement.
  EXPECT_TRUE(isOrder(ledger.find(cloidOf(1), 0), replacement));
  EXPECT_TRUE(isOrder(ledger.find(cloidOf(1), 601), replacement));
  EXPECT_FALSE(ledger.findByOid(601).has_value());

  EXPECT_EQ(ledger.published(1001), qty("0.25"));
  EXPECT_EQ(ledger.published(1002), Quantity{});
  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(2)), other));

  // Still registered, both of them: neither id nor the cloid can be taken.
  EXPECT_FALSE(ledger.registerOrder(cloidOf(1), makeOrder(1004, "1")));
  EXPECT_FALSE(ledger.registerOrder(cloidOf(3), makeOrder(1001, "1")));
  EXPECT_FALSE(ledger.registerOrder(cloidOf(3), makeOrder(1002, "1")));
  EXPECT_EQ(ledger.size(), 3u);
}

TEST(HyperliquidOrderLedger, ReplacementCountsFromZero)
{
  HyperliquidOrderLedger ledger;
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1001, "1", Side::BUY, "100")));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
  ASSERT_TRUE(
      adds(ledger.onStreamFill(1001, 9001, qty("0.4"), px("100")), "0.4", "100", "0.4", false));

  ASSERT_TRUE(
      ledger.replaceOrder(cloidOf(1), makeOrder(1002, "0.6", Side::BUY, "101"), Clock::now()));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 601));

  // The venue's totals for the new order start again: what the old one
  // filled is not taken off the replacement's first total.
  EXPECT_TRUE(adds(ledger.onInlineTotal(1002, qty("0.3"), px("101")), "0.3", "101", "0.3", false));
  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1002, 9101, qty("0.3"), px("101"))));
  EXPECT_TRUE(
      adds(ledger.onStreamFill(1002, 9102, qty("0.3"), px("101.5")), "0.3", "101.5", "0.6", true));
  EXPECT_EQ(ledger.published(1002), qty("0.6"));
  EXPECT_EQ(ledger.published(1001), qty("0.4"));
}

TEST(HyperliquidOrderLedger, FillsAfterAReplaceGoToTheOrderTheirOidNames)
{
  HyperliquidOrderLedger ledger;
  const Order old = makeOrder(1001, "1", Side::BUY, "100");
  const Order replacement = makeOrder(1002, "1", Side::BUY, "101");
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), old));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
  ASSERT_TRUE(
      adds(ledger.onStreamFill(1001, 9001, qty("0.2"), px("100")), "0.2", "100", "0.2", false));
  ASSERT_TRUE(ledger.replaceOrder(cloidOf(1), replacement, Clock::now()));

  // A late fill of the old order: the stream names its old oid and the cloid.
  const auto late = ledger.find(cloidOf(1), 501);
  ASSERT_TRUE(isOrder(late, old));
  EXPECT_TRUE(
      adds(ledger.onStreamFill(late->id, 9002, qty("0.1"), px("100")), "0.1", "100", "0.3", false));

  // A fill of the replacement before its oid is bound resolves by the cloid.
  const auto early = ledger.find(cloidOf(1), 601);
  ASSERT_TRUE(isOrder(early, replacement));
  EXPECT_TRUE(adds(ledger.onStreamFill(early->id, 9101, qty("0.25"), px("101")), "0.25", "101",
                   "0.25", false));

  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 601));
  EXPECT_TRUE(isOrder(ledger.findByOid(601), replacement));
  EXPECT_TRUE(isOrder(ledger.find(cloidOf(1), 601), replacement));
  EXPECT_TRUE(isOrder(ledger.find("", 601), replacement));
  EXPECT_TRUE(isOrder(ledger.find(cloidOf(1), 501), old));

  const auto next = ledger.find(cloidOf(1), 601);
  ASSERT_TRUE(isOrder(next, replacement));
  EXPECT_TRUE(adds(ledger.onStreamFill(next->id, 9102, qty("0.25"), px("102")), "0.25", "102",
                   "0.5", false));

  // The old oid stays with the old order: the cloid, which now names the
  // replacement, cannot take it over.
  EXPECT_FALSE(ledger.bindOid(cloidOf(1), 501));
  EXPECT_TRUE(isOrder(ledger.findByOid(501), old));
  EXPECT_TRUE(ledger.bindOid(cloidOf(1), 601));

  EXPECT_EQ(ledger.published(1001), qty("0.3"));
  EXPECT_EQ(ledger.published(1002), qty("0.5"));
}

TEST(HyperliquidOrderLedger, ModifyingAReplacementAgainChainsTheOrders)
{
  HyperliquidOrderLedger ledger;
  const Order first = makeOrder(1001, "1", Side::BUY, "100");
  const Order second = makeOrder(1002, "1", Side::BUY, "101");
  const Order third = makeOrder(1003, "1", Side::BUY, "102");
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), first));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
  ASSERT_TRUE(ledger.replaceOrder(cloidOf(1), second, Clock::now()));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 601));
  ASSERT_TRUE(ledger.replaceOrder(cloidOf(1), third, Clock::now()));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 701));

  EXPECT_EQ(ledger.size(), 3u);
  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(1)), third));
  EXPECT_TRUE(isOrder(ledger.find(cloidOf(1), 501), first));
  EXPECT_TRUE(isOrder(ledger.find(cloidOf(1), 601), second));
  EXPECT_TRUE(isOrder(ledger.find(cloidOf(1), 701), third));
  EXPECT_TRUE(isOrder(ledger.find(cloidOf(1), 0), third));
}

TEST(HyperliquidOrderLedger, ReplaceOfAnUnknownCloidIsRefusedAndChangesNothing)
{
  // A bound of none: an order completed by mistake would go at once.
  HyperliquidOrderLedger ledger(hours{24}, 0);
  const Order order = makeOrder(1001, "1");
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), order));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));

  EXPECT_FALSE(ledger.replaceOrder(cloidOf(2), makeOrder(1002, "1"), Clock::now()));
  EXPECT_FALSE(ledger.replaceOrder("", makeOrder(1002, "1"), Clock::now()));

  EXPECT_EQ(ledger.size(), 1u);
  EXPECT_FALSE(ledger.findByCloid(cloidOf(2)).has_value());
  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(1)), order));
  EXPECT_TRUE(isOrder(ledger.findByOid(501), order));
  // The refused replacement was not registered under its id.
  EXPECT_EQ(ledger.published(1002), Quantity{});
  EXPECT_TRUE(addsNothing(ledger.onInlineTotal(1002, qty("1"), px("100"))));
  // And it left nothing behind: the id can still be registered.
  EXPECT_TRUE(ledger.registerOrder(cloidOf(2), makeOrder(1002, "1")));
}

TEST(HyperliquidOrderLedger, ReplaceWithTheEngineIdOfAnotherOrderIsRefusedAndChangesNothing)
{
  HyperliquidOrderLedger ledger(hours{24}, 0);
  const Order order = makeOrder(1001, "1", Side::BUY, "100");
  const Order other = makeOrder(1002, "2", Side::SELL, "200");
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), order));
  ASSERT_TRUE(ledger.registerOrder(cloidOf(2), other));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
  ASSERT_TRUE(
      adds(ledger.onInlineTotal(1001, qty("0.25"), px("100")), "0.25", "100", "0.25", false));

  EXPECT_FALSE(
      ledger.replaceOrder(cloidOf(1), makeOrder(1002, "5", Side::BUY, "90"), Clock::now()));

  EXPECT_EQ(ledger.size(), 2u);
  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(1)), order));
  EXPECT_TRUE(isOrder(ledger.find(cloidOf(1), 0), order));
  EXPECT_TRUE(isOrder(ledger.findByOid(501), order));
  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(2)), other));
  EXPECT_EQ(ledger.published(1001), qty("0.25"));
  EXPECT_EQ(ledger.published(1002), Quantity{});
  // Not completed: with a bound of none a completed order would be gone.
  EXPECT_TRUE(adds(ledger.onInlineTotal(1001, qty("1"), px("100")), "0.75", "100", "1", true));
  // The other order kept its quantity.
  EXPECT_TRUE(adds(ledger.onInlineTotal(1002, qty("2"), px("200")), "2", "200", "2", true));
}

// The replaced order is a finished order like any other: it is kept for the
// retention after the replace and then forgotten, and forgetting it touches
// nothing of the replacement, which shares its cloid.
TEST(HyperliquidOrderLedger, ReplacedOrderIsRetainedAndEvictedLikeAnyFinishedOrder)
{
  HyperliquidOrderLedger ledger(seconds{60}, 1000);
  const auto t0 = Clock::now();
  const Order old = makeOrder(1001, "1");
  const Order replacement = makeOrder(1002, "1");
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), old));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
  ASSERT_TRUE(adds(ledger.onInlineTotal(1001, qty("0.5"), px("100")), "0.5", "100", "0.5", false));
  ASSERT_TRUE(ledger.registerOrder(cloidOf(2), makeOrder(2001, "1")));
  ASSERT_TRUE(ledger.registerOrder(cloidOf(3), makeOrder(2002, "1")));

  ASSERT_TRUE(ledger.replaceOrder(cloidOf(1), replacement, t0));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 601));

  ledger.complete(2001, t0 + seconds{59});
  EXPECT_EQ(ledger.size(), 4u);
  EXPECT_TRUE(isOrder(ledger.findByOid(501), old));
  EXPECT_EQ(ledger.published(1001), qty("0.5"));
  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1001, 9001, qty("0.5"), px("100"))));

  ledger.complete(2002, t0 + seconds{61});
  EXPECT_EQ(ledger.size(), 3u);
  EXPECT_FALSE(ledger.findByOid(501).has_value());
  EXPECT_EQ(ledger.published(1001), Quantity{});
  // The replacement keeps the cloid and its oid.
  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(1)), replacement));
  EXPECT_TRUE(isOrder(ledger.findByOid(601), replacement));
  EXPECT_TRUE(isOrder(ledger.find(cloidOf(1), 601), replacement));
  EXPECT_FALSE(ledger.registerOrder(cloidOf(1), makeOrder(1003, "1")));
  // The old order's oid is free again.
  ASSERT_TRUE(ledger.registerOrder(cloidOf(4), makeOrder(1004, "1")));
  EXPECT_TRUE(ledger.bindOid(cloidOf(4), 501));

  // Once the replacement itself finishes and expires, the cloid goes too.
  ledger.complete(1002, t0 + seconds{100});
  ledger.complete(1004, t0 + seconds{200});
  EXPECT_FALSE(ledger.findByCloid(cloidOf(1)).has_value());
  EXPECT_FALSE(ledger.findByOid(601).has_value());
  EXPECT_EQ(ledger.size(), 1u);
  EXPECT_TRUE(ledger.findByCloid(cloidOf(4)).has_value());
}

// After a modify the cloid names the replacement. Once the replaced order is
// forgotten, a late fill under its oid carries the shared cloid; it must not
// fall back to the cloid and count against the replacement, which has an oid
// of its own.
TEST(HyperliquidOrderLedger, ForgottenReplacedOrdersOidDoesNotResolveToTheReplacement)
{
  HyperliquidOrderLedger ledger(seconds{60}, 1000);
  const auto t0 = Clock::now();
  const Order old = makeOrder(1001, "1");
  const Order replacement = makeOrder(1002, "1");
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), old));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
  ASSERT_TRUE(ledger.registerOrder(cloidOf(2), makeOrder(2001, "1")));
  ASSERT_TRUE(ledger.replaceOrder(cloidOf(1), replacement, t0));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 601));
  EXPECT_TRUE(isOrder(ledger.find(cloidOf(1), 501), old));

  ledger.complete(2001, t0 + seconds{61});
  ASSERT_FALSE(ledger.findByOid(501).has_value());

  EXPECT_FALSE(ledger.find(cloidOf(1), 501).has_value());
  EXPECT_FALSE(ledger.find("", 501).has_value());
  EXPECT_TRUE(isOrder(ledger.find(cloidOf(1), 601), replacement));
  EXPECT_TRUE(isOrder(ledger.find(cloidOf(1), 0), replacement));
  EXPECT_EQ(ledger.published(1002), Quantity{});
}

// Before its oid is bound, a replacement answers to any oid under its cloid:
// that is how a fill the stream reports before the modify's oid is heard
// finds it.
TEST(HyperliquidOrderLedger, ReplacementWithoutAnOidYetResolvesByTheCloid)
{
  HyperliquidOrderLedger ledger(seconds{60}, 1000);
  const auto t0 = Clock::now();
  const Order old = makeOrder(1001, "1");
  const Order replacement = makeOrder(1002, "1");
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), old));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
  ASSERT_TRUE(ledger.replaceOrder(cloidOf(1), replacement, t0));

  EXPECT_TRUE(isOrder(ledger.find(cloidOf(1), 501), old));
  EXPECT_TRUE(isOrder(ledger.find(cloidOf(1), 601), replacement));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 601));
  EXPECT_FALSE(ledger.find(cloidOf(1), 701).has_value());
}

// The stream can report the old order's cancel before the modify's answer
// arrives. The old order then already finished, and the replace leaves its
// retention running from that moment.
TEST(HyperliquidOrderLedger, ReplacingAnAlreadyCompletedOrderKeepsItsRetentionClock)
{
  HyperliquidOrderLedger ledger(seconds{60}, 1000);
  const auto t0 = Clock::now();
  const Order old = makeOrder(1001, "1");
  const Order replacement = makeOrder(1002, "1");
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), old));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
  ASSERT_TRUE(ledger.registerOrder(cloidOf(2), makeOrder(2001, "1")));
  ASSERT_TRUE(ledger.registerOrder(cloidOf(3), makeOrder(2002, "1")));

  ledger.complete(1001, t0);
  ASSERT_TRUE(ledger.replaceOrder(cloidOf(1), replacement, t0 + seconds{50}));
  EXPECT_TRUE(isOrder(ledger.findByOid(501), old));
  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(1)), replacement));

  // 59 s after the old order finished: still remembered.
  ledger.complete(2001, t0 + seconds{59});
  EXPECT_TRUE(isOrder(ledger.findByOid(501), old));

  // 61 s after it finished, 11 s after the replace: gone, on its own clock.
  ledger.complete(2002, t0 + seconds{61});
  EXPECT_FALSE(ledger.findByOid(501).has_value());
  EXPECT_EQ(ledger.size(), 3u);
  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(1)), replacement));
}

// Past the hard bound the replaced order goes first, as the longest finished.
TEST(HyperliquidOrderLedger, ReplacedOrderCountsAgainstTheHardBound)
{
  HyperliquidOrderLedger ledger(hours{24}, 2);
  const auto t0 = Clock::now();
  const Order replacement = makeOrder(1002, "1");
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1001, "1")));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
  ASSERT_TRUE(ledger.registerOrder(cloidOf(2), makeOrder(2001, "1")));
  ASSERT_TRUE(ledger.registerOrder(cloidOf(3), makeOrder(2002, "1")));

  ASSERT_TRUE(ledger.replaceOrder(cloidOf(1), replacement, t0));
  ledger.complete(2001, t0 + seconds{1});
  EXPECT_EQ(ledger.size(), 4u);
  EXPECT_TRUE(ledger.findByOid(501).has_value());

  ledger.complete(2002, t0 + seconds{2});
  EXPECT_EQ(ledger.size(), 3u);
  EXPECT_FALSE(ledger.findByOid(501).has_value());
  EXPECT_EQ(ledger.published(1001), Quantity{});
  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(1)), replacement));
  EXPECT_TRUE(ledger.findByCloid(cloidOf(2)).has_value());
  EXPECT_TRUE(ledger.findByCloid(cloidOf(3)).has_value());
}

TEST(HyperliquidOrderLedgerThreads, ConcurrentDoorsPublishEveryFillOnce)
{
  constexpr size_t kBound = 8;
  constexpr size_t kFills = 96;
  constexpr OrderId kOrder = 1;
  constexpr int kChurn = 600;

  std::vector<TrueFill> fills;
  std::vector<int64_t> prefixQtyRaw{0};
  std::vector<int64_t> prefixNotional{0};
  for (size_t i = 0; i < kFills; ++i)
  {
    TrueFill f;
    f.tid = 700'000 + i;
    f.sz = Quantity::fromRaw(static_cast<int64_t>(i % 5 + 1) * 1'000'000);
    f.px = Price::fromRaw(static_cast<int64_t>(100 + i % 7) * 100'000'000);
    fills.push_back(f);
    prefixQtyRaw.push_back(prefixQtyRaw.back() + f.sz.raw());
    prefixNotional.push_back(prefixNotional.back() + exactNotional(f.sz, f.px));
  }
  const int64_t totalRaw = prefixQtyRaw.back();

  HyperliquidOrderLedger ledger(hours{24}, kBound);
  const auto t0 = Clock::now();
  Order order = makeOrder(kOrder, "1");
  order.quantity = Quantity::fromRaw(totalRaw);
  ASSERT_TRUE(ledger.registerOrder(cloidOf(kOrder), order));
  ASSERT_TRUE(ledger.bindOid(cloidOf(kOrder), 501));

  std::atomic<bool> go{false};
  std::atomic<int> wrong{0};
  const auto waitForGo = [&go]
  {
    while (!go.load(std::memory_order_acquire))
    {
      std::this_thread::yield();
    }
  };

  // Four deliveries of the stream, each walking the fills in its own order
  // three times over, so every trade id is offered twelve times.
  constexpr size_t kStrides[] = {1, 5, 7, 11};
  std::vector<std::vector<Increment>> seen(std::size(kStrides) + 1);
  std::vector<std::thread> threads;
  for (size_t t = 0; t < std::size(kStrides); ++t)
  {
    threads.emplace_back(
        [&, t]
        {
          waitForGo();
          for (int round = 0; round < 3; ++round)
          {
            for (size_t j = 0; j < kFills; ++j)
            {
              const TrueFill& f = fills[(t * 24 + j * kStrides[t]) % kFills];
              if (auto inc = ledger.onStreamFill(kOrder, f.tid, f.sz, f.px))
              {
                seen[t].push_back(*inc);
              }
            }
          }
        });
  }

  // The executor's door: totals of the first k fills, up and then down.
  threads.emplace_back(
      [&]
      {
        waitForGo();
        auto& mine = seen[std::size(kStrides)];
        for (int round = 0; round < 3; ++round)
        {
          for (size_t step = 1; step <= kFills; ++step)
          {
            const size_t k = (round == 1) ? kFills + 1 - step : step;
            const Price avgPx = Price::fromRaw(prefixNotional[k] / prefixQtyRaw[k]);
            if (auto inc = ledger.onInlineTotal(kOrder, Quantity::fromRaw(prefixQtyRaw[k]), avgPx))
            {
              mine.push_back(*inc);
            }
          }
        }
      });

  // Other orders come and go, and the bound turns over many times.
  threads.emplace_back(
      [&]
      {
        waitForGo();
        for (int i = 0; i < kChurn; ++i)
        {
          const OrderId id = 1'000'000 + static_cast<OrderId>(i);
          const std::string cloid = cloidOf(id);
          if (!ledger.registerOrder(cloid, makeOrder(id, "0.02")))
          {
            ++wrong;
          }
          if (!ledger.bindOid(cloid, 2'000'000 + static_cast<uint64_t>(i)))
          {
            ++wrong;
          }
          const auto first = ledger.onInlineTotal(id, Quantity::fromRaw(1'000'000), fills[0].px);
          if (!first || first->qty.raw() != 1'000'000 || first->cumulative.raw() != 1'000'000 ||
              first->complete)
          {
            ++wrong;
          }
          // The live order's trade id, on another order: counted by the answer.
          if (ledger.onStreamFill(id, fills[0].tid, Quantity::fromRaw(1'000'000), fills[0].px))
          {
            ++wrong;
          }
          const auto second =
              ledger.onStreamFill(id, fills[1].tid, Quantity::fromRaw(1'000'000), fills[1].px);
          if (!second || second->qty.raw() != 1'000'000 || second->cumulative.raw() != 2'000'000 ||
              !second->complete)
          {
            ++wrong;
          }
          if (!ledger.findByCloid(cloid) ||
              !ledger.findByOid(2'000'000 + static_cast<uint64_t>(i)) ||
              !ledger.find(cloidOf(kOrder), 0) || !ledger.findByOid(501))
          {
            ++wrong;
          }
          ledger.complete(id, t0 + milliseconds{i});
          ledger.complete(id, t0 + milliseconds{i});
          if (ledger.size() > 2 + kBound)
          {
            ++wrong;
          }
        }
      });

  go.store(true, std::memory_order_release);
  for (auto& thread : threads)
  {
    thread.join();
  }

  EXPECT_EQ(wrong.load(), 0);

  std::vector<Increment> all;
  for (const auto& part : seen)
  {
    all.insert(all.end(), part.begin(), part.end());
  }
  std::sort(all.begin(), all.end(),
            [](const Increment& a, const Increment& b)
            {
              return a.cumulative < b.cumulative;
            });

  // Every increment was cut under the lock from the cumulative before it:
  // laid end to end they tile the filled total with no gap and no overlap.
  int64_t reached = 0;
  int64_t summed = 0;
  for (size_t i = 0; i < all.size(); ++i)
  {
    ASSERT_GT(all[i].qty.raw(), 0) << i;
    ASSERT_GT(all[i].price.raw(), 0) << i;
    ASSERT_EQ(all[i].cumulative.raw() - all[i].qty.raw(), reached) << i;
    reached = all[i].cumulative.raw();
    summed += all[i].qty.raw();
    EXPECT_EQ(all[i].complete, reached >= totalRaw) << i;
  }
  ASSERT_FALSE(all.empty());
  EXPECT_EQ(summed, totalRaw);
  EXPECT_EQ(reached, totalRaw);
  EXPECT_EQ(ledger.published(kOrder).raw(), totalRaw);
  EXPECT_TRUE(all.back().complete);

  // The live order outlived the churn; the bound holds the last kBound.
  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(kOrder)), order));
  EXPECT_TRUE(isOrder(ledger.findByOid(501), order));
  EXPECT_EQ(ledger.size(), 1u + kBound);
  for (int i = 0; i < kChurn; ++i)
  {
    const OrderId id = 1'000'000 + static_cast<OrderId>(i);
    const bool kept = i >= kChurn - static_cast<int>(kBound);
    EXPECT_EQ(ledger.findByCloid(cloidOf(id)).has_value(), kept) << i;
    EXPECT_EQ(ledger.published(id).raw(), kept ? 2'000'000 : 0) << i;
  }

  // Everything is out: neither door has anything to add.
  for (const TrueFill& f : fills)
  {
    EXPECT_TRUE(addsNothing(ledger.onStreamFill(kOrder, f.tid, f.sz, f.px)));
  }
  EXPECT_TRUE(addsNothing(ledger.onInlineTotal(kOrder, Quantity::fromRaw(totalRaw), px("103"))));
}

// An empty cloid counts as none given, even when an order was registered
// under it.
TEST(HyperliquidOrderLedger, FindWithAnEmptyCloidGoesByTheOid)
{
  HyperliquidOrderLedger ledger;
  const Order unnamed = makeOrder(1001, "1");
  const Order named = makeOrder(1002, "2");
  ASSERT_TRUE(ledger.registerOrder("", unnamed));
  ASSERT_TRUE(ledger.registerOrder(cloidOf(2), named));
  ASSERT_TRUE(ledger.bindOid(cloidOf(2), 502));

  EXPECT_TRUE(isOrder(ledger.find("", 502), named));
  EXPECT_FALSE(ledger.find("", 999).has_value());
}

// A fill refused for a size that is not positive is not a fill: its trade id
// is not spent, so the real report under that id still counts.
TEST(HyperliquidOrderLedger, RefusedStreamFillDoesNotSpendItsTradeId)
{
  HyperliquidOrderLedger ledger;
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1001, "2")));

  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1001, 77, qty("0"), px("100"))));
  EXPECT_TRUE(addsNothing(ledger.onStreamFill(1001, 78, qty("1"), px("0"))));
  EXPECT_TRUE(adds(ledger.onStreamFill(1001, 77, qty("1"), px("100")), "1", "100", "1", false));
  EXPECT_TRUE(adds(ledger.onStreamFill(1001, 78, qty("1"), px("101")), "1", "101", "2", true));
}

// At exactly the retention a finished order is still kept; a tick later it
// is not.
TEST(HyperliquidOrderLedger, FinishedOrderIsKeptForTheWholeRetention)
{
  HyperliquidOrderLedger ledger(seconds{60}, 1000);
  const auto t0 = Clock::now();
  for (uint64_t i = 1; i <= 3; ++i)
  {
    ASSERT_TRUE(ledger.registerOrder(cloidOf(i), makeOrder(1000 + i, "1")));
  }
  ledger.complete(1001, t0);

  ledger.complete(1002, t0 + seconds{60});
  EXPECT_TRUE(ledger.findByCloid(cloidOf(1)).has_value());

  ledger.complete(1003, t0 + seconds{60} + Clock::duration{1});
  EXPECT_FALSE(ledger.findByCloid(cloidOf(1)).has_value());
}

// Registration from several threads at once loses and corrupts nothing.
TEST(HyperliquidOrderLedgerThreads, ConcurrentRegistrationsAllLand)
{
  constexpr int kThreads = 8;
  constexpr int kPerThread = 4000;
  HyperliquidOrderLedger ledger;
  std::atomic<bool> go{false};
  std::atomic<int> refused{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; ++t)
  {
    threads.emplace_back(
        [&, t]
        {
          while (!go.load(std::memory_order_acquire))
          {
            std::this_thread::yield();
          }
          for (int i = 0; i < kPerThread; ++i)
          {
            const auto id = static_cast<OrderId>(t * kPerThread + i + 1);
            if (!ledger.registerOrder(cloidOf(id), makeOrder(id, "1")) ||
                !ledger.bindOid(cloidOf(id), 1'000'000 + id))
            {
              refused.fetch_add(1);
            }
          }
        });
  }
  go.store(true, std::memory_order_release);
  for (auto& th : threads)
  {
    th.join();
  }
  EXPECT_EQ(refused.load(), 0);
  ASSERT_EQ(ledger.size(), static_cast<size_t>(kThreads * kPerThread));
  for (OrderId id = 1; id <= static_cast<OrderId>(kThreads * kPerThread); ++id)
  {
    ASSERT_TRUE(ledger.findByOid(1'000'000 + id).has_value()) << id;
    ASSERT_EQ(ledger.findByCloid(cloidOf(id))->id, id);
  }
}

TEST(HyperliquidOrderLedger, APendingReplacementLeavesTheCloidWithTheOldOrderAndReservesItsId)
{
  HyperliquidOrderLedger ledger;
  const Order old = makeOrder(1001, "1", Side::BUY, "100");
  const Order replacement = makeOrder(1002, "1", Side::BUY, "101");
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), old));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
  ASSERT_FALSE(ledger.knows(1002));

  ASSERT_TRUE(ledger.beginReplace(cloidOf(1), 1001, replacement));
  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(1)), old));
  EXPECT_TRUE(isOrder(ledger.find(cloidOf(1), 0), old));
  EXPECT_TRUE(ledger.knows(1002));
  EXPECT_FALSE(ledger.replaced(1001));
  EXPECT_EQ(ledger.size(), 1u);

  EXPECT_FALSE(ledger.registerOrder(cloidOf(2), makeOrder(1002, "1")))
      << "the replacement's id is taken while the modify is in flight";
  EXPECT_FALSE(ledger.beginReplace(cloidOf(1), 1001, makeOrder(1003, "1")))
      << "one modify of an order at a time";
  EXPECT_FALSE(ledger.beginReplace(cloidOf(9), 1009, makeOrder(1004, "1")));
  ASSERT_TRUE(ledger.registerOrder(cloidOf(3), makeOrder(1005, "1")));
  EXPECT_FALSE(ledger.beginReplace(cloidOf(3), 1005, makeOrder(1001, "1")));
  EXPECT_FALSE(ledger.beginReplace(cloidOf(3), 1005, makeOrder(1002, "1")));
  EXPECT_FALSE(ledger.replaceOrder(cloidOf(1), makeOrder(1006, "1"), Clock::now()))
      << "a one-step replace cannot overtake the modify in flight";
  ledger.complete(1005);
  EXPECT_FALSE(ledger.beginReplace(cloidOf(3), 1005, makeOrder(1007, "1")))
      << "an order that ended cannot be modified";
}

TEST(HyperliquidOrderLedger, CommitHandsTheCloidToThePendingReplacement)
{
  HyperliquidOrderLedger ledger;
  const Order old = makeOrder(1001, "1", Side::BUY, "100");
  const Order replacement = makeOrder(1002, "0.75", Side::BUY, "101");
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), old));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
  ASSERT_TRUE(
      adds(ledger.onStreamFill(1001, 9001, qty("0.25"), px("100")), "0.25", "100", "0.25", false));
  ASSERT_TRUE(ledger.beginReplace(cloidOf(1), 1001, replacement));

  EXPECT_TRUE(ledger.commitReplace(cloidOf(1), 1002, Clock::now()));
  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(1)), replacement));
  EXPECT_TRUE(isOrder(ledger.findByOid(501), old));
  EXPECT_TRUE(ledger.replaced(1001));
  EXPECT_FALSE(ledger.replaced(1002));
  EXPECT_EQ(ledger.published(1002), Quantity{});
  EXPECT_EQ(ledger.size(), 2u);

  EXPECT_FALSE(ledger.commitReplace(cloidOf(1), 1002, Clock::now())) << "nothing left pending";
  EXPECT_FALSE(ledger.abortReplace(cloidOf(1), 1002));
  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(1)), replacement));
}

// The venue's frame for a modify, [{new oid, open}, {old oid, canceled}],
// often comes before the modify's answer. The venue issues the new oid only
// for a modify it carried out.
TEST(HyperliquidOrderLedger, ANewOidWhileAReplacementIsPendingIsTheReplacementsAndCommitsIt)
{
  HyperliquidOrderLedger ledger;
  const Order old = makeOrder(1001, "1", Side::BUY, "100");
  const Order replacement = makeOrder(1002, "1", Side::BUY, "101");
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), old));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
  ASSERT_TRUE(ledger.beginReplace(cloidOf(1), 1001, replacement));

  EXPECT_TRUE(ledger.bindOid(cloidOf(1), 501)) << "the old oid again commits nothing";
  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(1)), old));

  EXPECT_TRUE(ledger.bindOid(cloidOf(1), 601));
  EXPECT_TRUE(isOrder(ledger.findByOid(601), replacement));
  EXPECT_TRUE(isOrder(ledger.find(cloidOf(1), 601), replacement));
  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(1)), replacement));
  EXPECT_TRUE(isOrder(ledger.find(cloidOf(1), 501), old)) << "old-oid fills stay with the old";
  EXPECT_TRUE(ledger.replaced(1001));
  EXPECT_EQ(ledger.oidOf(1002), 601u);
  EXPECT_EQ(ledger.oidOf(1001), 501u);

  // The answer that follows finds the work done; a lost answer cannot undo it.
  EXPECT_FALSE(ledger.commitReplace(cloidOf(1), 1002, Clock::now()));
  EXPECT_FALSE(ledger.abortReplace(cloidOf(1), 1002));
  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(1)), replacement));
  EXPECT_TRUE(ledger.replaced(1001));

  EXPECT_TRUE(
      adds(ledger.onStreamFill(1002, 9101, qty("0.4"), px("101")), "0.4", "101", "0.4", false));
  EXPECT_TRUE(
      adds(ledger.onStreamFill(1001, 9001, qty("0.1"), px("100")), "0.1", "100", "0.1", false));
}

TEST(HyperliquidOrderLedger, AnAbortedReplacementIsDroppedAndItsIdFreed)
{
  HyperliquidOrderLedger ledger;
  const Order old = makeOrder(1001, "1", Side::BUY, "100");
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), old));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
  ASSERT_TRUE(ledger.beginReplace(cloidOf(1), 1001, makeOrder(1002, "1", Side::BUY, "101")));

  EXPECT_TRUE(ledger.abortReplace(cloidOf(1), 1002));
  EXPECT_FALSE(ledger.abortReplace(cloidOf(1), 1002));
  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(1)), old));
  EXPECT_FALSE(ledger.replaced(1001));
  EXPECT_FALSE(ledger.knows(1002));
  EXPECT_FALSE(ledger.commitReplace(cloidOf(1), 1002, Clock::now()));
  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(1)), old));
  EXPECT_TRUE(ledger.registerOrder(cloidOf(2), makeOrder(1002, "1")));
  EXPECT_FALSE(ledger.abortReplace(cloidOf(9), 1002));
}

// A modify given up after its answer was lost may still have been carried
// out: its new oid can only be the replacement the client never heard of,
// which must not count against the old order.
TEST(HyperliquidOrderLedger, AfterAnAbortTheOrderRefusesAnOidItDidNotHave)
{
  HyperliquidOrderLedger ledger;
  const Order old = makeOrder(1001, "1", Side::BUY, "100");
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), old));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
  ASSERT_TRUE(ledger.beginReplace(cloidOf(1), 1001, makeOrder(1002, "1", Side::BUY, "101")));
  ASSERT_TRUE(ledger.abortReplace(cloidOf(1), 1002));

  EXPECT_FALSE(ledger.bindOid(cloidOf(1), 601));
  EXPECT_FALSE(ledger.findByOid(601).has_value());
  EXPECT_FALSE(ledger.find(cloidOf(1), 601).has_value());
  EXPECT_TRUE(ledger.bindOid(cloidOf(1), 501));
  EXPECT_TRUE(isOrder(ledger.find(cloidOf(1), 501), old));

  // A later modify of the same order that the venue carries out still hands
  // over its oid.
  const Order next = makeOrder(1003, "1", Side::BUY, "102");
  ASSERT_TRUE(ledger.beginReplace(cloidOf(1), 1001, next));
  EXPECT_TRUE(ledger.bindOid(cloidOf(1), 602));
  EXPECT_TRUE(isOrder(ledger.findByOid(602), next));
  EXPECT_TRUE(ledger.replaced(1001));
}

TEST(HyperliquidOrderLedger, AnOrderWithoutAnOidTakesTheFirstOidEvenWithAReplacementPending)
{
  HyperliquidOrderLedger ledger;
  const Order old = makeOrder(1001, "1", Side::BUY, "100");
  const Order replacement = makeOrder(1002, "1", Side::BUY, "101");
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), old));
  ASSERT_TRUE(ledger.beginReplace(cloidOf(1), 1001, replacement));

  EXPECT_TRUE(ledger.bindOid(cloidOf(1), 501));
  EXPECT_TRUE(isOrder(ledger.findByOid(501), old));
  EXPECT_FALSE(ledger.replaced(1001));
  EXPECT_TRUE(ledger.bindOid(cloidOf(1), 601));
  EXPECT_TRUE(isOrder(ledger.findByOid(601), replacement));
  EXPECT_TRUE(ledger.replaced(1001));
}

TEST(HyperliquidOrderLedger, ModifyingAReplacementAgainWhileItsOwnOidIsUnheardChainsTheOrders)
{
  HyperliquidOrderLedger ledger;
  const Order first = makeOrder(1001, "1", Side::BUY, "100");
  const Order second = makeOrder(1002, "1", Side::BUY, "101");
  const Order third = makeOrder(1003, "1", Side::BUY, "102");
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), first));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
  ASSERT_TRUE(ledger.beginReplace(cloidOf(1), 1001, second));
  ASSERT_TRUE(ledger.commitReplace(cloidOf(1), 1002, Clock::now()));
  ASSERT_TRUE(ledger.beginReplace(cloidOf(1), 1002, third));

  // The second modify's frame: the old order's end first, as the stream
  // binds it, then the new order.
  EXPECT_TRUE(ledger.bindOid(cloidOf(1), 601));
  EXPECT_TRUE(isOrder(ledger.findByOid(601), second));
  EXPECT_TRUE(ledger.bindOid(cloidOf(1), 701));
  EXPECT_TRUE(isOrder(ledger.findByOid(701), third));
  EXPECT_TRUE(ledger.replaced(1002));
  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(1)), third));
}

TEST(HyperliquidOrderLedger, EvictingAnEndedOrderReleasesItsPendingReplacementsId)
{
  HyperliquidOrderLedger ledger(hours{24}, 0);
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1001, "1")));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
  ASSERT_TRUE(ledger.beginReplace(cloidOf(1), 1001, makeOrder(1002, "1")));
  ledger.complete(1001, Clock::now());
  EXPECT_EQ(ledger.size(), 0u);
  EXPECT_FALSE(ledger.knows(1001));
  EXPECT_FALSE(ledger.knows(1002));
  EXPECT_FALSE(ledger.commitReplace(cloidOf(1), 1002, Clock::now()));
}

// An id whose order ended REJECTED may be sent again. Reports about the first
// order come under its own cloid and oid, and must not reach the second.
TEST(HyperliquidOrderLedger, TheIdOfARejectedOrderNamesTheOneSentNext)
{
  using S = OrderEventStatus;
  HyperliquidOrderLedger ledger;
  const Order first = makeOrder(1001, "1", Side::BUY, "100");
  const Order second = makeOrder(1001, "2", Side::SELL, "105");
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), first));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
  ASSERT_TRUE(ledger.onStreamFill(1001, 9001, qty("0.1"), px("100")).has_value());
  ASSERT_TRUE(ledger.claimStatus(1001, S::SUBMITTED));
  ASSERT_TRUE(ledger.claimStatus(1001, S::REJECTED));
  EXPECT_FALSE(ledger.registerOrder(cloidOf(2), second)) << "its end is not published yet";
  ledger.complete(1001);
  EXPECT_FALSE(ledger.reused(1001, cloidOf(1)));

  ASSERT_TRUE(ledger.registerOrder(cloidOf(2), second));
  EXPECT_TRUE(ledger.reused(1001, cloidOf(1)));
  EXPECT_FALSE(ledger.reused(1001, cloidOf(2)));
  EXPECT_FALSE(ledger.reused(1002, cloidOf(1))) << "an unknown id names no other order";
  EXPECT_FALSE(ledger.findByCloid(cloidOf(1)).has_value());
  EXPECT_FALSE(ledger.findByOid(501).has_value());
  EXPECT_FALSE(ledger.find(cloidOf(1), 501).has_value());
  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(2)), second));
  EXPECT_FALSE(ledger.oidOf(1001).has_value());
  EXPECT_EQ(ledger.published(1001), Quantity{});
  EXPECT_FALSE(ledger.terminalStatus(1001).has_value());
  EXPECT_EQ(ledger.size(), 1u);

  EXPECT_TRUE(ledger.claimStatus(1001, S::SUBMITTED));
  EXPECT_TRUE(ledger.bindOid(cloidOf(2), 502));
  EXPECT_TRUE(
      adds(ledger.onStreamFill(1001, 9001, qty("0.5"), px("105")), "0.5", "105", "0.5", false));
}

TEST(HyperliquidOrderLedger, TheOrderSentNextIsNotForgottenInPlaceOfTheRejectedOne)
{
  const auto reject =
      [](HyperliquidOrderLedger& ledger, uint64_t cloid, OrderId id, Clock::time_point at)
  {
    ASSERT_TRUE(ledger.registerOrder(cloidOf(cloid), makeOrder(id, "1")));
    ASSERT_TRUE(ledger.claimStatus(id, OrderEventStatus::REJECTED));
    ledger.complete(id, at);
  };
  const Clock::time_point start = Clock::now();
  {
    HyperliquidOrderLedger ledger(seconds{10});
    reject(ledger, 1, 1001, start);
    ASSERT_TRUE(ledger.registerOrder(cloidOf(2), makeOrder(1001, "1")));
    reject(ledger, 3, 1003, start + seconds{60});
    EXPECT_TRUE(ledger.findByCloid(cloidOf(2)).has_value()) << "past the first one's retention";
  }
  {
    HyperliquidOrderLedger ledger(hours{24}, 1);
    reject(ledger, 1, 1001, start);
    ASSERT_TRUE(ledger.registerOrder(cloidOf(2), makeOrder(1001, "1")));
    reject(ledger, 3, 1003, start);
    EXPECT_TRUE(ledger.knows(1003)) << "the first one takes no place among the finished";
    reject(ledger, 4, 1004, start);
    EXPECT_FALSE(ledger.knows(1003));
    EXPECT_TRUE(ledger.findByCloid(cloidOf(2)).has_value());
  }
}

TEST(HyperliquidOrderLedger, TheIdOfAnOrderThatEndedOtherwiseStaysTaken)
{
  using S = OrderEventStatus;
  for (const std::optional<S> end : {std::optional<S>{}, std::optional{S::FILLED},
                                     std::optional{S::CANCELED}, std::optional{S::EXPIRED}})
  {
    SCOPED_TRACE(end ? static_cast<int>(*end) : -1);
    HyperliquidOrderLedger ledger;
    const Order order = makeOrder(1001, "1");
    ASSERT_TRUE(ledger.registerOrder(cloidOf(1), order));
    if (end)
    {
      ASSERT_TRUE(ledger.claimStatus(1001, *end));
    }
    ledger.complete(1001);
    EXPECT_FALSE(ledger.registerOrder(cloidOf(2), makeOrder(1001, "2")));
    EXPECT_FALSE(ledger.findByCloid(cloidOf(2)).has_value());
    EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(1)), order));
  }
  HyperliquidOrderLedger ledger;
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1001, "1")));
  ASSERT_TRUE(ledger.replaceOrder(cloidOf(1), makeOrder(1002, "1")));
  EXPECT_FALSE(ledger.registerOrder(cloidOf(2), makeOrder(1001, "1"))) << "REPLACED";
}

// The venue cancels by cloid whatever order the cloid names at that moment.
TEST(HyperliquidOrderLedger, AConfirmedCancelEndsTheOrderItsCloidNames)
{
  HyperliquidOrderLedger ledger;
  EXPECT_EQ(ledger.cancelConfirmed(1001, cloidOf(1)), 1001u) << "a cloid not registered";
  EXPECT_FALSE(ledger.canceled(1001));

  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1001, "1")));
  EXPECT_FALSE(ledger.canceled(1001));
  EXPECT_EQ(ledger.cancelConfirmed(1001, cloidOf(1)), 1001u);
  EXPECT_TRUE(ledger.canceled(1001));

  ASSERT_TRUE(ledger.registerOrder(cloidOf(2), makeOrder(2001, "1")));
  ASSERT_TRUE(ledger.replaceOrder(cloidOf(2), makeOrder(2002, "1")));
  EXPECT_EQ(ledger.cancelConfirmed(2001, cloidOf(2)), 2002u);
  EXPECT_TRUE(ledger.canceled(2002));
  EXPECT_FALSE(ledger.canceled(2001));
}

TEST(HyperliquidOrderLedger, ACancelConfirmedWhileAReplaceIsPendingEndsTheOrderThatIsLeft)
{
  const Order old = makeOrder(1001, "1", Side::BUY, "100");
  const Order replacement = makeOrder(1002, "1", Side::BUY, "101");
  for (const bool carriedOut : {false, true})
  {
    SCOPED_TRACE(carriedOut);
    HyperliquidOrderLedger ledger;
    OrderTracker tracker;
    ASSERT_TRUE(ledger.registerOrder(cloidOf(1), old));
    ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
    ASSERT_TRUE(tracker.onSubmitted(old, "501", cloidOf(1)));
    ASSERT_TRUE(ledger.beginReplace(cloidOf(1), 1001, replacement));

    EXPECT_FALSE(ledger.cancelConfirmed(1001, cloidOf(1)).has_value());
    EXPECT_FALSE(ledger.canceled(1001));
    EXPECT_FALSE(ledger.canceled(1002));
    if (!carriedOut)
    {
      ASSERT_TRUE(ledger.abortReplace(cloidOf(1), 1002));
      EXPECT_TRUE(ledger.canceled(1001));
      continue;
    }
    ASSERT_TRUE(ledger.commitReplace(cloidOf(1), 1002));
    EXPECT_TRUE(ledger.canceled(1002));
    EXPECT_FALSE(ledger.canceled(1001));
    ledger.trackReplacement(tracker, 1001, replacement.id);
    EXPECT_EQ(tracker.getStatus(1001), OrderEventStatus::REPLACED);
    EXPECT_EQ(tracker.getStatus(1002), OrderEventStatus::CANCELED);
    EXPECT_FALSE(ledger.beginReplace(cloidOf(1), 1001, makeOrder(1003, "1"))) << "it has ended";
    EXPECT_FALSE(ledger.beginReplace(cloidOf(1), 1002, makeOrder(1003, "1"))) << "it has ended";
  }
}

// An answer names the modify it answers. By then the cloid's next modify can
// be the pending one, and it is not settled by that answer.
TEST(HyperliquidOrderLedger, AnAnswerToAnEarlierModifySettlesNothingOfTheNext)
{
  HyperliquidOrderLedger ledger;
  const Order second = makeOrder(1002, "1", Side::BUY, "101");
  const Order third = makeOrder(1003, "1", Side::BUY, "102");
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1001, "1")));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
  ASSERT_TRUE(ledger.beginReplace(cloidOf(1), 1001, second));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 601)) << "the stream commits the first";
  ASSERT_TRUE(ledger.beginReplace(cloidOf(1), 1002, third));

  EXPECT_FALSE(ledger.commitReplace(cloidOf(1), 1002));
  EXPECT_FALSE(ledger.abortReplace(cloidOf(1), 1002));
  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(1)), second));
  EXPECT_TRUE(ledger.replacePending(1003));
  EXPECT_FALSE(ledger.replaced(1002));

  EXPECT_TRUE(ledger.commitReplace(cloidOf(1), 1003));
  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(1)), third));
}

// Frames can come after the answers to the modifies: then several orders sent
// under one cloid wait for their oids, or one does behind an order that has
// its own. The venue's oids grow, which tells whose the unbound one is.
class HyperliquidOidOfAChain : public ::testing::Test
{
 protected:
  void SetUp() override { ASSERT_TRUE(ledger.registerOrder(cloidOf(1), first)); }

  void modify(const Order& replacement, uint64_t oid = 0)
  {
    ASSERT_TRUE(ledger.replaceOrder(cloidOf(1), replacement));
    if (oid != 0)
    {
      ASSERT_TRUE(ledger.bindOwnOid(replacement.id, oid));
    }
  }

  HyperliquidOrderLedger ledger;
  const Order first = makeOrder(1001, "1", Side::BUY, "100");
  const Order second = makeOrder(1002, "1", Side::BUY, "101");
  const Order third = makeOrder(1003, "1", Side::BUY, "102");
};

TEST_F(HyperliquidOidOfAChain, OrdersWithoutOnesTakeThemInTheOrderTheyWereSent)
{
  modify(second);
  modify(third);
  EXPECT_TRUE(isOrder(ledger.find(cloidOf(1), 501), first)) << "as bindOid would";
  EXPECT_TRUE(isOrder(ledger.find(cloidOf(1), 0), third)) << "none given: the one it names";
  EXPECT_FALSE(ledger.bindOid(cloidOf(1), 501)) << "not the order the cloid names";
  EXPECT_TRUE(isOrder(ledger.find(cloidOf(1), 601), second));
  EXPECT_FALSE(ledger.bindOid(cloidOf(1), 601));
  EXPECT_TRUE(ledger.bindOid(cloidOf(1), 701));
  EXPECT_TRUE(isOrder(ledger.findByOid(501), first));
  EXPECT_TRUE(isOrder(ledger.findByOid(601), second));
  EXPECT_TRUE(isOrder(ledger.findByOid(701), third));
}

TEST_F(HyperliquidOidOfAChain, AnOidBelowTheReplacementsIsTheOldOrders)
{
  modify(second, 601);
  EXPECT_TRUE(isOrder(ledger.find(cloidOf(1), 501), first));
  EXPECT_FALSE(ledger.bindOid(cloidOf(1), 501));
  EXPECT_TRUE(isOrder(ledger.findByOid(501), first));
  EXPECT_EQ(ledger.oidOf(1002), 601u);
}

TEST_F(HyperliquidOidOfAChain, AnOidAboveTheReplacementsIsNotTheOldOrders)
{
  modify(second, 601);
  EXPECT_FALSE(ledger.find(cloidOf(1), 701).has_value());
  EXPECT_TRUE(ledger.bindOid(cloidOf(1), 701));
  EXPECT_TRUE(isOrder(ledger.findByOid(701), second));
  EXPECT_FALSE(ledger.oidOf(1001).has_value());
}

TEST_F(HyperliquidOidOfAChain, AnOidBetweenIsTheOldOrdersOnlyBehindTheOneThatHasIts)
{
  modify(second, 601);
  modify(third);
  EXPECT_TRUE(isOrder(ledger.find(cloidOf(1), 501), first));
  EXPECT_TRUE(isOrder(ledger.find(cloidOf(1), 701), third));
  EXPECT_FALSE(ledger.bindOid(cloidOf(1), 501));
  EXPECT_TRUE(ledger.bindOid(cloidOf(1), 701));
  EXPECT_TRUE(isOrder(ledger.findByOid(501), first));
  EXPECT_TRUE(isOrder(ledger.findByOid(701), third));
}

TEST_F(HyperliquidOidOfAChain, AnOidBelowAnEarlierOrdersOwnIsNotTheReplacements)
{
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
  modify(second);
  EXPECT_FALSE(ledger.find(cloidOf(1), 401).has_value());
  EXPECT_EQ(ledger.possibleOwners(cloidOf(1), 401), 0u);
  EXPECT_TRUE(isOrder(ledger.find(cloidOf(1), 601), second));
  EXPECT_EQ(ledger.possibleOwners(cloidOf(1), 601), 1u);
}

TEST_F(HyperliquidOidOfAChain, TheOrdersAnOidCanBeOfAreThoseWithoutOneOfTheirOwn)
{
  EXPECT_EQ(ledger.possibleOwners(cloidOf(2), 501), 0u) << "an unknown cloid";
  EXPECT_EQ(ledger.possibleOwners(cloidOf(1), 501), 1u);
  modify(second);
  EXPECT_EQ(ledger.possibleOwners(cloidOf(1), 501), 2u) << "the order's or its replacement's";
  ASSERT_TRUE(ledger.bindOwnOid(1002, 601));
  EXPECT_EQ(ledger.possibleOwners(cloidOf(1), 501), 1u) << "the first order's";
  EXPECT_EQ(ledger.possibleOwners(cloidOf(1), 701), 0u) << "every order has its own";
}

TEST_F(HyperliquidOidOfAChain, AnOidBelowOneLearntAfterTheModifyIsNobodys)
{
  modify(second);
  ASSERT_TRUE(ledger.bindOwnOid(1001, 501));
  EXPECT_EQ(ledger.possibleOwners(cloidOf(1), 401), 0u);
  EXPECT_EQ(ledger.possibleOwners(cloidOf(1), 601), 1u);
}

TEST_F(HyperliquidOidOfAChain, AnOidBelowTheLastOneTheOldOrderHadIsNotTheReplacements)
{
  ASSERT_TRUE(ledger.bindOwnOid(1001, 501));
  ASSERT_TRUE(ledger.bindOwnOid(1001, 601));
  modify(second);
  EXPECT_EQ(ledger.possibleOwners(cloidOf(1), 551), 0u);
  EXPECT_EQ(ledger.possibleOwners(cloidOf(1), 701), 1u);
}

TEST_F(HyperliquidOidOfAChain, AModifyInFlightIsOneMoreThatCanOwnAnOid)
{
  ASSERT_TRUE(ledger.beginReplace(cloidOf(1), 1001, second));
  EXPECT_EQ(ledger.possibleOwners(cloidOf(1), 501), 2u);
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
  EXPECT_EQ(ledger.possibleOwners(cloidOf(1), 601), 1u) << "the replacement's";
  ASSERT_TRUE(ledger.abortReplace(cloidOf(1), 1002));
  EXPECT_EQ(ledger.possibleOwners(cloidOf(1), 601), 0u);
}

TEST_F(HyperliquidOidOfAChain, AModifyLeftOpenFailsOnceWithTheEndOfItsOrder)
{
  ASSERT_TRUE(ledger.beginReplace(cloidOf(1), 1001, second));
  ledger.leaveReplaceOpen(1001, 1002);
  EXPECT_FALSE(ledger.takeFailedReplace(1001)) << "the order has not ended";
  EXPECT_TRUE(ledger.replacePending(1001));

  ledger.complete(1001);
  const auto failed = ledger.takeFailedReplace(1001);
  ASSERT_TRUE(failed.has_value());
  EXPECT_TRUE(isOrder(failed->order, first));
  EXPECT_TRUE(isOrder(failed->newOrder, second));
  EXPECT_FALSE(ledger.takeFailedReplace(1001));
  EXPECT_FALSE(ledger.replacePending(1001));
  EXPECT_FALSE(ledger.knows(1002));
}

TEST_F(HyperliquidOidOfAChain, AModifyStillAskedAboutDoesNotFailWithTheEndOfItsOrder)
{
  ASSERT_TRUE(ledger.beginReplace(cloidOf(1), 1001, second));
  ledger.leaveReplaceOpen(1001, 1003);
  ledger.leaveReplaceOpen(1009, 1002);
  ledger.complete(1001);
  EXPECT_FALSE(ledger.takeFailedReplace(1001)) << "another modify was left open";
  EXPECT_FALSE(ledger.takeFailedReplace(1009));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
  EXPECT_TRUE(ledger.bindOid(cloidOf(1), 601)) << "the modify is still pending";
  EXPECT_TRUE(isOrder(ledger.findByOid(601), second));
}

TEST_F(HyperliquidOidOfAChain, ALaterModifyDoesNotStartLeftOpen)
{
  ASSERT_TRUE(ledger.beginReplace(cloidOf(1), 1001, second));
  ledger.leaveReplaceOpen(1001, 1002);
  ASSERT_TRUE(ledger.abortReplace(cloidOf(1), 1002));
  ASSERT_TRUE(ledger.beginReplace(cloidOf(1), 1001, third));
  ledger.complete(1001);
  EXPECT_FALSE(ledger.takeFailedReplace(1001));
}

TEST_F(HyperliquidOidOfAChain, AModifyOfAnOrderTheCloidNoLongerNamesIsNotBegun)
{
  modify(second, 601);
  EXPECT_FALSE(ledger.beginReplace(cloidOf(1), 1001, third));
  EXPECT_FALSE(ledger.knows(1003));
  EXPECT_FALSE(ledger.replacePending(1002));
  EXPECT_TRUE(ledger.beginReplace(cloidOf(1), 1002, third));
}

TEST_F(HyperliquidOidOfAChain, TheOldOrdersOidDoesNotCommitTheNextReplace)
{
  modify(second, 601);
  ASSERT_TRUE(ledger.beginReplace(cloidOf(1), 1002, third));
  EXPECT_FALSE(ledger.bindOid(cloidOf(1), 501));
  EXPECT_TRUE(isOrder(ledger.findByOid(501), first));
  EXPECT_TRUE(ledger.replacePending(1003));
  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(1)), second));

  EXPECT_TRUE(ledger.bindOid(cloidOf(1), 701));
  EXPECT_TRUE(isOrder(ledger.findByOid(701), third));
  EXPECT_TRUE(ledger.replaced(1002));
}

TEST_F(HyperliquidOidOfAChain, AnOrderSentAgainUnderAnotherCloidIsNotPartOfIt)
{
  ASSERT_TRUE(ledger.claimStatus(1001, OrderEventStatus::REJECTED));
  modify(second, 601);
  ASSERT_TRUE(ledger.registerOrder(cloidOf(2), makeOrder(1001, "3")));
  EXPECT_FALSE(ledger.find(cloidOf(1), 501).has_value());
  EXPECT_TRUE(ledger.bindOid(cloidOf(1), 501));
  EXPECT_FALSE(ledger.oidOf(1001).has_value());
}

TEST(HyperliquidOrderLedger, KnowsAndOidOf)
{
  HyperliquidOrderLedger ledger;
  EXPECT_FALSE(ledger.knows(1001));
  EXPECT_FALSE(ledger.oidOf(1001).has_value());
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1001, "1")));
  EXPECT_TRUE(ledger.knows(1001));
  EXPECT_FALSE(ledger.oidOf(1001).has_value());
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 511));
  EXPECT_EQ(ledger.oidOf(1001), 511u);
  ledger.complete(1001, Clock::now());
  EXPECT_TRUE(ledger.knows(1001)) << "a remembered order is known";
}

// trackFills brings the tracker up to what was published for the order.

TEST(HyperliquidOrderLedger, AFillReachesTheTrackerOnceWithAnOidAndWithout)
{
  for (const bool withOid : {true, false})
  {
    SCOPED_TRACE(withOid);
    HyperliquidOrderLedger ledger;
    OrderTracker tracker;
    const Order order = makeOrder(1001, "1");
    ASSERT_TRUE(ledger.registerOrder(cloidOf(1), order));
    ASSERT_TRUE(ledger.onStreamFill(1001, 9001, qty("0.25"), px("100")).has_value());
    ledger.trackFills(tracker, 1001);
    EXPECT_FALSE(tracker.exists(1001)) << "the tracker does not hold it yet";
    ledger.trackFills(tracker, 4242);

    ASSERT_TRUE(tracker.onSubmitted(order, withOid ? "501" : "", cloidOf(1)));
    ledger.trackFills(tracker, 1001);
    EXPECT_EQ(tracker.get(1001)->filled, qty("0.25"));
    ledger.trackFills(tracker, 1001);
    EXPECT_EQ(tracker.get(1001)->filled, qty("0.25"));
    EXPECT_EQ(tracker.getStatus(1001), OrderEventStatus::PARTIALLY_FILLED);

    ASSERT_TRUE(ledger.onInlineTotal(1001, qty("0.75"), px("100")).has_value());
    ASSERT_TRUE(ledger.onStreamFill(1001, 9002, qty("0.75"), px("100")).has_value());
    ledger.trackFills(tracker, 1001);
    EXPECT_EQ(tracker.get(1001)->filled, qty("1"));
    EXPECT_EQ(tracker.getStatus(1001), OrderEventStatus::FILLED);
  }
}

TEST(HyperliquidOrderLedger, TheTrackerLearnsTheOidOfAFilledOrderThatHadNone)
{
  HyperliquidOrderLedger ledger;
  OrderTracker tracker;
  const Order order = makeOrder(1001, "1");
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), order));
  ASSERT_TRUE(tracker.onSubmitted(order, "", cloidOf(1)));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
  ASSERT_TRUE(ledger.onStreamFill(1001, 9001, qty("0.25"), px("100")).has_value());
  ledger.trackFills(tracker, 1001);
  EXPECT_EQ(tracker.get(1001)->filled, qty("0.25"));
  EXPECT_EQ(tracker.get(1001)->exchangeOrderId, "501");
}

TEST(HyperliquidOrderLedger, AFillAfterTheOrdersEndIsStillCountedInTheTracker)
{
  for (const OrderEventStatus end : {OrderEventStatus::CANCELED, OrderEventStatus::REPLACED})
  {
    SCOPED_TRACE(static_cast<int>(end));
    HyperliquidOrderLedger ledger;
    OrderTracker tracker;
    const Order order = makeOrder(1001, "1");
    ASSERT_TRUE(ledger.registerOrder(cloidOf(1), order));
    ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
    ASSERT_TRUE(tracker.onSubmitted(order, "501", cloidOf(1)));
    if (end == OrderEventStatus::CANCELED)
    {
      ASSERT_TRUE(tracker.onCanceled(1001));
    }
    else
    {
      ASSERT_TRUE(ledger.replaceOrder(cloidOf(1), makeOrder(1002, "1")));
      ledger.trackReplacement(tracker, 1001, 1002);
    }
    ASSERT_TRUE(ledger.onStreamFill(1001, 9001, qty("0.25"), px("100")).has_value());
    ledger.trackFills(tracker, 1001);
    EXPECT_EQ(tracker.get(1001)->filled, qty("0.25"));
    EXPECT_EQ(tracker.getStatus(1001), end);
    if (end == OrderEventStatus::REPLACED)
    {
      EXPECT_EQ(tracker.get(1002)->filled, Quantity{});
      EXPECT_TRUE(tracker.isActive(1002));
    }
  }
}

TEST(HyperliquidOrderLedger, TheOidBringsTheTrackerTheFillsOfAnEndedOrder)
{
  for (const bool ended : {true, false})
  {
    SCOPED_TRACE(ended);
    HyperliquidOrderLedger ledger;
    OrderTracker tracker;
    const Order order = makeOrder(1001, "1");
    ASSERT_TRUE(ledger.registerOrder(cloidOf(1), order));
    ASSERT_TRUE(tracker.onSubmitted(order, "", cloidOf(1)));
    if (ended)
    {
      ASSERT_TRUE(tracker.onCanceled(1001));
    }
    ASSERT_TRUE(ledger.onStreamFill(1001, 9001, qty("0.25"), px("100")).has_value());
    ledger.trackOid(tracker, 1001, 501);
    EXPECT_EQ(tracker.get(1001)->exchangeOrderId, "501");
    // Whoever publishes a fill of a live order counts it.
    EXPECT_EQ(tracker.get(1001)->filled, ended ? qty("0.25") : Quantity{});
  }
}

// Each order of a modify fills against its own size.
TEST(HyperliquidOrderLedger, TheReplacementIsFilledByItsOwnFillsOnly)
{
  HyperliquidOrderLedger ledger;
  OrderTracker tracker;
  const Order old = makeOrder(1001, "1");
  const Order replacement = makeOrder(1002, "0.5");
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), old));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
  ASSERT_TRUE(tracker.onSubmitted(old, "501", cloidOf(1)));
  ASSERT_TRUE(ledger.onStreamFill(1001, 9001, qty("0.6"), px("100")).has_value());
  ledger.trackFills(tracker, 1001);
  ASSERT_TRUE(ledger.beginReplace(cloidOf(1), 1001, replacement));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 601));
  ASSERT_TRUE(ledger.onStreamFill(1002, 9101, qty("0.2"), px("100")).has_value());
  ledger.trackReplacement(tracker, 1001, replacement.id);
  EXPECT_EQ(tracker.getStatus(1002), OrderEventStatus::PARTIALLY_FILLED);
  EXPECT_EQ(tracker.get(1002)->filled, qty("0.2"));

  ASSERT_TRUE(ledger.onStreamFill(1002, 9102, qty("0.3"), px("100")).has_value());
  ledger.trackFills(tracker, 1002);
  EXPECT_EQ(tracker.getStatus(1002), OrderEventStatus::FILLED);
  EXPECT_EQ(tracker.get(1002)->filled, qty("0.5"));
  EXPECT_EQ(tracker.get(1001)->filled, qty("0.6"));
  EXPECT_EQ(tracker.getStatus(1001), OrderEventStatus::REPLACED);
}

// The venue's answer to an order names that order's own oid.

TEST(HyperliquidOrderLedger, AnOidFromTheOrdersOwnAnswerBindsToItWhileAReplacementIsPending)
{
  HyperliquidOrderLedger ledger;
  const Order old = makeOrder(1001, "1", Side::BUY, "100");
  const Order replacement = makeOrder(1002, "1", Side::BUY, "101");
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), old));
  ASSERT_TRUE(ledger.beginReplace(cloidOf(1), 1001, replacement));

  EXPECT_TRUE(ledger.bindOwnOid(1001, 501));
  EXPECT_EQ(ledger.oidOf(1001), 501u);
  // Even a second oid is the order's own here, which a bind by cloid would
  // take for the replacement's.
  EXPECT_TRUE(ledger.bindOwnOid(1001, 502));
  EXPECT_EQ(ledger.oidOf(1001), 502u);
  EXPECT_TRUE(isOrder(ledger.findByOid(501), old));
  EXPECT_TRUE(isOrder(ledger.findByOid(502), old));
  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(1)), old));
  EXPECT_TRUE(ledger.replacePending(1001));
  EXPECT_FALSE(ledger.replaced(1001));
  EXPECT_FALSE(ledger.takeReplace(1001).has_value());

  EXPECT_TRUE(ledger.bindOid(cloidOf(1), 601));
  EXPECT_TRUE(isOrder(ledger.findByOid(601), replacement));
  EXPECT_TRUE(ledger.replaced(1001));
}

TEST(HyperliquidOrderLedger, AnOidFromTheOrdersOwnAnswerBindsToItAfterItsCloidMovedOn)
{
  HyperliquidOrderLedger ledger;
  const Order old = makeOrder(1001, "1", Side::BUY, "100");
  const Order replacement = makeOrder(1002, "1", Side::BUY, "101");
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), old));
  ASSERT_TRUE(ledger.beginReplace(cloidOf(1), 1001, replacement));
  ASSERT_TRUE(ledger.commitReplace(cloidOf(1), 1002));

  EXPECT_TRUE(ledger.bindOwnOid(1001, 501));
  EXPECT_TRUE(isOrder(ledger.findByOid(501), old));
  EXPECT_FALSE(ledger.oidOf(1002).has_value());
  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(1)), replacement));

  // The replacement still takes the first oid the stream reports for it.
  EXPECT_TRUE(ledger.bindOid(cloidOf(1), 601));
  EXPECT_EQ(ledger.oidOf(1002), 601u);
  EXPECT_EQ(ledger.oidOf(1001), 501u);
}

TEST(HyperliquidOrderLedger, AnOidOfAnotherOrderOrForAnUnknownOrderIsNotBound)
{
  HyperliquidOrderLedger ledger;
  const Order first = makeOrder(1001, "1");
  const Order second = makeOrder(1002, "1");
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), first));
  ASSERT_TRUE(ledger.registerOrder(cloidOf(2), second));
  ASSERT_TRUE(ledger.bindOwnOid(1001, 501));

  EXPECT_TRUE(ledger.bindOwnOid(1001, 501)) << "the order's own oid again";
  EXPECT_FALSE(ledger.bindOwnOid(1002, 501));
  EXPECT_FALSE(ledger.oidOf(1002).has_value());
  EXPECT_TRUE(isOrder(ledger.findByOid(501), first));
  EXPECT_EQ(ledger.oidOf(1001), 501u);

  EXPECT_FALSE(ledger.bindOwnOid(1003, 503));
  EXPECT_FALSE(ledger.findByOid(503).has_value());
  EXPECT_FALSE(ledger.knows(1003));
  EXPECT_TRUE(ledger.bindOwnOid(1002, 503)) << "a refused bind must not use the oid up";
}

TEST(HyperliquidOrderLedger, AReplaceIsPendingForBothOrdersFromBeginToItsEnd)
{
  enum class End
  {
    Commit,
    Abort,
    NewOid
  };
  for (const End end : {End::Commit, End::Abort, End::NewOid})
  {
    SCOPED_TRACE(static_cast<int>(end));
    HyperliquidOrderLedger ledger;
    ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1001, "1")));
    ASSERT_TRUE(ledger.registerOrder(cloidOf(2), makeOrder(2001, "1")));
    ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
    EXPECT_FALSE(ledger.replacePending(1001));
    EXPECT_FALSE(ledger.replacePending(1002));

    ASSERT_TRUE(ledger.beginReplace(cloidOf(1), 1001, makeOrder(1002, "1")));
    ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
    EXPECT_TRUE(ledger.replacePending(1001));
    EXPECT_TRUE(ledger.replacePending(1002));
    EXPECT_FALSE(ledger.replacePending(2001)) << "another order";
    EXPECT_FALSE(ledger.replacePending(9999)) << "an unknown id";

    switch (end)
    {
      case End::Commit:
        ASSERT_TRUE(ledger.commitReplace(cloidOf(1), 1002));
        break;
      case End::Abort:
        ASSERT_TRUE(ledger.abortReplace(cloidOf(1), 1002));
        break;
      case End::NewOid:
        ASSERT_TRUE(ledger.bindOid(cloidOf(1), 601));
        break;
    }
    EXPECT_FALSE(ledger.replacePending(1001));
    EXPECT_FALSE(ledger.replacePending(1002));
  }
}

TEST(HyperliquidOrderLedger, TheFirstOidOfAnOrderSentWithoutOneLeavesItsReplacePending)
{
  HyperliquidOrderLedger ledger;
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1001, "1")));
  ASSERT_TRUE(ledger.beginReplace(cloidOf(1), 1001, makeOrder(1002, "1")));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
  EXPECT_TRUE(ledger.replacePending(1001));
  EXPECT_TRUE(ledger.replacePending(1002));
}

TEST(HyperliquidOrderLedger, ACommittedReplaceGoesToTheTrackerWithWhatIsKnownOfTheReplacement)
{
  const Order old = makeOrder(1001, "1", Side::BUY, "100");
  const Order replacement = makeOrder(1002, "1", Side::BUY, "101");
  HyperliquidOrderLedger ledger;
  OrderTracker tracker;
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), old));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
  ASSERT_TRUE(tracker.onSubmitted(old, "501", cloidOf(1)));
  ASSERT_TRUE(ledger.beginReplace(cloidOf(1), 1001, replacement));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 601));
  ASSERT_TRUE(ledger.bindOwnOid(1002, 602));
  ASSERT_TRUE(ledger.onStreamFill(1002, 9101, qty("0.1"), px("101")).has_value());
  ASSERT_TRUE(ledger.onStreamFill(1002, 9102, qty("0.2"), px("101")).has_value());

  ledger.trackReplacement(tracker, 1001, replacement.id);
  EXPECT_EQ(tracker.getStatus(1001), OrderEventStatus::REPLACED);
  EXPECT_EQ(tracker.get(1001)->exchangeOrderId, "501");
  auto state = tracker.get(1002);
  ASSERT_TRUE(state.has_value());
  EXPECT_FALSE(state->isTerminal());
  EXPECT_TRUE(isOrder(state->localOrder, replacement));
  EXPECT_EQ(state->clientOrderId, cloidOf(1));
  EXPECT_EQ(state->exchangeOrderId, "602") << "the last oid bound to it";
  EXPECT_EQ(state->filled, qty("0.3"));

  ASSERT_TRUE(ledger.onStreamFill(1002, 9103, qty("0.4"), px("101")).has_value());
  ledger.trackFills(tracker, 1002);
  EXPECT_EQ(tracker.get(1002)->filled, qty("0.7"));

  ledger.trackReplacement(tracker, 1001, replacement.id);
  state = tracker.get(1002);
  EXPECT_EQ(state->filled, qty("0.7"));
  EXPECT_EQ(state->exchangeOrderId, "602");
  EXPECT_EQ(tracker.getStatus(1001), OrderEventStatus::REPLACED);

  ASSERT_TRUE(tracker.onCanceled(1002));
  ledger.trackReplacement(tracker, 1001, replacement.id);
  EXPECT_EQ(tracker.getStatus(1002), OrderEventStatus::CANCELED);
  EXPECT_EQ(tracker.totalOrderCount(), 2u);
}

TEST(HyperliquidOrderLedger, AReplacementWithNoOidYetGoesToTheTrackerUnderItsCloid)
{
  const Order old = makeOrder(1001, "1", Side::BUY, "100");
  const Order replacement = makeOrder(1002, "1", Side::BUY, "101");
  HyperliquidOrderLedger ledger;
  OrderTracker tracker;
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), old));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
  ASSERT_TRUE(tracker.onSubmitted(old, "501", cloidOf(1)));
  ASSERT_TRUE(ledger.beginReplace(cloidOf(1), 1001, replacement));
  ASSERT_TRUE(ledger.commitReplace(cloidOf(1), 1002));

  ledger.trackReplacement(tracker, 1001, replacement.id);
  EXPECT_EQ(tracker.getStatus(1001), OrderEventStatus::REPLACED);
  ASSERT_TRUE(tracker.isActive(1002));
  EXPECT_EQ(tracker.get(1002)->clientOrderId, cloidOf(1));
  EXPECT_EQ(tracker.get(1002)->exchangeOrderId, "");
  EXPECT_EQ(tracker.get(1002)->filled, Quantity{});
  EXPECT_EQ(tracker.getStatus(1002), OrderEventStatus::SUBMITTED);
}

// The stream has entered the replacement and heard its end before the answer to
// the modify comes.
TEST(HyperliquidOrderLedger, AReplacementAlreadyRejectedInTheTrackerStaysSo)
{
  const Order old = makeOrder(1001, "1", Side::BUY, "100");
  const Order replacement = makeOrder(1002, "1", Side::BUY, "101");
  HyperliquidOrderLedger ledger;
  OrderTracker tracker;
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), old));
  ASSERT_TRUE(tracker.onSubmitted(old, "501", cloidOf(1)));
  ASSERT_TRUE(ledger.replaceOrder(cloidOf(1), replacement));
  ledger.trackReplacement(tracker, 1001, replacement.id);
  ASSERT_TRUE(tracker.onRejected(1002, "badAloPxRejected"));

  ledger.trackReplacement(tracker, 1001, replacement.id);
  EXPECT_EQ(tracker.getStatus(1002), OrderEventStatus::REJECTED);
}

TEST(HyperliquidOrderLedger, AReplacementTheLedgerDoesNotKnowStaysOutOfTheTracker)
{
  const Order old = makeOrder(1001, "1", Side::BUY, "100");
  HyperliquidOrderLedger ledger;
  OrderTracker tracker;
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), old));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
  ASSERT_TRUE(tracker.onSubmitted(old, "501", cloidOf(1)));

  ledger.trackReplacement(tracker, 1001, 1002);
  EXPECT_FALSE(tracker.exists(1002));
  EXPECT_TRUE(tracker.isActive(1001));
}

// ------------------------------------ a replacement that keeps the engine id

// Order 1001 under the cloid and oid 501, and its replacement under the same
// engine id. The ledger tells the two apart by key.
struct HyperliquidSameId : ::testing::Test
{
  const Order old = makeOrder(1001, "1", Side::BUY, "100");
  const Order next = makeOrder(1001, "0.6", Side::BUY, "101");
  HyperliquidOrderLedger ledger{seconds{60}};
  OrderTracker tracker;

  void SetUp() override
  {
    ASSERT_EQ(ledger.registerOrder(cloidOf(1), old), std::optional<OrderId>{1001});
    ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
    ASSERT_TRUE(tracker.onSubmitted(old, "501", cloidOf(1)));
  }

  OrderId begin(const Order& order)
  {
    const auto current = ledger.findById(1001);
    const auto key = ledger.beginReplace(cloidOf(1), current ? current->key : 0, order);
    EXPECT_TRUE(key.has_value());
    return key.value_or(0);
  }
};

TEST_F(HyperliquidSameId, TheIdNamesTheOldOrderUntilTheReplaceIsCommitted)
{
  const OrderId key = begin(next);
  EXPECT_NE(key, 1001u);
  EXPECT_TRUE(isOrder(ledger.findById(1001), old));
  EXPECT_TRUE(ledger.replacePending(1001));
  EXPECT_TRUE(ledger.replacePending(key));
  EXPECT_EQ(ledger.idOf(key), key) << "no order of its own yet";

  ASSERT_TRUE(ledger.commitReplace(cloidOf(1), key));
  EXPECT_TRUE(isOrder(ledger.findById(1001), next));
  EXPECT_EQ(ledger.findById(1001)->key, key);
  EXPECT_EQ(ledger.idOf(key), 1001u);
  EXPECT_EQ(ledger.idOf(1001), 1001u);
  EXPECT_EQ(ledger.cloidOf(key), cloidOf(1));
  EXPECT_TRUE(ledger.replaced(1001));
  EXPECT_FALSE(ledger.replaced(key));
  EXPECT_TRUE(isOrder(ledger.findByOid(501), old));
  EXPECT_TRUE(isOrder(ledger.find(cloidOf(1), 601), next));

  const auto due = ledger.takeReplace(1001);
  ASSERT_TRUE(due.has_value());
  EXPECT_TRUE(isOrder(std::optional<Order>{due->order}, old));
  EXPECT_TRUE(isOrder(std::optional<Order>{due->newOrder}, next));
  EXPECT_EQ(due->newOrder.key, key);
  EXPECT_FALSE(ledger.takeReplace(key).has_value());
}

TEST_F(HyperliquidSameId, AnAbortedReplaceLeavesTheIdWithTheOldOrder)
{
  const OrderId key = begin(next);
  ASSERT_TRUE(ledger.abortReplace(cloidOf(1), key));
  EXPECT_FALSE(ledger.knows(key));
  EXPECT_TRUE(isOrder(ledger.findById(1001), old));
  EXPECT_EQ(ledger.findById(1001)->key, 1001u);

  const OrderId again = begin(makeOrder(1001, "0.5"));
  EXPECT_NE(again, key) << "an answer to the first modify must not commit the second";
  EXPECT_FALSE(ledger.commitReplace(cloidOf(1), key));
  EXPECT_TRUE(ledger.commitReplace(cloidOf(1), again));
}

TEST_F(HyperliquidSameId, EachOrderCountsItsOwnFills)
{
  const OrderId key = begin(next);
  ASSERT_TRUE(
      adds(ledger.onStreamFill(1001, 9001, qty("0.4"), px("100")), "0.4", "100", "0.4", false));
  ASSERT_TRUE(ledger.commitReplace(cloidOf(1), key));
  ledger.trackReplacement(tracker, 1001, key);
  EXPECT_TRUE(
      adds(ledger.onStreamFill(key, 9002, qty("0.2"), px("101")), "0.2", "101", "0.2", false));
  ledger.trackFills(tracker, key);
  EXPECT_TRUE(
      adds(ledger.onStreamFill(1001, 9003, qty("0.5"), px("100")), "0.5", "100", "0.9", false));
  ledger.trackFills(tracker, 1001);
  EXPECT_EQ(ledger.published(1001), qty("0.9"));
  EXPECT_EQ(ledger.published(key), qty("0.2"));
  EXPECT_EQ(tracker.get(1001)->filled, qty("0.2"));
  EXPECT_TRUE(isOrder(tracker.get(1001)->localOrder, next));
}

// Cancelled while a modify of it is in flight: its end is that modify's answer.
TEST_F(HyperliquidSameId, AReplacementCanceledUnderAModifyIsTakenAlive)
{
  const OrderId key = begin(next);
  ASSERT_TRUE(ledger.commitReplace(cloidOf(1), key));
  const auto last = ledger.beginReplace(cloidOf(1), key, makeOrder(1001, "0.3"));
  ASSERT_TRUE(last.has_value());
  ASSERT_FALSE(ledger.cancelConfirmed(key, cloidOf(1)).has_value());
  ledger.trackReplacement(tracker, 1001, key);
  EXPECT_TRUE(tracker.isActive(1001));
  EXPECT_TRUE(isOrder(tracker.get(1001)->localOrder, next));

  ASSERT_TRUE(ledger.abortReplace(cloidOf(1), *last));
  EXPECT_TRUE(ledger.canceled(key));
}

TEST_F(HyperliquidSameId, AReplacementTheTrackerHadNoRoomForIsTakenLater)
{
  const OrderId key = begin(next);
  ASSERT_TRUE(ledger.commitReplace(cloidOf(1), key));
  OrderTracker full(1);
  ASSERT_TRUE(full.onSubmitted(makeOrder(5, "1", Side::BUY, "100"), "901"));
  ledger.trackReplacement(full, 1001, key);
  ASSERT_FALSE(full.exists(1001));

  ASSERT_TRUE(full.onCanceled(5));
  ledger.trackReplacement(full, 1001, key);
  EXPECT_TRUE(full.isActive(1001));
}

// The tracker holds one order under the id: what the ledger hears of the other
// one stays out of it.
TEST_F(HyperliquidSameId, TheTrackerHearsOnlyOfTheOrderTheIdNames)
{
  const OrderId key = begin(next);
  ASSERT_TRUE(ledger.commitReplace(cloidOf(1), key));

  // Until the replacement is entered the tracker still holds the old order.
  ASSERT_TRUE(ledger.onStreamFill(key, 9001, qty("0.1"), px("101")).has_value());
  ledger.trackFills(tracker, key);
  ledger.trackOid(tracker, key, 601);
  ledger.trackRejected(tracker, key, "not entered yet");
  EXPECT_TRUE(isOrder(tracker.get(1001)->localOrder, old));
  EXPECT_EQ(tracker.get(1001)->filled, Quantity{});
  EXPECT_EQ(tracker.get(1001)->exchangeOrderId, "501");
  EXPECT_TRUE(tracker.isActive(1001));

  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 601));
  ledger.trackReplacement(tracker, 1001, key);
  EXPECT_TRUE(isOrder(tracker.get(1001)->localOrder, next));
  EXPECT_EQ(tracker.get(1001)->filled, qty("0.1"));
  EXPECT_EQ(tracker.get(1001)->exchangeOrderId, "601");

  // From here on it is the old one that stays out.
  ledger.trackCanceled(tracker, 1001);
  ledger.trackRejected(tracker, 1001, "late");
  ledger.trackOid(tracker, 1001, 502);
  EXPECT_TRUE(tracker.isActive(1001));
  EXPECT_EQ(tracker.get(1001)->exchangeOrderId, "601");

  // Entered once: the other of the two reports changes nothing.
  ASSERT_TRUE(ledger.onStreamFill(key, 9002, qty("0.1"), px("101")).has_value());
  ledger.trackFills(tracker, key);
  ledger.trackReplacement(tracker, 1001, key);
  EXPECT_EQ(tracker.get(1001)->filled, qty("0.2"));

  ledger.trackCanceled(tracker, key);
  EXPECT_EQ(tracker.getStatus(1001), OrderEventStatus::CANCELED);
}

// The cancel of the replacement is confirmed before the tracker has it.
TEST_F(HyperliquidSameId, AReplacementCanceledBeforeItIsEnteredIsEnteredCanceled)
{
  const OrderId key = begin(next);
  ASSERT_TRUE(ledger.commitReplace(cloidOf(1), key));
  ledger.trackCanceled(tracker, key);
  EXPECT_TRUE(tracker.isActive(1001));
  ledger.trackReplacement(tracker, 1001, key);
  EXPECT_TRUE(isOrder(tracker.get(1001)->localOrder, next));
  EXPECT_EQ(tracker.getStatus(1001), OrderEventStatus::CANCELED);
}

TEST_F(HyperliquidSameId, EveryReplaceOfAChainHasAKeyOfItsOwn)
{
  const OrderId second = begin(next);
  ASSERT_TRUE(ledger.commitReplace(cloidOf(1), second));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 601));
  const Order last = makeOrder(1001, "0.5", Side::BUY, "102");
  const OrderId third = begin(last);
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 701));
  EXPECT_NE(third, second);
  EXPECT_TRUE(isOrder(ledger.findById(1001), last));
  EXPECT_TRUE(isOrder(ledger.findByOid(501), old));
  EXPECT_TRUE(isOrder(ledger.findByOid(601), next));
  EXPECT_TRUE(isOrder(ledger.findByOid(701), last));
  EXPECT_EQ(ledger.size(), 3u);
}

TEST_F(HyperliquidSameId, TheKeyOfAReplaceIsNotTheIdOfAnotherOrder)
{
  const OrderId high = OrderId{1} << 63;
  const Order other = makeOrder(high, "2", Side::SELL, "105");
  ASSERT_EQ(ledger.registerOrder(cloidOf(2), other), std::optional<OrderId>{high});
  const OrderId key = begin(next);
  EXPECT_NE(key, high);
  ASSERT_TRUE(ledger.commitReplace(cloidOf(1), key));
  EXPECT_TRUE(isOrder(ledger.findById(high), other));
  EXPECT_TRUE(isOrder(ledger.findById(1001), next));
}

// An engine id names one order of the strategy, whatever it is known by here.
TEST_F(HyperliquidSameId, TheIdIsTakenForEveryOtherOrder)
{
  const OrderId key = begin(next);
  EXPECT_FALSE(ledger.registerOrder(cloidOf(2), makeOrder(1001, "1")));
  ASSERT_TRUE(ledger.commitReplace(cloidOf(1), key));
  EXPECT_FALSE(ledger.registerOrder(cloidOf(2), makeOrder(1001, "1")));

  ASSERT_TRUE(ledger.registerOrder(cloidOf(2), makeOrder(1002, "1")));
  EXPECT_FALSE(ledger.beginReplace(cloidOf(2), 1002, makeOrder(1001, "1")));
  EXPECT_FALSE(ledger.replaceOrder(cloidOf(2), makeOrder(1001, "1")));
  EXPECT_FALSE(ledger.beginReplace(cloidOf(1), 1001, makeOrder(1003, "1")))
      << "the order it names was replaced";

  // The old order's end frees nothing, nor does a cancel of the new one.
  ASSERT_TRUE(ledger.claimStatus(key, OrderEventStatus::CANCELED));
  ledger.complete(key);
  EXPECT_FALSE(ledger.registerOrder(cloidOf(3), makeOrder(1001, "1")));
}

TEST_F(HyperliquidSameId, TheIdOfARejectedReplacementCanBeSentAgain)
{
  const OrderId key = begin(next);
  ASSERT_TRUE(ledger.commitReplace(cloidOf(1), key));
  ASSERT_TRUE(ledger.claimStatus(key, OrderEventStatus::REJECTED));
  ledger.complete(key);

  const Order fresh = makeOrder(1001, "2", Side::BUY, "99");
  const auto freshKey = ledger.registerOrder(cloidOf(2), fresh);
  ASSERT_TRUE(freshKey.has_value());
  EXPECT_NE(*freshKey, key);
  EXPECT_NE(*freshKey, 1001u);
  EXPECT_TRUE(isOrder(ledger.findById(1001), fresh));
  EXPECT_TRUE(isOrder(ledger.findByCloid(cloidOf(1)), next));
  EXPECT_TRUE(isOrder(ledger.findByOid(501), old));
  ASSERT_TRUE(ledger.bindOid(cloidOf(2), 701));
  EXPECT_TRUE(isOrder(ledger.findByOid(701), fresh));

  // The tracker takes the order that was sent, not the one before it.
  OrderTracker other;
  ASSERT_TRUE(other.onSubmitted(fresh, "701", cloidOf(2)));
  ASSERT_TRUE(ledger.onStreamFill(*freshKey, 9001, qty("0.7"), px("99")).has_value());
  ASSERT_TRUE(ledger.onStreamFill(key, 9002, qty("0.1"), px("101")).has_value());
  ledger.trackFills(other, key);
  EXPECT_EQ(other.get(1001)->filled, Quantity{});
  ledger.trackFills(other, *freshKey);
  EXPECT_EQ(other.get(1001)->filled, qty("0.7"));
}

TEST_F(HyperliquidSameId, TheIdOutlivesTheOldOrdersEntryAndIsForgottenWithTheLast)
{
  const auto t0 = Clock::now();
  const OrderId key = begin(next);
  ASSERT_TRUE(ledger.commitReplace(cloidOf(1), key, t0));
  ASSERT_TRUE(ledger.registerOrder(cloidOf(2), makeOrder(1002, "1")));
  ledger.complete(1002, t0 + seconds{61});
  ASSERT_FALSE(ledger.knows(1001));
  EXPECT_TRUE(isOrder(ledger.findById(1001), next));
  EXPECT_FALSE(ledger.registerOrder(cloidOf(3), makeOrder(1001, "1")));
  ledger.trackReplacement(tracker, 1001, key);
  EXPECT_TRUE(isOrder(tracker.get(1001)->localOrder, next));

  ledger.complete(key, t0 + seconds{62});
  ASSERT_TRUE(ledger.registerOrder(cloidOf(4), makeOrder(1004, "1")));
  ledger.complete(1004, t0 + seconds{200});
  EXPECT_FALSE(ledger.findById(1001).has_value());
  EXPECT_EQ(ledger.registerOrder(cloidOf(5), makeOrder(1001, "1")), std::optional<OrderId>{1001});
}

// The venue's oids only grow, so one that is not above the replaced order's own
// is not the replacement's, with the replaced order forgotten as much as with
// it remembered.
TEST(HyperliquidOrderLedger, TheOidOfAForgottenOrderIsNotTakenForItsReplacements)
{
  HyperliquidOrderLedger ledger(seconds{60}, 0);
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1001, "1")));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 501));
  const Order second = makeOrder(1002, "1");
  ASSERT_TRUE(ledger.replaceOrder(cloidOf(1), second));
  ASSERT_FALSE(ledger.knows(1001));
  EXPECT_FALSE(ledger.find(cloidOf(1), 501).has_value());
  EXPECT_FALSE(ledger.bindOid(cloidOf(1), 501));
  EXPECT_EQ(ledger.possibleOwners(cloidOf(1), 501), 0u);
  EXPECT_FALSE(ledger.oidOf(1002).has_value());

  // The same through a replacement whose own oid was never heard, and with a
  // replace in flight, which that oid does not commit.
  const Order third = makeOrder(1003, "1");
  ASSERT_TRUE(ledger.replaceOrder(cloidOf(1), third));
  ASSERT_TRUE(ledger.beginReplace(cloidOf(1), 1003, makeOrder(1004, "1")));
  EXPECT_FALSE(ledger.find(cloidOf(1), 501).has_value());
  EXPECT_FALSE(ledger.bindOid(cloidOf(1), 501));
  EXPECT_TRUE(ledger.replacePending(1003));

  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 502));
  EXPECT_TRUE(isOrder(ledger.findByOid(502), third));
}

// The stream publishes from its thread while the executor enters the order into
// the tracker and publishes from another: whatever the interleaving, the tracker
// ends at what was published.
TEST(HyperliquidOrderLedgerThreads, EveryQuantityReachesTheTrackerOnceFromBothThreads)
{
  constexpr int kRounds = 200;
  constexpr int kFills = 50;
  for (int round = 0; round < kRounds; ++round)
  {
    const bool withOid = round % 2 == 0;
    HyperliquidOrderLedger ledger;
    OrderTracker tracker;
    const OrderId id = 5000 + static_cast<OrderId>(round);
    const Order order = makeOrder(id, "100");
    ASSERT_TRUE(ledger.registerOrder(cloidOf(id), order));
    std::atomic<bool> go{false};
    const auto fills = [&](uint64_t firstTid)
    {
      for (int i = 0; i < kFills; ++i)
      {
        ledger.onStreamFill(id, firstTid + i, qty("0.5"), px("100"));
        ledger.trackFills(tracker, id);
      }
    };
    std::thread stream(
        [&]
        {
          while (!go.load())
          {
          }
          fills(9000);
        });
    std::thread executor(
        [&]
        {
          while (!go.load())
          {
          }
          for (int spin = 0; spin < round % 17; ++spin)
          {
            std::this_thread::yield();
          }
          tracker.onSubmitted(order, withOid ? "501" : "", cloidOf(id));
          fills(19000);
        });
    go.store(true);
    stream.join();
    executor.join();
    ASSERT_EQ(ledger.published(id), qty("50"));
    ASSERT_EQ(tracker.get(id)->filled, qty("50")) << "round " << round;
  }
}

// Status claims: the sequence the bus can see, whichever thread claims first.

namespace
{

using S = OrderEventStatus;

struct Claims
{
  HyperliquidOrderLedger ledger;
  OrderId id{1};

  Claims() { EXPECT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1, "1"))); }

  bool claim(S s) { return ledger.claimStatus(id, s); }
};

}  // namespace

TEST(HyperliquidOrderLedgerStatus, AnUnknownOrderClaimsNothing)
{
  HyperliquidOrderLedger ledger;
  EXPECT_FALSE(ledger.claimStatus(7, S::SUBMITTED));
  EXPECT_FALSE(ledger.claimStatus(7, S::REJECTED));
  EXPECT_FALSE(ledger.terminalStatus(7).has_value());
}

TEST(HyperliquidOrderLedgerStatus, TheInlineRefusalAndTheStreamsRejectGoOutOnce)
{
  Claims c;
  EXPECT_TRUE(c.claim(S::REJECTED));
  EXPECT_FALSE(c.claim(S::REJECTED));
  ASSERT_TRUE(c.ledger.terminalStatus(c.id).has_value());
  EXPECT_EQ(*c.ledger.terminalStatus(c.id), S::REJECTED);
}

TEST(HyperliquidOrderLedgerStatus, OneTerminalStatusAndNoStatusAfterIt)
{
  for (S first : {S::FILLED, S::CANCELED, S::REJECTED, S::EXPIRED, S::REPLACED})
  {
    Claims c;
    EXPECT_TRUE(c.claim(first));
    for (S later : {S::FILLED, S::CANCELED, S::REJECTED, S::EXPIRED, S::REPLACED, S::SUBMITTED,
                    S::ACCEPTED, S::PENDING_TRIGGER, S::TRIGGERED, S::PENDING_CANCEL,
                    S::REPLACE_REJECTED, S::TRAILING_UPDATED})
    {
      EXPECT_FALSE(c.claim(later))
          << static_cast<int>(later) << " after " << static_cast<int>(first);
    }
    EXPECT_EQ(c.ledger.terminalStatus(c.id), first);
  }
}

TEST(HyperliquidOrderLedgerStatus, FillsAreNotGatedEvenAfterTheEnd)
{
  Claims c;
  EXPECT_TRUE(c.claim(S::PARTIALLY_FILLED));
  EXPECT_TRUE(c.claim(S::SUBMITTED)) << "a fill is not a status: SUBMITTED may still follow it";
  EXPECT_TRUE(c.claim(S::CANCELED));
  EXPECT_TRUE(c.claim(S::PARTIALLY_FILLED)) << "a fill that happened before the cancel";
  EXPECT_EQ(c.ledger.terminalStatus(c.id), S::CANCELED);
}

TEST(HyperliquidOrderLedgerStatus, SubmittedOnceAndNeverAfterALaterStatus)
{
  {
    Claims c;
    EXPECT_TRUE(c.claim(S::SUBMITTED));
    EXPECT_FALSE(c.claim(S::SUBMITTED));
    EXPECT_TRUE(c.claim(S::ACCEPTED));
  }
  for (S earlier :
       {S::ACCEPTED, S::PENDING_TRIGGER, S::TRIGGERED, S::PENDING_CANCEL, S::FILLED, S::CANCELED})
  {
    Claims c;
    EXPECT_TRUE(c.claim(earlier));
    EXPECT_FALSE(c.claim(S::SUBMITTED)) << "SUBMITTED after " << static_cast<int>(earlier);
  }
}

TEST(HyperliquidOrderLedgerStatus, ATriggerOrderIsPendingNotAccepted)
{
  {
    Claims c;
    EXPECT_TRUE(c.claim(S::SUBMITTED));
    EXPECT_TRUE(c.claim(S::PENDING_TRIGGER));
    EXPECT_FALSE(c.claim(S::PENDING_TRIGGER));
    EXPECT_FALSE(c.claim(S::ACCEPTED)) << "ACCEPTED after PENDING_TRIGGER";
    EXPECT_TRUE(c.claim(S::TRIGGERED));
    EXPECT_FALSE(c.claim(S::TRIGGERED));
    EXPECT_FALSE(c.claim(S::PENDING_TRIGGER)) << "PENDING_TRIGGER after TRIGGERED";
  }
  {
    Claims c;
    EXPECT_TRUE(c.claim(S::ACCEPTED));
    EXPECT_FALSE(c.claim(S::ACCEPTED));
    EXPECT_FALSE(c.claim(S::PENDING_TRIGGER)) << "PENDING_TRIGGER after ACCEPTED";
  }
  {
    Claims c;
    EXPECT_TRUE(c.claim(S::TRIGGERED));
    EXPECT_FALSE(c.claim(S::PENDING_TRIGGER));
  }
}

TEST(HyperliquidOrderLedgerStatus, TheTerminalStatusIsKeptAfterTheOrderCompletes)
{
  HyperliquidOrderLedger ledger(seconds{60}, 10);
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1, "1")));
  const auto t0 = Clock::now();
  EXPECT_TRUE(ledger.claimStatus(1, S::CANCELED));
  ledger.complete(1, t0);
  EXPECT_FALSE(ledger.claimStatus(1, S::CANCELED));
  EXPECT_EQ(ledger.terminalStatus(1), S::CANCELED);
  // Eviction forgets it with the order.
  ASSERT_TRUE(ledger.registerOrder(cloidOf(2), makeOrder(2, "1")));
  ledger.complete(2, t0 + seconds{120});
  EXPECT_FALSE(ledger.knows(1));
  EXPECT_FALSE(ledger.terminalStatus(1).has_value());
}

// The replace is reported on the old order, so a replacement's sequence on
// the bus starts with its ACCEPTED or its fills: its SUBMITTED is claimed,
// for no one to publish, when it takes over the cloid, whichever way it does.
TEST(HyperliquidOrderLedgerStatus, AReplacementStartsWithItsSubmittedClaimed)
{
  enum class Way
  {
    Commit,
    BindOfItsOid,
    ReplaceOrder,
  };
  for (const Way way : {Way::Commit, Way::BindOfItsOid, Way::ReplaceOrder})
  {
    SCOPED_TRACE(static_cast<int>(way));
    HyperliquidOrderLedger ledger;
    ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1, "1")));
    ASSERT_TRUE(ledger.bindOid(cloidOf(1), 100));
    EXPECT_TRUE(ledger.claimStatus(1, S::SUBMITTED));
    EXPECT_TRUE(ledger.claimStatus(1, S::ACCEPTED));
    switch (way)
    {
      case Way::Commit:
        ASSERT_TRUE(ledger.beginReplace(cloidOf(1), 1, makeOrder(2, "1")));
        EXPECT_FALSE(ledger.claimStatus(2, S::ACCEPTED))
            << "the pending replacement is not an order yet";
        ASSERT_TRUE(ledger.commitReplace(cloidOf(1), 2));
        break;
      case Way::BindOfItsOid:
        ASSERT_TRUE(ledger.beginReplace(cloidOf(1), 1, makeOrder(2, "1")));
        ASSERT_TRUE(ledger.bindOid(cloidOf(1), 101));
        ASSERT_EQ(ledger.findByOid(101)->id, 2u);
        break;
      case Way::ReplaceOrder:
        ASSERT_TRUE(ledger.replaceOrder(cloidOf(1), makeOrder(2, "1")));
        break;
    }
    EXPECT_FALSE(ledger.claimStatus(2, S::SUBMITTED));
    EXPECT_TRUE(ledger.claimStatus(2, S::ACCEPTED));
    EXPECT_FALSE(ledger.terminalStatus(2).has_value());
  }
}

// However the replace commits, the old order's end is REPLACED, claimed at
// the commit, and the event is handed to exactly one publisher.
TEST(HyperliquidOrderLedgerStatus, AReplaceClaimsReplacedAsTheOldOrdersEndAndHandsItOverOnce)
{
  enum class Way
  {
    Commit,
    BindOfItsOid,
    ReplaceOrder,
  };
  for (const Way way : {Way::Commit, Way::BindOfItsOid, Way::ReplaceOrder})
  {
    SCOPED_TRACE(static_cast<int>(way));
    HyperliquidOrderLedger ledger;
    const Order old = makeOrder(1, "1", Side::BUY, "100");
    const Order replacement = makeOrder(2, "0.5", Side::BUY, "101");
    ASSERT_TRUE(ledger.registerOrder(cloidOf(1), old));
    ASSERT_TRUE(ledger.bindOid(cloidOf(1), 100));
    ASSERT_TRUE(ledger.claimStatus(1, S::SUBMITTED));
    ASSERT_TRUE(ledger.onStreamFill(1, 9001, qty("0.25"), px("100")).has_value());
    if (way != Way::ReplaceOrder)
    {
      ASSERT_TRUE(ledger.beginReplace(cloidOf(1), 1, replacement));
      EXPECT_FALSE(ledger.takeReplace(1).has_value()) << "nothing is due while it is pending";
      EXPECT_FALSE(ledger.terminalStatus(1).has_value());
    }
    switch (way)
    {
      case Way::Commit:
        ASSERT_TRUE(ledger.commitReplace(cloidOf(1), 2));
        break;
      case Way::BindOfItsOid:
        ASSERT_TRUE(ledger.bindOid(cloidOf(1), 101));
        break;
      case Way::ReplaceOrder:
        ASSERT_TRUE(ledger.replaceOrder(cloidOf(1), replacement));
        break;
    }
    EXPECT_EQ(ledger.terminalStatus(1), S::REPLACED);
    EXPECT_FALSE(ledger.claimStatus(1, S::CANCELED)) << "the venue's cancel of it is no end";
    EXPECT_FALSE(ledger.claimStatus(1, S::REPLACED));
    EXPECT_FALSE(ledger.takeReplace(2).has_value());

    const auto due = ledger.takeReplace(1);
    ASSERT_TRUE(due.has_value());
    Order expectedOld = old;
    expectedOld.filledQuantity = qty("0.25");
    EXPECT_TRUE(isOrder(due->order, expectedOld));
    EXPECT_TRUE(isOrder(due->newOrder, replacement));
    EXPECT_FALSE(ledger.takeReplace(1).has_value()) << "handed over once";
    EXPECT_FALSE(ledger.terminalStatus(2).has_value());
  }
}

TEST(HyperliquidOrderLedgerStatus, AModifyGivenUpOrNeverBegunHasNoReplacedDue)
{
  HyperliquidOrderLedger ledger;
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1, "1")));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 100));
  EXPECT_FALSE(ledger.takeReplace(1).has_value());
  ASSERT_TRUE(ledger.beginReplace(cloidOf(1), 1, makeOrder(2, "1")));
  ASSERT_TRUE(ledger.abortReplace(cloidOf(1), 2));
  EXPECT_FALSE(ledger.bindOid(cloidOf(1), 101));
  EXPECT_FALSE(ledger.takeReplace(1).has_value());
  EXPECT_FALSE(ledger.terminalStatus(1).has_value());
  EXPECT_TRUE(ledger.claimStatus(1, S::CANCELED));
  EXPECT_FALSE(ledger.takeReplace(7).has_value());
}

// A refusal of a request about the order (a modify refused, or a cancel or
// modify the client-side rate limit held back) says nothing of the order's
// own life. An order whose answer was lost can be refused so before either
// door has heard of it, and its SUBMITTED must still go out.
TEST(HyperliquidOrderLedgerStatus, ARefusedRequestAboutTheOrderDoesNotBarItsSubmitted)
{
  for (const S refusal : {S::REPLACE_REJECTED, S::REJECTED_RATE_LIMIT})
  {
    SCOPED_TRACE(static_cast<int>(refusal));
    HyperliquidOrderLedger ledger;
    ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1, "1")));
    EXPECT_TRUE(ledger.claimStatus(1, refusal));
    EXPECT_TRUE(ledger.claimStatus(1, S::SUBMITTED));
    EXPECT_FALSE(ledger.claimStatus(1, S::SUBMITTED));
    EXPECT_TRUE(ledger.claimStatus(1, S::ACCEPTED));
    EXPECT_TRUE(ledger.claimStatus(1, refusal)) << "a refusal can repeat";
    EXPECT_FALSE(ledger.terminalStatus(1).has_value());
  }
}

// The venue carried out a modify of the order, so it had the order: a
// replace of an order no SUBMITTED was claimed for yet (its answer was lost,
// and the stream reported nothing of it before the replace) claims SUBMITTED
// with REPLACED, and the publisher puts it ahead of the REPLACED.
TEST(HyperliquidOrderLedgerStatus, AReplaceOfAnOrderWithNoSubmittedYetLeadsWithIt)
{
  for (const bool submittedBefore : {false, true})
  {
    SCOPED_TRACE(submittedBefore);
    HyperliquidOrderLedger ledger;
    ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1, "1")));
    ASSERT_TRUE(ledger.bindOid(cloidOf(1), 100));
    if (submittedBefore)
    {
      ASSERT_TRUE(ledger.claimStatus(1, S::SUBMITTED));
    }
    ASSERT_TRUE(ledger.claimStatus(1, S::REPLACE_REJECTED));
    ASSERT_TRUE(ledger.beginReplace(cloidOf(1), 1, makeOrder(2, "1")));
    ASSERT_TRUE(ledger.bindOid(cloidOf(1), 101));
    EXPECT_FALSE(ledger.claimStatus(1, S::SUBMITTED));
    const auto due = ledger.takeReplace(1);
    ASSERT_TRUE(due.has_value());
    EXPECT_EQ(due->submitted, !submittedBefore);
  }
}

// The venue carries out a modify only of a live order, but this process can
// have claimed the order's end first (a report it read before the modify's
// frame). That end stands, and no REPLACED follows it.
TEST(HyperliquidOrderLedgerStatus, AnOrderWhoseEndWasClaimedGetsNoReplaced)
{
  HyperliquidOrderLedger ledger;
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1, "1")));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 100));
  ASSERT_TRUE(ledger.beginReplace(cloidOf(1), 1, makeOrder(2, "1")));
  ASSERT_TRUE(ledger.claimStatus(1, S::CANCELED));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 101));
  EXPECT_TRUE(ledger.replaced(1));
  EXPECT_EQ(ledger.terminalStatus(1), S::CANCELED);
  EXPECT_FALSE(ledger.takeReplace(1).has_value());
}

// A bound of zero finished orders forgets the old order at the commit; its
// REPLACED is still handed over.
TEST(HyperliquidOrderLedgerStatus, TheReplacedDueOutlivesTheOldOrdersEntry)
{
  HyperliquidOrderLedger ledger(hours{24}, 0);
  ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1, "1")));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 100));
  ASSERT_TRUE(ledger.beginReplace(cloidOf(1), 1, makeOrder(2, "1", Side::BUY, "101")));
  ASSERT_TRUE(ledger.bindOid(cloidOf(1), 101));
  EXPECT_FALSE(ledger.knows(1));
  const auto due = ledger.takeReplace(1);
  ASSERT_TRUE(due.has_value());
  EXPECT_EQ(due->order.id, 1u);
  EXPECT_EQ(due->newOrder.id, 2u);
  EXPECT_FALSE(ledger.takeReplace(1).has_value());
}

// The executor commits by the modify's answer while the stream binds the new
// oid from the venue's frame, each taking the REPLACED due after its step.
// One of them gets it.
TEST(HyperliquidOrderLedgerThreads, TwoDoorsCommittingOneReplaceHandOverOneReplaced)
{
  constexpr int kRounds = 500;
  for (int round = 0; round < kRounds; ++round)
  {
    HyperliquidOrderLedger ledger;
    ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1, "1")));
    ASSERT_TRUE(ledger.bindOid(cloidOf(1), 100));
    ASSERT_TRUE(ledger.beginReplace(cloidOf(1), 1, makeOrder(2, "1")));
    std::atomic<bool> go{false};
    std::atomic<int> taken{0};
    std::thread executor(
        [&]
        {
          while (!go.load())
          {
          }
          ledger.commitReplace(cloidOf(1), 2);
          taken += ledger.takeReplace(1) ? 1 : 0;
        });
    std::thread stream(
        [&]
        {
          while (!go.load())
          {
          }
          ledger.bindOid(cloidOf(1), 101);
          taken += ledger.takeReplace(1) ? 1 : 0;
        });
    go.store(true);
    executor.join();
    stream.join();
    ASSERT_EQ(taken.load(), 1) << "round " << round;
    ASSERT_EQ(ledger.findByOid(101)->id, 2u) << "round " << round;
  }
}

TEST(HyperliquidOrderLedgerTurn, ASecondThreadWaitsForTheHoldersRelease)
{
  HyperliquidOrderLedger ledger(hours{24}, 250'000, seconds{10});
  std::atomic<bool> released{false};
  std::atomic<bool> heldAfterRelease{false};
  auto holder = std::make_optional(ledger.turn(1));
  ASSERT_TRUE(holder->held());
  std::thread other(
      [&]
      {
        const auto turn = ledger.turn(1);
        heldAfterRelease = turn.held() && released.load();
      });
  std::this_thread::sleep_for(milliseconds{20});
  released = true;
  holder.reset();
  other.join();
  EXPECT_TRUE(heldAfterRelease.load());
}

TEST(HyperliquidOrderLedgerTurn, EachOrderHasATurnOfItsOwn)
{
  HyperliquidOrderLedger ledger(hours{24}, 250'000, seconds{10});
  const auto first = ledger.turn(1);
  ASSERT_TRUE(first.held());
  bool otherHeld = false;
  std::thread other(
      [&]
      {
        otherHeld = ledger.turn(2).held();
      });
  other.join();
  EXPECT_TRUE(otherHeld);
}

TEST(HyperliquidOrderLedgerTurn, TheWaitIsBoundedAndANotHeldTurnReleasesNothing)
{
  constexpr milliseconds kWait{50};
  HyperliquidOrderLedger ledger(hours{24}, 250'000, kWait);
  auto holder = std::make_optional(ledger.turn(1));
  ASSERT_TRUE(holder->held());
  std::thread other(
      [&]
      {
        const auto start = std::chrono::steady_clock::now();
        {
          const auto turn = ledger.turn(1);
          const auto waited = std::chrono::steady_clock::now() - start;
          EXPECT_FALSE(turn.held());
          EXPECT_GE(waited, kWait);
          EXPECT_LT(waited, seconds{5});
        }
        EXPECT_FALSE(ledger.turn(1).held()) << "the holder still holds it";
      });
  other.join();
  holder.reset();
  std::thread after(
      [&]
      {
        EXPECT_TRUE(ledger.turn(1).held());
      });
  after.join();
}

TEST(HyperliquidOrderLedgerTurn, TheHolderTakesItAgainAndHoldsItUntilItsLastRelease)
{
  HyperliquidOrderLedger ledger(hours{24}, 250'000, milliseconds{20});
  auto outer = std::make_optional(ledger.turn(1));
  auto inner = std::make_optional(ledger.turn(1));
  ASSERT_TRUE(outer->held());
  ASSERT_TRUE(inner->held()) << "taken again at once by its holder";
  auto heldElsewhere = [&]
  {
    bool held = false;
    std::thread other(
        [&]
        {
          held = ledger.turn(1).held();
        });
    other.join();
    return held;
  };
  inner.reset();
  EXPECT_FALSE(heldElsewhere());
  HyperliquidOrderLedger::Turn moved = std::move(*outer);
  outer.reset();
  EXPECT_FALSE(heldElsewhere()) << "a moved-from turn releases nothing";
  moved = HyperliquidOrderLedger::Turn{};
  EXPECT_TRUE(heldElsewhere());
}

// Two threads claim and publish for the same order, pausing between claim and
// publish. Under the order's turn the bus still shows events in claim order:
// one SUBMITTED first, one terminal status last.
TEST(HyperliquidOrderLedgerThreads, UnderTheTurnTheBusFollowsTheClaimOrder)
{
  constexpr int kRounds = 20;
  constexpr OrderId kOrders = 200;
  for (int round = 0; round < kRounds; ++round)
  {
    HyperliquidOrderLedger ledger(hours{24}, 250'000, seconds{10});
    for (OrderId id = 1; id <= kOrders; ++id)
    {
      ASSERT_TRUE(ledger.registerOrder(cloidOf(id), makeOrder(id, "1")));
    }
    std::mutex logs;
    std::vector<std::vector<S>> claimed(kOrders + 1);
    std::vector<std::vector<S>> bus(kOrders + 1);
    std::barrier sync(2);
    auto door = [&](std::vector<S> script)
    {
      for (OrderId id = 1; id <= kOrders; ++id)
      {
        sync.arrive_and_wait();
        const auto turn = ledger.turn(id);
        for (const S s : script)
        {
          if (!ledger.claimStatus(id, s))
          {
            continue;
          }
          {
            std::lock_guard lock(logs);
            claimed[id].push_back(s);
          }
          std::this_thread::yield();
          std::lock_guard lock(logs);
          bus[id].push_back(s);
        }
      }
    };
    std::thread executor(door, std::vector<S>{S::SUBMITTED, S::REJECTED});
    std::thread stream(door, std::vector<S>{S::SUBMITTED, S::ACCEPTED, S::CANCELED});
    executor.join();
    stream.join();
    for (OrderId id = 1; id <= kOrders; ++id)
    {
      ASSERT_EQ(bus[id], claimed[id]) << "round " << round << " order " << id;
      ASSERT_GE(bus[id].size(), 2u);
      ASSERT_EQ(bus[id].front(), S::SUBMITTED);
      ASSERT_EQ(std::count(bus[id].begin(), bus[id].end(), S::SUBMITTED), 1);
      ASSERT_TRUE(bus[id].back() == S::REJECTED || bus[id].back() == S::CANCELED);
    }
  }
}

TEST(HyperliquidOrderLedgerThreads, TwoDoorsRacingForTheEndPublishOneTerminalStatus)
{
  constexpr int kRounds = 500;
  for (int round = 0; round < kRounds; ++round)
  {
    HyperliquidOrderLedger ledger;
    ASSERT_TRUE(ledger.registerOrder(cloidOf(1), makeOrder(1, "1")));
    std::atomic<bool> go{false};
    std::atomic<int> wins{0};
    auto door = [&](S first, S second)
    {
      while (!go.load())
      {
      }
      wins += ledger.claimStatus(1, first) ? 1 : 0;
      wins += ledger.claimStatus(1, second) ? 1 : 0;
    };
    std::thread executor(door, S::SUBMITTED, S::REJECTED);
    std::thread stream(door, S::ACCEPTED, S::CANCELED);
    go.store(true);
    executor.join();
    stream.join();
    const auto terminal = ledger.terminalStatus(1);
    ASSERT_TRUE(terminal.has_value());
    ASSERT_TRUE(*terminal == S::REJECTED || *terminal == S::CANCELED);
    // At most SUBMITTED and ACCEPTED before it, never both terminals.
    ASSERT_LE(wins.load(), 3) << "round " << round;
    ASSERT_GE(wins.load(), 2) << "round " << round;
  }
}
