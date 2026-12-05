/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

/*
 * The market data and metadata requests of the Hyperliquid info endpoint:
 * what each request puts on the wire, and what its answer decodes into.
 *
 * The fixtures under fixtures/hyperliquid/info are answers of the mainnet
 * endpoint cut down to a few elements (account addresses replaced by
 * 0x00...01, 0x00...02, ...), and, in the files named *_doc.json, the examples
 * of the documentation where they show a shape the recorded answers do not.
 */

#include "lrvx-connectors/hyperliquid/hl_info_client.h"
#include "lrvx-connectors/hyperliquid/hl_info_requests_market.h"
#include "lrvx-connectors/hyperliquid/hl_info_types_market.h"

#include <lrvx/common.h>
#include <lrvx/net/abstract_transport.h>

#include <gtest/gtest.h>

#include <chrono>
#include <concepts>
#include <cstdint>
#include <fstream>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

using namespace lrvx;
namespace info = lrvx::hl::info;

namespace
{

std::string fixture(const std::string& name)
{
  const std::string path = std::string(LRVX_CONNECTOR_FIXTURES) + "/hyperliquid/info/" + name;
  std::ifstream in(path);
  EXPECT_TRUE(in.good()) << "missing fixture " << path;
  std::stringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

// Decodes a fixture the way InfoClient::call() decodes the answer to R.
template <typename R>
typename R::Response decoded(const std::string& name)
{
  auto r = hl::parse<typename R::Response>(fixture(name));
  EXPECT_TRUE(r.ok()) << name << ": " << r.error;
  return std::move(r.value);
}

// 0x followed by 40 hexadecimal digits spelling n: the placeholders the
// fixtures carry instead of real account addresses.
std::string addr(unsigned n)
{
  static constexpr char kHex[] = "0123456789abcdef";
  std::string s(42, '0');
  s[1] = 'x';
  for (size_t i = 41; n != 0; --i, n >>= 4)
  {
    s[i] = kHex[n & 0xF];
  }
  return s;
}

// raw is the value in units of 1e-8.
void expectPrice(const hl::Decimal& d, std::string_view text, int64_t raw)
{
  EXPECT_EQ(d.text(), text);
  const std::optional<Price> p = d.price();
  ASSERT_TRUE(p.has_value()) << text;
  EXPECT_EQ(p->raw(), raw) << text;
}

void expectQuantity(const hl::Decimal& d, std::string_view text, int64_t raw)
{
  EXPECT_EQ(d.text(), text);
  const std::optional<Quantity> q = d.quantity();
  ASSERT_TRUE(q.has_value()) << text;
  EXPECT_EQ(q->raw(), raw) << text;
}

void expectLevel(const hl::L2Level& level, std::string_view px, int64_t pxRaw, std::string_view sz,
                 int64_t szRaw, int64_t n)
{
  expectPrice(level.px, px, pxRaw);
  expectQuantity(level.sz, sz, szRaw);
  EXPECT_EQ(level.n, n);
}

template <typename T>
std::string textOf(const std::optional<T>& d)
{
  return d ? d->text() : std::string{"<none>"};
}

template <typename R>
concept DescribedRequest = hl::InfoRequest<R> && std::default_initializable<R> && requires {
  { R::weight } -> std::convertible_to<int>;
  { R::type } -> std::convertible_to<std::string_view>;
};

template <typename... Rs>
constexpr bool allDescribed(std::tuple<Rs...>*)
{
  return (DescribedRequest<Rs> && ...);
}

template <typename F, typename... Rs>
void forEachRequest(std::tuple<Rs...>*, F&& f)
{
  (f(std::type_identity<Rs>{}), ...);
}

constexpr info::MarketRequests* kMarketRequests = nullptr;

static_assert(std::tuple_size_v<info::MarketRequests> == 26);
static_assert(allDescribed(kMarketRequests));

static_assert(hl::InfoRequest<info::AllMids>);
static_assert(hl::InfoRequest<info::L2Book>);
static_assert(hl::InfoRequest<info::CandleSnapshot>);
static_assert(hl::InfoRequest<info::RecentTrades>);
static_assert(hl::InfoRequest<info::Meta>);
static_assert(hl::InfoRequest<info::MetaAndAssetCtxs>);
static_assert(hl::InfoRequest<info::AllPerpMetas>);
static_assert(hl::InfoRequest<info::PerpDexs>);
static_assert(hl::InfoRequest<info::PerpDexLimits>);
static_assert(hl::InfoRequest<info::PerpDexStatus>);
static_assert(hl::InfoRequest<info::PerpsAtOpenInterestCap>);
static_assert(hl::InfoRequest<info::PerpDeployAuctionStatus>);
static_assert(hl::InfoRequest<info::PerpAnnotation>);
static_assert(hl::InfoRequest<info::PerpCategories>);
static_assert(hl::InfoRequest<info::PerpConciseAnnotations>);
static_assert(hl::InfoRequest<info::FundingHistory>);
static_assert(hl::InfoRequest<info::PredictedFundings>);
static_assert(hl::InfoRequest<info::SpotMeta>);
static_assert(hl::InfoRequest<info::SpotMetaAndAssetCtxs>);
static_assert(hl::InfoRequest<info::SpotDeployState>);
static_assert(hl::InfoRequest<info::SpotPairDeployAuctionStatus>);
static_assert(hl::InfoRequest<info::TokenDetails>);
static_assert(hl::InfoRequest<info::ExchangeStatus>);
static_assert(hl::InfoRequest<info::MarginTable>);
static_assert(hl::InfoRequest<info::MaxMarketOrderNtls>);
static_assert(hl::InfoRequest<info::GossipPriorityAuctionStatus>);

// What each request decodes its answer into.
template <typename R, typename T>
constexpr bool kAnswers = std::is_same_v<typename R::Response, T>;

static_assert(kAnswers<info::AllMids, std::map<std::string, hl::Decimal, std::less<>>>);
static_assert(kAnswers<info::L2Book, std::optional<hl::L2Book>>);
static_assert(kAnswers<info::CandleSnapshot, std::vector<hl::Candle>>);
static_assert(kAnswers<info::RecentTrades, std::vector<hl::Trade>>);
static_assert(kAnswers<info::Meta, hl::PerpMeta>);
static_assert(
    kAnswers<info::MetaAndAssetCtxs, std::pair<hl::PerpMeta, std::vector<hl::PerpAssetCtx>>>);
static_assert(kAnswers<info::AllPerpMetas, std::vector<hl::PerpMeta>>);
static_assert(kAnswers<info::PerpDexs, std::vector<std::optional<hl::PerpDex>>>);
static_assert(kAnswers<info::PerpDexLimits, std::optional<hl::PerpDexLimits>>);
static_assert(kAnswers<info::PerpDexStatus, hl::PerpDexStatus>);
static_assert(kAnswers<info::PerpsAtOpenInterestCap, std::vector<std::string>>);
static_assert(kAnswers<info::PerpDeployAuctionStatus, hl::GasAuction>);
static_assert(kAnswers<info::PerpAnnotation, std::optional<hl::PerpAnnotation>>);
static_assert(kAnswers<info::PerpCategories, std::vector<std::pair<std::string, std::string>>>);
static_assert(kAnswers<info::PerpConciseAnnotations,
                       std::vector<std::pair<std::string, hl::PerpConciseAnnotation>>>);
static_assert(kAnswers<info::FundingHistory, std::vector<hl::FundingHistoryEntry>>);
static_assert(
    kAnswers<info::PredictedFundings,
             std::vector<std::pair<
                 std::string,
                 std::vector<std::pair<std::string, std::optional<hl::PredictedFunding>>>>>>);
static_assert(kAnswers<info::SpotMeta, hl::SpotMeta>);
static_assert(
    kAnswers<info::SpotMetaAndAssetCtxs, std::pair<hl::SpotMeta, std::vector<hl::SpotAssetCtx>>>);
static_assert(kAnswers<info::SpotDeployState, hl::SpotDeployState>);
static_assert(kAnswers<info::SpotPairDeployAuctionStatus, hl::GasAuction>);
static_assert(kAnswers<info::TokenDetails, hl::TokenDetails>);
static_assert(kAnswers<info::ExchangeStatus, hl::ExchangeStatus>);
static_assert(kAnswers<info::MarginTable, hl::MarginTable>);
static_assert(kAnswers<info::MaxMarketOrderNtls, std::vector<std::pair<int, hl::Decimal>>>);
static_assert(
    kAnswers<info::GossipPriorityAuctionStatus,
             std::pair<std::vector<std::optional<std::string>>, std::vector<hl::GasAuction>>>);

TEST(HlInfoMarketRequests, TypeConstantsArePairwiseDistinct)
{
  std::set<std::string_view> seen;
  size_t count = 0;
  forEachRequest(kMarketRequests,
                 [&](auto tag)
                 {
                   using R = typename decltype(tag)::type;
                   ++count;
                   EXPECT_FALSE(R::type.empty());
                   EXPECT_TRUE(seen.insert(R::type).second) << "duplicate type " << R::type;
                 });
  EXPECT_EQ(count, 26u);
  EXPECT_EQ(seen.size(), 26u);
}

TEST(HlInfoMarketRequests, BodyStartsWithTheTypeConstant)
{
  forEachRequest(kMarketRequests,
                 [](auto tag)
                 {
                   using R = typename decltype(tag)::type;
                   const std::string body = R{}.body();
                   const std::string head = "{\"type\":\"" + std::string{R::type} + "\"";
                   EXPECT_EQ(body.substr(0, head.size()), head) << body;
                   ASSERT_GT(body.size(), head.size()) << body;
                   const char next = body[head.size()];
                   EXPECT_TRUE(next == ',' || next == '}') << body;
                   EXPECT_TRUE(hl::parse<hl::Json>(body).ok()) << body;
                 });
}

// l2Book, allMids and exchangeStatus cost 2, every other request here 20.
TEST(HlInfoMarketRequests, Weights)
{
  static_assert(info::AllMids::weight == 2);
  static_assert(info::L2Book::weight == 2);
  static_assert(info::ExchangeStatus::weight == 2);

  int total = 0;
  forEachRequest(kMarketRequests,
                 [&](auto tag)
                 {
                   using R = typename decltype(tag)::type;
                   const bool light =
                       R::type == "allMids" || R::type == "l2Book" || R::type == "exchangeStatus";
                   EXPECT_EQ(R::weight, light ? 2 : 20) << R::type;
                   total += R::weight;
                 });
  EXPECT_EQ(total, 3 * 2 + 23 * 20);
}

TEST(HlInfoMarketRequests, TypeConstants)
{
  EXPECT_EQ(info::AllMids::type, "allMids");
  EXPECT_EQ(info::L2Book::type, "l2Book");
  EXPECT_EQ(info::CandleSnapshot::type, "candleSnapshot");
  EXPECT_EQ(info::RecentTrades::type, "recentTrades");
  EXPECT_EQ(info::Meta::type, "meta");
  EXPECT_EQ(info::MetaAndAssetCtxs::type, "metaAndAssetCtxs");
  EXPECT_EQ(info::AllPerpMetas::type, "allPerpMetas");
  EXPECT_EQ(info::PerpDexs::type, "perpDexs");
  EXPECT_EQ(info::PerpDexLimits::type, "perpDexLimits");
  EXPECT_EQ(info::PerpDexStatus::type, "perpDexStatus");
  EXPECT_EQ(info::PerpsAtOpenInterestCap::type, "perpsAtOpenInterestCap");
  EXPECT_EQ(info::PerpDeployAuctionStatus::type, "perpDeployAuctionStatus");
  EXPECT_EQ(info::PerpAnnotation::type, "perpAnnotation");
  EXPECT_EQ(info::PerpCategories::type, "perpCategories");
  EXPECT_EQ(info::PerpConciseAnnotations::type, "perpConciseAnnotations");
  EXPECT_EQ(info::FundingHistory::type, "fundingHistory");
  EXPECT_EQ(info::PredictedFundings::type, "predictedFundings");
  EXPECT_EQ(info::SpotMeta::type, "spotMeta");
  EXPECT_EQ(info::SpotMetaAndAssetCtxs::type, "spotMetaAndAssetCtxs");
  EXPECT_EQ(info::SpotDeployState::type, "spotDeployState");
  EXPECT_EQ(info::SpotPairDeployAuctionStatus::type, "spotPairDeployAuctionStatus");
  EXPECT_EQ(info::TokenDetails::type, "tokenDetails");
  EXPECT_EQ(info::ExchangeStatus::type, "exchangeStatus");
  EXPECT_EQ(info::MarginTable::type, "marginTable");
  EXPECT_EQ(info::MaxMarketOrderNtls::type, "maxMarketOrderNtls");
  EXPECT_EQ(info::GossipPriorityAuctionStatus::type, "gossipPriorityAuctionStatus");
}

TEST(HlInfoMarketBodies, RequestsWithoutParameters)
{
  EXPECT_EQ(info::AllPerpMetas{}.body(), R"({"type":"allPerpMetas"})");
  EXPECT_EQ(info::PerpDexs{}.body(), R"({"type":"perpDexs"})");
  EXPECT_EQ(info::PerpDeployAuctionStatus{}.body(), R"({"type":"perpDeployAuctionStatus"})");
  EXPECT_EQ(info::PerpCategories{}.body(), R"({"type":"perpCategories"})");
  EXPECT_EQ(info::PerpConciseAnnotations{}.body(), R"({"type":"perpConciseAnnotations"})");
  EXPECT_EQ(info::PredictedFundings{}.body(), R"({"type":"predictedFundings"})");
  EXPECT_EQ(info::SpotMeta{}.body(), R"({"type":"spotMeta"})");
  EXPECT_EQ(info::SpotMetaAndAssetCtxs{}.body(), R"({"type":"spotMetaAndAssetCtxs"})");
  EXPECT_EQ(info::SpotPairDeployAuctionStatus{}.body(),
            R"({"type":"spotPairDeployAuctionStatus"})");
  EXPECT_EQ(info::ExchangeStatus{}.body(), R"({"type":"exchangeStatus"})");
  EXPECT_EQ(info::MaxMarketOrderNtls{}.body(), R"({"type":"maxMarketOrderNtls"})");
  EXPECT_EQ(info::GossipPriorityAuctionStatus{}.body(),
            R"({"type":"gossipPriorityAuctionStatus"})");
}

TEST(HlInfoMarketBodies, AnEmptyDexLeavesTheKeyOut)
{
  EXPECT_EQ(info::AllMids{}.body(), R"({"type":"allMids"})");
  EXPECT_EQ(info::AllMids{.dex = "xyz"}.body(), R"({"type":"allMids","dex":"xyz"})");

  EXPECT_EQ(info::Meta{}.body(), R"({"type":"meta"})");
  EXPECT_EQ(info::Meta{.dex = "xyz"}.body(), R"({"type":"meta","dex":"xyz"})");

  EXPECT_EQ(info::MetaAndAssetCtxs{}.body(), R"({"type":"metaAndAssetCtxs"})");
  EXPECT_EQ(info::MetaAndAssetCtxs{.dex = "xyz"}.body(),
            R"({"type":"metaAndAssetCtxs","dex":"xyz"})");

  EXPECT_EQ(info::PerpsAtOpenInterestCap{}.body(), R"({"type":"perpsAtOpenInterestCap"})");
  EXPECT_EQ(info::PerpsAtOpenInterestCap{.dex = "xyz"}.body(),
            R"({"type":"perpsAtOpenInterestCap","dex":"xyz"})");
}

// perpDexStatus and perpDexLimits require dex; for perpDexStatus "" is the
// first perp dex.
TEST(HlInfoMarketBodies, ARequiredDexIsAlwaysWritten)
{
  EXPECT_EQ(info::PerpDexStatus{}.body(), R"({"type":"perpDexStatus","dex":""})");
  EXPECT_EQ(info::PerpDexStatus{.dex = "xyz"}.body(), R"({"type":"perpDexStatus","dex":"xyz"})");
  EXPECT_EQ(info::PerpDexLimits{.dex = "xyz"}.body(), R"({"type":"perpDexLimits","dex":"xyz"})");
  // The venue refuses this one; the body leaves that to the venue.
  EXPECT_EQ(info::PerpDexLimits{}.body(), R"({"type":"perpDexLimits","dex":""})");
}

// Parameters go through the JSON writer, not through string concatenation.
TEST(HlInfoMarketBodies, StringParametersAreEscaped)
{
  EXPECT_EQ(info::RecentTrades{.coin = "a\"b\\c"}.body(),
            R"({"type":"recentTrades","coin":"a\"b\\c"})");
  EXPECT_EQ(info::Meta{.dex = "x\ny"}.body(), R"({"type":"meta","dex":"x\ny"})");
}

TEST(HlInfoMarketBodies, L2Book)
{
  EXPECT_EQ(info::L2Book{.coin = "BTC"}.body(), R"({"type":"l2Book","coin":"BTC"})");
  EXPECT_EQ((info::L2Book{.coin = "BTC", .nSigFigs = 5, .mantissa = 2}.body()),
            R"({"type":"l2Book","coin":"BTC","nSigFigs":5,"mantissa":2})");
  EXPECT_EQ((info::L2Book{.coin = "@107", .nSigFigs = 3}.body()),
            R"({"type":"l2Book","coin":"@107","nSigFigs":3})");
}

// mantissa qualifies nSigFigs, so without nSigFigs neither key is written.
TEST(HlInfoMarketBodies, L2BookWithoutNSigFigsOmitsMantissaToo)
{
  info::L2Book req{.coin = "BTC"};
  req.mantissa = 5;
  EXPECT_EQ(req.body(), R"({"type":"l2Book","coin":"BTC"})");
}

TEST(HlInfoMarketBodies, CandleSnapshotNestsItsParametersUnderReq)
{
  EXPECT_EQ(
      (info::CandleSnapshot{.coin = "BTC", .interval = "1h", .startTime = 1796417975209}.body()),
      R"({"type":"candleSnapshot","req":{"coin":"BTC","interval":"1h","startTime":1796417975209}})");
  EXPECT_EQ((info::CandleSnapshot{.coin = "xyz:XYZ100",
                                  .interval = "15m",
                                  .startTime = 1796417975209,
                                  .endTime = 1796439575209}
                 .body()),
            R"({"type":"candleSnapshot","req":{"coin":"xyz:XYZ100","interval":"15m",)"
            R"("startTime":1796417975209,"endTime":1796439575209}})");
}

TEST(HlInfoMarketBodies, FundingHistory)
{
  EXPECT_EQ((info::FundingHistory{.coin = "BTC", .startTime = 1796417975209}.body()),
            R"({"type":"fundingHistory","coin":"BTC","startTime":1796417975209})");
  EXPECT_EQ(
      (info::FundingHistory{.coin = "ETH", .startTime = 1683849600076, .endTime = 1796439575209}
           .body()),
      R"({"type":"fundingHistory","coin":"ETH","startTime":1683849600076,"endTime":1796439575209})");
}

TEST(HlInfoMarketBodies, MarginTable)
{
  EXPECT_EQ(info::MarginTable{.id = 50}.body(), R"({"type":"marginTable","id":50})");
  EXPECT_EQ((info::MarginTable{.id = 51, .dex = "flx"}.body()),
            R"({"type":"marginTable","id":51,"dex":"flx"})");
}

TEST(HlInfoMarketBodies, RequestsWithOneRequiredString)
{
  EXPECT_EQ(info::RecentTrades{.coin = "BTC"}.body(), R"({"type":"recentTrades","coin":"BTC"})");
  EXPECT_EQ(info::PerpAnnotation{.coin = "xyz:XYZ100"}.body(),
            R"({"type":"perpAnnotation","coin":"xyz:XYZ100"})");
  EXPECT_EQ(info::SpotDeployState{.user = addr(1)}.body(),
            R"({"type":"spotDeployState","user":"0x0000000000000000000000000000000000000001"})");
  EXPECT_EQ(info::TokenDetails{.tokenId = "0x0d01dc56dcaaca66ad901c959b4011ec"}.body(),
            R"({"type":"tokenDetails","tokenId":"0x0d01dc56dcaaca66ad901c959b4011ec"})");
}

TEST(HlInfoMarketBodies, CandleIntervalsAreTheDocumentedOnes)
{
  const std::vector<std::string_view> documented{"1m", "3m", "5m",  "15m", "30m", "1h", "2h",
                                                 "4h", "8h", "12h", "1d",  "3d",  "1w", "1M"};
  ASSERT_EQ(hl::kCandleIntervals.size(), documented.size());
  for (size_t i = 0; i < documented.size(); ++i)
  {
    EXPECT_EQ(hl::kCandleIntervals[i], documented[i]) << i;
  }
}

TEST(HlAssetIds, Perps)
{
  static_assert(hl::perpAssetId(0) == 0);  // BTC on mainnet
  static_assert(hl::perpAssetId(33) == 33);
  // test:ABC on testnet: perp dex 1, index 0 in its meta.
  static_assert(hl::builderPerpAssetId(1, 0) == 110000);
  static_assert(hl::builderPerpAssetId(2, 15) == 120015);
  EXPECT_EQ(hl::perpAssetId(0), 0);
  EXPECT_EQ(hl::builderPerpAssetId(1, 0), 110000);
  EXPECT_EQ(hl::builderPerpAssetId(10, 26), 200026);
}

TEST(HlAssetIds, Spot)
{
  static_assert(hl::spotAssetId(0) == 10000);  // PURR/USDC
  static_assert(hl::spotAssetId(107) == 10107);
  EXPECT_EQ(hl::spotAssetId(0), 10000);
  // HYPE on mainnet is spot index 107 (its token index, 150, is another number).
  EXPECT_EQ(hl::spotAssetId(107), 10107);
  EXPECT_EQ(hl::spotCoin(107), "@107");
  EXPECT_EQ(hl::spotCoin(1), "@1");
}

TEST(HlAssetIds, Outcomes)
{
  static_assert(hl::outcomeAssetId(1, 0) == 100000010);
  static_assert(hl::outcomeAssetId(1, 1) == 100000011);
  EXPECT_EQ(hl::outcomeAssetId(1, 0), 100000010);
  EXPECT_EQ(hl::outcomeCoin(1, 0), "#10");
  EXPECT_EQ(hl::outcomeTokenName(1, 0), "+10");

  EXPECT_EQ(hl::outcomeAssetId(55663, 1), 100556631);
  EXPECT_EQ(hl::outcomeCoin(55663, 1), "#556631");
  EXPECT_EQ(hl::outcomeTokenName(55663, 1), "+556631");
  EXPECT_EQ(hl::outcomeCoin(0, 1), "#1");
}

TEST(HlInfoMarketDecode, AllMids)
{
  const hl::AllMids mids = decoded<info::AllMids>("allMids.json");
  ASSERT_EQ(mids.size(), 5u);
  EXPECT_EQ(mids.at("BTC").text(), "44072.5");
  EXPECT_EQ(mids.at("ETH").text(), "1388.75");
  EXPECT_EQ(mids.at("PURR/USDC").text(), "0.0594975");
  EXPECT_EQ(mids.at("@107").text(), "58.2695");
  EXPECT_EQ(mids.at("#114910").text(), "0.5");
  // std::less<>: a lookup by string_view allocates nothing.
  EXPECT_NE(mids.find(std::string_view{"BTC"}), mids.end());
  EXPECT_EQ(mids.find(std::string_view{"xyz:AAPL"}), mids.end());
}

TEST(HlInfoMarketDecode, AllMidsRefusesAMidThatIsNotADecimal)
{
  const auto r = hl::parse<info::AllMids::Response>(R"({"BTC":"44072.5","PURR/USDC":"n/a"})");
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, R"(PURR/USDC: expected decimal, got "n/a")");
  EXPECT_TRUE(r.value.empty());
}

