/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * The account and trading requests of the Hyperliquid info endpoint: what
 * each request writes on the wire, and what its answer decodes into.
 *
 * Fixtures under fixtures/hyperliquid/info: <request>.json is a real venue
 * answer cut down to a few elements; _doc.json and _sdk.json cover variants a
 * real answer did not show, with made-up values. Account addresses are
 * replaced by 0x00..01, 0x00..02, ... and transaction hashes by one repeated
 * digit.
 *
 * No sockets, no network: the client tests run against a transport that
 * answers from memory.
 */

#include "lrvx-connectors/hyperliquid/hl_info_client.h"
#include "lrvx-connectors/hyperliquid/hl_info_requests_account.h"
#include "lrvx-connectors/hyperliquid/hl_info_types_account.h"

#include <lrvx/common.h>
#include <lrvx/net/abstract_transport.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <cctype>
#include <concepts>
#include <cstdint>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

using namespace lrvx;
namespace info = lrvx::hl::info;

namespace
{

template <typename R>
concept AccountRequest = hl::InfoRequest<R> && requires {
  { R::weight } -> std::convertible_to<int>;
  { R::type } -> std::convertible_to<std::string_view>;
};

template <typename Tuple>
struct AllAreRequests;

template <typename... R>
struct AllAreRequests<std::tuple<R...>>
{
  static constexpr bool value = (AccountRequest<R> && ...);
};

static_assert(std::tuple_size_v<info::AccountRequests> == 27);
static_assert(AllAreRequests<info::AccountRequests>::value);

static_assert(hl::InfoRequest<info::OpenOrders>);
static_assert(hl::InfoRequest<info::FrontendOpenOrders>);
static_assert(hl::InfoRequest<info::UserFills>);
static_assert(hl::InfoRequest<info::UserFillsByTime>);
static_assert(hl::InfoRequest<info::UserRateLimit>);
static_assert(hl::InfoRequest<info::OrderStatus>);
static_assert(hl::InfoRequest<info::HistoricalOrders>);
static_assert(hl::InfoRequest<info::UserTwapSliceFills>);
static_assert(hl::InfoRequest<info::UserTwapSliceFillsByTime>);
static_assert(hl::InfoRequest<info::TwapHistory>);
static_assert(hl::InfoRequest<info::ClearinghouseState>);
static_assert(hl::InfoRequest<info::SpotClearinghouseState>);
static_assert(hl::InfoRequest<info::ActiveAssetData>);
static_assert(hl::InfoRequest<info::UserFunding>);
static_assert(hl::InfoRequest<info::UserNonFundingLedgerUpdates>);
static_assert(hl::InfoRequest<info::UserFees>);
static_assert(hl::InfoRequest<info::UserRole>);
static_assert(hl::InfoRequest<info::SubAccounts>);
static_assert(hl::InfoRequest<info::ExtraAgents>);
static_assert(hl::InfoRequest<info::UserAbstraction>);
static_assert(hl::InfoRequest<info::UserDexAbstraction>);
static_assert(hl::InfoRequest<info::Referral>);
static_assert(hl::InfoRequest<info::MaxBuilderFee>);
static_assert(hl::InfoRequest<info::ApprovedBuilders>);
static_assert(hl::InfoRequest<info::UserToMultiSigSigners>);
static_assert(hl::InfoRequest<info::IsVip>);
static_assert(hl::InfoRequest<info::LegalCheck>);

static_assert(std::same_as<info::OpenOrders::Response, std::vector<hl::OpenOrder>>);
static_assert(std::same_as<info::FrontendOpenOrders::Response, std::vector<hl::FrontendOrder>>);
static_assert(std::same_as<info::UserFills::Response, std::vector<hl::UserFill>>);
static_assert(std::same_as<info::UserFillsByTime::Response, std::vector<hl::UserFill>>);
static_assert(std::same_as<info::UserRateLimit::Response, hl::UserRateLimit>);
static_assert(std::same_as<info::OrderStatus::Response, hl::OrderStatusResponse>);
static_assert(std::same_as<info::HistoricalOrders::Response, std::vector<hl::OrderWithStatus>>);
static_assert(std::same_as<info::UserTwapSliceFills::Response, std::vector<hl::TwapSliceFill>>);
static_assert(
    std::same_as<info::UserTwapSliceFillsByTime::Response, std::vector<hl::TwapSliceFill>>);
static_assert(std::same_as<info::TwapHistory::Response, std::vector<hl::TwapHistoryEntry>>);
static_assert(std::same_as<info::ClearinghouseState::Response, hl::ClearinghouseState>);
static_assert(std::same_as<info::SpotClearinghouseState::Response, hl::SpotClearinghouseState>);
static_assert(std::same_as<info::ActiveAssetData::Response, hl::ActiveAssetData>);
static_assert(std::same_as<info::UserFunding::Response, std::vector<hl::UserFunding>>);
static_assert(
    std::same_as<info::UserNonFundingLedgerUpdates::Response, std::vector<hl::LedgerUpdate>>);
static_assert(std::same_as<info::UserFees::Response, hl::UserFees>);
static_assert(std::same_as<info::UserRole::Response, hl::UserRole>);
static_assert(
    std::same_as<info::SubAccounts::Response, std::optional<std::vector<hl::SubAccount>>>);
static_assert(std::same_as<info::ExtraAgents::Response, std::vector<hl::ExtraAgent>>);
static_assert(std::same_as<info::UserAbstraction::Response, std::string>);
static_assert(std::same_as<info::UserDexAbstraction::Response, bool>);
static_assert(std::same_as<info::Referral::Response, hl::Referral>);
static_assert(std::same_as<info::MaxBuilderFee::Response, int64_t>);
static_assert(std::same_as<info::ApprovedBuilders::Response, std::vector<std::string>>);
static_assert(
    std::same_as<info::UserToMultiSigSigners::Response, std::optional<hl::MultiSigSigners>>);
static_assert(std::same_as<info::IsVip::Response, std::optional<bool>>);
static_assert(std::same_as<info::LegalCheck::Response, hl::LegalCheck>);

// Weight 2 for clearinghouseState, spotClearinghouseState and orderStatus, 60
// for userRole, 20 for the rest.
static_assert(info::OpenOrders::weight == 20);
static_assert(info::FrontendOpenOrders::weight == 20);
static_assert(info::UserFills::weight == 20);
static_assert(info::UserFillsByTime::weight == 20);
static_assert(info::UserRateLimit::weight == 20);
static_assert(info::OrderStatus::weight == 2);
static_assert(info::HistoricalOrders::weight == 20);
static_assert(info::UserTwapSliceFills::weight == 20);
static_assert(info::UserTwapSliceFillsByTime::weight == 20);
static_assert(info::TwapHistory::weight == 20);
static_assert(info::ClearinghouseState::weight == 2);
static_assert(info::SpotClearinghouseState::weight == 2);
static_assert(info::ActiveAssetData::weight == 20);
static_assert(info::UserFunding::weight == 20);
static_assert(info::UserNonFundingLedgerUpdates::weight == 20);
static_assert(info::UserFees::weight == 20);
static_assert(info::UserRole::weight == 60);
static_assert(info::SubAccounts::weight == 20);
static_assert(info::ExtraAgents::weight == 20);
static_assert(info::UserAbstraction::weight == 20);
static_assert(info::UserDexAbstraction::weight == 20);
static_assert(info::Referral::weight == 20);
static_assert(info::MaxBuilderFee::weight == 20);
static_assert(info::ApprovedBuilders::weight == 20);
static_assert(info::UserToMultiSigSigners::weight == 20);
static_assert(info::IsVip::weight == 20);
static_assert(info::LegalCheck::weight == 20);

const std::string kUser = "0x0000000000000000000000000000000000000001";
const std::string kBuilder = "0x0000000000000000000000000000000000000002";
const std::string kZeroHash = "0x0000000000000000000000000000000000000000000000000000000000000000";

std::string fixture(const std::string& name)
{
  const std::string path =
      std::string(LRVX_CONNECTOR_FIXTURES) + "/hyperliquid/info/" + name + ".json";
  std::ifstream in(path);
  EXPECT_TRUE(in.good()) << "missing fixture " << path;
  std::stringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

template <typename R>
hl::Result<typename R::Response> decodeFixture(const std::string& name)
{
  return hl::parse<typename R::Response>(fixture(name));
}

// The fixture with one piece of text replaced. The piece must occur exactly
// once, so a changed fixture cannot silently make the edit a no-op. Renaming
// a key ("px" to "px_") removes a field, since unknown keys are ignored.
std::string mutated(const std::string& name, std::string_view from, std::string_view to)
{
  std::string text = fixture(name);
  const size_t at = text.find(from);
  EXPECT_NE(at, std::string::npos) << name << " has no " << from;
  if (at == std::string::npos)
  {
    return text;
  }
  EXPECT_EQ(text.find(from, at + 1), std::string::npos) << name << " has more than one " << from;
  text.replace(at, from.size(), to);
  return text;
}

template <typename... R>
std::vector<std::string_view> typeNames(const std::tuple<R...>*)
{
  return {R::type...};
}

int variantsSet(const hl::LedgerDelta& d)
{
  return int(d.deposit.has_value()) + int(d.withdraw.has_value()) +
         int(d.internalTransfer.has_value()) + int(d.subAccountTransfer.has_value()) +
         int(d.liquidation.has_value()) + int(d.vaultDelta.has_value()) +
         int(d.vaultWithdraw.has_value()) + int(d.vaultLeaderCommission.has_value()) +
         int(d.spotTransfer.has_value()) + int(d.accountClassTransfer.has_value()) +
         int(d.spotGenesis.has_value()) + int(d.rewardsClaim.has_value()) +
         int(d.send.has_value()) + int(d.deployGasAuction.has_value()) +
         int(d.cStakingTransfer.has_value()) + int(d.borrowLend.has_value()) +
         int(d.activateDexAbstraction.has_value());
}

struct Posted
{
  std::string url;
  std::string body;
  std::vector<std::pair<std::string, std::string>> headers;
};

// Answers every post from memory, on the caller's thread: with `error` when
// it is set, with `response` otherwise.
class FakeTransport final : public ITransport
{
 public:
  void post(std::string_view url, std::string_view body,
            const std::vector<std::pair<std::string_view, std::string_view>>& headers,
            MoveOnlyFunction<void(std::string_view)> onSuccess,
            MoveOnlyFunction<void(std::string_view)> onError) override
  {
    Posted p{std::string{url}, std::string{body}, {}};
    for (const auto& [name, value] : headers)
    {
      p.headers.emplace_back(std::string{name}, std::string{value});
    }
    posted.push_back(std::move(p));
    if (!error.empty() || failWithoutText)
    {
      onError(error);
      return;
    }
    onSuccess(response);
  }

  std::vector<Posted> posted;
  std::string response;
  std::string error;
  bool failWithoutText{false};
};

std::string headerValue(const Posted& p, std::string_view wanted)
{
  auto lower = [](std::string_view s)
  {
    std::string out{s};
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c)
                   {
                     return static_cast<char>(std::tolower(c));
                   });
    return out;
  };
  for (const auto& [name, value] : p.headers)
  {
    if (lower(name) == lower(wanted))
    {
      return value;
    }
  }
  return {};
}

}  // namespace

TEST(HlInfoAccountRequests, TypeConstantsAreTheWireNamesAndDistinct)
{
  std::vector<std::string_view> names =
      typeNames(static_cast<const info::AccountRequests*>(nullptr));
  const std::vector<std::string_view> expected{
      "openOrders",
      "frontendOpenOrders",
      "userFills",
      "userFillsByTime",
      "userRateLimit",
      "orderStatus",
      "historicalOrders",
      "userTwapSliceFills",
      "userTwapSliceFillsByTime",
      "twapHistory",
      "clearinghouseState",
      "spotClearinghouseState",
      "activeAssetData",
      "userFunding",
      "userNonFundingLedgerUpdates",
      "userFees",
      "userRole",
      "subAccounts",
      "extraAgents",
      "userAbstraction",
      "userDexAbstraction",
      "referral",
      "maxBuilderFee",
      "approvedBuilders",
      "userToMultiSigSigners",
      "isVip",
      "legalCheck",
  };
  EXPECT_EQ(names, expected);

  std::sort(names.begin(), names.end());
  EXPECT_EQ(std::adjacent_find(names.begin(), names.end()), names.end())
      << "two requests share a type";
}

TEST(HlInfoAccountRequests, BodyWithRequiredParametersOnly)
{
  EXPECT_EQ(info::OpenOrders{.user = kUser}.body(),
            R"({"type":"openOrders","user":"0x0000000000000000000000000000000000000001"})");
  EXPECT_EQ(info::FrontendOpenOrders{.user = kUser}.body(),
            R"({"type":"frontendOpenOrders","user":"0x0000000000000000000000000000000000000001"})");
  EXPECT_EQ(info::UserFills{.user = kUser}.body(),
            R"({"type":"userFills","user":"0x0000000000000000000000000000000000000001"})");
  EXPECT_EQ(
      (info::UserFillsByTime{.user = kUser, .startTime = 1796436761353}.body()),
      R"({"type":"userFillsByTime","user":"0x0000000000000000000000000000000000000001","startTime":1796436761353})");
  EXPECT_EQ(info::UserRateLimit{.user = kUser}.body(),
            R"({"type":"userRateLimit","user":"0x0000000000000000000000000000000000000001"})");
  EXPECT_EQ(
      (info::OrderStatus{.user = kUser, .oid = uint64_t{625729548640}}.body()),
      R"({"type":"orderStatus","user":"0x0000000000000000000000000000000000000001","oid":625729548640})");
  EXPECT_EQ(info::HistoricalOrders{.user = kUser}.body(),
            R"({"type":"historicalOrders","user":"0x0000000000000000000000000000000000000001"})");
  EXPECT_EQ(info::UserTwapSliceFills{.user = kUser}.body(),
            R"({"type":"userTwapSliceFills","user":"0x0000000000000000000000000000000000000001"})");
  EXPECT_EQ(
      (info::UserTwapSliceFillsByTime{.user = kUser, .startTime = 1796353175209}.body()),
      R"({"type":"userTwapSliceFillsByTime","user":"0x0000000000000000000000000000000000000001","startTime":1796353175209})");
  EXPECT_EQ(info::TwapHistory{.user = kUser}.body(),
            R"({"type":"twapHistory","user":"0x0000000000000000000000000000000000000001"})");
  EXPECT_EQ(info::ClearinghouseState{.user = kUser}.body(),
            R"({"type":"clearinghouseState","user":"0x0000000000000000000000000000000000000001"})");
  EXPECT_EQ(
      info::SpotClearinghouseState{.user = kUser}.body(),
      R"({"type":"spotClearinghouseState","user":"0x0000000000000000000000000000000000000001"})");
  EXPECT_EQ(
      (info::ActiveAssetData{.user = kUser, .coin = "BTC"}.body()),
      R"({"type":"activeAssetData","user":"0x0000000000000000000000000000000000000001","coin":"BTC"})");
  EXPECT_EQ(
      (info::UserFunding{.user = kUser, .startTime = 1796181161353}.body()),
      R"({"type":"userFunding","user":"0x0000000000000000000000000000000000000001","startTime":1796181161353})");
  EXPECT_EQ(
      (info::UserNonFundingLedgerUpdates{.user = kUser, .startTime = 1764904361353}.body()),
      R"({"type":"userNonFundingLedgerUpdates","user":"0x0000000000000000000000000000000000000001","startTime":1764904361353})");
  EXPECT_EQ(info::UserFees{.user = kUser}.body(),
            R"({"type":"userFees","user":"0x0000000000000000000000000000000000000001"})");
  EXPECT_EQ(info::UserRole{.user = kUser}.body(),
            R"({"type":"userRole","user":"0x0000000000000000000000000000000000000001"})");
  EXPECT_EQ(info::SubAccounts{.user = kUser}.body(),
            R"({"type":"subAccounts","user":"0x0000000000000000000000000000000000000001"})");
  EXPECT_EQ(info::ExtraAgents{.user = kUser}.body(),
            R"({"type":"extraAgents","user":"0x0000000000000000000000000000000000000001"})");
  EXPECT_EQ(info::UserAbstraction{.user = kUser}.body(),
            R"({"type":"userAbstraction","user":"0x0000000000000000000000000000000000000001"})");
  EXPECT_EQ(info::UserDexAbstraction{.user = kUser}.body(),
            R"({"type":"userDexAbstraction","user":"0x0000000000000000000000000000000000000001"})");
  EXPECT_EQ(info::Referral{.user = kUser}.body(),
            R"({"type":"referral","user":"0x0000000000000000000000000000000000000001"})");
  EXPECT_EQ(
      (info::MaxBuilderFee{.user = kUser, .builder = kBuilder}.body()),
      R"({"type":"maxBuilderFee","user":"0x0000000000000000000000000000000000000001","builder":"0x0000000000000000000000000000000000000002"})");
  EXPECT_EQ(info::ApprovedBuilders{.user = kUser}.body(),
            R"({"type":"approvedBuilders","user":"0x0000000000000000000000000000000000000001"})");
  EXPECT_EQ(
      info::UserToMultiSigSigners{.user = kUser}.body(),
      R"({"type":"userToMultiSigSigners","user":"0x0000000000000000000000000000000000000001"})");
  EXPECT_EQ(info::IsVip{.user = kUser}.body(),
            R"({"type":"isVip","user":"0x0000000000000000000000000000000000000001"})");
  EXPECT_EQ(info::LegalCheck{.user = kUser}.body(),
            R"({"type":"legalCheck","user":"0x0000000000000000000000000000000000000001"})");
}

