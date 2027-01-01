/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * What a FIX cancel calls itself and which order it means. ClOrdID (11) of a
 * cancel names the request: the answer carries it back in 11 with the order in
 * OrigClOrdID (41), and it never becomes a name of the order. A request without
 * Account (1) means the orders of every account.
 *
 * The requests are the bytes a client sends and the answers the bytes it gets
 * back, one line each, as in test_venue_order_names.cpp.
 */
#include "lrvx-venue/event_hash.h"
#include "lrvx-venue/fix_codec.h"
#include "lrvx-venue/fix_session.h"
#include "lrvx-venue/journal.h"
#include "lrvx-venue/ledger.h"
#include "lrvx-venue/matching_book.h"
#include "lrvx-venue/matching_engine.h"
#include "lrvx-venue/session_registry.h"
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

constexpr uint64_t NOBODY = 0;  // its requests have no Account (1)
constexpr uint64_t OWNER = 7;
constexpr uint64_t OTHER = 8;
constexpr uint64_t TAKER = 9;
constexpr uint64_t VENUE_ACCT = 999;

// The names one order goes by, in turn. The first is its venue id.
constexpr uint64_t A = 1;
constexpr uint64_t B = 1001;
constexpr uint64_t C = 1002;
// Another account's order.
constexpr uint64_t Z = 50;

constexpr uint64_t NO_NAME = 0;
constexpr uint64_t REQUEST = 900000;  // what a cancel calls itself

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

