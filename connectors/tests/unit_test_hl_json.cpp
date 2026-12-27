/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * The shared JSON layer of the Hyperliquid connector, held to what hl_json.h
 * says: a decimal stays the venue's text and converts exactly or not at all,
 * a field table decides what a missing key means and an error names the path
 * to the field, and the writers keep keys in the order they were added. Where
 * the header is silent the checks only rule out a wrong value, never pick one
 * of the permitted answers.
 */

#include "lrvx-connectors/hyperliquid/hl_json.h"

#include <lrvx/testing/comma_locale.h>

#include <gtest/gtest.h>

#include <simdjson.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

namespace
{

using lrvx::hl::Decimal;
using lrvx::hl::Json;
using lrvx::hl::JsonArray;
using lrvx::hl::JsonObject;

// One required member "v", so every error a built-in rule yields carries a
// path.
template <typename T>
struct Box
{
  T v{};
};

struct MarginSummary
{
  Decimal accountValue;
  Decimal totalNtlPos;
  Decimal totalRawUsd;
  Decimal totalMarginUsed;
};

struct Leverage
{
  std::string type;
  int value = 0;
  std::optional<Decimal> rawUsd;
};

struct CumFunding
{
  Decimal allTime;
  Decimal sinceOpen;
  Decimal sinceChange;
};

struct Position
{
  std::string coin;
  Decimal szi;
  Leverage leverage;
  std::optional<Decimal> entryPx;
  Decimal positionValue;
  Decimal unrealizedPnl;
  std::optional<Decimal> liquidationPx;
  Decimal marginUsed;
  int maxLeverage = 0;
  CumFunding cumFunding;
};

struct AssetPosition
{
  std::string type;
  Position position;
};

struct ClearinghouseState
{
  MarginSummary marginSummary;
  MarginSummary crossMarginSummary;
  Decimal crossMaintenanceMarginUsed;
  Decimal withdrawable;
  std::vector<AssetPosition> assetPositions;
  uint64_t time = 0;
};

using History = std::vector<std::pair<uint64_t, Decimal>>;

struct PortfolioPeriod
{
  History accountValueHistory;
  History pnlHistory;
  Decimal vlm;
};

using Portfolio = std::vector<std::pair<std::string, PortfolioPeriod>>;

// The venue's candle: one-letter keys, two of which differ only in case.
struct Candle
{
  uint64_t openTime = 0;
  uint64_t closeTime = 0;
  std::string symbol;
  std::string interval;
  Decimal open;
  Decimal close;
  Decimal high;
  Decimal low;
  Decimal volume;
  int trades = 0;
};

struct Optionals
{
  std::string name;
  std::optional<Decimal> px;
  std::optional<uint64_t> oid;
  std::optional<std::string> cloid;
  std::optional<std::vector<int>> levels;
  std::optional<Leverage> leverage;
};

struct Reused
{
  std::optional<Decimal> px;
  std::vector<int> levels;
  std::map<std::string, Decimal> mids;
};

struct Subtrees
{
  Json object;
  Json array;
  Json text;
  Json integer;
  Json flag;
};

enum class FillSide
{
  Buy,
  Sell,
};

// The venue spells a side "B" (bid) or "A" (ask).
bool hlDecode(simdjson::dom::element e, FillSide& out, std::string& err)
{
  std::string_view sv;
  if (e.get(sv) == simdjson::SUCCESS)
  {
    if (sv == "B")
    {
      out = FillSide::Buy;
      return true;
    }
    if (sv == "A")
    {
      out = FillSide::Sell;
      return true;
    }
  }
  err = "expected side B or A";
  return false;
}

struct Fill
{
  std::string coin;
  Decimal px;
  Decimal sz;
  FillSide side = FillSide::Buy;
  std::optional<FillSide> liquidatedSide;
  uint64_t time = 0;
};

struct Deposit
{
  Decimal usdc;
};

struct Withdraw
{
  Decimal usdc;
  uint64_t nonce = 0;
  Decimal fee;
};

struct ClassTransfer
{
  Decimal usdc;
  bool toPerp = false;
};

// A ledger delta: which members exist depends on the "type" key.
struct Delta
{
  std::variant<Deposit, Withdraw, ClassTransfer> body;
};

bool hlDecode(simdjson::dom::element e, Delta& out, std::string& err);

struct LedgerUpdate
{
  uint64_t time = 0;
  std::string hash;
  Delta delta;
};

struct Ledger
{
  std::vector<LedgerUpdate> updates;
};

struct Limit
{
  std::string tif;
  friend bool operator==(const Limit&, const Limit&) = default;
};

struct WireType
{
  Limit limit;
  friend bool operator==(const WireType&, const WireType&) = default;
};

struct OrderWire
{
  int a = 0;
  bool b = false;
  Decimal p;
  Decimal s;
  bool r = false;
  WireType t;
  std::optional<std::string> c;
  friend bool operator==(const OrderWire&, const OrderWire&) = default;
};

struct OrderAction
{
  std::string type;
  std::vector<OrderWire> orders;
  std::string grouping;
  friend bool operator==(const OrderAction&, const OrderAction&) = default;
};

struct Envelope
{
  OrderAction action;
  uint64_t nonce = 0;
  std::optional<std::string> vaultAddress;
  std::string note;
  int64_t delta = 0;
  double weight = 0.0;
  friend bool operator==(const Envelope&, const Envelope&) = default;
};

}  // namespace

namespace lrvx::hl
{

template <typename T>
struct Schema<Box<T>>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(Box<T>, v)};
};

template <>
struct Schema<MarginSummary>
{
  static constexpr auto fields = std::tuple{
      LRVX_HL_FIELD(MarginSummary, accountValue), LRVX_HL_FIELD(MarginSummary, totalNtlPos),
      LRVX_HL_FIELD(MarginSummary, totalRawUsd), LRVX_HL_FIELD(MarginSummary, totalMarginUsed)};
};

template <>
struct Schema<Leverage>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(Leverage, type), LRVX_HL_FIELD(Leverage, value),
                 LRVX_HL_FIELD(Leverage, rawUsd)};
};

template <>
struct Schema<CumFunding>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(CumFunding, allTime), LRVX_HL_FIELD(CumFunding, sinceOpen),
                 LRVX_HL_FIELD(CumFunding, sinceChange)};
};

template <>
struct Schema<Position>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(Position, coin),          LRVX_HL_FIELD(Position, szi),
                 LRVX_HL_FIELD(Position, leverage),      LRVX_HL_FIELD(Position, entryPx),
                 LRVX_HL_FIELD(Position, positionValue), LRVX_HL_FIELD(Position, unrealizedPnl),
                 LRVX_HL_FIELD(Position, liquidationPx), LRVX_HL_FIELD(Position, marginUsed),
                 LRVX_HL_FIELD(Position, maxLeverage),   LRVX_HL_FIELD(Position, cumFunding)};
};

template <>
struct Schema<AssetPosition>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(AssetPosition, type), LRVX_HL_FIELD(AssetPosition, position)};
};

template <>
struct Schema<ClearinghouseState>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(ClearinghouseState, marginSummary),
                 LRVX_HL_FIELD(ClearinghouseState, crossMarginSummary),
                 LRVX_HL_FIELD(ClearinghouseState, crossMaintenanceMarginUsed),
                 LRVX_HL_FIELD(ClearinghouseState, withdrawable),
                 LRVX_HL_FIELD(ClearinghouseState, assetPositions),
                 LRVX_HL_FIELD(ClearinghouseState, time)};
};

template <>
struct Schema<PortfolioPeriod>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(PortfolioPeriod, accountValueHistory),
                 LRVX_HL_FIELD(PortfolioPeriod, pnlHistory), LRVX_HL_FIELD(PortfolioPeriod, vlm)};
};

// Rows written by hand: the key is not the member's name.
template <>
struct Schema<Candle>
{
  static constexpr auto fields = std::tuple{
      Field{"t", &Candle::openTime}, Field{"T", &Candle::closeTime}, Field{"s", &Candle::symbol},
      Field{"i", &Candle::interval}, Field{"o", &Candle::open},      Field{"c", &Candle::close},
      Field{"h", &Candle::high},     Field{"l", &Candle::low},       Field{"v", &Candle::volume},
      Field{"n", &Candle::trades}};
};

template <>
struct Schema<Optionals>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(Optionals, name),   LRVX_HL_FIELD(Optionals, px),
                 LRVX_HL_FIELD(Optionals, oid),    LRVX_HL_FIELD(Optionals, cloid),
                 LRVX_HL_FIELD(Optionals, levels), LRVX_HL_FIELD(Optionals, leverage)};
};

template <>
struct Schema<Reused>
{
  static constexpr auto fields = std::tuple{
      LRVX_HL_FIELD(Reused, px), LRVX_HL_FIELD(Reused, levels), LRVX_HL_FIELD(Reused, mids)};
};

template <>
struct Schema<Subtrees>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(Subtrees, object), LRVX_HL_FIELD(Subtrees, array),
                 LRVX_HL_FIELD(Subtrees, text), LRVX_HL_FIELD(Subtrees, integer),
                 LRVX_HL_FIELD(Subtrees, flag)};
};

template <>
struct Schema<Fill>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(Fill, coin),
                                            LRVX_HL_FIELD(Fill, px),
                                            LRVX_HL_FIELD(Fill, sz),
                                            LRVX_HL_FIELD(Fill, side),
                                            LRVX_HL_FIELD(Fill, liquidatedSide),
                                            LRVX_HL_FIELD(Fill, time)};
};

template <>
struct Schema<Deposit>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(Deposit, usdc)};
};

template <>
struct Schema<Withdraw>
{
  static constexpr auto fields = std::tuple{
      LRVX_HL_FIELD(Withdraw, usdc), LRVX_HL_FIELD(Withdraw, nonce), LRVX_HL_FIELD(Withdraw, fee)};
};

template <>
struct Schema<ClassTransfer>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(ClassTransfer, usdc), LRVX_HL_FIELD(ClassTransfer, toPerp)};
};

template <>
struct Schema<LedgerUpdate>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(LedgerUpdate, time), LRVX_HL_FIELD(LedgerUpdate, hash),
                 LRVX_HL_FIELD(LedgerUpdate, delta)};
};

template <>
struct Schema<Ledger>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(Ledger, updates)};
};

template <>
struct Schema<Limit>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(Limit, tif)};
};

template <>
struct Schema<WireType>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(WireType, limit)};
};

template <>
struct Schema<OrderWire>
{
  static constexpr auto fields = std::tuple{
      LRVX_HL_FIELD(OrderWire, a), LRVX_HL_FIELD(OrderWire, b), LRVX_HL_FIELD(OrderWire, p),
      LRVX_HL_FIELD(OrderWire, s), LRVX_HL_FIELD(OrderWire, r), LRVX_HL_FIELD(OrderWire, t),
      LRVX_HL_FIELD(OrderWire, c)};
};

template <>
struct Schema<OrderAction>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(OrderAction, type), LRVX_HL_FIELD(OrderAction, orders),
                 LRVX_HL_FIELD(OrderAction, grouping)};
};

template <>
struct Schema<Envelope>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(Envelope, action),       LRVX_HL_FIELD(Envelope, nonce),
                 LRVX_HL_FIELD(Envelope, vaultAddress), LRVX_HL_FIELD(Envelope, note),
                 LRVX_HL_FIELD(Envelope, delta),        LRVX_HL_FIELD(Envelope, weight)};
};

}  // namespace lrvx::hl

namespace
{

bool hlDecode(simdjson::dom::element e, Delta& out, std::string& err)
{
  std::string_view type;
  if (e["type"].get(type) != simdjson::SUCCESS)
  {
    err = "no type tag";
    return false;
  }
  if (type == "deposit")
  {
    return lrvx::hl::decode(e, out.body.emplace<Deposit>(), err);
  }
  if (type == "withdraw")
  {
    return lrvx::hl::decode(e, out.body.emplace<Withdraw>(), err);
  }
  if (type == "accountClassTransfer")
  {
    return lrvx::hl::decode(e, out.body.emplace<ClassTransfer>(), err);
  }
  err = "unknown delta type";
  return false;
}

constexpr int64_t kInt64Max = std::numeric_limits<int64_t>::max();
constexpr int64_t kInt64Min = std::numeric_limits<int64_t>::min();
constexpr uint64_t kUint64Max = std::numeric_limits<uint64_t>::max();

template <typename T>
lrvx::hl::Result<Box<T>> boxed(std::string_view valueJson)
{
  std::string doc = R"({"v":)";
  doc.append(valueJson);
  doc.push_back('}');
  return lrvx::hl::parse<Box<T>>(doc);
}

template <typename T>
std::string boxedError(std::string_view valueJson)
{
  return boxed<T>(valueJson).error;
}

template <typename T>
std::string errorOf(std::string_view json)
{
  return lrvx::hl::parse<T>(json).error;
}

// "<path>: expected <what>, got <type>" with any <what>.
::testing::AssertionResult isExpectedGot(const std::string& err, std::string_view path,
                                         std::string_view type)
{
  const std::string head = std::string{path} + ": expected ";
  const std::string tail = ", got " + std::string{type};
  if (err.size() > head.size() + tail.size() && err.starts_with(head) && err.ends_with(tail))
  {
    return ::testing::AssertionSuccess();
  }
  return ::testing::AssertionFailure()
         << "\"" << err << "\" is not \"" << head << "<what>" << tail << "\"";
}

// All three conversions give exactly raw.
void expectExact(const char* text, int64_t raw)
{
  SCOPED_TRACE(std::string{"text \""} + text + "\"");
  const Decimal d{text};
  const auto p = d.price();
  const auto q = d.quantity();
  const auto v = d.volume();
  ASSERT_TRUE(p.has_value());
  ASSERT_TRUE(q.has_value());
  ASSERT_TRUE(v.has_value());
  EXPECT_EQ(p->raw(), raw);
  EXPECT_EQ(q->raw(), raw);
  EXPECT_EQ(v->raw(), raw);
}

void expectRefused(const char* text)
{
  SCOPED_TRACE(std::string{"text \""} + text + "\"");
  const Decimal d{text};
  EXPECT_FALSE(d.price().has_value());
  EXPECT_FALSE(d.quantity().has_value());
  EXPECT_FALSE(d.volume().has_value());
}

// For text the contract leaves open: a refusal or the exact value, never
// another value, and the three conversions agree.
void expectExactOrRefused(const char* text, int64_t raw)
{
  SCOPED_TRACE(std::string{"text \""} + text + "\"");
  const Decimal d{text};
  const auto p = d.price();
  const auto q = d.quantity();
  const auto v = d.volume();
  EXPECT_EQ(p.has_value(), q.has_value());
  EXPECT_EQ(p.has_value(), v.has_value());
  if (p)
  {
    EXPECT_EQ(p->raw(), raw);
  }
  if (q)
  {
    EXPECT_EQ(q->raw(), raw);
  }
  if (v)
  {
    EXPECT_EQ(v->raw(), raw);
  }
}

void expectNumberIsValueOrZero(const char* text, double value)
{
  const double n = Decimal{text}.number();
  EXPECT_TRUE(n == value || n == 0.0) << "text \"" << text << "\" read as " << n;
}

// The parser owns the memory an element points into, so the two stay together.
struct Doc
{
  simdjson::dom::parser parser;
  simdjson::dom::element root;
  bool ok = false;