TEST(HlInfoMarketDecode, AllMidsOfABuilderDex)
{
  const hl::AllMids mids = decoded<info::AllMids>("allMids_xyz.json");
  ASSERT_EQ(mids.size(), 3u);
  EXPECT_EQ(mids.at("xyz:AAOI").text(), "38.696");
  EXPECT_EQ(mids.at("xyz:AAPL").text(), "346.515");
  EXPECT_EQ(mids.at("xyz:ACN").text(), "255.75");
}

// With nSigFigs = 5 the venue adds "spread".
TEST(HlInfoMarketDecode, L2BookAggregated)
{
  const std::optional<hl::L2Book> answer = decoded<info::L2Book>("l2Book.json");
  ASSERT_TRUE(answer.has_value());
  const hl::L2Book& book = *answer;
  EXPECT_EQ(book.coin, "BTC");
  EXPECT_EQ(book.time, 1796439584953);
  ASSERT_TRUE(book.spread.has_value());
  EXPECT_EQ(book.spread->text(), "1.0");

  ASSERT_EQ(book.levels.first.size(), 3u);
  ASSERT_EQ(book.levels.second.size(), 3u);
  EXPECT_EQ(&book.bids(), &book.levels.first);
  EXPECT_EQ(&book.asks(), &book.levels.second);

  expectLevel(book.bids()[0], "43994.0", 4'399'400'000'000, "1.54455", 154'455'000, 9);
  expectLevel(book.bids()[1], "43993.0", 4'399'300'000'000, "4.53813", 453'813'000, 2);
  expectLevel(book.bids()[2], "43992.0", 4'399'200'000'000, "0.00565", 565'000, 1);
  expectLevel(book.asks()[0], "43995.0", 4'399'500'000'000, "4.13226", 413'226'000, 14);
  expectLevel(book.asks()[1], "43997.0", 4'399'700'000'000, "0.32929", 32'929'000, 4);
  expectLevel(book.asks()[2], "43998.0", 4'399'800'000'000, "0.27273", 27'273'000, 3);
}

TEST(HlInfoMarketDecode, L2BookFullPrecisionHasNoSpread)
{
  const std::optional<hl::L2Book> answer = decoded<info::L2Book>("l2Book_full.json");
  ASSERT_TRUE(answer.has_value());
  const hl::L2Book& book = *answer;
  EXPECT_EQ(book.coin, "ETH");
  EXPECT_EQ(book.time, 1796440402147);
  EXPECT_FALSE(book.spread.has_value());

  ASSERT_EQ(book.bids().size(), 3u);
  ASSERT_EQ(book.asks().size(), 3u);
  expectLevel(book.bids()[0], "1388.8", 138'880'000'000, "116.9174", 11'691'740'000, 17);
  expectLevel(book.bids()[1], "1388.7", 138'870'000'000, "78.7628", 7'876'280'000, 12);
  expectLevel(book.bids()[2], "1388.6", 138'860'000'000, "113.6069", 11'360'690'000, 19);
  expectLevel(book.asks()[0], "1388.9", 138'890'000'000, "81.691", 8'169'100'000, 10);
  expectLevel(book.asks()[1], "1389.0", 138'900'000'000, "70.8291", 7'082'910'000, 6);
  expectLevel(book.asks()[2], "1389.1", 138'910'000'000, "76.7487", 7'674'870'000, 5);
}

TEST(HlInfoMarketDecode, L2BookOfASpotPair)
{
  const std::optional<hl::L2Book> answer = decoded<info::L2Book>("l2Book_spot.json");
  ASSERT_TRUE(answer.has_value());
  const hl::L2Book& book = *answer;
  EXPECT_EQ(book.coin, "@107");
  EXPECT_EQ(book.time, 1796440403790);
  EXPECT_FALSE(book.spread.has_value());

  ASSERT_EQ(book.bids().size(), 3u);
  ASSERT_EQ(book.asks().size(), 3u);
  expectLevel(book.bids()[0], "58.445", 5'844'500'000, "3.42", 342'000'000, 1);
  expectLevel(book.bids()[1], "58.442", 5'844'200'000, "46.18", 4'618'000'000, 1);
  expectLevel(book.bids()[2], "58.439", 5'843'900'000, "12.5", 1'250'000'000, 1);
  expectLevel(book.asks()[0], "58.451", 5'845'100'000, "399.92", 39'992'000'000, 1);
  expectLevel(book.asks()[1], "58.457", 5'845'700'000, "61.56", 6'156'000'000, 1);
  expectLevel(book.asks()[2], "58.463", 5'846'300'000, "46.17", 4'617'000'000, 1);
}

TEST(HlInfoMarketDecode, L2BookNullAnswerAndEmptySides)
{
  const auto none = hl::parse<info::L2Book::Response>("null");
  ASSERT_TRUE(none.ok()) << none.error;
  EXPECT_FALSE(none.value.has_value());

  const auto empty =
      hl::parse<info::L2Book::Response>(R"({"coin":"@71","time":1796440403790,"levels":[[],[]]})");
  ASSERT_TRUE(empty.ok()) << empty.error;
  ASSERT_TRUE(empty.value.has_value());
  EXPECT_EQ(empty.value->coin, "@71");
  EXPECT_TRUE(empty.value->bids().empty());
  EXPECT_TRUE(empty.value->asks().empty());
}

TEST(HlInfoMarketDecode, CandleSnapshot)
{
  const std::vector<hl::Candle> candles = decoded<info::CandleSnapshot>("candleSnapshot.json");
  ASSERT_EQ(candles.size(), 3u);

  const hl::Candle& a = candles[0];
  EXPECT_EQ(a.t, 1796414400000);
  EXPECT_EQ(a.T, 1796417999999);
  EXPECT_EQ(a.s, "BTC");
  EXPECT_EQ(a.i, "1h");
  expectPrice(a.o, "48776.0", 4'877'600'000'000);
  expectPrice(a.c, "48801.0", 4'880'100'000'000);
  expectPrice(a.h, "48990.0", 4'899'000'000'000);
  expectPrice(a.l, "47484.0", 4'748'400'000'000);
  expectQuantity(a.v, "26596.37018", 2'659'637'018'000);
  EXPECT_EQ(a.n, 148034);

  const hl::Candle& b = candles[1];
  EXPECT_EQ(b.t, 1796418000000);
  EXPECT_EQ(b.T, 1796421599999);
  EXPECT_EQ(b.s, "BTC");
  EXPECT_EQ(b.i, "1h");
  expectPrice(b.o, "48802.0", 4'880'200'000'000);
  expectPrice(b.c, "48074.0", 4'807'400'000'000);
  expectPrice(b.h, "48890.0", 4'889'000'000'000);
  expectPrice(b.l, "47830.0", 4'783'000'000'000);
  expectQuantity(b.v, "8469.39011", 846'939'011'000);
  EXPECT_EQ(b.n, 65295);

  const hl::Candle& c = candles[2];
  EXPECT_EQ(c.t, 1796421600000);
  EXPECT_EQ(c.T, 1796425199999);
  expectPrice(c.o, "48073.0", 4'807'300'000'000);
  expectPrice(c.c, "46019.0", 4'601'900'000'000);
  expectPrice(c.h, "48809.0", 4'880'900'000'000);
  expectPrice(c.l, "44547.0", 4'454'700'000'000);
  expectQuantity(c.v, "35531.70828", 3'553'170'828'000);
  EXPECT_EQ(c.n, 153812);
}

TEST(HlInfoMarketDecode, CandleSnapshotOfAnEmptyRange)
{
  const auto r = hl::parse<info::CandleSnapshot::Response>("[]");
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_TRUE(r.value.empty());
}

TEST(HlInfoMarketDecode, RecentTrades)
{
  const std::vector<hl::Trade> trades = decoded<info::RecentTrades>("recentTrades.json");
  ASSERT_EQ(trades.size(), 3u);

  const hl::Trade& a = trades[0];
  EXPECT_EQ(a.coin, "BTC");
  EXPECT_EQ(a.side, "B");
  expectPrice(a.px, "44048.0", 4'404'800'000'000);
  expectQuantity(a.sz, "0.00417", 417'000);
  EXPECT_EQ(a.time, 1796439658047);
  EXPECT_EQ(a.hash, "0x" + std::string(64, '0'));
  EXPECT_EQ(a.tid, 256591061324316u);
  EXPECT_EQ(a.users.first, addr(1));
  EXPECT_EQ(a.users.second, addr(2));

  const hl::Trade& b = trades[1];
  EXPECT_EQ(b.coin, "BTC");
  EXPECT_EQ(b.side, "B");
  expectPrice(b.px, "44052.0", 4'405'200'000'000);
  expectQuantity(b.sz, "0.11738", 11'738'000);
  EXPECT_EQ(b.time, 1796439657438);
  EXPECT_EQ(b.hash, "0xb2c471220c1f040fb43e044a43a2e102031c0007a71222e1568d1c74cb12ddfa");
  EXPECT_EQ(b.tid, 400953852456908u);
  EXPECT_EQ(b.users.first, addr(3));
  EXPECT_EQ(b.users.second, addr(4));

  const hl::Trade& c = trades[2];
  expectPrice(c.px, "44052.0", 4'405'200'000'000);
  expectQuantity(c.sz, "0.14908", 14'908'000);
  EXPECT_EQ(c.time, 1796439657438);
  EXPECT_EQ(c.hash, b.hash);
  EXPECT_EQ(c.tid, 485587151430687u);
  EXPECT_EQ(c.users.first, addr(3));
  EXPECT_EQ(c.users.second, addr(4));
}

// The fixture's first perp dex entries: plain, delisted, and delisted
// strict-isolated.
void expectMainUniverse(const hl::PerpMeta& meta)
{
  ASSERT_EQ(meta.universe.size(), 3u);

  const hl::PerpAssetMeta& btc = meta.universe[0];
  EXPECT_EQ(btc.name, "BTC");
  EXPECT_EQ(btc.szDecimals, 5);
  EXPECT_EQ(btc.maxLeverage, 40);
  EXPECT_EQ(btc.marginTableId, 56);
  EXPECT_FALSE(btc.onlyIsolated.has_value());
  EXPECT_FALSE(btc.isDelisted.has_value());
  EXPECT_FALSE(btc.marginMode.has_value());
  EXPECT_FALSE(btc.growthMode.has_value());
  EXPECT_FALSE(btc.lastGrowthModeChangeTime.has_value());
  EXPECT_FALSE(btc.lastFeeScaleChangeTime.has_value());
  EXPECT_FALSE(btc.deployerFeeScale.has_value());

  const hl::PerpAssetMeta& matic = meta.universe[1];
  EXPECT_EQ(matic.name, "MATIC");
  EXPECT_EQ(matic.szDecimals, 1);
  EXPECT_EQ(matic.maxLeverage, 20);
  EXPECT_EQ(matic.marginTableId, 20);
  EXPECT_FALSE(matic.onlyIsolated.has_value());
  EXPECT_EQ(matic.isDelisted, true);
  EXPECT_FALSE(matic.marginMode.has_value());

  const hl::PerpAssetMeta& hpos = meta.universe[2];
  EXPECT_EQ(hpos.name, "HPOS");
  EXPECT_EQ(hpos.szDecimals, 0);
  EXPECT_EQ(hpos.maxLeverage, 3);
  EXPECT_EQ(hpos.marginTableId, 3);
  EXPECT_EQ(hpos.onlyIsolated, true);
  EXPECT_EQ(hpos.isDelisted, true);
  EXPECT_EQ(hpos.marginMode, "strictIsolated");
  EXPECT_FALSE(hpos.growthMode.has_value());
  EXPECT_FALSE(hpos.deployerFeeScale.has_value());

  ASSERT_EQ(meta.marginTables.size(), 3u);
  EXPECT_EQ(meta.marginTables[0].first, 50);
  EXPECT_EQ(meta.marginTables[0].second.description, "");
  ASSERT_EQ(meta.marginTables[0].second.marginTiers.size(), 1u);
  EXPECT_EQ(meta.marginTables[0].second.marginTiers[0].lowerBound.text(), "0.0");
  EXPECT_EQ(meta.marginTables[0].second.marginTiers[0].maxLeverage, 50);

  EXPECT_EQ(meta.marginTables[1].first, 51);
  EXPECT_EQ(meta.marginTables[1].second.description, "tiered 10x");
  ASSERT_EQ(meta.marginTables[1].second.marginTiers.size(), 2u);
  EXPECT_EQ(meta.marginTables[1].second.marginTiers[0].lowerBound.text(), "0.0");
  EXPECT_EQ(meta.marginTables[1].second.marginTiers[0].maxLeverage, 10);
  EXPECT_EQ(meta.marginTables[1].second.marginTiers[1].lowerBound.text(), "3000000.0");
  EXPECT_EQ(meta.marginTables[1].second.marginTiers[1].maxLeverage, 5);

  EXPECT_EQ(meta.marginTables[2].first, 56);
  EXPECT_EQ(meta.marginTables[2].second.description, "tiered 40x");
  ASSERT_EQ(meta.marginTables[2].second.marginTiers.size(), 2u);
  EXPECT_EQ(meta.marginTables[2].second.marginTiers[0].lowerBound.text(), "0.0");
  EXPECT_EQ(meta.marginTables[2].second.marginTiers[0].maxLeverage, 40);
  EXPECT_EQ(meta.marginTables[2].second.marginTiers[1].lowerBound.text(), "150000000.0");
  EXPECT_EQ(meta.marginTables[2].second.marginTiers[1].maxLeverage, 20);

  EXPECT_EQ(meta.collateralToken, 0);
}

// A builder-deployed dex's entries may carry growth mode and fee scale keys,
// which the first perp dex never has.
void expectXyzUniverse(const hl::PerpMeta& meta)
{
  ASSERT_EQ(meta.universe.size(), 3u);

  const hl::PerpAssetMeta& xyz100 = meta.universe[0];
  EXPECT_EQ(xyz100.name, "xyz:XYZ100");
  EXPECT_EQ(xyz100.szDecimals, 4);
  EXPECT_EQ(xyz100.maxLeverage, 30);
  EXPECT_EQ(xyz100.marginTableId, 30);
  EXPECT_FALSE(xyz100.onlyIsolated.has_value());
  EXPECT_FALSE(xyz100.isDelisted.has_value());
  EXPECT_FALSE(xyz100.marginMode.has_value());
  EXPECT_EQ(xyz100.growthMode, "enabled");
  EXPECT_FALSE(xyz100.lastGrowthModeChangeTime.has_value());
  EXPECT_EQ(xyz100.lastFeeScaleChangeTime, "2025-11-23T17:37:10.033211662");
  EXPECT_EQ(textOf(xyz100.deployerFeeScale), "1.0");

  const hl::PerpAssetMeta& hood = meta.universe[1];
  EXPECT_EQ(hood.name, "xyz:HOOD");
  EXPECT_EQ(hood.szDecimals, 3);
  EXPECT_EQ(hood.maxLeverage, 10);
  EXPECT_EQ(hood.marginTableId, 10);
  EXPECT_EQ(hood.onlyIsolated, true);
  EXPECT_FALSE(hood.isDelisted.has_value());
  EXPECT_EQ(hood.marginMode, "noCross");
  EXPECT_EQ(hood.growthMode, "enabled");
  EXPECT_EQ(hood.lastFeeScaleChangeTime, "2025-11-23T17:37:10.033211662");
  EXPECT_EQ(textOf(hood.deployerFeeScale), "1.0");

  const hl::PerpAssetMeta& ymtc = meta.universe[2];
  EXPECT_EQ(ymtc.name, "xyz:YMTC");
  EXPECT_EQ(ymtc.szDecimals, 1);
  EXPECT_EQ(ymtc.maxLeverage, 5);
  EXPECT_EQ(ymtc.marginTableId, 5);
  EXPECT_EQ(ymtc.onlyIsolated, true);
  EXPECT_EQ(ymtc.isDelisted, true);
  EXPECT_EQ(ymtc.marginMode, "strictIsolated");
  EXPECT_FALSE(ymtc.growthMode.has_value());
  EXPECT_FALSE(ymtc.lastGrowthModeChangeTime.has_value());
  EXPECT_FALSE(ymtc.lastFeeScaleChangeTime.has_value());
  EXPECT_EQ(textOf(ymtc.deployerFeeScale), "1.0");

  ASSERT_EQ(meta.marginTables.size(), 1u);
  EXPECT_EQ(meta.marginTables[0].first, 50);
  EXPECT_EQ(meta.marginTables[0].second.description, "");
  ASSERT_EQ(meta.marginTables[0].second.marginTiers.size(), 1u);
  EXPECT_EQ(meta.marginTables[0].second.marginTiers[0].lowerBound.text(), "0.0");
  EXPECT_EQ(meta.marginTables[0].second.marginTiers[0].maxLeverage, 50);
  EXPECT_EQ(meta.collateralToken, 0);
}

TEST(HlInfoMarketDecode, Meta) { expectMainUniverse(decoded<info::Meta>("meta.json")); }

TEST(HlInfoMarketDecode, MetaOfABuilderDex)
{
  expectXyzUniverse(decoded<info::Meta>("meta_xyz.json"));
}

// Neither marginTableId nor collateralToken.
TEST(HlInfoMarketDecode, MetaDocumentationExample)
{
  const hl::PerpMeta meta = decoded<info::Meta>("meta_doc.json");
  ASSERT_EQ(meta.universe.size(), 4u);
  EXPECT_FALSE(meta.collateralToken.has_value());

  EXPECT_EQ(meta.universe[0].name, "BTC");
  EXPECT_EQ(meta.universe[0].szDecimals, 5);
  EXPECT_EQ(meta.universe[0].maxLeverage, 50);
  EXPECT_FALSE(meta.universe[0].marginTableId.has_value());
  EXPECT_FALSE(meta.universe[0].onlyIsolated.has_value());

  EXPECT_EQ(meta.universe[1].name, "ETH");
  EXPECT_EQ(meta.universe[1].szDecimals, 4);
  EXPECT_EQ(meta.universe[1].maxLeverage, 50);

  EXPECT_EQ(meta.universe[2].name, "HPOS");
  EXPECT_EQ(meta.universe[2].szDecimals, 0);
  EXPECT_EQ(meta.universe[2].maxLeverage, 3);
  EXPECT_EQ(meta.universe[2].onlyIsolated, true);
  EXPECT_FALSE(meta.universe[2].isDelisted.has_value());
  EXPECT_FALSE(meta.universe[2].marginMode.has_value());

  EXPECT_EQ(meta.universe[3].name, "LOOM");
  EXPECT_EQ(meta.universe[3].szDecimals, 1);
  EXPECT_EQ(meta.universe[3].maxLeverage, 3);
  EXPECT_FALSE(meta.universe[3].marginTableId.has_value());
  EXPECT_EQ(meta.universe[3].onlyIsolated, true);
  EXPECT_EQ(meta.universe[3].isDelisted, true);
  EXPECT_EQ(meta.universe[3].marginMode, "strictIsolated");

  ASSERT_EQ(meta.marginTables.size(), 2u);
  EXPECT_EQ(meta.marginTables[0].first, 50);
  EXPECT_EQ(meta.marginTables[1].first, 51);
  EXPECT_EQ(meta.marginTables[1].second.description, "tiered 10x");
  ASSERT_EQ(meta.marginTables[1].second.marginTiers.size(), 2u);
  EXPECT_EQ(meta.marginTables[1].second.marginTiers[1].lowerBound.text(), "3000000.0");
  EXPECT_EQ(meta.marginTables[1].second.marginTiers[1].maxLeverage, 5);
}

TEST(HlInfoMarketDecode, MetaAndAssetCtxs)
{
  const hl::MetaAndAssetCtxs answer = decoded<info::MetaAndAssetCtxs>("metaAndAssetCtxs.json");
  expectMainUniverse(answer.first);

  const std::vector<hl::PerpAssetCtx>& ctxs = answer.second;
  ASSERT_EQ(ctxs.size(), 3u);

  const hl::PerpAssetCtx& btc = ctxs[0];
  EXPECT_EQ(btc.funding.text(), "0.0000125");
  EXPECT_EQ(btc.openInterest.text(), "48576.89818");
  EXPECT_EQ(btc.prevDayPx.text(), "52000.0");
  EXPECT_EQ(btc.dayNtlVlm.text(), "13888746922.6180076599");
  EXPECT_EQ(textOf(btc.premium), "0.0002453876");
  EXPECT_EQ(btc.oraclePx.text(), "44012.0");
  EXPECT_EQ(btc.markPx.text(), "44020.0");
  EXPECT_EQ(textOf(btc.midPx), "44040.5");
  ASSERT_TRUE(btc.impactPxs.has_value());
  EXPECT_EQ(btc.impactPxs->first.text(), "44022.8");
  EXPECT_EQ(btc.impactPxs->second.text(), "44041.0");
  EXPECT_EQ(textOf(btc.dayBaseVlm), "287757.3836400002");

  // A delisted asset: nobody quotes it.
  const hl::PerpAssetCtx& matic = ctxs[1];
  EXPECT_EQ(matic.funding.text(), "0.0");
  EXPECT_EQ(matic.openInterest.text(), "0.0");
  EXPECT_EQ(matic.prevDayPx.text(), "0.37621");
  EXPECT_EQ(matic.dayNtlVlm.text(), "0.0");
  EXPECT_FALSE(matic.premium.has_value());
  EXPECT_EQ(matic.oraclePx.text(), "0.3754");
  EXPECT_EQ(matic.markPx.text(), "0.37621");
  EXPECT_FALSE(matic.midPx.has_value());
  EXPECT_FALSE(matic.impactPxs.has_value());
  EXPECT_EQ(textOf(matic.dayBaseVlm), "0.0");

  const hl::PerpAssetCtx& hpos = ctxs[2];
  EXPECT_EQ(hpos.prevDayPx.text(), "0.041873");
  EXPECT_EQ(hpos.oraclePx.text(), "0.042203");
  EXPECT_EQ(hpos.markPx.text(), "0.041873");
  EXPECT_FALSE(hpos.premium.has_value());
  EXPECT_FALSE(hpos.midPx.has_value());
  EXPECT_FALSE(hpos.impactPxs.has_value());
}

TEST(HlInfoMarketDecode, MetaAndAssetCtxsOfABuilderDex)
{
  const hl::MetaAndAssetCtxs answer = decoded<info::MetaAndAssetCtxs>("metaAndAssetCtxs_xyz.json");
  expectXyzUniverse(answer.first);

  const std::vector<hl::PerpAssetCtx>& ctxs = answer.second;
  ASSERT_EQ(ctxs.size(), 3u);

  EXPECT_EQ(ctxs[0].funding.text(), "0.0000767494");
  EXPECT_EQ(ctxs[0].openInterest.text(), "13034.1484");
  EXPECT_EQ(ctxs[0].prevDayPx.text(), "27162.0");
  EXPECT_EQ(ctxs[0].dayNtlVlm.text(), "634326284.4007003307");
  EXPECT_EQ(textOf(ctxs[0].premium), "0.0022280472");
  EXPECT_EQ(ctxs[0].oraclePx.text(), "26705.0");
  EXPECT_EQ(ctxs[0].markPx.text(), "26746.0");
  EXPECT_EQ(textOf(ctxs[0].midPx), "26764.5");
  ASSERT_TRUE(ctxs[0].impactPxs.has_value());
  EXPECT_EQ(ctxs[0].impactPxs->first.text(), "26764.0");
  EXPECT_EQ(ctxs[0].impactPxs->second.text(), "26765.0");
  EXPECT_EQ(textOf(ctxs[0].dayBaseVlm), "23520.6347");

  EXPECT_EQ(ctxs[1].funding.text(), "0.000063709");
  EXPECT_EQ(ctxs[1].openInterest.text(), "104026.468");
  EXPECT_EQ(ctxs[1].markPx.text(), "67.377");
  EXPECT_EQ(textOf(ctxs[1].midPx), "67.491");
  ASSERT_TRUE(ctxs[1].impactPxs.has_value());
  EXPECT_EQ(ctxs[1].impactPxs->first.text(), "67.47");
  EXPECT_EQ(ctxs[1].impactPxs->second.text(), "67.503");

  EXPECT_EQ(ctxs[2].funding.text(), "0.0");
  EXPECT_EQ(ctxs[2].prevDayPx.text(), "10.0");
  EXPECT_EQ(ctxs[2].oraclePx.text(), "10.0");
  EXPECT_EQ(ctxs[2].markPx.text(), "10.0");
  EXPECT_FALSE(ctxs[2].premium.has_value());
  EXPECT_FALSE(ctxs[2].midPx.has_value());
  EXPECT_FALSE(ctxs[2].impactPxs.has_value());
  EXPECT_EQ(textOf(ctxs[2].dayBaseVlm), "0.0");
}

// Contexts without dayBaseVlm, universe entries without marginTableId.
TEST(HlInfoMarketDecode, MetaAndAssetCtxsDocumentationExample)
{
  const hl::MetaAndAssetCtxs answer = decoded<info::MetaAndAssetCtxs>("metaAndAssetCtxs_doc.json");
  ASSERT_EQ(answer.first.universe.size(), 3u);
  EXPECT_EQ(answer.first.universe[0].name, "BTC");
  EXPECT_FALSE(answer.first.universe[0].marginTableId.has_value());
  EXPECT_EQ(answer.first.universe[2].name, "HPOS");
  EXPECT_EQ(answer.first.universe[2].onlyIsolated, true);
  ASSERT_EQ(answer.first.marginTables.size(), 1u);
  EXPECT_EQ(answer.first.collateralToken, 0);

  ASSERT_EQ(answer.second.size(), 3u);
  const hl::PerpAssetCtx& a = answer.second[0];
  EXPECT_EQ(a.dayNtlVlm.text(), "1169046.29406");
  EXPECT_EQ(a.funding.text(), "0.0000125");
  ASSERT_TRUE(a.impactPxs.has_value());
  EXPECT_EQ(a.impactPxs->first.text(), "14.3047");
  EXPECT_EQ(a.impactPxs->second.text(), "14.3444");
  EXPECT_EQ(a.markPx.text(), "14.3161");
  EXPECT_EQ(textOf(a.midPx), "14.314");
  EXPECT_EQ(a.openInterest.text(), "688.11");
  EXPECT_EQ(a.oraclePx.text(), "14.32");
  EXPECT_EQ(textOf(a.premium), "0.00031774");
  EXPECT_EQ(a.prevDayPx.text(), "15.322");
  EXPECT_FALSE(a.dayBaseVlm.has_value());
  EXPECT_FALSE(answer.second[1].dayBaseVlm.has_value());
  EXPECT_EQ(answer.second[2].markPx.text(), "8.4542");
  EXPECT_FALSE(answer.second[2].dayBaseVlm.has_value());
}

// A builder dex entry with lastGrowthModeChangeTime instead of
// lastFeeScaleChangeTime.
TEST(HlInfoMarketDecode, MetaAndAssetCtxsDocumentationExampleOfABuilderDex)
{
  const hl::MetaAndAssetCtxs answer =
      decoded<info::MetaAndAssetCtxs>("metaAndAssetCtxs_xyz_doc.json");
  ASSERT_EQ(answer.first.universe.size(), 3u);
  const hl::PerpAssetMeta& xyz100 = answer.first.universe[0];
  EXPECT_EQ(xyz100.name, "xyz:XYZ100");
  EXPECT_EQ(xyz100.szDecimals, 4);
  EXPECT_EQ(xyz100.maxLeverage, 20);
  EXPECT_EQ(xyz100.marginTableId, 20);
  EXPECT_EQ(xyz100.onlyIsolated, true);
  EXPECT_EQ(xyz100.marginMode, "strictIsolated");
  EXPECT_EQ(xyz100.growthMode, "enabled");
  EXPECT_EQ(xyz100.lastGrowthModeChangeTime, "2025-11-23T17:21:40.390706535");
  EXPECT_FALSE(xyz100.lastFeeScaleChangeTime.has_value());
  EXPECT_FALSE(xyz100.deployerFeeScale.has_value());
  EXPECT_EQ(answer.first.universe[1].name, "xyz:TSLA");
  EXPECT_EQ(answer.first.universe[2].name, "xyz:NVDA");
  EXPECT_EQ(answer.first.universe[2].lastGrowthModeChangeTime, "2025-11-23T17:21:40.390706535");

  ASSERT_EQ(answer.second.size(), 3u);
  EXPECT_EQ(answer.second[0].funding.text(), "0.0002110251");
  EXPECT_EQ(textOf(answer.second[0].premium), "0.0031136686");
  EXPECT_EQ(textOf(answer.second[0].midPx), "25451.0");
  ASSERT_TRUE(answer.second[0].impactPxs.has_value());
  EXPECT_EQ(answer.second[0].impactPxs->first.text(), "24946.0");
  EXPECT_EQ(answer.second[0].impactPxs->second.text(), "25956.0");
  EXPECT_EQ(textOf(answer.second[0].dayBaseVlm), "0.0183");

  // A mid without a premium and without impact prices.
  EXPECT_FALSE(answer.second[1].premium.has_value());
  EXPECT_EQ(textOf(answer.second[1].midPx), "464.92");
  EXPECT_FALSE(answer.second[1].impactPxs.has_value());

  EXPECT_FALSE(answer.second[2].premium.has_value());
  EXPECT_FALSE(answer.second[2].midPx.has_value());
  EXPECT_FALSE(answer.second[2].impactPxs.has_value());
  EXPECT_EQ(textOf(answer.second[2].dayBaseVlm), "12.389");
}

// One bare meta object per perp dex, not [meta, ctxs] pairs.
TEST(HlInfoMarketDecode, AllPerpMetas)
{
  const hl::AllPerpMetas metas = decoded<info::AllPerpMetas>("allPerpMetas.json");
  ASSERT_EQ(metas.size(), 3u);
  expectMainUniverse(metas[0]);
  expectXyzUniverse(metas[1]);

  // A dex margined in another token, with a three-tier margin table.
  const hl::PerpMeta& flx = metas[2];
  EXPECT_EQ(flx.collateralToken, 360);
  ASSERT_EQ(flx.universe.size(), 3u);

  EXPECT_EQ(flx.universe[0].name, "flx:TSLA");
  EXPECT_EQ(flx.universe[0].szDecimals, 2);
  EXPECT_EQ(flx.universe[0].maxLeverage, 10);
  EXPECT_EQ(flx.universe[0].marginTableId, 10);
  EXPECT_FALSE(flx.universe[0].onlyIsolated.has_value());
  EXPECT_EQ(flx.universe[0].isDelisted, true);
  EXPECT_FALSE(flx.universe[0].marginMode.has_value());
  EXPECT_EQ(flx.universe[0].growthMode, "enabled");
  EXPECT_EQ(flx.universe[0].lastFeeScaleChangeTime, "2025-11-24T21:19:25.980742012");
  EXPECT_EQ(textOf(flx.universe[0].deployerFeeScale), "1.0");

  EXPECT_EQ(flx.universe[1].name, "flx:NVDA");
  EXPECT_EQ(flx.universe[1].lastFeeScaleChangeTime, "2026-03-08T03:42:24.011287219");

  EXPECT_EQ(flx.universe[2].name, "flx:CRCL");
  EXPECT_EQ(flx.universe[2].maxLeverage, 5);
  EXPECT_EQ(flx.universe[2].marginTableId, 5);
  EXPECT_EQ(flx.universe[2].onlyIsolated, true);
  EXPECT_EQ(flx.universe[2].isDelisted, true);
  EXPECT_EQ(flx.universe[2].marginMode, "strictIsolated");

  ASSERT_EQ(flx.marginTables.size(), 3u);
  EXPECT_EQ(flx.marginTables[0].first, 50);
  EXPECT_EQ(flx.marginTables[1].first, 51);
  EXPECT_EQ(flx.marginTables[1].second.description,
            "5x leverage for small positions, 3x for large positions (>$1M)");
  EXPECT_EQ(flx.marginTables[2].first, 53);
  EXPECT_EQ(flx.marginTables[2].second.description,
            "10x/5x/3x leverage tiers based on position size");
  const std::vector<hl::MarginTier>& tiers = flx.marginTables[2].second.marginTiers;
  ASSERT_EQ(tiers.size(), 3u);
  EXPECT_EQ(tiers[0].lowerBound.text(), "0.0");
  EXPECT_EQ(tiers[0].maxLeverage, 10);
  EXPECT_EQ(tiers[1].lowerBound.text(), "500000.0");
  EXPECT_EQ(tiers[1].maxLeverage, 5);
  EXPECT_EQ(tiers[2].lowerBound.text(), "2000000.0");
  EXPECT_EQ(tiers[2].maxLeverage, 3);
}

TEST(HlInfoMarketDecode, PerpDexsStartsWithNullForTheFirstPerpDex)
{
  const hl::PerpDexs dexs = decoded<info::PerpDexs>("perpDexs.json");
  ASSERT_EQ(dexs.size(), 3u);
  EXPECT_FALSE(dexs[0].has_value());

  ASSERT_TRUE(dexs[1].has_value());
  const hl::PerpDex& xyz = *dexs[1];
  EXPECT_EQ(xyz.name, "xyz");
  EXPECT_EQ(xyz.fullName, "XYZ");
  EXPECT_EQ(xyz.deployer, addr(1));
  EXPECT_FALSE(xyz.oracleUpdater.has_value());
  EXPECT_EQ(xyz.feeRecipient, addr(2));

  ASSERT_EQ(xyz.assetToStreamingOiCap.size(), 3u);
  EXPECT_EQ(xyz.assetToStreamingOiCap[0].first, "xyz:AAOI");
  EXPECT_EQ(xyz.assetToStreamingOiCap[0].second.text(), "25000000.0");
  EXPECT_EQ(xyz.assetToStreamingOiCap[1].first, "xyz:AAPL");
  EXPECT_EQ(xyz.assetToStreamingOiCap[1].second.text(), "200000000.0");
  EXPECT_EQ(xyz.assetToStreamingOiCap[2].first, "xyz:ACN");
  EXPECT_EQ(xyz.assetToStreamingOiCap[2].second.text(), "25000000.0");

  ASSERT_TRUE(xyz.subDeployers.has_value());
  ASSERT_EQ(xyz.subDeployers->size(), 3u);
  EXPECT_EQ((*xyz.subDeployers)[0].first.name(), "registerAsset");
  EXPECT_EQ((*xyz.subDeployers)[0].second, (std::vector<std::string>{addr(3), addr(4), addr(5)}));
  EXPECT_EQ((*xyz.subDeployers)[1].first.name(), "setOracle");
  EXPECT_EQ((*xyz.subDeployers)[1].second, (std::vector<std::string>{addr(6)}));
  EXPECT_EQ((*xyz.subDeployers)[2].first.name(), "setFeeRecipient");
  EXPECT_EQ((*xyz.subDeployers)[2].second, (std::vector<std::string>{addr(3), addr(5)}));

  ASSERT_EQ(xyz.assetToFundingMultiplier.size(), 3u);
  EXPECT_EQ(xyz.assetToFundingMultiplier[0].first, "xyz:AAOI");
  EXPECT_EQ(xyz.assetToFundingMultiplier[0].second.text(), "0.5");
  EXPECT_EQ(xyz.assetToFundingMultiplier[2].first, "xyz:ACN");
  EXPECT_EQ(xyz.assetToFundingMultiplier[2].second.text(), "0.5");

  ASSERT_TRUE(xyz.assetToFundingInterestRate.has_value());
  ASSERT_EQ(xyz.assetToFundingInterestRate->size(), 3u);
  EXPECT_EQ((*xyz.assetToFundingInterestRate)[0].first, "xyz:EUR");
  EXPECT_EQ((*xyz.assetToFundingInterestRate)[0].second.text(), "0.0");
  EXPECT_EQ((*xyz.assetToFundingInterestRate)[2].first, "xyz:JPY");

  ASSERT_TRUE(xyz.assetToFundingClamp.has_value());
  EXPECT_TRUE(xyz.assetToFundingClamp->empty());

  ASSERT_TRUE(dexs[2].has_value());
  const hl::PerpDex& para = *dexs[2];
  EXPECT_EQ(para.name, "para");
  EXPECT_EQ(para.fullName, "Paragon");
  EXPECT_EQ(para.deployer, addr(7));
  EXPECT_EQ(para.oracleUpdater, addr(7));
  EXPECT_EQ(para.feeRecipient, addr(8));
  ASSERT_EQ(para.assetToStreamingOiCap.size(), 3u);
  EXPECT_EQ(para.assetToStreamingOiCap[0].first, "para:10Y");
  EXPECT_EQ(para.assetToStreamingOiCap[0].second.text(), "25000000.0");
  ASSERT_TRUE(para.subDeployers.has_value());
  ASSERT_EQ(para.subDeployers->size(), 2u);
  EXPECT_EQ((*para.subDeployers)[0].first.name(), "registerAsset");
  EXPECT_EQ((*para.subDeployers)[0].second, (std::vector<std::string>{addr(9)}));
  EXPECT_EQ((*para.subDeployers)[1].first.name(), "setOracle");
  EXPECT_EQ((*para.subDeployers)[1].second, (std::vector<std::string>{addr(10), addr(7)}));
  ASSERT_EQ(para.assetToFundingMultiplier.size(), 3u);
  EXPECT_EQ(para.assetToFundingMultiplier[1].first, "para:2Y");
  EXPECT_EQ(para.assetToFundingMultiplier[1].second.text(), "0.1");
  ASSERT_TRUE(para.assetToFundingInterestRate.has_value());
  EXPECT_TRUE(para.assetToFundingInterestRate->empty());
  ASSERT_TRUE(para.assetToFundingClamp.has_value());
  ASSERT_EQ(para.assetToFundingClamp->size(), 3u);
  EXPECT_EQ((*para.assetToFundingClamp)[0].first, "para:10Y");
  EXPECT_EQ((*para.assetToFundingClamp)[0].second.text(), "0.005");
  EXPECT_EQ((*para.assetToFundingClamp)[2].first, "para:30Y");
  EXPECT_EQ((*para.assetToFundingClamp)[2].second.text(), "0.005");
}

// No subDeployers, interest rates or clamps; null oracle updater and fee
// recipient.
TEST(HlInfoMarketDecode, PerpDexsDocumentationExample)
{
  const hl::PerpDexs dexs = decoded<info::PerpDexs>("perpDexs_doc.json");
  ASSERT_EQ(dexs.size(), 2u);
  EXPECT_FALSE(dexs[0].has_value());
  ASSERT_TRUE(dexs[1].has_value());
  const hl::PerpDex& test = *dexs[1];
  EXPECT_EQ(test.name, "test");
  EXPECT_EQ(test.fullName, "test dex");
  EXPECT_EQ(test.deployer, "0x5e89b26d8d66da9888c835c9bfcc2aa51813e152");
  EXPECT_FALSE(test.oracleUpdater.has_value());
  EXPECT_FALSE(test.feeRecipient.has_value());
  ASSERT_EQ(test.assetToStreamingOiCap.size(), 2u);
  EXPECT_EQ(test.assetToStreamingOiCap[0].first, "COIN1");
  EXPECT_EQ(test.assetToStreamingOiCap[0].second.text(), "100000.0");
  EXPECT_EQ(test.assetToStreamingOiCap[1].first, "COIN2");
  EXPECT_EQ(test.assetToStreamingOiCap[1].second.text(), "200000.0");
  ASSERT_EQ(test.assetToFundingMultiplier.size(), 2u);
  EXPECT_EQ(test.assetToFundingMultiplier[0].first, "COIN1");
  EXPECT_EQ(test.assetToFundingMultiplier[0].second.text(), "1.0");
  EXPECT_EQ(test.assetToFundingMultiplier[1].first, "COIN2");
  EXPECT_EQ(test.assetToFundingMultiplier[1].second.text(), "2.0");
  EXPECT_FALSE(test.subDeployers.has_value());
  EXPECT_FALSE(test.assetToFundingInterestRate.has_value());
  EXPECT_FALSE(test.assetToFundingClamp.has_value());
}

// A HIP-3* operation is an object, {"hip3Star":"setOracle"}, where a plain
// deployer action is a string.
TEST(HlInfoMarketDecode, PerpDexsWithHip3StarSubDeployers)
{
  const auto r = hl::parse<hl::PerpDexs>(fixture("perpDexs_testnet.json"));
  ASSERT_TRUE(r.ok()) << r.error;
  const hl::PerpDexs& dexs = r.value;
  ASSERT_EQ(dexs.size(), 2u);
  EXPECT_FALSE(dexs[0].has_value());
  ASSERT_TRUE(dexs[1].has_value());
  const hl::PerpDex& dex = *dexs[1];
  EXPECT_EQ(dex.name, "hl3");
  EXPECT_EQ(dex.oracleUpdater, addr(12));
  ASSERT_EQ(dex.assetToStreamingOiCap.size(), 1u);
  EXPECT_EQ(dex.assetToStreamingOiCap[0].second.text(), "1000000.0");

  ASSERT_TRUE(dex.subDeployers.has_value());
  const auto& subs = *dex.subDeployers;
  ASSERT_EQ(subs.size(), 4u);

  EXPECT_EQ(subs[0].first.name(), "registerAsset");
  EXPECT_EQ(subs[0].first.value, (std::variant<std::string, hl::Json>{"registerAsset"}));
  EXPECT_EQ(subs[0].second, (std::vector<std::string>{addr(11)}));

  const auto* star = std::get_if<hl::Json>(&subs[1].first.value);
  ASSERT_NE(star, nullptr);
  EXPECT_EQ(star->text, R"({"hip3Star":"setOracle"})");
  EXPECT_EQ(subs[1].first.name(), "") << "an object has no name";
  EXPECT_EQ(subs[1].second, (std::vector<std::string>{addr(12), addr(13)}));

  EXPECT_EQ(subs[2].first.name(), "setOracle");
  EXPECT_FALSE(subs[1].first == subs[2].first)
      << "the HIP-3* setOracle grant is not the deployer's setOracle";

  const auto* approval = std::get_if<hl::Json>(&subs[3].first.value);
  ASSERT_NE(approval, nullptr);
  EXPECT_EQ(approval->text, R"({"hip3Star":"modifyApproval"})");
  EXPECT_EQ(subs[3].second, (std::vector<std::string>{addr(11)}));
}

// Whatever form a variant takes, the entry decodes: a number, an array,
// null.
TEST(HlInfoMarketDecode, ASubDeployerVariantOfAnyOtherFormIsKeptAsSent)
{
  const auto r = hl::parse<std::vector<std::pair<hl::SubDeployerAction, std::vector<std::string>>>>(
      R"([[7,[]],[["a",1],[]],[null,[]],["haltTrading",[]]])");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.size(), 4u);
  EXPECT_EQ(std::get<hl::Json>(r.value[0].first.value).text, "7");
  EXPECT_EQ(std::get<hl::Json>(r.value[1].first.value).text, R"(["a",1])");
  EXPECT_EQ(std::get<hl::Json>(r.value[2].first.value).text, "null");
  EXPECT_EQ(r.value[3].first.name(), "haltTrading");
}

TEST(HlInfoMarketDecode, PerpDexLimits)
{
  const std::optional<hl::PerpDexLimits> answer =
      decoded<info::PerpDexLimits>("perpDexLimits.json");
  ASSERT_TRUE(answer.has_value());
  EXPECT_EQ(answer->totalOiCap.text(), "10000000000.0");
  EXPECT_EQ(answer->oiSzCapPerPerp.text(), "20000000000.0");
  EXPECT_EQ(answer->maxTransferNtl.text(), "3000000000.0");
  ASSERT_EQ(answer->coinToOiCap.size(), 3u);
  EXPECT_EQ(answer->coinToOiCap[0].first, "xyz:AAOI");
  EXPECT_EQ(answer->coinToOiCap[0].second.text(), "25000000.0");
  EXPECT_EQ(answer->coinToOiCap[1].first, "xyz:AAPL");
  EXPECT_EQ(answer->coinToOiCap[1].second.text(), "200000000.0");
  EXPECT_EQ(answer->coinToOiCap[2].first, "xyz:ACN");
  EXPECT_EQ(answer->coinToOiCap[2].second.text(), "25000000.0");

  const auto none = hl::parse<info::PerpDexLimits::Response>("null");
  ASSERT_TRUE(none.ok()) << none.error;
  EXPECT_FALSE(none.value.has_value());
}

TEST(HlInfoMarketDecode, PerpDexStatus)
{
  EXPECT_EQ(decoded<info::PerpDexStatus>("perpDexStatus.json").totalNetDeposit.text(),
            "1676812877.3353970051");
  EXPECT_EQ(decoded<info::PerpDexStatus>("perpDexStatus_xyz.json").totalNetDeposit.text(),
            "1037000562.0976079702");
}

TEST(HlInfoMarketDecode, PerpsAtOpenInterestCap)
{
  EXPECT_EQ(decoded<info::PerpsAtOpenInterestCap>("perpsAtOpenInterestCap.json"),
            (std::vector<std::string>{"CANTO", "FTM", "JELLY"}));

  const auto none = hl::parse<info::PerpsAtOpenInterestCap::Response>("[]");
  ASSERT_TRUE(none.ok()) << none.error;
  EXPECT_TRUE(none.value.empty());
}

TEST(HlInfoMarketDecode, PerpDeployAuctionStatusHasNullEndGasWhileRunning)
{
  const hl::GasAuction a = decoded<info::PerpDeployAuctionStatus>("perpDeployAuctionStatus.json");
  EXPECT_EQ(a.startTimeSeconds, 1796425200);
  EXPECT_EQ(a.durationSeconds, 111600);
  EXPECT_EQ(a.startGas.text(), "500.0");
  EXPECT_EQ(textOf(a.currentGas), "500.0");
  EXPECT_FALSE(a.endGas.has_value());
}

TEST(HlInfoMarketDecode, SpotPairDeployAuctionStatus)
{
  const hl::GasAuction a =
      decoded<info::SpotPairDeployAuctionStatus>("spotPairDeployAuctionStatus.json");
  EXPECT_EQ(a.startTimeSeconds, 1796425200);
  EXPECT_EQ(a.durationSeconds, 111600);
  EXPECT_EQ(a.startGas.text(), "500.0");
  EXPECT_EQ(textOf(a.currentGas), "500.0");
  EXPECT_FALSE(a.endGas.has_value());
}

TEST(HlInfoMarketDecode, GossipPriorityAuctionStatus)
{
  const hl::GossipPriorityAuctionStatus answer =
      decoded<info::GossipPriorityAuctionStatus>("gossipPriorityAuctionStatus.json");

  // The winners of the previous auctions; nobody took the third slot.
  ASSERT_EQ(answer.first.size(), 3u);
  EXPECT_EQ(answer.first[0], "192.0.2.1");
  EXPECT_EQ(answer.first[1], "198.51.100.2");
  EXPECT_FALSE(answer.first[2].has_value());

  ASSERT_EQ(answer.second.size(), 3u);
  EXPECT_EQ(answer.second[0].startTimeSeconds, 1796439600);
  EXPECT_EQ(answer.second[0].durationSeconds, 180);
  EXPECT_EQ(answer.second[0].startGas.text(), "52.2085331");
  EXPECT_EQ(textOf(answer.second[0].currentGas), "36.09541669");
  EXPECT_FALSE(answer.second[0].endGas.has_value());

  EXPECT_EQ(answer.second[1].startTimeSeconds, 1796439600);
  EXPECT_EQ(answer.second[1].durationSeconds, 180);
  EXPECT_EQ(answer.second[1].startGas.text(), "2.9710606");
  EXPECT_EQ(textOf(answer.second[1].currentGas), "2.08326486");
  EXPECT_FALSE(answer.second[1].endGas.has_value());

  EXPECT_EQ(answer.second[2].startGas.text(), "0.1");
  EXPECT_EQ(textOf(answer.second[2].currentGas), "0.1");
  EXPECT_FALSE(answer.second[2].endGas.has_value());
}

TEST(HlInfoMarketDecode, PerpAnnotationIsNullForACoinWithoutOne)
{
  const std::optional<hl::PerpAnnotation> answer =
      decoded<info::PerpAnnotation>("perpAnnotation.json");
  EXPECT_FALSE(answer.has_value());
}

TEST(HlInfoMarketDecode, PerpAnnotation)
{
  const std::optional<hl::PerpAnnotation> answer =
      decoded<info::PerpAnnotation>("perpAnnotation_xyz.json");
  ASSERT_TRUE(answer.has_value());
  EXPECT_EQ(answer->category, "indices");
  EXPECT_EQ(answer->description,
            "XYZ100 tracks a modified market-capitalization-weighted index of 100 of the "
            "largest, most actively-traded, non-financial companies that are listed on a U.S. "
            "stock exchange, serving as a benchmark for large-cap U.S. technology and growth "
            "equities.");
  EXPECT_EQ(answer->displayName, "XYZ100");
  ASSERT_TRUE(answer->keywords.has_value());
  EXPECT_EQ(*answer->keywords, (std::vector<std::string>{"nasdaq", "qqq"}));
}

TEST(HlInfoMarketDecode, PerpAnnotationDocumentationExample)
{
  const std::optional<hl::PerpAnnotation> answer =
      decoded<info::PerpAnnotation>("perpAnnotation_doc.json");
  ASSERT_TRUE(answer.has_value());
  EXPECT_EQ(answer->category, "other");
  EXPECT_EQ(answer->description, "other perps");
  EXPECT_FALSE(answer->displayName.has_value());
  EXPECT_FALSE(answer->keywords.has_value());
}

TEST(HlInfoMarketDecode, PerpCategories)
{
  const hl::PerpCategories categories = decoded<info::PerpCategories>("perpCategories.json");
  ASSERT_EQ(categories.size(), 3u);
  EXPECT_EQ(categories[0], (std::pair<std::string, std::string>{"flx:BTC", "crypto"}));
  EXPECT_EQ(categories[1], (std::pair<std::string, std::string>{"flx:COIN", "stocks"}));
  EXPECT_EQ(categories[2], (std::pair<std::string, std::string>{"flx:COPPER", "commodities"}));
}

TEST(HlInfoMarketDecode, PerpConciseAnnotations)
{
  const hl::PerpConciseAnnotations annotations =
      decoded<info::PerpConciseAnnotations>("perpConciseAnnotations.json");
  ASSERT_EQ(annotations.size(), 3u);

  EXPECT_EQ(annotations[0].first, "flx:BTC");
  EXPECT_EQ(annotations[0].second.category, "crypto");
  EXPECT_FALSE(annotations[0].second.displayName.has_value());
  EXPECT_FALSE(annotations[0].second.keywords.has_value());

  EXPECT_EQ(annotations[1].first, "io:AAPL");
  EXPECT_EQ(annotations[1].second.category, "stocks");
  EXPECT_EQ(annotations[1].second.displayName, "AAPL");
  ASSERT_TRUE(annotations[1].second.keywords.has_value());
  EXPECT_EQ(*annotations[1].second.keywords, (std::vector<std::string>{"apple", "aapl"}));

  EXPECT_EQ(annotations[2].first, "mkts:US500");
  EXPECT_EQ(annotations[2].second.category, "indices");
  EXPECT_FALSE(annotations[2].second.displayName.has_value());
  ASSERT_TRUE(annotations[2].second.keywords.has_value());
  EXPECT_EQ(*annotations[2].second.keywords, (std::vector<std::string>{"S&P500", "SPY"}));
}

TEST(HlInfoMarketDecode, FundingHistory)
{
  const std::vector<hl::FundingHistoryEntry> history =
      decoded<info::FundingHistory>("fundingHistory.json");
  ASSERT_EQ(history.size(), 3u);

  EXPECT_EQ(history[0].coin, "BTC");
  EXPECT_EQ(history[0].fundingRate.text(), "0.0000125");
  EXPECT_EQ(history[0].premium.text(), "-0.0001470788");
  EXPECT_EQ(history[0].time, 1796418000051);

  EXPECT_EQ(history[1].coin, "BTC");
  EXPECT_EQ(history[1].fundingRate.text(), "0.0000125");
  EXPECT_EQ(history[1].premium.text(), "-0.0000456975");
  EXPECT_EQ(history[1].time, 1796421600015);

  EXPECT_EQ(history[2].coin, "BTC");
  EXPECT_EQ(history[2].fundingRate.text(), "0.0000125");
  EXPECT_EQ(history[2].premium.text(), "-0.0000965196");
  EXPECT_EQ(history[2].time, 1796425200025);
}

TEST(HlInfoMarketDecode, PredictedFundingsWithVenuesThatDoNotListTheCoin)
{
  const hl::PredictedFundings fundings = decoded<info::PredictedFundings>("predictedFundings.json");
  ASSERT_EQ(fundings.size(), 3u);

  // AI: no interval from one venue, null from another.
  EXPECT_EQ(fundings[0].first, "AI");
  const std::vector<hl::VenuePredictedFunding>& ai = fundings[0].second;
  ASSERT_EQ(ai.size(), 3u);
  EXPECT_EQ(ai[0].first, "BinPerp");
  ASSERT_TRUE(ai[0].second.has_value());
  EXPECT_EQ(ai[0].second->fundingRate.text(), "0.0");
  EXPECT_EQ(ai[0].second->nextFundingTime, 1796443200000);
  EXPECT_FALSE(ai[0].second->fundingIntervalHours.has_value());
  EXPECT_EQ(ai[1].first, "HlPerp");
  ASSERT_TRUE(ai[1].second.has_value());
  EXPECT_EQ(ai[1].second->fundingRate.text(), "0.0");
  EXPECT_EQ(ai[1].second->nextFundingTime, 1796436000000);
  EXPECT_EQ(ai[1].second->fundingIntervalHours, 1);
  EXPECT_EQ(ai[2].first, "BybitPerp");
  EXPECT_FALSE(ai[2].second.has_value());

  EXPECT_EQ(fundings[1].first, "APEX");
  const std::vector<hl::VenuePredictedFunding>& apex = fundings[1].second;
  ASSERT_EQ(apex.size(), 3u);
  EXPECT_EQ(apex[0].first, "BinPerp");
  EXPECT_FALSE(apex[0].second.has_value());
  EXPECT_EQ(apex[1].first, "HlPerp");
  ASSERT_TRUE(apex[1].second.has_value());
  EXPECT_EQ(apex[1].second->fundingRate.text(), "0.0000125");
  EXPECT_EQ(apex[2].first, "BybitPerp");
  ASSERT_TRUE(apex[2].second.has_value());
  EXPECT_EQ(apex[2].second->fundingRate.text(), "0.00005");
  EXPECT_EQ(apex[2].second->nextFundingTime, 1796443200000);
  EXPECT_EQ(apex[2].second->fundingIntervalHours, 4);

  // Every venue lists BTC.
  EXPECT_EQ(fundings[2].first, "BTC");
  const std::vector<hl::VenuePredictedFunding>& btc = fundings[2].second;
  ASSERT_EQ(btc.size(), 3u);
  EXPECT_EQ(btc[0].first, "BinPerp");
  ASSERT_TRUE(btc[0].second.has_value());
  EXPECT_EQ(btc[0].second->fundingRate.text(), "0.0001");
  EXPECT_EQ(btc[0].second->nextFundingTime, 1796457600000);
  EXPECT_EQ(btc[0].second->fundingIntervalHours, 8);
  EXPECT_EQ(btc[1].first, "HlPerp");
  ASSERT_TRUE(btc[1].second.has_value());
  EXPECT_EQ(btc[1].second->fundingRate.text(), "0.0000125");
  EXPECT_EQ(btc[1].second->nextFundingTime, 1796436000000);
  EXPECT_EQ(btc[1].second->fundingIntervalHours, 1);
  EXPECT_EQ(btc[2].first, "BybitPerp");
  ASSERT_TRUE(btc[2].second.has_value());
  EXPECT_EQ(btc[2].second->fundingRate.text(), "0.0001");
  EXPECT_EQ(btc[2].second->nextFundingTime, 1796457600000);
  EXPECT_EQ(btc[2].second->fundingIntervalHours, 8);
}

void expectSpotMeta(const hl::SpotMeta& meta)
{
  ASSERT_EQ(meta.universe.size(), 2u);
  EXPECT_EQ(meta.universe[0].tokens, (std::pair<int, int>{1, 0}));
  EXPECT_EQ(meta.universe[0].name, "PURR/USDC");
  EXPECT_EQ(meta.universe[0].index, 0);
  EXPECT_TRUE(meta.universe[0].isCanonical);
  // The spot index is not the position in the array.
  EXPECT_EQ(meta.universe[1].tokens, (std::pair<int, int>{870, 0}));
  EXPECT_EQ(meta.universe[1].name, "@1154");
  EXPECT_EQ(meta.universe[1].index, 1154);
  EXPECT_FALSE(meta.universe[1].isCanonical);
  EXPECT_EQ(hl::spotCoin(meta.universe[1].index), meta.universe[1].name);
  EXPECT_EQ(hl::spotAssetId(meta.universe[1].index), 11154);

  ASSERT_EQ(meta.tokens.size(), 3u);
  const hl::SpotToken& usdc = meta.tokens[0];
  EXPECT_EQ(usdc.name, "USDC");
  EXPECT_EQ(usdc.szDecimals, 8);
  EXPECT_EQ(usdc.weiDecimals, 8);
  EXPECT_EQ(usdc.index, 0);
  EXPECT_EQ(usdc.tokenId, "0x6d1e7cde53ba9467b783cb7c530ce054");
  EXPECT_TRUE(usdc.isCanonical);
  ASSERT_TRUE(usdc.evmContract.has_value());
  EXPECT_EQ(usdc.evmContract->address, "0x6b9e773128f453f5c2c60935ee2de2cbc5390a24");
  EXPECT_EQ(usdc.evmContract->evm_extra_wei_decimals, -2);
  EXPECT_FALSE(usdc.fullName.has_value());
  EXPECT_EQ(textOf(usdc.deployerTradingFeeShare), "0.0");
  EXPECT_FALSE(usdc.deployerLabel.has_value());

  const hl::SpotToken& purr = meta.tokens[1];
  EXPECT_EQ(purr.name, "PURR");
  EXPECT_EQ(purr.szDecimals, 0);
  EXPECT_EQ(purr.weiDecimals, 5);
  EXPECT_EQ(purr.index, 1);
  EXPECT_EQ(purr.tokenId, "0xc1fb593aeffbeb02f85e0308e9956a90");
  EXPECT_TRUE(purr.isCanonical);
  ASSERT_TRUE(purr.evmContract.has_value());
  EXPECT_EQ(purr.evmContract->address, "0x9b498c3c8a0b8cd8ba1d9851d40d186f1872b44e");
  EXPECT_EQ(purr.evmContract->evm_extra_wei_decimals, 13);
  EXPECT_FALSE(purr.fullName.has_value());
  EXPECT_FALSE(purr.deployerLabel.has_value());

  const hl::SpotToken& sl = meta.tokens[2];
  EXPECT_EQ(sl.name, "SL");
  EXPECT_EQ(sl.szDecimals, 2);
  EXPECT_EQ(sl.weiDecimals, 8);
  EXPECT_EQ(sl.index, 870);
  EXPECT_EQ(sl.tokenId, "0xb7cd6c85fcf8b649aaa159b374cfda6e");
  EXPECT_FALSE(sl.isCanonical);
  EXPECT_FALSE(sl.evmContract.has_value());
  EXPECT_EQ(sl.fullName, "SASEUL");
  EXPECT_EQ(textOf(sl.deployerTradingFeeShare), "1.0");
  EXPECT_EQ(sl.deployerLabel, "sl");
}

TEST(HlInfoMarketDecode, SpotMeta) { expectSpotMeta(decoded<info::SpotMeta>("spotMeta.json")); }

// Tokens without deployerTradingFeeShare.
TEST(HlInfoMarketDecode, SpotMetaDocumentationExample)
{
  const hl::SpotMeta meta = decoded<info::SpotMeta>("spotMeta_doc.json");
  ASSERT_EQ(meta.tokens.size(), 3u);
  EXPECT_EQ(meta.tokens[0].name, "USDC");
  EXPECT_FALSE(meta.tokens[0].evmContract.has_value());
  EXPECT_FALSE(meta.tokens[0].fullName.has_value());
  EXPECT_FALSE(meta.tokens[0].deployerTradingFeeShare.has_value());
  EXPECT_FALSE(meta.tokens[0].deployerLabel.has_value());
  EXPECT_EQ(meta.tokens[2].name, "HFUN");
  EXPECT_EQ(meta.tokens[2].szDecimals, 2);
  EXPECT_EQ(meta.tokens[2].weiDecimals, 8);
  EXPECT_EQ(meta.tokens[2].index, 2);
  EXPECT_EQ(meta.tokens[2].tokenId, "0xbaf265ef389da684513d98d68edf4eae");
  EXPECT_FALSE(meta.tokens[2].isCanonical);
  EXPECT_FALSE(meta.tokens[2].deployerTradingFeeShare.has_value());

  ASSERT_EQ(meta.universe.size(), 2u);
  EXPECT_EQ(meta.universe[0].name, "PURR/USDC");
  EXPECT_EQ(meta.universe[0].tokens, (std::pair<int, int>{1, 0}));
  EXPECT_EQ(meta.universe[1].name, "@1");
  EXPECT_EQ(meta.universe[1].tokens, (std::pair<int, int>{2, 0}));
  EXPECT_EQ(meta.universe[1].index, 1);
  EXPECT_FALSE(meta.universe[1].isCanonical);
}

TEST(HlInfoMarketDecode, SpotMetaAndAssetCtxs)
{
  const hl::SpotMetaAndAssetCtxs answer =
      decoded<info::SpotMetaAndAssetCtxs>("spotMetaAndAssetCtxs.json");
  expectSpotMeta(answer.first);

  const std::vector<hl::SpotAssetCtx>& ctxs = answer.second;
  ASSERT_EQ(ctxs.size(), 3u);

  EXPECT_EQ(ctxs[0].prevDayPx.text(), "0.071171");
  EXPECT_EQ(ctxs[0].dayNtlVlm.text(), "3330667.8831780003");
  EXPECT_EQ(ctxs[0].markPx.text(), "0.058447");
  EXPECT_EQ(textOf(ctxs[0].midPx), "0.058537");
  EXPECT_EQ(textOf(ctxs[0].circulatingSupply), "594548390.9377800226");
  EXPECT_EQ(ctxs[0].coin, "PURR/USDC");
  EXPECT_EQ(textOf(ctxs[0].totalSupply), "594548402.2443000078");
  EXPECT_EQ(textOf(ctxs[0].dayBaseVlm), "52471216.0");

  // An outcome side with an empty book: no mid. Its total supply exceeds an
  // eight-digit fixed point. Contexts match the universe by coin, not by
  // position.
  EXPECT_EQ(ctxs[1].prevDayPx.text(), "0.0");
  EXPECT_EQ(ctxs[1].dayNtlVlm.text(), "0.0");
  EXPECT_EQ(ctxs[1].markPx.text(), "0.5");
  EXPECT_FALSE(ctxs[1].midPx.has_value());
  EXPECT_EQ(textOf(ctxs[1].circulatingSupply), "5051.0");
  EXPECT_EQ(ctxs[1].coin, "#556630");
  EXPECT_EQ(ctxs[1].coin, hl::outcomeCoin(55663, 0));
  EXPECT_EQ(textOf(ctxs[1].totalSupply), "184467440737095.53125");
  EXPECT_FALSE(ctxs[1].totalSupply->quantity().has_value());
  EXPECT_EQ(textOf(ctxs[1].dayBaseVlm), "0.0");

  EXPECT_EQ(ctxs[2].prevDayPx.text(), "0.001678");
  EXPECT_EQ(ctxs[2].dayNtlVlm.text(), "3625.77760916");
  EXPECT_EQ(ctxs[2].markPx.text(), "0.001639");
  EXPECT_EQ(textOf(ctxs[2].midPx), "0.001639");
  EXPECT_EQ(textOf(ctxs[2].circulatingSupply), "5499999999.8412866592");
  EXPECT_EQ(ctxs[2].coin, "@1154");
  EXPECT_EQ(textOf(ctxs[2].totalSupply), "5499999999.8412866592");
  EXPECT_EQ(textOf(ctxs[2].dayBaseVlm), "2197279.48");
}

// A context with four keys only.
TEST(HlInfoMarketDecode, SpotMetaAndAssetCtxsDocumentationExample)
{
  const hl::SpotMetaAndAssetCtxs answer =
      decoded<info::SpotMetaAndAssetCtxs>("spotMetaAndAssetCtxs_doc.json");
  ASSERT_EQ(answer.first.tokens.size(), 2u);
  EXPECT_EQ(answer.first.tokens[1].name, "PURR");
  ASSERT_EQ(answer.first.universe.size(), 1u);
  EXPECT_EQ(answer.first.universe[0].name, "PURR/USDC");

  ASSERT_EQ(answer.second.size(), 1u);
  const hl::SpotAssetCtx& ctx = answer.second[0];
  EXPECT_EQ(ctx.dayNtlVlm.text(), "8906.0");
  EXPECT_EQ(ctx.markPx.text(), "0.14");
  EXPECT_EQ(textOf(ctx.midPx), "0.209265");
  EXPECT_EQ(ctx.prevDayPx.text(), "0.20432");
  EXPECT_FALSE(ctx.circulatingSupply.has_value());
  EXPECT_FALSE(ctx.coin.has_value());
  EXPECT_FALSE(ctx.totalSupply.has_value());
  EXPECT_FALSE(ctx.dayBaseVlm.has_value());
}

TEST(HlInfoMarketDecode, SpotDeployStateOfAUserDeployingNothing)
{
  const hl::SpotDeployState state = decoded<info::SpotDeployState>("spotDeployState.json");
  EXPECT_TRUE(state.states.empty());
  EXPECT_EQ(state.gasAuction.startTimeSeconds, 1796425200);
  EXPECT_EQ(state.gasAuction.durationSeconds, 111600);
  EXPECT_EQ(state.gasAuction.startGas.text(), "1092.5598835");
  EXPECT_EQ(textOf(state.gasAuction.currentGas), "1015.8575729");
  EXPECT_FALSE(state.gasAuction.endGas.has_value());
}

// A deployment in progress, maxSupply as a JSON number, and an ended auction
// (null currentGas, an endGas).
TEST(HlInfoMarketDecode, SpotDeployStateDocumentationExample)
{
  const hl::SpotDeployState state = decoded<info::SpotDeployState>("spotDeployState_doc.json");
  ASSERT_EQ(state.states.size(), 1u);
  const hl::SpotDeployTokenState& hype = state.states[0];
  EXPECT_EQ(hype.token, 150);
  EXPECT_EQ(hype.spec.name, "HYPE");
  EXPECT_EQ(hype.spec.szDecimals, 2);
  EXPECT_EQ(hype.spec.weiDecimals, 8);
  EXPECT_EQ(hype.fullName, "Hyperliquid");
  EXPECT_FALSE(hype.deployerTradingFeeShare.has_value());
  EXPECT_EQ(hype.spots, (std::vector<int>{107}));
  ASSERT_TRUE(hype.maxSupply.has_value());
  EXPECT_EQ(hype.maxSupply->value.text(), "1000000000");
  EXPECT_EQ(hype.hyperliquidityGenesisBalance.text(), "120000");
  EXPECT_EQ(hype.totalGenesisBalanceWei.text(), "100000000000000000");
  ASSERT_EQ(hype.userGenesisBalances.size(), 1u);
  EXPECT_EQ(hype.userGenesisBalances[0].first, "0xdddddddddddddddddddddddddddddddddddddddd");
  EXPECT_EQ(hype.userGenesisBalances[0].second.text(), "428062211");
  ASSERT_EQ(hype.existingTokenGenesisBalances.size(), 1u);
  EXPECT_EQ(hype.existingTokenGenesisBalances[0].first, 1);
  EXPECT_EQ(hype.existingTokenGenesisBalances[0].second.text(), "0");
  EXPECT_FALSE(hype.blacklistUsers.has_value());

  EXPECT_EQ(state.gasAuction.startTimeSeconds, 1733929200);
  EXPECT_EQ(state.gasAuction.durationSeconds, 111600);
  EXPECT_EQ(state.gasAuction.startGas.text(), "181305.90046");
  EXPECT_FALSE(state.gasAuction.currentGas.has_value());
  EXPECT_EQ(textOf(state.gasAuction.endGas), "181291.247358");
}

constexpr std::string_view kGasAuctionJson =
    R"({"startTimeSeconds":1,"durationSeconds":2,"startGas":"3.0","currentGas":"3.0","endGas":null})";

std::string deployStateWithMaxSupply(std::string_view maxSupply)
{
  std::string doc =
      R"({"states":[{"token":1319,"spec":{"name":"T","szDecimals":2,"weiDecimals":8},)"
      R"("fullName":null,"deployerTradingFeeShare":"1.0","spots":[],"maxSupply":)";
  doc.append(maxSupply);
  doc.append(R"(,"hyperliquidityGenesisBalance":"0.0","totalGenesisBalanceWei":"0",)"
             R"("userGenesisBalances":[],"existingTokenGenesisBalances":[],)"
             R"("blacklistUsers":["0x0000000000000000000000000000000000000001"]}],"gasAuction":)");
  doc.append(kGasAuctionJson);
  doc.append("}");
  return doc;
}

TEST(HlInfoMarketDecode, SpotDeployStateMaxSupplyAsStringNumberOrNull)
{
  const auto text = hl::parse<hl::SpotDeployState>(deployStateWithMaxSupply(R"("1000000000.0")"));
  ASSERT_TRUE(text.ok()) << text.error;
  ASSERT_EQ(text.value.states.size(), 1u);
  const hl::SpotDeployTokenState& s = text.value.states[0];
  EXPECT_EQ(s.token, 1319);
  EXPECT_EQ(s.spec.name, "T");
  EXPECT_FALSE(s.fullName.has_value());
  EXPECT_EQ(textOf(s.deployerTradingFeeShare), "1.0");
  EXPECT_TRUE(s.spots.empty());
  ASSERT_TRUE(s.maxSupply.has_value());
  EXPECT_EQ(s.maxSupply->value.text(), "1000000000.0");
  EXPECT_EQ(s.hyperliquidityGenesisBalance.text(), "0.0");
  EXPECT_EQ(s.totalGenesisBalanceWei.text(), "0");
  EXPECT_TRUE(s.userGenesisBalances.empty());
  EXPECT_TRUE(s.existingTokenGenesisBalances.empty());
  ASSERT_TRUE(s.blacklistUsers.has_value());
  EXPECT_EQ(*s.blacklistUsers, (std::vector<std::string>{addr(1)}));

  const auto integer = hl::parse<hl::SpotDeployState>(deployStateWithMaxSupply("1000000000"));
  ASSERT_TRUE(integer.ok()) << integer.error;
  ASSERT_TRUE(integer.value.states[0].maxSupply.has_value());
  EXPECT_EQ(integer.value.states[0].maxSupply->value.text(), "1000000000");

  // A JSON integer becomes its digits, sign included.
  const auto negative = hl::parse<hl::SpotDeployState>(deployStateWithMaxSupply("-42"));
  ASSERT_TRUE(negative.ok()) << negative.error;
  ASSERT_TRUE(negative.value.states[0].maxSupply.has_value());
  EXPECT_EQ(negative.value.states[0].maxSupply->value.text(), "-42");

  // Above the range of a signed 64-bit integer.
  const auto big = hl::parse<hl::SpotDeployState>(deployStateWithMaxSupply("18446744073709551615"));
  ASSERT_TRUE(big.ok()) << big.error;
  ASSERT_TRUE(big.value.states[0].maxSupply.has_value());
  EXPECT_EQ(big.value.states[0].maxSupply->value.text(), "18446744073709551615");

  const auto fraction = hl::parse<hl::SpotDeployState>(deployStateWithMaxSupply("1.5"));
  ASSERT_TRUE(fraction.ok()) << fraction.error;
  ASSERT_TRUE(fraction.value.states[0].maxSupply.has_value());
  EXPECT_EQ(fraction.value.states[0].maxSupply->value.text(), "1.5");

  const auto none = hl::parse<hl::SpotDeployState>(deployStateWithMaxSupply("null"));
  ASSERT_TRUE(none.ok()) << none.error;
  EXPECT_FALSE(none.value.states[0].maxSupply.has_value());

  // A number with an exponent is written out in positional notation, so the
  // text is always a decimal.
  const auto exponent = hl::parse<hl::SpotDeployState>(deployStateWithMaxSupply("2.5e3"));
  ASSERT_TRUE(exponent.ok()) << exponent.error;
  ASSERT_TRUE(exponent.value.states[0].maxSupply.has_value());
  EXPECT_EQ(exponent.value.states[0].maxSupply->value.text(), "2500");
  EXPECT_TRUE(exponent.value.states[0].maxSupply->value.valid());

  const auto huge = hl::parse<hl::SpotDeployState>(deployStateWithMaxSupply("1e21"));
  ASSERT_TRUE(huge.ok()) << huge.error;
  ASSERT_TRUE(huge.value.states[0].maxSupply.has_value());
  EXPECT_EQ(huge.value.states[0].maxSupply->value.text(), "1000000000000000000000");

  const auto wrong = hl::parse<hl::SpotDeployState>(deployStateWithMaxSupply("true"));
  EXPECT_FALSE(wrong.ok());
  EXPECT_EQ(wrong.error, "states[0].maxSupply: expected decimal string or number, got bool");

  const auto words = hl::parse<hl::SpotDeployState>(deployStateWithMaxSupply(R"("unlimited")"));
  EXPECT_FALSE(words.ok());
  EXPECT_EQ(words.error, R"(states[0].maxSupply: expected decimal, got "unlimited")");
}

// A balance with thousands separators is not a decimal.
TEST(HlInfoMarketDecode, SpotDeployStateRefusesABalanceWithSeparators)
{
  const auto r = hl::parse<hl::SpotDeployState>(
      R"({"states":[{"token":150,"spec":{"name":"HYPE","szDecimals":2,"weiDecimals":8},)"
      R"("spots":[107],"hyperliquidityGenesisBalance":"120000",)"
      R"("totalGenesisBalanceWei":"100000000000000000",)"
      R"("userGenesisBalances":[["0xdddddddddddddddddddddddddddddddddddddddd","428,062,211"]],)"
      R"("existingTokenGenesisBalances":[]}],"gasAuction":)" +
      std::string{kGasAuctionJson} + "}");
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, R"(states[0].userGenesisBalances[0][1]: expected decimal, got "428,062,211")");
}

// USDC was not deployed through the auction: no genesis, deployer, gas, time.
TEST(HlInfoMarketDecode, TokenDetailsWithoutGenesis)
{
  const hl::TokenDetails usdc = decoded<info::TokenDetails>("tokenDetails.json");
  EXPECT_EQ(usdc.name, "USDC");
  EXPECT_EQ(usdc.maxSupply.text(), "1000000000000.0");
  EXPECT_EQ(usdc.totalSupply.text(), "71742552.0303200036");
  EXPECT_EQ(usdc.circulatingSupply.text(), "71742552.0303200036");
  EXPECT_EQ(usdc.szDecimals, 8);
  EXPECT_EQ(usdc.weiDecimals, 0);
  EXPECT_EQ(textOf(usdc.midPx), "1.0");
  EXPECT_EQ(usdc.markPx.text(), "1.0");
  EXPECT_EQ(usdc.prevDayPx.text(), "1.0");
  EXPECT_FALSE(usdc.genesis.has_value());
  EXPECT_FALSE(usdc.deployer.has_value());
  EXPECT_FALSE(usdc.deployGas.has_value());
  EXPECT_FALSE(usdc.deployTime.has_value());
  EXPECT_EQ(usdc.seededUsdc.text(), "0.0");
  EXPECT_TRUE(usdc.nonCirculatingUserBalances.empty());
  EXPECT_EQ(usdc.futureEmissions.text(), "0.0");
}

// HYPE, with the genesis holders cut to three.
TEST(HlInfoMarketDecode, TokenDetailsWithGenesis)
{
  const hl::TokenDetails hype = decoded<info::TokenDetails>("tokenDetails_hype.json");
  EXPECT_EQ(hype.name, "HYPE");
  EXPECT_EQ(hype.maxSupply.text(), "1000000000.0");
  EXPECT_EQ(hype.totalSupply.text(), "998610513.0035494566");
  EXPECT_EQ(hype.circulatingSupply.text(), "300749111.4293755889");
  EXPECT_EQ(hype.szDecimals, 2);
  EXPECT_EQ(hype.weiDecimals, 8);
  EXPECT_EQ(textOf(hype.midPx), "58.4555");
  EXPECT_EQ(hype.markPx.text(), "58.462");
  EXPECT_EQ(hype.prevDayPx.text(), "64.038");

  ASSERT_TRUE(hype.genesis.has_value());
  ASSERT_EQ(hype.genesis->userBalances.size(), 3u);
  EXPECT_EQ(hype.genesis->userBalances[0].first, addr(1));
  EXPECT_EQ(hype.genesis->userBalances[0].second.text(), "1819.26");
  EXPECT_EQ(hype.genesis->userBalances[1].first, addr(2));
  EXPECT_EQ(hype.genesis->userBalances[1].second.text(), "8197.37");
  EXPECT_EQ(hype.genesis->userBalances[2].first, addr(3));
  EXPECT_EQ(hype.genesis->userBalances[2].second.text(), "149.82");
  EXPECT_TRUE(hype.genesis->existingTokenBalances.empty());
  ASSERT_TRUE(hype.genesis->blacklistUsers.has_value());
  EXPECT_TRUE(hype.genesis->blacklistUsers->empty());

  EXPECT_FALSE(hype.deployer.has_value());
  EXPECT_EQ(textOf(hype.deployGas), "0.0");
  EXPECT_EQ(hype.deployTime, "2024-11-29T06:45:52.532");
  EXPECT_EQ(hype.seededUsdc.text(), "0.0");

  ASSERT_EQ(hype.nonCirculatingUserBalances.size(), 3u);
  EXPECT_EQ(hype.nonCirculatingUserBalances[0].first, addr(4));
  EXPECT_EQ(hype.nonCirculatingUserBalances[0].second.text(), "238503496.7485038042");
  EXPECT_EQ(hype.nonCirculatingUserBalances[1].first, "0xfefefefefefefefefefefefefefefefefefefefe");
  EXPECT_EQ(hype.nonCirculatingUserBalances[1].second.text(), "49978658.5047392324");
  EXPECT_EQ(hype.nonCirculatingUserBalances[2].first, addr(0));
  EXPECT_EQ(hype.nonCirculatingUserBalances[2].second.text(), "1673.78676325");
  EXPECT_EQ(hype.futureEmissions.text(), "409377569.4876851439");
}

// A deployer, and a genesis without blacklistUsers.
TEST(HlInfoMarketDecode, TokenDetailsDocumentationExample)
{
  const hl::TokenDetails test = decoded<info::TokenDetails>("tokenDetails_doc.json");
  EXPECT_EQ(test.name, "TEST");
  EXPECT_EQ(test.maxSupply.text(), "1852229076.12716007");
  EXPECT_EQ(test.totalSupply.text(), "851681534.05516005");
  EXPECT_EQ(test.circulatingSupply.text(), "851681534.05516005");
  EXPECT_EQ(test.szDecimals, 0);
  EXPECT_EQ(test.weiDecimals, 5);
  EXPECT_EQ(textOf(test.midPx), "3.2049");
  EXPECT_EQ(test.markPx.text(), "3.2025");
  EXPECT_EQ(test.prevDayPx.text(), "3.2025");
  ASSERT_TRUE(test.genesis.has_value());
  ASSERT_EQ(test.genesis->userBalances.size(), 2u);
  EXPECT_EQ(test.genesis->userBalances[0].first, addr(1));
  EXPECT_EQ(test.genesis->userBalances[0].second.text(), "1000000000.0");
  EXPECT_EQ(test.genesis->userBalances[1].first, "0xffffffffffffffffffffffffffffffffffffffff");
  EXPECT_EQ(test.genesis->userBalances[1].second.text(), "1000000000.0");
  EXPECT_TRUE(test.genesis->existingTokenBalances.empty());
  EXPECT_FALSE(test.genesis->blacklistUsers.has_value());
  EXPECT_EQ(test.deployer, addr(1));
  EXPECT_EQ(textOf(test.deployGas), "100.0");
  EXPECT_EQ(test.deployTime, "2024-06-05T10:50:59.434");
  EXPECT_EQ(test.seededUsdc.text(), "0.0");
  EXPECT_TRUE(test.nonCirculatingUserBalances.empty());
  EXPECT_EQ(test.futureEmissions.text(), "0.0");
}

// A token nobody quotes, and one whose genesis credits holders of another
// token.
TEST(HlInfoMarketDecode, TokenDetailsNullMidAndExistingTokenBalances)
{
  const auto r = hl::parse<hl::TokenDetails>(
      R"({"name":"T","maxSupply":"10.0","totalSupply":"10.0","circulatingSupply":"10.0",)"
      R"("szDecimals":0,"weiDecimals":5,"midPx":null,"markPx":"1.0","prevDayPx":"1.0",)"
      R"("genesis":{"userBalances":[],"existingTokenBalances":[[1,"250.0"],[150,"0.5"]]},)"
      R"("deployer":null,"deployGas":null,"deployTime":null,"seededUsdc":"0.0",)"
      R"("nonCirculatingUserBalances":[],"futureEmissions":"0.0"})");
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_FALSE(r.value.midPx.has_value());
  ASSERT_TRUE(r.value.genesis.has_value());
  ASSERT_EQ(r.value.genesis->existingTokenBalances.size(), 2u);
  EXPECT_EQ(r.value.genesis->existingTokenBalances[0].first, 1);
  EXPECT_EQ(r.value.genesis->existingTokenBalances[0].second.text(), "250.0");
  EXPECT_EQ(r.value.genesis->existingTokenBalances[1].first, 150);
  EXPECT_EQ(r.value.genesis->existingTokenBalances[1].second.text(), "0.5");
}

TEST(HlInfoMarketDecode, ExchangeStatus)
{
  const hl::ExchangeStatus status = decoded<info::ExchangeStatus>("exchangeStatus.json");
  EXPECT_EQ(status.time, 1796439657084);
  EXPECT_FALSE(status.specialStatuses.has_value());
}

// specialStatuses has no fixed shape, so it is kept as JSON rather than
// failing the request when the venue is in trouble.
TEST(HlInfoMarketDecode, ExchangeStatusKeepsSpecialStatusesAsJson)
{
  const auto text =
      hl::parse<hl::ExchangeStatus>(R"({"specialStatuses":"postOnly","time":1796439657084})");
  ASSERT_TRUE(text.ok()) << text.error;
  ASSERT_TRUE(text.value.specialStatuses.has_value());
  EXPECT_EQ(text.value.specialStatuses->text, R"("postOnly")");

  const auto object = hl::parse<hl::ExchangeStatus>(
      R"({"specialStatuses": {"modes": ["postOnly", "maintenance"]}, "time": 1796439657084})");
  ASSERT_TRUE(object.ok()) << object.error;
  ASSERT_TRUE(object.value.specialStatuses.has_value());
  EXPECT_EQ(object.value.specialStatuses->text, R"({"modes":["postOnly","maintenance"]})");
  EXPECT_EQ(object.value.time, 1796439657084);
}

TEST(HlInfoMarketDecode, MarginTable)
{
  const hl::MarginTable table = decoded<info::MarginTable>("marginTable.json");
  EXPECT_EQ(table.description, "");
  ASSERT_EQ(table.marginTiers.size(), 1u);
  EXPECT_EQ(table.marginTiers[0].lowerBound.text(), "0.0");
  EXPECT_EQ(table.marginTiers[0].maxLeverage, 50);
}

TEST(HlInfoMarketDecode, MaxMarketOrderNtls)
{
  const hl::MaxMarketOrderNtls ntls = decoded<info::MaxMarketOrderNtls>("maxMarketOrderNtls.json");
  ASSERT_EQ(ntls.size(), 4u);
  EXPECT_EQ(ntls[0].first, 25);
  EXPECT_EQ(ntls[0].second.text(), "30000000.0");
  EXPECT_EQ(ntls[1].first, 20);
  EXPECT_EQ(ntls[1].second.text(), "5000000.0");
  EXPECT_EQ(ntls[2].first, 10);
  EXPECT_EQ(ntls[2].second.text(), "2000000.0");
  EXPECT_EQ(ntls[3].first, 1);
  EXPECT_EQ(ntls[3].second.text(), "500000.0");
}

TEST(HlInfoMarketErrors, L2Book)
{
  const auto missing = hl::parse<info::L2Book::Response>(R"({"coin":"BTC","levels":[[],[]]})");
  EXPECT_FALSE(missing.ok());
  EXPECT_EQ(missing.error, "time: missing");
  EXPECT_FALSE(missing.value.has_value());

  const auto wrongType = hl::parse<info::L2Book::Response>(
      R"({"coin":"BTC","time":1,"levels":[[{"px":"43994.0","sz":"1.0","n":1}],)"
      R"([{"px":"43995.0","sz":"1.0","n":1},{"px":43997.0,"sz":"1.0","n":1}]]})");
  EXPECT_FALSE(wrongType.ok());
  EXPECT_EQ(wrongType.error, "levels[1][1].px: expected decimal string, got number");

  const auto oneSide =
      hl::parse<info::L2Book::Response>(R"({"coin":"BTC","time":1,"levels":[[]]})");
  EXPECT_FALSE(oneSide.ok());
  EXPECT_EQ(oneSide.error, "levels: expected array of at least 2, got 1");
}

TEST(HlInfoMarketErrors, MetaAndAssetCtxs)
{
  const auto missing = hl::parse<info::MetaAndAssetCtxs::Response>(
      R"([{"universe":[{"name":"BTC","szDecimals":5,"maxLeverage":40},)"
      R"({"name":"ETH","maxLeverage":25}],"marginTables":[]},[]])");
  EXPECT_FALSE(missing.ok());
  EXPECT_EQ(missing.error, "[0].universe[1].szDecimals: missing");

  const auto wrongType = hl::parse<info::MetaAndAssetCtxs::Response>(
      R"([{"universe":[],"marginTables":[]},[{"funding":"0.0","openInterest":"0.0",)"
      R"("prevDayPx":"1.0","dayNtlVlm":"0.0","premium":null,"oraclePx":"1.0","markPx":1.0,)"
      R"("midPx":null,"impactPxs":null}]])");
  EXPECT_FALSE(wrongType.ok());
  EXPECT_EQ(wrongType.error, "[1][0].markPx: expected decimal string, got number");

  const auto wrongTable = hl::parse<info::Meta::Response>(
      R"({"universe":[],"marginTables":[[50,{"description":"","marginTiers":)"
      R"([{"lowerBound":"0.0","maxLeverage":"50"}]}]]})");
  EXPECT_FALSE(wrongTable.ok());
  EXPECT_EQ(wrongTable.error,
            "marginTables[0][1].marginTiers[0].maxLeverage: expected integer, got string");

  const auto notAPair = hl::parse<info::MetaAndAssetCtxs::Response>(R"({"universe":[]})");
  EXPECT_FALSE(notAPair.ok());
  EXPECT_EQ(notAPair.error, "expected array, got object");
}

TEST(HlInfoMarketErrors, SpotMeta)
{
  const auto missing = hl::parse<info::SpotMeta::Response>(
      R"({"universe":[],"tokens":[{"name":"USDC","szDecimals":8,"weiDecimals":8,"index":0,)"
      R"("isCanonical":true,"evmContract":null,"fullName":null}]})");
  EXPECT_FALSE(missing.ok());
  EXPECT_EQ(missing.error, "tokens[0].tokenId: missing");

  const auto wrongType = hl::parse<info::SpotMeta::Response>(
      R"({"universe":[{"tokens":[1,0],"name":"PURR/USDC","index":"0","isCanonical":true}],)"
      R"("tokens":[]})");
  EXPECT_FALSE(wrongType.ok());
  EXPECT_EQ(wrongType.error, "universe[0].index: expected integer, got string");

  const auto wrongContract = hl::parse<info::SpotMeta::Response>(
      R"({"universe":[],"tokens":[{"name":"USDC","szDecimals":8,"weiDecimals":8,"index":0,)"
      R"("tokenId":"0x6d1e7cde53ba9467b783cb7c530ce054","isCanonical":true,)"
      R"("evmContract":{"address":"0x6b9e773128f453f5c2c60935ee2de2cbc5390a24"},)"
      R"("fullName":null}]})");
  EXPECT_FALSE(wrongContract.ok());
  EXPECT_EQ(wrongContract.error, "tokens[0].evmContract.evm_extra_wei_decimals: missing");
}

TEST(HlInfoMarketErrors, NestedPairsAndNullableElements)
{
  const auto dexs = hl::parse<info::PerpDexs::Response>(R"([null,7])");
  EXPECT_FALSE(dexs.ok());
  EXPECT_EQ(dexs.error, "[1]: expected object, got number");

  const auto fundings = hl::parse<info::PredictedFundings::Response>(
      R"([["BTC",[["BinPerp",null],["HlPerp",{"fundingRate":"0.0000125"}]]]])");
  EXPECT_FALSE(fundings.ok());
  EXPECT_EQ(fundings.error, "[0][1][1][1].nextFundingTime: missing");

  const auto gossip = hl::parse<info::GossipPriorityAuctionStatus::Response>(
      R"([["192.0.2.1",null],[{"startTimeSeconds":1,"durationSeconds":180,"startGas":"0.1",)"
      R"("currentGas":"0.1","endGas":null},{"durationSeconds":180,"startGas":"0.1"}]])");
  EXPECT_FALSE(gossip.ok());
  EXPECT_EQ(gossip.error, "[1][1].startTimeSeconds: missing");
}

// The venue answers some failures with a sentence instead of JSON.
TEST(HlInfoMarketErrors, AnAnswerThatIsNotJson)
{
  const auto r = hl::parse<info::AllMids::Response>("Failed to deserialize the JSON body");
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "not JSON: Failed to deserialize the JSON body");
  EXPECT_TRUE(r.value.empty());
}

class FakeTransport final : public ITransport
{
 public:
  enum class Mode
  {
    Answer,
    Fail,
    Silent
  };

  void post(std::string_view url, std::string_view body,
            const std::vector<std::pair<std::string_view, std::string_view>>& headers,
            MoveOnlyFunction<void(std::string_view)> onSuccess,
            MoveOnlyFunction<void(std::string_view)> onError) override
  {
    ++calls;
    lastUrl.assign(url);
    lastBody.assign(body);
    lastHeaders.clear();
    for (const auto& [name, value] : headers)
    {
      lastHeaders.emplace_back(std::string{name}, std::string{value});
    }
    switch (mode)
    {
      case Mode::Answer:
        onSuccess(response);
        break;
      case Mode::Fail:
        onError(response);
        break;
      case Mode::Silent:
        // Neither handler is ever called: a request the network swallowed.
        break;
    }
  }

  bool sentJsonContentType() const
  {
    for (const auto& [name, value] : lastHeaders)
    {
      if (name == "Content-Type" && value == "application/json")
      {
        return true;
      }
    }
    return false;
  }

  Mode mode = Mode::Answer;
  std::string response;
  int calls = 0;
  std::string lastUrl;
  std::string lastBody;
  std::vector<std::pair<std::string, std::string>> lastHeaders;
};

TEST(HlInfoMarketClient, CallPostsTheBodyAndDecodesTheAnswer)
{
  auto transport = std::make_shared<FakeTransport>();
  transport->response = fixture("allMids.json");
  hl::InfoClient client(transport, hl::kMainnetApiUrl);

  const info::AllMids request{.dex = "xyz"};
  const hl::Result<hl::AllMids> r = client.call(request);

  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_EQ(transport->calls, 1);
  EXPECT_EQ(transport->lastUrl, "https://api.hyperliquid.xyz/info");
  EXPECT_EQ(transport->lastBody, R"({"type":"allMids","dex":"xyz"})");
  EXPECT_EQ(transport->lastBody, request.body());
  EXPECT_TRUE(transport->sentJsonContentType());
  ASSERT_EQ(r.value.size(), 5u);
  EXPECT_EQ(r.value.at("BTC").text(), "44072.5");
  EXPECT_EQ(r.value.at("@107").text(), "58.2695");
}

TEST(HlInfoMarketClient, CallDecodesANestedAnswer)
{
  auto transport = std::make_shared<FakeTransport>();
  transport->response = fixture("l2Book.json");
  hl::InfoClient client(transport, hl::kTestnetApiUrl);

  const info::L2Book request{.coin = "BTC", .nSigFigs = 5};
  const hl::Result<std::optional<hl::L2Book>> r = client.call(request);

  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_EQ(transport->lastUrl, "https://api.hyperliquid-testnet.xyz/info");
  EXPECT_EQ(transport->lastBody, R"({"type":"l2Book","coin":"BTC","nSigFigs":5})");
  EXPECT_TRUE(transport->sentJsonContentType());
  ASSERT_TRUE(r.value.has_value());
  EXPECT_EQ(r.value->coin, "BTC");
  ASSERT_EQ(r.value->bids().size(), 3u);
  expectLevel(r.value->bids()[0], "43994.0", 4'399'400'000'000, "1.54455", 154'455'000, 9);
  ASSERT_EQ(r.value->asks().size(), 3u);
  expectLevel(r.value->asks()[0], "43995.0", 4'399'500'000'000, "4.13226", 413'226'000, 14);
}

TEST(HlInfoMarketClient, CallDecodesAPairAnswer)
{
  auto transport = std::make_shared<FakeTransport>();
  transport->response = fixture("metaAndAssetCtxs.json");
  hl::InfoClient client(transport, hl::kMainnetApiUrl);

  const hl::Result<hl::MetaAndAssetCtxs> r = client.call(info::MetaAndAssetCtxs{});

  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_EQ(transport->lastBody, R"({"type":"metaAndAssetCtxs"})");
  ASSERT_EQ(r.value.first.universe.size(), 3u);
  EXPECT_EQ(r.value.first.universe[0].name, "BTC");
  ASSERT_EQ(r.value.second.size(), 3u);
  EXPECT_EQ(r.value.second[0].markPx.text(), "44020.0");
  EXPECT_FALSE(r.value.second[1].midPx.has_value());
}

TEST(HlInfoMarketClient, ATransportErrorComesBackUnchanged)
{
  auto transport = std::make_shared<FakeTransport>();
  transport->mode = FakeTransport::Mode::Fail;
  transport->response = "HTTP 429: rate limited";
  hl::InfoClient client(transport, hl::kMainnetApiUrl);

  const auto r = client.call(info::CandleSnapshot{.coin = "BTC", .interval = "1h", .startTime = 1});

  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "HTTP 429: rate limited");
  EXPECT_TRUE(r.value.empty());
  EXPECT_EQ(transport->calls, 1);
  EXPECT_EQ(transport->lastBody,
            R"({"type":"candleSnapshot","req":{"coin":"BTC","interval":"1h","startTime":1}})");
}

