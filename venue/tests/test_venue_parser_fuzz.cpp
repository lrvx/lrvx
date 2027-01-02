/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */
#include "lrvx-venue/fix_codec.h"
#include "lrvx-venue/market_data.h"
#include "lrvx-venue/matching_book.h"
#include "lrvx-venue/matching_engine.h"
#include "lrvx-venue/rest_json.h"
#include "lrvx-venue/sbe_md_codec.h"
#include "lrvx-venue/sbe_order_entry_codec.h"
#include "lrvx/util/websocket.h"

#include <gtest/gtest.h>
#include <cstdint>

#include <cstdio>
#include <cstdlib>
#include <string>
#include <variant>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;

namespace
{
int g_failures = 0;
int g_checks = 0;
void check(bool ok, const char* e, int line)
{
  ++g_checks;
  if (!ok)
  {
    ++g_failures;
    std::printf("  FAIL line %d: %s\n", line, e);
  }
}
#define CHECK(x) check((x), #x, __LINE__)

struct Rng
{
  uint64_t s;
  uint64_t next()
  {
    s ^= s << 13;
    s ^= s >> 7;
    s ^= s << 17;
    return s;
  }
};

Price px(double v) { return Price::fromDouble(v); }
Quantity qty(double v) { return Quantity::fromDouble(v); }

NewOrder sampleOrder()
{
  NewOrder o;
  o.id = 42;
  o.symbol = 1;
  o.side = Side::BUY;
  o.type = OrderType::LIMIT;
  o.price = px(100);
  o.quantity = qty(5);
  o.accountId = 7;
  return o;
}

QuoteLadder sampleLadder()
{
  QuoteLadder l;
  l.accountId = 7;
  l.symbol = 1;
  l.bidIdBase = 1000;
  l.askIdBase = 2000;
  l.levels = 3;
  for (uint8_t i = 0; i < 3; ++i)
  {
    l.level[i].bidPrice = px(100 - i);
    l.level[i].bidQty = qty(1);
    l.level[i].askPrice = px(101 + i);
    l.level[i].askQty = qty(1);
  }
  return l;
}

// What the engine is entitled to assume about anything the decoder hands it.
// "Did not crash" was the whole of this file's assertion and it held while
// the decoder was casting wire bytes straight into these enums: a frame
// carrying a self-trade mode nobody defined parsed happily and hung the
// auction uncross that later had to act on it. A parser test that does not
// look at what came out cannot see that.
void checkDecodedInRange(const InboundCommand& cmd)
{
  if (const auto* o = std::get_if<NewOrder>(&cmd))
  {
    CHECK(inRange(o->side));
    CHECK(inRange(o->type));
    CHECK(inRange(o->tif));
    CHECK(inRange(o->stp));
    CHECK(inRange(o->peg));
  }
  else if (const auto* l = std::get_if<venue::QuoteLadder>(&cmd))
  {
    CHECK(inRange(l->stp));
    CHECK(inRange(l->tif));
    CHECK(l->levels <= kQuoteLadderLevels);
  }
}

// An engine the fuzzer's output is actually submitted to, under the event
// budget the golden replay driver uses (venue/tests/test_venue_golden_replay.cpp,
// RunT::checkBudget): one command that produces more events than any
// scenario ever needs is a matcher spinning on a book that made no progress,
// and the budget turns that into a named failure instead of a run that has
// to be killed. The figure is the golden driver's, for the same reason it
// picked it -- headroom, not a tuned number.
struct FuzzEngine
{
  static constexpr size_t kEventBudgetPerCommand = 100000;
  static constexpr SymbolId kSymbol = 1;

  size_t since{0};
  size_t worst{0};
  size_t submitted{0};
  int64_t ts{1};
  MatchingEngine<MatchingBook> eng;

  static SymbolConfig config()
  {
    SymbolConfig c;
    c.id = kSymbol;
    c.tickSize = px(0.01);
    c.minPrice = px(1.0);
    c.maxPrice = px(1000.0);
    return c;
  }

  FuzzEngine()
      : eng(config(), [this](const OutboundEvent&)
            { ++since; }, MatchingBook{})
  {
  }
  FuzzEngine(const FuzzEngine&) = delete;
  FuzzEngine& operator=(const FuzzEngine&) = delete;