  explicit Doc(const std::string& text) { ok = parser.parse(text).get(root) == simdjson::SUCCESS; }
};

std::vector<std::string> keysOf(simdjson::dom::element e)
{
  std::vector<std::string> keys;
  simdjson::dom::object obj;
  if (e.get(obj) == simdjson::SUCCESS)
  {
    for (auto kv : obj)
    {
      keys.emplace_back(kv.key);
    }
  }
  return keys;
}

std::string stringAt(simdjson::dom::element e, std::string_view key)
{
  std::string_view sv;
  if (e[key].get(sv) != simdjson::SUCCESS)
  {
    return "<not a string>";
  }
  return std::string{sv};
}

// Reads back the inside of a JSON string; false when it is not valid JSON.
bool unescape(const std::string& inside, std::string& out)
{
  Doc doc{"\"" + inside + "\""};
  std::string_view sv;
  if (!doc.ok || doc.root.get(sv) != simdjson::SUCCESS)
  {
    return false;
  }
  out.assign(sv);
  return true;
}

std::string escaped(std::string_view s)
{
  std::string out;
  lrvx::hl::appendEscaped(out, s);
  return out;
}

const char* const kClearinghouseState = R"({
  "marginSummary": {
    "accountValue": "13109.482328",
    "totalNtlPos": "12003.01",
    "totalRawUsd": "1106.472328",
    "totalMarginUsed": "600.1505"
  },
  "crossMarginSummary": {
    "accountValue": "13104.514502",
    "totalNtlPos": "11903.0",
    "totalRawUsd": "1201.514502",
    "totalMarginUsed": "595.15"
  },
  "crossMaintenanceMarginUsed": "300.075",
  "withdrawable": "12509.331828",
  "assetPositions": [
    {
      "type": "oneWay",
      "position": {
        "coin": "ETH",
        "szi": "0.0335",
        "leverage": {"type": "cross", "value": 20},
        "entryPx": "2986.3",
        "positionValue": "100.02765",
        "unrealizedPnl": "-0.0134",
        "returnOnEquity": "-0.0026789",
        "liquidationPx": null,
        "marginUsed": "5.0013825",
        "maxLeverage": 50,
        "cumFunding": {"allTime": "514.085417", "sinceOpen": "0.0", "sinceChange": "0.0"}
      }
    },
    {
      "type": "oneWay",
      "position": {
        "coin": "kPEPE",
        "szi": "-125000.0",
        "leverage": {"type": "isolated", "value": 3, "rawUsd": "1650.25"},
        "entryPx": "0.009523",
        "positionValue": "1190.375",
        "unrealizedPnl": "12.5",
        "returnOnEquity": "0.0315",
        "liquidationPx": "0.012873",
        "marginUsed": "396.79",
        "maxLeverage": 10,
        "cumFunding": {"allTime": "-3.2", "sinceOpen": "-0.4", "sinceChange": "-0.1"}
      }
    }
  ],
  "time": 1708622398623
})";

const char* const kSummary =
    R"({"accountValue":"1","totalNtlPos":"2","totalRawUsd":"3","totalMarginUsed":"4"})";

// A clearinghouseState with every required key present, around the parts a
// test varies.
std::string stateDoc(const std::string& marginSummary, const std::string& crossMarginSummary,
                     const std::string& positions)
{
  return R"({"marginSummary":)" + marginSummary + R"(,"crossMarginSummary":)" + crossMarginSummary +
         R"(,"crossMaintenanceMarginUsed":"1","withdrawable":"1","assetPositions":[)" + positions +
         R"(],"time":1})";
}

}  // namespace

TEST(HlDecimal, DefaultIsEmpty)
{
  const Decimal d;
  EXPECT_TRUE(d.empty());
  EXPECT_EQ(d.text(), "");
}

// No normalisation of the text.
TEST(HlDecimal, KeepsTheTextAsGiven)
{
  EXPECT_EQ(Decimal{"0.0"}.text(), "0.0");
  EXPECT_EQ(Decimal{"1.50"}.text(), "1.50");
  EXPECT_EQ(Decimal{"-0.00001250"}.text(), "-0.00001250");
  EXPECT_FALSE(Decimal{"0"}.empty());
}

TEST(HlDecimal, ComparesByText)
{
  EXPECT_TRUE(Decimal{"1.5"} == Decimal{"1.5"});
  EXPECT_FALSE(Decimal{"1.5"} == Decimal{"1.50"});
  EXPECT_TRUE(Decimal{"1.5"} == std::string_view{"1.5"});
  EXPECT_FALSE(Decimal{"1.5"} == std::string_view{"1.6"});
  EXPECT_TRUE(Decimal{} == std::string_view{});
}

TEST(HlDecimal, NumberReadsPlainDecimals)
{
  EXPECT_EQ(Decimal{"0"}.number(), 0.0);
  EXPECT_EQ(Decimal{"0.0"}.number(), 0.0);
  EXPECT_EQ(Decimal{"1.5"}.number(), 1.5);
  EXPECT_EQ(Decimal{"-0.25"}.number(), -0.25);
  EXPECT_EQ(Decimal{"42"}.number(), 42.0);
  EXPECT_DOUBLE_EQ(Decimal{"0.1"}.number(), 0.1);
  EXPECT_DOUBLE_EQ(Decimal{"97000.5"}.number(), 97000.5);
  EXPECT_DOUBLE_EQ(Decimal{"60000.12345678"}.number(), 60000.12345678);
  EXPECT_DOUBLE_EQ(Decimal{"-13109.482328"}.number(), -13109.482328);
}

// Under a comma locale (setlocale(LC_ALL, "") for a German or French user)
// strtod stopped at the dot: "97000.5" came back as 97000.
TEST(HlDecimal, NumberReadsFractionsUnderACommaLocale)
{
  lrvx::testing::ScopedCommaLocale comma;
  LRVX_REQUIRE_COMMA_LOCALE(comma);
  EXPECT_EQ(Decimal{"1.5"}.number(), 1.5);
  EXPECT_EQ(Decimal{"-0.25"}.number(), -0.25);
  EXPECT_EQ(Decimal{"97000.5"}.number(), 97000.5);
  EXPECT_EQ(Decimal{"60000.12345678"}.number(), 60000.12345678);
  EXPECT_EQ(Decimal{"0.0000123"}.number(), 0.0000123);
}

// A funding premium with ten fractional digits and a supply above 9.2e10.
TEST(HlDecimal, NumberReachesValuesTheFixedPointTypesRefuse)
{
  EXPECT_DOUBLE_EQ(Decimal{"0.0000125012"}.number(), 0.0000125012);
  EXPECT_DOUBLE_EQ(Decimal{"0.123456789"}.number(), 0.123456789);
  EXPECT_DOUBLE_EQ(Decimal{"0.123456780"}.number(), 0.12345678);
  EXPECT_EQ(Decimal{"1000000000000.0"}.number(), 1e12);
  EXPECT_EQ(Decimal{"1000000000000000.0"}.number(), 1e15);
  EXPECT_DOUBLE_EQ(Decimal{"-92233720368.54775808"}.number(), -92233720368.54775808);
}

TEST(HlDecimal, NumberReadsTextLongerThanADoubleIsPrecise)
{
  EXPECT_DOUBLE_EQ(Decimal{"123456789012345678901234567890.5"}.number(), 1.2345678901234568e29);
  EXPECT_DOUBLE_EQ(Decimal{"0.000000000000000000000000000001"}.number(), 1e-30);
}

TEST(HlDecimal, NumberIsZeroForEmptyOrNonNumericText)
{
  for (const char* text : {"", "abc", "-", ".", "-.", "1.2.3", "--1", "1,5", "1.5abc", "abc1.5"})
  {
    EXPECT_EQ(Decimal{text}.number(), 0.0) << "text \"" << text << "\"";
  }
}

// Spellings a C number parser turns into a non-finite double; none is a
// decimal.
TEST(HlDecimal, NumberIsZeroForNanAndInfinitySpellings)
{
  for (const char* text : {"nan", "NaN", "inf", "-inf", "Infinity", "-Infinity"})
  {
    EXPECT_EQ(Decimal{text}.number(), 0.0) << "text \"" << text << "\"";
  }
}

// An exponent, a leading plus, a bare point, blanks or a hex prefix: either
// the value or 0 is accepted, never a misread.
TEST(HlDecimal, NumberNeverMisreadsUnusualSpellings)
{
  expectNumberIsValueOrZero("1e5", 100000.0);
  expectNumberIsValueOrZero("1E-2", 0.01);
  expectNumberIsValueOrZero("+1.5", 1.5);
  expectNumberIsValueOrZero(".5", 0.5);
  expectNumberIsValueOrZero("5.", 5.0);
  expectNumberIsValueOrZero(" 1.5", 1.5);
  expectNumberIsValueOrZero("1.5 ", 1.5);
  expectNumberIsValueOrZero("007.5", 7.5);
  expectNumberIsValueOrZero("0x10", 16.0);
}

// Scale 1e8: eight fractional digits fill it exactly.
TEST(HlDecimal, ExactWithEightFractionalDigits)
{
  expectExact("0.12345678", 12345678);
  expectExact("0.00000001", 1);
  expectExact("60000.12345678", 6000012345678);
  expectExact("1.00000000", 100000000);
}

TEST(HlDecimal, ExactWithFewerFractionalDigits)
{
  expectExact("0", 0);
  expectExact("0.0", 0);
  expectExact("1", 100000000);
  expectExact("42", 4200000000);
  expectExact("97000.5", 9700050000000);
  expectExact("0.001", 100000);
  expectExact("13109.482328", 1310948232800);
}

// A nonzero ninth digit must be refused, not rounded or dropped.
TEST(HlDecimal, NinthFractionalDigitNonzeroIsRefused)
{
  expectRefused("0.123456789");
  expectRefused("0.000000001");
  expectRefused("1.000000001");
  expectRefused("0.0000125012");
  expectRefused("-0.000000001");
  expectRefused("60000.123456785");
}

// Zero digits past the scale: the exact value or a refusal, never a different
// value.
TEST(HlDecimal, NinthFractionalDigitZeroIsExactOrRefused)
{
  expectExactOrRefused("0.123456780", 12345678);
  expectExactOrRefused("1.500000000", 150000000);
  expectExactOrRefused("0.000000000", 0);
  expectExactOrRefused("-2.0000000000000", -200000000);
}

TEST(HlDecimal, NegativeValuesKeepTheirSign)
{
  expectExact("-1.5", -150000000);
  expectExact("-0.5", -50000000);
  expectExact("-0.00000001", -1);
  expectExact("-125000.0", -12500000000000);
  expectExact("-60000.12345678", -6000012345678);
  expectExact("-0", 0);
  expectExact("-0.0", 0);
}

// An int64 at scale 1e8 ends just above 9.2e10; the last three wrap a 64-bit
// accumulator back into range.
TEST(HlDecimal, OverflowIsRefused)
{
  expectRefused("1000000000000.0");
  expectRefused("-1000000000000.0");
  expectRefused("92233720368.54775808");
  expectRefused("-92233720368.54775809");
  expectRefused("92233720369");
  expectRefused("184467440737.09551616");
  expectRefused("184467440737.09551617");
  expectRefused("99999999999999999999999999999999999999");
}

TEST(HlDecimal, LargestRepresentableValueIsExact)
{
  expectExact("92233720368.54775807", kInt64Max);
  expectExact("-92233720368.54775807", -kInt64Max);
  expectExact("92233720368", 9223372036800000000);
}

// The most negative raw value has no positive counterpart, but it is in the
// type's range, so it does not overflow.
TEST(HlDecimal, MostNegativeRepresentableValueIsExact)
{
  expectExact("-92233720368.54775808", kInt64Min);
}

TEST(HlDecimal, TextThatIsNotADecimalIsRefused)
{
  for (const char* text : {"", "abc", "-", ".", "-.", "1.2.3", "--1", "1,5", "1.5abc", "abc1.5",
                           "0x10", "nan", "inf", "1 000", "1.-5", "1-5", "+", "1.5-"})
  {
    expectRefused(text);
  }
}

// Spellings the contract leaves open.
TEST(HlDecimal, UnusualSpellingsAreExactOrRefused)
{
  expectExactOrRefused("1e5", 10000000000000);
  expectExactOrRefused("1E-2", 1000000);
  expectExactOrRefused("+1.5", 150000000);
  expectExactOrRefused(".5", 50000000);
  expectExactOrRefused("-.5", -50000000);
  expectExactOrRefused("5.", 500000000);
  expectExactOrRefused(" 1.5", 150000000);
  expectExactOrRefused("1.5 ", 150000000);
  expectExactOrRefused("007.5", 750000000);
}

TEST(HlResult, OkExactlyWhenTheErrorIsEmpty)
{
  lrvx::hl::Result<int> r;
  EXPECT_TRUE(r.ok());
  EXPECT_TRUE(static_cast<bool>(r));
  EXPECT_EQ(r.value, 0);

  r.error = "v: missing";
  EXPECT_FALSE(r.ok());
  EXPECT_FALSE(static_cast<bool>(r));
}

TEST(HlDecode, DecimalKeepsTheStringAsSent)
{
  const auto r = boxed<Decimal>(R"("0.0")");
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_EQ(r.value.v.text(), "0.0");
  EXPECT_EQ(boxed<Decimal>(R"("-13109.4823280")").value.v.text(), "-13109.4823280");
}