// Optional keys follow the required ones.
TEST(HlInfoAccountRequests, BodyWithEveryOptionalParameter)
{
  EXPECT_EQ(
      (info::OpenOrders{.user = kUser, .dex = "xyz"}.body()),
      R"({"type":"openOrders","user":"0x0000000000000000000000000000000000000001","dex":"xyz"})");
  EXPECT_EQ(
      (info::FrontendOpenOrders{.user = kUser, .dex = "xyz"}.body()),
      R"({"type":"frontendOpenOrders","user":"0x0000000000000000000000000000000000000001","dex":"xyz"})");
  EXPECT_EQ(
      (info::UserFills{.user = kUser, .aggregateByTime = true}.body()),
      R"({"type":"userFills","user":"0x0000000000000000000000000000000000000001","aggregateByTime":true})");
  EXPECT_EQ(
      (info::UserFillsByTime{.user = kUser,
                             .startTime = 1796438975209,
                             .endTime = 1796439575209,
                             .aggregateByTime = true}
           .body()),
      R"({"type":"userFillsByTime","user":"0x0000000000000000000000000000000000000001","startTime":1796438975209,"endTime":1796439575209,"aggregateByTime":true})");
  EXPECT_EQ(
      (info::UserTwapSliceFillsByTime{
          .user = kUser, .startTime = 1796353175209, .endTime = 1796439575209}
           .body()),
      R"({"type":"userTwapSliceFillsByTime","user":"0x0000000000000000000000000000000000000001","startTime":1796353175209,"endTime":1796439575209})");
  EXPECT_EQ(
      (info::ClearinghouseState{.user = kUser, .dex = "xyz"}.body()),
      R"({"type":"clearinghouseState","user":"0x0000000000000000000000000000000000000001","dex":"xyz"})");
  EXPECT_EQ(
      (info::UserFunding{.user = kUser, .startTime = 1796181161353, .endTime = 1796440000000}
           .body()),
      R"({"type":"userFunding","user":"0x0000000000000000000000000000000000000001","startTime":1796181161353,"endTime":1796440000000})");
  EXPECT_EQ(
      (info::UserNonFundingLedgerUpdates{
          .user = kUser, .startTime = 1764904361353, .endTime = 1796440000000}
           .body()),
      R"({"type":"userNonFundingLedgerUpdates","user":"0x0000000000000000000000000000000000000001","startTime":1764904361353,"endTime":1796440000000})");
}

// An optional holding false is a value, not an absence, so it is written.
TEST(HlInfoAccountRequests, OptionalFalseIsWritten)
{
  EXPECT_EQ(
      (info::UserFills{.user = kUser, .aggregateByTime = false}.body()),
      R"({"type":"userFills","user":"0x0000000000000000000000000000000000000001","aggregateByTime":false})");
  EXPECT_EQ(
      (info::UserFillsByTime{.user = kUser, .startTime = 1796438975209, .aggregateByTime = false}
           .body()),
      R"({"type":"userFillsByTime","user":"0x0000000000000000000000000000000000000001","startTime":1796438975209,"aggregateByTime":false})");
}

// An order id goes out as a JSON number, a client order id as a string.
TEST(HlInfoAccountRequests, OrderStatusByOidAndByCloid)
{
  EXPECT_EQ(
      (info::OrderStatus{.user = kUser, .oid = uint64_t{1}}.body()),
      R"({"type":"orderStatus","user":"0x0000000000000000000000000000000000000001","oid":1})");
  // Above 2^63: an order id is unsigned on the wire.
  EXPECT_EQ(
      (info::OrderStatus{.user = kUser, .oid = uint64_t{18446744073709551615ull}}.body()),
      R"({"type":"orderStatus","user":"0x0000000000000000000000000000000000000001","oid":18446744073709551615})");
  EXPECT_EQ(
      (info::OrderStatus{.user = kUser, .oid = std::string{"0x1234567890abcdef1234567890abcdef"}}
           .body()),
      R"({"type":"orderStatus","user":"0x0000000000000000000000000000000000000001","oid":"0x1234567890abcdef1234567890abcdef"})");
}

// Addresses and coin names go out as given: no lower-casing, checksum or
// validation.
TEST(HlInfoAccountRequests, AddressesAndCoinsPassThroughUnchanged)
{
  const std::string mixedCase = "0xAbCdEf0123456789aBcDeF0123456789AbCdEf01";
  EXPECT_EQ(info::ClearinghouseState{.user = mixedCase}.body(),
            R"({"type":"clearinghouseState","user":"0xAbCdEf0123456789aBcDeF0123456789AbCdEf01"})");
  EXPECT_EQ(
      (info::MaxBuilderFee{.user = kUser, .builder = mixedCase}.body()),
      R"({"type":"maxBuilderFee","user":"0x0000000000000000000000000000000000000001","builder":"0xAbCdEf0123456789aBcDeF0123456789AbCdEf01"})");
  EXPECT_EQ(
      (info::ActiveAssetData{.user = kUser, .coin = "xyz:XYZ100"}.body()),
      R"({"type":"activeAssetData","user":"0x0000000000000000000000000000000000000001","coin":"xyz:XYZ100"})");
  EXPECT_EQ(
      (info::ActiveAssetData{.user = kUser, .coin = "PURR/USDC"}.body()),
      R"({"type":"activeAssetData","user":"0x0000000000000000000000000000000000000001","coin":"PURR/USDC"})");
}

TEST(HlInfoAccountDecode, OpenOrders)
{
  const auto r = decodeFixture<info::OpenOrders>("openOrders");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.size(), 3u);

  const auto& plain = r.value[0];
  EXPECT_EQ(plain.coin, "BTC");
  EXPECT_EQ(plain.side, "A");
  EXPECT_EQ(plain.limitPx.text(), "44250.0");
  EXPECT_EQ(plain.limitPx.price()->raw(), 4'425'000'000'000);
  EXPECT_EQ(plain.sz.text(), "0.2");
  EXPECT_EQ(plain.sz.quantity()->raw(), 20'000'000);
  EXPECT_EQ(plain.oid, 625731154720u);
  EXPECT_EQ(plain.timestamp, 1796440345665);
  EXPECT_EQ(plain.origSz.text(), "0.2");
  EXPECT_FALSE(plain.cloid.has_value());
  EXPECT_FALSE(plain.reduceOnly.has_value());

  EXPECT_EQ(r.value[1].oid, 625731154719u);
  EXPECT_EQ(r.value[1].limitPx.text(), "44225.0");

  const auto& closing = r.value[2];
  EXPECT_EQ(closing.limitPx.text(), "39242.0");
  EXPECT_EQ(closing.sz.text(), "0.0");
  EXPECT_EQ(closing.origSz.text(), "0.0");
  EXPECT_EQ(closing.oid, 625725493587u);
  EXPECT_EQ(closing.timestamp, 1796439990716);
  ASSERT_TRUE(closing.reduceOnly.has_value());
  EXPECT_TRUE(*closing.reduceOnly);
}

TEST(HlInfoAccountDecode, OpenOrderWithClientOrderId)
{
  const std::string text =
      mutated("openOrders", R"("reduceOnly": true)",
              R"("reduceOnly": true, "cloid": "0x1234567890abcdef1234567890abcdef")");
  const auto r = hl::parse<info::OpenOrders::Response>(text);
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.size(), 3u);
  ASSERT_TRUE(r.value[2].cloid.has_value());
  EXPECT_EQ(*r.value[2].cloid, "0x1234567890abcdef1234567890abcdef");
  EXPECT_FALSE(r.value[0].cloid.has_value());
}

TEST(HlInfoAccountDecode, FrontendOpenOrders)
{
  const auto r = decodeFixture<info::FrontendOpenOrders>("frontendOpenOrders");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.size(), 3u);

  const auto& limit = r.value[0];
  EXPECT_EQ(limit.coin, "BTC");
  EXPECT_EQ(limit.side, "A");
  EXPECT_EQ(limit.limitPx.text(), "44250.0");
  EXPECT_EQ(limit.sz.text(), "0.2");
  EXPECT_EQ(limit.oid, 625731154720u);
  EXPECT_EQ(limit.timestamp, 1796440345665);
  EXPECT_EQ(limit.triggerCondition, "N/A");
  EXPECT_FALSE(limit.isTrigger);
  EXPECT_EQ(limit.triggerPx.text(), "0.0");
  EXPECT_TRUE(limit.children.empty());
  EXPECT_FALSE(limit.isPositionTpsl);
  EXPECT_FALSE(limit.reduceOnly);
  EXPECT_EQ(limit.orderType, "Limit");
  EXPECT_EQ(limit.origSz.text(), "0.2");
  ASSERT_TRUE(limit.tif.has_value());
  EXPECT_EQ(*limit.tif, "Gtc");
  EXPECT_FALSE(limit.cloid.has_value());

  // A position stop-loss: a trigger order has no time in force until it
  // triggers, and the venue sends null there.
  const auto& stop = r.value[2];
  EXPECT_EQ(stop.limitPx.text(), "39242.0");
  EXPECT_EQ(stop.sz.text(), "0.0");
  EXPECT_EQ(stop.oid, 625725493587u);
  EXPECT_EQ(stop.timestamp, 1796439990716);
  EXPECT_EQ(stop.triggerCondition, "Price below 43603");
  EXPECT_TRUE(stop.isTrigger);
  EXPECT_EQ(stop.triggerPx.text(), "43603.0");
  EXPECT_EQ(stop.triggerPx.price()->raw(), 4'360'300'000'000);
  EXPECT_TRUE(stop.isPositionTpsl);
  EXPECT_TRUE(stop.reduceOnly);
  EXPECT_EQ(stop.orderType, "Stop Market");
  EXPECT_EQ(stop.origSz.text(), "0.0");
  EXPECT_FALSE(stop.tif.has_value());
  EXPECT_FALSE(stop.cloid.has_value());
}

// A child is an order of the same shape.
TEST(HlInfoAccountDecode, FrontendOrderWithChildrenAndClientOrderId)
{
  const std::string text = R"([{
    "coin": "BTC", "side": "B", "limitPx": "44250.0", "sz": "0.2", "oid": 625731154720,
    "timestamp": 1796440345665, "triggerCondition": "N/A", "isTrigger": false,
    "triggerPx": "0.0",
    "children": [{
      "coin": "BTC", "side": "A", "limitPx": "39242.0", "sz": "0.2", "oid": 625731154721,
      "timestamp": 1796440345665, "triggerCondition": "Price below 43603", "isTrigger": true,
      "triggerPx": "43603.0", "children": [], "isPositionTpsl": false, "reduceOnly": true,
      "orderType": "Stop Market", "origSz": "0.2", "tif": null, "cloid": null
    }],
    "isPositionTpsl": false, "reduceOnly": false, "orderType": "Limit", "origSz": "0.2",
    "tif": "Gtc", "cloid": "0x1234567890abcdef1234567890abcdef"
  }])";
  const auto r = hl::parse<info::FrontendOpenOrders::Response>(text);
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.size(), 1u);
  const auto& parent = r.value[0];
  EXPECT_EQ(parent.oid, 625731154720u);
  ASSERT_TRUE(parent.cloid.has_value());
  EXPECT_EQ(*parent.cloid, "0x1234567890abcdef1234567890abcdef");
  ASSERT_EQ(parent.children.size(), 1u);
  const auto& child = parent.children[0];
  EXPECT_EQ(child.oid, 625731154721u);
  EXPECT_EQ(child.side, "A");
  EXPECT_EQ(child.orderType, "Stop Market");
  EXPECT_EQ(child.triggerPx.text(), "43603.0");
  EXPECT_TRUE(child.isTrigger);
  EXPECT_TRUE(child.reduceOnly);
  EXPECT_FALSE(child.tif.has_value());
  EXPECT_FALSE(child.cloid.has_value());
  EXPECT_TRUE(child.children.empty());
}