NewOrder limit(OrderId id, Side s, double p, double q, uint64_t acct = OWNER)
{
  NewOrder o;
  o.id = id;
  o.clientOrderId = id;
  o.symbol = SYM;
  o.side = s;
  o.type = OrderType::LIMIT;
  o.price = px(p);
  o.quantity = qty(q);
  o.accountId = acct;
  return o;
}
NewOrder nameless(NewOrder o)
{
  o.clientOrderId = NO_NAME;
  return o;
}
NewOrder lastLook(OrderId id, Side s, double p, double q, uint64_t acct = OWNER)
{
  NewOrder o = limit(id, s, p, q, acct);
  o.lastLook = true;
  return o;
}
NewOrder stop(OrderId id, double q, uint64_t acct = OWNER)
{
  NewOrder o = limit(id, Side::SELL, 0, q, acct);
  o.type = OrderType::STOP_MARKET;
  o.triggerPrice = px(70);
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

std::string readable(std::string msg)
{
  std::replace(msg.begin(), msg.end(), FixCodec::SOH, '|');
  return msg;
}

std::string num(double v)
{
  std::ostringstream s;
  s << v;
  return s.str();
}

const Fields CALLED_REQUEST{{11, std::to_string(REQUEST)}};
const Fields UNNAMED{};

Fields called(uint64_t name) { return {{11, std::to_string(name)}}; }

Fields cancelRequest(uint64_t orig, uint64_t account, const Fields& name = CALLED_REQUEST,
                     const char* symbol = "1")
{
  Fields f{{35, "F"}, {41, std::to_string(orig)}, {55, symbol}, {54, "2"}};
  f.insert(f.end(), name.begin(), name.end());
  if (account != NOBODY)
  {
    f.emplace_back(1, std::to_string(account));
  }
  return f;
}

Fields replaceRequest(uint64_t orig, uint64_t name, double price, double whole, uint64_t account)
{
  Fields f{{35, "G"}, {41, std::to_string(orig)}, {55, "1"}, {54, "2"}, {40, "2"}, {38, num(whole)}, {44, num(price)}};
  if (name != NO_NAME)
  {
    f.emplace_back(11, std::to_string(name));
  }
  if (account != NOBODY)
  {
    f.emplace_back(1, std::to_string(account));
  }
  return f;
}

// Who a report is for and which order it is about: 1, 37 and 11.
struct Order
{
  OrderId id{};
  uint64_t name{};
  uint64_t account{OWNER};
};

using Reports = std::vector<std::string>;

std::string report(const char* what, const Order& o, uint64_t orig, const Fields& rest)
{
  std::string s = std::string(what) + " to " + std::to_string(o.account) + ": 37=" + std::to_string(o.id);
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

std::string accepted(const Order& o, double leaves, double price)
{
  return report("accepted", o, NO_NAME, {{151, num(leaves)}, {14, "0"}, {44, num(price)}});
}
std::string traded(const Order& o, double last, double leaves, double cum)
{
  return report("traded", o, NO_NAME, {{32, num(last)}, {151, num(leaves)}, {14, num(cum)}});
}
std::string canceled(const Order& o, double leaves, double cum = 0,
                     CancelReason why = CancelReason::UserRequested)
{
  return report(toString(why), o, NO_NAME, {{151, num(leaves)}, {14, num(cum)}});
}
// The cancel its owner asked for: 11 names the request and 41 the order.
std::string canceledAs(uint64_t request, const Order& o, double leaves, double cum = 0)
{
  return report(toString(CancelReason::UserRequested), {o.id, request, o.account}, o.name,
                {{151, num(leaves)}, {14, num(cum)}});
}
std::string rejected(const Order& o, RejectReason why)
{
  return report("rejected", o, NO_NAME, {{151, "0"}, {14, "0"}, {58, toString(why)}});
}
std::string replaced(const Order& o, uint64_t orig, double leaves, double price, double cum = 0)
{
  return report("replaced", o, orig, {{151, num(leaves)}, {14, num(cum)}, {44, num(price)}});
}
std::string unheld(const Order& o, double quantity)
{
  return report("unheld", o, NO_NAME, {{32, num(quantity)}, {14, "0"}});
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
  std::string what = tags.at(35) == "9" ? (tags.at(434) == "2" ? "no replace" : "no cancel") : "";
  if (tags.at(35) == "8")
  {
    static const std::map<std::string, std::string> kinds{{"0", "accepted"}, {"F", "traded"}, {"8", "rejected"}, {"5", "replaced"}, {"U", "held"}, {"H", "unheld"}};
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
  const auto add = [&](int tag, bool number)
  {
    if (const auto it = tags.find(tag); it != tags.end())
    {
      s += " " + std::to_string(tag) + "=" + (number ? num(std::stod(it->second)) : it->second);
    }
  };
  for (const int tag : {37, 11, 41})
  {
    add(tag, false);
  }
  for (const int tag : {32, 151, 14, 44})
  {
    add(tag, true);
  }
  if (what == "rejected" || tags.at(35) == "9")
  {
    add(58, false);
  }
  return s;
}

template <class Book>
Book makeBook()
{
  if constexpr (std::is_same_v<Book, LadderBook>)
  {
    // 50.00 to 149.99.
    return LadderBook(LadderBook::Config{
        .basePriceRaw = px(50).raw(), .tickRaw = px(0.01).raw(), .numLevels = 10000, .maxOrders = 64});
  }
  else
  {
    return Book{};
  }
}

using Commands = std::vector<std::pair<int64_t, InboundCommand>>;

template <class Book>
struct Desk
{
  Ledger ledger;
  std::vector<OutboundEvent> events;  // of the last command
  std::string wire;                   // every message sent so far
  MatchingEngine<Book> engine;
  Commands sent;
  int64_t now{1};

  // An empty desk is one a restart fills.
  explicit Desk(bool empty = false, const SymbolConfig& config = cfg())
      : engine(config, [this](const OutboundEvent& e)
               { events.push_back(e); }, makeBook<Book>())
  {
    engine.setLedger(&ledger, VENUE_ACCT);
    if (empty)
    {
      return;
    }
    for (const uint64_t account : {NOBODY, OWNER, OTHER, TAKER})
    {
      send(Deposit{account, BASE, {}, static_cast<int64_t>(amountOf(qty(1000))), SYM});
      send(Deposit{account, QUOTE, {}, static_cast<int64_t>(amountOf(Volume::fromDouble(100000))), SYM});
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
  // Time passes and nothing is sent.
  Reports wait(int64_t ns)
  {
    events.clear();
    engine.tick(now += ns);
    return reports();
  }
  Reports reports()
  {
    Reports out;
    for (const auto& e : events)
    {
      wire += readable(FixCodec::encode(SymbolScales{}, e));
      if (std::string s = line(e); !s.empty())
      {
        out.push_back(std::move(s));
      }
    }
    return out;
  }

  Reports fix(const Fields& f)
  {
    std::string reason;
    const std::optional<InboundCommand> c = FixCodec::decode(SymbolScales{}, message(f), &reason);
    return c ? send(*c) : Reports{"not decoded: " + reason};
  }
  Reports enter(uint64_t name, Side side, double price, double quantity, uint64_t account = OWNER)
  {
    return send(limit(name, side, price, quantity, account));
  }
  Reports replace(uint64_t orig, uint64_t name, double price, double whole, uint64_t account = OWNER)
  {
    return fix(replaceRequest(orig, name, price, whole, account));
  }
  Reports cancel(uint64_t orig, uint64_t account = OWNER, const Fields& name = CALLED_REQUEST)
  {
    return fix(cancelRequest(orig, account, name));
  }

  // The maker's answer to the only hold.
  Reports decide(bool accept)
  {
    LastLookDecision c;
    engine.forEachHold(
        [&](const auto& h)
        {
          c.heldId = h.id;
          c.accountId = h.makerAccount;
        });
    c.symbol = SYM;
    c.accept = accept;
    return send(c);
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

  Commands written(const char* ext, const std::function<void(Journal&)>& write) const
  {
    const std::string path = lrvx::venue::test::tmpPath("venue_request_names", ext);
    {
      Journal out(path, Journal::Sync::Off, Journal::OpenMode::Truncate);
      write(out);
      out.flush();
    }
    auto records = Journal::loadTimed(path);
    std::remove(path.c_str());
    return records;
  }
  Commands snapshot()
  {
    const auto clone = engine.cloneForSnapshot(makeBook<Book>());
    return written(".snap", [&](Journal& out)
                   { clone.engine->writeSnapshot(out); });
  }
  Commands journal() const
  {
    return written(".journal",
                   [&](Journal& out)
                   {
                     for (const auto& [ts, c] : sent)
                     {
                       out.append(c, ts);
                     }
                   });
  }
};

template <class Book>
using Steps = std::function<void(Desk<Book>&)>;

template <class Book>
class VenueRequestNames : public ::testing::Test
{
};
using Books = ::testing::Types<MatchingBook, LadderBook>;
TYPED_TEST_SUITE(VenueRequestNames, Books);

// ---- the answers to a cancel ------------------------------------------------

template <class Book>
struct Wanted
{
  const char* how;
  Steps<Book> before;
  uint64_t orig;
  Reports told;
};

template <class Book>
std::vector<Wanted<Book>> wanted()
{
  using D = Desk<Book>;
  const Order renamed{A, B};
  const Steps<Book> rename = [](D& d)
  {
    d.enter(A, Side::SELL, 100, 10);
    d.replace(A, B, 100, 9);
  };
  const Steps<Book> maker = [](D& d)
  {
    d.send(lastLook(A, Side::SELL, 100, 10));
    d.replace(A, B, 99, 10);
    d.enter(2, Side::BUY, 99, 10, OTHER);
  };
  const Steps<Book> taker = [](D& d)
  {
    d.send(lastLook(2, Side::BUY, 99, 10, OTHER));
    d.enter(A, Side::SELL, 100, 10);
    d.replace(A, B, 99, 10);
  };
  const Reports makerBack{replaced(renamed, NO_NAME, 10, 99), accepted({2, 2, OTHER}, 10, 99),
                          unheld({2, 2, OTHER}, 10), canceledAs(REQUEST, renamed, 10)};
  const Reports takerBack{replaced({2, 2, OTHER}, NO_NAME, 10, 99), accepted(renamed, 10, 99),
                          unheld(renamed, 10), canceledAs(REQUEST, renamed, 10)};
  return {
      {"resting", [](D& d)
       { d.enter(A, Side::SELL, 100, 10); },
       A,
       {canceledAs(REQUEST, {A, A}, 10)}},
      {"partly filled",
       [](D& d)
       {
         d.enter(A, Side::SELL, 100, 10);
         d.enter(3, Side::BUY, 100, 4, TAKER);
       },
       A,
       {canceledAs(REQUEST, {A, A}, 6, 4)}},
      {"an iceberg",
       [](D& d)
       {
         NewOrder o = limit(A, Side::SELL, 100, 10);
         o.visibleQuantity = qty(2);
         d.send(o);
         d.enter(3, Side::BUY, 100, 3, TAKER);
       },
       A,
       {canceledAs(REQUEST, {A, A}, 7, 3)}},
      {"entered without a name",
       [](D& d)
       { d.send(nameless(limit(A, Side::SELL, 100, 10))); },
       A,
       {canceledAs(REQUEST, {A, A}, 10)}},
      {"a waiting stop", [](D& d)
       { d.send(stop(A, 5)); },
       A,
       {canceledAs(REQUEST, {A, A}, 5)}},
      {"a waiting stop without a name",
       [](D& d)
       { d.send(nameless(stop(A, 5))); },
       A,
       {canceledAs(REQUEST, {A, A}, 5)}},
      {"renamed, by its name", rename, B, {canceledAs(REQUEST, renamed, 9)}},
      {"renamed, by its first number", rename, A, {canceledAs(REQUEST, renamed, 9)}},
      {"held whole as a maker, by its name", maker, B, makerBack},
      {"held whole as a maker, by its first number", maker, A, makerBack},
      {"held whole as a taker, by its name", taker, B, takerBack},
      {"held whole as a taker, by its first number", taker, A, takerBack},
      {"held in part",
       [](D& d)
       {
         d.send(lastLook(A, Side::SELL, 100, 10));
         d.replace(A, B, 100, 9);
         d.enter(2, Side::BUY, 100, 4, OTHER);
       },
       B,
       {replaced(renamed, NO_NAME, 9, 100), accepted({2, 2, OTHER}, 4, 100), unheld({2, 2, OTHER}, 4),
        canceledAs(REQUEST, renamed, 9)}},
      {"held in part as a taker",
       [](D& d)
       {
         d.send(lastLook(2, Side::BUY, 99, 4, OTHER));
         d.enter(A, Side::SELL, 100, 10);
         d.replace(A, B, 99, 9);
       },
       B,
       {replaced({2, 2, OTHER}, NO_NAME, 4, 99), replaced(renamed, NO_NAME, 9, 99), unheld(renamed, 4),
        canceledAs(REQUEST, renamed, 9)}},
  };
}

TYPED_TEST(VenueRequestNames, TheReportOfACancelNamesTheRequestIn11AndTheOrderIn41)
{
  for (const auto& [how, before, orig, told] : wanted<TypeParam>())
  {
    SCOPED_TRACE(how);
    Desk<TypeParam> d;
    before(d);
    EXPECT_EQ(d.cancel(orig), told);
    EXPECT_EQ(d.open(), 0);
    EXPECT_EQ(d.holds(), 0u);
    EXPECT_EQ(d.cancel(orig), (Reports{noCancel({orig, REQUEST}, orig, RejectReason::UnknownOrder)}));
  }
}

TYPED_TEST(VenueRequestNames, ARefusedCancelNamesTheRequestIn11AndTheOrderAsTheRequestDidIn41)
{
  Desk<TypeParam> d;
  d.enter(A, Side::SELL, 100, 10);
  d.replace(A, B, 100, 9);
  const auto refused = [&](const Order& o, uint64_t orig, RejectReason why, const char* symbol = "1")
  {
    const uint64_t state = d.engine.stateHash();
    EXPECT_EQ(d.fix(cancelRequest(orig, o.account, CALLED_REQUEST, symbol)),
              (Reports{noCancel(o, orig, why)}));
    // One that brings no name of its own is called what it called the order.
    for (const Fields& name : {UNNAMED, called(orig)})
    {
      EXPECT_EQ(d.fix(cancelRequest(orig, o.account, name, symbol)),
                (Reports{noCancel({o.id, orig, o.account}, orig, why)}));
    }
    EXPECT_EQ(d.engine.stateHash(), state);
  };
  refused({77, REQUEST}, 77, RejectReason::UnknownOrder);
  refused({A, REQUEST, OTHER}, A, RejectReason::NotOrderOwner);
  refused({B, REQUEST, OTHER}, B, RejectReason::UnknownOrder);
  for (const uint64_t orig : {A, B})
  {
    refused({A, REQUEST}, orig, RejectReason::UnknownSymbol, "2");
  }

  SetAdmissionProfile p;
  p.symbol = SYM;
  p.account = OWNER;
  p.profile.deny = DenyCancel;
  d.send(p);
  for (const uint64_t orig : {A, B})
  {
    refused({A, REQUEST}, orig, RejectReason::CancelNotPermitted);
  }
  EXPECT_EQ(d.open(), 9);
}

TYPED_TEST(VenueRequestNames, ARefusalSaysIn102WhetherTheOrderIsUnknownOrTheNameTaken)
{
  Desk<TypeParam> d;
  d.enter(A, Side::SELL, 100, 10);
  d.enter(2, Side::SELL, 101, 10);
  d.enter(Z, Side::SELL, 102, 10, OTHER);
  d.replace(A, Z, 100, 9);
  const auto code = [&](const Fields& request)
  {
    d.fix(request);
    auto tags = parse(FixCodec::encode(SymbolScales{}, d.events.back()));
    return tags[35] + " 434=" + tags[434] + " 102=" + tags[102] + " " + tags[58];
  };
  EXPECT_EQ(code(cancelRequest(77, OWNER)), "9 434=1 102=1 UnknownOrder");
  EXPECT_EQ(code(cancelRequest(Z, NOBODY)), "9 434=1 102=6 DuplicateClientOrderId");
  EXPECT_EQ(code(cancelRequest(Z, TAKER)), "9 434=1 102=99 NotOrderOwner");
  for (const uint64_t account : {OWNER, NOBODY})
  {
    EXPECT_EQ(code(cancelRequest(Z, account, CALLED_REQUEST, "2")), "9 434=1 102=99 UnknownSymbol");
  }
  EXPECT_EQ(code(replaceRequest(77, C, 100, 8, OWNER)), "9 434=2 102=1 UnknownOrder");
  EXPECT_EQ(code(replaceRequest(Z, C, 100, 8, NOBODY)), "9 434=2 102=6 DuplicateClientOrderId");
  EXPECT_EQ(code(replaceRequest(Z, 2, 100, 8, OWNER)), "9 434=2 102=6 DuplicateClientOrderId");
  EXPECT_EQ(code(replaceRequest(Z, C, 100, 8, TAKER)), "9 434=2 102=99 NotOrderOwner");
  EXPECT_EQ(code(replaceRequest(Z, C, 100.001, 8, OWNER)), "9 434=2 102=99 TickSizeViolation");
}

TEST(VenueRequestNamesCodec, EveryOtherReasonOfARefusalIs99In102)
{
  for (const bool replace : {false, true})
  {
    for (int i = 0; i <= UINT8_MAX; ++i)
    {
      const auto why = static_cast<RejectReason>(i);
      const char* code = why == RejectReason::UnknownOrder             ? "1"
                         : why == RejectReason::DuplicateClientOrderId ? "6"
                                                                       : "99";
      EXPECT_EQ(parse(FixCodec::encode(SymbolScales{}, CancelRejected{A, SYM, why, OWNER, replace}))[102], code) << i;
    }
  }
}

// Calling the hold off is all there is to do for such an order: it ends as it
// would have if the maker had refused, and there is nothing left to cancel.
TYPED_TEST(VenueRequestNames, ACancelOfAnOrderThatMayNotRestIsRefusedUnderItsOwnName)
{
  for (const bool market : {false, true})
  {
    SCOPED_TRACE(market ? "market" : "IOC");
    const CancelReason residual =
        market ? CancelReason::MarketResidual : CancelReason::ImmediateOrCancelResidual;
    Desk<TypeParam> d;
    d.send(lastLook(2, Side::SELL, 100, 10, OTHER));
    NewOrder o = limit(A, Side::BUY, 100, 10);
    o.type = market ? OrderType::MARKET : OrderType::LIMIT;
    o.tif = market ? TimeInForce::GTC : TimeInForce::IOC;
    d.send(o);
    ASSERT_EQ(d.holds(), 1u);
    EXPECT_EQ(d.cancel(A),
              (Reports{replaced({2, 2, OTHER}, NO_NAME, 10, 100), canceled({A, A}, 10, 0, residual),
                       unheld({A, A}, 10), noCancel({A, REQUEST}, A, RejectReason::UnknownOrder)}));
    EXPECT_EQ(d.holds(), 0u);
  }
}

TYPED_TEST(VenueRequestNames, ACancelWithoutAUsableNameIsCarriedOutUnderTheNameOfTheOrder)
{
  std::vector<Fields> names{UNNAMED};
  for (const char* bad : {"", "0", "ABC", "12x", "x12", "-1", "+1", " 1", "1.5", "0042",
                          "18446744073709551616", "99999999999999999999"})
  {
    names.push_back({{11, bad}});
  }
  for (const Fields& name : names)
  {
    SCOPED_TRACE(name.empty() ? "left out" : "11=" + name.front().second);
    Desk<TypeParam> d;
    d.enter(A, Side::SELL, 100, 10);
    d.enter(2, Side::SELL, 101, 10);
    d.replace(2, B, 101, 9);
    d.send(stop(3, 5));
    EXPECT_EQ(d.cancel(77, OWNER, name), (Reports{noCancel({77, 77}, 77, RejectReason::UnknownOrder)}));
    EXPECT_EQ(d.cancel(A, OWNER, name), (Reports{canceled({A, A}, 10)}));
    EXPECT_EQ(d.cancel(2, OWNER, name), (Reports{canceled({2, B}, 9)}));
    EXPECT_EQ(d.cancel(3, OWNER, name), (Reports{canceled({3, 3}, 5)}));
  }
  Desk<TypeParam> d;
  d.enter(A, Side::SELL, 100, 10);
  EXPECT_EQ(d.cancel(A, OWNER, called(UINT64_MAX)), (Reports{canceledAs(UINT64_MAX, {A, A}, 10)}));
}

TYPED_TEST(VenueRequestNames, ACancelThatCallsItselfWhatItCallsTheOrderIsAnsweredWithTheBytesItAlwaysWas)
{
  const auto said = [](Desk<TypeParam>& d, uint64_t name)
  {
    d.wire.clear();
    d.cancel(name, OWNER, called(name));
    return d.wire;
  };
  Desk<TypeParam> plain;
  plain.enter(A, Side::SELL, 100, 10);
  plain.enter(3, Side::BUY, 100, 4, TAKER);
  EXPECT_EQ(said(plain, A), "8=FIX.4.4|9=42|35=8|37=1|11=1|55=1|150=4|39=4|151=6|14=4|10=039|");
  EXPECT_EQ(said(plain, A), "8=FIX.4.4|9=53|35=9|37=1|11=1|41=1|39=8|434=1|102=1|58=UnknownOrder|10=226|");
  for (const uint64_t orig : {A, B})
  {
    SCOPED_TRACE("41=" + std::to_string(orig));
    Desk<TypeParam> d;
    d.enter(A, Side::SELL, 100, 10);
    d.replace(A, B, 100, 9);
    EXPECT_EQ(said(d, orig), "8=FIX.4.4|9=45|35=8|37=1|11=1001|55=1|150=4|39=4|151=9|14=0|10=186|");
  }
}

// The order was renamed to B and is called by its number: B is still the name
// of the request.
TYPED_TEST(VenueRequestNames, ARequestCalledWhatTheOrderIsCalledNowIsAnsweredWithBothNames)
{
  Desk<TypeParam> d;
  d.enter(A, Side::SELL, 100, 10);
  d.replace(A, B, 100, 9);
  EXPECT_EQ(d.cancel(A, OWNER, called(B)), (Reports{canceledAs(B, {A, B}, 9)}));
}

TYPED_TEST(VenueRequestNames, TheNameOfARequestIsNoNameOfAnOrder)
{
  constexpr uint64_t NEXT = REQUEST + 1;
  Desk<TypeParam> d;
  d.enter(A, Side::SELL, 100, 10);
  d.enter(2, Side::SELL, 101, 10);
  d.enter(3, Side::SELL, 102, 10);
  const auto namesNothing = [&](uint64_t name)
  {
    const uint64_t state = d.engine.stateHash();
    for (const uint64_t account : {OWNER, NOBODY})
    {
      EXPECT_EQ(d.cancel(name, account, called(NEXT)),
                (Reports{noCancel({name, NEXT, account}, name, RejectReason::UnknownOrder)}));
      EXPECT_EQ(d.replace(name, C, 100, 5, account),
                (Reports{noReplace({name, C, account}, name, RejectReason::UnknownOrder)}));
    }
    EXPECT_EQ(d.engine.stateHash(), state);
  };
  // Of a refused cancel, then of one that was carried out, each time the same.
  EXPECT_EQ(d.fix(cancelRequest(A, OWNER, CALLED_REQUEST, "2")),
            (Reports{noCancel({A, REQUEST}, A, RejectReason::UnknownSymbol)}));
  namesNothing(REQUEST);
  EXPECT_EQ(d.cancel(2), (Reports{canceledAs(REQUEST, {2, 2}, 10)}));
  namesNothing(REQUEST);
  // Not even when it is the number of an order: the one in 41 is meant.
  EXPECT_EQ(d.cancel(3, OWNER, called(A)), (Reports{canceledAs(A, {3, 3}, 10)}));

  EXPECT_EQ(d.replace(A, NO_NAME, 100, 9), (Reports{replaced({A, A}, NO_NAME, 9, 100)}));
  EXPECT_EQ(d.enter(REQUEST, Side::SELL, 105, 1), (Reports{accepted({REQUEST, REQUEST}, 1, 105)}));
  EXPECT_EQ(d.replace(A, NEXT, 100, 8), (Reports{replaced({A, NEXT}, A, 8, 100)}));
  EXPECT_EQ(d.cancel(NEXT), (Reports{canceledAs(REQUEST, {A, NEXT}, 8)}));
  EXPECT_EQ(d.open(REQUEST), 1);
}

// ---- an order nobody asked to cancel ----------------------------------------

template <class Book>
struct Taken
{
  const char* how;
  Steps<Book> place;
  std::function<Reports(Desk<Book>&)> end;
  std::function<Reports(const Order&)> told;
  uint64_t name{A};
  bool renames{true};
};

template <class Book>
std::vector<Taken<Book>> takenOff()
{
  using D = Desk<Book>;
  const auto order = [](const std::function<void(NewOrder&)>& more)
  {
    return [more](D& d)
    {
      NewOrder o = limit(A, Side::SELL, 100, 10);
      more(o);
      d.send(o);
    };
  };
  const auto plain = order([](NewOrder&) {});
  const auto because = [](CancelReason why, double leaves = 9)
  { return [=](const Order& o)
    { return Reports{canceled(o, leaves, 0, why)}; }; };
  const auto massCancel = [](D& d)
  { return d.send(MassCancel{OWNER, SYM, {}}); };
  // The connection the order came through, and what its end is to the engine.
  constexpr uint32_t CONNECTION = 7;
  const auto disconnect = [](D& d)
  { return d.send(MassCancel{OWNER, SYM, CONNECTION}); };
  const auto quote = [](D& d, double size, uint64_t name)
  {
    Quote q;
    q.bidId = 2;
    q.askId = A;
    q.symbol = SYM;
    q.askPrice = px(100);
    q.askQty = qty(size);
    q.accountId = OWNER;
    q.clientOrderId = name;
    return d.send(q);
  };
  return {
      {"a mass cancel", plain, massCancel, because(CancelReason::UserRequested)},
      {"a mass cancel of a stop", [](D& d)
       { d.send(stop(A, 5)); }, massCancel,
       because(CancelReason::UserRequested, 5), A, false},
      {"the venue pulled the book", plain,
       [](D& d)
       { return d.send(AdminCmd{SYM, AdminAction::HaltAndCancelAll, {}}); },
       because(CancelReason::VenueHalt)},
      {"expiry",
       order(
           [](NewOrder& o)
           {
             o.tif = TimeInForce::GTD;
             o.expiryNs = SeqNanos::fromRaw(1000);
           }),
       [](D& d)
       { return d.wait(1000); }, because(CancelReason::Expired)},
      {"the other order of its group traded",
       [](D& d)
       {
         for (const auto& [id, price] : {std::pair{A, 100.0}, std::pair{uint64_t{2}, 99.0}})
         {
           NewOrder o = limit(id, Side::SELL, price, 10);
           o.ocoGroup = 5;
           d.send(o);
         }
       },
       [](D& d)
       { return d.enter(3, Side::BUY, 99, 10, TAKER); },
       [](const Order& o)
       {
         return Reports{traded({2, 2}, 10, 0, 10), traded({3, 3, TAKER}, 10, 0, 10),
                        canceled(o, 9, 0, CancelReason::OcoTriggered)};
       }},
      {"self-trade prevention", plain,
       [](D& d)
       {
         NewOrder o = limit(3, Side::BUY, 100, 5);
         o.stp = STPMode::CancelOldest;
         return d.send(o);
       },
       [](const Order& o)
       { return Reports{canceled(o, 9, 0, CancelReason::SelfTradePrevention), accepted({3, 3}, 5, 100)}; }},
      {"a lost connection", order([](NewOrder& o)
                                  { o.session = CONNECTION; }),
       disconnect, because(CancelReason::UserRequested)},
      {"a new quote in its place", [=](D& d)
       { quote(d, 10, 300); }, [=](D& d)
       { return quote(d, 0, 301); },
       because(CancelReason::UserRequested), 300},
  };
}

TYPED_TEST(VenueRequestNames, AnOrderNobodyAskedToCancelIsNamedIn11Alone)
{
  for (const auto& [how, place, end, told, name, renames] : takenOff<TypeParam>())
  {
    for (const bool renamed : {false, true})
    {
      if (renamed && !renames)
      {
        continue;
      }
      SCOPED_TRACE(std::string(how) + (renamed ? ", renamed" : ""));
      Desk<TypeParam> d;
      place(d);
      if (renames)
      {
        d.replace(A, renamed ? B : NO_NAME, 100, 9);
      }
      // A request that came to nothing leaves nothing of its name behind.
      d.fix(cancelRequest(A, OWNER, CALLED_REQUEST, "2"));
      d.cancel(A, OTHER);
      EXPECT_EQ(end(d), told({A, renamed ? B : name}));
      EXPECT_EQ(d.open(), 0);
    }
  }
}

// ---- a replace that ends the order ------------------------------------------

TYPED_TEST(VenueRequestNames, AReplaceThatLeavesNothingToWorkIsReportedAsACancelAskedForUnderItsName)
{
  for (const double whole : {4.0, 3.0})
  {
    for (const uint64_t account : {OWNER, NOBODY})
    {
      const auto ends = [&](bool renamed, uint64_t orig, uint64_t name, const std::string& told)
      {
        SCOPED_TRACE(num(whole) + ", from " + std::to_string(account) + ", 41=" + std::to_string(orig) +
                     ", 11=" + std::to_string(name));
        Desk<TypeParam> d;
        d.enter(A, Side::SELL, 100, 10);
        if (renamed)
        {
          d.replace(A, B, 100, 9);
        }
        d.enter(3, Side::BUY, 100, 4, TAKER);
        EXPECT_EQ(d.replace(orig, name, 100, whole, account), (Reports{told}));
        EXPECT_EQ(d.open(), 0);
      };
      const bool own = account == OWNER;
      const Order first{A, A}, second{A, B};
      ends(false, A, B, own ? canceledAs(B, first, 6, 4) : canceled(first, 6, 4));
      ends(false, A, A, canceled(first, 6, 4));
      ends(false, A, NO_NAME, canceled(first, 6, 4));
      ends(true, B, C, own ? canceledAs(C, second, 5, 4) : canceled(second, 5, 4));
      ends(true, A, C, own ? canceledAs(C, second, 5, 4) : canceled(second, 5, 4));
      ends(true, A, B, own ? canceledAs(B, second, 5, 4) : canceled(second, 5, 4));
      ends(true, A, A, canceled(second, 5, 4));
      ends(true, B, B, canceled(second, 5, 4));
      ends(true, B, NO_NAME, canceled(second, 5, 4));
    }
  }
  Desk<TypeParam> nobodys;
  nobodys.enter(A, Side::SELL, 100, 10, NOBODY);
  nobodys.enter(3, Side::BUY, 100, 4, TAKER);
  EXPECT_EQ(nobodys.replace(A, B, 100, 4, NOBODY), (Reports{canceledAs(B, {A, A, NOBODY}, 6, 4)}));

  Desk<TypeParam> held;
  held.send(lastLook(2, Side::BUY, 99, 6, OTHER));
  held.enter(A, Side::SELL, 100, 10);
  held.enter(3, Side::BUY, 100, 4, TAKER);
  held.replace(A, B, 99, 10);
  ASSERT_EQ(held.open(), 0);
  EXPECT_EQ(held.replace(B, C, 99, 4).back(), canceledAs(C, {A, B}, 6, 4));
}

// ---- a request that carries no account --------------------------------------

// The order goes by B and is the owner's. What a hold gives back comes first.
template <class Book>
struct Standing
{
  const char* how;
  Steps<Book> before;
  Reports back;
};

template <class Book>
std::vector<Standing<Book>> standing()
{
  using D = Desk<Book>;
  return {
      {"resting",
       [](D& d)
       {
         d.enter(A, Side::SELL, 100, 10);
         d.replace(A, B, 99, 10);
       },
       {}},
      {"held whole as a maker",
       [](D& d)
       {
         d.send(lastLook(A, Side::SELL, 100, 10));
         d.replace(A, B, 99, 10);
         d.enter(2, Side::BUY, 99, 10, OTHER);
       },
       {replaced({A, B}, NO_NAME, 10, 99), accepted({2, 2, OTHER}, 10, 99), unheld({2, 2, OTHER}, 10)}},
      {"held whole as a taker",
       [](D& d)
       {
         d.send(lastLook(2, Side::BUY, 99, 10, OTHER));
         d.enter(A, Side::SELL, 100, 10);
         d.replace(A, B, 99, 10);
       },
       {replaced({2, 2, OTHER}, NO_NAME, 10, 99), accepted({A, B}, 10, 99), unheld({A, B}, 10)}},
  };
}

TYPED_TEST(VenueRequestNames, ARequestWithoutAnAccountFindsAnOrderByTheNameItsOwnerGaveIt)
{
  for (const auto& [how, before, back] : standing<TypeParam>())
  {
    for (const uint64_t orig : {B, A})
    {
      SCOPED_TRACE(std::string(how) + ", 41=" + std::to_string(orig));
      {
        Desk<TypeParam> d;
        before(d);
        Reports all = back;
        all.push_back(replaced({A, C}, B, 8, 99));
        EXPECT_EQ(d.replace(orig, C, 99, 8, NOBODY), all);
        EXPECT_EQ(d.cancel(C, NOBODY), (Reports{canceled({A, C}, 8)}));
      }
      {
        Desk<TypeParam> d;
        before(d);
        Reports all = back;
        all.push_back(canceled({A, B}, 10));
        EXPECT_EQ(d.cancel(orig, NOBODY), all);
        EXPECT_EQ(d.open(), 0);
      }
    }
  }
}

// The report goes to the owner, to whom the name of somebody else's request
// means nothing.
TYPED_TEST(VenueRequestNames, OnlyTheOwnerIsToldTheNameOfTheRequest)
{
  Desk<TypeParam> d;
  d.enter(A, Side::SELL, 100, 10);
  d.send(stop(2, 5));
  EXPECT_EQ(d.cancel(A, NOBODY), (Reports{canceled({A, A}, 10)}));
  EXPECT_EQ(d.cancel(2, NOBODY), (Reports{canceled({2, 2}, 5)}));

  d.enter(3, Side::SELL, 100, 10, NOBODY);
  d.send(stop(4, 5, NOBODY));
  d.replace(3, B, 100, 9, NOBODY);
  EXPECT_EQ(d.cancel(B, NOBODY), (Reports{canceledAs(REQUEST, {3, B, NOBODY}, 9)}));
  EXPECT_EQ(d.cancel(4, NOBODY), (Reports{canceledAs(REQUEST, {4, 4, NOBODY}, 5)}));
}

TYPED_TEST(VenueRequestNames, ARequestWithoutAnAccountDoesNotCallTwoOrdersTheSame)
{
  Desk<TypeParam> d;
  d.enter(1, Side::SELL, 100, 10, OWNER);
  d.enter(2, Side::SELL, 101, 10, OTHER);
  const uint64_t state = d.engine.stateHash();
  EXPECT_EQ(d.replace(1, 2, 100, 9, NOBODY),
            (Reports{noReplace({1, 2}, 1, RejectReason::DuplicateClientOrderId)}));
  EXPECT_EQ(d.engine.stateHash(), state);

  EXPECT_EQ(d.replace(1, 3, 100, 9, NOBODY), (Reports{replaced({1, 3}, 1, 9, 100)}));
  EXPECT_EQ(d.cancel(2, NOBODY), (Reports{canceled({2, 2, OTHER}, 10)}));
  EXPECT_EQ(d.open(1), 9);
  EXPECT_EQ(d.replace(3, NO_NAME, 100, 8, NOBODY), (Reports{replaced({1, 3}, NO_NAME, 8, 100)}));
  EXPECT_EQ(d.cancel(3, NOBODY), (Reports{canceled({1, 3}, 8)}));
}

// Orders of another account that go by the name Z.
template <class Book>
struct Called
{
  const char* how;
  Steps<Book> before;
  Order order;
  double open;
};

template <class Book>
std::vector<Called<Book>> calledZ()
{
  using D = Desk<Book>;
  return {
      {"the name of a resting order",
       [](D& d)
       {
         d.enter(30, Side::SELL, 120, 10, OTHER);
         d.replace(30, Z, 120, 9, OTHER);
       },
       {30, Z, OTHER},
       9},
      {"the name of an order held whole",
       [](D& d)
       {
         d.send(lastLook(31, Side::BUY, 90, 5, TAKER));
         d.enter(30, Side::SELL, 120, 5, OTHER);
         d.replace(30, Z, 90, 5, OTHER);
       },
       {30, Z, OTHER},
       5},
      {"the number of a resting order",
       [](D& d)
       { d.enter(Z, Side::SELL, 120, 10, OTHER); },
       {Z, Z, OTHER},
       10},
      {"the number of a waiting stop", [](D& d)
       { d.send(stop(Z, 5, OTHER)); },
       {Z, Z, OTHER},
       5},
      {"the number of a taker held whole",
       [](D& d)
       {
         d.send(lastLook(31, Side::SELL, 110, 5, TAKER));
         d.enter(Z, Side::BUY, 110, 5, OTHER);
       },
       {Z, Z, OTHER},
       5},
      {"the number of a maker held whole",
       [](D& d)
       {
         d.send(lastLook(Z, Side::SELL, 110, 5, OTHER));
         d.enter(31, Side::BUY, 110, 5, TAKER);
       },
       {Z, Z, OTHER},
       5},
  };
}

TYPED_TEST(VenueRequestNames, ARequestWithoutAnAccountDoesNotGiveANameAWorkingOrderGoesBy)
{
  for (const auto& [how, before, theirs, left] : calledZ<TypeParam>())
  {
    SCOPED_TRACE(how);
    Desk<TypeParam> d;
    before(d);
    d.enter(A, Side::SELL, 100, 10);
    const uint64_t state = d.engine.stateHash();
    for (const double price : {100.0, 101.0})
    {
      EXPECT_EQ(d.replace(A, Z, price, 9, NOBODY),
                (Reports{noReplace({A, Z}, A, RejectReason::DuplicateClientOrderId)}));
    }
    EXPECT_EQ(d.engine.stateHash(), state);

    // Once that order is gone the name is free, unlike one its own account used.
    d.cancel(Z, OTHER);
    d.enter(5, Side::SELL, 130, 1);
    d.cancel(5);
    EXPECT_EQ(d.replace(A, 5, 100, 9, NOBODY),
              (Reports{noReplace({A, 5}, A, RejectReason::DuplicateClientOrderId)}));
    EXPECT_EQ(d.replace(A, Z, 100, 9, NOBODY), (Reports{replaced({A, Z}, A, 9, 100)}));
    EXPECT_EQ(d.cancel(Z, NOBODY), (Reports{canceled({A, Z}, 9)}));
  }
}

TYPED_TEST(VenueRequestNames, ANameOfSeveralOrdersIsRefusedUntilTheRequestNamesTheAccount)
{
  for (const auto& [how, before, theirs, left] : calledZ<TypeParam>())
  {
    SCOPED_TRACE(how);
    const auto open = [&](Desk<TypeParam>& d)
    {
      before(d);
      // 4 of the order's 10 are held.
      d.send(lastLook(A, Side::SELL, 100, 11));
      d.replace(A, Z, 100, 10);
      d.enter(3, Side::BUY, 100, 4, TAKER);
      ASSERT_EQ(d.open(), 6);
    };
    Desk<TypeParam> d;
    ASSERT_NO_FATAL_FAILURE(open(d));
    const uint64_t state = d.engine.stateHash();
    const size_t holds = d.holds();
    EXPECT_EQ(d.cancel(Z, NOBODY),
              (Reports{noCancel({Z, REQUEST, NOBODY}, Z, RejectReason::DuplicateClientOrderId)}));
    EXPECT_EQ(d.cancel(Z, NOBODY, UNNAMED),
              (Reports{noCancel({Z, Z, NOBODY}, Z, RejectReason::DuplicateClientOrderId)}));
    for (const uint64_t name : {C, NO_NAME})
    {
      EXPECT_EQ(d.replace(Z, name, 100, 5, NOBODY),
                (Reports{noReplace({Z, name == NO_NAME ? Z : C, NOBODY}, Z,
                                   RejectReason::DuplicateClientOrderId)}));
    }
    EXPECT_EQ(d.engine.stateHash(), state);
    EXPECT_EQ(d.holds(), holds);
    EXPECT_EQ(d.open(), 6);

    EXPECT_EQ(d.replace(Z, C, 100, 8).back(), replaced({A, C}, Z, 8, 100));
    EXPECT_EQ(d.cancel(Z, NOBODY).back(), canceled(theirs, left));

    Desk<TypeParam> other;
    ASSERT_NO_FATAL_FAILURE(open(other));
    EXPECT_EQ(other.cancel(Z, OTHER).back(), canceledAs(REQUEST, theirs, left));
    EXPECT_EQ(other.open(), 6);
    EXPECT_EQ(other.cancel(Z, NOBODY).back(), canceled({A, Z}, 10));

    // The number no other order goes by does without the account too.
    Desk<TypeParam> numbered;
    ASSERT_NO_FATAL_FAILURE(open(numbered));
    EXPECT_EQ(numbered.replace(A, NO_NAME, 100, 9, NOBODY).back(), replaced({A, Z}, NO_NAME, 9, 100));
    EXPECT_EQ(numbered.cancel(A, NOBODY), (Reports{canceled({A, Z}, 9)}));
  }
}

TYPED_TEST(VenueRequestNames, ANameAndANumberOfOneAccountAreSeveralOrdersToo)
{
  Desk<TypeParam> d;
  d.enter(A, Side::SELL, 100, 10);
  d.replace(A, Z, 100, 9);
  d.send(nameless(limit(Z, Side::SELL, 101, 10)));
  EXPECT_EQ(d.cancel(Z, NOBODY),
            (Reports{noCancel({Z, REQUEST, NOBODY}, Z, RejectReason::DuplicateClientOrderId)}));
  EXPECT_EQ(d.open() + d.open(Z), 19);
  EXPECT_EQ(d.cancel(Z), (Reports{canceledAs(REQUEST, {A, Z}, 9)}));
  EXPECT_EQ(d.cancel(Z, NOBODY), (Reports{canceled({Z, NO_NAME}, 10)}));
}

TYPED_TEST(VenueRequestNames, ARequestWithoutAnAccountMeansTheOrdersOfNoAccountFirst)
{
  Desk<TypeParam> d;
  // 60 is the name of an order of no account, the name of an order of the owner
  // and the number of a third.
  d.enter(5, Side::SELL, 100, 10, NOBODY);
  d.replace(5, 60, 100, 9, NOBODY);
  d.enter(A, Side::SELL, 101, 10);
  d.replace(A, 60, 101, 9);
  d.enter(60, Side::SELL, 102, 10, OTHER);
  d.enter(61, Side::SELL, 104, 10, OTHER);
  EXPECT_EQ(d.replace(5, 61, 100, 8, NOBODY),
            (Reports{noReplace({5, 61, NOBODY}, 5, RejectReason::DuplicateClientOrderId)}));
  EXPECT_EQ(d.replace(60, NO_NAME, 100, 8, NOBODY), (Reports{replaced({5, 60, NOBODY}, NO_NAME, 8, 100)}));
  EXPECT_EQ(d.cancel(60, NOBODY), (Reports{canceledAs(REQUEST, {5, 60, NOBODY}, 8)}));
  EXPECT_EQ(d.cancel(60, NOBODY),
            (Reports{noCancel({60, REQUEST, NOBODY}, 60, RejectReason::DuplicateClientOrderId)}));

  // 70 is the number of an order of no account and the name of one of the owner.
  for (const bool waits : {false, true})
  {
    SCOPED_TRACE(waits ? "a stop" : "a resting order");
    const uint64_t name = waits ? 71 : 70;
    d.send(waits ? stop(name, 5, NOBODY) : limit(name, Side::SELL, 103, 5, NOBODY));
    d.replace(A, name, 101, 9);
    EXPECT_EQ(d.cancel(name, NOBODY), (Reports{canceledAs(REQUEST, {name, name, NOBODY}, 5)}));
    EXPECT_EQ(d.cancel(name, OTHER),
              (Reports{noCancel({name, REQUEST, OTHER}, name, RejectReason::UnknownOrder)}));
    EXPECT_EQ(d.open(), 9);
  }
}

TYPED_TEST(VenueRequestNames, ASessionWithAnAccountSeesOnlyItsOwnNames)
{
  Desk<TypeParam> d;
  d.enter(A, Side::SELL, 100, 10);
  d.replace(A, B, 100, 9);
  d.enter(Z, Side::SELL, 101, 10, OTHER);
  d.replace(Z, B, 101, 9, OTHER);
  const uint64_t state = d.engine.stateHash();
  EXPECT_EQ(d.cancel(B, TAKER), (Reports{noCancel({B, REQUEST, TAKER}, B, RejectReason::UnknownOrder)}));
  EXPECT_EQ(d.replace(B, C, 100, 5, TAKER),
            (Reports{noReplace({B, C, TAKER}, B, RejectReason::UnknownOrder)}));
  EXPECT_EQ(d.engine.stateHash(), state);
  EXPECT_EQ(d.replace(B, Z, 100, 8), (Reports{replaced({A, Z}, B, 8, 100)}));
  EXPECT_EQ(d.cancel(B, OTHER), (Reports{canceledAs(REQUEST, {Z, B, OTHER}, 9)}));
  EXPECT_EQ(d.cancel(Z), (Reports{canceledAs(REQUEST, {A, Z}, 8)}));
}

// ---- a restart --------------------------------------------------------------

// What the clients read after `before` may not tell a venue that went on from
// one that came back from a snapshot or from its journal.
template <class Book>
void withARestartBetween(const Steps<Book>& before, const Steps<Book>& after)
{
  Desk<Book> live, restored(true), replayed(true);
  before(live);
  for (const auto& [ts, c] : live.snapshot())
  {
    EXPECT_TRUE(restored.engine.applySnapshotRecord(c, ts));
  }
  restored.now = live.now;
  for (const auto& [ts, c] : live.journal())
  {
    replayed.now = ts;
    replayed.send(c);
  }
  EXPECT_EQ(replayed.wire, live.wire);

  live.wire.clear();
  after(live);
  EXPECT_FALSE(live.wire.empty());
  for (Desk<Book>* d : {&restored, &replayed})
  {
    SCOPED_TRACE(d == &restored ? "restored from a snapshot" : "replayed from the journal");
    d->wire.clear();
    after(*d);
    EXPECT_EQ(d->wire, live.wire);
    EXPECT_EQ(d->engine.stateHash(), live.engine.stateHash());
  }
}

TYPED_TEST(VenueRequestNames, ARestartDoesNotChangeWhatACancelIsTold)
{
  for (const auto& [how, before, orig, told] : wanted<TypeParam>())
  {
    SCOPED_TRACE(how);
    withARestartBetween<TypeParam>(
        before,
        [&](Desk<TypeParam>& d)
        {
          EXPECT_EQ(d.cancel(orig), told);
          EXPECT_EQ(d.cancel(orig), (Reports{noCancel({orig, REQUEST}, orig, RejectReason::UnknownOrder)}));
        });
  }
}

TYPED_TEST(VenueRequestNames, ARestartDoesNotChangeWhichOrderARequestWithoutAnAccountMeans)
{
  for (const auto& [how, before, theirs, left] : calledZ<TypeParam>())
  {
    SCOPED_TRACE(how);
    withARestartBetween<TypeParam>(
        [&](Desk<TypeParam>& d)
        {
          before(d);
          d.enter(A, Side::SELL, 100, 10);
          d.replace(A, Z, 100, 9);
          d.enter(5, Side::SELL, 101, 10);
          d.replace(5, 6, 101, 9, NOBODY);
        },
        [&](Desk<TypeParam>& d)
        {
          EXPECT_EQ(d.replace(5, Z, 101, 8, NOBODY),
                    (Reports{noReplace({5, Z}, 5, RejectReason::DuplicateClientOrderId)}));
          EXPECT_EQ(d.cancel(6, NOBODY), (Reports{canceled({5, 6}, 9)}));
          EXPECT_EQ(d.cancel(Z, NOBODY),
                    (Reports{noCancel({Z, REQUEST, NOBODY}, Z, RejectReason::DuplicateClientOrderId)}));
          EXPECT_EQ(d.cancel(Z), (Reports{canceledAs(REQUEST, {A, Z}, 9)}));
          EXPECT_EQ(d.cancel(Z, NOBODY).back(), canceled(theirs, left));
        });
  }
}

TYPED_TEST(VenueRequestNames, AJournalGivesTheNamesOfTheRequestsBack)
{
  withARestartBetween<TypeParam>(
      [](Desk<TypeParam>& d)
      {
        d.enter(A, Side::SELL, 100, 10);
        d.enter(2, Side::SELL, 101, 10);
        d.replace(2, B, 101, 9);
        d.cancel(A);
        d.cancel(77);
        d.cancel(B, OWNER, called(UINT64_MAX));
        for (const char* answer :
             {"|37=1|11=900000|41=1|", "|37=77|11=900000|41=77|", "|37=2|11=18446744073709551615|41=1001|"})
        {
          EXPECT_NE(d.wire.find(answer), std::string::npos) << answer;
        }
      },
      [](Desk<TypeParam>& d)
      { d.enter(3, Side::SELL, 100, 1); });
}

// ---- the slice a maker still decides on -------------------------------------

// The replace ended A: 4 are held and self-trade prevention took the other 6.
template <class Book>
void holdTheLastOfIt(Desk<Book>& d)
{
  d.send(lastLook(2, Side::BUY, 99, 4, OTHER));
  d.enter(3, Side::BUY, 99, 5);
  NewOrder o = limit(A, Side::SELL, 100, 10);
  o.stp = STPMode::CancelNewest;
  d.send(o);
  EXPECT_EQ(d.replace(A, B, 99, 10).back(), canceled({A, B}, 6, 0, CancelReason::SelfTradePrevention));
  EXPECT_EQ(d.holds(), 1u);
  EXPECT_EQ(d.open(), 0);
}

TYPED_TEST(VenueRequestNames, TheOwnerCallsOffTheHeldSliceByTheNameOfTheOrderThatIsGone)
{
  for (const uint64_t orig : {B, A})
  {
    SCOPED_TRACE("41=" + std::to_string(orig));
    withARestartBetween<TypeParam>(
        holdTheLastOfIt<TypeParam>,
        [&](Desk<TypeParam>& d)
        {
          EXPECT_TRUE(d.ledger.reserved(OWNER, BASE) == amountOf(qty(4)));
          EXPECT_EQ(d.cancel(orig),
                    (Reports{replaced({2, 2, OTHER}, NO_NAME, 4, 99),
                             canceled({A, B}, 4, 0, CancelReason::ImmediateOrCancelResidual),
                             unheld({A, B}, 4), noCancel({A, REQUEST}, orig, RejectReason::UnknownOrder)}));
          EXPECT_EQ(d.holds(), 0u);
          EXPECT_TRUE(d.ledger.reserved(OWNER, BASE) == 0);
        });
  }
}

TYPED_TEST(VenueRequestNames, TheNameOfAnOrderIsTakenUntilTheMakerHasAnsweredForTheLastOfIt)
{
  for (const bool accept : {true, false})
  {
    for (const bool byReplace : {true, false})
    {
      SCOPED_TRACE(std::string(accept ? "taken" : "refused") + (byReplace ? ", a replace" : ", a new order"));
      SymbolConfig c = cfg();
      c.clOrdIdWindowNs = 1000;
      Desk<TypeParam> d(false, c);
      holdTheLastOfIt(d);
      d.enter(60, Side::SELL, 130, 2);
      // Only the hold keeps the name now: the window it was used in is over, and
      // so is the next one.
      for (const uint64_t name : {901, 902})
      {
        d.now += 2000;
        d.enter(name, Side::SELL, 130, 1);
      }
      EXPECT_EQ(d.replace(60, B, 130, 1),
                (Reports{noReplace({60, B}, 60, RejectReason::DuplicateClientOrderId)}));
      EXPECT_EQ(d.enter(B, Side::SELL, 130, 1),
                (Reports{rejected({B, B}, RejectReason::DuplicateClientOrderId)}));
      ASSERT_EQ(d.holds(), 1u);

      d.decide(accept);
      ASSERT_EQ(d.holds(), 0u);
      if (byReplace)
      {
        EXPECT_EQ(d.replace(60, B, 130, 1), (Reports{replaced({60, B}, 60, 1, 130)}));
      }
      else
      {
        EXPECT_EQ(d.enter(B, Side::SELL, 130, 1), (Reports{accepted({B, B}, 1, 130)}));
      }
    }
  }
}

// ---- a resend ---------------------------------------------------------------

TYPED_TEST(VenueRequestNames, AResentAnswerNamesTheRequestAndTheOrderAsTheFirstOneDid)
{
  Desk<TypeParam> d;
  FixSessionHost host{SymbolScales{}};
  SessionRegistry registry;
  std::vector<std::map<int, std::string>> read;
  const auto writer = registry.attach(
      OWNER,
      [&](const OutboundEvent& e, uint64_t seq, int64_t ts, std::vector<uint8_t>& out)
      {
        const std::string m = FixCodec::encode(SymbolScales{}, e, seq, "VENUE", "CLIENT", FixSession::sendingTime(ts));
        out.assign(m.begin(), m.end());
        return !m.empty();
      },
      [&](const uint8_t* p, size_t n)
      {
        read.push_back(parse(std::string(reinterpret_cast<const char*>(p), n)));
        return true;
      },
      [] {});
  FixConnection session(host, registry, OWNER, writer, 1);
  uint64_t seq = 0;
  const auto say = [&](Fields f)
  {
    f.insert(f.begin() + 1, {{34, std::to_string(++seq)}, {49, "CLIENT"}, {56, "VENUE"}});
    const std::string msg = message(f);
    if (session.onFrame(msg, 1) == FixConnection::Verdict::App)
    {
      d.send(*FixCodec::decode(SymbolScales{}, msg));
      for (const auto& e : d.events)
      {
        registry.route(e);
      }
    }
  };
  say({{35, "A"}, {108, "30"}});
  d.enter(A, Side::SELL, 100, 10);
  d.enter(2, Side::SELL, 101, 10);
  d.enter(3, Side::BUY, 100, 4, TAKER);
  say(cancelRequest(77, OWNER));
  say(replaceRequest(A, B, 100, 4, OWNER));
  say(cancelRequest(2, OWNER));
  say(cancelRequest(2, OWNER, called(2)));
  say({{35, "2"}, {7, "2"}, {16, "0"}});
  writer->stop();  // everything queued has been written

  ASSERT_EQ(read.size(), 9u);
  const auto names = [&](size_t at)
  { return read[at][35] + " 11=" + read[at][11] + " 41=" + read[at][41]; };
  EXPECT_EQ(names(1), "9 11=900000 41=77");
  EXPECT_EQ(names(2), "8 11=1001 41=1");
  EXPECT_EQ(names(3), "8 11=900000 41=2");
  EXPECT_EQ(names(4), "9 11=2 41=2");
  for (size_t i = 1; i <= 4; ++i)
  {
    auto again = read[i + 4];
    EXPECT_EQ(again[43], "Y");
    // The marks of a resend, and the length and the sum that count them.
    for (const int tag : {9, 10, 43, 52, 122})
    {
      again.erase(tag);
      read[i].erase(tag);
    }
    EXPECT_EQ(again, read[i]);
  }
}

// ---- the digest of the events -----------------------------------------------

TYPED_TEST(VenueRequestNames, OnlyACancelAskedForUnderANameHashesAnew)
{
  const auto hash = [](const Fields& name)
  {
    Desk<TypeParam> d;
    d.enter(A, Side::SELL, 100, 10);
    d.enter(3, Side::BUY, 100, 4, TAKER);
    d.cancel(A, OWNER, name);
    return hashEvent(17, d.events.back());
  };
  constexpr uint64_t ALWAYS = 9564754692541892154ULL;
  EXPECT_EQ(hash(UNNAMED), ALWAYS);
  EXPECT_EQ(hash(called(A)), ALWAYS);
  EXPECT_NE(hash(called(B)), ALWAYS);
  EXPECT_NE(hash(called(B)), hash(called(C)));
}

template <class Event>
bool askedForAs(Event& e, uint64_t name)
{
  if constexpr (requires { e.requestClientOrderId; })
  {
    e.requestClientOrderId = name;
    return true;
  }
  else
  {
    return false;
  }
}

TEST(VenueRequestNamesHash, TheNameOfARequestIsNotTakenForAFilledQuantity)
{
  OrderCanceled filled{A, SYM, CancelReason::UserRequested, OWNER, A, qty(6), Quantity::fromRaw(REQUEST)};
  OrderCanceled asked{A, SYM, CancelReason::UserRequested, OWNER, A, qty(6), {}};
  ASSERT_TRUE(askedForAs(asked, REQUEST));
  EXPECT_NE(hashEvent(17, asked), hashEvent(17, filled));
}

}  // namespace