// The error example in decode()'s comment.
TEST(HlDecode, DecimalFromNumberIsAnError)
{
  EXPECT_EQ(boxedError<Decimal>("1234.5"), "v: expected decimal string, got number");
  EXPECT_EQ(boxedError<Decimal>("1234"), "v: expected decimal string, got number");
  EXPECT_EQ(boxedError<Decimal>("-7"), "v: expected decimal string, got number");
}

TEST(HlDecode, DecimalFromOtherJsonTypesIsAnError)
{
  EXPECT_EQ(boxedError<Decimal>("true"), "v: expected decimal string, got bool");
  EXPECT_EQ(boxedError<Decimal>("null"), "v: expected decimal string, got null");
  EXPECT_EQ(boxedError<Decimal>("{}"), "v: expected decimal string, got object");
  EXPECT_EQ(boxedError<Decimal>(R"(["1.5"])"), "v: expected decimal string, got array");
}

TEST(HlDecode, StringIsUnescaped)
{
  const auto r = boxed<std::string>(R"("a\"b\\c\nd\u00e9")");
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_EQ(r.value.v, "a\"b\\c\nd\xC3\xA9");
  EXPECT_EQ(boxed<std::string>(R"("")").value.v, "");
}

TEST(HlDecode, StringFromOtherJsonTypesIsAnError)
{
  EXPECT_EQ(boxedError<std::string>("5"), "v: expected string, got number");
  EXPECT_EQ(boxedError<std::string>("5.5"), "v: expected string, got number");
  EXPECT_EQ(boxedError<std::string>("false"), "v: expected string, got bool");
  EXPECT_EQ(boxedError<std::string>("null"), "v: expected string, got null");
  EXPECT_EQ(boxedError<std::string>("{}"), "v: expected string, got object");
  EXPECT_EQ(boxedError<std::string>("[]"), "v: expected string, got array");
}

TEST(HlDecode, Bool)
{
  EXPECT_TRUE(boxed<bool>("true").value.v);
  const auto f = boxed<bool>("false");
  ASSERT_TRUE(f.ok()) << f.error;
  EXPECT_FALSE(f.value.v);
}

TEST(HlDecode, BoolFromOtherJsonTypesIsAnError)
{
  EXPECT_EQ(boxedError<bool>("1"), "v: expected bool, got number");
  EXPECT_EQ(boxedError<bool>("0"), "v: expected bool, got number");
  EXPECT_EQ(boxedError<bool>(R"("true")"), "v: expected bool, got string");
  EXPECT_EQ(boxedError<bool>("null"), "v: expected bool, got null");
  EXPECT_EQ(boxedError<bool>("[]"), "v: expected bool, got array");
  EXPECT_EQ(boxedError<bool>("{}"), "v: expected bool, got object");
}

TEST(HlDecode, DoubleReadsAnyJsonNumber)
{
  EXPECT_EQ(boxed<double>("1.5").value.v, 1.5);
  EXPECT_EQ(boxed<double>("-0.25").value.v, -0.25);
  EXPECT_EQ(boxed<double>("1e-7").value.v, 1e-7);
  const auto whole = boxed<double>("5");
  ASSERT_TRUE(whole.ok()) << whole.error;
  EXPECT_EQ(whole.value.v, 5.0);
  const auto negative = boxed<double>("-3");
  ASSERT_TRUE(negative.ok()) << negative.error;
  EXPECT_EQ(negative.value.v, -3.0);
  const auto large = boxed<double>("18446744073709551615");
  ASSERT_TRUE(large.ok()) << large.error;
  EXPECT_DOUBLE_EQ(large.value.v, 18446744073709551615.0);
}

TEST(HlDecode, DoubleFromOtherJsonTypesIsAnError)
{
  EXPECT_EQ(boxedError<double>(R"("1.5")"), "v: expected number, got string");
  EXPECT_EQ(boxedError<double>("true"), "v: expected number, got bool");
  EXPECT_EQ(boxedError<double>("null"), "v: expected number, got null");
  EXPECT_EQ(boxedError<double>("[1.5]"), "v: expected number, got array");
  EXPECT_EQ(boxedError<double>("{}"), "v: expected number, got object");
}

TEST(HlDecode, Uint64AcceptsItsFullRange)
{
  EXPECT_EQ(boxed<uint64_t>("0").value.v, 0u);
  const auto ms = boxed<uint64_t>("1741886630493");
  ASSERT_TRUE(ms.ok()) << ms.error;
  EXPECT_EQ(ms.value.v, 1741886630493u);
  const auto max = boxed<uint64_t>("18446744073709551615");
  ASSERT_TRUE(max.ok()) << max.error;
  EXPECT_EQ(max.value.v, kUint64Max);
}

TEST(HlDecode, Uint64RejectsANegativeNumber)
{
  const auto r = boxed<uint64_t>("-1");
  EXPECT_FALSE(r.ok());
  EXPECT_TRUE(r.error.starts_with("v: ")) << r.error;
  EXPECT_EQ(r.value.v, 0u);
  EXPECT_FALSE(boxed<uint64_t>("-9223372036854775808").ok());
}

TEST(HlDecode, Uint64RejectsAFraction)
{
  const auto r = boxed<uint64_t>("1.5");
  EXPECT_FALSE(r.ok());
  EXPECT_TRUE(r.error.starts_with("v: ")) << r.error;
}

TEST(HlDecode, Uint64RejectsANumberAboveItsMax)
{
  const auto r = lrvx::hl::parse<Box<uint64_t>>(R"({"v":18446744073709551616})");
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.value.v, 0u);
}

TEST(HlDecode, Uint64FromOtherJsonTypesIsAnError)
{
  EXPECT_TRUE(isExpectedGot(boxedError<uint64_t>(R"("5")"), "v", "string"));
  EXPECT_TRUE(isExpectedGot(boxedError<uint64_t>("true"), "v", "bool"));
  EXPECT_TRUE(isExpectedGot(boxedError<uint64_t>("null"), "v", "null"));
  EXPECT_TRUE(isExpectedGot(boxedError<uint64_t>("[5]"), "v", "array"));
  EXPECT_TRUE(isExpectedGot(boxedError<uint64_t>("{}"), "v", "object"));
}

TEST(HlDecode, Int64AcceptsItsLimits)
{
  const auto max = boxed<int64_t>("9223372036854775807");
  ASSERT_TRUE(max.ok()) << max.error;
  EXPECT_EQ(max.value.v, kInt64Max);
  const auto min = boxed<int64_t>("-9223372036854775808");
  ASSERT_TRUE(min.ok()) << min.error;
  EXPECT_EQ(min.value.v, kInt64Min);
  EXPECT_EQ(boxed<int64_t>("-1").value.v, -1);
}

// One above the int64 maximum is still a valid JSON integer, so it reaches
// the rule and the rule has to refuse it.
TEST(HlDecode, Int64RejectsANumberAboveItsMax)
{
  const auto r = boxed<int64_t>("9223372036854775808");
  EXPECT_FALSE(r.ok());
  EXPECT_TRUE(r.error.starts_with("v: ")) << r.error;
  EXPECT_EQ(r.value.v, 0);
  EXPECT_FALSE(boxed<int64_t>("18446744073709551615").ok());
}

TEST(HlDecode, IntRange)
{
  const auto max = boxed<int>("2147483647");
  ASSERT_TRUE(max.ok()) << max.error;
  EXPECT_EQ(max.value.v, std::numeric_limits<int>::max());
  const auto min = boxed<int>("-2147483648");
  ASSERT_TRUE(min.ok()) << min.error;
  EXPECT_EQ(min.value.v, std::numeric_limits<int>::min());

  EXPECT_EQ(boxedError<int>("2147483648"), "v: integer out of range");
  EXPECT_EQ(boxedError<int>("-2147483649"), "v: integer out of range");
  EXPECT_EQ(boxedError<int>("1741886630493"), "v: integer out of range");
}

TEST(HlDecode, Int32Range)
{
  const auto max = boxed<int32_t>("2147483647");
  ASSERT_TRUE(max.ok()) << max.error;
  EXPECT_EQ(max.value.v, std::numeric_limits<int32_t>::max());
  const auto min = boxed<int32_t>("-2147483648");
  ASSERT_TRUE(min.ok()) << min.error;
  EXPECT_EQ(min.value.v, std::numeric_limits<int32_t>::min());

  EXPECT_EQ(boxedError<int32_t>("2147483648"), "v: integer out of range");
  EXPECT_EQ(boxedError<int32_t>("-2147483649"), "v: integer out of range");
}

TEST(HlDecode, NarrowSignedRange)
{
  EXPECT_EQ(boxed<int8_t>("127").value.v, 127);
  EXPECT_EQ(boxed<int8_t>("-128").value.v, -128);
  EXPECT_TRUE(boxed<int8_t>("-128").ok());
  EXPECT_EQ(boxedError<int8_t>("128"), "v: integer out of range");
  EXPECT_EQ(boxedError<int8_t>("-129"), "v: integer out of range");

  EXPECT_EQ(boxed<int16_t>("32767").value.v, 32767);
  EXPECT_EQ(boxed<int16_t>("-32768").value.v, -32768);
  EXPECT_EQ(boxedError<int16_t>("32768"), "v: integer out of range");
  EXPECT_EQ(boxedError<int16_t>("-32769"), "v: integer out of range");
}

TEST(HlDecode, NarrowUnsignedRange)
{
  EXPECT_EQ(boxed<uint8_t>("255").value.v, 255u);
  EXPECT_EQ(boxedError<uint8_t>("256"), "v: integer out of range");
  EXPECT_EQ(boxedError<uint8_t>("-1"), "v: integer out of range");

  EXPECT_EQ(boxed<uint16_t>("65535").value.v, 65535u);
  EXPECT_EQ(boxedError<uint16_t>("65536"), "v: integer out of range");

  const auto max = boxed<uint32_t>("4294967295");
  ASSERT_TRUE(max.ok()) << max.error;
  EXPECT_EQ(max.value.v, 4294967295u);
  EXPECT_TRUE(boxed<uint32_t>("0").ok());
  EXPECT_EQ(boxedError<uint32_t>("4294967296"), "v: integer out of range");
  EXPECT_EQ(boxedError<uint32_t>("-1"), "v: integer out of range");
}

// unsigned long and unsigned long long are both 64 bits here and only one is
// uint64_t; the other (size_t on some platform) must work too.
TEST(HlDecode, EveryUnsigned64BitTypeReadsASmallValue)
{
  const auto ul = boxed<unsigned long>("5");
  EXPECT_TRUE(ul.ok()) << ul.error;
  EXPECT_EQ(ul.value.v, 5u);

  const auto ull = boxed<unsigned long long>("5");
  EXPECT_TRUE(ull.ok()) << ull.error;
  EXPECT_EQ(ull.value.v, 5u);

  const auto sz = boxed<std::size_t>("1741886630493");
  EXPECT_TRUE(sz.ok()) << sz.error;
  EXPECT_EQ(sz.value.v, 1741886630493u);
}

TEST(HlDecode, EveryUnsigned64BitTypeReadsItsMaximum)
{
  const auto ul = boxed<unsigned long>("18446744073709551615");
  EXPECT_TRUE(ul.ok()) << ul.error;
  EXPECT_EQ(ul.value.v, std::numeric_limits<unsigned long>::max());

  const auto ull = boxed<unsigned long long>("18446744073709551615");
  EXPECT_TRUE(ull.ok()) << ull.error;
  EXPECT_EQ(ull.value.v, std::numeric_limits<unsigned long long>::max());
}

TEST(HlDecode, EverySigned64BitTypeReadsItsLimits)
{
  const auto l = boxed<long>("-9223372036854775808");
  EXPECT_TRUE(l.ok()) << l.error;
  EXPECT_EQ(l.value.v, std::numeric_limits<long>::min());

  const auto ll = boxed<long long>("9223372036854775807");
  EXPECT_TRUE(ll.ok()) << ll.error;
  EXPECT_EQ(ll.value.v, std::numeric_limits<long long>::max());
}

// Truncating 1.5 to 1 would hand the caller a value the venue never sent.
TEST(HlDecode, IntegerRejectsAFraction)
{
  const auto r = boxed<int>("1.5");
  EXPECT_FALSE(r.ok());
  EXPECT_TRUE(r.error.starts_with("v: ")) << r.error;
  EXPECT_EQ(r.value.v, 0);
  EXPECT_FALSE(boxed<int64_t>("-0.5").ok());
}

TEST(HlDecode, IntegerFromOtherJsonTypesIsAnError)
{
  EXPECT_TRUE(isExpectedGot(boxedError<int>(R"("5")"), "v", "string"));
  EXPECT_TRUE(isExpectedGot(boxedError<int>("true"), "v", "bool"));
  EXPECT_TRUE(isExpectedGot(boxedError<int>("null"), "v", "null"));
  EXPECT_TRUE(isExpectedGot(boxedError<int>("[5]"), "v", "array"));
  EXPECT_TRUE(isExpectedGot(boxedError<int>("{}"), "v", "object"));
  EXPECT_TRUE(isExpectedGot(boxedError<int64_t>(R"("5")"), "v", "string"));
}

TEST(HlDecode, JsonKeepsASubtreeAsMinifiedText)
{
  const auto r = lrvx::hl::parse<Subtrees>(R"({
    "object": { "x" : [1, 2, {"y": "z"}], "ok" : true, "none" : null },
    "array":  [ "a", [ ], { } ],
    "text":   "a \"quoted\" word",
    "integer": -42,
    "flag":   false
  })");
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_EQ(r.value.object.text, R"({"x":[1,2,{"y":"z"}],"ok":true,"none":null})");
  EXPECT_EQ(r.value.array.text, R"(["a",[],{}])");
  EXPECT_EQ(r.value.text.text, R"("a \"quoted\" word")");
  EXPECT_EQ(r.value.integer.text, "-42");
  EXPECT_EQ(r.value.flag.text, "false");
  EXPECT_TRUE(r.value.flag == Json{"false"});
}

TEST(HlDecode, VectorKeepsElementOrder)
{
  const auto r = boxed<std::vector<std::string>>(R"(["c","a","b"])");
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_EQ(r.value.v, (std::vector<std::string>{"c", "a", "b"}));

  const auto empty = boxed<std::vector<int>>("[]");
  ASSERT_TRUE(empty.ok()) << empty.error;
  EXPECT_TRUE(empty.value.v.empty());
}