TEST(HlInfoAccountDecode, UserFills)
{
  const auto r = decodeFixture<info::UserFills>("userFills");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.size(), 3u);

  // A spot fill names the pair; this one is a dust conversion, which has no
  // transaction and no trade id.
  const auto& spot = r.value[0];
  EXPECT_EQ(spot.coin, "@127");
  EXPECT_EQ(spot.px.text(), "0.068061");
  EXPECT_EQ(spot.px.price()->raw(), 6'806'100);
  EXPECT_EQ(spot.sz.text(), "0.00413333");
  EXPECT_EQ(spot.sz.quantity()->raw(), 413'333);
  EXPECT_EQ(spot.side, "A");
  EXPECT_EQ(spot.time, 1751846400068);
  EXPECT_EQ(spot.startPosition.text(), "0.00413333");
  EXPECT_EQ(spot.dir, "Spot Dust Conversion");
  EXPECT_EQ(spot.closedPnl.text(), "0.0");
  EXPECT_EQ(spot.hash, kZeroHash);
  EXPECT_EQ(spot.oid, 110049801917u);
  EXPECT_TRUE(spot.crossed);
  EXPECT_EQ(spot.fee.text(), "0.0");
  EXPECT_EQ(spot.tid, 0u);
  EXPECT_EQ(spot.feeToken, "USDC");
  EXPECT_FALSE(spot.twapId.has_value());
  EXPECT_FALSE(spot.builderFee.has_value());
  EXPECT_FALSE(spot.cloid.has_value());
  EXPECT_FALSE(spot.liquidation.has_value());

  const auto& perp = r.value[1];
  EXPECT_EQ(perp.coin, "BNB");
  EXPECT_EQ(perp.px.text(), "411.2");
  EXPECT_EQ(perp.px.price()->raw(), 41'120'000'000);
  EXPECT_EQ(perp.sz.text(), "0.422");
  EXPECT_EQ(perp.sz.quantity()->raw(), 42'200'000);
  EXPECT_EQ(perp.side, "B");
  EXPECT_EQ(perp.time, 1709431824872);
  EXPECT_EQ(perp.startPosition.text(), "-0.422");
  EXPECT_EQ(perp.dir, "Close Short");
  EXPECT_EQ(perp.closedPnl.text(), "-70.25878");
  EXPECT_EQ(perp.hash, "0x1111111111111111111111111111111111111111111111111111111111111111");
  EXPECT_EQ(perp.oid, 11749350620u);
  EXPECT_TRUE(perp.crossed);
  EXPECT_EQ(perp.fee.text(), "0.043381");
  EXPECT_EQ(perp.tid, 925340148598900u);
  EXPECT_EQ(perp.feeToken, "USDC");
  EXPECT_FALSE(perp.liquidation.has_value());

  // The account's own position taken over by the backstop: the fill does not
  // name a liquidated user, it is the account asked about.
  const auto& liquidated = r.value[2];
  EXPECT_EQ(liquidated.coin, "ATOM");
  EXPECT_EQ(liquidated.px.text(), "11.9905");
  EXPECT_EQ(liquidated.sz.text(), "40.68");
  EXPECT_EQ(liquidated.dir, "Liquidated Cross Long");
  EXPECT_EQ(liquidated.closedPnl.text(), "-9.860832");
  EXPECT_EQ(liquidated.oid, 2283097u);
  EXPECT_FALSE(liquidated.crossed);
  EXPECT_EQ(liquidated.tid, 0u);
  ASSERT_TRUE(liquidated.liquidation.has_value());
  EXPECT_FALSE(liquidated.liquidation->liquidatedUser.has_value());
  EXPECT_EQ(liquidated.liquidation->markPx.text(), "11.9905");
  EXPECT_EQ(liquidated.liquidation->method, "backstop");
}

// One fill with a builder fee, one on a builder dex, one on spot; none has a
// twapId key.
TEST(HlInfoAccountDecode, UserFillsDocumented)
{
  const auto r = decodeFixture<info::UserFills>("userFills_doc");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.size(), 3u);

  const auto& withBuilder = r.value[0];
  EXPECT_EQ(withBuilder.coin, "AVAX");
  EXPECT_EQ(withBuilder.px.text(), "18.435");
  EXPECT_EQ(withBuilder.sz.text(), "93.53");
  EXPECT_EQ(withBuilder.oid, 90542681u);
  EXPECT_EQ(withBuilder.tid, 118906512037719u);
  EXPECT_EQ(withBuilder.fee.text(), "0.01");
  ASSERT_TRUE(withBuilder.builderFee.has_value());
  EXPECT_EQ(withBuilder.builderFee->text(), "0.01");
  EXPECT_FALSE(withBuilder.twapId.has_value());
  EXPECT_FALSE(withBuilder.crossed);

  const auto& builderDex = r.value[1];
  EXPECT_EQ(builderDex.coin, "xyz:XYZ100");
  EXPECT_EQ(builderDex.px.text(), "25372.0");
  EXPECT_EQ(builderDex.sz.text(), "0.0353");
  EXPECT_EQ(builderDex.oid, 287286372177u);
  EXPECT_EQ(builderDex.startPosition.text(), "0.7045");
  EXPECT_EQ(builderDex.feeToken, "USDC");
  EXPECT_FALSE(builderDex.builderFee.has_value());

  const auto& spot = r.value[2];
  EXPECT_EQ(spot.coin, "@107");
  EXPECT_EQ(spot.px.text(), "18.62041381");
  EXPECT_EQ(spot.px.price()->raw(), 1'862'041'381);
  EXPECT_EQ(spot.sz.text(), "43.84");
  EXPECT_EQ(spot.side, "A");
  EXPECT_EQ(spot.dir, "Sell");
  EXPECT_EQ(spot.startPosition.text(), "10659.65434798");
  EXPECT_EQ(spot.closedPnl.text(), "8722.988077");
  EXPECT_EQ(spot.oid, 59071663721u);
  EXPECT_TRUE(spot.crossed);
  EXPECT_EQ(spot.tid, 907359904431134u);
  EXPECT_FALSE(spot.feeTrialEscrow.has_value());
}

// A fill paid from a fee trial.
TEST(HlInfoAccountDecode, UserFillWithFeeTrialEscrow)
{
  const std::string text = mutated("userFills", R"("tid": 925340148598900)",
                                   R"("tid": 925340148598900, "feeTrialEscrow": "0.043381")");
  const auto r = hl::parse<info::UserFills::Response>(text);
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.size(), 3u);
  ASSERT_TRUE(r.value[1].feeTrialEscrow.has_value());
  EXPECT_EQ(r.value[1].feeTrialEscrow->text(), "0.043381");
  EXPECT_FALSE(r.value[0].feeTrialEscrow.has_value());
  EXPECT_FALSE(r.value[2].feeTrialEscrow.has_value());
}

TEST(HlInfoAccountDecode, UserFillsByTime)
{
  const auto r = decodeFixture<info::UserFillsByTime>("userFillsByTime");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.size(), 3u);

  const auto& maker = r.value[0];
  EXPECT_EQ(maker.coin, "BTC");
  EXPECT_EQ(maker.px.text(), "44978.0");
  EXPECT_EQ(maker.px.price()->raw(), 4'497'800'000'000);
  EXPECT_EQ(maker.sz.text(), "0.8");
  EXPECT_EQ(maker.sz.quantity()->raw(), 80'000'000);
  EXPECT_EQ(maker.side, "A");
  EXPECT_EQ(maker.time, 1796436938305);
  EXPECT_EQ(maker.startPosition.text(), "-3.79451");
  EXPECT_EQ(maker.dir, "Open Short");
  EXPECT_EQ(maker.closedPnl.text(), "0.0");
  EXPECT_EQ(maker.hash, "0x1111111111111111111111111111111111111111111111111111111111111111");
  EXPECT_EQ(maker.oid, 625662947057u);
  EXPECT_FALSE(maker.crossed);
  EXPECT_EQ(maker.fee.text(), "2.878592");
  EXPECT_EQ(maker.tid, 1109171041568256u);
  EXPECT_EQ(maker.feeToken, "USDC");
  EXPECT_FALSE(maker.twapId.has_value());
  EXPECT_FALSE(maker.liquidation.has_value());

  // The other side of somebody else's liquidation: the fill names whose.
  const auto& againstLiquidation = r.value[1];
  EXPECT_EQ(againstLiquidation.px.text(), "43850.0");
  EXPECT_EQ(againstLiquidation.sz.text(), "0.01743");
  EXPECT_EQ(againstLiquidation.time, 1796437867317);
  EXPECT_EQ(againstLiquidation.dir, "Close Short");
  EXPECT_EQ(againstLiquidation.closedPnl.text(), "14.949711");
  EXPECT_EQ(againstLiquidation.tid, 329004224640060u);
  ASSERT_TRUE(againstLiquidation.liquidation.has_value());
  ASSERT_TRUE(againstLiquidation.liquidation->liquidatedUser.has_value());
  EXPECT_EQ(*againstLiquidation.liquidation->liquidatedUser,
            "0x0000000000000000000000000000000000000004");
  EXPECT_EQ(againstLiquidation.liquidation->markPx.text(), "43865.0");
  EXPECT_EQ(againstLiquidation.liquidation->method, "market");

  const auto& flip = r.value[2];
  EXPECT_EQ(flip.dir, "Short > Long");
  EXPECT_EQ(flip.px.text(), "44025.0");
  EXPECT_EQ(flip.sz.text(), "0.09085");
  EXPECT_EQ(flip.startPosition.text(), "-0.00605");
  EXPECT_EQ(flip.closedPnl.text(), "4.130335");
  EXPECT_EQ(flip.oid, 625718932234u);
  EXPECT_TRUE(flip.crossed);
  EXPECT_EQ(flip.tid, 1076502327957733u);
}

TEST(HlInfoAccountDecode, UserRateLimit)
{
  const auto r = decodeFixture<info::UserRateLimit>("userRateLimit");
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_EQ(r.value.cumVlm.text(), "3091545658.8299999237");
  // Ten fractional digits: the text is kept, the exact conversion refuses.
  EXPECT_FALSE(r.value.cumVlm.volume().has_value());
  EXPECT_EQ(r.value.nRequestsUsed, 121181);
  EXPECT_EQ(r.value.nRequestsCap, 3091555658);
  EXPECT_EQ(r.value.nRequestsSurplus, 0);
}

TEST(HlInfoAccountDecode, OrderStatusFound)
{
  const auto r = decodeFixture<info::OrderStatus>("orderStatus");
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_EQ(r.value.status, "order");
  EXPECT_TRUE(r.value.raw.text.empty());
  ASSERT_TRUE(r.value.order.has_value());
  EXPECT_EQ(r.value.order->status, "filled");
  EXPECT_EQ(r.value.order->statusTimestamp, 1796440247971);

  const auto& o = r.value.order->order;
  EXPECT_EQ(o.coin, "BTC");
  EXPECT_EQ(o.side, "B");
  EXPECT_EQ(o.limitPx.text(), "47495.0");
  EXPECT_EQ(o.limitPx.price()->raw(), 4'749'500'000'000);
  EXPECT_EQ(o.sz.text(), "0.0");
  EXPECT_EQ(o.oid, 625729548640u);
  EXPECT_EQ(o.timestamp, 1796440247971);
  EXPECT_EQ(o.triggerCondition, "N/A");
  EXPECT_FALSE(o.isTrigger);
  EXPECT_EQ(o.triggerPx.text(), "0.0");
  EXPECT_TRUE(o.children.empty());
  EXPECT_FALSE(o.isPositionTpsl);
  EXPECT_FALSE(o.reduceOnly);
  EXPECT_EQ(o.orderType, "Market");
  EXPECT_EQ(o.origSz.text(), "0.5");
  EXPECT_EQ(o.origSz.quantity()->raw(), 50'000'000);
  ASSERT_TRUE(o.tif.has_value());
  EXPECT_EQ(*o.tif, "FrontendMarket");
  EXPECT_FALSE(o.cloid.has_value());
}

TEST(HlInfoAccountDecode, OrderStatusUnknownOid)
{
  const auto r = decodeFixture<info::OrderStatus>("orderStatus_unknownOid");
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_EQ(r.value.status, "unknownOid");
  EXPECT_FALSE(r.value.order.has_value());
  EXPECT_TRUE(r.value.raw.text.empty());
}

TEST(HlInfoAccountDecode, HistoricalOrders)
{
  const auto r = decodeFixture<info::HistoricalOrders>("historicalOrders");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.size(), 4u);

  const auto& filled = r.value[0];
  EXPECT_EQ(filled.status, "filled");
  EXPECT_EQ(filled.statusTimestamp, 1796440247971);
  EXPECT_EQ(filled.order.coin, "BTC");
  EXPECT_EQ(filled.order.side, "B");
  EXPECT_EQ(filled.order.limitPx.text(), "47495.0");
  EXPECT_EQ(filled.order.sz.text(), "0.0");
  EXPECT_EQ(filled.order.oid, 625729548640u);
  EXPECT_EQ(filled.order.timestamp, 1796440247971);
  EXPECT_EQ(filled.order.triggerCondition, "N/A");
  EXPECT_FALSE(filled.order.isTrigger);
  EXPECT_EQ(filled.order.triggerPx.text(), "0.0");
  EXPECT_TRUE(filled.order.children.empty());
  EXPECT_FALSE(filled.order.isPositionTpsl);
  EXPECT_FALSE(filled.order.reduceOnly);
  EXPECT_EQ(filled.order.orderType, "Market");
  EXPECT_EQ(filled.order.origSz.text(), "0.5");
  ASSERT_TRUE(filled.order.tif.has_value());
  EXPECT_EQ(*filled.order.tif, "FrontendMarket");
  EXPECT_FALSE(filled.order.cloid.has_value());

  // A canceled position stop: the state changed later than the order was
  // placed, and a trigger order carries no time in force.
  const auto& canceledStop = r.value[1];
  EXPECT_EQ(canceledStop.status, "canceled");
  EXPECT_EQ(canceledStop.statusTimestamp, 1796439990716);
  EXPECT_EQ(canceledStop.order.timestamp, 1796439825560);
  EXPECT_EQ(canceledStop.order.oid, 625722697515u);
  EXPECT_EQ(canceledStop.order.triggerCondition, "Price below 43700");
  EXPECT_TRUE(canceledStop.order.isTrigger);
  EXPECT_EQ(canceledStop.order.triggerPx.text(), "43700.0");
  EXPECT_TRUE(canceledStop.order.isPositionTpsl);
  EXPECT_TRUE(canceledStop.order.reduceOnly);
  EXPECT_EQ(canceledStop.order.orderType, "Stop Market");
  EXPECT_FALSE(canceledStop.order.tif.has_value());

  const auto& reduceOnlyCanceled = r.value[2];
  EXPECT_EQ(reduceOnlyCanceled.status, "reduceOnlyCanceled");
  EXPECT_EQ(reduceOnlyCanceled.statusTimestamp, 1796434562863);
  EXPECT_EQ(reduceOnlyCanceled.order.limitPx.text(), "46300.0");
  EXPECT_EQ(reduceOnlyCanceled.order.sz.text(), "0.13285");
  EXPECT_EQ(reduceOnlyCanceled.order.origSz.text(), "0.2");
  EXPECT_TRUE(reduceOnlyCanceled.order.reduceOnly);
  EXPECT_EQ(reduceOnlyCanceled.order.orderType, "Limit");
  EXPECT_EQ(*reduceOnlyCanceled.order.tif, "Gtc");

  const auto& liquidation = r.value[3];
  EXPECT_EQ(liquidation.status, "filled");
  EXPECT_EQ(liquidation.statusTimestamp, 1796373198678);
  EXPECT_EQ(liquidation.order.limitPx.text(), "61177.0");
  EXPECT_EQ(liquidation.order.origSz.text(), "0.38395");
  EXPECT_EQ(liquidation.order.oid, 624513398467u);
  EXPECT_EQ(*liquidation.order.tif, "LiquidationMarket");
}

TEST(HlInfoAccountDecode, UserTwapSliceFills)
{
  const auto r = decodeFixture<info::UserTwapSliceFills>("userTwapSliceFills");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.size(), 3u);

  // The id of the TWAP is next to the fill; the fill's own twapId is null and
  // its hash is zero, because no transaction of the user made it.
  const auto& first = r.value[0];
  EXPECT_EQ(first.twapId, 2203356u);
  EXPECT_EQ(first.fill.coin, "ETH");
  EXPECT_EQ(first.fill.px.text(), "2457.1");
  EXPECT_EQ(first.fill.px.price()->raw(), 245'710'000'000);
  EXPECT_EQ(first.fill.sz.text(), "0.0553");
  EXPECT_EQ(first.fill.sz.quantity()->raw(), 5'530'000);
  EXPECT_EQ(first.fill.side, "B");
  EXPECT_EQ(first.fill.time, 1789043162009);
  EXPECT_EQ(first.fill.startPosition.text(), "38.9447");
  EXPECT_EQ(first.fill.dir, "Open Long");
  EXPECT_EQ(first.fill.closedPnl.text(), "0.0");
  EXPECT_EQ(first.fill.hash, kZeroHash);
  EXPECT_EQ(first.fill.oid, 541198113323u);
  EXPECT_TRUE(first.fill.crossed);
  EXPECT_EQ(first.fill.fee.text(), "0.061144");
  EXPECT_EQ(first.fill.tid, 388919280623301u);
  EXPECT_EQ(first.fill.feeToken, "USDC");
  EXPECT_FALSE(first.fill.twapId.has_value());

  const auto& closing = r.value[2];
  EXPECT_EQ(closing.twapId, 1649505u);
  EXPECT_EQ(closing.fill.coin, "HYPE");
  EXPECT_EQ(closing.fill.px.text(), "30.801");
  EXPECT_EQ(closing.fill.sz.text(), "3.1");
  EXPECT_EQ(closing.fill.startPosition.text(), "-27610.77");
  EXPECT_EQ(closing.fill.dir, "Close Short");
  EXPECT_EQ(closing.fill.closedPnl.text(), "0.6386");
  EXPECT_EQ(closing.fill.oid, 340060981914u);
}

// The fixture is an empty list. The elements match userTwapSliceFills, so the
// second half reads that fixture through this request's answer type.
TEST(HlInfoAccountDecode, UserTwapSliceFillsByTime)
{
  const auto none = decodeFixture<info::UserTwapSliceFillsByTime>("userTwapSliceFillsByTime");
  ASSERT_TRUE(none.ok()) << none.error;
  EXPECT_TRUE(none.value.empty());

  const auto r = decodeFixture<info::UserTwapSliceFillsByTime>("userTwapSliceFills");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.size(), 3u);
  EXPECT_EQ(r.value[1].twapId, 2203356u);
  EXPECT_EQ(r.value[1].fill.sz.text(), "0.0552");
  EXPECT_EQ(r.value[1].fill.time, 1789043132013);
  EXPECT_EQ(r.value[1].fill.oid, 541197756593u);
  EXPECT_EQ(r.value[1].fill.fee.text(), "0.061034");
  EXPECT_EQ(r.value[1].fill.tid, 930756048902767u);
}

