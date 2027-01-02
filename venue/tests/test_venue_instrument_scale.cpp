/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * SymbolConfig::priceScale and qtyScale say how many raw units are in one unit
 * of an instrument's price and quantity. The engine, the ledger and the SBE
 * protocol count in raws; FIX, JSON and the control panel carry decimals. Here:
 * a decimal is the same price and the same quantity whichever way it comes in
 * or goes out, at every scale, and at 1e8 nothing is different from a venue
 * without scales. The same over sockets is in
 * test_venue_instrument_scale_wire.cpp.
 */

#include "lrvx-venue/control_api.h"
#include "lrvx-venue/control_plane.h"
#include "lrvx-venue/fix_codec.h"
#include "lrvx-venue/fix_md_codec.h"
#include "lrvx-venue/ledger.h"
#include "lrvx-venue/matching_book.h"
#include "lrvx-venue/matching_engine.h"
#include "lrvx-venue/messages.h"
#include "lrvx-venue/rest_json.h"
#include "lrvx-venue/sbe_order_entry_codec.h"
#include "lrvx-venue/symbol_scales.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;

namespace
{

constexpr int64_t k1e4 = 10'000;
constexpr int64_t k1e6 = 1'000'000;
constexpr int64_t k1e8 = 100'000'000;
constexpr int64_t k1e10 = 10'000'000'000;
constexpr int64_t k1e12 = 1'000'000'000'000;
constexpr int64_t k1e18 = 1'000'000'000'000'000'000;
constexpr int64_t kMost = std::numeric_limits<int64_t>::max();

constexpr SymbolId kSymbol = 1;
constexpr SymbolId kOther = 2;
constexpr SymbolId kThird = 3;
constexpr AssetId kMoney = 1;

constexpr AssetId coinOf(SymbolId id) { return static_cast<AssetId>(100 + id); }

// Every price the tests use, in raws of each scale.
struct PriceRaws
{
  int64_t scale;
  int64_t p12_25;
  int64_t p12_5;
  int64_t p12_75;
  int64_t p13_25;
  int64_t p13_5;
  int64_t p0_75;
  int64_t p0_01;
};
constexpr PriceRaws kPrices[] = {
    {k1e6, 12'250'000, 12'500'000, 12'750'000, 13'250'000, 13'500'000, 750'000, 10'000},
    {k1e8, 1'225'000'000, 1'250'000'000, 1'275'000'000, 1'325'000'000, 1'350'000'000, 75'000'000,
     1'000'000},
    {k1e12, 12'250'000'000'000, 12'500'000'000'000, 12'750'000'000'000, 13'250'000'000'000,
     13'500'000'000'000, 750'000'000'000, 10'000'000'000},
};

// Every quantity the tests use, in raws of each scale.
struct QtyRaws
{
  int64_t scale;
  int64_t q1000;
  int64_t q700;
  int64_t q40;
  int64_t q3;
};
constexpr QtyRaws kQuantities[] = {
    {1, 1'000, 700, 40, 3},
    {k1e4, 10'000'000, 7'000'000, 400'000, 30'000},
    {k1e8, 100'000'000'000, 70'000'000'000, 4'000'000'000, 300'000'000},
    {k1e10, 10'000'000'000'000, 7'000'000'000'000, 400'000'000'000, 30'000'000'000},
};

SymbolConfig spot(SymbolId id, int64_t priceScale, int64_t qtyScale)
{
  SymbolConfig c;
  c.id = id;
  c.priceScale = priceScale;
  c.qtyScale = qtyScale;
  c.baseAsset = coinOf(id);
  c.quoteAsset = kMoney;
  return c;
}

SymbolConfig perp(SymbolId id, int64_t priceScale, int64_t qtyScale)
{
  SymbolConfig c = spot(id, priceScale, qtyScale);
  c.linearPerp = true;
  return c;
}

SymbolScales tableOf(std::initializer_list<SymbolConfig> instruments)
{
  SymbolScales t;
  for (const SymbolConfig& c : instruments)
  {
    t.add(c);
  }
  return t;
}

SymbolScales tableOf(int64_t priceScale, int64_t qtyScale)
{
  return tableOf({spot(kSymbol, priceScale, qtyScale)});
}

void atEveryScale(
    const std::function<void(const SymbolScales&, const PriceRaws&, const QtyRaws&)>& check)
{
  for (const PriceRaws& p : kPrices)
  {
    for (const QtyRaws& q : kQuantities)
    {
      SCOPED_TRACE("priceScale " + std::to_string(p.scale) + ", qtyScale " +
                   std::to_string(q.scale));
      check(tableOf(p.scale, q.scale), p, q);
    }
  }
}

// FIX messages are written here with '|' for SOH.
std::string wire(std::string text)
{
  std::replace(text.begin(), text.end(), '|', FixCodec::SOH);
  return text;
}
std::string readable(std::string message)
{
  std::replace(message.begin(), message.end(), FixCodec::SOH, '|');
  return message;
}

// Without 8, 9 and 10: the part that does not depend on its own length.
std::string bodyOf(const std::string& message)
{
  const std::string text = readable(message);
  const size_t from = text.find("|35=");
  const size_t to = text.rfind("|10=");
  if (from == std::string::npos || to == std::string::npos)
  {
    return "not a whole message: " + text;
  }
  return text.substr(from + 1, to - from);
}

template <class T>
T commandOf(const std::optional<InboundCommand>& cmd, const std::string& source,
            const std::string& why)
{
  if (!cmd || !std::holds_alternative<T>(*cmd))
  {
    ADD_FAILURE() << source << (cmd ? " is another command" : " was refused: " + why);
    return T{};
  }
  return std::get<T>(*cmd);
}

template <class T>
T fromFix(const SymbolScales& scales, const std::string& text)
{
  std::string why;
  const auto cmd = FixCodec::decode(scales, wire(text), &why);
  return commandOf<T>(cmd, text, why);
}

template <class T>
T fromJson(const SymbolScales& scales, const std::string& text)
{
  const char* why = nullptr;
  const auto cmd = RestJson::decode(scales, text, why);
  return commandOf<T>(cmd, text, why == nullptr ? "" : why);
}

template <class T>
T overSbe(const T& sent)
{
  std::vector<uint8_t> frame;
  SbeOrderEntryCodec::encode(InboundCommand{sent}, frame);
  return commandOf<T>(SbeOrderEntryCodec::decode(frame.data(), frame.size()), "the SBE frame", "");
}

// Why FIX refused it; a failure when it did not.
std::string refusalOf(const SymbolScales& scales, const std::string& text)
{
  std::string why;
  EXPECT_FALSE(FixCodec::decode(scales, wire(text), &why).has_value()) << text;
  return why;
}

::testing::AssertionResult names(const std::string& why, const std::string& field)
{
  if (why.find(field) != std::string::npos)
  {
    return ::testing::AssertionSuccess();
  }
  return ::testing::AssertionFailure() << "\"" << why << "\" does not name " << field;
}

using Raws = std::vector<int64_t>;

// Price, stop, quantity, peak.
Raws rawsOf(const NewOrder& o)
{
  return {o.price.raw(), o.triggerPrice.raw(), o.quantity.raw(), o.visibleQuantity.raw()};
}
Raws rawsOf(const ModifyOrder& m) { return {m.newPrice.raw(), m.newQty.raw()}; }
Raws rawsOf(const QuoteLadder& l)
{
  Raws all;
  for (size_t i = 0; i < l.levels && i < kQuoteLadderLevels; ++i)
  {
    const QuoteLadderLevel& v = l.level[i];
    all.insert(all.end(), {v.bidPrice.raw(), v.bidQty.raw(), v.askPrice.raw(), v.askQty.raw()});
  }
  return all;
}

// ---- the table ----

TEST(InstrumentScaleTable, KnowsTheScalesOfEveryInstrumentAdded)
{
  SymbolScales t;
  t.add(spot(1, k1e6, k1e4)).add(spot(2, k1e12, k1e10)).add(spot(3, k1e8, 1));

  EXPECT_EQ(t.of(1).price, 1'000'000);
  EXPECT_EQ(t.of(1).qty, 10'000);
  EXPECT_EQ(t.of(2).price, 1'000'000'000'000);
  EXPECT_EQ(t.of(2).qty, 10'000'000'000);
  EXPECT_EQ(t.of(3).price, 100'000'000);
  EXPECT_EQ(t.of(3).qty, 1);
}

TEST(InstrumentScaleTable, AnInstrumentNobodyAddedIsAtOneHundredMillion)
{
  EXPECT_EQ(SymbolScales{}.of(1).price, 100'000'000);
  EXPECT_EQ(SymbolScales{}.of(1).qty, 100'000'000);
  const SymbolScales t = tableOf(k1e6, k1e4);
  EXPECT_EQ(t.of(kOther).price, 100'000'000);
  EXPECT_EQ(t.of(kOther).qty, 100'000'000);
}

TEST(InstrumentScaleTable, IsStandardUntilOneInstrumentHasAScaleOfItsOwn)
{
  EXPECT_TRUE(SymbolScales{}.standard());
  EXPECT_TRUE(tableOf({spot(1, k1e8, k1e8), perp(2, k1e8, k1e8)}).standard());
  EXPECT_FALSE(tableOf({spot(1, k1e6, k1e8)}).standard());
  EXPECT_FALSE(tableOf({spot(1, k1e8, k1e4)}).standard());
  EXPECT_FALSE(tableOf({spot(1, k1e8, k1e4), spot(2, k1e8, k1e8)}).standard());
  EXPECT_FALSE(tableOf({spot(1, k1e8, k1e8), perp(2, k1e12, k1e8)}).standard());
}

TEST(InstrumentScaleTable, CountsACoinInTheQuantityUnitsOfItsInstrumentAndMoneyAtOneHundredMillion)
{
  const SymbolScales t = tableOf({spot(1, k1e6, k1e4), spot(2, k1e12, k1e10), spot(3, k1e6, 1)});

  EXPECT_EQ(t.ofAsset(coinOf(1)), 10'000);
  EXPECT_EQ(t.ofAsset(coinOf(2)), 10'000'000'000);
  EXPECT_EQ(t.ofAsset(coinOf(3)), 1);
  EXPECT_EQ(t.ofAsset(kMoney), 100'000'000);
  EXPECT_EQ(t.ofAsset(999), 100'000'000);
  EXPECT_EQ(SymbolScales{}.ofAsset(coinOf(1)), 100'000'000);
}

TEST(InstrumentScaleTable, EveryPowerOfTenIsAScale)
{
  int64_t scale = 1;
  for (int power = 0; power <= 18; ++power)
  {
    SCOPED_TRACE(scale);
    SymbolScales t;
    ASSERT_NO_THROW(t.add(spot(1, scale, scale)));
    EXPECT_EQ(t.of(1).price, scale);
    EXPECT_EQ(t.of(1).qty, scale);
    if (power < 18)
    {
      scale *= 10;
    }
  }
}

// Everything the table answers about the instruments and assets used here.
Raws answersOf(const SymbolScales& t)
{
  Raws all{t.standard() ? 1 : 0, t.ofAsset(kMoney)};
  for (SymbolId id = 1; id <= 4; ++id)
  {
    all.insert(all.end(), {t.of(id).price, t.of(id).qty, t.ofAsset(coinOf(id))});
  }
  return all;
}

void expectRefused(SymbolScales& t, const SymbolConfig& c)
{
  const Raws before = answersOf(t);
  EXPECT_THROW(t.add(c), std::invalid_argument);
  EXPECT_EQ(answersOf(t), before) << "a refused instrument changed the table";
}

TEST(InstrumentScaleTable, RefusesAScaleThatIsNotAPowerOfTenAndStaysAsItWas)
{
  for (const int64_t bad : {int64_t{0}, int64_t{-1}, int64_t{-10}, int64_t{-100'000'000},
                            std::numeric_limits<int64_t>::min(), int64_t{2}, int64_t{5},
                            int64_t{15}, int64_t{20}, int64_t{256}, int64_t{50'000'000},
                            int64_t{99'999'999}, int64_t{200'000'000}, kMost})
  {
    SCOPED_TRACE(bad);
    SymbolScales empty;
    expectRefused(empty, spot(1, bad, k1e8));
    expectRefused(empty, spot(1, k1e8, bad));
    expectRefused(empty, perp(1, bad, k1e8));
    expectRefused(empty, perp(1, k1e8, bad));

    SymbolScales used = tableOf({spot(1, k1e6, k1e4)});
    expectRefused(used, spot(2, bad, k1e4));
    expectRefused(used, spot(2, k1e6, bad));
  }
}

TEST(InstrumentScaleTable, RefusesAnInstrumentAgainWithOtherScales)
{
  SymbolScales t = tableOf({spot(1, k1e6, k1e4), spot(2, k1e8, k1e8), perp(3, k1e12, k1e10)});

  expectRefused(t, spot(1, k1e8, k1e4));
  expectRefused(t, spot(1, k1e6, k1e8));
  expectRefused(t, spot(1, k1e8, k1e8));
  expectRefused(t, spot(2, k1e8, k1e4));
  expectRefused(t, spot(2, k1e6, k1e8));
  expectRefused(t, perp(3, k1e12, k1e8));
}

TEST(InstrumentScaleTable, TakesTheSameInstrumentAgain)
{
  SymbolScales t = tableOf({spot(1, k1e6, k1e4), perp(2, k1e12, k1e10)});
  const Raws before = answersOf(t);

  EXPECT_NO_THROW(t.add(spot(1, k1e6, k1e4)));
  EXPECT_NO_THROW(t.add(perp(2, k1e12, k1e10)));
  EXPECT_EQ(answersOf(t), before);
}

TEST(InstrumentScaleTable, RefusesACoinThatAnotherInstrumentTradesAtAnotherScale)
{
  SymbolScales t = tableOf({spot(1, k1e6, k1e4)});
  SymbolConfig same = spot(2, k1e12, k1e8);
  same.baseAsset = coinOf(1);
  expectRefused(t, same);

  same.qtyScale = k1e4;
  EXPECT_NO_THROW(t.add(same));
  EXPECT_EQ(t.of(2).price, 1'000'000'000'000);
  EXPECT_EQ(t.of(2).qty, 10'000);
  EXPECT_EQ(t.ofAsset(coinOf(1)), 10'000);

  SymbolScales standard = tableOf({spot(1, k1e8, k1e8)});
  same.qtyScale = k1e10;
  expectRefused(standard, same);
}

TEST(InstrumentScaleTable, RefusesACoinThatIsTheMoneyOfAnotherInstrumentAtAnotherScale)
{
  SymbolConfig paidInCoins = spot(1, k1e8, k1e8);
  paidInCoins.quoteAsset = coinOf(2);
  SymbolScales t = tableOf({paidInCoins});

  expectRefused(t, spot(2, k1e8, k1e4));
  expectRefused(t, spot(2, k1e8, k1e10));
  EXPECT_NO_THROW(t.add(spot(2, k1e6, k1e8)));
  EXPECT_EQ(t.ofAsset(coinOf(2)), 100'000'000);
}

TEST(InstrumentScaleTable, RefusesMoneyThatAnotherInstrumentTradesAtAScaleOfItsOwn)
{
  for (const int64_t scale : {int64_t{1}, k1e4, k1e10})
  {
    SCOPED_TRACE(scale);
    SymbolScales t = tableOf({spot(1, k1e8, scale)});
    for (SymbolConfig paidInCoins : {spot(2, k1e8, k1e8), perp(2, k1e8, k1e8)})
    {
      SCOPED_TRACE(paidInCoins.linearPerp ? "perpetual" : "spot");
      paidInCoins.quoteAsset = coinOf(1);
      expectRefused(t, paidInCoins);
      paidInCoins.qtyScale = scale;
      expectRefused(t, paidInCoins);
    }
  }

  SymbolConfig paidInCoins = spot(2, k1e8, k1e4);
  paidInCoins.quoteAsset = coinOf(1);
  SymbolScales t = tableOf({spot(1, k1e6, k1e8)});
  EXPECT_NO_THROW(t.add(paidInCoins));
  EXPECT_EQ(t.ofAsset(coinOf(1)), 100'000'000);
  EXPECT_EQ(t.ofAsset(coinOf(2)), 10'000);
}

TEST(InstrumentScaleTable, RefusesACoinThatIsTheMoneyOfAPerpetualAtAnotherScale)
{
  SymbolConfig paidInCoins = perp(1, k1e8, k1e4);
  paidInCoins.quoteAsset = coinOf(2);
  SymbolScales t = tableOf({paidInCoins});

  expectRefused(t, spot(2, k1e8, k1e4));
  expectRefused(t, spot(2, k1e8, k1e10));
  EXPECT_NO_THROW(t.add(spot(2, k1e6, k1e8)));
  EXPECT_EQ(t.ofAsset(coinOf(2)), 100'000'000);
}

TEST(InstrumentScaleTable, RefusesACoinPaidInItselfAtAScaleOfItsOwn)
{
  SymbolConfig c = spot(1, k1e8, k1e8);
  c.quoteAsset = c.baseAsset;
  SymbolScales empty;
  SymbolScales used = tableOf({spot(2, k1e6, k1e4)});
  for (const int64_t scale : {int64_t{1}, k1e4, k1e10})
  {
    SCOPED_TRACE(scale);
    c.qtyScale = scale;
    expectRefused(empty, c);
    expectRefused(used, c);
  }

  c.qtyScale = k1e8;
  EXPECT_NO_THROW(empty.add(c));
  EXPECT_EQ(empty.ofAsset(c.baseAsset), 100'000'000);
}

TEST(InstrumentScaleTable, APerpetualDoesNotFixTheScaleOfItsCoin)
{
  SymbolConfig future = perp(1, k1e6, k1e4);
  SymbolConfig coin = spot(2, k1e8, k1e10);
  future.baseAsset = coin.baseAsset;

  SymbolScales futureFirst;
  ASSERT_NO_THROW(futureFirst.add(future));
  EXPECT_EQ(futureFirst.ofAsset(coin.baseAsset), 100'000'000);
  ASSERT_NO_THROW(futureFirst.add(coin));
  EXPECT_EQ(futureFirst.ofAsset(coin.baseAsset), 10'000'000'000);

  SymbolScales coinFirst;
  ASSERT_NO_THROW(coinFirst.add(coin));
  ASSERT_NO_THROW(coinFirst.add(future));
  EXPECT_EQ(coinFirst.ofAsset(coin.baseAsset), 10'000'000'000);
  EXPECT_EQ(coinFirst.of(1).qty, 10'000);
}

TEST(InstrumentScaleTable, TheCoinOfAPerpetualCanBeMoneyElsewhere)
{
  const SymbolConfig future = perp(1, k1e6, k1e4);
  SymbolConfig paidInCoins = spot(2, k1e8, k1e10);
  paidInCoins.quoteAsset = future.baseAsset;

  for (const auto& [first, second] :
       {std::pair{future, paidInCoins}, std::pair{paidInCoins, future}})
  {
    SCOPED_TRACE(first.id);
    SymbolScales t;
    ASSERT_NO_THROW(t.add(first));
    ASSERT_NO_THROW(t.add(second));
    EXPECT_EQ(t.ofAsset(future.baseAsset), 100'000'000);
    EXPECT_EQ(t.of(1).qty, 10'000);
    EXPECT_EQ(t.of(2).qty, 10'000'000'000);
  }
}

// ---- in: one order, one meaning ----

TEST(InstrumentScaleIn, AnOrderIsTheSameThroughFixJsonAndSbe)
{
  atEveryScale(
      [](const SymbolScales& scales, const PriceRaws& p, const QtyRaws& q)
      {
        const Raws expected{p.p12_5, p.p13_25, q.q1000, q.q40};

        NewOrder sent;
        sent.id = 7001;
        sent.symbol = kSymbol;
        sent.side = Side::SELL;
        sent.type = OrderType::STOP_LIMIT;
        sent.accountId = 5;
        sent.price = Price::fromRaw(p.p12_5);
        sent.triggerPrice = Price::fromRaw(p.p13_25);
        sent.trailingOffset = Price::fromRaw(p.p0_75);
        sent.quantity = Quantity::fromRaw(q.q1000);
        sent.visibleQuantity = Quantity::fromRaw(q.q40);
        const NewOrder sbe = overSbe(sent);
        EXPECT_EQ(rawsOf(sbe), expected);

        const NewOrder fix = fromFix<NewOrder>(
            scales, "35=D|11=7001|55=1|1=5|54=2|38=1000|40=4|44=12.5|99=13.25|111=40|");
        EXPECT_EQ(rawsOf(fix), rawsOf(sbe));

        // The instrument last: the numbers before it still mean what it says.
        const NewOrder json = fromJson<NewOrder>(
            scales,
            R"({"action":"new","id":7001,"side":"sell","ordType":"stop_limit","qty":1000,)"
            R"("visible":40,"price":12.5,"trigger":13.25,"trailingOffset":0.75,"account":5,)"
            R"("symbol":1})");
        EXPECT_EQ(rawsOf(json), rawsOf(sbe));
        EXPECT_EQ(json.trailingOffset.raw(), sbe.trailingOffset.raw());
        EXPECT_EQ(json.trailingOffset.raw(), p.p0_75);
      });
}

TEST(InstrumentScaleIn, AnAmendIsTheSameThroughFixJsonAndSbe)
{
  atEveryScale(
      [](const SymbolScales& scales, const PriceRaws& p, const QtyRaws& q)
      {
        const Raws expected{p.p12_75, q.q700};

        ModifyOrder sent;
        sent.id = 7001;
        sent.symbol = kSymbol;
        sent.accountId = 5;
        sent.newPrice = Price::fromRaw(p.p12_75);
        sent.newQty = Quantity::fromRaw(q.q700);
        const ModifyOrder sbe = overSbe(sent);
        EXPECT_EQ(rawsOf(sbe), expected);

        EXPECT_EQ(rawsOf(fromFix<ModifyOrder>(
                      scales, "35=G|11=7002|41=7001|55=1|1=5|54=2|38=700|40=2|44=12.75|")),
                  rawsOf(sbe));
        EXPECT_EQ(
            rawsOf(fromJson<ModifyOrder>(
                scales,
                R"({"action":"modify","id":7001,"qty":700,"price":12.75,"account":5,"symbol":1})")),
            rawsOf(sbe));
      });
}

TEST(InstrumentScaleIn, EveryLevelOfAMassQuoteIsTheSameThroughFixAndSbe)
{
  atEveryScale(
      [](const SymbolScales& scales, const PriceRaws& p, const QtyRaws& q)
      {
        const Raws expected{p.p12_5, q.q1000, p.p13_25, q.q700, p.p12_25, q.q40, p.p13_5, q.q3};

        QuoteLadder sent;
        sent.accountId = 5;
        sent.symbol = kSymbol;
        sent.levels = 2;
        sent.bidIdBase = 1000;
        sent.askIdBase = 2000;
        sent.level[0] = {Price::fromRaw(p.p12_5), Quantity::fromRaw(q.q1000),
                         Price::fromRaw(p.p13_25), Quantity::fromRaw(q.q700)};
        sent.level[1] = {Price::fromRaw(p.p12_25), Quantity::fromRaw(q.q40),
                         Price::fromRaw(p.p13_5), Quantity::fromRaw(q.q3)};
        const QuoteLadder sbe = overSbe(sent);
        EXPECT_EQ(rawsOf(sbe), expected);

        EXPECT_EQ(rawsOf(fromFix<QuoteLadder>(
                      scales,
                      "35=i|1=5|117=77|299=1|55=1|132=12.5|133=13.25|134=1000|135=700|"
                      "299=2|55=1|132=12.25|133=13.5|134=40|135=3|")),
                  rawsOf(sbe));
      });
}

TEST(InstrumentScaleIn, TheSameTextIsReadAtTheScaleOfTheInstrumentItNames)
{
  const SymbolScales scales = tableOf({spot(1, k1e6, k1e4), spot(2, k1e12, 1)});
  const std::vector<std::pair<SymbolId, Raws>> expected = {
      {1, {12'500'000, 0, 10'000'000, 0}},
      {2, {12'500'000'000'000, 0, 1'000, 0}},
      {3, {1'250'000'000, 0, 100'000'000'000, 0}},  // not in the table
  };
  for (const auto& [symbol, raws] : expected)
  {
    SCOPED_TRACE(symbol);
    const std::string id = std::to_string(symbol);
    EXPECT_EQ(rawsOf(fromFix<NewOrder>(
                  scales, "35=D|11=7001|55=" + id + "|54=1|38=1000|40=2|44=12.5|")),
              raws);
    EXPECT_EQ(rawsOf(fromJson<NewOrder>(
                  scales, R"({"action":"new","id":7001,"side":"buy","qty":1000,"price":12.5,)"
                          R"("symbol":)" +
                              id + "}")),
              raws);
  }
}

// ---- out: every number of every report ----

struct Report
{
  const char* what;
  OutboundEvent event;
  std::string fix;   // the body, empty when FIX has no message for the event
  std::string json;  // empty when JSON carries no number of it
};

// The numbers differ from each other, so that one printed in the place of
// another is seen.
std::vector<Report> reportsAt(const PriceRaws& p, const QtyRaws& q)
{
  std::vector<Report> all;

  OrderAccepted accepted;
  accepted.id = 7001;
  accepted.symbol = kSymbol;
  accepted.side = Side::SELL;
  accepted.clientOrderId = 51;
  accepted.price = Price::fromRaw(p.p12_5);
  accepted.leavesQty = Quantity::fromRaw(q.q700);
  accepted.cumQty = Quantity::fromRaw(q.q3);
  all.push_back({"accepted", accepted,
                 "35=8|37=7001|11=51|55=1|54=2|150=0|39=0|151=700|44=12.5|14=3|",
                 R"({"type":"accepted","id":7001,"clOrdId":51,"side":"sell","price":12.5,)"
                 R"("leaves":700,"onBook":true})"});

  OrderExecuted executed;
  executed.id = 7001;
  executed.symbol = kSymbol;
  executed.clientOrderId = 51;
  executed.lastQty = Quantity::fromRaw(q.q40);
  executed.lastPx = Price::fromRaw(p.p13_25);
  executed.leavesQty = Quantity::fromRaw(q.q700);
  executed.cumQty = Quantity::fromRaw(q.q1000);
  executed.complete = false;
  all.push_back({"executed", executed,
                 "35=8|37=7001|11=51|55=1|150=F|39=1|32=40|31=13.25|6=13.25|151=700|14=1000|",
                 R"({"type":"executed","id":7001,"clOrdId":51,"lastQty":40,"leaves":700,)"
                 R"("complete":false})"});

  OrderCanceled canceled;
  canceled.id = 7001;
  canceled.symbol = kSymbol;
  canceled.clientOrderId = 51;
  canceled.leavesQty = Quantity::fromRaw(q.q700);
  canceled.cumQty = Quantity::fromRaw(q.q3);
  all.push_back({"canceled", canceled, "35=8|37=7001|11=51|55=1|150=4|39=4|151=700|14=3|", ""});

  OrderRejected rejected;
  rejected.id = 7001;
  rejected.symbol = kSymbol;
  rejected.clientOrderId = 51;
  rejected.reason = RejectReason::PositionLimitExceeded;
  rejected.cumQty = Quantity::fromRaw(q.q40);
  all.push_back(
      {"rejected", rejected, "35=8|37=7001|11=51|55=1|150=8|39=8|58=no|151=0|14=40|", ""});

  OrderModified modified;
  modified.id = 7001;
  modified.symbol = kSymbol;
  modified.clientOrderId = 51;
  modified.price = Price::fromRaw(p.p12_75);
  modified.leavesQty = Quantity::fromRaw(q.q700);
  modified.cumQty = Quantity::fromRaw(q.q3);
  all.push_back({"modified", modified,
                 "35=8|37=7001|11=51|55=1|150=5|39=5|151=700|44=12.75|14=3|",
                 R"({"type":"modified","id":7001,"clOrdId":51,"price":12.75,"leaves":700})"});

  FillHeld held;
  held.heldId = 9001;
  held.symbol = kSymbol;
  held.makerId = 6001;
  held.takerId = 7001;
  held.clientOrderId = 51;
  held.price = Price::fromRaw(p.p12_25);
  held.qty = Quantity::fromRaw(q.q40);
  held.cumQty = Quantity::fromRaw(q.q3);
  all.push_back({"held", held,
                 "35=8|37=7001|11=51|55=1|150=U|39=0|32=40|31=12.25|20001=9001|20002=6001|14=3|",
                 R"({"type":"fillHeld","heldId":9001,"maker":6001,"taker":7001,"price":12.25,)"
                 R"("qty":40})"});

  FillRejected holdRejected;
  holdRejected.heldId = 9001;
  holdRejected.symbol = kSymbol;
  holdRejected.makerId = 6001;
  holdRejected.takerId = 7001;
  holdRejected.clientOrderId = 51;
  holdRejected.price = Price::fromRaw(p.p12_25);
  holdRejected.qty = Quantity::fromRaw(q.q40);
  holdRejected.cumQty = Quantity::fromRaw(q.q3);
  all.push_back({"hold rejected", holdRejected,
                 "35=8|37=7001|11=51|55=1|150=H|39=0|32=40|31=12.25|20001=9001|20002=6001|"
                 "58=LastLookRejected|14=3|",
                 R"({"type":"fillRejected","heldId":9001,"maker":6001,"taker":7001,)"
                 R"("price":12.25,"qty":40})"});

  Trade trade;
  trade.tradeId = 8001;
  trade.symbol = kSymbol;
  trade.makerId = 6001;
  trade.takerId = 7001;
  trade.price = Price::fromRaw(p.p13_5);
  trade.quantity = Quantity::fromRaw(q.q3);
  all.push_back({"trade", trade, "",
                 R"({"type":"trade","tradeId":8001,"price":13.5,"qty":3,"maker":6001,)"
                 R"("taker":7001})"});

  OrderTriggered triggered;
  triggered.id = 7001;
  triggered.symbol = kSymbol;
  triggered.refPrice = Price::fromRaw(p.p13_25);
  all.push_back({"triggered", triggered, "", R"({"type":"triggered","id":7001,"refPrice":13.25})"});

  PositionAdjusted adjusted;
  adjusted.account = 5;
  adjusted.symbol = kSymbol;
  adjusted.qtyDeltaRaw = -q.q40;
  adjusted.qtyAfterRaw = q.q700;
  adjusted.entryAfterRaw = p.p12_75;
  adjusted.reason = AdjustReason::Manual;
  all.push_back({"position adjusted", adjusted, "",
                 R"({"type":"positionAdjusted","account":5,"symbol":1,"qtyDelta":-40,)"
                 R"("qtyAfter":700,"entryAfter":12.75,"reason":"manual","note":""})"});

  Liquidation liquidation;
  liquidation.account = 5;
  liquidation.symbol = kSymbol;
  liquidation.qty = Quantity::fromRaw(q.q40);
  liquidation.price = Price::fromRaw(p.p12_25);
  all.push_back({"liquidation", liquidation, "",
                 R"({"type":"liquidation","account":5,"symbol":1,"qty":40,"price":12.25,)"
                 R"("bankrupt":false,"adl":false})"});

  // Money and rates have a scale of their own, whatever the instrument's are.
  FeeCharged fee;
  fee.id = 7001;
  fee.symbol = kSymbol;
  fee.fee = Volume::fromRaw(-kMoneyScale / 4);
  fee.maker = true;
  fee.account = 5;
  all.push_back({"fee", fee, "",
                 R"({"type":"feeCharged","id":7001,"account":5,"symbol":1,"fee":-0.25,)"
                 R"("maker":true})"});

  DerivativesUpdated derivatives;
  derivatives.symbol = kSymbol;
  derivatives.mark = Price::fromRaw(p.p12_75);
  derivatives.fundingRateRaw = kFundingRateScale / 10'000;
  derivatives.nextFundingNs = SeqNanos{28'800};
  derivatives.openInterest = Quantity::fromRaw(q.q700);
  all.push_back({"derivatives", derivatives, "",
                 R"({"type":"derivatives","symbol":1,"mark":12.75,"fundingRate":0.0001,)"
                 R"("nextFunding":28800,"openInterest":700})"});
  return all;
}

TEST(InstrumentScaleOut, EveryFixReportCarriesTheDecimalsOfTheInstrument)
{
  atEveryScale(
      [](const SymbolScales& scales, const PriceRaws& p, const QtyRaws& q)
      {
        for (const Report& r : reportsAt(p, q))
        {
          if (!r.fix.empty())
          {
            EXPECT_EQ(bodyOf(FixCodec::encode(scales, r.event, "no")), r.fix) << r.what;
          }
        }
      });
}

TEST(InstrumentScaleOut, EveryJsonEventCarriesTheDecimalsOfTheInstrument)
{
  atEveryScale(
      [](const SymbolScales& scales, const PriceRaws& p, const QtyRaws& q)
      {
        for (const Report& r : reportsAt(p, q))
        {
          if (!r.json.empty())
          {
            EXPECT_EQ(RestJson::encode(scales, r.event), r.json);
            std::string appended;
            RestJson::encode(scales, r.event, appended);
            EXPECT_EQ(appended, r.json);
          }
        }
      });
}

TEST(InstrumentScaleOut, AReportOfASessionAndItsRepeatCarryTheSameDecimals)
{
  atEveryScale(
      [](const SymbolScales& scales, const PriceRaws& p, const QtyRaws& q)
      {
        const OutboundEvent accepted = reportsAt(p, q).front().event;
        EXPECT_EQ(bodyOf(FixCodec::encode(scales, accepted, 7, "VENUE", "CLIENT",
                                          "20231114-22:13:20.000")),
                  "35=8|34=7|49=VENUE|56=CLIENT|52=20231114-22:13:20.000|37=7001|11=51|55=1|54=2|"
                  "150=0|39=0|151=700|44=12.5|14=3|");
        EXPECT_EQ(bodyOf(FixCodec::encode(scales, accepted, 7, "VENUE", "CLIENT",
                                          "20231114-22:13:21.000", true, "20231114-22:13:20.000")),
                  "35=8|34=7|49=VENUE|56=CLIENT|52=20231114-22:13:21.000|43=Y|"
                  "122=20231114-22:13:20.000|37=7001|11=51|55=1|54=2|150=0|39=0|151=700|44=12.5|"
                  "14=3|");

        FixSession session(scales, "VENUE", "CLIENT");
        EXPECT_EQ(bodyOf(session.encode(accepted, 1'700'000'000'000'000'000)),
                  "35=8|34=1|49=VENUE|56=CLIENT|52=20231114-22:13:20.000|37=7001|11=51|55=1|54=2|"
                  "150=0|39=0|151=700|44=12.5|14=3|");
        EXPECT_EQ(session.nextOutboundSeq(), 2u);
      });
}

TEST(InstrumentScaleOut, TheSmallestAndTheLargestRawAreWrittenInFull)
{
  const SymbolScales scales = tableOf(k1e12, k1e10);
  OrderModified m;
  m.id = 7001;
  m.symbol = kSymbol;
  m.price = Price::fromRaw(1);
  m.leavesQty = Quantity::fromRaw(1);
  m.cumQty = Quantity::fromRaw(kMost);
  EXPECT_EQ(bodyOf(FixCodec::encode(scales, m)),
            "35=8|37=7001|55=1|150=5|39=5|151=0.0000000001|44=0.000000000001|14=922337203.6854775807|");
  EXPECT_EQ(RestJson::encode(scales, m),
            R"({"type":"modified","id":7001,"price":0.000000000001,"leaves":0.0000000001})");

  m.price = Price::fromRaw(kMost);
  m.leavesQty = Quantity::fromRaw(kMost);
  EXPECT_EQ(RestJson::encode(scales, m),
            R"({"type":"modified","id":7001,"price":9223372.036854775807,)"
            R"("leaves":922337203.6854775807})");
}

TEST(InstrumentScaleOut, EachInstrumentIsReportedAtItsOwnScale)
{
  const SymbolScales scales = tableOf({spot(1, k1e6, k1e4), spot(2, k1e12, 1)});
  OrderModified m;
  m.id = 7001;
  m.price = Price::fromRaw(2'500'000);
  m.leavesQty = Quantity::fromRaw(30'000);

  m.symbol = 1;
  EXPECT_EQ(bodyOf(FixCodec::encode(scales, m)), "35=8|37=7001|55=1|150=5|39=5|151=3|44=2.5|14=0|");
  m.symbol = 2;
  EXPECT_EQ(bodyOf(FixCodec::encode(scales, m)),
            "35=8|37=7001|55=2|150=5|39=5|151=30000|44=0.0000025|14=0|");
  m.symbol = 3;  // not in the table
  EXPECT_EQ(bodyOf(FixCodec::encode(scales, m)),
            "35=8|37=7001|55=3|150=5|39=5|151=0.0003|44=0.025|14=0|");
}

TEST(InstrumentScaleOut, AJsonBalanceOfACoinIsInTheUnitsOfItsInstrumentAndMoneyIsMoney)
{
  const SymbolScales scales = tableOf(
      {spot(1, k1e6, k1e4), spot(2, k1e12, k1e10), perp(3, k1e6, k1e4), spot(4, k1e8, 1)});
  BalanceUpdate b;
  b.account = 5;
  b.availableRaw = 125'000'000;
  b.reservedRaw = 2'500;
  b.reason = BalanceReason::Deposit;
  const auto jsonOf = [&](AssetId asset)
  {
    b.asset = asset;
    return RestJson::encode(scales, b);
  };

  EXPECT_EQ(jsonOf(coinOf(1)),
            R"({"type":"balance","account":5,"asset":101,"available":12500,"reserved":0.25,)"
            R"("reason":"deposit"})");
  EXPECT_EQ(jsonOf(coinOf(2)),
            R"({"type":"balance","account":5,"asset":102,"available":0.0125,)"
            R"("reserved":0.00000025,"reason":"deposit"})");
  EXPECT_EQ(jsonOf(coinOf(4)),
            R"({"type":"balance","account":5,"asset":104,"available":125000000,"reserved":2500,)"
            R"("reason":"deposit"})");
  for (const AssetId atMoneyScale : {kMoney, coinOf(3), AssetId{999}})
  {
    EXPECT_EQ(jsonOf(atMoneyScale), R"({"type":"balance","account":5,"asset":)" +
                                        std::to_string(atMoneyScale) +
                                        R"(,"available":1.25,"reserved":0.000025,)"
                                        R"("reason":"deposit"})");
  }
}

// ---- at 1e8 ----

// Tables that say 1e8 about kSymbol: by saying nothing, by name, and with a
// neighbour that has scales of its own.
std::vector<std::pair<const char*, SymbolScales>> tablesAtOneHundredMillion()
{
  return {{"empty", SymbolScales{}},
          {"named", tableOf(k1e8, k1e8)},
          {"with a neighbour", tableOf({spot(kSymbol, k1e8, k1e8), spot(kOther, k1e6, k1e4)})}};
}

// But for Symbol (55) in the canceled, the rejected and the modified: FIX 4.4
// requires it, and they did not carry it.
TEST(InstrumentScaleStandard, EveryByteOfAFixReportIsWhatItWas)
{
  const Price price = Price::fromRaw(5'000'050'000'000);
  const Quantity leaves = Quantity::fromRaw(125'000'000);
  const Quantity cum = Quantity::fromRaw(75'000'000);

  OrderAccepted accepted;
  accepted.id = 7001;
  accepted.symbol = kSymbol;
  accepted.side = Side::SELL;
  accepted.clientOrderId = 51;
  accepted.price = price;
  accepted.leavesQty = leaves;
  accepted.cumQty = cum;

  OrderExecuted executed;
  executed.id = 7001;
  executed.symbol = kSymbol;
  executed.clientOrderId = 51;
  executed.lastQty = Quantity::fromRaw(1);
  executed.lastPx = Price::fromRaw(5'000'012'345'678);
  executed.leavesQty = leaves;
  executed.cumQty = cum;
  executed.complete = false;

  OrderCanceled canceled;
  canceled.id = 7001;
  canceled.symbol = kSymbol;
  canceled.clientOrderId = 51;
  canceled.leavesQty = leaves;
  canceled.cumQty = cum;

  OrderRejected rejected;
  rejected.id = 7001;
  rejected.symbol = kSymbol;
  rejected.clientOrderId = 51;
  rejected.reason = RejectReason::PositionLimitExceeded;
  rejected.cumQty = cum;

  OrderModified modified;
  modified.id = 7001;
  modified.symbol = kSymbol;
  modified.clientOrderId = 51;
  modified.price = price;
  modified.leavesQty = leaves;
  modified.cumQty = cum;

  FillHeld held;
  held.heldId = 9001;
  held.symbol = kSymbol;
  held.makerId = 6001;
  held.takerId = 7001;
  held.clientOrderId = 51;
  held.price = price;
  held.qty = leaves;
  held.cumQty = cum;

  FillRejected holdRejected;
  holdRejected.heldId = 9001;
  holdRejected.symbol = kSymbol;
  holdRejected.makerId = 6001;
  holdRejected.takerId = 7001;
  holdRejected.clientOrderId = 51;
  holdRejected.price = price;
  holdRejected.qty = leaves;
  holdRejected.cumQty = cum;

  const std::vector<std::pair<OutboundEvent, std::string>> expected = {
      {accepted,
       "8=FIX.4.4|9=68|35=8|37=7001|11=51|55=1|54=2|150=0|39=0|151=1.25|44=50000.5|14=0.75|"
       "10=240|"},
      {executed,
       "8=FIX.4.4|9=101|35=8|37=7001|11=51|55=1|150=F|39=1|32=0.00000001|31=50000.12345678|"
       "6=50000.12345678|151=1.25|14=0.75|10=122|"},
      {canceled, "8=FIX.4.4|9=52|35=8|37=7001|11=51|55=1|150=4|39=4|151=1.25|14=0.75|10=026|"},
      {rejected, "8=FIX.4.4|9=55|35=8|37=7001|11=51|55=1|150=8|39=8|58=no|151=0|14=0.75|10=023|"},
      {modified,
       "8=FIX.4.4|9=63|35=8|37=7001|11=51|55=1|150=5|39=5|151=1.25|44=50000.5|14=0.75|10=028|"},
      {held,
       "8=FIX.4.4|9=84|35=8|37=7001|11=51|55=1|150=U|39=0|32=1.25|31=50000.5|20001=9001|"
       "20002=6001|14=0.75|10=248|"},
      {holdRejected,
       "8=FIX.4.4|9=104|35=8|37=7001|11=51|55=1|150=H|39=0|32=1.25|31=50000.5|20001=9001|"
       "20002=6001|58=LastLookRejected|14=0.75|10=014|"},
  };
  for (const auto& [table, scales] : tablesAtOneHundredMillion())
  {
    SCOPED_TRACE(table);
    for (const auto& [event, text] : expected)
    {
      EXPECT_EQ(readable(FixCodec::encode(scales, event, "no")), text);
    }
    EXPECT_EQ(readable(FixCodec::encode(scales, accepted, 7, "VENUE", "CLIENT",
                                        "20231114-22:13:20.000")),
              "8=FIX.4.4|9=117|35=8|34=7|49=VENUE|56=CLIENT|52=20231114-22:13:20.000|37=7001|"
              "11=51|55=1|54=2|150=0|39=0|151=1.25|44=50000.5|14=0.75|10=073|");
    EXPECT_EQ(readable(FixCodec::encode(scales, accepted, 7, "VENUE", "CLIENT",
                                        "20231114-22:13:21.000", true, "20231114-22:13:20.000")),
              "8=FIX.4.4|9=148|35=8|34=7|49=VENUE|56=CLIENT|52=20231114-22:13:21.000|43=Y|"
              "122=20231114-22:13:20.000|37=7001|11=51|55=1|54=2|150=0|39=0|151=1.25|44=50000.5|"
              "14=0.75|10=054|");
  }
}

TEST(InstrumentScaleStandard, EveryByteOfAJsonEventIsWhatItWas)
{
  OrderAccepted accepted;
  accepted.id = 7001;
  accepted.symbol = kSymbol;
  accepted.side = Side::BUY;
  accepted.price = Price::fromRaw(5'000'050'000'000);
  accepted.leavesQty = Quantity::fromRaw(125'000'000);

  Trade trade;
  trade.tradeId = 8001;
  trade.symbol = kSymbol;
  trade.makerId = 6001;
  trade.takerId = 7001;
  trade.price = Price::fromRaw(5'000'012'345'678);
  trade.quantity = Quantity::fromRaw(1);

  BalanceUpdate balance;
  balance.account = 5;
  balance.asset = coinOf(kSymbol);
  balance.availableRaw = 125'000'000;
  balance.reservedRaw = 1;
  balance.reason = BalanceReason::Withdraw;

  for (const auto& [table, scales] : tablesAtOneHundredMillion())
  {
    SCOPED_TRACE(table);
    EXPECT_EQ(RestJson::encode(scales, accepted),
              R"({"type":"accepted","id":7001,"side":"buy","price":50000.5,"leaves":1.25,)"
              R"("onBook":true})");
    EXPECT_EQ(RestJson::encode(scales, trade),
              R"({"type":"trade","tradeId":8001,"price":50000.12345678,"qty":0.00000001,)"
              R"("maker":6001,"taker":7001})");
    EXPECT_EQ(RestJson::encode(scales, balance),
              R"({"type":"balance","account":5,"asset":101,"available":1.25,)"
              R"("reserved":0.00000001,"reason":"withdraw"})");
  }
}

TEST(InstrumentScaleStandard, EveryRawReadIsWhatItWas)
{
  for (const auto& [table, scales] : tablesAtOneHundredMillion())
  {
    SCOPED_TRACE(table);
    const Raws order{5'000'050'000'000, 5'000'012'345'678, 125'000'000, 1};
    EXPECT_EQ(rawsOf(fromFix<NewOrder>(scales,
                                       "35=D|11=7001|55=1|54=2|38=1.25|40=4|44=50000.5|"
                                       "99=50000.12345678|111=0.00000001|")),
              order);
    EXPECT_EQ(rawsOf(fromJson<NewOrder>(
                  scales, R"({"action":"new","id":7001,"symbol":1,"side":"sell","qty":1.25,)"
                          R"("ordType":"stop_limit","price":50000.5,"trigger":50000.12345678,)"
                          R"("visible":0.00000001})")),
              order);
    EXPECT_EQ(rawsOf(fromFix<ModifyOrder>(scales, "35=G|11=2|41=1|55=1|38=1.25|44=50000.5|")),
              (Raws{5'000'050'000'000, 125'000'000}));
  }
}

// ---- digits ----

struct Digits
{
  int64_t scale;
  const char* text;
  std::optional<int64_t> raw;  // nothing: refused
};

const Digits kDigits[] = {
    {1, "5", 5},
    {1, "5.00", 5},
    {1, "5.000000000000", 5},
    {1, "9223372036854775807", kMost},
    {1, "5.5", std::nullopt},
    {1, "0.5", std::nullopt},
    {1, "5.000000000001", std::nullopt},
    {1, "9223372036854775808", std::nullopt},
    {1, "18446744073709551621", std::nullopt},  // 2^64 + 5
    {1, "5.", std::nullopt},
    {k1e4, "5.", std::nullopt},
    {k1e4, "0.0001", 1},
    {k1e4, "0.00010", 1},
    {k1e4, "922337203685477.5807", kMost},
    {k1e4, "0.00001", std::nullopt},
    {k1e4, "1.00005", std::nullopt},
    {k1e4, "922337203685477.5808", std::nullopt},
    {k1e4, "922337203685478", std::nullopt},
    {k1e6, "0.000001", 1},
    {k1e6, "0.0000010", 1},
    {k1e6, "9223372036854.775807", kMost},
    {k1e6, "0.0000001", std::nullopt},
    {k1e6, "9223372036854.775808", std::nullopt},
    {k1e8, "0.00000001", 1},
    {k1e8, "92233720368.54775807", kMost},
    {k1e8, "0.000000001", std::nullopt},
    {k1e8, "92233720368.54775808", std::nullopt},
    {k1e10, "0.0000000001", 1},
    {k1e10, "922337203.6854775807", kMost},
    {k1e10, "0.00000000001", std::nullopt},
    {k1e10, "922337203.6854775808", std::nullopt},
    {k1e10, "922337204", std::nullopt},
    {k1e12, "0.000000000001", 1},
    {k1e12, "9223372.036854775807", kMost},
    {k1e12, "0.0000000000001", std::nullopt},
    {k1e12, "9223372.036854775808", std::nullopt},
    {k1e12, "9223373", std::nullopt},
    {k1e18, "0.000000000000000001", 1},
    {k1e18, "9.223372036854775807", kMost},
    {k1e18, "0.0000000000000000001", std::nullopt},
    {k1e18, "9.223372036854775808", std::nullopt},
    {k1e18, "10", std::nullopt},
    {k1e18, "19", std::nullopt},  // above 2^64 raws
};

// A message around one decimal, and where the decimal goes.
struct DecimalField
{
  const char* name;
  std::string before;
  std::string after;
  std::function<int64_t(const InboundCommand&)> raw;
};

TEST(InstrumentScaleDigits, FixReadsWhatTheScaleCarriesAndNamesTheFieldItRefuses)
{
  const auto order = [](auto field)
  {
    return [field](const InboundCommand& c)
    { return (std::get<NewOrder>(c).*field).raw(); };
  };
  const auto amend = [](auto field)
  {
    return [field](const InboundCommand& c)
    { return (std::get<ModifyOrder>(c).*field).raw(); };
  };
  const auto level = [](auto field)
  {
    return [field](const InboundCommand& c)
    { return (std::get<QuoteLadder>(c).level[0].*field).raw(); };
  };
  const std::vector<DecimalField> fields = {
      {"OrderQty", "35=D|11=1|55=1|54=1|38=", "|40=1|", order(&NewOrder::quantity)},
      {"Price", "35=D|11=1|55=1|54=1|38=1|40=2|44=", "|", order(&NewOrder::price)},
      {"StopPx", "35=D|11=1|55=1|54=1|38=1|40=3|99=", "|", order(&NewOrder::triggerPrice)},
      {"MaxFloor", "35=D|11=1|55=1|54=1|38=1|40=1|111=", "|", order(&NewOrder::visibleQuantity)},
      {"OrderQty", "35=G|11=2|41=1|55=1|44=1|38=", "|", amend(&ModifyOrder::newQty)},
      {"Price", "35=G|11=2|41=1|55=1|38=1|44=", "|", amend(&ModifyOrder::newPrice)},
      {"BidPx", "35=i|1=5|117=7|299=1|55=1|132=", "|133=1|134=1|135=1|",
       level(&QuoteLadderLevel::bidPrice)},
      {"OfferPx", "35=i|1=5|117=7|299=1|55=1|132=1|133=", "|134=1|135=1|",
       level(&QuoteLadderLevel::askPrice)},
      {"BidSize", "35=i|1=5|117=7|299=1|55=1|132=1|133=1|134=", "|135=1|",
       level(&QuoteLadderLevel::bidQty)},
      {"OfferSize", "35=i|1=5|117=7|299=1|55=1|132=1|133=1|134=1|135=", "|",
       level(&QuoteLadderLevel::askQty)},
  };
  for (const Digits& d : kDigits)
  {
    const SymbolScales scales = tableOf(d.scale, d.scale);
    for (const DecimalField& f : fields)
    {
      const std::string text = f.before + d.text + f.after;
      SCOPED_TRACE("scale " + std::to_string(d.scale) + ": " + text);
      if (!d.raw)
      {
        EXPECT_TRUE(names(refusalOf(scales, text), f.name));
        continue;
      }
      std::string why;
      const auto cmd = FixCodec::decode(scales, wire(text), &why);
      ASSERT_TRUE(cmd.has_value()) << why;
      EXPECT_EQ(f.raw(*cmd), *d.raw);
    }
  }
}

TEST(InstrumentScaleDigits, JsonReadsWhatTheScaleCarriesAndRefusesTheRest)
{
  const auto order = [](auto field)
  {
    return [field](const InboundCommand& c)
    { return (std::get<NewOrder>(c).*field).raw(); };
  };
  const auto amend = [](auto field)
  {
    return [field](const InboundCommand& c)
    { return (std::get<ModifyOrder>(c).*field).raw(); };
  };
  const std::string newOrder = R"({"action":"new","id":1,"side":"buy",)";
  const std::vector<DecimalField> fields = {
      {"qty", newOrder + R"("qty":)", R"(,"symbol":1})", order(&NewOrder::quantity)},
      {"visible", newOrder + R"("qty":1,"visible":)", R"(,"symbol":1})",
       order(&NewOrder::visibleQuantity)},
      {"price", newOrder + R"("qty":1,"price":)", R"(,"symbol":1})", order(&NewOrder::price)},
      {"trigger", newOrder + R"("ordType":"stop","qty":1,"trigger":)", R"(,"symbol":1})",
       order(&NewOrder::triggerPrice)},
      {"trailingOffset", newOrder + R"("ordType":"trailing","qty":1,"trailingOffset":)",
       R"(,"symbol":1})", order(&NewOrder::trailingOffset)},
      {"modify qty", R"({"action":"modify","id":1,"symbol":1,"qty":)", "}",
       amend(&ModifyOrder::newQty)},
      {"modify price", R"({"action":"modify","id":1,"symbol":1,"qty":1,"price":)", "}",
       amend(&ModifyOrder::newPrice)},
  };
  for (const Digits& d : kDigits)
  {
    const SymbolScales scales = tableOf(d.scale, d.scale);
    for (const DecimalField& f : fields)
    {
      const std::string text = f.before + d.text + f.after;
      SCOPED_TRACE("scale " + std::to_string(d.scale) + ": " + text);
      const char* why = nullptr;
      const auto cmd = RestJson::decode(scales, text, why);
      if (!d.raw)
      {
        EXPECT_FALSE(cmd.has_value());
        EXPECT_NE(why, nullptr);
        continue;
      }
      ASSERT_TRUE(cmd.has_value()) << (why == nullptr ? "" : why);
      EXPECT_EQ(f.raw(*cmd), *d.raw);
    }
  }
}

// 2^32 + 1 is not symbol 1, whose scale is not asked about it.
TEST(InstrumentScaleDigits, JsonNamesTheSymbolThatIsTooLargeAndNotTheDigits)
{
  const char* why = nullptr;
  EXPECT_FALSE(RestJson::decode(
                   tableOf(k1e6, 1),
                   R"({"action":"new","id":1,"symbol":4294967297,"side":"buy","price":1,"qty":1.5})",
                   why)
                   .has_value());
  EXPECT_STREQ(why, "symbol out of range");
}

TEST(InstrumentScaleDigits, PriceDigitsAndQuantityDigitsAreCountedApart)
{
  const SymbolScales scales = tableOf(k1e6, 1);
  EXPECT_EQ(rawsOf(fromFix<NewOrder>(scales, "35=D|11=1|55=1|54=1|38=5|40=2|44=0.000001|")),
            (Raws{1, 0, 5, 0}));
  EXPECT_TRUE(
      names(refusalOf(scales, "35=D|11=1|55=1|54=1|38=5.5|40=2|44=0.000001|"), "OrderQty"));
  EXPECT_TRUE(names(refusalOf(scales, "35=D|11=1|55=1|54=1|38=5|40=2|44=0.0000001|"), "Price"));
}

// ---- an order without an instrument ----

TEST(InstrumentScaleNoSymbol, AnOrderAndAnAmendAreRefusedWhenAnyInstrumentHasItsOwnScale)
{
  const std::vector<std::pair<const char*, SymbolScales>> tables = {
      {"quantity", tableOf(k1e8, k1e4)},
      {"price", tableOf(k1e6, k1e8)},
      {"the second of two", tableOf({spot(1, k1e8, k1e8), spot(2, k1e8, k1e10)})},
      {"a perpetual", tableOf({perp(7, k1e12, k1e8)})},
  };
  for (const auto& [which, scales] : tables)
  {
    SCOPED_TRACE(which);
    EXPECT_TRUE(names(refusalOf(scales, "35=D|11=1|54=1|38=1000|40=2|44=0.01|"), "Symbol"));
    EXPECT_TRUE(names(refusalOf(scales, "35=G|11=2|41=1|54=1|38=1000|40=2|44=0.01|"), "Symbol"));
  }
}

TEST(InstrumentScaleNoSymbol, ACancelNeedsNone)
{
  const CancelOrder c = fromFix<CancelOrder>(tableOf(k1e6, k1e4), "35=F|11=2|41=7001|54=1|");
  EXPECT_EQ(c.id, 7001u);
  EXPECT_EQ(c.symbol, 0u);
}

TEST(InstrumentScaleNoSymbol, AStandardTableReadsThemAsBefore)
{
  for (const SymbolScales& scales : {SymbolScales{}, tableOf(k1e8, k1e8)})
  {
    EXPECT_EQ(rawsOf(fromFix<NewOrder>(scales, "35=D|11=1|54=1|38=1000|40=2|44=0.01|")),
              (Raws{1'000'000, 0, 100'000'000'000, 0}));
    EXPECT_EQ(rawsOf(fromFix<ModifyOrder>(scales, "35=G|11=2|41=1|54=1|38=1000|40=2|44=0.01|")),
              (Raws{1'000'000, 100'000'000'000}));
  }
}

// ---- FIX market data ----

constexpr int64_t kNow = 1'700'000'000'000'000'000;  // 20231114-22:13:20.000

// An encoder whose client has logged on and asked for these instruments. The
// answer to the Logon is its message number 1.
std::unique_ptr<FixMdEncoder> subscribed(const SymbolScales& scales,
                                         const std::vector<SymbolId>& symbols)
{
  auto encoder = std::make_unique<FixMdEncoder>(scales);
  std::string request =
      "35=V|34=2|49=CLIENT|56=VENUE|52=20231114-22:13:20.000|262=r1|263=1|264=0|"
      "267=3|269=0|269=1|269=2|146=" +
      std::to_string(symbols.size()) + "|";
  for (const SymbolId s : symbols)
  {
    request += "55=" + std::to_string(s) + "|";
  }
  size_t asked = 0;
  for (const std::string& body :
       {std::string("35=A|34=1|49=CLIENT|56=VENUE|52=20231114-22:13:20.000|98=0|108=30|"), request})
  {
    const std::string message = FixCodec::frame(wire(body));
    size_t consumed = 0;
    std::vector<MdRequest> requests;
    std::vector<uint8_t> reply;
    EXPECT_TRUE(encoder->parse(reinterpret_cast<const uint8_t*>(message.data()), message.size(),
                               consumed, requests, reply) == MdEncoder::Parse::Ok);
    EXPECT_EQ(consumed, message.size());
    asked += requests.size();
  }
  EXPECT_EQ(asked, symbols.size());
  return encoder;
}

MdMessage entry(MdType type, SymbolId symbol, Side side, int64_t price, int64_t qty)
{
  MdMessage m;
  m.type = type;
  m.symbol = symbol;
  m.id = 7001;
  m.side = side;
  m.price = Price::fromRaw(price);
  m.qty = Quantity::fromRaw(qty);
  m.engineTsNs = kNow;
  m.sendTsNs = kNow;
  return m;
}

using Values = std::vector<std::string>;

// Every value of a tag, in the order of the message.
Values valuesOf(const std::vector<uint8_t>& bytes, int tag)
{
  Values all;
  for (const auto& [t, value] : FixMdCodec::parseOrdered(std::string(bytes.begin(), bytes.end())))
  {
    if (t == tag)
    {
      all.push_back(value);
    }
  }
  return all;
}

TEST(InstrumentScaleMarketData, ASnapshotCarriesTheDecimalsOfTheInstrument)
{
  atEveryScale(
      [](const SymbolScales& scales, const PriceRaws& p, const QtyRaws& q)
      {
        MdSnapshot snapshot;
        snapshot.orders = {entry(MdType::AddOrder, kSymbol, Side::BUY, p.p12_5, q.q1000),
                           entry(MdType::AddOrder, kSymbol, Side::SELL, p.p13_25, q.q40)};
        snapshot.hasDerivatives = true;
        snapshot.derivatives =
            entry(MdType::DerivativesUpdate, kSymbol, Side::BUY, p.p12_75, q.q700);
        snapshot.derivatives.fundingRateRaw = 12'500;

        std::vector<uint8_t> out;
        subscribed(scales, {kSymbol})->snapshot(kSymbol, snapshot, out);
        EXPECT_EQ(valuesOf(out, 270), (Values{"12.75", "12.5", "13.25"}));
        EXPECT_EQ(valuesOf(out, 271), (Values{"700", "1000", "40"}));
        EXPECT_EQ(valuesOf(out, 5001), (Values{"0.000125"}));
      });
}

TEST(InstrumentScaleMarketData, EveryIncrementCarriesTheDecimalsOfTheInstrument)
{
  atEveryScale(
      [](const SymbolScales& scales, const PriceRaws& p, const QtyRaws& q)
      {
        const auto encoder = subscribed(scales, {kSymbol});
        const auto sent = [&](MdType type, int64_t price, int64_t qty)
        {
          std::vector<uint8_t> out;
          encoder->increment(entry(type, kSymbol, Side::SELL, price, qty), out);
          Values all = valuesOf(out, 270);
          for (std::string& v : valuesOf(out, 271))
          {
            all.push_back(std::move(v));
          }
          return all;
        };
        EXPECT_EQ(sent(MdType::AddOrder, p.p12_5, q.q1000), (Values{"12.5", "1000"}));
        EXPECT_EQ(sent(MdType::Trade, p.p13_25, q.q40), (Values{"13.25", "40"}));
        EXPECT_EQ(sent(MdType::Executed, p.p12_25, q.q700), (Values{"12.25", "700"}));
        EXPECT_EQ(sent(MdType::Replace, p.p12_75, q.q3), (Values{"12.75", "3"}));
        EXPECT_EQ(sent(MdType::Cancel, p.p13_5, q.q700), (Values{"13.5", "700"}));
      });
}

TEST(InstrumentScaleMarketData, SettlementAndOpenInterestAreScaledAndTheFundingRateIsNot)
{
  atEveryScale(
      [](const SymbolScales& scales, const PriceRaws& p, const QtyRaws& q)
      {
        const auto encoder = subscribed(scales, {kSymbol});
        const std::vector<std::pair<int64_t, std::string>> rates = {{12'500, "0.000125"},
                                                                    {-12'500, "-0.000125"}};
        for (const auto& [rate, text] : rates)
        {
          MdMessage m = entry(MdType::DerivativesUpdate, kSymbol, Side::BUY, p.p13_5, q.q40);
          m.fundingRateRaw = rate;
          std::vector<uint8_t> out;
          encoder->increment(m, out);
          EXPECT_EQ(valuesOf(out, 269), (Values{"6", "C"}));
          EXPECT_EQ(valuesOf(out, 270), (Values{"13.5"}));
          EXPECT_EQ(valuesOf(out, 271), (Values{"40"}));
          EXPECT_EQ(valuesOf(out, 5001), (Values{text}));
        }
      });
}

TEST(InstrumentScaleMarketData, OneSubscriberGetsEachInstrumentAtItsOwnScale)
{
  const auto encoder = subscribed(
      tableOf({spot(kSymbol, k1e6, k1e4), spot(kOther, k1e12, k1e10)}), {kSymbol, kOther, kThird});
  const std::vector<std::pair<MdMessage, Values>> expected = {
      {entry(MdType::AddOrder, kSymbol, Side::BUY, 12'500'000, 10'000'000), {"12.5", "1000"}},
      {entry(MdType::AddOrder, kOther, Side::BUY, 12'500'000, 10'000'000),
       {"0.0000125", "0.001"}},
      {entry(MdType::AddOrder, kThird, Side::BUY, 12'500'000, 10'000'000), {"0.125", "0.1"}},
  };
  for (const auto& [message, values] : expected)
  {
    SCOPED_TRACE(message.symbol);
    std::vector<uint8_t> increment;
    encoder->increment(message, increment);
    EXPECT_EQ(valuesOf(increment, 270), Values{values[0]});
    EXPECT_EQ(valuesOf(increment, 271), Values{values[1]});

    MdSnapshot snapshot;
    snapshot.orders = {message};
    std::vector<uint8_t> full;
    encoder->snapshot(message.symbol, snapshot, full);
    EXPECT_EQ(valuesOf(full, 270), Values{values[0]});
    EXPECT_EQ(valuesOf(full, 271), Values{values[1]});
  }
}

TEST(InstrumentScaleMarketData, AtOneHundredMillionEveryByteIsWhatItWas)
{
  for (const auto& [table, scales] : tablesAtOneHundredMillion())
  {
    SCOPED_TRACE(table);
    const auto encoder = subscribed(scales, {kSymbol});
    std::vector<uint8_t> out;
    encoder->increment(
        entry(MdType::AddOrder, kSymbol, Side::BUY, 5'000'050'000'000, 125'000'000), out);
    EXPECT_EQ(readable(std::string(out.begin(), out.end())),
              "8=FIX.4.4|9=165|35=X|34=2|49=VENUE|56=CLIENT|52=20231114-22:13:20.000|262=r1|"
              "60=20231114-22:13:20.000|268=1|279=0|269=0|55=1|270=50000.5|271=1.25|"
              "273=20231114-22:13:20.000|278=7001|10=253|");

    MdMessage derivatives =
        entry(MdType::DerivativesUpdate, kSymbol, Side::BUY, 5'000'050'000'000, 125'000'000);
    derivatives.fundingRateRaw = 12'500;
    derivatives.nextFundingNs = 1'700'006'400'000'000'000;
    out.clear();
    encoder->increment(derivatives, out);
    EXPECT_EQ(readable(std::string(out.begin(), out.end())),
              "8=FIX.4.4|9=240|35=X|34=3|49=VENUE|56=CLIENT|52=20231114-22:13:20.000|262=r1|"
              "60=20231114-22:13:20.000|268=2|279=1|269=6|55=1|270=50000.5|"
              "273=20231114-22:13:20.000|279=1|269=C|55=1|271=1.25|273=20231114-22:13:20.000|"
              "5001=0.000125|5002=20231115-00:00:00.000|10=243|");
  }
}

// ---- the control panel ----

const std::string kOk = R"({"ok":true})";
const std::string kBadField = R"({"ok":false,"error":"bad_field"})";

struct Panel
{
  explicit Panel(SymbolScales scales) : registry(std::move(scales)) {}

  std::string ask(const std::string& request) { return api.handle(request); }

  void list(SymbolId id)
  {
    EXPECT_EQ(ask(R"({"method":"listInstrument","symbol":)" + std::to_string(id) +
                  R"(,"tick":0.01,"minPrice":1,"maxPrice":1000})"),
              kOk);
    sent.clear();
  }

  // The one command the request turned into.
  template <class T>
  T sentBy(const std::string& request)
  {
    sent.clear();
    EXPECT_EQ(ask(request), kOk) << request;
    if (sent.size() != 1 || !std::holds_alternative<T>(sent.front()))
    {
      ADD_FAILURE() << request << " did not send its command";
      return T{};
    }
    return std::get<T>(sent.front());
  }

  InstrumentRegistry registry;
  std::vector<InboundCommand> sent;
  ControlApi api{registry, [this](const InboundCommand& c)
                 { sent.push_back(c); }};
};

TEST(InstrumentScalePanel, GetAnswersTheBandThatSetBandWasTold)
{
  struct Case
  {
    int64_t scale;
    int64_t tick;
    int64_t from;
    int64_t to;
    const char* json;
  };
  for (const Case& c :
       {Case{k1e6, 10'000, 50'000'000, 150'000'000,
             R"({"ok":true,"symbol":1,"tick":0.010000,"minPrice":50.000000,)"
             R"("maxPrice":150.000000,"halted":false,"triggerRef":"last"})"},
        Case{k1e8, 1'000'000, 5'000'000'000, 15'000'000'000,
             R"({"ok":true,"symbol":1,"tick":0.01000000,"minPrice":50.00000000,)"
             R"("maxPrice":150.00000000,"halted":false,"triggerRef":"last"})"},
        Case{k1e12, 10'000'000'000, 50'000'000'000'000, 150'000'000'000'000,
             R"({"ok":true,"symbol":1,"tick":0.010000000000,"minPrice":50.000000000000,)"
             R"("maxPrice":150.000000000000,"halted":false,"triggerRef":"last"})"}})
  {
    SCOPED_TRACE(c.scale);
    Panel panel(tableOf(c.scale, k1e4));
    const auto listed = panel.sentBy<ListInstrument>(
        R"({"method":"listInstrument","symbol":1,"tick":0.01,"minPrice":1,"maxPrice":1000})");
    EXPECT_EQ(listed.tickSize.raw(), c.tick);

    const auto band =
        panel.sentBy<SetBands>(R"({"method":"setBand","symbol":1,"minPrice":50,"maxPrice":150})");
    EXPECT_EQ(band.minPrice.raw(), c.from);
    EXPECT_EQ(band.maxPrice.raw(), c.to);
    EXPECT_EQ(panel.ask(R"({"method":"get","symbol":1})"), c.json);
  }
}

TEST(InstrumentScalePanel, EveryLimitAndCorrectionIsInTheUnitsOfTheInstrument)
{
  atEveryScale(
      [](const SymbolScales& scales, const PriceRaws& p, const QtyRaws& q)
      {
        Panel panel(scales);
        panel.list(kSymbol);

        const auto limits = panel.sentBy<SetRiskLimits>(
            R"({"method":"setRiskLimits","symbol":1,"maxOrderQty":1000,)"
            R"("maxOrderNotional":2500.5,"maxPositionQty":700})");
        EXPECT_EQ(limits.maxOrderQty.raw(), q.q1000);
        EXPECT_EQ(limits.maxPositionQty.raw(), q.q700);
        EXPECT_EQ(limits.maxOrderNotional.raw(), 250'050'000'000);

        const auto account = panel.sentBy<SetAccountRiskLimits>(
            R"({"method":"setAccountRiskLimits","symbol":1,"account":5,"maxOrderQty":700,)"
            R"("maxOrderNotional":2500.5,"maxPositionQty":1000})");
        EXPECT_EQ(account.maxOrderQty.raw(), q.q700);
        EXPECT_EQ(account.maxPositionQty.raw(), q.q1000);
        EXPECT_EQ(account.maxOrderNotional.raw(), 250'050'000'000);

        const auto down = panel.sentBy<AdjustPosition>(
            R"({"method":"adjustPosition","symbol":1,"account":5,"qtyDelta":-40,"entry":12.75,)"
            R"("reason":"manual"})");
        EXPECT_EQ(down.qtyDeltaRaw, -q.q40);
        EXPECT_EQ(down.entryRaw, p.p12_75);
        const auto up = panel.sentBy<AdjustPosition>(
            R"({"method":"adjustPosition","symbol":1,"account":5,"qtyDelta":3,)"
            R"("reason":"manual"})");
        EXPECT_EQ(up.qtyDeltaRaw, q.q3);

        const auto close = panel.sentBy<ForceClosePosition>(
            R"({"method":"forceClosePosition","symbol":1,"account":5,"qty":40})");
        EXPECT_EQ(close.qtyRaw, q.q40);
      });
}

TEST(InstrumentScalePanel, AListingIsInTheUnitsOfTheInstrumentLiveAndOnReplay)
{
  for (const PriceRaws& p : kPrices)
  {
    SCOPED_TRACE(p.scale);
    const SymbolScales scales = tableOf(p.scale, k1e4);
    Panel panel(scales);
    const auto record = panel.sentBy<ListInstrument>(
        R"({"method":"listInstrument","symbol":1,"tick":0.01,"minPrice":12.25,"maxPrice":13.5})");
    EXPECT_EQ(record.tickSize.raw(), p.p0_01);
    EXPECT_EQ(record.minPrice.raw(), p.p12_25);
    EXPECT_EQ(record.maxPrice.raw(), p.p13_5);

    Panel replayed(scales);
    ASSERT_TRUE(replayed.registry.apply(InboundCommand{record}));
    for (const InstrumentRegistry* registry : {&panel.registry, &replayed.registry})
    {
      const SymbolConfig* c = registry->get(kSymbol);
      ASSERT_NE(c, nullptr);
      EXPECT_EQ(c->priceScale, p.scale);
      EXPECT_EQ(c->qtyScale, 10'000);
      EXPECT_EQ(c->tickSize.raw(), p.p0_01);
      EXPECT_EQ(c->minPrice.raw(), p.p12_25);
      EXPECT_EQ(c->maxPrice.raw(), p.p13_5);
    }
    EXPECT_EQ(replayed.ask(R"({"method":"get","symbol":1})"),
              panel.ask(R"({"method":"get","symbol":1})"));

    const auto band = replayed.sentBy<SetBands>(
        R"({"method":"setBand","symbol":1,"minPrice":12.5,"maxPrice":13.25})");
    EXPECT_EQ(band.minPrice.raw(), p.p12_5);
    EXPECT_EQ(band.maxPrice.raw(), p.p13_25);
  }
}

TEST(InstrumentScalePanel, AnInstrumentWithOtherScalesThanTheTableIsNotListed)
{
  struct Case
  {
    const char* what;
    SymbolScales table;
    int64_t priceScale;
    int64_t qtyScale;
  };
  const Case cases[] = {
      {"another price scale", tableOf(k1e6, k1e4), k1e12, k1e4},
      {"another quantity scale", tableOf(k1e6, k1e4), k1e6, k1e10},
      {"the two swapped", tableOf(k1e6, k1e4), k1e4, k1e6},
      {"price left at 1e8", tableOf(k1e6, k1e4), k1e8, k1e4},
      {"quantity left at 1e8", tableOf(k1e6, k1e4), k1e6, k1e8},
      {"both left at 1e8", tableOf(k1e6, k1e4), k1e8, k1e8},
      {"an empty table, a price scale", SymbolScales{}, k1e6, k1e8},
      {"an empty table, a quantity scale", SymbolScales{}, k1e8, k1e4},
      {"the scales of another instrument", tableOf({spot(kOther, k1e6, k1e4)}), k1e6, k1e4},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.what);
    InstrumentRegistry registry(c.table);
    EXPECT_THROW(registry.listInstrument(spot(kSymbol, c.priceScale, c.qtyScale)),
                 std::invalid_argument);
    EXPECT_FALSE(registry.has(kSymbol));
    EXPECT_EQ(registry.get(kSymbol), nullptr);
    EXPECT_EQ(registry.size(), 0u);
    EXPECT_TRUE(registry.list().empty());
  }
}

TEST(InstrumentScalePanel, AnInstrumentWithTheScalesOfTheTableIsListedOnce)
{
  InstrumentRegistry registry(tableOf({spot(kSymbol, k1e6, k1e4), spot(kOther, k1e12, 1)}));
  const SymbolConfig instruments[] = {
      spot(kSymbol, k1e6, k1e4),
      spot(kOther, k1e12, 1),
      spot(kThird, k1e8, k1e8),  // not in the table
  };
  for (const SymbolConfig& c : instruments)
  {
    SCOPED_TRACE(c.id);
    EXPECT_THROW(registry.listInstrument(spot(c.id, k1e10, k1e6)), std::invalid_argument);
    EXPECT_TRUE(registry.listInstrument(c));

    SymbolConfig again = c;
    again.tickSize = Price::fromRaw(7);
    EXPECT_FALSE(registry.listInstrument(again));

    const SymbolConfig* listed = registry.get(c.id);
    ASSERT_NE(listed, nullptr);
    EXPECT_EQ(listed->priceScale, c.priceScale);
    EXPECT_EQ(listed->qtyScale, c.qtyScale);
    EXPECT_EQ(listed->tickSize.raw(), 0);
  }
  EXPECT_EQ(registry.list(), (std::vector<SymbolId>{kSymbol, kOther, kThird}));
}

TEST(InstrumentScalePanel, AReplayedListingHasTheScalesOfTheTable)
{
  InstrumentRegistry registry(tableOf({spot(kSymbol, k1e6, k1e4), spot(kOther, k1e12, 1)}));
  struct Case
  {
    SymbolId symbol;
    int64_t priceScale;
    int64_t qtyScale;
  };
  for (const Case& c : {Case{kSymbol, 1'000'000, 10'000}, Case{kOther, 1'000'000'000'000, 1},
                        Case{kThird, 100'000'000, 100'000'000}})  // the last is not in the table
  {
    SCOPED_TRACE(c.symbol);
    ListInstrument record;
    record.symbol = c.symbol;
    record.tickSize = Price::fromRaw(5);
    record.lotSize = Quantity::fromRaw(3);
    ASSERT_TRUE(registry.apply(InboundCommand{record}));

    const SymbolConfig* listed = registry.get(c.symbol);
    ASSERT_NE(listed, nullptr);
    EXPECT_EQ(listed->priceScale, c.priceScale);
    EXPECT_EQ(listed->qtyScale, c.qtyScale);
    EXPECT_EQ(listed->tickSize.raw(), 5);
    EXPECT_EQ(listed->lotSize.raw(), 3);
  }
}

TEST(InstrumentScalePanel, EachInstrumentIsReadAtItsOwnScale)
{
  Panel panel(tableOf({spot(kSymbol, k1e6, k1e4), spot(kOther, k1e12, 1)}));
  const std::vector<std::pair<SymbolId, Raws>> expected = {
      {kSymbol, {50'000'000, 30'000}},
      {kOther, {50'000'000'000'000, 3}},
      {kThird, {5'000'000'000, 300'000'000}},  // not in the table
  };
  for (const auto& [symbol, raws] : expected)
  {
    SCOPED_TRACE(symbol);
    panel.list(symbol);
    const std::string id = std::to_string(symbol);
    EXPECT_EQ(panel
                  .sentBy<SetBands>(R"({"method":"setBand","symbol":)" + id +
                                    R"(,"minPrice":50,"maxPrice":150})")
                  .minPrice.raw(),
              raws[0]);
    EXPECT_EQ(panel
                  .sentBy<ForceClosePosition>(R"({"method":"forceClosePosition","symbol":)" + id +
                                              R"(,"account":5,"qty":3})")
                  .qtyRaw,
              raws[1]);
  }
}

// A double holds sixteen digits; these have nineteen.
TEST(InstrumentScalePanel, ADecimalIsReadToTheLastDigit)
{
  {
    Panel panel(tableOf(k1e8, k1e4));
    panel.list(kSymbol);
    EXPECT_EQ(panel
                  .sentBy<SetBands>(R"({"method":"setBand","symbol":1,"minPrice":1,)"
                                    R"("maxPrice":12345678901.23456789})")
                  .maxPrice.raw(),
              1'234'567'890'123'456'789);
    EXPECT_EQ(panel
                  .sentBy<AdjustPosition>(
                      R"({"method":"adjustPosition","symbol":1,"account":5,)"
                      R"("qtyDelta":-123456789012345.6789,"reason":"manual"})")
                  .qtyDeltaRaw,
              -1'234'567'890'123'456'789);
    EXPECT_EQ(panel
                  .sentBy<SetRiskLimits>(
                      R"({"method":"setRiskLimits","symbol":1,"maxOrderQty":1,)"
                      R"("maxOrderNotional":12345678901.23456789})")
                  .maxOrderNotional.raw(),
              1'234'567'890'123'456'789);
  }
  Panel panel(tableOf(k1e12, k1e10));
  panel.list(kSymbol);
  EXPECT_EQ(panel
                .sentBy<SetBands>(R"({"method":"setBand","symbol":1,"minPrice":1,)"
                                  R"("maxPrice":1234567.123456789012})")
                .maxPrice.raw(),
            1'234'567'123'456'789'012);
  EXPECT_EQ(panel
                .sentBy<ForceClosePosition>(
                    R"({"method":"forceClosePosition","symbol":1,"account":5,)"
                    R"("qty":123456789.0123456789})")
                .qtyRaw,
            1'234'567'890'123'456'789);
}

TEST(InstrumentScalePanel, DigitsTheInstrumentCannotCarryAreRefusedAndNothingChanges)
{
  Panel panel(tableOf({spot(kSymbol, k1e6, k1e4), spot(kOther, k1e6, k1e4)}));
  panel.list(kSymbol);
  const std::string before = panel.ask(R"({"method":"get","symbol":1})");
  for (const char* request : {
           R"({"method":"setBand","symbol":1,"minPrice":50.0000001,"maxPrice":150})",
           R"({"method":"setBand","symbol":1,"minPrice":50,"maxPrice":150.0000001})",
           R"({"method":"setRiskLimits","symbol":1,"maxOrderQty":0.00001,"maxOrderNotional":1})",
           R"({"method":"setRiskLimits","symbol":1,"maxOrderQty":1,"maxOrderNotional":0.000000001})",
           R"({"method":"setRiskLimits","symbol":1,"maxPositionQty":700.00005})",
           R"({"method":"setAccountRiskLimits","symbol":1,"account":5,"maxOrderQty":0.00001,"maxOrderNotional":1})",
           R"({"method":"setAccountRiskLimits","symbol":1,"account":5,"maxOrderQty":1,"maxOrderNotional":0.000000001})",
           R"({"method":"setAccountRiskLimits","symbol":1,"account":5,"maxPositionQty":700.00005})",
           R"({"method":"adjustPosition","symbol":1,"account":5,"qtyDelta":1.00005,"reason":"manual"})",
           R"({"method":"adjustPosition","symbol":1,"account":5,"qtyDelta":-1.00005,"reason":"manual"})",
           R"({"method":"adjustPosition","symbol":1,"account":5,"entry":12.0000001,"reason":"manual"})",
           R"({"method":"forceClosePosition","symbol":1,"account":5,"qty":1.00005})",
           R"({"method":"listInstrument","symbol":2,"tick":0.0000001})",
           R"({"method":"listInstrument","symbol":2,"minPrice":1.0000001})",
           R"({"method":"listInstrument","symbol":2,"maxPrice":1.0000001})",
           // Above what the scale holds.
           R"({"method":"setBand","symbol":1,"minPrice":50,"maxPrice":9223372036854.775808})",
           R"({"method":"setRiskLimits","symbol":1,"maxPositionQty":922337203685477.5808})",
           R"({"method":"adjustPosition","symbol":1,"account":5,"qtyDelta":-922337203685478,"reason":"manual"})",
           R"({"method":"forceClosePosition","symbol":1,"account":5,"qty":922337203685478})",
       })
  {
    EXPECT_EQ(panel.ask(request), kBadField) << request;
  }
  EXPECT_TRUE(panel.sent.empty());
  EXPECT_EQ(panel.ask(R"({"method":"get","symbol":1})"), before);
  EXPECT_FALSE(panel.registry.has(kOther));
}

// A client that prints 0.0003 as 3e-4 means the same number.
TEST(InstrumentScalePanel, AnExponentIsReadAtTheScaleOfTheInstrument)
{
  struct Case
  {
    int64_t scale;
    const char* text;
    std::optional<int64_t> raw;
  };
  const Case cases[] = {
      {1, "4e1", 40},
      {1, "5.5e0", std::nullopt},
      {1, "4e-1", std::nullopt},
      {k1e4, "3e-4", 3},    // the double is just below 3
      {k1e4, "7e-2", 700},  // and here just above 700
      {k1e4, "1.5e1", 150'000},
      {k1e4, "4e-05", std::nullopt},
      {k1e4, "1.00005e0", std::nullopt},
      {k1e6, "82e-1", 8'200'000},
      {k1e10, "1e-10", 1},
      {k1e10, "1e-11", std::nullopt},
      {k1e4, R"(".5")", 5'000},
      {k1e4, R"("5.")", 50'000},
      {k1e4, R"(".00005")", std::nullopt},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(std::string(c.text) + " at " + std::to_string(c.scale));
    Panel panel(tableOf(k1e6, c.scale));
    panel.list(kSymbol);
    const std::string close =
        R"({"method":"forceClosePosition","symbol":1,"account":5,"qty":)" + std::string(c.text) + "}";
    const std::string limit =
        R"({"method":"setRiskLimits","symbol":1,"maxPositionQty":)" + std::string(c.text) + "}";
    if (c.raw)
    {
      EXPECT_EQ(panel.sentBy<ForceClosePosition>(close).qtyRaw, *c.raw);
      EXPECT_EQ(panel.sentBy<SetRiskLimits>(limit).maxPositionQty.raw(), *c.raw);
      continue;
    }
    EXPECT_EQ(panel.ask(close), kBadField);
    EXPECT_EQ(panel.ask(limit), kBadField);
    EXPECT_TRUE(panel.sent.empty());
  }
}

TEST(InstrumentScalePanel, ZerosPastTheScaleAreRead)
{
  Panel panel(tableOf(k1e6, 1));
  panel.list(kSymbol);
  EXPECT_EQ(panel
                .sentBy<SetBands>(R"({"method":"setBand","symbol":1,"minPrice":50.000001000,)"
                                  R"("maxPrice":150.0000000000})")
                .minPrice.raw(),
            50'000'001);
  EXPECT_EQ(panel
                .sentBy<ForceClosePosition>(
                    R"({"method":"forceClosePosition","symbol":1,"account":5,"qty":40.00})")
                .qtyRaw,
            40);
}

TEST(InstrumentScalePanel, AListingThatNamesAScaleIsRefused)
{
  const std::pair<const char*, const char*> cases[] = {
      {R"("priceScale":100000000)", "priceScale"},
      {R"("qtyScale":100000000)", "qtyScale"},
      {R"("priceScale":1000000)", "priceScale"},  // what the table says
      {R"("qtyScale":10000)", "qtyScale"},        // what the table says
      {R"("priceScale":1000000,"qtyScale":10000)", "priceScale"},
  };
  for (const auto& [scale, named] : cases)
  {
    SCOPED_TRACE(scale);
    Panel panel(tableOf(k1e6, k1e4));
    EXPECT_EQ(panel.ask(R"({"method":"listInstrument","symbol":1,"tick":0.01,)" +
                        std::string(scale) + "}"),
              R"({"ok":false,"error":"unknown_field","field":")" + std::string(named) + "\"}");
    EXPECT_FALSE(panel.registry.has(kSymbol));
    EXPECT_EQ(panel.registry.size(), 0u);
    EXPECT_TRUE(panel.sent.empty());
  }
}

TEST(InstrumentScalePanel, AFieldOfARegisteredMethodIsReadAtTheScaleItIsGiven)
{
  const ControlRequest::Fields fields = {
      {"limit", "1000"}, {"down", "-0.0001"}, {"fine", "0.00001"}, {"word", "many"}};
  InstrumentRegistry registry(SymbolScales{});
  const ControlRequest::CommandSink sink;
  const ControlRequest request(fields, registry, sink);

  Quantity out = Quantity::fromRaw(77);
  ASSERT_TRUE(request.decimalField("limit", out, k1e4));
  EXPECT_EQ(out.raw(), 10'000'000);
  ASSERT_TRUE(request.decimalField("limit", out, 1));
  EXPECT_EQ(out.raw(), 1'000);
  ASSERT_TRUE(request.optionalDecimalField("limit", out, k1e10));
  EXPECT_EQ(out.raw(), 10'000'000'000'000);
  ASSERT_TRUE(request.decimalField("down", out, k1e4));
  EXPECT_EQ(out.raw(), -1);

  EXPECT_FALSE(request.decimalField("fine", out, k1e4));
  EXPECT_FALSE(request.optionalDecimalField("fine", out, k1e4));
  EXPECT_FALSE(request.optionalDecimalField("word", out, k1e4));
  EXPECT_FALSE(request.decimalField("absent", out, k1e4));
  EXPECT_TRUE(request.optionalDecimalField("absent", out, k1e4));
  EXPECT_EQ(out.raw(), -1) << "a field that was not read changed the value";
}

// ---- money ----

constexpr uint64_t kSeller = 1;
constexpr uint64_t kBuyer = 2;

int64_t total(const Ledger& ledger, uint64_t account, AssetId asset)
{
  return static_cast<int64_t>(ledger.total(account, asset));
}

struct Market
{
  Market(int64_t priceScale, int64_t qtyScale)
      : engine(spot(kSymbol, priceScale, qtyScale), [this](const OutboundEvent& e)
               { events.push_back(e); })
  {
    engine.setLedger(&ledger);
    ledger.deposit(kSeller, coinOf(kSymbol), 50'000 * thousandCoins(qtyScale));
    ledger.deposit(kBuyer, kMoney, 100'000'000'000'000);
  }

  static int64_t thousandCoins(int64_t qtyScale)
  {
    for (const QtyRaws& q : kQuantities)
    {
      if (q.scale == qtyScale)
      {
        return q.q1000;
      }
    }
    ADD_FAILURE() << "no raws for " << qtyScale;
    return 0;
  }

  const OrderExecuted* fillOf(uint64_t account) const
  {
    for (const OutboundEvent& e : events)
    {
      if (const auto* x = std::get_if<OrderExecuted>(&e); x != nullptr && x->account == account)
      {
        return x;
      }
    }
    return nullptr;
  }

  Ledger ledger;
  std::vector<OutboundEvent> events;
  MatchingEngine<MatchingBook> engine;
};

// Thirty million coins for sale at 0.01; a thousand are bought.
void expectAThousandCoinsForTen(const Market& m, const QtyRaws& q)
{
  const AssetId coin = coinOf(kSymbol);
  EXPECT_EQ(total(m.ledger, kBuyer, coin), q.q1000);
  EXPECT_EQ(total(m.ledger, kBuyer, kMoney), 99'999'000'000'000);
  EXPECT_EQ(total(m.ledger, kSeller, kMoney), 1'000'000'000);
  EXPECT_EQ(total(m.ledger, kSeller, coin), 49'999 * q.q1000);
  EXPECT_EQ(static_cast<int64_t>(m.ledger.reserved(kSeller, coin)), 29'999 * q.q1000);
  EXPECT_EQ(static_cast<int64_t>(m.ledger.reserved(kBuyer, kMoney)), 0);
}

TEST(InstrumentScaleMoney, AThousandCoinsAtACentCostTenThroughFix)
{
  atEveryScale(
      [](const SymbolScales& scales, const PriceRaws& p, const QtyRaws& q)
      {
        Market m(p.scale, q.scale);
        for (const char* order : {"35=D|11=11|55=1|1=1|54=2|38=30000000|40=2|44=0.01|",
                                  "35=D|11=12|55=1|1=2|54=1|38=1000|40=2|44=0.01|"})
        {
          m.engine.submit(InboundCommand{fromFix<NewOrder>(scales, order)});
        }
        expectAThousandCoinsForTen(m, q);

        const OrderExecuted* bought = m.fillOf(kBuyer);
        ASSERT_NE(bought, nullptr);
        EXPECT_EQ(bodyOf(FixCodec::encode(scales, *bought)),
                  "35=8|37=12|11=12|55=1|150=F|39=2|32=1000|31=0.01|6=0.01|151=0|14=1000|");
        const OrderExecuted* sold = m.fillOf(kSeller);
        ASSERT_NE(sold, nullptr);
        EXPECT_EQ(bodyOf(FixCodec::encode(scales, *sold)),
                  "35=8|37=11|11=11|55=1|150=F|39=1|32=1000|31=0.01|6=0.01|151=29999000|14=1000|");
      });
}

TEST(InstrumentScaleMoney, AThousandCoinsAtACentCostTenThroughJson)
{
  atEveryScale(
      [](const SymbolScales& scales, const PriceRaws& p, const QtyRaws& q)
      {
        Market m(p.scale, q.scale);
        for (const char* order :
             {R"({"action":"new","id":11,"side":"sell","qty":30000000,"price":0.01,"account":1,"symbol":1})",
              R"({"action":"new","id":12,"side":"buy","qty":1000,"price":0.01,"account":2,"symbol":1})"})
        {
          m.engine.submit(InboundCommand{fromJson<NewOrder>(scales, order)});
        }
        expectAThousandCoinsForTen(m, q);

        const OrderExecuted* bought = m.fillOf(kBuyer);
        ASSERT_NE(bought, nullptr);
        EXPECT_EQ(RestJson::encode(scales, *bought),
                  R"({"type":"executed","id":12,"clOrdId":12,"lastQty":1000,"leaves":0,)"
                  R"("complete":true})");
      });
}

TEST(InstrumentScaleMoney, AMassQuoteReservesWhatItsDecimalsCost)
{
  atEveryScale(
      [](const SymbolScales& scales, const PriceRaws& p, const QtyRaws& q)
      {
        Market m(p.scale, q.scale);
        m.ledger.deposit(kBuyer, coinOf(kSymbol), q.q1000);
        m.engine.submit(InboundCommand{fromFix<QuoteLadder>(
            scales,
            "35=i|1=2|117=77|299=1|55=1|132=12.5|133=13.25|134=1000|135=700|"
            "299=2|55=1|132=12.25|133=13.5|134=40|135=3|")});
        // 12.5 x 1000 + 12.25 x 40
        EXPECT_EQ(static_cast<int64_t>(m.ledger.reserved(kBuyer, kMoney)), 1'299'000'000'000);
        EXPECT_EQ(static_cast<int64_t>(m.ledger.reserved(kBuyer, coinOf(kSymbol))),
                  q.q700 + q.q3);
      });
}

}  // namespace