TEST(HlDecode, VectorFromOtherJsonTypesIsAnError)
{
  EXPECT_EQ(boxedError<std::vector<int>>("{}"), "v: expected array, got object");
  EXPECT_EQ(boxedError<std::vector<int>>("5"), "v: expected array, got number");
  EXPECT_EQ(boxedError<std::vector<int>>(R"("[1]")"), "v: expected array, got string");
  EXPECT_EQ(boxedError<std::vector<int>>("null"), "v: expected array, got null");
  EXPECT_EQ(boxedError<std::vector<int>>("true"), "v: expected array, got bool");
}

TEST(HlDecode, VectorElementErrorCarriesTheIndex)
{
  EXPECT_EQ(boxedError<std::vector<std::string>>(R"(["a","b",3])"),
            "v[2]: expected string, got number");
  EXPECT_EQ(errorOf<std::vector<std::string>>(R"([7])"), "[0]: expected string, got number");
  EXPECT_EQ(errorOf<std::vector<std::vector<Decimal>>>(R"([["1"],["2",3]])"),
            "[1][1]: expected decimal string, got number");
}

TEST(HlDecode, VectorOfOptionalsTakesNulls)
{
  const auto r = boxed<std::vector<std::optional<Decimal>>>(R"(["1.5",null,"2.5"])");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.v.size(), 3u);
  ASSERT_TRUE(r.value.v[0].has_value());
  EXPECT_EQ(r.value.v[0]->text(), "1.5");
  EXPECT_FALSE(r.value.v[1].has_value());
  ASSERT_TRUE(r.value.v[2].has_value());
  EXPECT_EQ(r.value.v[2]->text(), "2.5");
}

TEST(HlDecode, MapReadsEveryKey)
{
  const auto r = boxed<std::map<std::string, int>>(R"({"b":2,"a":1,"c":3})");
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_EQ(r.value.v, (std::map<std::string, int>{{"a", 1}, {"b", 2}, {"c", 3}}));

  const auto empty = boxed<std::map<std::string, int>>("{}");
  ASSERT_TRUE(empty.ok()) << empty.error;
  EXPECT_TRUE(empty.value.v.empty());
}

TEST(HlDecode, MapWithACustomComparator)
{
  using Descending = std::map<std::string, Decimal, std::greater<>>;
  const auto r = boxed<Descending>(R"({"a":"1","c":"3","b":"2"})");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.v.size(), 3u);
  EXPECT_EQ(r.value.v.begin()->first, "c");
  EXPECT_EQ(r.value.v.begin()->second.text(), "3");
  EXPECT_EQ(r.value.v.rbegin()->first, "a");
}

TEST(HlDecode, MapFromOtherJsonTypesIsAnError)
{
  using Mids = std::map<std::string, Decimal>;
  EXPECT_EQ(boxedError<Mids>("[]"), "v: expected object, got array");
  EXPECT_EQ(boxedError<Mids>(R"("x")"), "v: expected object, got string");
  EXPECT_EQ(boxedError<Mids>("5"), "v: expected object, got number");
  EXPECT_EQ(boxedError<Mids>("null"), "v: expected object, got null");
}

TEST(HlDecode, MapValueErrorCarriesTheKey)
{
  using Mids = std::map<std::string, Decimal>;
  EXPECT_EQ(errorOf<Mids>(R"({"BTC":"97000.5","ETH":3400.1})"),
            "ETH: expected decimal string, got number");
  EXPECT_EQ(boxedError<Mids>(R"({"BTC":null})"), "v.BTC: expected decimal string, got null");
}

TEST(HlDecode, PairFromATwoElementArray)
{
  const auto r = boxed<std::pair<uint64_t, Decimal>>(R"([1741886630493,"0.0"])");
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_EQ(r.value.v.first, 1741886630493u);
  EXPECT_EQ(r.value.v.second.text(), "0.0");
}

TEST(HlDecode, TupleFromAFixedSizeArray)
{
  using Row = std::tuple<std::string, int, bool, Decimal>;
  const auto r = boxed<Row>(R"(["BTC",5,true,"97000.5"])");
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_EQ(std::get<0>(r.value.v), "BTC");
  EXPECT_EQ(std::get<1>(r.value.v), 5);
  EXPECT_TRUE(std::get<2>(r.value.v));
  EXPECT_EQ(std::get<3>(r.value.v).text(), "97000.5");
}

TEST(HlDecode, TupleShorterThanItsTypeIsAnError)
{
  using Point = std::pair<uint64_t, Decimal>;
  EXPECT_EQ(boxedError<Point>("[1]"), "v: expected array of at least 2, got 1");
  EXPECT_EQ(boxedError<Point>("[]"), "v: expected array of at least 2, got 0");

  using Row = std::tuple<std::string, int, bool>;
  EXPECT_EQ(boxedError<Row>(R"(["BTC",5])"), "v: expected array of at least 3, got 2");
  EXPECT_EQ(errorOf<std::vector<Point>>(R"([[1,"0.0"],[2]])"),
            "[1]: expected array of at least 2, got 1");
}

TEST(HlDecode, TupleIgnoresElementsPastItsLast)
{
  using Point = std::pair<uint64_t, Decimal>;
  const auto p = boxed<Point>(R"([7,"1.5","extra",{"more":true}])");
  ASSERT_TRUE(p.ok()) << p.error;
  EXPECT_EQ(p.value.v.first, 7u);
  EXPECT_EQ(p.value.v.second.text(), "1.5");

  using Row = std::tuple<std::string, int, bool>;
  const auto r = boxed<Row>(R"(["BTC",5,true,null])");
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_EQ(std::get<0>(r.value.v), "BTC");
  EXPECT_EQ(std::get<1>(r.value.v), 5);
  EXPECT_TRUE(std::get<2>(r.value.v));

  // The extra elements are skipped, not decoded: a wrong type among the ones
  // the tuple does read is still an error.
  EXPECT_EQ(boxedError<Point>(R"(["x","1.5","extra"])"),
            "v[0]: expected unsigned integer, got string");
}

TEST(HlDecode, TupleFromOtherJsonTypesIsAnError)
{
  using Point = std::pair<uint64_t, Decimal>;
  EXPECT_EQ(boxedError<Point>("{}"), "v: expected array, got object");
  EXPECT_EQ(boxedError<Point>(R"("1,0.0")"), "v: expected array, got string");
  EXPECT_EQ(boxedError<Point>("null"), "v: expected array, got null");
  EXPECT_EQ(boxedError<Point>("7"), "v: expected array, got number");
}

TEST(HlDecode, TupleElementErrorCarriesTheIndex)
{
  using Point = std::pair<uint64_t, Decimal>;
  EXPECT_EQ(boxedError<Point>("[1,0.0]"), "v[1]: expected decimal string, got number");
  EXPECT_EQ(errorOf<std::vector<Point>>(R"([[1,"0.0"],[2,null]])"),
            "[1][1]: expected decimal string, got null");

  using Named = std::pair<std::string, MarginSummary>;
  EXPECT_EQ(errorOf<std::vector<Named>>(
                R"([["day",{"accountValue":"1","totalNtlPos":"2","totalRawUsd":"3"}]])"),
            "[0][1].totalMarginUsed: missing");
}

TEST(HlSchema, ReadsMembersInAnyDocumentOrder)
{
  const auto r = lrvx::hl::parse<MarginSummary>(
      R"({"totalMarginUsed":"4","totalRawUsd":"3","accountValue":"1","totalNtlPos":"2"})");
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_EQ(r.value.accountValue.text(), "1");
  EXPECT_EQ(r.value.totalNtlPos.text(), "2");
  EXPECT_EQ(r.value.totalRawUsd.text(), "3");
  EXPECT_EQ(r.value.totalMarginUsed.text(), "4");
}

TEST(HlSchema, UnknownKeysAreIgnored)
{
  const auto r = lrvx::hl::parse<MarginSummary>(R"({
    "newScalar": 7,
    "accountValue": "1",
    "newObject": {"accountValue": 5, "deep": [1, {"x": null}]},
    "totalNtlPos": "2",
    "newArray": [1, "two", null],
    "totalRawUsd": "3",
    "newNull": null,
    "totalMarginUsed": "4",
    "newFlag": true
  })");
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_EQ(r.value.accountValue.text(), "1");
  EXPECT_EQ(r.value.totalMarginUsed.text(), "4");
}

TEST(HlSchema, IntegerWiderThan64BitsFailsTheDocumentAndSaysWhy)
{
  const std::string text = R"({"v":"x","totalSupply":123456789012345678901234567890})";
  const auto r = lrvx::hl::parse<Box<std::string>>(text);
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "unsupported number in JSON: " + text);
  EXPECT_EQ(r.value.v, "");

  // As a string, the form the venue sends, it is ignored like any unlisted key.
  const auto ok = lrvx::hl::parse<Box<std::string>>(
      R"({"v":"x","totalSupply":"123456789012345678901234567890"})");
  ASSERT_TRUE(ok.ok()) << ok.error;
  EXPECT_EQ(ok.value.v, "x");
}

TEST(HlSchema, HandWrittenRowsMapKeysToOtherMemberNames)
{
  const auto r = lrvx::hl::parse<Candle>(
      R"({"t":1681923600000,"T":1681924499999,"s":"BTC","i":"15m","o":"29295.0",
          "c":"29258.0","h":"29309.0","l":"29250.0","v":"0.98639","n":189})");
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_EQ(r.value.openTime, 1681923600000u);
  EXPECT_EQ(r.value.closeTime, 1681924499999u);
  EXPECT_EQ(r.value.symbol, "BTC");
  EXPECT_EQ(r.value.interval, "15m");
  EXPECT_EQ(r.value.open.text(), "29295.0");
  EXPECT_EQ(r.value.close.text(), "29258.0");
  EXPECT_EQ(r.value.high.text(), "29309.0");
  EXPECT_EQ(r.value.low.text(), "29250.0");
  EXPECT_EQ(r.value.volume.text(), "0.98639");
  EXPECT_EQ(r.value.trades, 189);
}

// "t" and "T" are two fields of the venue's candle; a key matched without
// regard to case would fill one from the other.
TEST(HlSchema, KeysAreCaseSensitive)
{
  EXPECT_EQ(errorOf<Candle>(R"({"t":1681923600000,"s":"BTC","i":"15m","o":"1","c":"1",
                                "h":"1","l":"1","v":"1","n":1})"),
            "T: missing");
  EXPECT_EQ(
      errorOf<MarginSummary>(
          R"({"AccountValue":"1","totalNtlPos":"2","totalRawUsd":"3","totalMarginUsed":"4"})"),
      "accountValue: missing");
}

TEST(HlSchema, MissingRequiredKeyAtTheRoot)
{
  EXPECT_EQ(
      errorOf<MarginSummary>(R"({"totalNtlPos":"2","totalRawUsd":"3","totalMarginUsed":"4"})"),
      "accountValue: missing");
  EXPECT_EQ(errorOf<MarginSummary>(R"({"accountValue":"1","totalNtlPos":"2","totalRawUsd":"3"})"),
            "totalMarginUsed: missing");
  EXPECT_EQ(errorOf<Box<int>>("{}"), "v: missing");
}

TEST(HlSchema, MissingRequiredKeyOneLevelDown)
{
  using Outer = Box<MarginSummary>;
  EXPECT_EQ(errorOf<Outer>(R"({"v":{"totalNtlPos":"2","totalRawUsd":"3","totalMarginUsed":"4"}})"),
            "v.accountValue: missing");
  EXPECT_EQ(errorOf<Box<Outer>>(
                R"({"v":{"v":{"accountValue":"1","totalRawUsd":"3","totalMarginUsed":"4"}}})"),
            "v.v.totalNtlPos: missing");
}

TEST(HlSchema, MissingRequiredKeyInsideAnArrayElement)
{
  using Summaries = std::vector<MarginSummary>;
  const char* doc = R"([
    {"accountValue":"1","totalNtlPos":"2","totalRawUsd":"3","totalMarginUsed":"4"},
    {"accountValue":"1","totalNtlPos":"2","totalMarginUsed":"4"}
  ])";
  EXPECT_EQ(errorOf<Summaries>(doc), "[1].totalRawUsd: missing");
  EXPECT_EQ(boxedError<Summaries>(doc), "v[1].totalRawUsd: missing");
}

// A null is not an absence: the key is there and holds the wrong thing.
TEST(HlSchema, NullIntoARequiredMemberIsAnError)
{
  EXPECT_EQ(
      errorOf<MarginSummary>(
          R"({"accountValue":null,"totalNtlPos":"2","totalRawUsd":"3","totalMarginUsed":"4"})"),
      "accountValue: expected decimal string, got null");
  EXPECT_EQ(boxedError<MarginSummary>("null"), "v: expected object, got null");
  using Point = std::pair<uint64_t, Decimal>;
  EXPECT_EQ(boxedError<Point>("null"), "v: expected array, got null");
  EXPECT_FALSE(boxed<int>("null").ok());
  EXPECT_FALSE(boxed<uint64_t>("null").ok());
}

TEST(HlSchema, NestedTypeFromOtherJsonTypesIsAnError)
{
  EXPECT_EQ(boxedError<MarginSummary>("[]"), "v: expected object, got array");
  EXPECT_EQ(boxedError<MarginSummary>(R"("x")"), "v: expected object, got string");
  EXPECT_EQ(boxedError<MarginSummary>("5"), "v: expected object, got number");
  EXPECT_EQ(boxedError<MarginSummary>("true"), "v: expected object, got bool");
  EXPECT_EQ(errorOf<MarginSummary>("[]"), "expected object, got array");
}

TEST(HlSchema, OptionalMembersMayBeAbsent)
{
  const auto r = lrvx::hl::parse<Optionals>(R"({"name":"n"})");
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_EQ(r.value.name, "n");
  EXPECT_FALSE(r.value.px.has_value());
  EXPECT_FALSE(r.value.oid.has_value());
  EXPECT_FALSE(r.value.cloid.has_value());
  EXPECT_FALSE(r.value.levels.has_value());
  EXPECT_FALSE(r.value.leverage.has_value());
}

