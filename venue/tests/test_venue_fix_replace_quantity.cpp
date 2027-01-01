/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * OrderQty (38) on a FIX replace is the size of the whole order, what it has
 * already executed included: 38=80 on an order that has filled 30 leaves 50
 * working, and the order can never execute more than 80 in all. The same number
 * in an SBE or a JSON amend is what stays open.
 *
 * The replaces here are the bytes a client sends, taken through
 * FixCodec::decode into an engine, and the answers are the bytes it gets back.
 */
#include "lrvx-venue/fix_codec.h"
#include "lrvx-venue/ledger.h"
#include "lrvx-venue/matching_book.h"
#include "lrvx-venue/matching_engine.h"
#include "lrvx-venue/rest_json.h"
#include "lrvx-venue/sbe_order_entry_codec.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;

namespace
{

constexpr SymbolId SYM = 1;
constexpr AssetId BASE = 0;
constexpr uint64_t OWNER = 7;
constexpr uint64_t OTHER = 8;
constexpr uint64_t TAKER = 9;
constexpr OrderId ORDER = 1;

Price px(double v) { return Price::fromDouble(v); }
Quantity qty(double v) { return Quantity::fromDouble(v); }
Volume vol(double v) { return Volume::fromDouble(v); }

SymbolConfig cfg()
{
  SymbolConfig c;
  c.id = SYM;
  c.tickSize = px(0.01);
  c.minPrice = px(60);
  c.maxPrice = px(140);
  c.lastLookWindowNs = DurationNs{1000000};
  return c;
}

NewOrder limit(OrderId id, Side s, double p, double q, uint64_t acct)
{
  NewOrder o;
  o.id = id;
  o.symbol = SYM;
  o.side = s;
  o.type = OrderType::LIMIT;
  o.price = px(p);
  o.quantity = qty(q);
  o.accountId = acct;
  return o;
}

using Fields = std::vector<std::pair<int, std::string>>;

std::string message(const Fields& fields)
{
  std::string body;
  for (const auto& [tag, value] : fields)
  {
    body += std::to_string(tag) + "=" + value + FixCodec::SOH;
  }
  return FixCodec::frame(body);
}

// OrderCancelReplaceRequest. An empty price leaves tag 44 out.
std::string replace(const std::string& orderQty, const std::string& price = "", OrderId id = ORDER)
{
  Fields f{{35, "G"}, {11, "5001"}, {41, std::to_string(id)}, {55, "1"}, {1, "7"}, {54, "2"}, {40, "2"}, {38, orderQty}};
  if (!price.empty())
  {
    f.emplace_back(44, price);
  }
  return message(f);
}

std::map<int, std::string> parse(const std::string& msg)
{
  std::map<int, std::string> out;
  for (size_t at = 0; at < msg.size();)
  {
    const size_t eq = msg.find('=', at);
    const size_t end = msg.find(FixCodec::SOH, eq);
    out[std::stoi(msg.substr(at, eq - at))] = msg.substr(eq + 1, end - eq - 1);
    at = end + 1;
  }
  return out;
}

using Reports = std::vector<std::string>;

struct Desk
{
  Ledger ledger;
  std::vector<OutboundEvent> events;  // of the last command
  MatchingEngine<MatchingBook> engine;

  explicit Desk(const SymbolConfig& c = cfg())
      : engine(c, [this](const OutboundEvent& e)
               { events.push_back(e); })
  {
    for (const uint64_t account : {OWNER, OTHER, TAKER})
    {
      ledger.deposit(account, BASE, amountOf(qty(1000)));
      ledger.deposit(account, 1, amountOf(vol(100000)));
    }
    engine.setLedger(&ledger, 999);
  }
  Desk(const Desk&) = delete;

  void send(const InboundCommand& c)
  {
    events.clear();
    engine.submit(c, 1);
  }