TEST(HlInfoMarketClient, AnAnswerOfTheWrongShapeIsAnErrorThatNamesThePath)
{
  auto transport = std::make_shared<FakeTransport>();
  transport->response = R"({"coin":"BTC","time":"now","levels":[[],[]]})";
  hl::InfoClient client(transport, hl::kMainnetApiUrl);

  const auto r = client.call(info::L2Book{.coin = "BTC"});

  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "time: expected integer, got string");
  EXPECT_FALSE(r.value.has_value());
}

TEST(HlInfoMarketClient, ATransportThatNeverAnswersTimesOut)
{
  auto transport = std::make_shared<FakeTransport>();
  transport->mode = FakeTransport::Mode::Silent;
  hl::InfoClient client(transport, hl::kMainnetApiUrl);

  const auto started = std::chrono::steady_clock::now();
  const auto r = client.call(info::ExchangeStatus{}, std::chrono::milliseconds{50});
  const auto waited = std::chrono::steady_clock::now() - started;

  EXPECT_FALSE(r.ok());
  EXPECT_NE(r.error.find("timed out"), std::string::npos) << r.error;
  EXPECT_EQ(transport->calls, 1);
  EXPECT_EQ(transport->lastBody, R"({"type":"exchangeStatus"})");
  EXPECT_GE(waited, std::chrono::milliseconds{50});
}

}  // namespace