TEST(HlSchema, OptionalMembersMayBeNull)
{
  const auto r = lrvx::hl::parse<Optionals>(
      R"({"name":"n","px":null,"oid":null,"cloid":null,"levels":null,"leverage":null})");
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_FALSE(r.value.px.has_value());
  EXPECT_FALSE(r.value.oid.has_value());
  EXPECT_FALSE(r.value.cloid.has_value());
  EXPECT_FALSE(r.value.levels.has_value());
  EXPECT_FALSE(r.value.leverage.has_value());
}

TEST(HlSchema, OptionalMembersHoldAPresentValue)
{
  const auto r = lrvx::hl::parse<Optionals>(R"({
    "name": "n", "px": "0.0", "oid": 0, "cloid": "",
    "levels": [], "leverage": {"type": "cross", "value": 20}
  })");
  ASSERT_TRUE(r.ok()) << r.error;
  // Zero, empty text and an empty array are values, not absences.
  ASSERT_TRUE(r.value.px.has_value());
  EXPECT_EQ(r.value.px->text(), "0.0");
  ASSERT_TRUE(r.value.oid.has_value());
  EXPECT_EQ(*r.value.oid, 0u);
  ASSERT_TRUE(r.value.cloid.has_value());
  EXPECT_EQ(*r.value.cloid, "");
  ASSERT_TRUE(r.value.levels.has_value());
  EXPECT_TRUE(r.value.levels->empty());
  ASSERT_TRUE(r.value.leverage.has_value());
  EXPECT_EQ(r.value.leverage->type, "cross");
  EXPECT_EQ(r.value.leverage->value, 20);
  EXPECT_FALSE(r.value.leverage->rawUsd.has_value());
}

// Optional excuses absence, not a wrong type.
TEST(HlSchema, OptionalMemberOfTheWrongTypeIsAnError)
{
  EXPECT_EQ(errorOf<Optionals>(R"({"name":"n","px":1.5})"),
            "px: expected decimal string, got number");
  EXPECT_EQ(errorOf<Optionals>(R"({"name":"n","cloid":7})"), "cloid: expected string, got number");
  EXPECT_TRUE(
      isExpectedGot(errorOf<Optionals>(R"({"name":"n","levels":[1,"2"]})"), "levels[1]", "string"));
  EXPECT_EQ(errorOf<Optionals>(R"({"name":"n","leverage":{"type":"cross"}})"),
            "leverage.value: missing");
  EXPECT_EQ(errorOf<Optionals>(R"({"name":"n","leverage":[]})"),
            "leverage: expected object, got array");
}

TEST(HlSchema, OptionalDoesNotExcuseARequiredSibling)
{
  EXPECT_EQ(errorOf<Optionals>(R"({"px":"1.5"})"), "name: missing");
}

// What the target held before must not survive decode().
TEST(HlSchema, DecodingIntoAUsedValueLeavesNothingBehind)
{
  simdjson::dom::parser parser;
  simdjson::dom::element first;
  ASSERT_EQ(
      parser.parse(std::string{R"({"px":"1.5","levels":[1,2,3],"mids":{"BTC":"1","ETH":"2"}})"})
          .get(first),
      simdjson::SUCCESS);
  Reused value;
  std::string err;
  ASSERT_TRUE(lrvx::hl::decode(first, value, err)) << err;
  ASSERT_TRUE(value.px.has_value());
  ASSERT_EQ(value.levels.size(), 3u);
  ASSERT_EQ(value.mids.size(), 2u);

  simdjson::dom::parser parser2;
  simdjson::dom::element second;
  ASSERT_EQ(parser2.parse(std::string{R"({"levels":[9],"mids":{"SOL":"3"}})"}).get(second),
            simdjson::SUCCESS);
  ASSERT_TRUE(lrvx::hl::decode(second, value, err)) << err;
  EXPECT_FALSE(value.px.has_value());
  EXPECT_EQ(value.levels, (std::vector<int>{9}));
  ASSERT_EQ(value.mids.size(), 1u);
  EXPECT_EQ(value.mids.begin()->first, "SOL");
}

TEST(HlSchema, DecodeReadsASubElementAndPathsStartThere)
{
  simdjson::dom::parser parser;
  simdjson::dom::element root;
  ASSERT_EQ(parser.parse(std::string{kClearinghouseState}).get(root), simdjson::SUCCESS);

  simdjson::dom::element sub;
  ASSERT_EQ(root["crossMarginSummary"].get(sub), simdjson::SUCCESS);
  MarginSummary summary;
  std::string err;
  ASSERT_TRUE(lrvx::hl::decode(sub, summary, err)) << err;
  EXPECT_TRUE(err.empty());
  EXPECT_EQ(summary.accountValue.text(), "13104.514502");

  simdjson::dom::element time;
  ASSERT_EQ(root["time"].get(time), simdjson::SUCCESS);
  EXPECT_FALSE(lrvx::hl::decode(time, summary, err));
  EXPECT_EQ(err, "expected object, got number");

  simdjson::dom::element leverageElement;
  ASSERT_EQ(root["assetPositions"].at(1)["position"]["leverage"].get(leverageElement),
            simdjson::SUCCESS);
  Leverage leverage;
  err.clear();
  ASSERT_TRUE(lrvx::hl::decode(leverageElement, leverage, err)) << err;
  EXPECT_EQ(leverage.type, "isolated");
  EXPECT_EQ(leverage.value, 3);

  // One required key missing below the element handed in: the path names the
  // key and nothing above the element.
  simdjson::dom::parser parser2;
  simdjson::dom::element outer;
  ASSERT_EQ(parser2.parse(std::string{R"({"outer":{"type":"cross"}})"}).get(outer),
            simdjson::SUCCESS);
  simdjson::dom::element inner;
  ASSERT_EQ(outer["outer"].get(inner), simdjson::SUCCESS);
  err.clear();
  EXPECT_FALSE(lrvx::hl::decode(inner, leverage, err));
  EXPECT_EQ(err, "value: missing");
}

TEST(HlParse, SuccessHasNoError)
{
  const auto r = lrvx::hl::parse<Box<std::string>>(R"({"v":"x"})");
  EXPECT_TRUE(r.ok());
  EXPECT_TRUE(static_cast<bool>(r));
  EXPECT_EQ(r.error, "");
  EXPECT_EQ(r.value.v, "x");
}

TEST(HlParse, ScalarAndArrayRoots)
{
  EXPECT_EQ(lrvx::hl::parse<uint64_t>("1741886630493").value, 1741886630493u);
  EXPECT_EQ(lrvx::hl::parse<std::string>(R"("ok")").value, "ok");
  EXPECT_EQ(lrvx::hl::parse<Decimal>(R"("0.5")").value.text(), "0.5");
  EXPECT_TRUE(lrvx::hl::parse<bool>("true").value);
  EXPECT_EQ(lrvx::hl::parse<std::vector<int>>("[1,2,3]").value, (std::vector<int>{1, 2, 3}));
  const auto none = lrvx::hl::parse<std::optional<Decimal>>("null");
  EXPECT_TRUE(none.ok()) << none.error;
  EXPECT_FALSE(none.value.has_value());
}

// An error at the root has no field to name, so it is the message alone.
TEST(HlParse, RootOfTheWrongTypeHasNoPath)
{
  EXPECT_EQ(errorOf<MarginSummary>("null"), "expected object, got null");
  EXPECT_EQ(errorOf<MarginSummary>(R"("Unknown user")"), "expected object, got string");
  EXPECT_EQ(errorOf<std::vector<int>>("{}"), "expected array, got object");
  EXPECT_EQ(errorOf<std::string>("5"), "expected string, got number");
  EXPECT_EQ(errorOf<Decimal>("5.5"), "expected decimal string, got number");
  EXPECT_EQ(errorOf<bool>("null"), "expected bool, got null");
}

// The venue answers some failures with a plain sentence.
TEST(HlParse, PlainSentenceIsReportedWithItsText)
{
  const auto r =
      lrvx::hl::parse<MarginSummary>("Failed to deserialize the JSON body into the target type");
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "not JSON: Failed to deserialize the JSON body into the target type");
  EXPECT_TRUE(r.value.accountValue.empty());
}

// Sentences that open with a token JSON also knows.
TEST(HlParse, SentenceStartingLikeJsonIsStillNotJson)
{
  EXPECT_EQ(errorOf<MarginSummary>("429 Too Many Requests"), "not JSON: 429 Too Many Requests");
  EXPECT_EQ(errorOf<bool>("true story"), "not JSON: true story");
  EXPECT_EQ(errorOf<std::optional<int>>("null and void"), "not JSON: null and void");
  EXPECT_EQ(errorOf<MarginSummary>("<html><body>502 Bad Gateway</body></html>"),
            "not JSON: <html><body>502 Bad Gateway</body></html>");
}

TEST(HlParse, LongNonJsonTextIsCutToItsFirstBytes)
{
  std::string text;
  for (int i = 0; text.size() < 1000; ++i)
  {
    text += "upstream line " + std::to_string(i) + "; ";
  }
  const auto r = lrvx::hl::parse<MarginSummary>(text);
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "not JSON: " + text.substr(0, 200));
}

TEST(HlParse, EmptyDocument)
{
  const auto r = lrvx::hl::parse<MarginSummary>("");
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "not JSON: ");

  const auto fromNull = lrvx::hl::parse<MarginSummary>(std::string_view{});
  EXPECT_FALSE(fromNull.ok());
  EXPECT_EQ(fromNull.error, "not JSON: ");
}

TEST(HlParse, WhitespaceOnlyDocument)
{
  EXPECT_EQ(errorOf<MarginSummary>("  \n\t "), "not JSON:   \n\t ");
}

TEST(HlParse, InvalidJson)
{
  EXPECT_EQ(errorOf<Box<Decimal>>(R"({"v":"1.5")"), R"(not JSON: {"v":"1.5")");
  EXPECT_EQ(errorOf<Box<Decimal>>(R"({"v":"1.5",})"), R"(not JSON: {"v":"1.5",})");
  EXPECT_EQ(errorOf<Box<Decimal>>(R"({"v":})"), R"(not JSON: {"v":})");
  EXPECT_EQ(errorOf<Box<Decimal>>(R"({v:"1.5"})"), R"(not JSON: {v:"1.5"})");
  EXPECT_EQ(errorOf<Box<Decimal>>(R"({"v":"1.5)"), R"(not JSON: {"v":"1.5)");
  EXPECT_EQ(errorOf<std::vector<int>>("[1,2"), "not JSON: [1,2");
  EXPECT_EQ(errorOf<Box<Decimal>>(R"({"v":"1"}{"v":"2"})"), R"(not JSON: {"v":"1"}{"v":"2"})");
}

// A view is a length, not a terminator: bytes past it are another message.
TEST(HlParse, ReadsOnlyTheBytesOfTheView)
{
  const std::string buffer = R"({"v":"1.5"}{"v":"garbage that follows in the same buffer)";
  const auto r = lrvx::hl::parse<Box<Decimal>>(std::string_view{buffer}.substr(0, 11));
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_EQ(r.value.v.text(), "1.5");
}

// Members read before the failing one do not leak out next to the error.
TEST(HlParse, FailureLeavesNoPartialValue)
{
  const auto r = lrvx::hl::parse<MarginSummary>(
      R"({"accountValue":"1","totalNtlPos":"2","totalRawUsd":3,"totalMarginUsed":"4"})");
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "totalRawUsd: expected decimal string, got number");
  EXPECT_TRUE(r.value.accountValue.empty());
  EXPECT_TRUE(r.value.totalNtlPos.empty());
  EXPECT_TRUE(r.value.totalMarginUsed.empty());

  const auto list = lrvx::hl::parse<std::vector<int>>(R"([1,2,"3"])");
  EXPECT_FALSE(list.ok());
  EXPECT_TRUE(list.value.empty());
}

TEST(HlDocuments, ClearinghouseState)
{
  const auto r = lrvx::hl::parse<ClearinghouseState>(kClearinghouseState);
  ASSERT_TRUE(r.ok()) << r.error;
  const ClearinghouseState& s = r.value;

  EXPECT_EQ(s.marginSummary.accountValue.text(), "13109.482328");
  EXPECT_EQ(s.marginSummary.totalNtlPos.text(), "12003.01");
  EXPECT_EQ(s.marginSummary.totalRawUsd.text(), "1106.472328");
  EXPECT_EQ(s.marginSummary.totalMarginUsed.text(), "600.1505");
  EXPECT_EQ(s.crossMarginSummary.accountValue.text(), "13104.514502");
  EXPECT_EQ(s.crossMarginSummary.totalMarginUsed.text(), "595.15");
  EXPECT_EQ(s.crossMaintenanceMarginUsed.text(), "300.075");
  EXPECT_EQ(s.withdrawable.text(), "12509.331828");
  EXPECT_EQ(s.time, 1708622398623u);

  ASSERT_EQ(s.assetPositions.size(), 2u);
  const Position& eth = s.assetPositions[0].position;
  EXPECT_EQ(s.assetPositions[0].type, "oneWay");
  EXPECT_EQ(eth.coin, "ETH");
  EXPECT_EQ(eth.szi.text(), "0.0335");
  EXPECT_EQ(eth.leverage.type, "cross");
  EXPECT_EQ(eth.leverage.value, 20);
  EXPECT_FALSE(eth.leverage.rawUsd.has_value());
  ASSERT_TRUE(eth.entryPx.has_value());
  EXPECT_EQ(eth.entryPx->text(), "2986.3");
  EXPECT_EQ(eth.unrealizedPnl.text(), "-0.0134");
  EXPECT_FALSE(eth.liquidationPx.has_value());
  EXPECT_EQ(eth.maxLeverage, 50);
  EXPECT_EQ(eth.cumFunding.allTime.text(), "514.085417");

  const Position& pepe = s.assetPositions[1].position;
  EXPECT_EQ(pepe.coin, "kPEPE");
  EXPECT_EQ(pepe.szi.text(), "-125000.0");
  EXPECT_EQ(pepe.leverage.type, "isolated");
  EXPECT_EQ(pepe.leverage.value, 3);
  ASSERT_TRUE(pepe.leverage.rawUsd.has_value());
  EXPECT_EQ(pepe.leverage.rawUsd->text(), "1650.25");
  ASSERT_TRUE(pepe.liquidationPx.has_value());
  EXPECT_EQ(pepe.liquidationPx->text(), "0.012873");
  EXPECT_EQ(pepe.cumFunding.sinceChange.text(), "-0.1");

  // The text converts where the field's range allows it.
  ASSERT_TRUE(s.marginSummary.accountValue.volume().has_value());
  EXPECT_EQ(s.marginSummary.accountValue.volume()->raw(), 1310948232800);
  ASSERT_TRUE(pepe.szi.quantity().has_value());
  EXPECT_EQ(pepe.szi.quantity()->raw(), -12500000000000);
  ASSERT_TRUE(eth.entryPx->price().has_value());
  EXPECT_EQ(eth.entryPx->price()->raw(), 298630000000);
}

