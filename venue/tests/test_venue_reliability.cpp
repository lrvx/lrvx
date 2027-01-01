/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */
#include "lrvx-venue/event_hash.h"
#include "lrvx-venue/journal.h"
#include "lrvx-venue/matching_book.h"
#include "lrvx-venue/matching_engine.h"
#include "lrvx-venue/symbol_router.h"
#include "lrvx-venue/workload.h"
#include "support/tmp_path.h"

#include <gtest/gtest.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;
using lrvx::venue::test::tmpPath;

namespace
{
int g_failures = 0;
int g_checks = 0;

void checkImpl(bool ok, const char* expr, const char* file, int line)
{
  ++g_checks;
  if (!ok)
  {
    ++g_failures;
    std::printf("  FAIL %s:%d  %s\n", file, line, expr);
  }
}
#define CHECK(x) checkImpl((x), #x, __FILE__, __LINE__)

SymbolConfig cfgFor(SymbolId id)
{
  SymbolConfig c;
  c.id = id;
  c.tickSize = Price::fromDouble(0.01);
  c.minPrice = Price::fromDouble(50.0);
  c.maxPrice = Price::fromDouble(150.0);
  return c;
}

uint64_t runHash(const std::vector<InboundCommand>& cmds, Journal* journal)
{
  uint64_t h = 1469598103934665603ULL;
  auto sink = [&](const OutboundEvent& e)
  { h = hashEvent(h, e); };
  MatchingEngine<MatchingBook> eng(cfgFor(1), sink);
  for (const auto& c : cmds)
  {
    if (journal)
    {
      journal->append(c);
    }
    eng.submit(c);
  }
  return h;
}

void test_journal_replay()
{
  std::printf("test_journal_replay\n");
  workload::Params p;
  p.symbol = 1;
  p.count = 5000;
  auto cmds = workload::symmetricLimits(p);
  // exercise the cancel record path too (some hit live orders, some don't)
  cmds.emplace_back(CancelOrder{5, 1, {}, 1});
  cmds.emplace_back(CancelOrder{123, 1, {}, 1});
  cmds.emplace_back(CancelOrder{999999, 1, {}, 1});

  const std::string path = tmpPath("venue_reliability_journal", ".bin");

  uint64_t hashLive;
  uint64_t journaled;
  {
    Journal journal(path);
    hashLive = runHash(cmds, &journal);
    journal.flush();
    journaled = journal.count();
  }

  CHECK(journaled == cmds.size());

  const auto replayed = Journal::load(path);
  CHECK(replayed.size() == cmds.size());

  const uint64_t hashReplay = runHash(replayed, nullptr);
  CHECK(hashLive == hashReplay);  // deterministic recovery
}

// A crash can leave a torn final record (partial bytes) or bit-rot. The loader
// must return the largest intact prefix and never materialise a garbage command.
void test_journal_torn_and_corrupt_tail()
{
  std::printf("test_journal_torn_and_corrupt_tail\n");
  const std::string path = tmpPath("venue_reliability_journal_torn", ".bin");

  std::vector<InboundCommand> cmds;
  for (uint64_t i = 1; i <= 10; ++i)
  {
    NewOrder o;
    o.id = i;
    o.symbol = 1;
    o.side = (i % 2) ? Side::BUY : Side::SELL;
    o.type = OrderType::LIMIT;
    o.price = Price::fromDouble(100.0 + static_cast<double>(i));
    o.quantity = Quantity::fromDouble(1.0);
    cmds.emplace_back(o);
  }
  {
    Journal j(path, Journal::Sync::Full);
    for (const auto& c : cmds)
    {
      j.append(c);
    }
    j.flush();
  }

  // Full file loads cleanly.
  CHECK(Journal::load(path).size() == cmds.size());

  const auto fileBytes = [&]
  {
    std::ifstream in(path, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)),
                                std::istreambuf_iterator<char>());
  }();

  // Truncate at EVERY byte length: each prefix must load as a whole number of
  // intact records (never a partial trailing one), monotonically non-decreasing.
  size_t prev = 0;
  for (size_t len = 0; len <= fileBytes.size(); ++len)
  {
    const std::string tp = tmpPath("venue_reliability_journal_trunc", ".bin");
    {
      std::ofstream out(tp, std::ios::binary | std::ios::trunc);
      out.write(reinterpret_cast<const char*>(fileBytes.data()),
                static_cast<std::streamsize>(len));
    }
    const size_t got = Journal::load(tp).size();
    CHECK(got <= cmds.size());
    CHECK(got >= prev);  // a longer prefix never loses an already-intact record
    prev = got;
  }
  CHECK(prev == cmds.size());  // the full length recovers everything

  // Corrupt one byte in the last record's body: crc must reject it, so the
  // loader returns the 9 intact records before it.
  {
    auto bytes = fileBytes;
    const size_t recSize = Journal::kHeaderSize + sizeof(NewOrder) + sizeof(uint32_t);
    CHECK(bytes.size() == recSize * cmds.size());
    bytes[bytes.size() - recSize + Journal::kHeaderSize + 4] ^= 0xFF;  // flip a body byte
    const std::string cp = tmpPath("venue_reliability_journal_corrupt", ".bin");
    {
      std::ofstream out(cp, std::ios::binary | std::ios::trunc);
      out.write(reinterpret_cast<const char*>(bytes.data()),
                static_cast<std::streamsize>(bytes.size()));
    }
    CHECK(Journal::load(cp).size() == cmds.size() - 1);
  }
}