TEST(HlInfoAccountDecode, TwapHistory)
{
  const auto r = decodeFixture<info::TwapHistory>("twapHistory");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.size(), 3u);

  const auto& finished = r.value[0];
  // Seconds here, milliseconds inside the state.
  EXPECT_EQ(finished.time, 1789043162);
  EXPECT_EQ(finished.state.coin, "ETH");
  EXPECT_EQ(finished.state.user, "0x0000000000000000000000000000000000000001");
  EXPECT_EQ(finished.state.side, "B");
  EXPECT_EQ(finished.state.sz.text(), "10.0");
  EXPECT_EQ(finished.state.sz.quantity()->raw(), 1'000'000'000);
  EXPECT_EQ(finished.state.executedSz.text(), "10.0");
  EXPECT_EQ(finished.state.executedNtl.text(), "24624.00449");
  EXPECT_EQ(finished.state.minutes, 90);
  EXPECT_FALSE(finished.state.reduceOnly);
  EXPECT_FALSE(finished.state.randomize);
  EXPECT_EQ(finished.state.timestamp, 1789037760857);
  EXPECT_FALSE(finished.state.trigger.has_value());
  EXPECT_FALSE(finished.state.stopPx.has_value());
  EXPECT_EQ(finished.status.status, "finished");
  EXPECT_FALSE(finished.status.description.has_value());
  ASSERT_TRUE(finished.twapId.has_value());
  EXPECT_EQ(*finished.twapId, 2203356u);

  // An older entry without twapId, stopped by an error.
  const auto& failed = r.value[1];
  EXPECT_EQ(failed.time, 1759886354);
  EXPECT_EQ(failed.state.coin, "ZEC");
  EXPECT_EQ(failed.state.sz.text(), "30.0");
  EXPECT_EQ(failed.state.executedSz.text(), "5.15");
  EXPECT_EQ(failed.state.executedNtl.text(), "658.515");
  EXPECT_EQ(failed.state.minutes, 180);
  EXPECT_TRUE(failed.state.randomize);
  EXPECT_EQ(failed.state.timestamp, 1759884492127);
  EXPECT_EQ(failed.status.status, "error");
  ASSERT_TRUE(failed.status.description.has_value());
  EXPECT_EQ(*failed.status.description, "Insufficient margin to place order.");
  EXPECT_FALSE(failed.twapId.has_value());

  const auto& terminated = r.value[2];
  EXPECT_EQ(terminated.time, 1782324547);
  EXPECT_EQ(terminated.state.coin, "BTC");
  EXPECT_EQ(terminated.state.sz.text(), "4.0");
  EXPECT_EQ(terminated.state.executedSz.text(), "2.54545");
  EXPECT_EQ(terminated.state.executedNtl.text(), "151246.6153");
  EXPECT_EQ(terminated.state.minutes, 60);
  EXPECT_EQ(terminated.status.status, "terminated");
  EXPECT_FALSE(terminated.status.description.has_value());
  EXPECT_EQ(*terminated.twapId, 1967569u);
}

TEST(HlInfoAccountDecode, TwapStateWithTriggerAndStopPrice)
{
  const auto r = hl::parse<hl::TwapState>(R"({
    "coin": "BTC", "user": "0x0000000000000000000000000000000000000001", "side": "A",
    "sz": "4.0", "executedSz": "0.0", "executedNtl": "0.0", "minutes": 60,
    "reduceOnly": true, "randomize": false, "timestamp": 1782322246274,
    "trigger": {"px": "45000.0", "above": true}, "stopPx": "43000.0"
  })");
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_EQ(r.value.side, "A");
  EXPECT_TRUE(r.value.reduceOnly);
  ASSERT_TRUE(r.value.trigger.has_value());
  EXPECT_EQ(r.value.trigger->px.text(), "45000.0");
  EXPECT_TRUE(r.value.trigger->above);
  ASSERT_TRUE(r.value.stopPx.has_value());
  EXPECT_EQ(r.value.stopPx->text(), "43000.0");
}

TEST(HlInfoAccountDecode, ClearinghouseState)
{
  const auto r = decodeFixture<info::ClearinghouseState>("clearinghouseState");
  ASSERT_TRUE(r.ok()) << r.error;
  const auto& s = r.value;
  EXPECT_EQ(s.marginSummary.accountValue.text(), "24291.501363");
  EXPECT_EQ(s.marginSummary.totalNtlPos.text(), "238217.241555");
  EXPECT_EQ(s.marginSummary.totalRawUsd.text(), "-213925.740192");
  EXPECT_EQ(s.marginSummary.totalMarginUsed.text(), "5955.431038");
  EXPECT_EQ(s.crossMarginSummary.accountValue.text(), "24291.501363");
  EXPECT_EQ(s.crossMarginSummary.totalNtlPos.text(), "238217.241555");
  EXPECT_EQ(s.crossMarginSummary.totalRawUsd.text(), "-213925.740192");
  EXPECT_EQ(s.crossMarginSummary.totalMarginUsed.text(), "5955.431038");
  EXPECT_EQ(s.crossMaintenanceMarginUsed.text(), "2977.715519");
  EXPECT_EQ(s.withdrawable.text(), "0.0");
  EXPECT_EQ(s.time, 1796440367475);

  ASSERT_EQ(s.assetPositions.size(), 1u);
  EXPECT_EQ(s.assetPositions[0].type, "oneWay");
  const auto& p = s.assetPositions[0].position;
  EXPECT_EQ(p.coin, "BTC");
  EXPECT_EQ(p.szi.text(), "5.40549");
  EXPECT_EQ(p.szi.quantity()->raw(), 540'549'000);
  EXPECT_EQ(p.leverage.type, "cross");
  EXPECT_EQ(p.leverage.value, 40);
  EXPECT_FALSE(p.leverage.rawUsd.has_value());
  EXPECT_EQ(p.entryPx.text(), "44114.8");
  EXPECT_EQ(p.entryPx.price()->raw(), 4'411'480'000'000);
  EXPECT_EQ(p.positionValue.text(), "238217.241555");
  EXPECT_EQ(p.unrealizedPnl.text(), "-245.284935");
  EXPECT_EQ(p.returnOnEquity.text(), "-0.0411443993");
  ASSERT_TRUE(p.liquidationPx.has_value());
  EXPECT_EQ(p.liquidationPx->text(), "40076.6000776847");
  // Ten fractional digits: more than a Price holds, so no exact conversion.
  EXPECT_FALSE(p.liquidationPx->price().has_value());
  EXPECT_EQ(p.marginUsed.text(), "5955.431038");
  EXPECT_EQ(p.maxLeverage, 40);
  EXPECT_EQ(p.cumFunding.allTime.text(), "57152.84886");
  EXPECT_EQ(p.cumFunding.sinceOpen.text(), "0.0");
  EXPECT_EQ(p.cumFunding.sinceChange.text(), "0.0");
}

// An isolated position's leverage carries the margin set aside for it.
TEST(HlInfoAccountDecode, ClearinghouseStateDocumentedIsolatedPosition)
{
  const auto r = decodeFixture<info::ClearinghouseState>("clearinghouseState_doc");
  ASSERT_TRUE(r.ok()) << r.error;
  const auto& s = r.value;
  EXPECT_EQ(s.marginSummary.accountValue.text(), "13109.482328");
  EXPECT_EQ(s.marginSummary.totalMarginUsed.text(), "4.967826");
  EXPECT_EQ(s.crossMarginSummary.accountValue.text(), "13104.514502");
  EXPECT_EQ(s.crossMaintenanceMarginUsed.text(), "0.0");
  EXPECT_EQ(s.withdrawable.text(), "13104.514502");
  EXPECT_EQ(s.time, 1708622398623);

  ASSERT_EQ(s.assetPositions.size(), 1u);
  const auto& p = s.assetPositions[0].position;
  EXPECT_EQ(p.coin, "ETH");
  EXPECT_EQ(p.szi.text(), "0.0335");
  EXPECT_EQ(p.leverage.type, "isolated");
  EXPECT_EQ(p.leverage.value, 20);
  ASSERT_TRUE(p.leverage.rawUsd.has_value());
  EXPECT_EQ(p.leverage.rawUsd->text(), "-95.059824");
  EXPECT_EQ(p.entryPx.text(), "2986.3");
  ASSERT_TRUE(p.liquidationPx.has_value());
  EXPECT_EQ(p.liquidationPx->text(), "2866.26936529");
  EXPECT_EQ(p.liquidationPx->price()->raw(), 286'626'936'529);
  EXPECT_EQ(p.maxLeverage, 50);
  EXPECT_EQ(p.cumFunding.allTime.text(), "514.085417");
}

// A position that cannot be liquidated as it stands has no liquidation price.
TEST(HlInfoAccountDecode, PositionWithoutLiquidationPrice)
{
  const std::string text = mutated("clearinghouseState", R"("liquidationPx": "40076.6000776847")",
                                   R"("liquidationPx": null)");
  const auto r = hl::parse<info::ClearinghouseState::Response>(text);
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.assetPositions.size(), 1u);
  EXPECT_FALSE(r.value.assetPositions[0].position.liquidationPx.has_value());
  EXPECT_EQ(r.value.assetPositions[0].position.marginUsed.text(), "5955.431038");
}

TEST(HlInfoAccountDecode, SpotClearinghouseState)
{
  const auto r = decodeFixture<info::SpotClearinghouseState>("spotClearinghouseState");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.balances.size(), 2u);

  const auto& usdc = r.value.balances[0];
  EXPECT_EQ(usdc.coin, "USDC");
  ASSERT_TRUE(usdc.token.has_value());
  EXPECT_EQ(*usdc.token, 0);
  EXPECT_EQ(usdc.total.text(), "24105.01195815");
  EXPECT_EQ(usdc.total.quantity()->raw(), 2'410'501'195'815);
  EXPECT_EQ(usdc.hold.text(), "24105.01195815");
  EXPECT_EQ(usdc.entryNtl.text(), "0.0");

  const auto& hype = r.value.balances[1];
  EXPECT_EQ(hype.coin, "HYPE");
  EXPECT_EQ(*hype.token, 150);
  EXPECT_EQ(hype.total.text(), "0.00055655");
  EXPECT_EQ(hype.hold.text(), "0.0");
  EXPECT_EQ(hype.entryNtl.text(), "0.0216175");

  EXPECT_FALSE(usdc.spotHold.has_value());
  EXPECT_FALSE(usdc.ltv.has_value());
  EXPECT_FALSE(usdc.borrowed.has_value());
  EXPECT_FALSE(usdc.supplied.has_value());

  // The fixture account is unified.
  ASSERT_TRUE(r.value.tokenToAvailableAfterMaintenance.has_value());
  const auto& available = *r.value.tokenToAvailableAfterMaintenance;
  ASSERT_EQ(available.size(), 1u);
  EXPECT_EQ(available[0].first, 0);
  EXPECT_EQ(available[0].second.text(), "21129.62755715");
  EXPECT_FALSE(r.value.portfolioMarginEnabled.has_value());
  EXPECT_FALSE(r.value.evmEscrows.has_value());
  EXPECT_FALSE(r.value.portfolioMarginRatio.has_value());
  EXPECT_FALSE(r.value.tokenToPortfolioBorrowRatio.has_value());
  EXPECT_FALSE(r.value.tokenToPortfolioSupplyRatio.has_value());
}

// A balance that is not a spot token has no token index, and an account that
// is not unified has no tokenToAvailableAfterMaintenance.
TEST(HlInfoAccountDecode, SpotClearinghouseStateDocumented)
{
  const auto r = decodeFixture<info::SpotClearinghouseState>("spotClearinghouseState_doc");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.balances.size(), 3u);
  EXPECT_FALSE(r.value.tokenToAvailableAfterMaintenance.has_value());

  const auto& purr = r.value.balances[1];
  EXPECT_EQ(purr.coin, "PURR");
  EXPECT_EQ(*purr.token, 1);
  EXPECT_EQ(purr.total.text(), "2000.0");
  EXPECT_EQ(purr.hold.text(), "0.0");
  EXPECT_EQ(purr.entryNtl.text(), "1234.56");

  const auto& outcome = r.value.balances[2];
  EXPECT_EQ(outcome.coin, "+1230");
  EXPECT_FALSE(outcome.token.has_value());
  EXPECT_EQ(outcome.total.text(), "25.0");
  EXPECT_EQ(outcome.hold.text(), "0.0");
  EXPECT_EQ(outcome.entryNtl.text(), "12.5");
}