// The error example in decode()'s comment, on a full document.
TEST(HlDocuments, ClearinghouseStateWithANumberWhereADecimalBelongs)
{
  const std::string numeric =
      R"({"accountValue":13109.48,"totalNtlPos":"2","totalRawUsd":"3","totalMarginUsed":"4"})";
  EXPECT_EQ(errorOf<ClearinghouseState>(stateDoc(numeric, kSummary, "")),
            "marginSummary.accountValue: expected decimal string, got number");
  EXPECT_EQ(errorOf<ClearinghouseState>(stateDoc(kSummary, numeric, "")),
            "crossMarginSummary.accountValue: expected decimal string, got number");
}

// Each document is complete except for the one key, so the error cannot be
// about anything else.
TEST(HlDocuments, ClearinghouseStateMissingKeysAtEachDepth)
{
  ASSERT_TRUE(lrvx::hl::parse<ClearinghouseState>(stateDoc(kSummary, kSummary, "")).ok());

  // Depth 0.
  EXPECT_EQ(errorOf<ClearinghouseState>(std::string{R"({"marginSummary":)"} + kSummary +
                                        R"(,"crossMarginSummary":)" + kSummary +
                                        R"(,"crossMaintenanceMarginUsed":"1","assetPositions":[],
                                            "time":1})"),
            "withdrawable: missing");

  // Depth 1.
  const std::string shortSummary = R"({"accountValue":"1","totalNtlPos":"2","totalRawUsd":"3"})";
  EXPECT_EQ(errorOf<ClearinghouseState>(stateDoc(kSummary, shortSummary, "")),
            "crossMarginSummary.totalMarginUsed: missing");
  EXPECT_EQ(errorOf<ClearinghouseState>(stateDoc(shortSummary, kSummary, "")),
            "marginSummary.totalMarginUsed: missing");

  // Inside an array element, two and three objects down.
  const std::string position = R"({"coin":"ETH","szi":"1","leverage":{"type":"cross","value":20},
      "positionValue":"1","unrealizedPnl":"0","marginUsed":"1","maxLeverage":50,
      "cumFunding":{"allTime":"0","sinceOpen":"0","sinceChange":"0"}})";
  const std::string noCoin = R"({"szi":"1","leverage":{"type":"cross","value":20},
      "positionValue":"1","unrealizedPnl":"0","marginUsed":"1","maxLeverage":50,
      "cumFunding":{"allTime":"0","sinceOpen":"0","sinceChange":"0"}})";
  const std::string noSinceOpen =
      R"({"coin":"ETH","szi":"1","leverage":{"type":"cross","value":20},
      "positionValue":"1","unrealizedPnl":"0","marginUsed":"1","maxLeverage":50,
      "cumFunding":{"allTime":"0","sinceChange":"0"}})";
  const auto element = [](const std::string& p)
  {
    return R"({"type":"oneWay","position":)" + p + "}";
  };

  ASSERT_TRUE(
      lrvx::hl::parse<ClearinghouseState>(stateDoc(kSummary, kSummary, element(position))).ok());
  EXPECT_EQ(errorOf<ClearinghouseState>(
                stateDoc(kSummary, kSummary, element(position) + "," + element(noCoin))),
            "assetPositions[1].position.coin: missing");
  EXPECT_EQ(errorOf<ClearinghouseState>(
                stateDoc(kSummary, kSummary,
                         element(position) + "," + element(position) + "," + element(noSinceOpen))),
            "assetPositions[2].position.cumFunding.sinceOpen: missing");
  EXPECT_EQ(errorOf<ClearinghouseState>(stateDoc(kSummary, kSummary, R"({"type":"oneWay"})")),
            "assetPositions[0].position: missing");
}

TEST(HlDocuments, HistoryOfTimestampAndDecimalPairs)
{
  const auto r = lrvx::hl::parse<History>(
      R"([[1741886630493, "0.0"], [1741895270493, "125.5"], [1741903910493, "-3.25"]])");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.size(), 3u);
  EXPECT_EQ(r.value[0].first, 1741886630493u);
  EXPECT_EQ(r.value[0].second.text(), "0.0");
  EXPECT_EQ(r.value[1].first, 1741895270493u);
  EXPECT_EQ(r.value[1].second.text(), "125.5");
  EXPECT_EQ(r.value[2].first, 1741903910493u);
  EXPECT_EQ(r.value[2].second.text(), "-3.25");
}

TEST(HlDocuments, PortfolioListOfNamedPeriods)
{
  const auto r = lrvx::hl::parse<Portfolio>(R"([
    ["day", {
      "accountValueHistory": [[1741886630493, "0.0"], [1741895270493, "100.0"]],
      "pnlHistory": [[1741886630493, "0.0"], [1741895270493, "-1.25"]],
      "vlm": "2500.0"
    }],
    ["week", {
      "accountValueHistory": [[1741368230493, "0.0"]],
      "pnlHistory": [],
      "vlm": "0.0"
    }]
  ])");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.size(), 2u);

  EXPECT_EQ(r.value[0].first, "day");
  const PortfolioPeriod& day = r.value[0].second;
  ASSERT_EQ(day.accountValueHistory.size(), 2u);
  EXPECT_EQ(day.accountValueHistory[1].first, 1741895270493u);
  EXPECT_EQ(day.accountValueHistory[1].second.text(), "100.0");
  ASSERT_EQ(day.pnlHistory.size(), 2u);
  EXPECT_EQ(day.pnlHistory[1].second.text(), "-1.25");
  EXPECT_EQ(day.vlm.text(), "2500.0");

  EXPECT_EQ(r.value[1].first, "week");
  const PortfolioPeriod& week = r.value[1].second;
  ASSERT_EQ(week.accountValueHistory.size(), 1u);
  EXPECT_EQ(week.accountValueHistory[0].first, 1741368230493u);
  EXPECT_TRUE(week.pnlHistory.empty());
  EXPECT_EQ(week.vlm.text(), "0.0");
}

TEST(HlDocuments, PortfolioErrorPathRunsThroughPairsAndKeys)
{
  EXPECT_EQ(errorOf<Portfolio>(R"([
    ["day", {"accountValueHistory": [], "pnlHistory": [], "vlm": "0.0"}],
    ["week", {"accountValueHistory": [[1, "0.0"], [2, 0.0]], "pnlHistory": [], "vlm": "0.0"}]
  ])"),
            "[1][1].accountValueHistory[1][1]: expected decimal string, got number");
  EXPECT_EQ(errorOf<Portfolio>(R"([["day", {"accountValueHistory": [], "pnlHistory": []}]])"),
            "[0][1].vlm: missing");
  EXPECT_EQ(errorOf<Portfolio>(R"([["day"]])"), "[0]: expected array of at least 2, got 1");
}

TEST(HlDocuments, AllMidsIntoAMap)
{
  using Mids = std::map<std::string, Decimal>;
  const auto r = lrvx::hl::parse<Mids>(
      R"({"BTC":"97000.5","ETH":"3400.15","@107":"0.00123","kPEPE":"0.012345","PURR/USDC":"0.2"})");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.size(), 5u);
  EXPECT_EQ(r.value.at("BTC").text(), "97000.5");
  EXPECT_EQ(r.value.at("ETH").text(), "3400.15");
  EXPECT_EQ(r.value.at("@107").text(), "0.00123");
  EXPECT_EQ(r.value.at("kPEPE").text(), "0.012345");
  EXPECT_EQ(r.value.at("PURR/USDC").text(), "0.2");

  ASSERT_TRUE(r.value.at("BTC").price().has_value());
  EXPECT_EQ(r.value.at("BTC").price()->raw(), 9700050000000);
}

TEST(HlCustomDecode, HookReadsAScalarInsideASchema)
{
  const auto r = lrvx::hl::parse<std::vector<Fill>>(R"([
    {"coin":"BTC","px":"97000.5","sz":"0.001","side":"B","time":1741886630493},
    {"coin":"ETH","px":"3400.1","sz":"1.5","side":"A","liquidatedSide":"B","time":1741886630494},
    {"coin":"SOL","px":"150.0","sz":"2","side":"A","liquidatedSide":null,"time":1741886630495}
  ])");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.size(), 3u);
  EXPECT_EQ(r.value[0].side, FillSide::Buy);
  EXPECT_FALSE(r.value[0].liquidatedSide.has_value());
  EXPECT_EQ(r.value[1].side, FillSide::Sell);
  ASSERT_TRUE(r.value[1].liquidatedSide.has_value());
  EXPECT_EQ(*r.value[1].liquidatedSide, FillSide::Buy);
  EXPECT_FALSE(r.value[2].liquidatedSide.has_value());
}

TEST(HlCustomDecode, HookMessageGetsThePath)
{
  EXPECT_EQ(errorOf<Fill>(R"({"coin":"BTC","px":"1","sz":"1","side":"S","time":1})"),
            "side: expected side B or A");
  EXPECT_EQ(errorOf<Fill>(R"({"coin":"BTC","px":"1","sz":"1","side":1,"time":1})"),
            "side: expected side B or A");
  EXPECT_EQ(
      errorOf<Fill>(R"({"coin":"BTC","px":"1","sz":"1","side":"B","liquidatedSide":"x","time":1})"),
      "liquidatedSide: expected side B or A");
  EXPECT_EQ(errorOf<Fill>(R"({"coin":"BTC","px":"1","sz":"1","time":1})"), "side: missing");
  EXPECT_EQ(errorOf<std::vector<FillSide>>(R"(["B","A","?"])"), "[2]: expected side B or A");
  EXPECT_EQ(errorOf<FillSide>(R"("?")"), "expected side B or A");
}

TEST(HlCustomDecode, UnionTaggedByAKey)
{
  const auto r = lrvx::hl::parse<Ledger>(R"({"updates":[
    {"time":1741886630493,"hash":"0xaa","delta":{"type":"deposit","usdc":"100.0"}},
    {"time":1741886630494,"hash":"0xbb",
     "delta":{"type":"withdraw","usdc":"50.0","nonce":1741886630000,"fee":"1.0"}},
    {"time":1741886630495,"hash":"0xcc",
     "delta":{"type":"accountClassTransfer","usdc":"25.5","toPerp":true}}
  ]})");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.updates.size(), 3u);

  const auto* deposit = std::get_if<Deposit>(&r.value.updates[0].delta.body);
  ASSERT_NE(deposit, nullptr);
  EXPECT_EQ(deposit->usdc.text(), "100.0");
  EXPECT_EQ(r.value.updates[0].hash, "0xaa");

  const auto* withdraw = std::get_if<Withdraw>(&r.value.updates[1].delta.body);
  ASSERT_NE(withdraw, nullptr);
  EXPECT_EQ(withdraw->usdc.text(), "50.0");
  EXPECT_EQ(withdraw->nonce, 1741886630000u);
  EXPECT_EQ(withdraw->fee.text(), "1.0");

  const auto* transfer = std::get_if<ClassTransfer>(&r.value.updates[2].delta.body);
  ASSERT_NE(transfer, nullptr);
  EXPECT_EQ(transfer->usdc.text(), "25.5");
  EXPECT_TRUE(transfer->toPerp);
  EXPECT_EQ(r.value.updates[2].time, 1741886630495u);
}

// A path the hook got from a nested decode() is extended, not wrapped as a
// message.
TEST(HlCustomDecode, NestedDecodeErrorInsideAVectorKeepsOnePath)
{
  EXPECT_EQ(errorOf<Ledger>(R"({"updates":[
    {"time":1,"hash":"0xaa","delta":{"type":"deposit","usdc":"100.0"}},
    {"time":2,"hash":"0xbb","delta":{"type":"withdraw","usdc":"50.0","nonce":7}}
  ]})"),
            "updates[1].delta.fee: missing");
  EXPECT_EQ(errorOf<Ledger>(R"({"updates":[
    {"time":1,"hash":"0xaa","delta":{"type":"deposit","usdc":100.0}}
  ]})"),
            "updates[0].delta.usdc: expected decimal string, got number");
  EXPECT_EQ(errorOf<std::vector<Delta>>(
                R"([{"type":"deposit","usdc":"1"},{"type":"accountClassTransfer","usdc":"1"}])"),
            "[1].toPerp: missing");
}

TEST(HlCustomDecode, HookOwnMessageInsideAVector)
{
  EXPECT_EQ(errorOf<Ledger>(R"({"updates":[
    {"time":1,"hash":"0xaa","delta":{"type":"deposit","usdc":"100.0"}},
    {"time":2,"hash":"0xbb","delta":{"type":"deposit","usdc":"100.0"}},
    {"time":3,"hash":"0xcc","delta":{"type":"spotGenesis","token":"PURR"}}
  ]})"),
            "updates[2].delta: unknown delta type");
  EXPECT_EQ(errorOf<Ledger>(R"({"updates":[{"time":1,"hash":"0xaa","delta":{"usdc":"1"}}]})"),
            "updates[0].delta: no type tag");
  EXPECT_EQ(errorOf<Ledger>(R"({"updates":[{"time":1,"hash":"0xaa","delta":"deposit"}]})"),
            "updates[0].delta: no type tag");
  EXPECT_EQ(errorOf<std::vector<Delta>>(R"([{"type":"deposit","usdc":"1"},{"type":"x"}])"),
            "[1]: unknown delta type");
  EXPECT_EQ(errorOf<Delta>(R"({"type":"x"})"), "unknown delta type");
}

TEST(HlJsonWriter, EmptyObjectAndEmptyArray)
{
  EXPECT_EQ(JsonObject().str(), "{}");
  EXPECT_EQ(JsonArray().str(), "[]");
  EXPECT_TRUE(Doc{JsonObject().str()}.ok);
  EXPECT_TRUE(Doc{JsonArray().str()}.ok);
}