  // The reports about one order, as the tags a client reconciles with.
  Reports reports(OrderId id = ORDER) const
  {
    Reports out;
    for (const auto& e : events)
    {
      const std::string msg = FixCodec::encode(SymbolScales{}, e);
      if (msg.empty())
      {
        continue;
      }
      const auto tags = parse(msg);
      if (!tags.contains(37) || tags.at(37) != std::to_string(id))
      {
        continue;
      }
      std::string line;
      for (const int tag : {35, 434, 58, 150, 39, 32, 151, 14, 44})
      {
        if (const auto it = tags.find(tag); it != tags.end())
        {
          line += (line.empty() ? "" : " ") + std::to_string(tag) + "=" + it->second;
        }
      }
      out.push_back(line);
      // OrderQty is not on the venue's reports today. Should it ever be, it has
      // to be the whole order.
      if (tags.contains(38) && tags.contains(151) && tags.at(150) == "5")
      {
        EXPECT_EQ(std::stod(tags.at(38)), std::stod(tags.at(151)) + std::stod(tags.at(14)));
      }
    }
    return out;
  }

  Reports fix(const std::string& msg)
  {
    std::string reason;
    const std::optional<InboundCommand> c = FixCodec::decode(SymbolScales{}, msg, &reason);
    if (!c)
    {
      ADD_FAILURE() << "not decoded: " << reason;
      return {};
    }
    send(*c);
    return reports();
  }

  // An ask of 100 at 100 that has filled `filled`.
  void restFilled(double filled, bool lastLook = false, double visible = 0)
  {
    NewOrder o = limit(ORDER, Side::SELL, 100, 100, OWNER);
    o.lastLook = lastLook;
    o.visibleQuantity = qty(visible);
    send(o);
    if (filled > 0)
    {
      take(filled);
      if (lastLook)
      {
        decide(true);
      }
    }
    ASSERT_EQ(open(), 100 - filled);
  }
  void take(double quantity) { send(limit(nextTaker_++, Side::BUY, 100, quantity, TAKER)); }

  // The owner's answer to the hold that is open, or to the one named.
  void decide(bool accept, uint64_t heldId = 0, uint64_t account = OWNER)
  {
    if (heldId == 0)
    {
      engine.forEachHold([&](const auto& h)
                         { heldId = h.id; });
    }
    LastLookDecision d;
    d.heldId = heldId;
    d.symbol = SYM;
    d.accept = accept;
    d.accountId = account;
    send(d);
  }

  double open(OrderId id = ORDER) const
  {
    const RestingOrder* o = engine.book().find(id);
    return o == nullptr ? 0 : (o->leaves + o->hidden).toDouble();
  }
  double reservedBase() const
  {
    return static_cast<double>(ledger.reserved(OWNER, BASE)) / static_cast<double>(amountOf(qty(1)));
  }

