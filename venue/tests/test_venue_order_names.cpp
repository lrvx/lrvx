/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * What an order is called after a FIX replace. The replace names the order in
 * OrigClOrdID (41) and brings a name of its own in ClOrdID (11); once it is
 * accepted every report carries the new name and the next request names the
 * order by it. OrderID (37), which is the ClOrdID the order was entered under,
 * never changes and goes on naming the order as well.
 *
 * The requests are the bytes a client sends, taken through FixCodec::decode,
 * and the answers are the bytes it gets back, one line each.
 */
#include "lrvx-venue/fix_codec.h"
#include "lrvx-venue/journal.h"
#include "lrvx-venue/ledger.h"
#include "lrvx-venue/matching_book.h"
#include "lrvx-venue/matching_engine.h"
#include "lrvx-venue/rest_json.h"
#include "lrvx-venue/sbe_order_entry_codec.h"
#include "lrvx/book/ladder_book.h"
#include "support/tmp_path.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;

namespace
{

constexpr SymbolId SYM = 1;
constexpr AssetId BASE = 0;
constexpr AssetId QUOTE = 1;

constexpr uint64_t OWNER = 7;
constexpr uint64_t OTHER = 8;
constexpr uint64_t TAKER = 9;
constexpr uint64_t VENUE_ACCT = 999;

// The names one order goes by, in turn. The first is its venue id.
constexpr uint64_t A = 1;
constexpr uint64_t B = 1001;
constexpr uint64_t C = 1002;
constexpr uint64_t D = 1003;

constexpr uint64_t NO_NAME = 0;
// What every cancel of a desk calls itself, which names no order.
constexpr uint64_t REQUEST = 900000;
constexpr double SAME_PRICE = 0;

Price px(double v) { return Price::fromDouble(v); }
Quantity qty(double v) { return Quantity::fromDouble(v); }

SymbolConfig cfg()
{
  SymbolConfig c;
  c.id = SYM;
  c.baseAsset = BASE;
  c.quoteAsset = QUOTE;
  c.tickSize = px(0.01);
  c.minPrice = px(60);
  c.maxPrice = px(140);
  c.lastLookWindowNs = DurationNs{1'000'000'000'000};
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

// The same order named as the FIX gateway names one.
NewOrder named(NewOrder o)
{
  o.clientOrderId = o.id;
  return o;
}

NewOrder lastLook(OrderId id, Side s, double p, double q, uint64_t acct)
{
  NewOrder o = named(limit(id, s, p, q, acct));
  o.lastLook = true;
  return o;
}

NewOrder stopMarket(OrderId id, Side s, double trigger, double q,
                    uint64_t acct)
{
  NewOrder o = limit(id, s, 0, q, acct);
  o.type = OrderType::STOP_MARKET;
  o.triggerPrice = px(trigger);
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

std::string num(double v)
{
  std::ostringstream s;
  s << v;
  return s.str();
}

// OrderCancelReplaceRequest. No name leaves tag 11 out, no price tag 44.
std::string replaceRequest(uint64_t orig, const std::string& name, double price,
                           double whole, uint64_t account)
{
  Fields f{{35, "G"}, {41, std::to_string(orig)}, {55, "1"}, {1, std::to_string(account)}, {54, "2"}, {40, "2"}, {38, num(whole)}};
  if (!name.empty())
  {
    f.emplace_back(11, name);
  }
  if (price != SAME_PRICE)
  {
    f.emplace_back(44, num(price));
  }
  return message(f);
}

// Who a report is for and which order it is about: 1, 37 and 11.
struct Order
{
  OrderId id{};
  uint64_t name{};
  uint64_t account{OWNER};
};

using Reports = std::vector<std::string>;

std::string report(const char* what, const Order& o, uint64_t orig,
                   const Fields& rest)
{
  std::string s = std::string(what) + " to " + std::to_string(o.account) +
                  ": 37=" + std::to_string(o.id);
  if (o.name != NO_NAME)
  {
    s += " 11=" + std::to_string(o.name);
  }
  if (orig != NO_NAME)
  {
    s += " 41=" + std::to_string(orig);
  }
  for (const auto& [tag, value] : rest)
  {
    s += " " + std::to_string(tag) + "=" + value;
  }
  return s;
}

std::string accepted(const Order& o, double leaves, double price,
                     double cum = 0)
{
  return report("accepted", o, NO_NAME,
                {{151, num(leaves)}, {14, num(cum)}, {44, num(price)}});
}
std::string traded(const Order& o, double last, double leaves, double cum)
{
  return report("traded", o, NO_NAME,
                {{32, num(last)}, {151, num(leaves)}, {14, num(cum)}});
}
std::string canceled(const Order& o, double leaves, double cum,
                     CancelReason why = CancelReason::UserRequested)
{
  return report(toString(why), o, NO_NAME,
                {{151, num(leaves)}, {14, num(cum)}});
}
// The cancel its owner asked for: 11 names the request and 41 the order.
std::string canceledAs(uint64_t request, const Order& o, double leaves,
                       double cum)
{
  return report(toString(CancelReason::UserRequested),
                {o.id, request, o.account}, o.name,
                {{151, num(leaves)}, {14, num(cum)}});
}
std::string rejected(const Order& o, RejectReason why, double cum = 0)
{
  return report("rejected", o, NO_NAME,
                {{151, "0"}, {14, num(cum)}, {58, toString(why)}});
}
std::string replaced(const Order& o, uint64_t orig, double leaves, double price,
                     double cum = 0)
{
  return report("replaced", o, orig,
                {{151, num(leaves)}, {14, num(cum)}, {44, num(price)}});
}
// The two reports of a hold go to the taker and name its order.
std::string held(const Order& o, double quantity, double cum = 0)
{
  return report("held", o, NO_NAME, {{32, num(quantity)}, {14, num(cum)}});
}
std::string unheld(const Order& o, double quantity, double cum = 0)
{
  return report("unheld", o, NO_NAME, {{32, num(quantity)}, {14, num(cum)}});
}
std::string noReplace(const Order& o, uint64_t orig, RejectReason why)
{
  return report("no replace", o, orig, {{58, toString(why)}});
}
std::string noCancel(const Order& o, uint64_t orig, RejectReason why)
{
  return report("no cancel", o, orig, {{58, toString(why)}});
}

// The FIX message an event makes, as one of the lines above. Empty for an event
// that makes none.
std::string line(const OutboundEvent& e)
{
  const std::string msg = FixCodec::encode(SymbolScales{}, e);
  if (msg.empty())
  {
    return {};
  }
  const auto tags = parse(msg);
  std::string what = "35=" + tags.at(35);
  if (tags.at(35) == "9")
  {
    what = tags.at(434) == "2" ? "no replace" : "no cancel";
  }
  else if (tags.at(35) == "8")
  {
    static const std::map<std::string, std::string> kinds{
        {"0", "accepted"}, {"F", "traded"}, {"8", "rejected"}, {"5", "replaced"}, {"U", "held"}, {"H", "unheld"}};
    const auto* c = std::get_if<OrderCanceled>(&e);
    what = c != nullptr ? toString(c->reason) : kinds.at(tags.at(150));
  }
  const uint64_t account = std::visit(
      [](const auto& x) -> uint64_t
      {
        if constexpr (requires { x.account; })
        {
          return x.account;
        }
        else if constexpr (requires { x.takerAccount; })
        {
          return x.takerAccount;
        }
        else
        {
          return 0;
        }
      },
      e);
  std::string s = what + " to " + std::to_string(account) + ":";
  for (const int tag : {37, 11, 41})
  {
    if (const auto it = tags.find(tag); it != tags.end())
    {
      s += " " + std::to_string(tag) + "=" + it->second;
    }
  }
  for (const int tag : {32, 151, 14, 44})
  {
    if (const auto it = tags.find(tag); it != tags.end())
    {
      s += " " + std::to_string(tag) + "=" + num(std::stod(it->second));
    }
  }
  if (what == "rejected" || tags.at(35) == "9")
  {
    s += " 58=" + tags.at(58);
  }
  return s;
}

template <class Book>
Book makeBook(int32_t maxOrders)
{
  if constexpr (std::is_same_v<Book, LadderBook>)
  {
    // 50.00 to 149.99.
    return LadderBook(LadderBook::Config{.basePriceRaw = px(50).raw(),
                                         .tickRaw = px(0.01).raw(),
                                         .numLevels = 10000,
                                         .maxOrders = maxOrders});
  }
  else
  {
    return Book{};
  }
}

template <class Book>
struct Desk
{
  SymbolConfig config;
  int32_t maxOrders;
  Ledger ledger;
  std::vector<OutboundEvent> events;  // of the last command
  MatchingEngine<Book> engine;
  std::vector<std::pair<int64_t, InboundCommand>> sent;
  int64_t now{1};

  // An empty desk is one a restart fills.
  explicit Desk(const SymbolConfig& c = cfg(), bool empty = false,
                int32_t orders = 64)
      : config(c), maxOrders(orders), engine(c, [this](const OutboundEvent& e)
                                             { events.push_back(e); }, makeBook<Book>(orders))
  {
    engine.setLedger(&ledger, VENUE_ACCT);
    if (empty)
    {
      return;
    }
    for (const uint64_t account : {OWNER, OTHER, TAKER})
    {
      send(Deposit{
          account, BASE, {}, static_cast<int64_t>(amountOf(qty(1000))), SYM});
      send(Deposit{account,
                   QUOTE,
                   {},
                   static_cast<int64_t>(amountOf(Volume::fromDouble(100000))),
                   SYM});
    }
  }
  Desk(const Desk&) = delete;

  Reports send(const InboundCommand& c)
  {
    events.clear();
    sent.emplace_back(now, c);
    engine.submit(c, now);
    return reports();
  }
  Reports admin(AdminAction a) { return send(AdminCmd{SYM, a, {}}); }

  // Time passes and nothing is sent.
  Reports wait(int64_t ns)
  {
    events.clear();
    now += ns;
    engine.tick(now);
    return reports();
  }

  Reports reports() const
  {
    Reports out;
    for (const auto& e : events)
    {
      if (std::string s = line(e); !s.empty())
      {
        out.push_back(std::move(s));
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
      return {"not decoded: " + reason};
    }
    return send(*c);
  }
  Reports enter(uint64_t name, Side side, double price, double quantity,
                uint64_t account = OWNER, const Fields& more = {})
  {
    Fields f{{35, "D"},
             {11, std::to_string(name)},
             {55, "1"},
             {1, std::to_string(account)},
             {54, side == Side::BUY ? "1" : "2"},
             {40, "2"},
             {38, num(quantity)},
             {44, num(price)}};
    f.insert(f.end(), more.begin(), more.end());
    return fix(message(f));
  }
  Reports replace(uint64_t orig, uint64_t name, double price, double whole,
                  uint64_t account = OWNER)
  {
    return fix(replaceRequest(orig, name == NO_NAME ? "" : std::to_string(name),
                              price, whole, account));
  }
  Reports cancel(uint64_t orig, uint64_t account = OWNER)
  {
    return fix(message({{35, "F"},
                        {11, std::to_string(REQUEST)},
                        {41, std::to_string(orig)},
                        {55, "1"},
                        {1, std::to_string(account)},
                        {54, "2"}}));
  }

  // The maker's answer to the oldest hold.
  Reports decide(bool accept)
  {
    LastLookDecision d;
    d.heldId = UINT64_MAX;
    engine.forEachHold([&](const auto& h)
                       {
      if (h.id < d.heldId) {
        d.heldId = h.id;
        d.accountId = h.makerAccount;
      } });
    d.symbol = SYM;
    d.accept = accept;
    return send(d);
  }

  std::vector<OrderId> queue() const
  {
    std::vector<OrderId> ids;
    engine.book().forEachOrder(
        [&](const RestingOrder& o)
        { ids.push_back(o.id); });
    return ids;
  }
  double open(OrderId id = A) const
  {
    const RestingOrder* o = engine.book().find(id);
    return o == nullptr ? 0 : (o->leaves + o->hidden).toDouble();
  }
  size_t holds() const
  {
    size_t n = 0;
    engine.forEachHold([&](const auto&)
                       { ++n; });
    return n;
  }

  // The records a checkpoint of this desk is made of, written by the clone as
  // it is in production.
  std::vector<std::pair<int64_t, InboundCommand>> snapshot()
  {
    const std::string path =
        lrvx::venue::test::tmpPath("venue_order_names", ".snap");
    const auto clone = engine.cloneForSnapshot(makeBook<Book>(maxOrders));
    EXPECT_EQ(clone.engine->stateHash(), engine.stateHash());
    {
      Journal out(path, Journal::Sync::Off, Journal::OpenMode::Truncate);
      clone.engine->writeSnapshot(out);
      out.flush();
    }
    auto records = Journal::loadTimed(path);
    std::remove(path.c_str());
    return records;
  }
  std::vector<std::pair<int64_t, InboundCommand>> journal() const
  {
    const std::string path =
        lrvx::venue::test::tmpPath("venue_order_names", ".journal");
    {
      Journal out(path, Journal::Sync::Off, Journal::OpenMode::Truncate);
      for (const auto& [ts, c] : sent)
      {
        out.append(c, ts);
      }
      out.flush();
    }
    auto records = Journal::loadTimed(path);
    std::remove(path.c_str());
    EXPECT_EQ(records.size(), sent.size());
    return records;
  }
  // Whether every record was taken. The last one checks the state hash.
  bool restore(const std::vector<std::pair<int64_t, InboundCommand>>& records)
  {
    bool all = !records.empty();
    for (const auto& [ts, c] : records)
    {
      all = all && engine.applySnapshotRecord(c, ts);
    }
    return all;
  }
};

// Runs `after` on the desk that went through `before`, on one restored from its
// snapshot and on one that replayed its journal: a restart in between may not
// be seen in anything.
template <class Book>
void withARestartBetween(const SymbolConfig& c,
                         const std::function<void(Desk<Book>&)>& before,
                         const std::function<void(Desk<Book>&)>& after)
{
  Desk<Book> live(c);
  before(live);

  Desk<Book> restored(c, true);
  EXPECT_TRUE(restored.restore(live.snapshot()));
  restored.now = live.now;
  EXPECT_EQ(restored.engine.stateHash(), live.engine.stateHash());

  Desk<Book> replayed(c, true);
  for (const auto& [ts, command] : live.journal())
  {
    replayed.engine.submit(command, ts);
  }
  replayed.now = live.now;
  EXPECT_EQ(replayed.engine.stateHash(), live.engine.stateHash());

  {
    SCOPED_TRACE("no restart");
    after(live);
  }
  {
    SCOPED_TRACE("restored from a snapshot");
    after(restored);
    EXPECT_EQ(restored.engine.stateHash(), live.engine.stateHash());
  }
  {
    SCOPED_TRACE("replayed from the journal");
    after(replayed);
    EXPECT_EQ(replayed.engine.stateHash(), live.engine.stateHash());
  }
}

template <class Book>
class VenueOrderNames : public ::testing::Test
{
};
using Books = ::testing::Types<MatchingBook, LadderBook>;
TYPED_TEST_SUITE(VenueOrderNames, Books);

// ---- the new name -----------------------------------------------------------

TYPED_TEST(VenueOrderNames, ACutInPlaceGivesTheOrderItsNewName)
{
  Desk<TypeParam> d;
  d.enter(A, Side::SELL, 100, 10);
  d.enter(2, Side::SELL, 100, 10, OTHER);
  EXPECT_EQ(d.replace(A, B, 100, 6), (Reports{replaced({A, B}, A, 6, 100)}));
  EXPECT_EQ(d.queue(), (std::vector<OrderId>{A, 2}));
  EXPECT_EQ(d.enter(3, Side::BUY, 100, 2, TAKER),
            (Reports{traded({A, B}, 2, 4, 2), traded({3, 3, TAKER}, 2, 0, 2)}));
  EXPECT_EQ(d.cancel(B), (Reports{canceledAs(REQUEST, {A, B}, 4, 2)}));
  EXPECT_EQ(d.queue(), (std::vector<OrderId>{2}));
}

TYPED_TEST(VenueOrderNames, AReentryGivesTheOrderItsNewName)
{
  for (const auto& [price, whole] :
       {std::pair{101.0, 10.0}, std::pair{100.0, 15.0}, std::pair{99.0, 6.0}})
  {
    SCOPED_TRACE(num(price) + " x " + num(whole));
    Desk<TypeParam> d;
    d.enter(A, Side::SELL, 100, 10);
    EXPECT_EQ(d.replace(A, B, price, whole),
              (Reports{replaced({A, B}, A, whole, price)}));
    EXPECT_EQ(d.enter(3, Side::BUY, price, 2, TAKER),
              (Reports{traded({A, B}, 2, whole - 2, 2),
                       traded({3, 3, TAKER}, 2, 0, 2)}));
    EXPECT_EQ(d.cancel(B), (Reports{canceledAs(REQUEST, {A, B}, whole - 2, 2)}));
    EXPECT_EQ(d.open(), 0);
  }
}

TYPED_TEST(VenueOrderNames, AReplaceDuringAnAuctionGivesTheOrderItsNewName)
{
  Desk<TypeParam> d;
  d.admin(AdminAction::BeginPreOpen);
  d.enter(A, Side::SELL, 100, 10);
  EXPECT_EQ(d.replace(A, B, 99, 10), (Reports{replaced({A, B}, A, 10, 99)}));
  EXPECT_EQ(d.replace(B, C, 99, 9), (Reports{replaced({A, C}, B, 9, 99)}));
  d.enter(2, Side::BUY, 99, 4, OTHER);
  EXPECT_EQ(d.admin(AdminAction::OpenContinuous),
            (Reports{traded({2, 2, OTHER}, 4, 0, 4), traded({A, C}, 4, 5, 4)}));
  EXPECT_EQ(d.cancel(C), (Reports{canceledAs(REQUEST, {A, C}, 5, 4)}));
}

TYPED_TEST(VenueOrderNames, TheTradesOfAReplaceAreReportedUnderTheNewName)
{
  Desk<TypeParam> d;
  d.enter(2, Side::BUY, 99, 4, OTHER);
  d.enter(A, Side::SELL, 100, 10);
  EXPECT_EQ(d.replace(A, B, 99, 10),
            (Reports{traded({2, 2, OTHER}, 4, 0, 4), traded({A, B}, 4, 6, 4),
                     replaced({A, B}, A, 6, 99, 4)}));
  // The order has executed 4 of 10 and is asked to be 8 in all.
  EXPECT_EQ(d.replace(B, C, 99, 8), (Reports{replaced({A, C}, B, 4, 99, 4)}));
  EXPECT_EQ(d.cancel(C), (Reports{canceledAs(REQUEST, {A, C}, 4, 4)}));
}

// The hold is answered before the replace is accepted, so what is said about it
// still goes to the name the hold was reported under.
TYPED_TEST(VenueOrderNames,
           TheHoldsAReplaceCallsOffAreReportedUnderTheOldName)
{
  for (const double price : {100.0, 98.0})
  {
    SCOPED_TRACE(price);
    Desk<TypeParam> d;
    d.send(lastLook(2, Side::SELL, 100, 4, OTHER));
    EXPECT_EQ(d.enter(A, Side::BUY, 100, 10),
              (Reports{held({A, A}, 4), accepted({A, A}, 10, 100)}));
    EXPECT_EQ(d.replace(A, B, price, 9),
              (Reports{replaced({2, 2, OTHER}, NO_NAME, 4, 100),
                       replaced({A, A}, NO_NAME, 10, 100), unheld({A, A}, 4),
                       replaced({A, B}, A, 9, price)}));
    EXPECT_EQ(d.holds(), 0u);
    EXPECT_EQ(d.cancel(B), (Reports{canceledAs(REQUEST, {A, B}, 9, 0)}));
  }
}

TYPED_TEST(VenueOrderNames, TheHoldsOfAReplaceAreReportedUnderTheNewName)
{
  for (const bool whole : {false, true})
  {
    for (const bool accept : {false, true})
    {
      SCOPED_TRACE(std::string(whole ? "whole" : "partly") +
                   (accept ? ", taken" : ", refused"));
      const double leaves = whole ? 0 : 6;
      const double size = whole ? 4 : 10;
      Desk<TypeParam> d;
      d.send(lastLook(2, Side::BUY, 99, 4, OTHER));
      d.enter(A, Side::SELL, 100, size);
      EXPECT_EQ(d.replace(A, B, 99, size),
                (Reports{held({A, B}, 4), replaced({A, B}, A, size, 99)}));
      const std::string back =
          whole ? accepted({A, B}, 4, 99) : replaced({A, B}, NO_NAME, 10, 99);
      EXPECT_EQ(d.decide(accept),
                accept ? (Reports{traded({2, 2, OTHER}, 4, 0, 4),
                                  traded({A, B}, 4, leaves, 4)})
                       : (Reports{replaced({2, 2, OTHER}, NO_NAME, 4, 99), back,
                                  unheld({A, B}, 4)}));
      EXPECT_EQ(d.open(), accept ? leaves : size);
    }
  }
}

// ---- how the next request names the order -----------------------------------

TYPED_TEST(VenueOrderNames,
           TheNextRequestNamesTheOrderByItsLatestNameOrTheFirst)
{
  for (const double price : {100.0, 101.0})  // in place, moved
  {
    SCOPED_TRACE(price);
    Desk<TypeParam> d;
    d.enter(A, Side::SELL, 100, 10);
    EXPECT_EQ(d.replace(A, B, price, 9),
              (Reports{replaced({A, B}, A, 9, price)}));
    EXPECT_EQ(d.replace(B, C, price, 8),
              (Reports{replaced({A, C}, B, 8, price)}));

    const uint64_t state = d.engine.stateHash();
    EXPECT_EQ(d.replace(B, D, price, 7),
              (Reports{noReplace({B, D}, B, RejectReason::UnknownOrder)}));
    EXPECT_EQ(d.cancel(B),
              (Reports{noCancel({B, REQUEST}, B, RejectReason::UnknownOrder)}));
    EXPECT_EQ(d.engine.stateHash(), state);

    // The previous name is the one the order had, not the one it was asked by.
    EXPECT_EQ(d.replace(A, D, price, 7),
              (Reports{replaced({A, D}, C, 7, price)}));
    EXPECT_EQ(d.cancel(C),
              (Reports{noCancel({C, REQUEST}, C, RejectReason::UnknownOrder)}));
    EXPECT_EQ(d.cancel(A), (Reports{canceledAs(REQUEST, {A, D}, 7, 0)}));
    EXPECT_EQ(d.open(), 0);
  }
}

// An order last look has taken off the book whole is still the account's open
// order, and a replace of it calls the hold off.
TYPED_TEST(VenueOrderNames, AnOrderThatIsHeldWholeAnswersToItsNames)
{
  for (const bool maker : {true, false})
  {
    for (const uint64_t orig : {B, A})
    {
      SCOPED_TRACE(std::string(maker ? "maker" : "taker") +
                   ", 41=" + std::to_string(orig));
      const auto holdWhole = [&](Desk<TypeParam>& d)
      {
        if (maker)
        {
          d.send(lastLook(A, Side::SELL, 100, 10, OWNER));
          d.replace(A, B, 99, 10);
          d.enter(2, Side::BUY, 99, 10, OTHER);
        }
        else
        {
          d.send(lastLook(2, Side::BUY, 99, 10, OTHER));
          d.enter(A, Side::SELL, 100, 10);
          d.replace(A, B, 99, 10);
        }
        ASSERT_EQ(d.holds(), 1u);
        ASSERT_EQ(d.open(), 0);
      };
      const Reports back =
          maker ? Reports{replaced({A, B}, NO_NAME, 10, 99),
                          accepted({2, 2, OTHER}, 10, 99),
                          unheld({2, 2, OTHER}, 10)}
                : Reports{replaced({2, 2, OTHER}, NO_NAME, 10, 99),
                          accepted({A, B}, 10, 99), unheld({A, B}, 10)};
      {
        Desk<TypeParam> d;
        ASSERT_NO_FATAL_FAILURE(holdWhole(d));
        Reports all = back;
        all.push_back(replaced({A, C}, B, 7, 99));
        EXPECT_EQ(d.replace(orig, C, 99, 7), all);
        EXPECT_EQ(d.cancel(B),
                  (Reports{noCancel({B, REQUEST}, B, RejectReason::UnknownOrder)}));
        EXPECT_EQ(d.cancel(C), (Reports{canceledAs(REQUEST, {A, C}, 7, 0)}));
      }
      {
        Desk<TypeParam> d;
        ASSERT_NO_FATAL_FAILURE(holdWhole(d));
        Reports all = back;
        all.push_back(canceledAs(REQUEST, {A, B}, 10, 0));
        EXPECT_EQ(d.cancel(orig), all);
        EXPECT_EQ(d.open(), 0);
      }
    }
  }
}

// A re-entry can end the order while a maker still decides on a slice of it. If
// the maker refuses, the slice is cancelled under the name the replace gave.
TYPED_TEST(VenueOrderNames,
           ASliceRefusedAfterTheReplaceEndedTheOrderIsCancelledUnderItsName)
{
  Desk<TypeParam> d;
  d.send(lastLook(2, Side::BUY, 99, 4, OTHER));
  d.enter(3, Side::BUY, 99, 5);
  NewOrder o = named(limit(A, Side::SELL, 100, 10, OWNER));
  o.stp = STPMode::CancelNewest;
  d.send(o);
  EXPECT_EQ(
      d.replace(A, B, 99, 10),
      (Reports{held({A, B}, 4),
               canceled({A, B}, 6, 0, CancelReason::SelfTradePrevention)}));
  EXPECT_EQ(d.decide(false),
            (Reports{replaced({2, 2, OTHER}, NO_NAME, 4, 99),
                     canceled({A, B}, 4, 0, CancelReason::ImmediateOrCancelResidual),
                     unheld({A, B}, 4)}));
  EXPECT_EQ(d.open(), 0);
}

// What the maker still decides on may have to be paid for, and nothing else of
// the order may.
TYPED_TEST(VenueOrderNames,
           OnlyTheHeldSliceOfAnOrderTheReplaceEndedStaysFunded)
{
  for (const bool accept : {true, false})
  {
    SCOPED_TRACE(accept ? "taken" : "refused");
    Desk<TypeParam> d;
    d.send(lastLook(2, Side::BUY, 99, 4, OTHER));
    d.enter(3, Side::BUY, 99, 5);
    NewOrder o = named(limit(A, Side::SELL, 100, 10, OWNER));
    o.stp = STPMode::CancelNewest;
    d.send(o);
    EXPECT_EQ(
        d.replace(A, B, 99, 10).back(),
        canceled({A, B}, 6, 0, CancelReason::SelfTradePrevention));
    ASSERT_EQ(d.holds(), 1u);
    EXPECT_TRUE(d.ledger.reserved(OWNER, BASE) == amountOf(qty(4)));

    d.decide(accept);
    const double sold = accept ? 4 : 0;
    EXPECT_TRUE(d.ledger.reserved(OWNER, BASE) == 0);
    EXPECT_TRUE(d.ledger.total(OWNER, BASE) == amountOf(qty(1000 - sold)));
    EXPECT_TRUE(d.ledger.total(OWNER, QUOTE) ==
                amountOf(Volume::fromDouble(100000 + sold * 99)));
    EXPECT_TRUE(d.ledger.total(OTHER, BASE) == amountOf(qty(1000 + sold)));
  }
}

// The order sold 3 before last look took the other 7, and the maker of the hold
// has sold nothing.
TYPED_TEST(VenueOrderNames, AReplaceOfATakerHeldWholeCountsWhatItFilledBefore)
{
  Desk<TypeParam> d;
  d.enter(2, Side::BUY, 99, 3, OTHER);
  d.send(lastLook(3, Side::BUY, 99, 7, TAKER));
  d.enter(A, Side::SELL, 99, 10);
  ASSERT_EQ(d.holds(), 1u);
  ASSERT_EQ(d.open(), 0);
  EXPECT_EQ(d.replace(A, B, 99, 8).back(), replaced({A, B}, A, 5, 99, 3));
  EXPECT_EQ(d.open(), 5);
}

// The engine itself moves a pegged order, which takes it off the book and puts
// it back.
TYPED_TEST(VenueOrderNames, APeggedOrderKeepsItsNameWhenTheVenueMovesIt)
{
  Desk<TypeParam> d;
  d.enter(2, Side::BUY, 95, 10, OTHER);
  NewOrder o = named(limit(A, Side::BUY, 0, 10, OWNER));
  o.peg = PegRef::Bid;
  EXPECT_EQ(d.send(o), (Reports{accepted({A, A}, 10, 95)}));
  EXPECT_EQ(d.replace(A, B, SAME_PRICE, 8),
            (Reports{replaced({A, B}, A, 8, 95)}));
  EXPECT_EQ(d.enter(3, Side::BUY, 96, 10, OTHER),
            (Reports{accepted({3, 3, OTHER}, 10, 96),
                     replaced({A, B}, NO_NAME, 8, 96)}));
  EXPECT_EQ(d.cancel(B), (Reports{canceledAs(REQUEST, {A, B}, 8, 0)}));
}

// ---- a name is used once ----------------------------------------------------

template <class Book>
struct Used
{
  const char* how;
  std::function<void(Desk<Book>&, uint64_t account)> use;
};

constexpr uint64_t N = 5000;  // the name in question

template <class Book>
std::vector<Used<Book>> usedNames()
{
  using Venue = Desk<Book>;
  return {
      {"a live order's",
       [](Venue& d, uint64_t account)
       {
         d.enter(N, Side::SELL, 120, 1, account);
       }},
      {"an ended order's",
       [](Venue& d, uint64_t account)
       {
         d.enter(N, Side::SELL, 120, 1, account);
         d.cancel(N, account);
       }},
      {"another order's present name",
       [](Venue& d, uint64_t account)
       {
         d.enter(30, Side::SELL, 120, 2, account);
         d.replace(30, N, 120, 1, account);
       }},
      {"another order's past name",
       [](Venue& d, uint64_t account)
       {
         d.enter(30, Side::SELL, 120, 3, account);
         d.replace(30, N, 120, 2, account);
         d.replace(N, 31, 120, 1, account);
       }},
      {"the name of a renamed order that ended",
       [](Venue& d, uint64_t account)
       {
         d.enter(30, Side::SELL, 120, 2, account);
         d.replace(30, N, 120, 1, account);
         d.cancel(N, account);
       }},
      {"the clientOrderId of an order that came over SBE",
       [](Venue& d, uint64_t account)
       {
         NewOrder o = limit(30, Side::SELL, 120, 1, account);
         o.clientOrderId = N;
         d.send(o);
       }},
      {"the id of a live order that has no name",
       [](Venue& d, uint64_t account)
       {
         d.send(limit(N, Side::SELL, 120, 1, account));
       }},
      {"the id of a waiting stop that has no name",
       [](Venue& d, uint64_t account)
       {
         d.send(stopMarket(N, Side::SELL, 70, 1, account));
       }},
      {"the id of a taker without a name that is held whole",
       [](Venue& d, uint64_t account)
       {
         d.send(lastLook(40, Side::SELL, 110, 1, TAKER));
         d.send(limit(N, Side::BUY, 110, 1, account));
       }},
      {"the id of a maker without a name that is held whole",
       [](Venue& d, uint64_t account)
       {
         NewOrder o = limit(N, Side::SELL, 110, 1, account);
         o.lastLook = true;
         d.send(o);
         d.enter(40, Side::BUY, 110, 1, TAKER);
       }},
      {"a quote's",
       [](Venue& d, uint64_t account)
       {
         Quote q;
         q.bidId = 41;
         q.askId = 42;
         q.symbol = SYM;
         q.bidPrice = px(80);
         q.bidQty = qty(1);
         q.askPrice = px(120);
         q.askQty = qty(1);
         q.accountId = account;
         q.clientOrderId = N;
         d.send(q);
       }},
  };
}

TYPED_TEST(VenueOrderNames, AUsedNameIsRefusedAndTheOrderStaysAsItWas)
{
  for (const auto& [how, use] : usedNames<TypeParam>())
  {
    SCOPED_TRACE(how);
    Desk<TypeParam> d;
    use(d, OWNER);
    // 4 of the order's 10 are held.
    d.send(lastLook(A, Side::SELL, 100, 10, OWNER));
    ASSERT_EQ(d.enter(3, Side::BUY, 100, 4, TAKER),
              (Reports{held({3, 3, TAKER}, 4)}));
    const size_t holds = d.holds();
    const uint64_t state = d.engine.stateHash();

    for (const auto& [price, whole] :
         {std::pair{100.0, 6.0}, std::pair{101.0, 10.0},
          std::pair{100.0, 20.0}})
    {
      EXPECT_EQ(d.replace(A, N, price, whole),
                (Reports{noReplace({A, N}, A,
                                   RejectReason::DuplicateClientOrderId)}));
    }
    EXPECT_EQ(d.engine.stateHash(), state);
    EXPECT_EQ(d.holds(), holds);
    EXPECT_EQ(d.open(), 6);
    EXPECT_EQ(d.replace(A, B, 100, 5).back(), replaced({A, B}, A, 5, 100));
  }
}

TYPED_TEST(VenueOrderNames, ANameAnotherAccountUsesIsFree)
{
  for (const auto& [how, use] : usedNames<TypeParam>())
  {
    SCOPED_TRACE(how);
    Desk<TypeParam> d;
    use(d, OTHER);
    d.enter(A, Side::SELL, 100, 10);
    EXPECT_EQ(d.replace(A, N, 100, 9), (Reports{replaced({A, N}, A, 9, 100)}));
    EXPECT_EQ(d.cancel(N), (Reports{canceledAs(REQUEST, {A, N}, 9, 0)}));
  }
}

TYPED_TEST(VenueOrderNames, AnOrderDoesNotTakeAnEarlierNameOfItsOwnAgain)
{
  Desk<TypeParam> d;
  d.enter(A, Side::SELL, 100, 10);
  d.replace(A, B, 100, 9);
  d.replace(B, C, 100, 8);
  const uint64_t state = d.engine.stateHash();
  for (const uint64_t name : {A, B})
  {
    EXPECT_EQ(d.replace(C, name, 100, 7),
              (Reports{noReplace({A, name}, C,
                                 RejectReason::DuplicateClientOrderId)}));
  }
  EXPECT_EQ(d.engine.stateHash(), state);
}

// Tag 11 equal to 41 is how a client without names of its own replaces: it
// brings none, whatever the order goes by.
TYPED_TEST(VenueOrderNames,
           ARequestThatCallsItselfWhatItCallsTheOrderKeepsTheName)
{
  Desk<TypeParam> d;
  d.enter(A, Side::SELL, 100, 10);
  d.replace(A, B, 100, 9);
  EXPECT_EQ(d.replace(A, A, 100, 7), d.replace(B, B, 100, 7));
  ASSERT_NE(d.engine.book().find(A), nullptr);
  EXPECT_EQ(d.engine.book().find(A)->clientOrderId, B);
  EXPECT_EQ(d.engine.book().find(A)->leaves, qty(7));
}

TYPED_TEST(VenueOrderNames, ANewOrderDoesNotTakeANameAReplaceGave)
{
  Desk<TypeParam> d;
  d.enter(A, Side::SELL, 100, 10);
  d.replace(A, B, 100, 9);
  EXPECT_EQ(d.enter(B, Side::SELL, 100, 1),
            (Reports{rejected({B, B}, RejectReason::DuplicateClientOrderId)}));
  d.replace(B, C, 101, 9);
  EXPECT_EQ(d.enter(B, Side::SELL, 100, 1),
            (Reports{rejected({B, B}, RejectReason::DuplicateClientOrderId)}));
  EXPECT_EQ(d.queue(), (std::vector<OrderId>{A}));
}

TYPED_TEST(VenueOrderNames, PastTheWindowANameIsFreeUnlessALiveOrderGoesByIt)
{
  SymbolConfig c = cfg();
  c.clOrdIdWindowNs = 1000;
  Desk<TypeParam> d(c);
  d.enter(A, Side::SELL, 100, 10);
  d.replace(A, B, 100, 9);
  d.send(limit(50, Side::SELL, 120, 1, OWNER));
  d.send(stopMarket(51, Side::SELL, 70, 1, OWNER));
  d.enter(60, Side::SELL, 110, 10);
  EXPECT_EQ(
      d.replace(60, B, 110, 9),
      (Reports{noReplace({60, B}, 60, RejectReason::DuplicateClientOrderId)}));

  // The dedup keeps two windows of names and turns them over when one is used.
  for (const uint64_t name : {901, 902})
  {
    d.now += 2000;
    d.enter(name, Side::SELL, 130, 1);
  }
  for (const uint64_t live : {A, B, uint64_t{50}, uint64_t{51}})
  {
    EXPECT_EQ(d.replace(60, live, 110, 9),
              (Reports{noReplace({60, live}, 60,
                                 RejectReason::DuplicateClientOrderId)}));
  }
  EXPECT_EQ(d.enter(B, Side::SELL, 120, 1),
            (Reports{rejected({B, B}, RejectReason::DuplicateClientOrderId)}));

  // B is given up here, and its time ran out long ago.
  EXPECT_EQ(d.replace(B, C, 100, 8), (Reports{replaced({A, C}, B, 8, 100)}));
  EXPECT_EQ(d.replace(60, B, 110, 9), (Reports{replaced({60, B}, 60, 9, 110)}));
  EXPECT_EQ(d.cancel(B), (Reports{canceledAs(REQUEST, {60, B}, 9, 0)}));
  EXPECT_EQ(d.cancel(C), (Reports{canceledAs(REQUEST, {A, C}, 8, 0)}));
  // Both were used within the window.
  for (const uint64_t name : {B, C})
  {
    EXPECT_EQ(d.enter(name, Side::SELL, 120, 1),
              (Reports{rejected({name, name},
                                RejectReason::DuplicateClientOrderId)}));
  }
}

// Names are kept for the window they were used in and for the next one.
TYPED_TEST(VenueOrderNames, AReplaceTakesANameWhoseTimeHasRunOut)
{
  SymbolConfig c = cfg();
  c.clOrdIdWindowNs = 1000;
  Desk<TypeParam> d(c);
  d.enter(A, Side::SELL, 100, 10);
  d.enter(N, Side::SELL, 120, 1);
  d.cancel(N);
  d.now += 1000;
  EXPECT_EQ(
      d.replace(A, N, 100, 9),
      (Reports{noReplace({A, N}, A, RejectReason::DuplicateClientOrderId)}));
  d.now += 1000;
  EXPECT_EQ(d.replace(A, N, 100, 9), (Reports{replaced({A, N}, A, 9, 100)}));
  EXPECT_EQ(d.enter(N, Side::SELL, 120, 1),
            (Reports{rejected({N, N}, RejectReason::DuplicateClientOrderId)}));
}

template <class Book>
struct Refusal
{
  RejectReason why;
  SymbolConfig config;
  std::function<void(Desk<Book>&)> before;
  double price;
  double whole;
  uint64_t orig{A};
};

template <class Book>
std::vector<Refusal<Book>> refusals()
{
  using Venue = Desk<Book>;
  const auto nothing = [](Venue&) {};
  const auto with = [](auto set)
  {
    SymbolConfig c = cfg();
    set(c);
    return c;
  };
  const auto minimum = with([](SymbolConfig& c)
                            { c.minQty = qty(5); });
  const auto lots = with([](SymbolConfig& c)
                         { c.lotSize = qty(1); });
  const auto small = with([](SymbolConfig& c)
                          { c.maxOrderQty = qty(20); });
  const auto luld = with([](SymbolConfig& c)
                         {
    c.luldBps = 1000;
    c.luldHaltNs = DurationNs{1000}; });
  return {
      {RejectReason::UnknownOrder, cfg(), nothing, 100, 6, 77},
      {RejectReason::NotOrderOwner, cfg(),
       [](Venue& d)
       { d.enter(78, Side::SELL, 120, 9, OTHER); }, 120, 6, 78},
      {RejectReason::InvalidQuantity, cfg(), nothing, 100, 0},
      {RejectReason::InvalidQuantity, minimum, nothing, 100, 4},
      {RejectReason::LotSizeViolation, lots, nothing, 100, 6.5},
      {RejectReason::TickSizeViolation, cfg(), nothing, 100.005, 10},
      {RejectReason::InvalidPrice, cfg(), nothing, 141, 10},
      {RejectReason::OrderTooLarge, small, nothing, 100, 21},
      {RejectReason::Halted, cfg(),
       [](Venue& d)
       { d.admin(AdminAction::Halt); }, 101, 10},
      {RejectReason::AmendNotPermitted, cfg(),
       [](Venue& d)
       {
         SetAdmissionProfile p;
         p.symbol = SYM;
         p.account = OWNER;
         p.profile.deny = DenyAmend;
         d.send(p);
       },
       100, 6},
      {RejectReason::LuldBreach, luld,
       [](Venue& d)
       {
         d.enter(70, Side::BUY, 99, 1, OTHER);
         d.enter(71, Side::SELL, 99, 1, TAKER);
       },
       85, 10},
  };
}

TYPED_TEST(VenueOrderNames, ARefusedReplaceUsesUpNoName)
{
  for (const auto& [why, config, before, price, whole, orig] :
       refusals<TypeParam>())
  {
    SCOPED_TRACE(toString(why));
    Desk<TypeParam> d(config);
    d.enter(A, Side::SELL, 100, 10);
    before(d);
    const uint64_t state = d.engine.stateHash();
    EXPECT_EQ(d.replace(orig, B, price, whole),
              (Reports{noReplace({orig, B}, orig, why)}));
    if (why != RejectReason::LuldBreach)  // which pauses the instrument
    {
      EXPECT_EQ(d.engine.stateHash(), state);
    }
    d.admin(AdminAction::Resume);
    EXPECT_EQ(d.enter(B, Side::SELL, 105, 10),
              (Reports{accepted({B, B}, 10, 105)}));
  }
}

// The band refuses the price and pauses the instrument. A replace that is sent
// twice is refused for its name and does not.
TYPED_TEST(VenueOrderNames, AUsedNameIsRefusedBeforeThePauseAPriceWouldCause)
{
  SymbolConfig c = cfg();
  c.luldBps = 1000;
  c.luldHaltNs = DurationNs{1000};
  Desk<TypeParam> d(c);
  d.enter(2, Side::BUY, 100, 1, OTHER);
  d.enter(3, Side::SELL, 100, 1, TAKER);
  d.enter(A, Side::SELL, 100, 10);
  d.replace(A, B, 100, 9);
  EXPECT_EQ(
      d.replace(B, A, 85, 9),
      (Reports{noReplace({A, A}, B, RejectReason::DuplicateClientOrderId)}));
  EXPECT_EQ(d.engine.tradingStatus(), TradingStatus::Trading);
  EXPECT_EQ(d.replace(B, C, 85, 9),
            (Reports{noReplace({A, C}, B, RejectReason::LuldBreach)}));
  EXPECT_NE(d.engine.tradingStatus(), TradingStatus::Trading);
}

// The hold is called off before the order is moved, and the book may have no
// room left for what the hold gives back: the order ends under the name it had.
TEST(VenueOrderNamesInAFullBook, AReplaceThatFindsNoOrderLeftUsesUpNoName)
{
  for (const bool maker : {true, false})
  {
    SCOPED_TRACE(maker ? "maker" : "taker");
    Desk<LadderBook> d(cfg(), false, 2);
    if (maker)
    {
      d.send(lastLook(A, Side::SELL, 100, 10, OWNER));
      d.send(named(limit(2, Side::BUY, 100, 10, TAKER)));
    }
    else
    {
      d.send(lastLook(2, Side::BUY, 100, 10, OTHER));
      d.enter(A, Side::SELL, 101, 10);
      d.replace(A, C, 100, 10);
    }
    ASSERT_EQ(d.holds(), 1u);
    d.enter(50, Side::BUY, 80, 1, TAKER);
    d.enter(51, Side::BUY, 80, 1, TAKER);
    ASSERT_EQ(d.queue().size(), 2u);
    const uint64_t name = maker ? A : C;
    const Reports r = d.replace(name, B, 105, 10);
    ASSERT_FALSE(r.empty());
    EXPECT_EQ(r.back(), noReplace({A, B}, name, RejectReason::UnknownOrder));
    EXPECT_NE(std::find(r.begin(), r.end(),
                        canceled({A, name}, 10, 0, CancelReason::BookRefused)),
              r.end())
        << ::testing::PrintToString(r);
    d.cancel(50, TAKER);
    EXPECT_EQ(d.enter(B, Side::SELL, 105, 10),
              (Reports{accepted({B, B}, 10, 105)}));
  }
}

// Without a ledger there is no reservation whose end would tell the engine that
// the order is gone.
TEST(VenueOrderNamesInAFullBook, AnOrderTheBookDoesNotTakeBackLeavesTheOrderCount)
{
  SymbolConfig c = cfg();
  c.maxOpenOrders = 1;
  Desk<LadderBook> d(c, false, 2);
  d.engine.setLedger(nullptr, 0);
  d.send(lastLook(A, Side::SELL, 100, 10, OWNER));
  d.enter(2, Side::BUY, 100, 10, TAKER);
  ASSERT_EQ(d.holds(), 1u);
  d.enter(50, Side::BUY, 80, 1, OTHER);
  d.enter(51, Side::BUY, 80, 1, TAKER);
  ASSERT_EQ(d.queue().size(), 2u);
  EXPECT_EQ(d.decide(false).front(),
            canceled({A, A}, 10, 0, CancelReason::BookRefused));
  EXPECT_EQ(d.engine.restingOrderCount(), 2u);

  d.cancel(50, OTHER);
  EXPECT_EQ(d.enter(B, Side::SELL, 105, 10),
            (Reports{accepted({B, B}, 10, 105)}));
}

// ---- a replace without a new name -------------------------------------------

TYPED_TEST(VenueOrderNames, AReplaceWithoutANewNameLeavesTheOrderTheOneItHas)
{
  for (const double price : {100.0, 101.0})  // in place, moved
  {
    for (const bool repeats : {true, false})
    {
      SCOPED_TRACE(num(price) + (repeats ? ", the same name" : ", no name"));
      Desk<TypeParam> d;
      d.enter(A, Side::SELL, 100, 10);
      EXPECT_EQ(d.replace(A, repeats ? A : NO_NAME, price, 9),
                (Reports{replaced({A, A}, NO_NAME, 9, price)}));
      EXPECT_EQ(d.replace(A, B, price, 8),
                (Reports{replaced({A, B}, A, 8, price)}));
      EXPECT_EQ(d.replace(B, repeats ? B : NO_NAME, price, 7),
                (Reports{replaced({A, B}, NO_NAME, 7, price)}));
      EXPECT_EQ(d.replace(A, repeats ? B : NO_NAME, price, 6),
                (Reports{replaced({A, B}, NO_NAME, 6, price)}));
      EXPECT_EQ(d.cancel(B), (Reports{canceledAs(REQUEST, {A, B}, 6, 0)}));
    }
  }
}

TEST(VenueOrderNamesOnTheWire, ANameThatIsNoNumberIsRefusedNamingTheField)
{
  for (const char* name :
       {"abc", "-5", "1.5", " 7", "0x10", "18446744073709551616"})
  {
    SCOPED_TRACE(name);
    std::string reason;
    EXPECT_FALSE(
        FixCodec::decode(SymbolScales{}, replaceRequest(A, name, 100, 9, OWNER), &reason)
            .has_value());
    EXPECT_EQ(reason.rfind("ClOrdID(11): ", 0), 0u) << reason;
  }
  const auto largest = FixCodec::decode(SymbolScales{},
                                        replaceRequest(A, "18446744073709551615", 100, 9, OWNER));
  ASSERT_TRUE(largest.has_value());
  EXPECT_EQ(std::get<ModifyOrder>(*largest).newClientOrderId, UINT64_MAX);
}

// ---- refusals ---------------------------------------------------------------

TYPED_TEST(VenueOrderNames, ARefusalRepeatsTheNamesOfTheRequest)
{
  Desk<TypeParam> d;
  d.enter(A, Side::SELL, 100, 10);
  d.replace(A, B, 100, 9);
  const uint64_t state = d.engine.stateHash();
  // Found by its present name, and by its first.
  for (const uint64_t orig : {B, A})
  {
    EXPECT_EQ(
        d.replace(orig, C, 100.005, 9),
        (Reports{noReplace({A, C}, orig, RejectReason::TickSizeViolation)}));
    EXPECT_EQ(
        d.replace(orig, B, 100.005, 9),
        (Reports{noReplace({A, B}, orig, RejectReason::TickSizeViolation)}));
    // A request without a name of its own is answered under the order's.
    EXPECT_EQ(
        d.replace(orig, NO_NAME, 100.005, 9),
        (Reports{noReplace({A, orig}, orig, RejectReason::TickSizeViolation)}));
  }
  EXPECT_EQ(d.replace(77, C, 100, 9),
            (Reports{noReplace({77, C}, 77, RejectReason::UnknownOrder)}));
  EXPECT_EQ(d.cancel(77),
            (Reports{noCancel({77, REQUEST}, 77, RejectReason::UnknownOrder)}));
  EXPECT_EQ(d.engine.stateHash(), state);

  SetAdmissionProfile p;
  p.symbol = SYM;
  p.account = OWNER;
  p.profile.deny = DenyAmend | DenyCancel;
  d.send(p);
  for (const uint64_t orig : {B, A})
  {
    EXPECT_EQ(
        d.replace(orig, C, 100, 8),
        (Reports{noReplace({A, C}, orig, RejectReason::AmendNotPermitted)}));
    EXPECT_EQ(
        d.cancel(orig),
        (Reports{noCancel({A, REQUEST}, orig, RejectReason::CancelNotPermitted)}));
  }
  EXPECT_EQ(d.open(), 9);
}

// The name a refused cancel used is the one the order was called by. It gives
// no order a new one, so there is no second name to report.
TYPED_TEST(VenueOrderNames, ARefusedCancelBringsNoNewName)
{
  Desk<TypeParam> d;
  for (const OrderRef by : {OrderRef::ClientName, OrderRef::VenueId})
  {
    d.send(CancelOrder{.id = 77, .symbol = SYM, .accountId = OWNER, .idIs = by});
    ASSERT_EQ(d.events.size(), 1u);
    const auto& r = std::get<CancelRejected>(d.events[0]);
    EXPECT_EQ(r.reason, RejectReason::UnknownOrder);
    EXPECT_EQ(r.clientOrderId, NO_NAME);
    EXPECT_EQ(r.origClientOrderId, by == OrderRef::ClientName ? 77 : NO_NAME);
  }
}

// ---- names belong to the account --------------------------------------------

TYPED_TEST(VenueOrderNames, MyNameMayBeTheIdOfYourOrder)
{
  Desk<TypeParam> d;
  d.enter(50, Side::SELL, 105, 10, OTHER);
  d.enter(A, Side::SELL, 100, 10);
  EXPECT_EQ(d.replace(A, 50, 100, 9), (Reports{replaced({A, 50}, A, 9, 100)}));

  EXPECT_EQ(d.replace(50, B, 101, 8), (Reports{replaced({A, B}, 50, 8, 101)}));
  EXPECT_EQ(d.replace(B, 51, 101, 7), (Reports{replaced({A, 51}, B, 7, 101)}));
  EXPECT_EQ(d.replace(50, 51, 106, 9, OTHER),
            (Reports{replaced({50, 51, OTHER}, 50, 9, 106)}));
  // Both are called 51 now.
  EXPECT_EQ(d.cancel(51), (Reports{canceledAs(REQUEST, {A, 51}, 7, 0)}));
  EXPECT_EQ(d.open(50), 9);
  EXPECT_EQ(d.cancel(51, OTHER), (Reports{canceledAs(REQUEST, {50, 51, OTHER}, 9, 0)}));
}

TYPED_TEST(VenueOrderNames, YourNameMayBeTheIdOfMyOrder)
{
  Desk<TypeParam> d;
  d.enter(A, Side::SELL, 100, 10);
  d.enter(50, Side::SELL, 105, 10, OTHER);
  EXPECT_EQ(d.replace(50, A, 105, 9, OTHER),
            (Reports{replaced({50, A, OTHER}, 50, 9, 105)}));

  EXPECT_EQ(d.replace(A, 60, 105, 8, OTHER),
            (Reports{replaced({50, 60, OTHER}, A, 8, 105)}));
  EXPECT_EQ(d.open(), 10);
  EXPECT_EQ(d.replace(A, B, 100, 9), (Reports{replaced({A, B}, A, 9, 100)}));
  EXPECT_EQ(d.cancel(A), (Reports{canceledAs(REQUEST, {A, B}, 9, 0)}));
  EXPECT_EQ(d.open(50), 8);
}

// Account 0 is the venue itself, which may amend anybody's order.
TYPED_TEST(VenueOrderNames, ANameTheVenueGivesBelongsToTheOwnerOfTheOrder)
{
  Desk<TypeParam> d;
  d.enter(A, Side::SELL, 100, 10);
  d.enter(50, Side::SELL, 105, 1);
  const auto rename = [&](uint64_t name)
  {
    return d.send(ModifyOrder{.id = A, .symbol = SYM, .newQty = qty(9), .newClientOrderId = name});
  };
  EXPECT_EQ(rename(50),
            (Reports{noReplace({A, 50}, A, RejectReason::DuplicateClientOrderId)}));
  EXPECT_EQ(rename(B), (Reports{replaced({A, B}, A, 9, 100)}));
  EXPECT_EQ(d.cancel(B), (Reports{canceledAs(REQUEST, {A, B}, 9, 0)}));
  EXPECT_EQ(d.enter(B, Side::SELL, 100, 1),
            (Reports{rejected({B, B}, RejectReason::DuplicateClientOrderId)}));
}

TYPED_TEST(VenueOrderNames, AStrangerDoesNotReachMyOrderByAnyOfItsNames)
{
  Desk<TypeParam> d;
  // 4 of the order's 10 are held.
  d.send(lastLook(A, Side::SELL, 100, 11, OWNER));
  d.replace(A, B, 100, 10);
  d.enter(3, Side::BUY, 100, 4, TAKER);
  const uint64_t state = d.engine.stateHash();
  EXPECT_EQ(
      d.replace(B, 70, 100, 5, OTHER),
      (Reports{noReplace({B, 70, OTHER}, B, RejectReason::UnknownOrder)}));
  EXPECT_EQ(d.cancel(B, OTHER),
            (Reports{noCancel({B, REQUEST, OTHER}, B, RejectReason::UnknownOrder)}));
  EXPECT_EQ(
      d.replace(A, 70, 100, 5, OTHER),
      (Reports{noReplace({A, 70, OTHER}, A, RejectReason::NotOrderOwner)}));
  EXPECT_EQ(d.cancel(A, OTHER),
            (Reports{noCancel({A, REQUEST, OTHER}, A, RejectReason::NotOrderOwner)}));
  EXPECT_EQ(d.engine.stateHash(), state);
  EXPECT_EQ(d.open(), 6);
}

TYPED_TEST(VenueOrderNames, AStrangerDoesNotReachATakerThatIsHeldWhole)
{
  for (const bool renamed : {true, false})
  {
    SCOPED_TRACE(renamed ? "moved into the hold" : "held on entry");
    withARestartBetween<TypeParam>(
        cfg(),
        [&](Desk<TypeParam>& d)
        {
          d.send(lastLook(2, Side::BUY, 99, 10, OTHER));
          if (renamed)
          {
            d.enter(A, Side::SELL, 100, 10);
            d.replace(A, B, 99, 10);
          }
          else
          {
            d.enter(A, Side::SELL, 99, 10);
          }
          ASSERT_EQ(d.holds(), 1u);
          ASSERT_EQ(d.open(), 0);
        },
        [](Desk<TypeParam>& d)
        {
          const uint64_t state = d.engine.stateHash();
          EXPECT_EQ(d.replace(A, 70, 99, 5, TAKER),
                    (Reports{noReplace({A, 70, TAKER}, A,
                                       RejectReason::NotOrderOwner)}));
          EXPECT_EQ(d.cancel(A, TAKER),
                    (Reports{noCancel({A, REQUEST, TAKER}, A,
                                      RejectReason::NotOrderOwner)}));
          EXPECT_EQ(d.holds(), 1u);
          EXPECT_EQ(d.engine.stateHash(), state);
        });
  }
}

// ---- the other protocols name orders by the venue's id ----------------------

InboundCommand throughSbe(const InboundCommand& c)
{
  std::vector<uint8_t> wire;
  SbeOrderEntryCodec::encode(c, wire);
  return *SbeOrderEntryCodec::decode(wire.data(), wire.size());
}

InboundCommand sbeModify(OrderId id, double price, double open)
{
  ModifyOrder m;
  m.id = id;
  m.symbol = SYM;
  m.newPrice = px(price);
  m.newQty = qty(open);
  m.accountId = OWNER;
  return throughSbe(m);
}
InboundCommand sbeCancel(OrderId id)
{
  return throughSbe(CancelOrder{id, SYM, {}, OWNER});
}

InboundCommand jsonModify(OrderId id, double price, double open)
{
  return *RestJson::decode(SymbolScales{}, R"({"action":"modify","id":)" + std::to_string(id) +
                                               R"(,"symbol":1,"account":7,"qty":)" + num(open) +
                                               R"(,"price":)" + num(price) + "}");
}
InboundCommand jsonCancel(OrderId id)
{
  return *RestJson::decode(SymbolScales{}, R"({"action":"cancel","id":)" + std::to_string(id) +
                                               R"(,"symbol":1,"account":7})");
}

TYPED_TEST(VenueOrderNames, SbeAndJsonNameOrdersByTheVenueIdAndDoNotRename)
{
  for (const auto& [modify, cancel] : {std::pair{&sbeModify, &sbeCancel},
                                       std::pair{&jsonModify, &jsonCancel}})
  {
    SCOPED_TRACE(modify == &sbeModify ? "SBE" : "JSON");
    const auto m = std::get<ModifyOrder>(modify(50, 100, 5));
    EXPECT_EQ(m.newClientOrderId, 0u);
    EXPECT_EQ(m.idIs, OrderRef::VenueId);
    EXPECT_EQ(std::get<CancelOrder>(cancel(50)).idIs, OrderRef::VenueId);

    Desk<TypeParam> d;
    d.enter(A, Side::SELL, 100, 10);
    d.replace(A, 50, 100, 9);
    const uint64_t state = d.engine.stateHash();
    // No order has the id 50, though one goes by it as a name.
    EXPECT_EQ(d.send(modify(50, 100, 5)),
              (Reports{noReplace({50, 50}, 50, RejectReason::UnknownOrder)}));
    EXPECT_EQ(d.send(cancel(50)),
              (Reports{noCancel({50, 50}, 50, RejectReason::UnknownOrder)}));
    EXPECT_EQ(d.engine.stateHash(), state);

    d.send(limit(50, Side::SELL, 105, 10, OWNER));
    EXPECT_EQ(d.send(modify(50, 105, 5)),
              (Reports{replaced({50, NO_NAME}, NO_NAME, 5, 105)}));
    EXPECT_EQ(d.replace(50, NO_NAME, 100, 8),
              (Reports{replaced({A, 50}, NO_NAME, 8, 100)}));
    EXPECT_EQ(d.send(cancel(50)), (Reports{canceled({50, NO_NAME}, 5, 0)}));

    EXPECT_EQ(d.send(modify(A, 101, 7)),
              (Reports{replaced({A, 50}, NO_NAME, 7, 101)}));
    EXPECT_EQ(d.replace(50, B, 101, 6),
              (Reports{replaced({A, B}, 50, 6, 101)}));
    EXPECT_EQ(d.send(cancel(A)), (Reports{canceled({A, B}, 6, 0)}));
  }
}

TEST(VenueOrderNamesOnTheWire,
     ACommandNamesNoNewNameAndTheVenueIdUnlessToldOtherwise)
{
  EXPECT_EQ(ModifyOrder{}.newClientOrderId, 0u);
  EXPECT_EQ(ModifyOrder{}.idIs, OrderRef::VenueId);
  EXPECT_EQ(CancelOrder{}.idIs, OrderRef::VenueId);
}

// ---- a restart --------------------------------------------------------------

TYPED_TEST(VenueOrderNames, ARestartKeepsTheNamesOfRestingOrders)
{
  withARestartBetween<TypeParam>(
      cfg(),
      [](Desk<TypeParam>& d)
      {
        d.enter(A, Side::SELL, 100, 10);
        d.replace(A, B, 100, 9);
        d.enter(2, Side::SELL, 100, 10);
        // Another account's order that goes by the same number.
        d.enter(3, Side::SELL, 101, 10, OTHER);
        d.replace(3, B, 102, 9, OTHER);
        d.enter(4, Side::SELL, 103, 10);
        d.replace(4, 40, 103, 9);
        d.cancel(40);
      },
      [](Desk<TypeParam>& d)
      {
        EXPECT_EQ(d.queue(), (std::vector<OrderId>{A, 2, 3}));
        for (const uint64_t used : {uint64_t{40}, B, A})
        {
          EXPECT_EQ(d.replace(2, used, 100, 9),
                    (Reports{noReplace({2, used}, 2,
                                       RejectReason::DuplicateClientOrderId)}));
        }
        EXPECT_EQ(d.replace(B, C, 100, 8),
                  (Reports{replaced({A, C}, B, 8, 100)}));
        EXPECT_EQ(d.cancel(B),
                  (Reports{noCancel({B, REQUEST}, B, RejectReason::UnknownOrder)}));
        EXPECT_EQ(d.replace(B, C, 102, 8, OTHER),
                  (Reports{replaced({3, C, OTHER}, B, 8, 102)}));
        EXPECT_EQ(d.replace(A, D, 101, 7),
                  (Reports{replaced({A, D}, C, 7, 101)}));
        EXPECT_EQ(d.cancel(D), (Reports{canceledAs(REQUEST, {A, D}, 7, 0)}));
        EXPECT_EQ(d.cancel(C, OTHER), (Reports{canceledAs(REQUEST, {3, C, OTHER}, 8, 0)}));
      });
}

// An order that went from the name A to the name B and that a hold has taken
// off the book whole.
template <class Book>
struct HeldWhole
{
  const char* as;
  std::function<void(Desk<Book>&)> before;
  Reports back;   // when the hold is called off or refused
  Reports fills;  // when it is taken
};

template <class Book>
HeldWhole<Book> heldAsMaker()
{
  return {"maker",
          [](Desk<Book>& d)
          {
            d.send(lastLook(A, Side::SELL, 100, 10, OWNER));
            d.replace(A, B, 99, 10);
            d.enter(2, Side::BUY, 99, 10, OTHER);
          },
          {replaced({A, B}, NO_NAME, 10, 99), accepted({2, 2, OTHER}, 10, 99),
           unheld({2, 2, OTHER}, 10)},
          {traded({A, B}, 10, 0, 10), traded({2, 2, OTHER}, 10, 0, 10)}};
}

template <class Book>
HeldWhole<Book> heldAsTaker()
{
  return {"taker",
          [](Desk<Book>& d)
          {
            d.send(lastLook(2, Side::BUY, 99, 10, OTHER));
            d.enter(A, Side::SELL, 100, 10);
            d.replace(A, B, 99, 10);
          },
          {replaced({2, 2, OTHER}, NO_NAME, 10, 99), accepted({A, B}, 10, 99),
           unheld({A, B}, 10)},
          {traded({2, 2, OTHER}, 10, 0, 10), traded({A, B}, 10, 0, 10)}};
}

template <class Book>
void afterARestart(const char* what, const HeldWhole<Book>& order,
                   const std::function<void(Desk<Book>&)>& after)
{
  SCOPED_TRACE(std::string(order.as) + ", " + what);
  withARestartBetween<Book>(
      cfg(),
      [&](Desk<Book>& d)
      {
        order.before(d);
        ASSERT_EQ(d.holds(), 1u);
        ASSERT_EQ(d.open(), 0);
      },
      after);
}

template <class Book>
void replaceAfterARestart(const HeldWhole<Book>& order)
{
  for (const uint64_t orig : {B, A})
  {
    SCOPED_TRACE("41=" + std::to_string(orig));
    afterARestart<Book>("a replace", order, [&](Desk<Book>& d)
                        {
      Reports all = order.back;
      all.push_back(replaced({A, C}, B, 8, 99));
      EXPECT_EQ(d.replace(orig, C, 99, 8), all);
      EXPECT_EQ(d.cancel(C), (Reports{canceledAs(REQUEST, {A, C}, 8, 0)})); });
    afterARestart<Book>("a refused replace", order, [&](Desk<Book>& d)
                        {
      const uint64_t state = d.engine.stateHash();
      EXPECT_EQ(
          d.replace(orig, 2, 99.005, 8),
          (Reports{noReplace({A, 2}, orig, RejectReason::TickSizeViolation)}));
      EXPECT_EQ(d.engine.stateHash(), state);
      EXPECT_EQ(d.holds(), 1u); });
  }
}

template <class Book>
void endAfterARestart(const HeldWhole<Book>& order)
{
  for (const uint64_t orig : {B, A})
  {
    SCOPED_TRACE("41=" + std::to_string(orig));
    afterARestart<Book>("a cancel", order, [&](Desk<Book>& d)
                        {
      Reports all = order.back;
      all.push_back(canceledAs(REQUEST, {A, B}, 10, 0));
      EXPECT_EQ(d.cancel(orig), all);
      EXPECT_EQ(d.open(), 0); });
  }
  afterARestart<Book>("the fill refused", order, [&](Desk<Book>& d)
                      {
    EXPECT_EQ(d.decide(false), order.back);
    EXPECT_EQ(d.replace(B, C, 99, 8), (Reports{replaced({A, C}, B, 8, 99)}));
    EXPECT_EQ(d.cancel(C), (Reports{canceledAs(REQUEST, {A, C}, 8, 0)})); });
  afterARestart<Book>("the fill taken", order, [&](Desk<Book>& d)
                      {
    EXPECT_EQ(d.decide(true), order.fills);
    EXPECT_EQ(d.cancel(B),
              (Reports{noCancel({B, REQUEST}, B, RejectReason::UnknownOrder)}));
    EXPECT_EQ(
        d.enter(B, Side::SELL, 99, 1),
        (Reports{rejected({B, B}, RejectReason::DuplicateClientOrderId)})); });
}

TYPED_TEST(VenueOrderNames, AReplaceReachesAMakerThatWasHeldWholeAtARestart)
{
  replaceAfterARestart(heldAsMaker<TypeParam>());
}

TYPED_TEST(VenueOrderNames, AReplaceReachesATakerThatWasHeldWholeAtARestart)
{
  replaceAfterARestart(heldAsTaker<TypeParam>());
}

TYPED_TEST(VenueOrderNames, AnOrderThatWasHeldWholeAtARestartEndsUnderItsName)
{
  endAfterARestart(heldAsMaker<TypeParam>());
  endAfterARestart(heldAsTaker<TypeParam>());
}

TYPED_TEST(VenueOrderNames, ARestartKeepsTheNameOfAnOrderThatIsHeldInPart)
{
  withARestartBetween<TypeParam>(
      cfg(),
      [](Desk<TypeParam>& d)
      {
        d.send(lastLook(A, Side::SELL, 100, 10, OWNER));
        d.replace(A, B, 99, 10);
        d.enter(2, Side::BUY, 99, 4, OTHER);
      },
      [](Desk<TypeParam>& d)
      {
        EXPECT_EQ(d.open(), 6);
        EXPECT_EQ(
            d.replace(B, C, 99, 8),
            (Reports{replaced({A, B}, NO_NAME, 10, 99),
                     accepted({2, 2, OTHER}, 4, 99), unheld({2, 2, OTHER}, 4),
                     replaced({A, C}, B, 8, 99)}));
        EXPECT_EQ(d.cancel(C), (Reports{canceledAs(REQUEST, {A, C}, 8, 0)}));
      });
}

// The other order of the hold has a name of its own, which is not in question.
TYPED_TEST(VenueOrderNames, AnOrderHeldWholeMayBeGivenTheNameItAlreadyHas)
{
  for (const auto& order : {heldAsMaker<TypeParam>(), heldAsTaker<TypeParam>()})
  {
    SCOPED_TRACE(order.as);
    Desk<TypeParam> d;
    order.before(d);
    ASSERT_EQ(d.holds(), 1u);
    ASSERT_EQ(d.open(), 0);
    Reports all = order.back;
    all.push_back(replaced({A, B}, NO_NAME, 8, 99));
    EXPECT_EQ(d.replace(A, B, 99, 8), all);
  }
}

// The second checkpoint is written by an engine that has the order from the
// first one.
TYPED_TEST(VenueOrderNames, AnOrderHeldWholeKeepsItsNameThroughTwoRestarts)
{
  for (const auto& order : {heldAsMaker<TypeParam>(), heldAsTaker<TypeParam>()})
  {
    SCOPED_TRACE(order.as);
    Desk<TypeParam> live, once(cfg(), true), twice(cfg(), true);
    order.before(live);
    ASSERT_EQ(live.holds(), 1u);
    EXPECT_TRUE(once.restore(live.snapshot()));
    EXPECT_TRUE(twice.restore(once.snapshot()));

    Reports all = order.back;
    all.push_back(replaced({A, C}, B, 8, 99));
    EXPECT_EQ(twice.replace(B, C, 99, 8), all);
  }
}

// The state hash closes a snapshot, so one that came back without a name would
// be found out there.
TYPED_TEST(VenueOrderNames, ASnapshotThatLostANameIsRefused)
{
  Desk<TypeParam> d;
  d.enter(A, Side::SELL, 120, 10);
  d.replace(A, B, 120, 9);
  d.send(lastLook(10, Side::SELL, 100, 10, OWNER));
  d.replace(10, 11, 99, 10);
  d.enter(20, Side::BUY, 90, 10, OTHER);
  d.replace(20, 21, 99, 10, OTHER);
  ASSERT_EQ(d.holds(), 1u);
  const auto records = d.snapshot();
  EXPECT_TRUE((Desk<TypeParam>{cfg(), true}.restore(records)));

  size_t marks = 0;
  const auto without = [&](size_t at, const auto& clear)
  {
    auto broken = records;
    clear(broken[at].second);
    ++marks;
    EXPECT_FALSE((Desk<TypeParam>{cfg(), true}.restore(broken)))
        << "record " << at;
  };
  for (size_t i = 0; i < records.size(); ++i)
  {
    if (const auto* o = std::get_if<RestoreOrder>(&records[i].second);
        o != nullptr && o->renamed)
    {
      without(i, [](InboundCommand& c)
              { std::get<RestoreOrder>(c).renamed = false; });
    }
    if (const auto* h = std::get_if<RestoreHeld>(&records[i].second);
        h != nullptr)
    {
      EXPECT_TRUE(h->makerRenamed);
      EXPECT_TRUE(h->takerRenamed);
      without(i, [](InboundCommand& c)
              { std::get<RestoreHeld>(c).makerRenamed = false; });
      without(i, [](InboundCommand& c)
              { std::get<RestoreHeld>(c).takerRenamed = false; });
    }
  }
  EXPECT_EQ(marks, 3u);
}

TEST(VenueOrderNamesIndex, AnIndexThatHoldsNothingChangesNoHash)
{
  OrderNames names;
  EXPECT_EQ(names.hashInto(17), 17u);
  names.rename(A, OWNER, B);
  const uint64_t one = names.hashInto(17);
  EXPECT_NE(one, 17u);
  names.rename(A, OWNER, C);
  EXPECT_NE(names.hashInto(17), one);
  EXPECT_EQ(names.find(OWNER, B), nullptr);
  names.forget(A);
  EXPECT_EQ(names.hashInto(17), 17u);
  EXPECT_EQ(names.find(OWNER, C), nullptr);
  EXPECT_FALSE(names.renamed(A));
}

// ---- an order that ended ----------------------------------------------------

template <class Book>
struct Ending
{
  const char* how;
  SymbolConfig config;
  // Leads the order from the name A to the name B and to its end.
  std::function<Reports(Desk<Book>&)> run;
  Reports told;  // by the last command
};

template <class Book>
std::vector<Ending<Book>> endings()
{
  using Venue = Desk<Book>;
  const Order order{A, B};
  SymbolConfig perp = cfg();
  perp.linearPerp = true;
  perp.initialMarginBps = 1000;
  perp.maxPositionQty = qty(12);

  return {
      {"cancelled",
       cfg(),
       [](Venue& d)
       {
         d.enter(A, Side::SELL, 100, 10);
         d.replace(A, B, 101, 10);
         return d.cancel(B);
       },
       {canceledAs(REQUEST, order, 10, 0)}},
      {"filled as it rested",
       cfg(),
       [](Venue& d)
       {
         d.enter(A, Side::SELL, 100, 11);
         d.replace(A, B, 100, 10);
         return d.enter(3, Side::BUY, 100, 10, TAKER);
       },
       {traded(order, 10, 0, 10), traded({3, 3, TAKER}, 10, 0, 10)}},
      {"filled by the replace",
       cfg(),
       [](Venue& d)
       {
         d.enter(2, Side::BUY, 99, 10, OTHER);
         d.enter(A, Side::SELL, 100, 10);
         return d.replace(A, B, 99, 10);
       },
       {traded({2, 2, OTHER}, 10, 0, 10), traded(order, 10, 0, 10),
        replaced(order, A, 0, 99, 10)}},
      {"filled by a later replace",
       cfg(),
       [](Venue& d)
       {
         d.enter(2, Side::BUY, 99, 10, OTHER);
         d.enter(A, Side::SELL, 101, 10);
         d.replace(A, B, 100, 10);
         return d.replace(B, NO_NAME, 99, 10);
       },
       {traded({2, 2, OTHER}, 10, 0, 10), traded(order, 10, 0, 10),
        replaced(order, NO_NAME, 0, 99, 10)}},
      {"expired",
       cfg(),
       [](Venue& d)
       {
         d.enter(A, Side::SELL, 100, 10, OWNER,
                 {{59, "6"}, {126, "19700101-00:00:01"}});
         d.replace(A, B, 101, 10);
         return d.wait(1'000'000'000);
       },
       {canceled(order, 10, 0, CancelReason::Expired)}},
      {"a mass cancel",
       cfg(),
       [](Venue& d)
       {
         d.enter(A, Side::SELL, 100, 10);
         d.replace(A, B, 101, 10);
         return d.send(MassCancel{OWNER, SYM, {}});
       },
       {canceled(order, 10, 0)}},
      {"a mass cancel while it is held whole",
       cfg(),
       [](Venue& d)
       {
         d.send(lastLook(2, Side::BUY, 99, 10, OTHER));
         d.enter(A, Side::SELL, 100, 10);
         d.replace(A, B, 99, 10);
         return d.send(MassCancel{OWNER, SYM, {}});
       },
       {replaced({2, 2, OTHER}, NO_NAME, 10, 99), accepted(order, 10, 99),
        unheld(order, 10), canceled(order, 10, 0)}},
      {"the venue pulled the book",
       cfg(),
       [](Venue& d)
       {
         d.enter(A, Side::SELL, 100, 10);
         d.replace(A, B, 101, 10);
         return d.admin(AdminAction::HaltAndCancelAll);
       },
       {canceled(order, 10, 0, CancelReason::VenueHalt)}},
      {"filled in an auction",
       cfg(),
       [](Venue& d)
       {
         d.admin(AdminAction::BeginPreOpen);
         d.enter(A, Side::SELL, 100, 10);
         d.enter(2, Side::BUY, 99, 10, OTHER);
         d.replace(A, B, 99, 10);
         return d.admin(AdminAction::OpenContinuous);
       },
       {traded({2, 2, OTHER}, 10, 0, 10), traded(order, 10, 0, 10)}},
      {"self-trade prevention in an auction",
       cfg(),
       [](Venue& d)
       {
         d.admin(AdminAction::BeginPreOpen);
         d.enter(2, Side::BUY, 99, 10);
         NewOrder o = named(limit(A, Side::SELL, 100, 10, OWNER));
         o.stp = STPMode::CancelNewest;
         d.send(o);
         d.replace(A, B, 99, 10);
         return d.admin(AdminAction::OpenContinuous);
       },
       {canceled(order, 10, 0, CancelReason::SelfTradePrevention)}},
      {"nothing left to reduce in an auction",
       perp,
       [](Venue& d)
       {
         d.enter(3, Side::BUY, 100, 10);
         d.enter(4, Side::SELL, 100, 10, TAKER);
         d.admin(AdminAction::BeginPreOpen);
         d.enter(5, Side::SELL, 98, 10);
         NewOrder o = named(limit(A, Side::SELL, 100, 10, OWNER));
         o.reduceOnly = true;
         d.send(o);
         d.enter(6, Side::BUY, 99, 10, OTHER);
         d.enter(7, Side::BUY, 99, 10, TAKER);
         d.replace(A, B, 99, 10);
         return d.admin(AdminAction::OpenContinuous);
       },
       {traded({6, 6, OTHER}, 10, 0, 10), traded({5, 5}, 10, 0, 10),
        canceled(order, 10, 0, CancelReason::ReduceOnlyNotReducing)}},
      {"self-trade prevention of its own",
       cfg(),
       [](Venue& d)
       {
         d.enter(2, Side::BUY, 99, 10);
         NewOrder o = named(limit(A, Side::SELL, 100, 10, OWNER));
         o.stp = STPMode::CancelNewest;
         d.send(o);
         return d.replace(A, B, 99, 10);
       },
       {canceled(order, 10, 0, CancelReason::SelfTradePrevention)}},
      {"self-trade prevention of another order",
       cfg(),
       [](Venue& d)
       {
         d.enter(A, Side::SELL, 100, 10);
         d.replace(A, B, 99, 10);
         NewOrder o = named(limit(3, Side::BUY, 99, 5, OWNER));
         o.stp = STPMode::CancelOldest;
         return d.send(o);
       },
       {canceled(order, 10, 0, CancelReason::SelfTradePrevention),
        accepted({3, 3}, 5, 99)}},
      {"the other order of its group traded",
       cfg(),
       [](Venue& d)
       {
         for (const auto& [id, price] :
              {std::pair{A, 100.0}, std::pair{uint64_t{2}, 105.0}})
         {
           NewOrder o = named(limit(id, Side::SELL, price, 10, OWNER));
           o.ocoGroup = 5;
           d.send(o);
         }
         d.replace(A, B, 106, 10);
         return d.enter(3, Side::BUY, 105, 10, TAKER);
       },
       {traded({2, 2}, 10, 0, 10), traded({3, 3, TAKER}, 10, 0, 10),
        canceled(order, 10, 0, CancelReason::OcoTriggered)}},
      {"no money for the replace",
       cfg(),
       [](Venue& d)
       {
         d.enter(A, Side::BUY, 100, 10);
         return d.replace(A, B, 100, 5000);
       },
       {rejected(order, RejectReason::InsufficientFunds)}},
      {"no money for a later replace",
       cfg(),
       [](Venue& d)
       {
         d.enter(A, Side::BUY, 100, 10);
         d.replace(A, B, 101, 10);
         return d.replace(B, NO_NAME, 101, 5000);
       },
       {rejected(order, RejectReason::InsufficientFunds)}},
      {"it may not take",
       cfg(),
       [](Venue& d)
       {
         d.enter(2, Side::BUY, 99, 5, OTHER);
         d.enter(A, Side::SELL, 100, 10, OWNER, {{18, "6"}});
         return d.replace(A, B, 99, 10);
       },
       {rejected(order, RejectReason::PostOnlyWouldCross)}},
      {"past the position limit",
       perp,
       [](Venue& d)
       {
         d.enter(A, Side::SELL, 100, 10);
         return d.replace(A, B, 100, 13);
       },
       {rejected(order, RejectReason::PositionLimitExceeded)}},
      {"asked to be no more than it has filled",
       cfg(),
       [](Venue& d)
       {
         d.enter(A, Side::SELL, 100, 10);
         d.enter(3, Side::BUY, 100, 4, TAKER);
         return d.replace(A, B, 100, 4);
       },
       {canceledAs(B, {A, A}, 6, 4)}},
      {"held whole by the replace and then filled",
       cfg(),
       [](Venue& d)
       {
         d.send(lastLook(2, Side::BUY, 99, 10, OTHER));
         d.enter(A, Side::SELL, 100, 10);
         d.replace(A, B, 99, 10);
         return d.decide(true);
       },
       {traded({2, 2, OTHER}, 10, 0, 10), traded(order, 10, 0, 10)}},
      {"held whole as it rested and then filled",
       cfg(),
       [](Venue& d)
       {
         d.send(lastLook(A, Side::SELL, 100, 11, OWNER));
         d.replace(A, B, 100, 10);
         d.enter(3, Side::BUY, 100, 10, TAKER);
         return d.decide(true);
       },
       {traded(order, 10, 0, 10), traded({3, 3, TAKER}, 10, 0, 10)}},
      {"a new quote in its place",
       cfg(),
       [](Venue& d)
       {
         Quote q;
         q.bidId = 2;
         q.askId = A;
         q.symbol = SYM;
         q.askPrice = px(100);
         q.askQty = qty(10);
         q.accountId = OWNER;
         q.clientOrderId = 300;
         d.send(q);
         d.replace(A, B, 101, 10);
         q.askQty = Quantity{};
         q.clientOrderId = 301;
         return d.send(q);
       },
       {canceled(order, 10, 0)}},
  };
}

TYPED_TEST(VenueOrderNames, AnEndedOrdersNameFindsNothingAndStaysUsed)
{
  for (const auto& [how, config, run, told] : endings<TypeParam>())
  {
    SCOPED_TRACE(how);
    Desk<TypeParam> d(config);
    EXPECT_EQ(run(d), told);
    EXPECT_EQ(d.open(), 0);
    EXPECT_EQ(d.holds(), 0u);
    d.admin(AdminAction::Resume);

    const uint64_t state = d.engine.stateHash();
    EXPECT_EQ(d.replace(B, C, 110, 5),
              (Reports{noReplace({B, C}, B, RejectReason::UnknownOrder)}));
    EXPECT_EQ(d.cancel(B),
              (Reports{noCancel({B, REQUEST}, B, RejectReason::UnknownOrder)}));
    EXPECT_EQ(d.replace(A, C, 110, 5),
              (Reports{noReplace({A, C}, A, RejectReason::UnknownOrder)}));
    EXPECT_EQ(d.engine.stateHash(), state);

    // The id is free again and its next order is a different one.
    EXPECT_EQ(d.send(limit(A, Side::SELL, 110, 5, OWNER)),
              (Reports{accepted({A, NO_NAME}, 5, 110)}));
    EXPECT_EQ(d.cancel(B),
              (Reports{noCancel({B, REQUEST}, B, RejectReason::UnknownOrder)}));
    EXPECT_EQ(
        d.replace(A, B, 110, 4),
        (Reports{noReplace({A, B}, A, RejectReason::DuplicateClientOrderId)}));
    EXPECT_EQ(
        d.enter(B, Side::SELL, 110, 1),
        (Reports{rejected({B, B}, RejectReason::DuplicateClientOrderId)}));
    EXPECT_EQ(d.open(), 5);
  }
}

}  // namespace