// The action hash is computed over this order, so it is the order of the
// calls: not sorted, not grouped by type.
TEST(HlJsonWriter, KeysKeepInsertionOrder)
{
  JsonObject o;
  o.add("zeta", "1")
      .add("alpha", true)
      .add("mid", 3)
      .addNull("beta")
      .addRaw("aa", "[]")
      .add("a", "x");
  const std::string text = o.str();
  EXPECT_EQ(text, R"({"zeta":"1","alpha":true,"mid":3,"beta":null,"aa":[],"a":"x"})");

  Doc doc{text};
  ASSERT_TRUE(doc.ok);
  EXPECT_EQ(keysOf(doc.root),
            (std::vector<std::string>{"zeta", "alpha", "mid", "beta", "aa", "a"}));
}

TEST(HlJsonWriter, AddReturnsTheSameObject)
{
  JsonObject o;
  EXPECT_EQ(&o.add("a", 1), &o);
  EXPECT_EQ(&o.addNull("b"), &o);
  EXPECT_EQ(&o.addRaw("c", "[]"), &o);
  EXPECT_EQ(&o.addIf(false, "d", 1), &o);
  EXPECT_EQ(&o.addOpt("e", std::optional<int>{}), &o);

  JsonArray a;
  EXPECT_EQ(&a.add("x"), &a);
  EXPECT_EQ(&a.add(int64_t{1}), &a);
  EXPECT_EQ(&a.addRaw("{}"), &a);
}

TEST(HlJsonWriter, AddStringOverloads)
{
  const std::string owned = "owned";
  const char* pointer = "pointer";
  const std::string text = JsonObject()
                               .add("view", std::string_view{"view"})
                               .add("literal", "literal")
                               .add("pointer", pointer)
                               .add("owned", owned)
                               .add("empty", "")
                               .str();
  EXPECT_EQ(
      text,
      R"({"view":"view","literal":"literal","pointer":"pointer","owned":"owned","empty":""})");

  Doc doc{text};
  ASSERT_TRUE(doc.ok);
  EXPECT_EQ(stringAt(doc.root, "view"), "view");
  EXPECT_EQ(stringAt(doc.root, "literal"), "literal");
  EXPECT_EQ(stringAt(doc.root, "pointer"), "pointer");
  EXPECT_EQ(stringAt(doc.root, "owned"), "owned");
  EXPECT_EQ(stringAt(doc.root, "empty"), "");
}

TEST(HlJsonWriter, AddBool)
{
  const std::string text = JsonObject().add("yes", true).add("no", false).str();
  EXPECT_EQ(text, R"({"yes":true,"no":false})");

  Doc doc{text};
  ASSERT_TRUE(doc.ok);
  bool yes = false;
  bool no = true;
  ASSERT_EQ(doc.root["yes"].get(yes), simdjson::SUCCESS);
  ASSERT_EQ(doc.root["no"].get(no), simdjson::SUCCESS);
  EXPECT_TRUE(yes);
  EXPECT_FALSE(no);
}

TEST(HlJsonWriter, AddIntegers)
{
  const std::string text = JsonObject()
                               .add("int", -7)
                               .add("zero", 0)
                               .add("intMax", std::numeric_limits<int>::max())
                               .add("intMin", std::numeric_limits<int>::min())
                               .add("i64", int64_t{1741886630493})
                               .add("i64Max", kInt64Max)
                               .add("i64Min", kInt64Min)
                               .add("u64", uint64_t{42})
                               .add("u64Max", kUint64Max)
                               .str();
  EXPECT_EQ(text,
            R"({"int":-7,"zero":0,"intMax":2147483647,"intMin":-2147483648,"i64":1741886630493,)"
            R"("i64Max":9223372036854775807,"i64Min":-9223372036854775808,"u64":42,)"
            R"("u64Max":18446744073709551615})");

  Doc doc{text};
  ASSERT_TRUE(doc.ok);
  int64_t i64Min = 0;
  ASSERT_EQ(doc.root["i64Min"].get(i64Min), simdjson::SUCCESS);
  EXPECT_EQ(i64Min, kInt64Min);
  int64_t i64Max = 0;
  ASSERT_EQ(doc.root["i64Max"].get(i64Max), simdjson::SUCCESS);
  EXPECT_EQ(i64Max, kInt64Max);
  uint64_t u64Max = 0;
  ASSERT_EQ(doc.root["u64Max"].get(u64Max), simdjson::SUCCESS);
  EXPECT_EQ(u64Max, kUint64Max);
  int64_t small = 0;
  ASSERT_EQ(doc.root["int"].get(small), simdjson::SUCCESS);
  EXPECT_EQ(small, -7);
}

// The venue takes prices and sizes as decimal strings, and a Decimal is that
// text: it goes out quoted and unchanged, trailing zeros included.
TEST(HlJsonWriter, AddDecimalWritesItsTextAsAString)
{
  const std::string text =
      JsonObject().add("p", Decimal{"97000.50"}).add("s", Decimal{"0.001"}).str();
  EXPECT_EQ(text, R"({"p":"97000.50","s":"0.001"})");

  Doc doc{text};
  ASSERT_TRUE(doc.ok);
  EXPECT_EQ(stringAt(doc.root, "p"), "97000.50");
  EXPECT_EQ(stringAt(doc.root, "s"), "0.001");
}

TEST(HlJsonWriter, AddNull)
{
  const std::string text = JsonObject().add("a", 1).addNull("vaultAddress").str();
  EXPECT_EQ(text, R"({"a":1,"vaultAddress":null})");

  Doc doc{text};
  ASSERT_TRUE(doc.ok);
  EXPECT_TRUE(doc.root["vaultAddress"].is_null());
}

TEST(HlJsonWriter, AddRawInsertsJsonVerbatim)
{
  const std::string text = JsonObject()
                               .addRaw("object", R"({"limit":{"tif":"Gtc"}})")
                               .addRaw("array", R"([1,"two",null])")
                               .addRaw("number", "0.5")
                               .addRaw("flag", "true")
                               .str();
  EXPECT_EQ(
      text,
      R"({"object":{"limit":{"tif":"Gtc"}},"array":[1,"two",null],"number":0.5,"flag":true})");

  Doc doc{text};
  ASSERT_TRUE(doc.ok);
  EXPECT_EQ(keysOf(doc.root), (std::vector<std::string>{"object", "array", "number", "flag"}));
  std::string_view tif;
  ASSERT_EQ(doc.root["object"]["limit"]["tif"].get(tif), simdjson::SUCCESS);
  EXPECT_EQ(tif, "Gtc");
  double number = 0.0;
  ASSERT_EQ(doc.root["number"].get(number), simdjson::SUCCESS);
  EXPECT_EQ(number, 0.5);
}

TEST(HlJsonWriter, AddIfAddsOnlyWhenTheConditionHolds)
{
  const std::string owned = "s";
  const std::string text = JsonObject()
                               .addIf(true, "literal", "x")
                               .addIf(false, "skippedLiteral", "x")
                               .addIf(true, "string", owned)
                               .addIf(false, "skippedString", owned)
                               .addIf(true, "int", 5)
                               .addIf(false, "skippedInt", 5)
                               .addIf(true, "i64", int64_t{-6})
                               .addIf(true, "u64", uint64_t{7})
                               .addIf(true, "bool", false)
                               .addIf(false, "skippedBool", true)
                               .addIf(true, "decimal", Decimal{"1.5"})
                               .addIf(false, "skippedDecimal", Decimal{"1.5"})
                               .str();
  EXPECT_EQ(
      text,
      R"({"literal":"x","string":"s","int":5,"i64":-6,"u64":7,"bool":false,"decimal":"1.5"})");
  EXPECT_TRUE(Doc{text}.ok);
}

// An empty optional leaves no key at all, not a null.
TEST(HlJsonWriter, AddOptAddsOnlyAHeldValue)
{
  const std::string text = JsonObject()
                               .addOpt("string", std::optional<std::string>{"c"})
                               .addOpt("noString", std::optional<std::string>{})
                               .addOpt("int", std::optional<int>{0})
                               .addOpt("noInt", std::optional<int>{})
                               .addOpt("i64", std::optional<int64_t>{-1})
                               .addOpt("u64", std::optional<uint64_t>{kUint64Max})
                               .addOpt("noU64", std::optional<uint64_t>{})
                               .addOpt("bool", std::optional<bool>{false})
                               .addOpt("noBool", std::optional<bool>{})
                               .addOpt("decimal", std::optional<Decimal>{Decimal{"0.0"}})
                               .addOpt("noDecimal", std::optional<Decimal>{})
                               .addOpt("emptyString", std::optional<std::string>{""})
                               .str();
  EXPECT_EQ(text, R"({"string":"c","int":0,"i64":-1,"u64":18446744073709551615,"bool":false,)"
                  R"("decimal":"0.0","emptyString":""})");

  Doc doc{text};
  ASSERT_TRUE(doc.ok);
  EXPECT_EQ(keysOf(doc.root), (std::vector<std::string>{"string", "int", "i64", "u64", "bool",
                                                        "decimal", "emptyString"}));
}

TEST(HlJsonWriter, StrCanBeTakenWhileBuilding)
{
  JsonObject o;
  o.add("a", 1);
  EXPECT_EQ(o.str(), R"({"a":1})");
  EXPECT_EQ(o.str(), R"({"a":1})");
  o.add("b", 2);
  EXPECT_EQ(o.str(), R"({"a":1,"b":2})");

  JsonArray a;
  a.add(int64_t{1});
  EXPECT_EQ(a.str(), "[1]");
  a.add("x");
  EXPECT_EQ(a.str(), R"([1,"x"])");
}