TEST(HlInfoAccountDecode, SpotClearinghouseStatePortfolioMargin)
{
  const auto r = decodeFixture<info::SpotClearinghouseState>("spotClearinghouseState_sdk");
  ASSERT_TRUE(r.ok()) << r.error;
  const auto& s = r.value;
  ASSERT_TRUE(s.portfolioMarginEnabled.has_value());
  EXPECT_TRUE(*s.portfolioMarginEnabled);

  ASSERT_EQ(s.balances.size(), 2u);
  const auto& usdc = s.balances[0];
  EXPECT_EQ(usdc.coin, "USDC");
  EXPECT_EQ(*usdc.token, 0);
  EXPECT_EQ(usdc.total.text(), "-120.5");
  EXPECT_EQ(usdc.total.quantity()->raw(), -12'050'000'000);
  ASSERT_TRUE(usdc.spotHold.has_value());
  EXPECT_EQ(usdc.spotHold->text(), "0.0");
  ASSERT_TRUE(usdc.ltv.has_value());
  EXPECT_EQ(usdc.ltv->text(), "0.0");
  ASSERT_TRUE(usdc.borrowed.has_value());
  EXPECT_EQ(usdc.borrowed->text(), "120.5");
  ASSERT_TRUE(usdc.supplied.has_value());
  EXPECT_EQ(usdc.supplied->text(), "0.0");

  const auto& hype = s.balances[1];
  EXPECT_EQ(*hype.token, 150);
  EXPECT_EQ(hype.hold.text(), "1.0");
  EXPECT_EQ(hype.spotHold->text(), "1.0");
  EXPECT_EQ(hype.ltv->text(), "0.5");
  EXPECT_EQ(hype.supplied->text(), "10.0");

  ASSERT_TRUE(s.evmEscrows.has_value());
  ASSERT_EQ(s.evmEscrows->size(), 1u);
  EXPECT_EQ((*s.evmEscrows)[0].coin, "HYPE");
  EXPECT_EQ((*s.evmEscrows)[0].token, 150);
  EXPECT_EQ((*s.evmEscrows)[0].total.text(), "2.5");

  ASSERT_TRUE(s.portfolioMarginRatio.has_value());
  EXPECT_EQ(s.portfolioMarginRatio->text(), "0.125");
  ASSERT_TRUE(s.tokenToPortfolioBorrowRatio.has_value());
  ASSERT_EQ(s.tokenToPortfolioBorrowRatio->size(), 1u);
  EXPECT_EQ((*s.tokenToPortfolioBorrowRatio)[0].first, 0);
  EXPECT_EQ((*s.tokenToPortfolioBorrowRatio)[0].second.text(), "0.05");
  ASSERT_TRUE(s.tokenToPortfolioSupplyRatio.has_value());
  ASSERT_EQ(s.tokenToPortfolioSupplyRatio->size(), 1u);
  EXPECT_EQ((*s.tokenToPortfolioSupplyRatio)[0].first, 150);
  EXPECT_EQ((*s.tokenToPortfolioSupplyRatio)[0].second.text(), "0.5");
  ASSERT_TRUE(s.tokenToAvailableAfterMaintenance.has_value());
  ASSERT_EQ(s.tokenToAvailableAfterMaintenance->size(), 2u);
  EXPECT_EQ((*s.tokenToAvailableAfterMaintenance)[1].first, 150);
  EXPECT_EQ((*s.tokenToAvailableAfterMaintenance)[1].second.text(), "8.0");
}

TEST(HlInfoAccountDecode, ActiveAssetData)
{
  const auto r = decodeFixture<info::ActiveAssetData>("activeAssetData");
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_EQ(r.value.user, "0x0000000000000000000000000000000000000001");
  EXPECT_EQ(r.value.coin, "BTC");
  EXPECT_EQ(r.value.leverage.type, "cross");
  EXPECT_EQ(r.value.leverage.value, 40);
  EXPECT_FALSE(r.value.leverage.rawUsd.has_value());
  EXPECT_EQ(r.value.maxTradeSzs.first.text(), "10.57656");
  EXPECT_EQ(r.value.maxTradeSzs.first.quantity()->raw(), 1'057'656'000);
  EXPECT_EQ(r.value.maxTradeSzs.second.text(), "17.42775");
  EXPECT_EQ(r.value.availableToTrade.first.text(), "11673.8781");
  EXPECT_EQ(r.value.availableToTrade.second.text(), "19235.879062");
  EXPECT_EQ(r.value.markPx.text(), "44150.0");
  EXPECT_EQ(r.value.markPx.price()->raw(), 4'415'000'000'000);
}

TEST(HlInfoAccountDecode, ActiveAssetDataDocumentedIsolated)
{
  const auto r = decodeFixture<info::ActiveAssetData>("activeAssetData_doc");
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_EQ(r.value.user, "0x0000000000000000000000000000000000000010");
  EXPECT_EQ(r.value.coin, "xyz:XYZ100");
  EXPECT_EQ(r.value.leverage.type, "isolated");
  EXPECT_EQ(r.value.leverage.value, 20);
  ASSERT_TRUE(r.value.leverage.rawUsd.has_value());
  EXPECT_EQ(r.value.leverage.rawUsd->text(), "0.0");
  EXPECT_EQ(r.value.maxTradeSzs.first.text(), "0.0");
  EXPECT_EQ(r.value.maxTradeSzs.second.text(), "0.0");
  EXPECT_EQ(r.value.availableToTrade.first.text(), "0.0");
  EXPECT_EQ(r.value.availableToTrade.second.text(), "0.0");
  EXPECT_EQ(r.value.markPx.text(), "25451.0");
}

TEST(HlInfoAccountDecode, UserFunding)
{
  const auto r = decodeFixture<info::UserFunding>("userFunding");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.size(), 3u);

  const auto& first = r.value[0];
  EXPECT_EQ(first.time, 1796184000058);
  EXPECT_EQ(first.hash, kZeroHash);
  EXPECT_EQ(first.delta.type, "funding");
  EXPECT_EQ(first.delta.coin, "BTC");
  EXPECT_EQ(first.delta.usdc.text(), "-13.115089");
  EXPECT_EQ(first.delta.szi.text(), "17.52704");
  EXPECT_EQ(first.delta.szi.quantity()->raw(), 1'752'704'000);
  EXPECT_EQ(first.delta.fundingRate.text(), "0.0000125");
  EXPECT_FALSE(first.delta.nSamples.has_value());

  EXPECT_EQ(r.value[1].time, 1796191200032);
  EXPECT_EQ(r.value[1].delta.usdc.text(), "-14.289357");
  EXPECT_EQ(r.value[1].delta.fundingRate.text(), "0.000011206");

  const auto& zec = r.value[2];
  EXPECT_EQ(zec.time, 1796346000046);
  EXPECT_EQ(zec.delta.coin, "ZEC");
  EXPECT_EQ(zec.delta.usdc.text(), "-0.001422");
  EXPECT_EQ(zec.delta.szi.text(), "0.23");
  EXPECT_EQ(zec.delta.fundingRate.text(), "0.0000065277");
}

// One entry of each kind the fixture account has.
TEST(HlInfoAccountDecode, UserNonFundingLedgerUpdates)
{
  const auto r = decodeFixture<info::UserNonFundingLedgerUpdates>("userNonFundingLedgerUpdates");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.size(), 5u);
  for (const auto& update : r.value)
  {
    EXPECT_EQ(variantsSet(update.delta), 1) << update.delta.type;
    EXPECT_TRUE(update.delta.raw.text.empty()) << update.delta.type;
  }

  EXPECT_EQ(r.value[0].time, 1764926273579);
  EXPECT_EQ(r.value[0].hash, "0x1111111111111111111111111111111111111111111111111111111111111111");
  const auto& deposit = r.value[0].delta;
  EXPECT_EQ(deposit.type, "deposit");
  ASSERT_TRUE(deposit.deposit.has_value());
  EXPECT_EQ(deposit.deposit->usdc.text(), "4372.39");

  EXPECT_EQ(r.value[1].time, 1765167207379);
  const auto& withdraw = r.value[1].delta;
  EXPECT_EQ(withdraw.type, "withdraw");
  ASSERT_TRUE(withdraw.withdraw.has_value());
  EXPECT_EQ(withdraw.withdraw->usdc.text(), "21302.376568");
  EXPECT_EQ(withdraw.withdraw->nonce, 1765166955548000);
  EXPECT_EQ(withdraw.withdraw->fee.text(), "1.0");

  EXPECT_EQ(r.value[2].time, 1776100911233);
  const auto& send = r.value[2].delta;
  EXPECT_EQ(send.type, "send");
  ASSERT_TRUE(send.send.has_value());
  EXPECT_EQ(send.send->user, "0x0000000000000000000000000000000000000005");
  EXPECT_EQ(send.send->destination, "0x0000000000000000000000000000000000000001");
  EXPECT_EQ(send.send->sourceDex, "spot");
  EXPECT_EQ(send.send->destinationDex, "spot");
  EXPECT_EQ(send.send->token, "USDC");
  EXPECT_EQ(send.send->amount.text(), "69230.613989");
  EXPECT_EQ(send.send->usdcValue.text(), "69230.613989");
  EXPECT_EQ(send.send->fee.text(), "0.0");
  EXPECT_EQ(send.send->nativeTokenFee.text(), "0.0");
  EXPECT_EQ(send.send->nonce, 1776100905058);
  EXPECT_EQ(send.send->feeToken, "");

  EXPECT_EQ(r.value[3].time, 1781214007709);
  const auto& vaultDeposit = r.value[3].delta;
  EXPECT_EQ(vaultDeposit.type, "vaultDeposit");
  ASSERT_TRUE(vaultDeposit.vaultDelta.has_value());
  EXPECT_EQ(vaultDeposit.vaultDelta->vault, "0x0000000000000000000000000000000000000003");
  EXPECT_EQ(vaultDeposit.vaultDelta->usdc.text(), "81565.077031");
  EXPECT_FALSE(vaultDeposit.vaultDelta->fee.has_value());

  EXPECT_EQ(r.value[4].time, 1781619476448);
  EXPECT_EQ(r.value[4].hash, "0x5555555555555555555555555555555555555555555555555555555555555555");
  const auto& vaultWithdraw = r.value[4].delta;
  EXPECT_EQ(vaultWithdraw.type, "vaultWithdraw");
  ASSERT_TRUE(vaultWithdraw.vaultWithdraw.has_value());
  EXPECT_EQ(vaultWithdraw.vaultWithdraw->vault, "0x0000000000000000000000000000000000000003");
  EXPECT_EQ(vaultWithdraw.vaultWithdraw->user, "0x0000000000000000000000000000000000000001");
  EXPECT_EQ(vaultWithdraw.vaultWithdraw->requestedUsd.text(), "81528.202916");
  EXPECT_EQ(vaultWithdraw.vaultWithdraw->commission.text(), "0.0");
  EXPECT_EQ(vaultWithdraw.vaultWithdraw->closingCost.text(), "0.0");
  EXPECT_EQ(vaultWithdraw.vaultWithdraw->basis.text(), "81565.077031");
  EXPECT_EQ(vaultWithdraw.vaultWithdraw->netWithdrawnUsd.text(), "81528.202916");
}

// The remaining documented kinds, with the documented fields only.
TEST(HlInfoAccountDecode, UserNonFundingLedgerUpdatesDocumentedKinds)
{
  const auto r =
      decodeFixture<info::UserNonFundingLedgerUpdates>("userNonFundingLedgerUpdates_doc");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.size(), 10u);
  for (const auto& update : r.value)
  {
    EXPECT_EQ(variantsSet(update.delta), 1) << update.delta.type;
    EXPECT_TRUE(update.delta.raw.text.empty()) << update.delta.type;
  }

  EXPECT_EQ(r.value[0].time, 1700000001000);
  const auto& internalTransfer = r.value[0].delta;
  EXPECT_EQ(internalTransfer.type, "internalTransfer");
  ASSERT_TRUE(internalTransfer.internalTransfer.has_value());
  EXPECT_EQ(internalTransfer.internalTransfer->usdc.text(), "250.0");
  EXPECT_EQ(internalTransfer.internalTransfer->user, "0x0000000000000000000000000000000000000001");
  EXPECT_EQ(internalTransfer.internalTransfer->destination,
            "0x0000000000000000000000000000000000000005");
  EXPECT_EQ(internalTransfer.internalTransfer->fee.text(), "1.0");

  const auto& subAccountTransfer = r.value[1].delta;
  EXPECT_EQ(subAccountTransfer.type, "subAccountTransfer");
  ASSERT_TRUE(subAccountTransfer.subAccountTransfer.has_value());
  EXPECT_EQ(subAccountTransfer.subAccountTransfer->usdc.text(), "1000.5");
  EXPECT_EQ(subAccountTransfer.subAccountTransfer->user,
            "0x0000000000000000000000000000000000000001");
  EXPECT_EQ(subAccountTransfer.subAccountTransfer->destination,
            "0x0000000000000000000000000000000000000005");

  const auto& liquidation = r.value[2].delta;
  EXPECT_EQ(liquidation.type, "liquidation");
  ASSERT_TRUE(liquidation.liquidation.has_value());
  EXPECT_FALSE(liquidation.liquidation->liquidatedNtlPos.has_value());
  EXPECT_EQ(liquidation.liquidation->accountValue.text(), "12.345678");
  EXPECT_EQ(liquidation.liquidation->leverageType, "Cross");
  ASSERT_EQ(liquidation.liquidation->liquidatedPositions.size(), 2u);
  EXPECT_EQ(liquidation.liquidation->liquidatedPositions[0].coin, "BTC");
  EXPECT_EQ(liquidation.liquidation->liquidatedPositions[0].szi.text(), "-0.01");
  EXPECT_EQ(liquidation.liquidation->liquidatedPositions[1].coin, "ETH");
  EXPECT_EQ(liquidation.liquidation->liquidatedPositions[1].szi.text(), "1.5");

  // Three tags share one shape; the tag tells them apart.
  const auto& vaultCreate = r.value[3].delta;
  EXPECT_EQ(vaultCreate.type, "vaultCreate");
  ASSERT_TRUE(vaultCreate.vaultDelta.has_value());
  EXPECT_EQ(vaultCreate.vaultDelta->vault, "0x0000000000000000000000000000000000000003");
  EXPECT_EQ(vaultCreate.vaultDelta->usdc.text(), "100.0");
  EXPECT_FALSE(vaultCreate.vaultDelta->fee.has_value());

  const auto& vaultDistribution = r.value[4].delta;
  EXPECT_EQ(vaultDistribution.type, "vaultDistribution");
  ASSERT_TRUE(vaultDistribution.vaultDelta.has_value());
  EXPECT_EQ(vaultDistribution.vaultDelta->vault, "0x0000000000000000000000000000000000000003");
  EXPECT_EQ(vaultDistribution.vaultDelta->usdc.text(), "3.25");

  const auto& commission = r.value[5].delta;
  EXPECT_EQ(commission.type, "vaultLeaderCommission");
  ASSERT_TRUE(commission.vaultLeaderCommission.has_value());
  EXPECT_EQ(commission.vaultLeaderCommission->user, "0x0000000000000000000000000000000000000001");
  EXPECT_EQ(commission.vaultLeaderCommission->usdc.text(), "0.75");

  const auto& spotTransfer = r.value[6].delta;
  EXPECT_EQ(spotTransfer.type, "spotTransfer");
  ASSERT_TRUE(spotTransfer.spotTransfer.has_value());
  EXPECT_EQ(spotTransfer.spotTransfer->token, "HYPE");
  EXPECT_EQ(spotTransfer.spotTransfer->amount.text(), "2.5");
  EXPECT_EQ(spotTransfer.spotTransfer->usdcValue.text(), "61.25");
  EXPECT_EQ(spotTransfer.spotTransfer->user, "0x0000000000000000000000000000000000000001");
  EXPECT_EQ(spotTransfer.spotTransfer->destination, "0x0000000000000000000000000000000000000005");
  EXPECT_EQ(spotTransfer.spotTransfer->fee.text(), "0.0");
  EXPECT_FALSE(spotTransfer.spotTransfer->nativeTokenFee.has_value());
  EXPECT_FALSE(spotTransfer.spotTransfer->nonce.has_value());
  EXPECT_FALSE(spotTransfer.spotTransfer->feeToken.has_value());

  const auto& classTransfer = r.value[7].delta;
  EXPECT_EQ(classTransfer.type, "accountClassTransfer");
  ASSERT_TRUE(classTransfer.accountClassTransfer.has_value());
  EXPECT_EQ(classTransfer.accountClassTransfer->usdc.text(), "500.0");
  EXPECT_TRUE(classTransfer.accountClassTransfer->toPerp);

  const auto& genesis = r.value[8].delta;
  EXPECT_EQ(genesis.type, "spotGenesis");
  ASSERT_TRUE(genesis.spotGenesis.has_value());
  EXPECT_EQ(genesis.spotGenesis->token, "PURR");
  EXPECT_EQ(genesis.spotGenesis->amount.text(), "1000.0");

  EXPECT_EQ(r.value[9].time, 1700000010000);
  const auto& claim = r.value[9].delta;
  EXPECT_EQ(claim.type, "rewardsClaim");
  ASSERT_TRUE(claim.rewardsClaim.has_value());
  EXPECT_EQ(claim.rewardsClaim->amount.text(), "11.047361");
  EXPECT_FALSE(claim.rewardsClaim->token.has_value());
}