 private:
  OrderId nextTaker_{100};
};

std::string replaced(const std::string& leaves, const std::string& cum, const std::string& price = "100")
{
  return "35=8 150=5 39=5 151=" + leaves + " 14=" + cum + " 44=" + price;
}

std::string canceled(const std::string& leaves, const std::string& cum)
{
  return "35=8 150=4 39=4 151=" + leaves + " 14=" + cum;
}

std::string refused(const std::string& reason) { return "35=9 434=2 58=" + reason + " 39=0"; }

// ---- 38 is the whole order ------------------------------------------------

// The order has filled 30 of 100.
TEST(VenueFixReplace, OrderQtyCountsWhatTheOrderHasAlreadyFilled)
{
  struct Case
  {
    const char *orderQty, *price;
    double open;
    const char *leaves, *at;
    bool keepsPlace;
  };
  for (const Case& t : {
           Case{"80", "", 50, "50", "100", true},
           Case{"80", "100", 50, "50", "100", true},
           Case{"80", "101", 50, "50", "101", false},
           Case{"80", "99.5", 50, "50", "99.5", false},
           Case{"31", "", 1, "1", "100", true},
           Case{"100", "", 70, "70", "100", true},
           Case{"100", "101", 70, "70", "101", false},
           Case{"101", "", 71, "71", "100", false},
           Case{"150", "", 120, "120", "100", false},
           Case{"150", "101", 120, "120", "101", false},
       })
  {
    SCOPED_TRACE(::testing::Message() << "38=" << t.orderQty << " 44=" << t.price);
    Desk d;
    d.restFilled(30);
    EXPECT_EQ(d.fix(replace(t.orderQty, t.price)), Reports{replaced(t.leaves, "30", t.at)});
    ASSERT_EQ(d.events.size(), 1u);
    EXPECT_EQ(std::get<OrderModified>(d.events[0]).priorityKept, t.keepsPlace);
    EXPECT_EQ(d.open(), t.open);
    EXPECT_EQ(d.reservedBase(), t.open);
  }
}

TEST(VenueFixReplace, AnOrderThatHasNotTradedGetsTheSizeItNames)
{
  Desk d;
  d.restFilled(0);
  EXPECT_EQ(d.fix(replace("80")), Reports{replaced("80", "0")});
  EXPECT_EQ(d.fix(replace("120", "101")), Reports{replaced("120", "0", "101")});
  EXPECT_EQ(d.open(), 120);
}

// The whole point of the number: whatever is thrown at the order afterwards, it
// executes 80 in all.
TEST(VenueFixReplace, AReplacedOrderExecutesNoMoreThanItsOrderQty)
{
  Desk d;
  d.restFilled(30);
  d.fix(replace("80"));
  d.take(500);
  EXPECT_EQ(d.reports(), Reports{"35=8 150=F 39=2 32=50 151=0 14=80"});
  EXPECT_EQ(d.open(), 0);
  EXPECT_TRUE(d.ledger.total(OWNER, BASE) == amountOf(qty(1000 - 80)));
}

// ---- 38 not above what is filled ------------------------------------------

TEST(VenueFixReplace, OrderQtyNotAboveTheFilledEndsTheOrderWhateverPriceItNames)
{
  // None, its own, a good one, one that would trade, off the tick, outside the
  // collar.
  for (const char* price : {"", "100", "101", "90", "101.005", "1000"})
  {
    for (const char* orderQty : {"30", "29", "1"})
    {
      SCOPED_TRACE(::testing::Message() << "38=" << orderQty << " 44=" << price);
      Desk d;
      d.restFilled(30);
      d.send(limit(50, Side::BUY, 95, 10, TAKER));
      EXPECT_EQ(d.fix(replace(orderQty, price)), Reports{canceled("70", "30")});
      ASSERT_EQ(d.events.size(), 1u);
      const auto& c = std::get<OrderCanceled>(d.events[0]);
      EXPECT_EQ(c.reason, CancelReason::UserRequested);
      EXPECT_EQ(c.account, OWNER);
      EXPECT_EQ(d.engine.book().find(ORDER), nullptr);
      EXPECT_EQ(d.reservedBase(), 0);

      EXPECT_EQ(d.fix(replace("80")), Reports{"35=9 434=2 58=UnknownOrder 39=8"});
    }
  }
}

TEST(VenueFixReplace, OrderQtyNotAboveTheFilledEndsTheOrderInAHaltedInstrumentToo)
{
  for (const AdminAction a : {AdminAction::Halt, AdminAction::CloseSession, AdminAction::BeginPreOpen})
  {
    Desk d;
    d.restFilled(30);
    d.send(AdminCmd{SYM, a, {}});
    EXPECT_EQ(d.fix(replace("30", "101")), Reports{canceled("70", "30")});
    EXPECT_EQ(d.engine.restingOrderCount(), 0u);
  }
}

// It asks for an end, not for a small order.
TEST(VenueFixReplace, OrderQtyNotAboveTheFilledEndsTheOrderEvenBelowTheMinimum)
{
  SymbolConfig c = cfg();
  c.minQty = qty(10);
  Desk d{c};
  d.restFilled(30);
  EXPECT_EQ(d.fix(replace("5")), Reports{canceled("70", "30")});
  EXPECT_EQ(d.open(), 0);
}

// Zero is no size for an order, so it is refused rather than read as a cancel.
TEST(VenueFixReplace, AnOrderQtyOfZeroIsRefused)
{
  Desk d;
  d.restFilled(30);
  EXPECT_EQ(d.fix(replace("0")), Reports{refused("InvalidQuantity")});
  EXPECT_EQ(d.open(), 70);
}

// ---- in a row -------------------------------------------------------------

TEST(VenueFixReplace, ReplacesInARowEachCountFromTheWholeOrder)
{
  Desk d;
  d.restFilled(30);
  EXPECT_EQ(d.fix(replace("80")), Reports{replaced("50", "30")});
  EXPECT_EQ(d.fix(replace("80")), Reports{replaced("50", "30")});  // sent twice, it changes nothing
  EXPECT_EQ(d.fix(replace("60", "101")), Reports{replaced("30", "30", "101")});
  EXPECT_EQ(d.fix(replace("90", "100")), Reports{replaced("60", "30")});
  d.take(10);
  EXPECT_EQ(d.reports(), Reports{"35=8 150=F 39=1 32=10 151=50 14=40"});
  EXPECT_EQ(d.fix(replace("90")), Reports{replaced("50", "40")});
  EXPECT_EQ(d.fix(replace("45")), Reports{replaced("5", "40")});
  EXPECT_EQ(d.reservedBase(), 5);
  EXPECT_EQ(d.fix(replace("40")), Reports{canceled("5", "40")});
}

TEST(VenueFixReplace, AReplaceThatTradesCountsBothFills)
{
  Desk d;
  d.restFilled(30);
  d.send(limit(50, Side::BUY, 95, 20, TAKER));
  EXPECT_EQ(d.fix(replace("80", "95")),
            (Reports{"35=8 150=F 39=1 32=20 151=30 14=50", replaced("30", "50", "95")}));
  EXPECT_EQ(d.fix(replace("80", "96")), Reports{replaced("30", "50", "96")});
  EXPECT_EQ(d.open(), 30);
}

TEST(VenueFixReplace, AnIcebergIsReplacedByItsWholeSizeToo)
{
  Desk d;
  d.restFilled(30, false, 10);
  EXPECT_EQ(d.fix(replace("80")), Reports{replaced("50", "30")});
  EXPECT_EQ(d.open(), 50);
  EXPECT_EQ(d.engine.book().find(ORDER)->leaves, qty(10));
  EXPECT_EQ(d.fix(replace("30")), Reports{canceled("50", "30")});
}

// ---- the limits a replace is held to --------------------------------------

TEST(VenueFixReplace, TheLargestOrderIsAboutWhatStaysOpenAndTheSmallestAboutTheWhole)
{
  SymbolConfig c = cfg();
  c.maxOrderQty = qty(100);
  c.minQty = qty(20);
  c.lotSize = qty(1);
  Desk d{c};
  // 12 filled of 100: the taker first takes the 20 offered a tick lower.
  d.restFilled(0);
  d.send(limit(50, Side::SELL, 99, 20, OTHER));
  d.take(32);
  ASSERT_EQ(d.open(), 88);

  EXPECT_EQ(d.fix(replace("113")), Reports{refused("OrderTooLarge")});
  EXPECT_EQ(d.fix(replace("80.5")), Reports{refused("LotSizeViolation")});
  EXPECT_EQ(d.fix(replace("19")), Reports{refused("InvalidQuantity")});
  EXPECT_EQ(d.open(), 88);
  EXPECT_EQ(d.fix(replace("112")), Reports{replaced("100", "12")});
  EXPECT_EQ(d.fix(replace("20")), Reports{replaced("8", "12")});
}

// ---- with a fill waiting for the last look --------------------------------

// Nobody has decided about the held part, be it 20 or all that was open: it is
// not filled.
TEST(VenueFixReplace, AFillThatIsOnlyHeldDoesNotCountAsFilled)
{
  for (const double held : {20.0, 70.0})
  {
    Desk d;
    d.restFilled(30, true);
    d.take(held);
    ASSERT_EQ(d.engine.openHolds(), 1u);
    ASSERT_EQ(d.open(), 70 - held);

    EXPECT_EQ(d.fix(replace("80", "101")).back(), replaced("50", "30", "101"));
    EXPECT_EQ(d.engine.openHolds(), 0u);
    EXPECT_EQ(d.open(), 50);
  }
}

TEST(VenueFixReplace, OrderQtyAtTheFilledEndsAnOrderWithAnOpenHoldAndTheHeldPartWithIt)
{
  Desk d;
  d.restFilled(30, true);
  d.take(20);
  EXPECT_EQ(d.fix(replace("30")).back(), canceled("70", "30"));
  EXPECT_EQ(d.engine.openHolds(), 0u);
  EXPECT_EQ(d.open(), 0);
  EXPECT_EQ(d.reservedBase(), 0);
}

TEST(VenueFixReplace, ARefusedReplaceLeavesTheHoldAndItCanStillBeAccepted)
{
  Desk d;
  d.restFilled(30, true);
  d.take(20);
  const uint64_t before = d.engine.stateHash();
  EXPECT_EQ(d.fix(replace("80", "99.995")), Reports{refused("TickSizeViolation")});
  EXPECT_EQ(d.engine.stateHash(), before);

  d.decide(true);
  EXPECT_EQ(d.reports(), Reports{"35=8 150=F 39=1 32=20 151=50 14=50"});
  EXPECT_EQ(d.fix(replace("80")), Reports{replaced("30", "50")});
}

TEST(VenueFixReplace, TwoHoldsNobodyHasAnsweredAreNotFilled)
{
  Desk d;
  d.restFilled(30, true);
  d.take(40);
  d.take(30);
  ASSERT_EQ(d.engine.openHolds(), 2u);
  ASSERT_EQ(d.open(), 0);

  d.fix(replace("80", "101"));
  EXPECT_EQ(d.engine.openHolds(), 0u);
  EXPECT_EQ(d.open(), 50);
  EXPECT_EQ(d.reservedBase(), 50);
}

// ---- SBE and JSON ---------------------------------------------------------

InboundCommand throughSbe(double price, double quantity)
{
  ModifyOrder m;
  m.id = ORDER;
  m.symbol = SYM;
  m.newPrice = px(price);
  m.newQty = qty(quantity);
  m.accountId = OWNER;
  std::vector<uint8_t> wire;
  SbeOrderEntryCodec::encode(InboundCommand{m}, wire);
  return *SbeOrderEntryCodec::decode(wire.data(), wire.size());
}

InboundCommand throughJson(double price, double quantity)
{
  std::string body = R"({"action":"modify","id":1,"symbol":1,"account":7,"qty":)" + std::to_string(quantity);
  if (price != 0)
  {
    body += R"(,"price":)" + std::to_string(price);
  }
  return *RestJson::decode(SymbolScales{}, body + "}");
}

TEST(VenueFixReplace, TheSameNumberInAnSbeOrAJsonAmendIsWhatStaysOpen)
{
  for (const auto through : {&throughSbe, &throughJson})
  {
    for (const double price : {0.0, 100.0, 101.0})
    {
      // 30 and 20 are not above the filled 30, and leave the order working.
      for (const double quantity : {80.0, 60.0, 30.0, 20.0})
      {
        Desk d;
        d.restFilled(30);
        d.send(through(price, quantity));
        ASSERT_EQ(d.events.size(), 1u);
        const auto* m = std::get_if<OrderModified>(&d.events[0]);
        ASSERT_NE(m, nullptr);
        EXPECT_EQ(m->leavesQty, qty(quantity));
        EXPECT_EQ(m->cumQty, qty(30));
        EXPECT_EQ(m->price, px(price == 0 ? 100 : price));
        EXPECT_EQ(d.open(), quantity);
      }
    }
  }
}

// A journal written before the field existed has 0 in its place.
TEST(VenueFixReplace, OnlyTheFixCodecMarksAnAmendAsTheWholeOrder)
{
  EXPECT_EQ(static_cast<int>(AmendQty::Remaining), 0);
  EXPECT_EQ(ModifyOrder{}.qtyMeans, AmendQty::Remaining);
  EXPECT_EQ(std::get<ModifyOrder>(throughSbe(0, 80)).qtyMeans, AmendQty::Remaining);
  EXPECT_EQ(std::get<ModifyOrder>(throughJson(0, 80)).qtyMeans, AmendQty::Remaining);
  for (const char* price : {"", "101"})
  {
    const auto m = std::get<ModifyOrder>(*FixCodec::decode(SymbolScales{}, replace("80", price)));
    EXPECT_EQ(m.qtyMeans, AmendQty::WholeOrder);
    EXPECT_EQ(m.newQty, qty(80));
  }
}

// Two takers hold the whole order out of the book and get nothing. The order
// has filled nothing, whether its owner refuses them or replaces it meanwhile.
TEST(VenueFixReplace, TwoHoldsThatWereRefusedAreNotFilled)
{
  for (const bool refusedFirst : {true, false})
  {
    SCOPED_TRACE(refusedFirst ? "the holds are refused first" : "the replace refuses the holds");
    Desk d;
    d.restFilled(0, true);
    d.take(60);
    d.take(40);
    ASSERT_EQ(d.engine.openHolds(), 2u);
    while (refusedFirst && d.engine.openHolds() > 0)
    {
      d.decide(false);
    }

    EXPECT_EQ(d.fix(replace("80", "101")).back(), replaced("80", "0", "101"));
    EXPECT_EQ(d.engine.openHolds(), 0u);
    EXPECT_EQ(d.open(), 80);
    EXPECT_EQ(d.reservedBase(), 80);
  }
}

// The order itself took 30 that the other side was still looking at, and the
// other 70 rest. Once the hold is accepted the 30 are filled like any other.
TEST(VenueFixReplace, AFillAcceptedAfterTheRestOfTheTakerRestedCountsAsFilled)
{
  Desk d;
  NewOrder maker = limit(50, Side::BUY, 100, 30, OTHER);
  maker.lastLook = true;
  d.send(maker);
  d.send(limit(ORDER, Side::SELL, 100, 100, OWNER));
  ASSERT_EQ(d.open(), 70);
  d.decide(true, 0, OTHER);
  ASSERT_EQ(d.reports(), Reports{"35=8 150=F 39=1 32=30 151=70 14=30"});

  EXPECT_EQ(d.fix(replace("80")), Reports{replaced("50", "30")});
  EXPECT_EQ(d.open(), 50);
}

// Two takers hold the whole order out of the book, and the later of the two is
// accepted first: 40 are filled, 60 are still held.
TEST(VenueFixReplace, AHoldAcceptedOutOfTurnCountsAsFilled)
{
  Desk d;
  d.restFilled(0, true);
  d.take(60);
  d.take(40);
  ASSERT_EQ(d.engine.openHolds(), 2u);
  std::vector<uint64_t> held;
  d.engine.forEachHold(
      [&](const auto& h)
      {
        if (h.qty == qty(40))
        {
          held.push_back(h.id);
        }
      });
  ASSERT_EQ(held.size(), 1u);
  d.decide(true, held[0]);
  ASSERT_TRUE(d.ledger.total(OWNER, BASE) == amountOf(qty(960)));

  d.fix(replace("80", "101"));
  EXPECT_EQ(d.open(), 40);
  EXPECT_EQ(d.reservedBase(), 40);
}

}  // namespace