TEST(HlJsonWriter, QuoteAndBackslashAreEscaped)
{
  EXPECT_EQ(escaped(R"(say "hi" \ bye)"), R"(say \"hi\" \\ bye)");
  EXPECT_EQ(escaped(R"(")"), R"(\")");
  EXPECT_EQ(escaped(R"(\)"), R"(\\)");
  EXPECT_EQ(escaped(R"(\")"), R"(\\\")");
  EXPECT_EQ(escaped(R"(C:\dir\"name")"), R"(C:\\dir\\\"name\")");
}

TEST(HlJsonWriter, PlainTextIsNotChanged)
{
  EXPECT_EQ(escaped(""), "");
  EXPECT_EQ(escaped("abc XYZ 0123456789"), "abc XYZ 0123456789");
  EXPECT_EQ(escaped("0x1234567890abcdef1234567890abcdef"), "0x1234567890abcdef1234567890abcdef");
  EXPECT_EQ(escaped("!#$%&'()*+,-.:;<=>?@[]^_`{|}~"), "!#$%&'()*+,-.:;<=>?@[]^_`{|}~");
}

TEST(HlJsonWriter, AppendEscapedAppendsToWhatIsThere)
{
  std::string out = "{\"k\":\"";
  lrvx::hl::appendEscaped(out, "a\"b");
  EXPECT_EQ(out, "{\"k\":\"a\\\"b");
  lrvx::hl::appendEscaped(out, "");
  EXPECT_EQ(out, "{\"k\":\"a\\\"b");
}

// \n and \u000a are both valid; the text must read back as the same byte with
// no raw control byte left.
TEST(HlJsonWriter, ControlCharactersBelow0x20AreEscaped)
{
  for (int c = 0; c < 0x20; ++c)
  {
    SCOPED_TRACE("byte " + std::to_string(c));
    std::string raw = "a";
    raw.push_back(static_cast<char>(c));
    raw += "b";

    const std::string out = escaped(raw);
    for (const unsigned char ch : out)
    {
      EXPECT_GE(ch, 0x20u);
    }
    std::string back;
    ASSERT_TRUE(unescape(out, back)) << "not a JSON string: " << out;
    EXPECT_EQ(back, raw);
  }
}

TEST(HlJsonWriter, AllControlCharactersInOneValueReadBack)
{
  std::string raw;
  for (int c = 0; c < 0x20; ++c)
  {
    raw.push_back(static_cast<char>(c));
  }
  raw += "\"\\/\x7F end";

  const std::string text = JsonObject().add("k", raw).str();
  Doc doc{text};
  ASSERT_TRUE(doc.ok) << text;
  EXPECT_EQ(stringAt(doc.root, "k"), raw);
}

// Two, three and four byte sequences go out as they came in.
TEST(HlJsonWriter, Utf8PassesThrough)
{
  const std::string twoByte =
      "h\xC3\xA9"
      "llo";
  const std::string threeByte = "\xE6\x97\xA5\xE6\x9C\xAC \xE2\x82\xAC";
  const std::string fourByte = "\xF0\x90\x8D\x88";
  const std::string mixed = twoByte + " " + threeByte + " " + fourByte;

  EXPECT_EQ(escaped(twoByte), twoByte);
  EXPECT_EQ(escaped(threeByte), threeByte);
  EXPECT_EQ(escaped(fourByte), fourByte);
  EXPECT_EQ(escaped(mixed), mixed);

  const std::string text = JsonObject().add("k", mixed).str();
  EXPECT_EQ(text, "{\"k\":\"" + mixed + "\"}");
  Doc doc{text};
  ASSERT_TRUE(doc.ok);
  EXPECT_EQ(stringAt(doc.root, "k"), mixed);

  const std::string array = JsonArray().add(mixed).str();
  EXPECT_EQ(array, "[\"" + mixed + "\"]");
}

TEST(HlJsonWriter, StringValuesAreEscapedInObjectsAndArrays)
{
  const std::string value = "line1\nline2\t\"quoted\" back\\slash";

  const std::string object = JsonObject().add("k", value).str();
  EXPECT_EQ(object.find('\n'), std::string::npos);
  EXPECT_EQ(object.find('\t'), std::string::npos);
  Doc objectDoc{object};
  ASSERT_TRUE(objectDoc.ok) << object;
  EXPECT_EQ(stringAt(objectDoc.root, "k"), value);

  const std::string array = JsonArray().add(value).str();
  EXPECT_EQ(array.find('\n'), std::string::npos);
  Doc arrayDoc{array};
  ASSERT_TRUE(arrayDoc.ok) << array;
  std::string_view back;
  ASSERT_EQ(arrayDoc.root.at(0).get(back), simdjson::SUCCESS);
  EXPECT_EQ(back, value);
}

// A key is a JSON string like any other; unescaped, a quote in it would end
// the key early and the body would no longer be an object.
TEST(HlJsonWriter, KeysAreEscaped)
{
  const std::string key = "a\"b\\c\nd";
  const std::string text =
      JsonObject().add(key, 1).addNull(key + "2").addRaw(key + "3", "[]").str();
  Doc doc{text};
  ASSERT_TRUE(doc.ok) << text;
  EXPECT_EQ(keysOf(doc.root), (std::vector<std::string>{key, key + "2", key + "3"}));
}

TEST(HlJsonWriter, ArrayKeepsElementOrderAcrossKinds)
{
  const std::string text = JsonArray()
                               .add("first")
                               .add(int64_t{-2})
                               .addRaw(R"({"k":"v"})")
                               .addRaw("null")
                               .add(std::string_view{"last"})
                               .add(kInt64Min)
                               .addRaw("[]")
                               .str();
  EXPECT_EQ(text, R"(["first",-2,{"k":"v"},null,"last",-9223372036854775808,[]])");

  Doc doc{text};
  ASSERT_TRUE(doc.ok);
  simdjson::dom::array arr;
  ASSERT_EQ(doc.root.get(arr), simdjson::SUCCESS);
  ASSERT_EQ(arr.size(), 7u);
  std::string_view first;
  ASSERT_EQ(arr.at(0).get(first), simdjson::SUCCESS);
  EXPECT_EQ(first, "first");
  int64_t second = 0;
  ASSERT_EQ(arr.at(1).get(second), simdjson::SUCCESS);
  EXPECT_EQ(second, -2);
  EXPECT_EQ(stringAt(arr.at(2).value_unsafe(), "k"), "v");
  EXPECT_TRUE(arr.at(3).is_null());
  int64_t sixth = 0;
  ASSERT_EQ(arr.at(5).get(sixth), simdjson::SUCCESS);
  EXPECT_EQ(sixth, kInt64Min);
}

TEST(HlJsonWriter, SingleElementArrays)
{
  EXPECT_EQ(JsonArray().add("only").str(), R"(["only"])");
  EXPECT_EQ(JsonArray().add(int64_t{0}).str(), "[0]");
  EXPECT_EQ(JsonArray().addRaw("{}").str(), "[{}]");
  EXPECT_EQ(JsonArray().add("").str(), R"([""])");
}

TEST(HlJsonWriter, NestedWritersComposeThroughAddRaw)
{
  JsonArray orders;
  orders.addRaw(JsonObject().add("a", 0).add("b", true).str());
  orders.addRaw(JsonObject().add("a", 1).add("b", false).str());
  const std::string text =
      JsonObject().add("type", "order").addRaw("orders", orders.str()).add("grouping", "na").str();
  EXPECT_EQ(text, R"({"type":"order","orders":[{"a":0,"b":true},{"a":1,"b":false}],)"
                  R"("grouping":"na"})");
  EXPECT_TRUE(Doc{text}.ok);
}

TEST(HlRoundTrip, WriterOutputParsesBackIntoTheSameStruct)
{
  Envelope sent;
  sent.action.type = "order";
  sent.action.grouping = "na";
  sent.action.orders.push_back(OrderWire{.a = 0,
                                         .b = true,
                                         .p = Decimal{"97000.5"},
                                         .s = Decimal{"0.001"},
                                         .r = false,
                                         .t = WireType{Limit{"Gtc"}},
                                         .c = "0x1234567890abcdef1234567890abcdef"});
  sent.action.orders.push_back(OrderWire{.a = 10107,
                                         .b = false,
                                         .p = Decimal{"0.012345"},
                                         .s = Decimal{"125000.0"},
                                         .r = true,
                                         .t = WireType{Limit{"Ioc"}},
                                         .c = std::nullopt});
  sent.nonce = kUint64Max;
  sent.vaultAddress = std::nullopt;
  sent.note = "tab\there, \"quoted\", back\\slash, line\nbreak, caf\xC3\xA9, \x01";
  sent.delta = kInt64Min;
  sent.weight = 0.25;

  const auto wire = [](const OrderWire& o)
  {
    return JsonObject()
        .add("a", o.a)
        .add("b", o.b)
        .add("p", o.p)
        .add("s", o.s)
        .add("r", o.r)
        .addRaw("t",
                JsonObject().addRaw("limit", JsonObject().add("tif", o.t.limit.tif).str()).str())
        .addOpt("c", o.c)
        .str();
  };

  // The first order, in the key order the venue's wire format fixes.
  EXPECT_EQ(wire(sent.action.orders[0]),
            R"({"a":0,"b":true,"p":"97000.5","s":"0.001","r":false,"t":{"limit":{"tif":"Gtc"}},)"
            R"("c":"0x1234567890abcdef1234567890abcdef"})");
  EXPECT_EQ(
      wire(sent.action.orders[1]),
      R"({"a":10107,"b":false,"p":"0.012345","s":"125000.0","r":true,"t":{"limit":{"tif":"Ioc"}}})");

  JsonArray orders;
  for (const OrderWire& o : sent.action.orders)
  {
    orders.addRaw(wire(o));
  }
  JsonObject body;
  body.addRaw("action", JsonObject()
                            .add("type", sent.action.type)
                            .addRaw("orders", orders.str())
                            .add("grouping", sent.action.grouping)
                            .str());
  body.add("nonce", sent.nonce);
  body.addNull("vaultAddress");
  body.add("note", sent.note);
  body.add("delta", sent.delta);
  body.addRaw("weight", "0.25");

  const auto got = lrvx::hl::parse<Envelope>(body.str());
  ASSERT_TRUE(got.ok()) << got.error;
  EXPECT_TRUE(got.value == sent);
  EXPECT_EQ(got.value.nonce, kUint64Max);
  EXPECT_EQ(got.value.delta, kInt64Min);
  EXPECT_EQ(got.value.note, sent.note);
  ASSERT_EQ(got.value.action.orders.size(), 2u);
  EXPECT_EQ(got.value.action.orders[0].p.text(), "97000.5");
  EXPECT_FALSE(got.value.action.orders[1].c.has_value());
  EXPECT_FALSE(got.value.vaultAddress.has_value());
}

TEST(HlRoundTrip, MapWrittenKeyByKeyReadsBackEqual)
{
  const std::map<std::string, Decimal> sent{
      {"BTC", Decimal{"97000.5"}}, {"@107", Decimal{"0.00123"}}, {"PURR/USDC", Decimal{"0.2"}}};
  JsonObject o;
  for (const auto& [coin, mid] : sent)
  {
    o.add(coin, mid);
  }
  const auto got = lrvx::hl::parse<std::map<std::string, Decimal>>(o.str());
  ASSERT_TRUE(got.ok()) << got.error;
  EXPECT_TRUE(got.value == sent);
}

TEST(HlRoundTrip, HistoryWrittenAsNestedArraysReadsBackEqual)
{
  const History sent{{1741886630493u, Decimal{"0.0"}}, {1741895270493u, Decimal{"-1.25"}}};
  JsonArray rows;
  for (const auto& [time, value] : sent)
  {
    rows.addRaw(JsonArray().add(static_cast<int64_t>(time)).add(value.text()).str());
  }
  EXPECT_EQ(rows.str(), R"([[1741886630493,"0.0"],[1741895270493,"-1.25"]])");

  const auto got = lrvx::hl::parse<History>(rows.str());
  ASSERT_TRUE(got.ok()) << got.error;
  EXPECT_TRUE(got.value == sent);
}

// These spellings are decimals by contract, unlike the unusual ones above.
TEST(HlDecimal, SpellingsTheHeaderNamesAreDecimals)
{
  for (const char* text : {"12", "-0.5", "+1.50", ".5", "5."})
  {
    EXPECT_TRUE(Decimal::isDecimal(text)) << text;
  }
  expectExact("+1.50", 150000000);
  expectExact(".5", 50000000);
  expectExact("-.5", -50000000);
  expectExact("5.", 500000000);
}

// One U+FFFD per invalid byte, and the text after it is kept.
TEST(HlJsonWriter, EveryByteOutsideAValidUtf8SequenceBecomesAReplacement)
{
  const std::string fffd = "\xEF\xBF\xBD";
  const auto expectReplaced = [&](const std::string& raw, int bytes, const std::string& rest)
  {
    SCOPED_TRACE(escaped(raw));
    std::string expected;
    for (int i = 0; i < bytes; ++i)
    {
      expected += fffd;
    }
    expected += rest;
    std::string back;
    const std::string out = escaped(raw + rest);
    ASSERT_TRUE(unescape(out, back)) << "not a JSON string: " << out;
    EXPECT_EQ(back, expected);
  };
  expectReplaced("\xC0\x80", 2, "a");          // overlong two-byte form
  expectReplaced("\xC1\xBF", 2, "a");          // overlong two-byte form
  expectReplaced("\xE0\x80\x80", 3, "a");      // overlong three-byte form
  expectReplaced("\xED\xA0\x80", 3, "a");      // UTF-16 surrogate
  expectReplaced("\xF0\x80\x80\x80", 4, "a");  // overlong four-byte form
  expectReplaced("\xF4\x90\x80\x80", 4, "a");  // past U+10FFFF
  expectReplaced("\xF5\x80\x80\x80", 4, "a");  // no such lead byte
  expectReplaced("\xE6\x97", 2, "A");          // three-byte form cut short
  expectReplaced("\xF0\x90\x8D", 3, "A");      // four-byte form cut short
  expectReplaced("\x80", 1, "a");              // a lone continuation byte
  expectReplaced("\xE6\x97", 2, "");           // cut short by the end of the text
}

TEST(HlJsonWriter, AnEmptyRawValueIsWrittenAsNull)
{
  EXPECT_EQ(JsonObject().addRaw("a", "").add("b", 1).str(), R"({"a":null,"b":1})");
  EXPECT_EQ(JsonArray().addRaw("").addRaw("1").str(), "[null,1]");
}

TEST(HlJsonWriter, ArrayTakesBooleansAndNulls)
{
  EXPECT_EQ(JsonArray().add(true).add(false).addNull().addNull().add(true).str(),
            "[true,false,null,null,true]");
  EXPECT_EQ(JsonArray().addNull().str(), "[null]");
}

// A key that is empty, holds a space, '.', '[', ']' or '"', or ends in ':'.
TEST(HlDecode, KeysThatLookLikePathSyntaxAreQuotedInTheError)
{
  using Mids = std::map<std::string, Decimal>;
  EXPECT_EQ(errorOf<Mids>(R"({"a.b":1})"), R"(["a.b"]: expected decimal string, got number)");
  EXPECT_EQ(errorOf<Mids>(R"({"a b":1})"), R"(["a b"]: expected decimal string, got number)");
  EXPECT_EQ(errorOf<Mids>(R"({"a[":1})"), R"(["a["]: expected decimal string, got number)");
  EXPECT_EQ(errorOf<Mids>(R"({"a]":1})"), R"(["a]"]: expected decimal string, got number)");
  EXPECT_EQ(errorOf<Mids>(R"({"a\"b":1})"), R"(["a\"b"]: expected decimal string, got number)");
  EXPECT_EQ(errorOf<Mids>(R"({"":1})"), R"([""]: expected decimal string, got number)");
  EXPECT_EQ(errorOf<Mids>(R"({"a:":1})"), R"(["a:"]: expected decimal string, got number)");
  EXPECT_EQ(errorOf<Mids>(R"({"a\\b:":1})"), R"(["a\\b:"]: expected decimal string, got number)");

  EXPECT_EQ(errorOf<Mids>(R"({"a:b":1})"), "a:b: expected decimal string, got number");
  EXPECT_EQ(errorOf<Mids>(R"({"a\\b":1})"), R"(a\b: expected decimal string, got number)");
  EXPECT_EQ(errorOf<Mids>(R"({"a\tb":1})"), "a\tb: expected decimal string, got number");
}

// The path of an inner error is recognised as a path however its keys are
// spelled, so an outer key joins it instead of treating it as a message.
TEST(HlDecode, OuterKeysJoinAnInnerPathWithQuotedOrColonKeys)
{
  using Nested = std::map<std::string, std::map<std::string, Decimal>>;
  EXPECT_EQ(errorOf<Nested>(R"({"outer":{"a\"b":1}})"),
            R"(outer["a\"b"]: expected decimal string, got number)");
  EXPECT_EQ(errorOf<Nested>(R"({"outer":{"a:b":1}})"),
            "outer.a:b: expected decimal string, got number");
  EXPECT_EQ(errorOf<Nested>(R"({"outer":{"x.y":1}})"),
            R"(outer["x.y"]: expected decimal string, got number)");
}

// A number too large for int64 is still a number to the reader of the error.
TEST(HlDecode, AnUnsignedOnlyNumberIsCalledANumber)
{
  EXPECT_EQ(boxedError<std::string>("18446744073709551615"), "v: expected string, got number");
  EXPECT_EQ(boxedError<Decimal>("18446744073709551615"), "v: expected decimal string, got number");
}

// A long text is cut short, and the quotes around it stay the only unescaped
// ones.
TEST(HlDecode, NotADecimalQuotesTheTextEscapedAndCutShort)
{
  EXPECT_EQ(boxedError<Decimal>(R"("1\"5")"), R"(v: expected decimal, got "1\"5")");

  const std::string longText(1000, 'z');
  const std::string err = boxedError<Decimal>("\"" + longText + "\"");
  EXPECT_TRUE(err.starts_with(R"(v: expected decimal, got "zzz)")) << err;
  EXPECT_TRUE(err.ends_with("\"")) << err;
  EXPECT_LT(err.size(), 100u) << err;
}

// The excerpt in a parse failure is cut at a character boundary, and a text
// that fits the excerpt is not cut at all, whatever follows its view.
TEST(HlParse, ExcerptIsCutAtACharacterBoundary)
{
  const std::string head(199, 'x');
  const std::string text = head + "\xC3\xA9" + std::string(100, 'y');
  EXPECT_EQ(lrvx::hl::parse<MarginSummary>(text).error, "not JSON: " + head);

  const std::string buffer = std::string(200, 'x') + "\xA9";
  EXPECT_EQ(lrvx::hl::parse<MarginSummary>(std::string_view{buffer}.substr(0, 200)).error,
            "not JSON: " + buffer.substr(0, 200));
}