// Four rarer kinds, and the extra fields of four common ones.
TEST(HlInfoAccountDecode, UserNonFundingLedgerUpdatesSdkKinds)
{
  const auto r =
      decodeFixture<info::UserNonFundingLedgerUpdates>("userNonFundingLedgerUpdates_sdk");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.size(), 8u);
  for (const auto& update : r.value)
  {
    EXPECT_EQ(variantsSet(update.delta), 1) << update.delta.type;
    EXPECT_TRUE(update.delta.raw.text.empty()) << update.delta.type;
  }

  const auto& auction = r.value[0].delta;
  EXPECT_EQ(auction.type, "deployGasAuction");
  ASSERT_TRUE(auction.deployGasAuction.has_value());
  EXPECT_EQ(auction.deployGasAuction->token, "HYPE");
  EXPECT_EQ(auction.deployGasAuction->amount.text(), "500.0");

  const auto& staking = r.value[1].delta;
  EXPECT_EQ(staking.type, "cStakingTransfer");
  ASSERT_TRUE(staking.cStakingTransfer.has_value());
  EXPECT_EQ(staking.cStakingTransfer->token, "HYPE");
  EXPECT_EQ(staking.cStakingTransfer->amount.text(), "10.0");
  EXPECT_TRUE(staking.cStakingTransfer->isDeposit);

  const auto& lend = r.value[2].delta;
  EXPECT_EQ(lend.type, "borrowLend");
  ASSERT_TRUE(lend.borrowLend.has_value());
  EXPECT_EQ(lend.borrowLend->token, "USDC");
  EXPECT_EQ(lend.borrowLend->operation, "supply");
  EXPECT_EQ(lend.borrowLend->amount.text(), "44.69");
  EXPECT_EQ(lend.borrowLend->interestAmount.text(), "0.004");

  const auto& activate = r.value[3].delta;
  EXPECT_EQ(activate.type, "activateDexAbstraction");
  ASSERT_TRUE(activate.activateDexAbstraction.has_value());
  EXPECT_EQ(activate.activateDexAbstraction->dex, "xyz");
  EXPECT_EQ(activate.activateDexAbstraction->token, "USDC");
  EXPECT_EQ(activate.activateDexAbstraction->amount.text(), "1.0");

  const auto& liquidation = r.value[4].delta;
  EXPECT_EQ(liquidation.type, "liquidation");
  ASSERT_TRUE(liquidation.liquidation.has_value());
  ASSERT_TRUE(liquidation.liquidation->liquidatedNtlPos.has_value());
  EXPECT_EQ(liquidation.liquidation->liquidatedNtlPos->text(), "1500.25");
  EXPECT_EQ(liquidation.liquidation->accountValue.text(), "12.345678");
  EXPECT_EQ(liquidation.liquidation->leverageType, "Isolated");
  ASSERT_EQ(liquidation.liquidation->liquidatedPositions.size(), 1u);
  EXPECT_EQ(liquidation.liquidation->liquidatedPositions[0].coin, "SOL");
  EXPECT_EQ(liquidation.liquidation->liquidatedPositions[0].szi.text(), "10.0");

  // nonce may be null on a spot transfer.
  const auto& spotTransfer = r.value[5].delta;
  EXPECT_EQ(spotTransfer.type, "spotTransfer");
  ASSERT_TRUE(spotTransfer.spotTransfer.has_value());
  EXPECT_EQ(spotTransfer.spotTransfer->token, "USDC");
  EXPECT_EQ(spotTransfer.spotTransfer->amount.text(), "20.0");
  EXPECT_EQ(spotTransfer.spotTransfer->fee.text(), "1.0");
  ASSERT_TRUE(spotTransfer.spotTransfer->nativeTokenFee.has_value());
  EXPECT_EQ(spotTransfer.spotTransfer->nativeTokenFee->text(), "0.0");
  EXPECT_FALSE(spotTransfer.spotTransfer->nonce.has_value());
  ASSERT_TRUE(spotTransfer.spotTransfer->feeToken.has_value());
  EXPECT_EQ(*spotTransfer.spotTransfer->feeToken, "USDC");

  const auto& vaultCreate = r.value[6].delta;
  EXPECT_EQ(vaultCreate.type, "vaultCreate");
  ASSERT_TRUE(vaultCreate.vaultDelta.has_value());
  EXPECT_EQ(vaultCreate.vaultDelta->usdc.text(), "100.0");
  ASSERT_TRUE(vaultCreate.vaultDelta->fee.has_value());
  EXPECT_EQ(vaultCreate.vaultDelta->fee->text(), "100.0");

  const auto& claim = r.value[7].delta;
  EXPECT_EQ(claim.type, "rewardsClaim");
  ASSERT_TRUE(claim.rewardsClaim.has_value());
  EXPECT_EQ(claim.rewardsClaim->amount.text(), "0.5");
  ASSERT_TRUE(claim.rewardsClaim->token.has_value());
  EXPECT_EQ(*claim.rewardsClaim->token, "HYPE");
}

TEST(HlInfoAccountDecode, UserFees)
{
  const auto r = decodeFixture<info::UserFees>("userFees");
  ASSERT_TRUE(r.ok()) << r.error;
  const auto& f = r.value;

  ASSERT_EQ(f.dailyUserVlm.size(), 3u);
  EXPECT_EQ(f.dailyUserVlm[0].date, "2026-11-21");
  EXPECT_EQ(f.dailyUserVlm[0].userCross.text(), "0.0");
  EXPECT_EQ(f.dailyUserVlm[0].userAdd.text(), "0.0");
  EXPECT_EQ(f.dailyUserVlm[0].exchange.text(), "8802194254.5799999237");
  EXPECT_EQ(f.dailyUserVlm[2].date, "2026-11-23");
  EXPECT_EQ(f.dailyUserVlm[2].exchange.text(), "9806490934.2800006866");

  EXPECT_EQ(f.feeSchedule.cross.text(), "0.00045");
  EXPECT_EQ(f.feeSchedule.add.text(), "0.00015");
  EXPECT_EQ(f.feeSchedule.spotCross.text(), "0.0007");
  EXPECT_EQ(f.feeSchedule.spotAdd.text(), "0.0004");
  ASSERT_EQ(f.feeSchedule.tiers.vip.size(), 3u);
  EXPECT_EQ(f.feeSchedule.tiers.vip[0].ntlCutoff.text(), "5000000.0");
  EXPECT_EQ(f.feeSchedule.tiers.vip[0].cross.text(), "0.0004");
  EXPECT_EQ(f.feeSchedule.tiers.vip[0].add.text(), "0.00012");
  EXPECT_EQ(f.feeSchedule.tiers.vip[0].spotCross.text(), "0.0006");
  EXPECT_EQ(f.feeSchedule.tiers.vip[0].spotAdd.text(), "0.0003");
  EXPECT_EQ(f.feeSchedule.tiers.vip[2].ntlCutoff.text(), "100000000.0");
  ASSERT_EQ(f.feeSchedule.tiers.mm.size(), 3u);
  EXPECT_EQ(f.feeSchedule.tiers.mm[0].makerFractionCutoff.text(), "0.005");
  EXPECT_EQ(f.feeSchedule.tiers.mm[0].add.text(), "-0.00001");
  EXPECT_EQ(f.feeSchedule.tiers.mm[2].add.text(), "-0.00003");
  EXPECT_EQ(f.feeSchedule.referralDiscount.text(), "0.04");
  ASSERT_EQ(f.feeSchedule.stakingDiscountTiers.size(), 3u);
  EXPECT_EQ(f.feeSchedule.stakingDiscountTiers[1].bpsOfMaxSupply.text(), "0.0001");
  EXPECT_EQ(f.feeSchedule.stakingDiscountTiers[1].discount.text(), "0.05");

  EXPECT_EQ(f.userCrossRate.text(), "0.00035");
  EXPECT_EQ(f.userAddRate.text(), "0.00008");
  EXPECT_EQ(f.userSpotCrossRate.text(), "0.0005");
  EXPECT_EQ(f.userSpotAddRate.text(), "0.0002");
  EXPECT_EQ(f.activeReferralDiscount.text(), "0.0");
  EXPECT_FALSE(f.trial.has_value());
  ASSERT_TRUE(f.feeTrialEscrow.has_value());
  EXPECT_EQ(f.feeTrialEscrow->text(), "0.0");
  EXPECT_FALSE(f.nextTrialAvailableTimestamp.has_value());
  EXPECT_FALSE(f.stakingLink.has_value());
  EXPECT_EQ(f.activeStakingDiscount.bpsOfMaxSupply.text(), "0.0");
  EXPECT_EQ(f.activeStakingDiscount.discount.text(), "0.0");
}

// A trading account linked to a staking account. The fixture names the escrow
// feeTrialReward, which the venue does not send and the decoder ignores.
TEST(HlInfoAccountDecode, UserFeesDocumentedStakingLink)
{
  const auto r = decodeFixture<info::UserFees>("userFees_doc");
  ASSERT_TRUE(r.ok()) << r.error;
  const auto& f = r.value;
  ASSERT_EQ(f.dailyUserVlm.size(), 1u);
  EXPECT_EQ(f.dailyUserVlm[0].date, "2025-05-23");
  EXPECT_EQ(f.dailyUserVlm[0].exchange.text(), "2852367.0770729999");
  EXPECT_EQ(f.userCrossRate.text(), "0.000315");
  EXPECT_EQ(f.userAddRate.text(), "0.000105");
  EXPECT_EQ(f.userSpotCrossRate.text(), "0.00049");
  EXPECT_EQ(f.userSpotAddRate.text(), "0.00028");
  EXPECT_FALSE(f.feeTrialEscrow.has_value());
  ASSERT_TRUE(f.stakingLink.has_value());
  EXPECT_EQ(f.stakingLink->type, "tradingUser");
  ASSERT_TRUE(f.stakingLink->stakingUser.has_value());
  EXPECT_EQ(*f.stakingLink->stakingUser, "0x0000000000000000000000000000000000000016");
  EXPECT_FALSE(f.stakingLink->tradingUser.has_value());
  EXPECT_EQ(f.activeStakingDiscount.bpsOfMaxSupply.text(), "4.7577998927");
  EXPECT_EQ(f.activeStakingDiscount.discount.text(), "0.3");
}

TEST(HlInfoAccountDecode, UserRoleWithoutData)
{
  const auto user = decodeFixture<info::UserRole>("userRole");
  ASSERT_TRUE(user.ok()) << user.error;
  EXPECT_EQ(user.value.role, "user");
  EXPECT_FALSE(user.value.agent.has_value());
  EXPECT_FALSE(user.value.subAccount.has_value());
  EXPECT_TRUE(user.value.raw.text.empty());

  const auto vault = decodeFixture<info::UserRole>("userRole_vault");
  ASSERT_TRUE(vault.ok()) << vault.error;
  EXPECT_EQ(vault.value.role, "vault");
  EXPECT_FALSE(vault.value.agent.has_value());
  EXPECT_FALSE(vault.value.subAccount.has_value());
  EXPECT_TRUE(vault.value.raw.text.empty());

  const auto missing = decodeFixture<info::UserRole>("userRole_missing_doc");
  ASSERT_TRUE(missing.ok()) << missing.error;
  EXPECT_EQ(missing.value.role, "missing");
  EXPECT_FALSE(missing.value.agent.has_value());
  EXPECT_FALSE(missing.value.subAccount.has_value());
  EXPECT_TRUE(missing.value.raw.text.empty());
}

TEST(HlInfoAccountDecode, UserRoleAgent)
{
  const auto r = decodeFixture<info::UserRole>("userRole_agent_doc");
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_EQ(r.value.role, "agent");
  ASSERT_TRUE(r.value.agent.has_value());
  EXPECT_EQ(r.value.agent->user, "0x0000000000000000000000000000000000000013");
  EXPECT_FALSE(r.value.subAccount.has_value());
  EXPECT_TRUE(r.value.raw.text.empty());
}

TEST(HlInfoAccountDecode, UserRoleSubAccount)
{
  const auto r = decodeFixture<info::UserRole>("userRole_subAccount_doc");
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_EQ(r.value.role, "subAccount");
  ASSERT_TRUE(r.value.subAccount.has_value());
  EXPECT_EQ(r.value.subAccount->master, "0x0000000000000000000000000000000000000012");
  EXPECT_FALSE(r.value.agent.has_value());
  EXPECT_TRUE(r.value.raw.text.empty());
}

TEST(HlInfoAccountDecode, SubAccounts)
{
  const auto r = decodeFixture<info::SubAccounts>("subAccounts");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_TRUE(r.value.has_value());
  const auto& subs = *r.value;
  ASSERT_EQ(subs.size(), 3u);

  EXPECT_EQ(subs[0].name, "Swing long");
  EXPECT_EQ(subs[0].subAccountUser, "0x0000000000000000000000000000000000000006");
  EXPECT_EQ(subs[0].master, "0x0000000000000000000000000000000000000001");
  EXPECT_EQ(subs[0].clearinghouseState.marginSummary.accountValue.text(), "0.0");
  EXPECT_EQ(subs[0].clearinghouseState.crossMarginSummary.totalRawUsd.text(), "0.0");
  EXPECT_EQ(subs[0].clearinghouseState.crossMaintenanceMarginUsed.text(), "0.0");
  EXPECT_EQ(subs[0].clearinghouseState.withdrawable.text(), "0.0");
  EXPECT_TRUE(subs[0].clearinghouseState.assetPositions.empty());
  EXPECT_EQ(subs[0].clearinghouseState.time, 1796440379287);
  EXPECT_TRUE(subs[0].spotState.balances.empty());
  EXPECT_FALSE(subs[0].spotState.tokenToAvailableAfterMaintenance.has_value());

  EXPECT_EQ(subs[1].name, "ZEC long");
  EXPECT_EQ(subs[1].subAccountUser, "0x0000000000000000000000000000000000000007");
  EXPECT_EQ(subs[2].name, "MON long");
  EXPECT_EQ(subs[2].subAccountUser, "0x0000000000000000000000000000000000000008");
  EXPECT_EQ(subs[2].master, "0x0000000000000000000000000000000000000001");
}

// An account without sub-accounts answers null, not an empty list.
TEST(HlInfoAccountDecode, SubAccountsNone)
{
  const auto r = decodeFixture<info::SubAccounts>("subAccounts_none");
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_FALSE(r.value.has_value());
}

// A funded sub-account with a spot balance.
TEST(HlInfoAccountDecode, SubAccountsDocumented)
{
  const auto r = decodeFixture<info::SubAccounts>("subAccounts_doc");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_TRUE(r.value.has_value());
  const auto& subs = *r.value;
  ASSERT_EQ(subs.size(), 1u);
  EXPECT_EQ(subs[0].name, "Test");
  EXPECT_EQ(subs[0].subAccountUser, "0x0000000000000000000000000000000000000011");
  EXPECT_EQ(subs[0].master, "0x0000000000000000000000000000000000000012");
  EXPECT_EQ(subs[0].clearinghouseState.marginSummary.accountValue.text(), "29.78001");
  EXPECT_EQ(subs[0].clearinghouseState.marginSummary.totalRawUsd.text(), "29.78001");
  EXPECT_EQ(subs[0].clearinghouseState.withdrawable.text(), "29.78001");
  EXPECT_EQ(subs[0].clearinghouseState.time, 1733968369395);
  ASSERT_EQ(subs[0].spotState.balances.size(), 1u);
  EXPECT_EQ(subs[0].spotState.balances[0].coin, "USDC");
  EXPECT_EQ(*subs[0].spotState.balances[0].token, 0);
  EXPECT_EQ(subs[0].spotState.balances[0].total.text(), "0.22");
  EXPECT_EQ(subs[0].spotState.balances[0].hold.text(), "0.0");
  EXPECT_EQ(subs[0].spotState.balances[0].entryNtl.text(), "0.0");
}

TEST(HlInfoAccountDecode, ExtraAgents)
{
  const auto r = decodeFixture<info::ExtraAgents>("extraAgents");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.size(), 1u);
  EXPECT_EQ(r.value[0].name, "Mobile QR");
  EXPECT_EQ(r.value[0].address, "0x0000000000000000000000000000000000000009");
  ASSERT_TRUE(r.value[0].validUntil.has_value());
  EXPECT_EQ(*r.value[0].validUntil, 1804041141760);
}

TEST(HlInfoAccountDecode, ExtraAgentsWithoutExpiry)
{
  const auto r = decodeFixture<info::ExtraAgents>("extraAgents_noExpiry");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.size(), 3u);
  EXPECT_EQ(r.value[0].name, "a3");
  EXPECT_EQ(r.value[0].address, "0x000000000000000000000000000000000000000a");
  EXPECT_FALSE(r.value[0].validUntil.has_value());
  EXPECT_EQ(r.value[2].name, "a");
  EXPECT_EQ(r.value[2].address, "0x000000000000000000000000000000000000000c");
  EXPECT_FALSE(r.value[2].validUntil.has_value());
}

TEST(HlInfoAccountDecode, UserAbstraction)
{
  const auto r = decodeFixture<info::UserAbstraction>("userAbstraction");
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_EQ(r.value, "unifiedAccount");
}

TEST(HlInfoAccountDecode, UserDexAbstractionDocumented)
{
  const auto r = decodeFixture<info::UserDexAbstraction>("userDexAbstraction_doc");
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_TRUE(r.value);

  const auto off = hl::parse<info::UserDexAbstraction::Response>("false");
  ASSERT_TRUE(off.ok()) << off.error;
  EXPECT_FALSE(off.value);
}