// The determinism digest must fold in every settlement-/risk-/client-visible
// field, so a divergence in any of them is caught by the reproducibility tests.
// Flip one field at a time and assert the hash changes.
void test_event_hash_covers_fields()
{
  std::printf("test_event_hash_covers_fields\n");
  auto H = [](const OutboundEvent& e)
  { return hashEvent(1469598103934665603ULL, e); };
  auto changes = [&](const OutboundEvent& a, const OutboundEvent& b)
  { return H(a) != H(b); };

  // Trade: taker side and both accounts drive settlement direction + fees.
  {
    Trade t{7, 1, Price::fromDouble(100), Quantity::fromDouble(2), 10, 11, Side::BUY, 100, 200};
    Trade s = t;
    s.takerSide = Side::SELL;
    CHECK(changes(t, s));
    s = t;
    s.makerAccount = 999;
    CHECK(changes(t, s));
    s = t;
    s.takerAccount = 999;
    CHECK(changes(t, s));
    s = t;
    s.symbol = 2;
    CHECK(changes(t, s));
  }
  // OrderExecuted: fill price, aggressor flag, displayed leaves.
  {
    OrderExecuted x{7, 1, Quantity::fromDouble(1), Quantity::fromDouble(1), false, false,
                    Price::fromDouble(100), Quantity::fromDouble(1)};
    OrderExecuted s = x;
    s.lastPx = Price::fromDouble(101);
    CHECK(changes(x, s));
    s = x;
    s.aggressor = true;
    CHECK(changes(x, s));
    s = x;
    s.displayLeaves = Quantity::fromDouble(3);
    CHECK(changes(x, s));
    s = x;
    s.symbol = 2;
    CHECK(changes(x, s));
  }
  // Liquidation: ADL vs a plain force-close of the same size/price/account.
  {
    Liquidation l{5, 1, Quantity::fromDouble(2), Price::fromDouble(100), true, false};
    Liquidation s = l;
    s.adl = true;
    CHECK(changes(l, s));
    s = l;
    s.symbol = 2;
    CHECK(changes(l, s));
  }
  // OrderAccepted displayQty (iceberg peak) must be distinguishable.
  {
    OrderAccepted a{7, 1, Side::BUY, Price::fromDouble(100), Quantity::fromDouble(5), true,
                    Quantity::fromDouble(1)};
    OrderAccepted s = a;
    s.displayQty = Quantity::fromDouble(2);
    CHECK(changes(a, s));
  }
  // FillHeld: the appended makerDisplayAfter (public-feed sync) and the
  // appended taker side must be folded.
  {
    FillHeld f{5, 1, 10, 11, Price::fromDouble(100), Quantity::fromDouble(2),
               Quantity::fromDouble(3)};
    FillHeld s = f;
    s.makerDisplayAfter = Quantity::fromDouble(1);
    CHECK(changes(f, s));
    s = f;
    s.qty = Quantity::fromDouble(4);
    CHECK(changes(f, s));
    s = f;
    s.takerSide = Side::SELL;
    CHECK(changes(f, s));
  }
  // FillRejected: the appended makerId/price/qty (taker-facing report) fold in.
  {
    FillRejected f{5, 1, 11, 10, Price::fromDouble(100), Quantity::fromDouble(2)};
    FillRejected s = f;
    s.makerId = 99;
    CHECK(changes(f, s));
    s = f;
    s.price = Price::fromDouble(101);
    CHECK(changes(f, s));
    s = f;
    s.qty = Quantity::fromDouble(3);
    CHECK(changes(f, s));
  }
  // Symbol is folded into the id-only report events too.
  {
    OrderCanceled c{7, 1, CancelReason::UserRequested};
    OrderCanceled s = c;
    s.symbol = 2;
    CHECK(changes(c, s));
    OrderRejected r{7, 1, RejectReason::Halted};
    OrderRejected rs = r;
    rs.symbol = 2;
    CHECK(changes(r, rs));
  }
  // The names of an amend: the one the order had, and the ones of a request that
  // was refused.
  {
    OrderModified m{7, 1, Price::fromDouble(100), Quantity::fromDouble(5), true, 9, 78, {}, Quantity::fromDouble(5), 77};
    OrderModified ms = m;
    ms.origClientOrderId = 76;
    CHECK(changes(m, ms));

    CancelRejected c{7, 1, RejectReason::UnknownOrder, 9, true, 78, 77};
    CancelRejected s = c;
    s.clientOrderId = 79;
    CHECK(changes(c, s));
    s = c;
    s.origClientOrderId = 76;
    CHECK(changes(c, s));
    // A cancel brings no name of its own.
    c.clientOrderId = 0;
    s = c;
    s.origClientOrderId = 76;
    CHECK(changes(c, s));
  }
  // A digest recorded before there were names still holds for events that carry
  // none.
  {
    const auto fold = [](std::initializer_list<uint64_t> fields)
    {
      uint64_t h = 1469598103934665603ULL;
      for (const uint64_t f : fields)
      {
        h = mix(h, f);
      }
      return h;
    };
    const Price price = Price::fromDouble(100);
    const Quantity leaves = Quantity::fromDouble(5);
    CHECK(H(OrderModified{7, 1, price, leaves, true, 9, 0, {}, leaves}) ==
          fold({6, 7, 1, static_cast<uint64_t>(price.raw()), static_cast<uint64_t>(leaves.raw()), 1, 9}));
    CHECK(H(CancelRejected{7, 1, RejectReason::UnknownOrder, 9, true}) ==
          fold({0xC17, 7, 1, static_cast<uint64_t>(RejectReason::UnknownOrder), 9, 1}));
  }
  // The shown size of an amended order, and whether a rejected order had been on
  // the book. Both count only when they say something: an order that shows all of
  // itself, and one that never got in, hash as they did before the fields.
  {
    const auto fold = [](std::initializer_list<uint64_t> fields)
    {
      uint64_t h = 1469598103934665603ULL;
      for (const uint64_t f : fields)
      {
        h = mix(h, f);
      }
      return h;
    };
    const Price price = Price::fromDouble(100);
    const Quantity leaves = Quantity::fromDouble(5);
    const Quantity traded = Quantity::fromDouble(2);
    const auto raw = [](const auto& v)
    { return static_cast<uint64_t>(v.raw()); };

    const OrderModified all{7, 1, price, leaves, false, 9, 78, traded, leaves};
    CHECK(H(all) == fold({6, 7, 1, raw(price), raw(leaves), 0, 9, 78, raw(traded)}));
    OrderModified peak = all;
    peak.displayLeaves = Quantity::fromDouble(1);
    CHECK(changes(all, peak));
    OrderModified otherPeak = all;
    otherPeak.displayLeaves = Quantity::fromDouble(3);
    CHECK(changes(all, otherPeak));
    CHECK(changes(peak, otherPeak));
    OrderModified nothing = all;
    nothing.displayLeaves = Quantity{};
    CHECK(changes(all, nothing));
    CHECK(changes(peak, nothing));
    // The shown size and the name before the amend do not stand for each other.
    OrderModified named = all;
    named.origClientOrderId = raw(peak.displayLeaves);
    CHECK(changes(peak, named));
    // Nor do the shown size and the size traded before.
    OrderModified untraded = all;
    untraded.cumQty = Quantity{};
    untraded.displayLeaves = traded;
    CHECK(changes(all, untraded));

    constexpr auto WHY = RejectReason::InsufficientFunds;
    for (const auto& [name, filled] : {std::pair{uint64_t{0}, Quantity{}}, std::pair{uint64_t{78}, traded}})
    {
      const OrderRejected onEntry{7, 1, WHY, 9, name, filled};
      CHECK(!onEntry.wasReplace);
      CHECK(H(onEntry) == (name == 0 ? fold({2, 7, 1, static_cast<uint64_t>(WHY), 9})
                                     : fold({2, 7, 1, static_cast<uint64_t>(WHY), 9, name, raw(filled)})));
      OrderRejected amended = onEntry;
      amended.wasReplace = true;
      CHECK(changes(onEntry, amended));
    }
  }
}