  void submit(const InboundCommand& cmd)
  {
    since = 0;
    eng.submit(cmd, ts++);
    ++submitted;
    if (since > worst)
    {
      worst = since;
    }
    check(since <= kEventBudgetPerCommand, "event budget exceeded by one decoded command",
          __LINE__);
  }
};

void test_sbe_oe_fuzz()
{
  std::printf("test_sbe_oe_parser_fuzz\n");
  std::vector<uint8_t> wire;
  SbeOrderEntryCodec::encode(InboundCommand{sampleOrder()}, wire);
  CHECK(!wire.empty());
  std::vector<uint8_t> ladderWire;
  SbeOrderEntryCodec::encode(InboundCommand{sampleLadder()}, ladderWire);
  CHECK(!ladderWire.empty());

  // Positive control: a valid frame round-trips, and says nothing about why.
  const char* err = "unset";
  auto ok = SbeOrderEntryCodec::decode(wire.data(), wire.size(), err);
  CHECK(ok.has_value());
  CHECK(err == nullptr);

  Rng rng{0xF0F0F0F0ULL};
  FuzzEngine fe;
  int decoded = 0;

  // Every frame that decodes is checked and then submitted. A decoder that
  // refuses a frame owes a reason; one that accepts it owes fields the engine
  // can act on.
  auto feed = [&](const uint8_t* p, size_t n)
  {
    const char* why = "unset";
    auto d = SbeOrderEntryCodec::decode(p, n, why);
    if (!d)
    {
      CHECK(why != nullptr);  // refused frames name what was wrong with them
      return;
    }
    CHECK(why == nullptr);
    ++decoded;
    checkDecodedInRange(*d);
    fe.submit(*d);
  };

  // Truncation: decode every prefix length (including 0). Must not crash.
  for (size_t len = 0; len <= wire.size(); ++len)
  {
    feed(wire.data(), len);
  }
  for (size_t len = 0; len <= ladderWire.size(); ++len)
  {
    feed(ladderWire.data(), len);
  }

  // Bit-flip corruption of the two valid frames. The seed decides which one,
  // so the ladder -- the frame that carries the same two enums for sixteen
  // orders at once -- gets its share of the corruptions.
  for (int i = 0; i < 200000; ++i)
  {
    std::vector<uint8_t> c = (i % 2 == 0) ? wire : ladderWire;
    const size_t flips = 1 + (rng.next() % 4);
    for (size_t f = 0; f < flips; ++f)
    {
      c[rng.next() % c.size()] ^= static_cast<uint8_t>(rng.next() & 0xFF);
    }
    feed(c.data(), c.size());
  }

  // Pure random buffers of random length.
  for (int i = 0; i < 300000; ++i)
  {
    uint8_t buf[64];
    const size_t n = rng.next() % 64;
    for (size_t k = 0; k < n; ++k)
    {
      buf[k] = static_cast<uint8_t>(rng.next() & 0xFF);
    }
    feed(buf, n);
  }

  std::printf(
      "  sbe order-entry survived truncation + 200k corruptions + 300k random "
      "(%d parsed, %zu submitted, worst command %zu events of %zu)\n",
      decoded, fe.submitted, fe.worst, FuzzEngine::kEventBudgetPerCommand);
}

void test_fix_fuzz()
{
  std::printf("test_fix_parser_fuzz\n");
  Rng rng{0xABCDEF01ULL};
  const char* seeds[] = {
      "8=FIX.4.4\x01"
      "35=D\x01"
      "11=1\x01"
      "55=1\x01"
      "54=1\x01"
      "38=5\x01"
      "44=100\x01"
      "10=000\x01",
      "8=FIX.4.4\x01"
      "35=F\x01"
      "11=2\x01"
      "41=1\x01"
      "10=000\x01",
      "garbage-not-fix",
      "",
  };
  for (const char* seed : seeds)
  {
    const std::string base(seed);
    // Truncations.
    for (size_t len = 0; len <= base.size(); ++len)
    {
      auto d = FixCodec::decode(SymbolScales{}, base.substr(0, len));
      (void)d;
    }
    // Corruptions + random junk.
    for (int i = 0; i < 100000; ++i)
    {
      std::string c = base;
      if (!c.empty())
      {
        const size_t flips = 1 + (rng.next() % 5);
        for (size_t f = 0; f < flips; ++f)
        {
          c[rng.next() % c.size()] ^= static_cast<char>(rng.next() & 0x7F);
        }
      }
      const size_t extra = rng.next() % 8;
      for (size_t e = 0; e < extra; ++e)
      {
        c.push_back(static_cast<char>(rng.next() & 0xFF));
      }
      auto d = FixCodec::decode(SymbolScales{}, c);
      (void)d;
    }
  }
  // Random ASCII with SOH separators.
  for (int i = 0; i < 100000; ++i)
  {
    std::string s;
    const size_t n = rng.next() % 40;
    for (size_t k = 0; k < n; ++k)
    {
      const uint32_t c = rng.next() % 40;
      s.push_back(c == 0 ? '\x01' : static_cast<char>('0' + (c % 74)));
    }
    auto d = FixCodec::decode(SymbolScales{}, s);
    (void)d;
  }
  CHECK(true);
  std::printf("  fix survived truncation + corruption + random\n");
}

void test_rest_fuzz()
{
  std::printf("test_rest_parser_fuzz\n");
  Rng rng{0x12345678ULL};
  const char* seeds[] = {
      R"({"action":"new","id":1,"symbol":1,"side":"buy","ordType":"limit","qty":5,"price":100})",
      R"({"action":"cancel","id":1,"symbol":1})",
      R"({"action":"new","id":1)",  // truncated
      R"(not json at all)",
      R"({})",
      "",
  };
  for (const char* seed : seeds)
  {
    const std::string base(seed);
    for (size_t len = 0; len <= base.size(); ++len)
    {
      auto d = RestJson::decode(SymbolScales{}, base.substr(0, len));
      (void)d;
    }
    for (int i = 0; i < 100000; ++i)
    {
      std::string c = base;
      if (!c.empty())
      {
        const size_t flips = 1 + (rng.next() % 5);
        for (size_t f = 0; f < flips; ++f)
        {
          c[rng.next() % c.size()] ^= static_cast<char>(rng.next() & 0x7F);
        }
      }
      auto d = RestJson::decode(SymbolScales{}, c);
      (void)d;
    }
  }
  // Random braces/quotes/digits soup.
  const char* alphabet = "{}[]\":,0123456789abcstunew ";
  for (int i = 0; i < 200000; ++i)
  {
    std::string s;
    const size_t n = rng.next() % 60;
    for (size_t k = 0; k < n; ++k)
    {
      s.push_back(alphabet[rng.next() % 27]);
    }
    auto d = RestJson::decode(SymbolScales{}, s);
    (void)d;
  }
  CHECK(true);
  std::printf("  rest survived truncation + corruption + random soup\n");
}

void test_ws_fuzz()
{
  std::printf("test_ws_parser_fuzz\n");
  // A valid text frame as the corruption/truncation seed.
  const uint8_t payload[] = {'h', 'e', 'l', 'l', 'o'};
  const std::vector<uint8_t> frame = ws::buildFrame(ws::Opcode::Text, payload, sizeof payload);

  ws::Opcode op{};
  std::vector<uint8_t> out;
  for (size_t len = 0; len <= frame.size(); ++len)
  {
    ws::parseFrame(frame.data(), len, op, out);  // truncation: no OOB on short length fields
  }

  Rng rng{0x5151A1A1ULL};
  for (int i = 0; i < 200000; ++i)
  {
    std::vector<uint8_t> c = frame;
    const size_t flips = 1 + (rng.next() % 6);
    for (size_t f = 0; f < flips; ++f)
    {
      c[rng.next() % c.size()] ^= static_cast<uint8_t>(rng.next() & 0xFF);
    }
    ws::parseFrame(c.data(), c.size(), op, out);
  }
  for (int i = 0; i < 300000; ++i)
  {
    uint8_t buf[80];
    const size_t n = rng.next() % 80;
    for (size_t k = 0; k < n; ++k)
    {
      buf[k] = static_cast<uint8_t>(rng.next() & 0xFF);
    }
    ws::parseFrame(buf, n, op, out);  // arbitrary lengths incl. 64-bit length headers
  }

  // Handshake HTTP header parsing.
  const std::string hs =
      "GET /ws HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
  for (size_t len = 0; len <= hs.size(); ++len)
  {
    auto r = ws::handshakeResponse(hs.substr(0, len));
    (void)r;
  }
  for (int i = 0; i < 50000; ++i)
  {
    std::string c = hs;
    const size_t flips = 1 + (rng.next() % 8);
    for (size_t f = 0; f < flips; ++f)
    {
      c[rng.next() % c.size()] ^= static_cast<char>(rng.next() & 0x7F);
    }
    auto r = ws::handshakeResponse(c);
    (void)r;
  }
  CHECK(true);
  std::printf("  ws survived truncation + corruption + random frames + handshake fuzz\n");
}

void test_sbe_md_fuzz()
{
  std::printf("test_sbe_md_parser_fuzz\n");
  Rng rng{0x1DC4C0DEULL};
  MdMessage m{};
  for (int i = 0; i < 300000; ++i)
  {
    uint8_t buf[64];
    const size_t n = rng.next() % 64;
    for (size_t k = 0; k < n; ++k)
    {
      buf[k] = static_cast<uint8_t>(rng.next() & 0xFF);
    }
    SbeMdCodec::decode(buf, n, m);  // header + block reads on short/garbage buffers
  }
  CHECK(true);
  std::printf("  sbe md codec survived random buffers\n");
}

}  // namespace

TEST(ParserFuzz, EngineSuite)
{
  test_sbe_oe_fuzz();
  test_fix_fuzz();
  test_rest_fuzz();
  test_ws_fuzz();
  test_sbe_md_fuzz();
  std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
  EXPECT_EQ(g_failures, 0);
}