TEST(HlInfoAccountDecode, ReferralOfAReferrer)
{
  const auto r = decodeFixture<info::Referral>("referral");
  ASSERT_TRUE(r.ok()) << r.error;
  const auto& ref = r.value;
  EXPECT_FALSE(ref.referredBy.has_value());
  EXPECT_EQ(ref.cumVlm.text(), "7049.82");
  EXPECT_EQ(ref.unclaimedRewards.text(), "1.44870553");
  EXPECT_EQ(ref.claimedRewards.text(), "1.799226");
  EXPECT_EQ(ref.builderRewards.text(), "0.0");

  EXPECT_EQ(ref.referrerState.stage, "ready");
  EXPECT_TRUE(ref.referrerState.raw.text.empty());
  EXPECT_FALSE(ref.referrerState.needToTrade.has_value());
  ASSERT_TRUE(ref.referrerState.ready.has_value());
  EXPECT_EQ(ref.referrerState.ready->code, "TESTCODE");
  ASSERT_TRUE(ref.referrerState.ready->nReferrals.has_value());
  EXPECT_EQ(*ref.referrerState.ready->nReferrals, 3);
  ASSERT_EQ(ref.referrerState.ready->referralStates.size(), 3u);

  const auto& referred = ref.referrerState.ready->referralStates[0];
  EXPECT_EQ(referred.cumVlm.text(), "2548226.8300000001");
  EXPECT_EQ(referred.cumRewardedFeesSinceReferred.text(), "16.413687");
  EXPECT_EQ(referred.cumFeesRewardedToReferrer.text(), "0.922274");
  EXPECT_EQ(referred.timeJoined, 1775271678880);
  EXPECT_EQ(referred.user, "0x000000000000000000000000000000000000000d");
  ASSERT_TRUE(referred.tokenToState.has_value());
  const auto& referredPerToken = *referred.tokenToState;
  ASSERT_EQ(referredPerToken.size(), 1u);
  EXPECT_EQ(referredPerToken[0].first, 0);
  EXPECT_EQ(referredPerToken[0].second.cumVlm.text(), "2548226.8300000001");
  EXPECT_EQ(referredPerToken[0].second.cumRewardedFeesSinceReferred.text(), "16.413687");
  EXPECT_EQ(referredPerToken[0].second.cumFeesRewardedToReferrer.text(), "0.922274");

  EXPECT_EQ(ref.referrerState.ready->referralStates[2].cumVlm.text(), "100307.16");
  EXPECT_EQ(ref.referrerState.ready->referralStates[2].timeJoined, 1780974799030);
  EXPECT_EQ(ref.referrerState.ready->referralStates[2].user,
            "0x000000000000000000000000000000000000000f");

  ASSERT_EQ(ref.rewardHistory.size(), 3u);
  EXPECT_EQ(ref.rewardHistory[0].earned.text(), "0.24564");
  EXPECT_EQ(ref.rewardHistory[0].vlm.text(), "3541.88913");
  EXPECT_EQ(ref.rewardHistory[0].referralVlm.text(), "0.0");
  EXPECT_EQ(ref.rewardHistory[0].time, 1686181525632);

  ASSERT_EQ(ref.tokenToState.size(), 1u);
  EXPECT_EQ(ref.tokenToState[0].first, 0);
  EXPECT_EQ(ref.tokenToState[0].second.cumVlm.text(), "7049.82");
  EXPECT_EQ(ref.tokenToState[0].second.unclaimedRewards.text(), "1.44870553");
  EXPECT_EQ(ref.tokenToState[0].second.claimedRewards.text(), "1.799226");
  EXPECT_EQ(ref.tokenToState[0].second.builderRewards.text(), "0.0");
}

TEST(HlInfoAccountDecode, ReferralNeedToCreateCode)
{
  const auto r = decodeFixture<info::Referral>("referral_needToCreateCode");
  ASSERT_TRUE(r.ok()) << r.error;
  const auto& ref = r.value;
  EXPECT_FALSE(ref.referredBy.has_value());
  EXPECT_EQ(ref.cumVlm.text(), "3091501265.9299998283");
  EXPECT_FALSE(ref.cumVlm.volume().has_value());
  EXPECT_EQ(ref.unclaimedRewards.text(), "0.0");
  EXPECT_EQ(ref.referrerState.stage, "needToCreateCode");
  EXPECT_FALSE(ref.referrerState.ready.has_value());
  EXPECT_FALSE(ref.referrerState.needToTrade.has_value());
  EXPECT_TRUE(ref.referrerState.raw.text.empty());
  EXPECT_TRUE(ref.rewardHistory.empty());
  ASSERT_EQ(ref.tokenToState.size(), 1u);
  EXPECT_EQ(ref.tokenToState[0].first, 0);
  EXPECT_EQ(ref.tokenToState[0].second.cumVlm.text(), "3091501265.9299998283");
}

// An account that was referred itself. Its referral states have the older
// shape, without nReferrals and the per-token states.
TEST(HlInfoAccountDecode, ReferralDocumented)
{
  const auto r = decodeFixture<info::Referral>("referral_doc");
  ASSERT_TRUE(r.ok()) << r.error;
  const auto& ref = r.value;
  ASSERT_TRUE(ref.referredBy.has_value());
  EXPECT_EQ(ref.referredBy->referrer, "0x0000000000000000000000000000000000000013");
  EXPECT_EQ(ref.referredBy->code, "TESTNET");
  EXPECT_EQ(ref.cumVlm.text(), "149428030.6628420055");
  EXPECT_EQ(ref.unclaimedRewards.text(), "11.047361");
  EXPECT_EQ(ref.claimedRewards.text(), "22.743781");
  EXPECT_EQ(ref.builderRewards.text(), "0.027802");

  EXPECT_EQ(ref.referrerState.stage, "ready");
  ASSERT_TRUE(ref.referrerState.ready.has_value());
  EXPECT_EQ(ref.referrerState.ready->code, "TEST");
  EXPECT_FALSE(ref.referrerState.ready->nReferrals.has_value());
  ASSERT_EQ(ref.referrerState.ready->referralStates.size(), 2u);
  EXPECT_EQ(ref.referrerState.ready->referralStates[0].cumVlm.text(), "960652.017122");
  EXPECT_EQ(ref.referrerState.ready->referralStates[0].user,
            "0x0000000000000000000000000000000000000014");
  EXPECT_FALSE(ref.referrerState.ready->referralStates[0].tokenToState.has_value());
  EXPECT_EQ(ref.referrerState.ready->referralStates[1].timeJoined, 1679423947882);
  EXPECT_EQ(ref.referrerState.ready->referralStates[1].cumFeesRewardedToReferrer.text(),
            "9.762562");

  EXPECT_TRUE(ref.rewardHistory.empty());
  ASSERT_EQ(ref.tokenToState.size(), 1u);
  EXPECT_EQ(ref.tokenToState[0].second.builderRewards.text(), "0.027802");
}

// The account has to trade before it can create a code.
TEST(HlInfoAccountDecode, ReferralNeedToTrade)
{
  const auto r = decodeFixture<info::Referral>("referral_needToTrade_sdk");
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_EQ(r.value.referrerState.stage, "needToTrade");
  ASSERT_TRUE(r.value.referrerState.needToTrade.has_value());
  EXPECT_EQ(r.value.referrerState.needToTrade->required.text(), "10000.0");
  EXPECT_FALSE(r.value.referrerState.ready.has_value());
  EXPECT_TRUE(r.value.referrerState.raw.text.empty());
}

TEST(HlInfoAccountDecode, MaxBuilderFee)
{
  const auto r = decodeFixture<info::MaxBuilderFee>("maxBuilderFee");
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_EQ(r.value, 0);

  const auto approved = hl::parse<info::MaxBuilderFee::Response>("1");
  ASSERT_TRUE(approved.ok()) << approved.error;
  EXPECT_EQ(approved.value, 1);
}

TEST(HlInfoAccountDecode, ApprovedBuilders)
{
  const auto none = decodeFixture<info::ApprovedBuilders>("approvedBuilders");
  ASSERT_TRUE(none.ok()) << none.error;
  EXPECT_TRUE(none.value.empty());

  const auto r = decodeFixture<info::ApprovedBuilders>("approvedBuilders_doc");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.size(), 1u);
  EXPECT_EQ(r.value[0], "0x0000000000000000000000000000000000000017");
}

// An account that is not multi-sig answers null.
TEST(HlInfoAccountDecode, UserToMultiSigSigners)
{
  const auto none = decodeFixture<info::UserToMultiSigSigners>("userToMultiSigSigners");
  ASSERT_TRUE(none.ok()) << none.error;
  EXPECT_FALSE(none.value.has_value());

  const auto r = decodeFixture<info::UserToMultiSigSigners>("userToMultiSigSigners_sdk");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_TRUE(r.value.has_value());
  ASSERT_EQ(r.value->authorizedUsers.size(), 2u);
  EXPECT_EQ(r.value->authorizedUsers[0], "0x0000000000000000000000000000000000000001");
  EXPECT_EQ(r.value->authorizedUsers[1], "0x0000000000000000000000000000000000000005");
  EXPECT_EQ(r.value->threshold, 2);
}

TEST(HlInfoAccountDecode, IsVip)
{
  const auto r = decodeFixture<info::IsVip>("isVip");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_TRUE(r.value.has_value());
  EXPECT_FALSE(*r.value);

  // The answer may be null.
  const auto unknown = hl::parse<info::IsVip::Response>("null");
  ASSERT_TRUE(unknown.ok()) << unknown.error;
  EXPECT_FALSE(unknown.value.has_value());
}

TEST(HlInfoAccountDecode, LegalCheck)
{
  const auto r = decodeFixture<info::LegalCheck>("legalCheck");
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_TRUE(r.value.acceptedTerms);
  EXPECT_TRUE(r.value.userAllowed);
  EXPECT_EQ(r.value.restrictions, "o");
}

// An unknown ledger kind keeps its tag and JSON, and the entries around it
// decode as always.
TEST(HlInfoAccountUnions, UnknownLedgerKindKeepsTagAndJson)
{
  const auto r = hl::parse<info::UserNonFundingLedgerUpdates::Response>(R"([
    {"time": 1700000001000, "hash": "0x01", "delta": {"type": "deposit", "usdc": "10.0"}},
    {"time": 1700000002000, "hash": "0x02",
     "delta": { "type": "someFutureKind", "amount": "1.5", "nested": { "ids": [1, 2] }, "flag": true }},
    {"time": 1700000003000, "hash": "0x03", "delta": {"type": "withdraw", "usdc": "5.0", "nonce": 7, "fee": "1.0"}}
  ])");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.size(), 3u);

  EXPECT_EQ(r.value[0].delta.type, "deposit");
  ASSERT_TRUE(r.value[0].delta.deposit.has_value());
  EXPECT_EQ(r.value[0].delta.deposit->usdc.text(), "10.0");
  EXPECT_TRUE(r.value[0].delta.raw.text.empty());

  const auto& unknown = r.value[1];
  EXPECT_EQ(unknown.time, 1700000002000);
  EXPECT_EQ(unknown.hash, "0x02");
  EXPECT_EQ(unknown.delta.type, "someFutureKind");
  EXPECT_EQ(variantsSet(unknown.delta), 0);
  // The whole delta object, minified, keys in the venue's order.
  EXPECT_EQ(unknown.delta.raw.text,
            R"({"type":"someFutureKind","amount":"1.5","nested":{"ids":[1,2]},"flag":true})");

  EXPECT_EQ(r.value[2].delta.type, "withdraw");
  ASSERT_TRUE(r.value[2].delta.withdraw.has_value());
  EXPECT_EQ(r.value[2].delta.withdraw->nonce, 7);
  EXPECT_TRUE(r.value[2].delta.raw.text.empty());
}

// Tags are matched exactly: a known tag in another case is another tag.
TEST(HlInfoAccountUnions, LedgerTagsAreCaseSensitive)
{
  const auto r = hl::parse<info::UserNonFundingLedgerUpdates::Response>(
      R"([{"time":1,"hash":"0x01","delta":{"type":"Deposit","usdc":"10.0"}}])");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.size(), 1u);
  EXPECT_EQ(r.value[0].delta.type, "Deposit");
  EXPECT_EQ(variantsSet(r.value[0].delta), 0);
  EXPECT_EQ(r.value[0].delta.raw.text, R"({"type":"Deposit","usdc":"10.0"})");
}

TEST(HlInfoAccountUnions, UnknownOrderStatusTagKeepsTagAndJson)
{
  const auto r = hl::parse<info::OrderStatus::Response>(
      R"({ "status": "archived", "archive": { "oid": 625729548640 } })");
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_EQ(r.value.status, "archived");
  EXPECT_FALSE(r.value.order.has_value());
  EXPECT_EQ(r.value.raw.text, R"({"status":"archived","archive":{"oid":625729548640}})");
}

TEST(HlInfoAccountUnions, UnknownUserRoleKeepsTagAndJson)
{
  const auto r = hl::parse<info::UserRole::Response>(
      R"({ "role": "validator", "data": { "signer": "0x0000000000000000000000000000000000000001" } })");
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_EQ(r.value.role, "validator");
  EXPECT_FALSE(r.value.agent.has_value());
  EXPECT_FALSE(r.value.subAccount.has_value());
  EXPECT_EQ(
      r.value.raw.text,
      R"({"role":"validator","data":{"signer":"0x0000000000000000000000000000000000000001"}})");
}

// The unknown stage sits inside a larger answer: everything around it still
// decodes, and raw is the referrerState object alone.
TEST(HlInfoAccountUnions, UnknownReferrerStageKeepsTagAndJson)
{
  const std::string text = mutated("referral_needToCreateCode", R"("stage": "needToCreateCode")",
                                   R"("stage": "suspended", "data": {"until": 1800000000000})");
  const auto r = hl::parse<info::Referral::Response>(text);
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_EQ(r.value.referrerState.stage, "suspended");
  EXPECT_FALSE(r.value.referrerState.ready.has_value());
  EXPECT_FALSE(r.value.referrerState.needToTrade.has_value());
  EXPECT_EQ(r.value.referrerState.raw.text,
            R"({"stage":"suspended","data":{"until":1800000000000}})");
  EXPECT_EQ(r.value.cumVlm.text(), "3091501265.9299998283");
  ASSERT_EQ(r.value.tokenToState.size(), 1u);
}

// A variant without data ignores a "data" or "order" key the venue might add
// next to its tag: the tag is known, so nothing goes to raw.
TEST(HlInfoAccountUnions, KnownTagWithoutDataIgnoresExtraKeys)
{
  const auto role = hl::parse<info::UserRole::Response>(R"({"role":"user","data":{"x":1}})");
  ASSERT_TRUE(role.ok()) << role.error;
  EXPECT_EQ(role.value.role, "user");
  EXPECT_FALSE(role.value.agent.has_value());
  EXPECT_FALSE(role.value.subAccount.has_value());
  EXPECT_TRUE(role.value.raw.text.empty());

  const auto status =
      hl::parse<info::OrderStatus::Response>(R"({"status":"unknownOid","hint":"x"})");
  ASSERT_TRUE(status.ok()) << status.error;
  EXPECT_EQ(status.value.status, "unknownOid");
  EXPECT_FALSE(status.value.order.has_value());
  EXPECT_TRUE(status.value.raw.text.empty());
}

// Unions a field table describes (the variants differ by an optional field
// next to the tag) take an unknown tag as any other text.
TEST(HlInfoAccountUnions, FlatUnionsKeepAnUnknownTag)
{
  const auto leverage = hl::parse<hl::Leverage>(R"({"type":"portfolio","value":7,"extra":"x"})");
  ASSERT_TRUE(leverage.ok()) << leverage.error;
  EXPECT_EQ(leverage.value.type, "portfolio");
  EXPECT_EQ(leverage.value.value, 7);
  EXPECT_FALSE(leverage.value.rawUsd.has_value());

  const auto status = hl::parse<hl::TwapStatus>(R"({"status":"paused"})");
  ASSERT_TRUE(status.ok()) << status.error;
  EXPECT_EQ(status.value.status, "paused");
  EXPECT_FALSE(status.value.description.has_value());

  const auto link = hl::parse<hl::StakingLink>(
      R"({"type":"stakingUser","tradingUser":"0x0000000000000000000000000000000000000001"})");
  ASSERT_TRUE(link.ok()) << link.error;
  EXPECT_EQ(link.value.type, "stakingUser");
  ASSERT_TRUE(link.value.tradingUser.has_value());
  EXPECT_EQ(*link.value.tradingUser, "0x0000000000000000000000000000000000000001");
  EXPECT_FALSE(link.value.stakingUser.has_value());
}