void test_sharding()
{
  std::printf("test_sharding\n");
  SymbolRouter<MatchingBook> router(4);

  int trades1 = 0;
  int trades2 = 0;
  router.addSymbol(cfgFor(1), [&](const OutboundEvent& e)
                   { if (std::get_if<Trade>(&e)){ ++trades1;
} });
  router.addSymbol(cfgFor(2), [&](const OutboundEvent& e)
                   { if (std::get_if<Trade>(&e)){ ++trades2;
} });

  CHECK(router.shardCount() == 4);
  CHECK(router.shardOf(1) == router.shardOf(1));  // deterministic
  CHECK(router.has(1) && router.has(2));

  auto mk = [](OrderId id, SymbolId sym, Side s, double px, double q)
  {
    NewOrder o;
    o.id = id;
    o.symbol = sym;
    o.side = s;
    o.type = OrderType::LIMIT;
    o.price = Price::fromDouble(px);
    o.quantity = Quantity::fromDouble(q);
    o.accountId = 1;
    return InboundCommand{o};
  };

  // Cross on symbol 1 only.
  router.submit(mk(1, 1, Side::SELL, 100.0, 5));
  router.submit(mk(2, 1, Side::BUY, 100.0, 5));
  CHECK(trades1 == 1);
  CHECK(trades2 == 0);  // symbol 2 untouched

  // Cross on symbol 2 only.
  router.submit(mk(3, 2, Side::SELL, 100.0, 5));
  router.submit(mk(4, 2, Side::BUY, 100.0, 5));
  CHECK(trades2 == 1);
  CHECK(trades1 == 1);  // symbol 1 unchanged
}

}  // namespace

TEST(Reliability, EngineSuite)
{
  test_journal_replay();
  test_journal_torn_and_corrupt_tail();
  test_event_hash_covers_fields();
  test_sharding();
  std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
  EXPECT_EQ(g_failures, 0);
}