// decode() into a value that held another variant leaves only the new one.
TEST(HlInfoAccountUnions, DecodingIntoAUsedUnionLeavesNothingBehind)
{
  simdjson::dom::parser parser;
  simdjson::dom::element first;
  ASSERT_EQ(parser.parse(std::string{R"({"type":"deposit","usdc":"10.0"})"}).get(first),
            simdjson::SUCCESS);
  hl::LedgerDelta delta;
  std::string err;
  ASSERT_TRUE(hl::decode(first, delta, err)) << err;
  ASSERT_TRUE(delta.deposit.has_value());

  simdjson::dom::parser parser2;
  simdjson::dom::element second;
  ASSERT_EQ(parser2.parse(std::string{R"({"type":"someFutureKind","x":1})"}).get(second),
            simdjson::SUCCESS);
  ASSERT_TRUE(hl::decode(second, delta, err)) << err;
  EXPECT_EQ(delta.type, "someFutureKind");
  EXPECT_EQ(variantsSet(delta), 0);
  EXPECT_FALSE(delta.raw.text.empty());

  simdjson::dom::parser parser3;
  simdjson::dom::element third;
  ASSERT_EQ(parser3.parse(std::string{R"({"type":"withdraw","usdc":"5.0","nonce":7,"fee":"1.0"})"})
                .get(third),
            simdjson::SUCCESS);
  ASSERT_TRUE(hl::decode(third, delta, err)) << err;
  EXPECT_EQ(variantsSet(delta), 1);
  EXPECT_TRUE(delta.raw.text.empty());
}

TEST(HlInfoAccountErrors, ClearinghouseState)
{
  // A required field gone, three levels down and inside an array.
  auto r = hl::parse<info::ClearinghouseState::Response>(
      mutated("clearinghouseState", R"("szi":)", R"("szi_":)"));
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "assetPositions[0].position.szi: missing");
  EXPECT_TRUE(r.value.assetPositions.empty());

  // A decimal sent as a JSON number.
  r = hl::parse<info::ClearinghouseState::Response>(
      mutated("clearinghouseState", R"("withdrawable": "0.0")", R"("withdrawable": 0.0)"));
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "withdrawable: expected decimal string, got number");

  // An integer sent as a string.
  r = hl::parse<info::ClearinghouseState::Response>(
      mutated("clearinghouseState", R"("value": 40)", R"("value": "40")"));
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "assetPositions[0].position.leverage.value: expected integer, got string");

  r = hl::parse<info::ClearinghouseState::Response>(
      mutated("clearinghouseState", R"("time":)", R"("time_":)"));
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "time: missing");
}

TEST(HlInfoAccountErrors, UserFills)
{
  auto r = hl::parse<info::UserFillsByTime::Response>(
      mutated("userFillsByTime", R"("tid": 329004224640060)", R"("tid_": 329004224640060)"));
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "[1].tid: missing");
  EXPECT_TRUE(r.value.empty());

  r = hl::parse<info::UserFillsByTime::Response>(
      mutated("userFillsByTime", R"("px": "44025.0")", R"("px": 44025.0)"));
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "[2].px: expected decimal string, got number");

  // Inside the optional liquidation object the fields are required again.
  r = hl::parse<info::UserFillsByTime::Response>(
      mutated("userFillsByTime", R"("markPx":)", R"("markPx_":)"));
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "[1].liquidation.markPx: missing");

  // An order id is unsigned.
  r = hl::parse<info::UserFillsByTime::Response>(
      mutated("userFillsByTime", R"("oid": 625662947057)", R"("oid": -1)"));
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "[0].oid: integer out of range");

  r = hl::parse<info::UserFillsByTime::Response>(
      mutated("userFillsByTime", R"("crossed": true)", R"("crossed": "true")"));
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "[2].crossed: expected bool, got string");
}

// A known ledger kind is held to its shape. The fields of the variant are in
// the delta object itself, and so is the path.
TEST(HlInfoAccountErrors, LedgerDelta)
{
  auto r = hl::parse<info::UserNonFundingLedgerUpdates::Response>(
      mutated("userNonFundingLedgerUpdates", R"("usdc": "4372.39")", R"("usdc_": "4372.39")"));
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "[0].delta.usdc: missing");
  EXPECT_TRUE(r.value.empty());

  r = hl::parse<info::UserNonFundingLedgerUpdates::Response>(
      mutated("userNonFundingLedgerUpdates", R"("nonce": 1765166955548000)",
              R"("nonce": "1765166955548000")"));
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "[1].delta.nonce: expected integer, got string");

  r = hl::parse<info::UserNonFundingLedgerUpdates::Response>(
      mutated("userNonFundingLedgerUpdates", R"("netWithdrawnUsd": "81528.202916")",
              R"("netWithdrawnUsd": 81528.202916)"));
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "[4].delta.netWithdrawnUsd: expected decimal string, got number");

  // Without the tag there is nothing to choose a variant by, and nothing to
  // keep as an unknown one.
  r = hl::parse<info::UserNonFundingLedgerUpdates::Response>(
      mutated("userNonFundingLedgerUpdates", R"("type": "deposit")", R"("type_": "deposit")"));
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "[0].delta.type: missing");

  r = hl::parse<info::UserNonFundingLedgerUpdates::Response>(
      mutated("userNonFundingLedgerUpdates", R"("type": "deposit")", R"("type": 7)"));
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "[0].delta.type: expected string, got number");

  r = hl::parse<info::UserNonFundingLedgerUpdates::Response>(
      R"([{"time":1,"hash":"0x01","delta":"deposit"}])");
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "[0].delta: expected object, got string");

  // A nested list inside a variant.
  r = hl::parse<info::UserNonFundingLedgerUpdates::Response>(
      mutated("userNonFundingLedgerUpdates_doc", R"("szi": "1.5")", R"("szi": 1.5)"));
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "[2].delta.liquidatedPositions[1].szi: expected decimal string, got number");
}

TEST(HlInfoAccountErrors, OrderStatus)
{
  auto r =
      hl::parse<info::OrderStatus::Response>(mutated("orderStatus", R"("coin":)", R"("coin_":)"));
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "order.order.coin: missing");
  EXPECT_FALSE(r.value.order.has_value());

  r = hl::parse<info::OrderStatus::Response>(
      mutated("orderStatus", R"("status": "filled")", R"("status": 3)"));
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "order.status: expected string, got number");

  r = hl::parse<info::OrderStatus::Response>(
      mutated("orderStatus", R"("limitPx": "47495.0")", R"("limitPx": 47495.0)"));
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "order.order.limitPx: expected decimal string, got number");

  // The tag says there is an order and there is none.
  r = hl::parse<info::OrderStatus::Response>(R"({"status":"order"})");
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "order: missing");

  r = hl::parse<info::OrderStatus::Response>(R"({"order":{}})");
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "status: missing");

  r = hl::parse<info::OrderStatus::Response>(R"({"status":true})");
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "status: expected string, got bool");

  r = hl::parse<info::OrderStatus::Response>("[]");
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "expected object, got array");
}

TEST(HlInfoAccountErrors, UserRole)
{
  auto r = hl::parse<info::UserRole::Response>(R"({"role":"agent"})");
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "data: missing");

  r = hl::parse<info::UserRole::Response>(R"({"role":"agent","data":{}})");
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "data.user: missing");

  r = hl::parse<info::UserRole::Response>(R"({"role":"subAccount","data":{"master":5}})");
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "data.master: expected string, got number");

  r = hl::parse<info::UserRole::Response>(R"({"data":{"user":"0x01"}})");
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "role: missing");

  r = hl::parse<info::UserRole::Response>(R"({"role":null})");
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "role: expected string, got null");
}

TEST(HlInfoAccountErrors, ReferrerState)
{
  auto r =
      hl::parse<info::Referral::Response>(mutated("referral", R"("data": {)", R"("data_": {)"));
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "referrerState.data: missing");

  r = hl::parse<info::Referral::Response>(
      mutated("referral", R"("timeJoined": 1790681474064)", R"("timeJoined": "1790681474064")"));
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error,
            "referrerState.data.referralStates[1].timeJoined: expected integer, got string");

  r = hl::parse<info::Referral::Response>(
      mutated("referral_needToTrade_sdk", R"("required":)", R"("required_":)"));
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "referrerState.data.required: missing");

  r = hl::parse<info::Referral::Response>(
      mutated("referral_needToCreateCode", R"("stage":)", R"("stage_":)"));
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "referrerState.stage: missing");
}

// The venue answers some refusals with plain text.
TEST(HlInfoAccountErrors, NotJson)
{
  const auto r = hl::parse<info::UserDexAbstraction::Response>(
      "Failed to deserialize the JSON body into the target type");
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "not JSON: Failed to deserialize the JSON body into the target type");
  EXPECT_FALSE(r.value);
}

TEST(HlInfoAccountClient, CallPostsTheBodyAndDecodesTheAnswer)
{
  auto transport = std::make_shared<FakeTransport>();
  transport->response = fixture("clearinghouseState");
  hl::InfoClient client{transport, hl::kMainnetApiUrl};

  const info::ClearinghouseState request{.user = kUser, .dex = "xyz"};
  const auto r = client.call(request);

  ASSERT_EQ(transport->posted.size(), 1u);
  const Posted& sent = transport->posted[0];
  EXPECT_EQ(sent.url, "https://api.hyperliquid.xyz/info");
  EXPECT_EQ(
      sent.body,
      R"({"type":"clearinghouseState","user":"0x0000000000000000000000000000000000000001","dex":"xyz"})");
  EXPECT_EQ(sent.body, request.body());
  EXPECT_EQ(headerValue(sent, "Content-Type"), "application/json");

  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_EQ(r.value.marginSummary.accountValue.text(), "24291.501363");
  ASSERT_EQ(r.value.assetPositions.size(), 1u);
  EXPECT_EQ(r.value.assetPositions[0].position.coin, "BTC");
  EXPECT_EQ(r.value.assetPositions[0].position.szi.text(), "5.40549");
  EXPECT_EQ(r.value.time, 1796440367475);
}

// A request whose answer goes through a hand-written decoder, on the testnet
// URL, and the same request again with the other kind of id.
TEST(HlInfoAccountClient, CallDecodesATaggedAnswer)
{
  auto transport = std::make_shared<FakeTransport>();
  transport->response = fixture("orderStatus");
  hl::InfoClient client{transport, hl::kTestnetApiUrl};

  const auto found = client.call(info::OrderStatus{.user = kUser, .oid = uint64_t{625729548640}});
  ASSERT_TRUE(found.ok()) << found.error;
  EXPECT_EQ(found.value.status, "order");
  ASSERT_TRUE(found.value.order.has_value());
  EXPECT_EQ(found.value.order->status, "filled");
  EXPECT_EQ(found.value.order->order.oid, 625729548640u);

  transport->response = fixture("orderStatus_unknownOid");
  const auto unknown = client.call(
      info::OrderStatus{.user = kUser, .oid = std::string{"0x1234567890abcdef1234567890abcdef"}});
  ASSERT_TRUE(unknown.ok()) << unknown.error;
  EXPECT_EQ(unknown.value.status, "unknownOid");
  EXPECT_FALSE(unknown.value.order.has_value());

  ASSERT_EQ(transport->posted.size(), 2u);
  EXPECT_EQ(transport->posted[0].url, "https://api.hyperliquid-testnet.xyz/info");
  EXPECT_EQ(
      transport->posted[0].body,
      R"({"type":"orderStatus","user":"0x0000000000000000000000000000000000000001","oid":625729548640})");
  EXPECT_EQ(headerValue(transport->posted[0], "Content-Type"), "application/json");
  EXPECT_EQ(transport->posted[1].url, "https://api.hyperliquid-testnet.xyz/info");
  EXPECT_EQ(
      transport->posted[1].body,
      R"({"type":"orderStatus","user":"0x0000000000000000000000000000000000000001","oid":"0x1234567890abcdef1234567890abcdef"})");
  EXPECT_EQ(headerValue(transport->posted[1], "Content-Type"), "application/json");
}

// The caller gets the transport's refusal as is, not a decoding error on top.
TEST(HlInfoAccountClient, CallReturnsTheTransportErrorUnchanged)
{
  auto transport = std::make_shared<FakeTransport>();
  transport->error = "HTTP 422: Failed to deserialize the JSON body into the target type";
  transport->response = "true";
  hl::InfoClient client{transport, hl::kMainnetApiUrl};

  const auto r = client.call(info::UserDexAbstraction{.user = kUser});
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "HTTP 422: Failed to deserialize the JSON body into the target type");
  EXPECT_FALSE(r.value);

  ASSERT_EQ(transport->posted.size(), 1u);
  EXPECT_EQ(transport->posted[0].url, "https://api.hyperliquid.xyz/info");
  EXPECT_EQ(transport->posted[0].body,
            R"({"type":"userDexAbstraction","user":"0x0000000000000000000000000000000000000001"})");
}

// An answer that arrives but does not decode is an error that names the
// field, and no half-filled value.
TEST(HlInfoAccountClient, CallReportsAnAnswerThatDoesNotDecode)
{
  auto transport = std::make_shared<FakeTransport>();
  transport->response =
      mutated("userNonFundingLedgerUpdates", R"("usdc": "4372.39")", R"("usdc": 4372.39)");
  hl::InfoClient client{transport, hl::kMainnetApiUrl};

  const auto r =
      client.call(info::UserNonFundingLedgerUpdates{.user = kUser, .startTime = 1764904361353});
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "[0].delta.usdc: expected decimal string, got number");
  EXPECT_TRUE(r.value.empty());

  ASSERT_EQ(transport->posted.size(), 1u);
  EXPECT_EQ(
      transport->posted[0].body,
      R"({"type":"userNonFundingLedgerUpdates","user":"0x0000000000000000000000000000000000000001","startTime":1764904361353})");
}

// send() delivers the same result through a callback.
TEST(HlInfoAccountClient, SendDeliversTheDecodedAnswer)
{
  auto transport = std::make_shared<FakeTransport>();
  transport->response = fixture("userRole_agent_doc");
  hl::InfoClient client{transport, hl::kMainnetApiUrl};

  std::optional<hl::Result<hl::UserRole>> got;
  client.send(info::UserRole{.user = kUser},
              [&got](hl::Result<hl::UserRole> r)
              {
                got = std::move(r);
              });

  ASSERT_TRUE(got.has_value());
  ASSERT_TRUE(got->ok()) << got->error;
  EXPECT_EQ(got->value.role, "agent");
  ASSERT_TRUE(got->value.agent.has_value());
  EXPECT_EQ(got->value.agent->user, "0x0000000000000000000000000000000000000013");

  ASSERT_EQ(transport->posted.size(), 1u);
  EXPECT_EQ(transport->posted[0].url, "https://api.hyperliquid.xyz/info");
  EXPECT_EQ(transport->posted[0].body,
            R"({"type":"userRole","user":"0x0000000000000000000000000000000000000001"})");
}

// Like the exchange client, the info client reports a missing transport and
// a transport failure without a text as errors, through the callback too.
TEST(HlInfoAccountClient, ClientWithoutATransportReportsIt)
{
  hl::InfoClient client{nullptr, hl::kMainnetApiUrl};

  const auto r = client.call(info::UserRole{.user = kUser});
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "no transport");

  int calls = 0;
  std::string error;
  client.send(info::UserRole{.user = kUser},
              [&](hl::Result<hl::UserRole> got)
              {
                ++calls;
                error = got.error;
              });
  EXPECT_EQ(calls, 1);
  EXPECT_EQ(error, "no transport");
}

TEST(HlInfoAccountClient, TransportErrorWithoutATextIsStillAnError)
{
  auto transport = std::make_shared<FakeTransport>();
  transport->failWithoutText = true;
  transport->response = "true";
  hl::InfoClient client{transport, hl::kMainnetApiUrl};

  const auto r = client.call(info::UserDexAbstraction{.user = kUser});
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "request failed");
}
