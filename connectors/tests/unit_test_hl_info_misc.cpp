/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * Info endpoint: portfolio, vaults, staking, borrow/lend and outcome markets.
 *
 * Pinned here: the request bodies byte for byte, the decoding of real venue
 * answers (fixtures/hyperliquid/info/<type>.json), and the edges: unknown
 * variants of the tagged unions, malformed documents, transport failures.
 * _doc.json and _sdk.json fixtures cover variants a real answer did not show;
 * they pin how such an answer decodes, not that the venue sends it.
 */

#include "lrvx-connectors/hyperliquid/hl_info_client.h"
#include "lrvx-connectors/hyperliquid/hl_info_requests_misc.h"
#include "lrvx-connectors/hyperliquid/hl_info_types_misc.h"

#include <lrvx/net/abstract_transport.h>

#include <gtest/gtest.h>

#include <concepts>
#include <cstdint>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

using namespace lrvx;
namespace info = lrvx::hl::info;

namespace
{

template <typename R>
concept HasWeightAndType = requires {
  { R::weight } -> std::convertible_to<int>;
  { R::type } -> std::convertible_to<std::string_view>;
};

template <typename Tuple>
struct AllAreInfoRequests;

template <typename... R>
struct AllAreInfoRequests<std::tuple<R...>>
    : std::bool_constant<((hl::InfoRequest<R> && HasWeightAndType<R>) && ...)>
{
};

static_assert(AllAreInfoRequests<info::MiscRequests>::value);
static_assert(std::tuple_size_v<info::MiscRequests> == 17);

static_assert(hl::InfoRequest<info::Portfolio>);
static_assert(hl::InfoRequest<info::VaultDetails>);
static_assert(hl::InfoRequest<info::UserVaultEquities>);
static_assert(hl::InfoRequest<info::VaultSummaries>);
static_assert(hl::InfoRequest<info::LeadingVaults>);
static_assert(hl::InfoRequest<info::Delegations>);
static_assert(hl::InfoRequest<info::DelegatorSummary>);
static_assert(hl::InfoRequest<info::DelegatorHistory>);
static_assert(hl::InfoRequest<info::DelegatorRewards>);
static_assert(hl::InfoRequest<info::ValidatorSummaries>);
static_assert(hl::InfoRequest<info::BorrowLendUserState>);
static_assert(hl::InfoRequest<info::BorrowLendReserveState>);
static_assert(hl::InfoRequest<info::AllBorrowLendReserveStates>);
static_assert(hl::InfoRequest<info::OutcomeMeta>);
static_assert(hl::InfoRequest<info::OutcomeTemplates>);
static_assert(hl::InfoRequest<info::SettledOutcome>);
static_assert(hl::InfoRequest<info::OutcomeDeployerLimits>);

static_assert(std::same_as<info::Portfolio::Response,
                           std::vector<std::pair<std::string, hl::PortfolioPeriod>>>);
static_assert(std::same_as<info::VaultDetails::Response, std::optional<hl::VaultDetails>>);
static_assert(std::same_as<info::UserVaultEquities::Response, std::vector<hl::UserVaultEquity>>);
static_assert(std::same_as<info::VaultSummaries::Response, std::vector<hl::VaultSummary>>);
static_assert(std::same_as<info::LeadingVaults::Response, std::vector<hl::LeadingVault>>);
static_assert(std::same_as<info::Delegations::Response, std::vector<hl::Delegation>>);
static_assert(std::same_as<info::DelegatorSummary::Response, hl::DelegatorSummary>);
static_assert(
    std::same_as<info::DelegatorHistory::Response, std::vector<hl::DelegatorHistoryEntry>>);
static_assert(std::same_as<info::DelegatorRewards::Response, std::vector<hl::DelegatorReward>>);
static_assert(std::same_as<info::ValidatorSummaries::Response, std::vector<hl::ValidatorSummary>>);
static_assert(std::same_as<info::BorrowLendUserState::Response, hl::BorrowLendUserState>);
static_assert(std::same_as<info::BorrowLendReserveState::Response, hl::BorrowLendReserveState>);
static_assert(std::same_as<info::AllBorrowLendReserveStates::Response,
                           std::vector<std::pair<int64_t, hl::BorrowLendReserveState>>>);
static_assert(std::same_as<info::OutcomeMeta::Response, hl::OutcomeMeta>);
static_assert(std::same_as<info::OutcomeTemplates::Response, std::vector<hl::OutcomeTemplate>>);
static_assert(std::same_as<info::SettledOutcome::Response, std::optional<hl::SettledOutcome>>);
static_assert(std::same_as<info::OutcomeDeployerLimits::Response, hl::OutcomeDeployerLimits>);

// The histories are the pair the JSON layer has a rule for.
static_assert(std::same_as<hl::TimedDecimal, std::pair<int64_t, hl::Decimal>>);

std::string fixture(std::string_view name)
{
  const std::string path =
      std::string(LRVX_CONNECTOR_FIXTURES) + "/hyperliquid/info/" + std::string(name);
  std::ifstream in(path);
  EXPECT_TRUE(in.good()) << "missing fixture " << path;
  std::stringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

// Decodes a fixture into the Response type of request R.
template <hl::InfoRequest R>
hl::Result<typename R::Response> parseFixture(std::string_view name)
{
  return hl::parse<typename R::Response>(fixture(name));
}

template <typename... R>
std::vector<std::string_view> typesOf(const std::tuple<R...>*)
{
  return {R::type...};
}

template <typename... R>
std::vector<int> weightsOf(const std::tuple<R...>*)
{
  return {R::weight...};
}

using DescriptionMap = std::map<std::string, std::string, std::less<>>;

constexpr const char* kUser = "0x0000000000000000000000000000000000000001";
constexpr const char* kHlpVault = "0xdfc24b077bc1425ad1dea75bcb6f8158e10df303";
constexpr const char* kNotJson = "Failed to deserialize the JSON body into the target type";

// Answers every post with the configured response, or with the configured
// error when one is set, on the caller's thread.
class FakeTransport final : public ITransport
{
 public:
  struct Call
  {
    std::string url;
    std::string body;
  };

  void post(std::string_view url, std::string_view body,
            const std::vector<std::pair<std::string_view, std::string_view>>&,
            MoveOnlyFunction<void(std::string_view)> onSuccess,
            MoveOnlyFunction<void(std::string_view)> onError) override
  {
    calls.push_back(Call{std::string{url}, std::string{body}});
    if (!error.empty())
    {
      onError(error);
      return;
    }
    onSuccess(response);
  }

  std::string response;
  std::string error;
  std::vector<Call> calls;
};

TEST(HlInfoMiscRequests, TypeConstantsAreTheWireNames)
{
  const std::vector<std::string_view> expected{"portfolio",
                                               "vaultDetails",
                                               "userVaultEquities",
                                               "vaultSummaries",
                                               "leadingVaults",
                                               "delegations",
                                               "delegatorSummary",
                                               "delegatorHistory",
                                               "delegatorRewards",
                                               "validatorSummaries",
                                               "borrowLendUserState",
                                               "borrowLendReserveState",
                                               "allBorrowLendReserveStates",
                                               "outcomeMeta",
                                               "outcomeTemplates",
                                               "settledOutcome",
                                               "outcomeDeployerLimits"};
  EXPECT_EQ(typesOf(static_cast<const info::MiscRequests*>(nullptr)), expected);
}

TEST(HlInfoMiscRequests, TypeConstantsArePairwiseDistinct)
{
  const auto types = typesOf(static_cast<const info::MiscRequests*>(nullptr));
  ASSERT_EQ(types.size(), 17u);
  const std::set<std::string_view> unique(types.begin(), types.end());
  EXPECT_EQ(unique.size(), types.size());
}

TEST(HlInfoMiscRequests, EveryWeightIsTwenty)
{
  const auto weights = weightsOf(static_cast<const info::MiscRequests*>(nullptr));
  ASSERT_EQ(weights.size(), 17u);
  for (const int w : weights)
  {
    EXPECT_EQ(w, 20);
  }
}

TEST(HlInfoMiscBody, RequestsWithoutParameters)
{
  EXPECT_EQ(info::VaultSummaries{}.body(), R"({"type":"vaultSummaries"})");
  EXPECT_EQ(info::ValidatorSummaries{}.body(), R"({"type":"validatorSummaries"})");
  EXPECT_EQ(info::AllBorrowLendReserveStates{}.body(), R"({"type":"allBorrowLendReserveStates"})");
  EXPECT_EQ(info::OutcomeMeta{}.body(), R"({"type":"outcomeMeta"})");
  EXPECT_EQ(info::OutcomeTemplates{}.body(), R"({"type":"outcomeTemplates"})");
}

TEST(HlInfoMiscBody, RequestsAboutAUser)
{
  EXPECT_EQ(info::Portfolio{.user = kUser}.body(),
            R"({"type":"portfolio","user":"0x0000000000000000000000000000000000000001"})");
  EXPECT_EQ(info::UserVaultEquities{.user = kUser}.body(),
            R"({"type":"userVaultEquities","user":"0x0000000000000000000000000000000000000001"})");
  EXPECT_EQ(info::LeadingVaults{.user = kUser}.body(),
            R"({"type":"leadingVaults","user":"0x0000000000000000000000000000000000000001"})");
  EXPECT_EQ(info::Delegations{.user = kUser}.body(),
            R"({"type":"delegations","user":"0x0000000000000000000000000000000000000001"})");
  EXPECT_EQ(info::DelegatorSummary{.user = kUser}.body(),
            R"({"type":"delegatorSummary","user":"0x0000000000000000000000000000000000000001"})");
  EXPECT_EQ(info::DelegatorHistory{.user = kUser}.body(),
            R"({"type":"delegatorHistory","user":"0x0000000000000000000000000000000000000001"})");
  EXPECT_EQ(info::DelegatorRewards{.user = kUser}.body(),
            R"({"type":"delegatorRewards","user":"0x0000000000000000000000000000000000000001"})");
  EXPECT_EQ(
      info::BorrowLendUserState{.user = kUser}.body(),
      R"({"type":"borrowLendUserState","user":"0x0000000000000000000000000000000000000001"})");
}

TEST(HlInfoMiscBody, VaultDetailsWithoutUser)
{
  EXPECT_EQ(
      info::VaultDetails{.vaultAddress = kHlpVault}.body(),
      R"({"type":"vaultDetails","vaultAddress":"0xdfc24b077bc1425ad1dea75bcb6f8158e10df303"})");
}

TEST(HlInfoMiscBody, VaultDetailsWithUser)
{
  EXPECT_EQ(
      (info::VaultDetails{.vaultAddress = kHlpVault, .user = kUser}.body()),
      R"({"type":"vaultDetails","vaultAddress":"0xdfc24b077bc1425ad1dea75bcb6f8158e10df303","user":"0x0000000000000000000000000000000000000001"})");
}

// The venue accepts either case; the body carries the text it was given.
TEST(HlInfoMiscBody, AddressesPassThroughUnchanged)
{
  EXPECT_EQ(info::Portfolio{.user = "0xDFC24B077bc1425AD1DEA75bCB6f8158E10Df303"}.body(),
            R"({"type":"portfolio","user":"0xDFC24B077bc1425AD1DEA75bCB6f8158E10Df303"})");
  EXPECT_EQ(
      (info::VaultDetails{.vaultAddress = "0xDFC24B077bc1425AD1DEA75bCB6f8158E10Df303",
                          .user = "0xABCDEFabcdef0000000000000000000000000002"}
           .body()),
      R"({"type":"vaultDetails","vaultAddress":"0xDFC24B077bc1425AD1DEA75bCB6f8158E10Df303","user":"0xABCDEFabcdef0000000000000000000000000002"})");
}

TEST(HlInfoMiscBody, NumbersAreJsonNumbers)
{
  EXPECT_EQ(info::BorrowLendReserveState{.token = 0}.body(),
            R"({"type":"borrowLendReserveState","token":0})");
  EXPECT_EQ(info::BorrowLendReserveState{.token = 150}.body(),
            R"({"type":"borrowLendReserveState","token":150})");
  EXPECT_EQ(info::SettledOutcome{.outcome = 1}.body(), R"({"type":"settledOutcome","outcome":1})");
  EXPECT_EQ(info::SettledOutcome{.outcome = 58050}.body(),
            R"({"type":"settledOutcome","outcome":58050})");
}

TEST(HlInfoMiscBody, OutcomeDeployerLimits)
{
  EXPECT_EQ(info::OutcomeDeployerLimits{.venue = "skew"}.body(),
            R"({"type":"outcomeDeployerLimits","venue":"skew"})");
  EXPECT_EQ(info::OutcomeDeployerLimits{.venue = ""}.body(),
            R"({"type":"outcomeDeployerLimits","venue":""})");
}

TEST(HlInfoMiscDecode, Portfolio)
{
  const auto r = parseFixture<info::Portfolio>("portfolio.json");
  ASSERT_TRUE(r.ok()) << r.error;
  const auto& v = r.value;

  ASSERT_EQ(v.size(), 8u);
  EXPECT_EQ(v[0].first, "day");
  EXPECT_EQ(v[1].first, "week");
  EXPECT_EQ(v[2].first, "month");
  EXPECT_EQ(v[3].first, "allTime");
  EXPECT_EQ(v[4].first, "perpDay");
  EXPECT_EQ(v[5].first, "perpWeek");
  EXPECT_EQ(v[6].first, "perpMonth");
  EXPECT_EQ(v[7].first, "perpAllTime");

  const auto& day = v[0].second;
  ASSERT_EQ(day.accountValueHistory.size(), 3u);
  EXPECT_EQ(day.accountValueHistory[0].first, 1796352120069);
  EXPECT_EQ(day.accountValueHistory[0].second.text(), "47.405102");
  EXPECT_EQ(day.accountValueHistory[1].first, 1796354520040);
  EXPECT_EQ(day.accountValueHistory[1].second.text(), "29.038962");
  EXPECT_EQ(day.accountValueHistory[2].first, 1796355720027);
  EXPECT_EQ(day.accountValueHistory[2].second.text(), "34.840018");
  ASSERT_EQ(day.pnlHistory.size(), 3u);
  EXPECT_EQ(day.pnlHistory[0].first, 1796352120069);
  EXPECT_EQ(day.pnlHistory[0].second.text(), "0.0");
  EXPECT_EQ(day.pnlHistory[1].first, 1796354520040);
  EXPECT_EQ(day.pnlHistory[1].second.text(), "-18.36614");
  EXPECT_EQ(day.pnlHistory[2].second.text(), "-12.565084");
  EXPECT_EQ(day.vlm.text(), "5960319.8600000003");

  const auto& allTime = v[3].second;
  ASSERT_EQ(allTime.accountValueHistory.size(), 3u);
  EXPECT_EQ(allTime.accountValueHistory[1].first, 1736985120135);
  EXPECT_EQ(allTime.accountValueHistory[1].second.text(), "91473.013934");
  EXPECT_EQ(allTime.pnlHistory[2].first, 1737588720035);
  EXPECT_EQ(allTime.pnlHistory[2].second.text(), "-44733.88029");
  EXPECT_EQ(allTime.vlm.text(), "3096095108.2399997711");

  // The perp-only periods are the same shape under their own names.
  const auto& perpAllTime = v[7].second;
  ASSERT_EQ(perpAllTime.pnlHistory.size(), 3u);
  EXPECT_EQ(perpAllTime.pnlHistory[1].second.text(), "42394.633934");
  EXPECT_EQ(perpAllTime.vlm.text(), "3096085626.5799999237");
}

TEST(HlInfoMiscDecode, VaultDetails)
{
  const auto r = parseFixture<info::VaultDetails>("vaultDetails.json");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_TRUE(r.value.has_value());
  const auto& v = *r.value;

  EXPECT_EQ(v.name, "Hyperliquidity Provider (HLP)");
  EXPECT_EQ(v.vaultAddress, "0xdfc24b077bc1425ad1dea75bcb6f8158e10df303");
  EXPECT_EQ(v.leader, "0x677d831aef5328190852e24f13c46cac05f984e7");
  EXPECT_EQ(v.description,
            "This community-owned vault provides liquidity to Hyperliquid through multiple market "
            "making strategies, performs liquidations, and accrues platform fees.");
  EXPECT_DOUBLE_EQ(v.apr, 0.08907765118994189);
  EXPECT_FALSE(v.followerState.has_value());
  EXPECT_DOUBLE_EQ(v.leaderFraction, 0.00245946781314878);
  EXPECT_DOUBLE_EQ(v.leaderCommission, 0.0);
  EXPECT_DOUBLE_EQ(v.maxDistributable, 9630979.83864);
  EXPECT_DOUBLE_EQ(v.maxWithdrawable, 0.0);
  EXPECT_FALSE(v.isClosed);
  EXPECT_TRUE(v.allowDeposits);
  EXPECT_FALSE(v.alwaysCloseOnWithdraw);

  // The same type as the answer to a portfolio request.
  ASSERT_EQ(v.portfolio.size(), 3u);
  EXPECT_EQ(v.portfolio[0].first, "day");
  EXPECT_EQ(v.portfolio[1].first, "week");
  EXPECT_EQ(v.portfolio[2].first, "month");
  const auto& week = v.portfolio[1].second;
  ASSERT_EQ(week.accountValueHistory.size(), 3u);
  EXPECT_EQ(week.accountValueHistory[0].first, 1795834382775);
  EXPECT_EQ(week.accountValueHistory[0].second.text(), "151716125.9893240035");
  ASSERT_EQ(week.pnlHistory.size(), 3u);
  EXPECT_EQ(week.pnlHistory[1].first, 1795845277780);
  EXPECT_EQ(week.pnlHistory[1].second.text(), "-951.709004");
  EXPECT_EQ(week.vlm.text(), "0.0");

  ASSERT_EQ(v.followers.size(), 3u);
  const auto& first = v.followers[0];
  EXPECT_EQ(first.user, "0x0000000000000000000000000000000000000001");
  EXPECT_EQ(first.vaultEquity.text(), "317410.675214765");
  EXPECT_EQ(first.pnl.text(), "67410.675213765");
  EXPECT_EQ(first.allTimePnl.text(), "74863.529700765");
  EXPECT_EQ(first.daysFollowing, 713);
  EXPECT_EQ(first.vaultEntryTime, 1734786976034);
  EXPECT_EQ(first.lockupUntil, 1747658825285);

  // The leader's own share is a follower row whose user is not an address.
  const auto& leader = v.followers[2];
  EXPECT_EQ(leader.user, "Leader");
  EXPECT_EQ(leader.vaultEquity.text(), "368469.7721928225");
  EXPECT_EQ(leader.pnl.text(), "279739.6649248225");
  EXPECT_EQ(leader.allTimePnl.text(), "279743.5561168225");
  EXPECT_EQ(leader.daysFollowing, 1310);
  EXPECT_EQ(leader.vaultEntryTime, 1683243596849);
  EXPECT_EQ(leader.lockupUntil, 1687702696528);

  EXPECT_EQ(v.relationship.type, "parent");
  ASSERT_TRUE(v.relationship.data.has_value());
  ASSERT_EQ(v.relationship.data->childAddresses.size(), 3u);
  EXPECT_EQ(v.relationship.data->childAddresses[0], "0x010461c14e146ac35fe42271bdc1134ee31c703a");
  EXPECT_EQ(v.relationship.data->childAddresses[1], "0x2e3d94f0562703b25c83308a05046ddaf9a8dd14");
  EXPECT_EQ(v.relationship.data->childAddresses[2], "0x2ed5c4484ea3ff8b57d5f2fb152a40d9f2b68308");
  EXPECT_TRUE(v.relationship.raw.text.empty());
}

TEST(HlInfoMiscDecode, VaultDetailsWithFollowerStateAndNormalRelationship)
{
  const auto r = parseFixture<info::VaultDetails>("vaultDetails_sdk.json");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_TRUE(r.value.has_value());
  const auto& v = *r.value;

  EXPECT_EQ(v.name, "Hyperliquidity Provider (HLP)");
  ASSERT_TRUE(v.followerState.has_value());
  EXPECT_EQ(v.followerState->user, "0x0000000000000000000000000000000000000001");
  EXPECT_EQ(v.followerState->vaultEquity.text(), "317410.675214765");
  EXPECT_EQ(v.followerState->pnl.text(), "67410.675213765");
  EXPECT_EQ(v.followerState->allTimePnl.text(), "74863.529700765");
  EXPECT_EQ(v.followerState->daysFollowing, 713);
  EXPECT_EQ(v.followerState->vaultEntryTime, 1734786976034);
  EXPECT_EQ(v.followerState->lockupUntil, 1747658825285);

  EXPECT_TRUE(v.followers.empty());
  ASSERT_EQ(v.portfolio.size(), 1u);
  EXPECT_EQ(v.portfolio[0].first, "day");
  ASSERT_EQ(v.portfolio[0].second.accountValueHistory.size(), 1u);
  EXPECT_EQ(v.portfolio[0].second.accountValueHistory[0].second.text(), "158388770.3868460059");

  EXPECT_EQ(v.relationship.type, "normal");
  EXPECT_FALSE(v.relationship.data.has_value());
  EXPECT_TRUE(v.relationship.raw.text.empty());
}

TEST(HlInfoMiscDecode, VaultDetailsOfAnAddressThatIsNotAVaultIsEmpty)
{
  const auto r = hl::parse<info::VaultDetails::Response>("null");
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_FALSE(r.value.has_value());
}

TEST(HlInfoMiscDecode, UserVaultEquities)
{
  const auto r = parseFixture<info::UserVaultEquities>("userVaultEquities.json");
  ASSERT_TRUE(r.ok()) << r.error;
  const auto& v = r.value;

  ASSERT_EQ(v.size(), 3u);
  EXPECT_EQ(v[0].vaultAddress, "0x0000000000000000000000000000000000000003");
  EXPECT_EQ(v[0].equity.text(), "0.000001");
  ASSERT_TRUE(v[0].lockedUntilTimestamp.has_value());
  EXPECT_EQ(*v[0].lockedUntilTimestamp, 1757510114400);
  EXPECT_EQ(v[1].vaultAddress, "0x0000000000000000000000000000000000000004");
  EXPECT_EQ(v[1].equity.text(), "0.000008");
  EXPECT_EQ(*v[1].lockedUntilTimestamp, 1757569290408);
  EXPECT_EQ(v[2].vaultAddress, "0x0000000000000000000000000000000000000005");
  EXPECT_EQ(v[2].equity.text(), "0.000002");
  EXPECT_EQ(*v[2].lockedUntilTimestamp, 1757517149281);
}

// No lockedUntilTimestamp.
TEST(HlInfoMiscDecode, UserVaultEquitiesAsDocumented)
{
  const auto r = parseFixture<info::UserVaultEquities>("userVaultEquities_doc.json");
  ASSERT_TRUE(r.ok()) << r.error;
  const auto& v = r.value;

  ASSERT_EQ(v.size(), 1u);
  EXPECT_EQ(v[0].vaultAddress, "0xdfc24b077bc1425ad1dea75bcb6f8158e10df303");
  EXPECT_EQ(v[0].equity.text(), "742500.082809");
  EXPECT_FALSE(v[0].lockedUntilTimestamp.has_value());
}

TEST(HlInfoMiscDecode, VaultSummariesEmpty)
{
  const auto r = parseFixture<info::VaultSummaries>("vaultSummaries.json");
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_TRUE(r.value.empty());
}

TEST(HlInfoMiscDecode, VaultSummaries)
{
  const auto r = parseFixture<info::VaultSummaries>("vaultSummaries_sdk.json");
  ASSERT_TRUE(r.ok()) << r.error;
  const auto& v = r.value;

  ASSERT_EQ(v.size(), 2u);
  EXPECT_EQ(v[0].name, "Hyperliquidity Provider (HLP)");
  EXPECT_EQ(v[0].vaultAddress, "0xdfc24b077bc1425ad1dea75bcb6f8158e10df303");
  EXPECT_EQ(v[0].leader, "0x677d831aef5328190852e24f13c46cac05f984e7");
  EXPECT_EQ(v[0].tvl.text(), "158388770.386846");
  EXPECT_FALSE(v[0].isClosed);
  EXPECT_EQ(v[0].createTimeMillis, 1677710700131);
  EXPECT_EQ(v[0].relationship.type, "parent");
  ASSERT_TRUE(v[0].relationship.data.has_value());
  ASSERT_EQ(v[0].relationship.data->childAddresses.size(), 2u);
  EXPECT_EQ(v[0].relationship.data->childAddresses[0],
            "0x010461c14e146ac35fe42271bdc1134ee31c703a");
  EXPECT_EQ(v[0].relationship.data->childAddresses[1],
            "0x2e3d94f0562703b25c83308a05046ddaf9a8dd14");
  EXPECT_TRUE(v[0].relationship.raw.text.empty());

  EXPECT_EQ(v[1].name, "Test");
  EXPECT_EQ(v[1].vaultAddress, "0x010461c14e146ac35fe42271bdc1134ee31c703a");
  EXPECT_EQ(v[1].leader, "0x677d831aef5328190852e24f13c46cac05f984e7");
  EXPECT_EQ(v[1].tvl.text(), "0.0");
  EXPECT_TRUE(v[1].isClosed);
  EXPECT_EQ(v[1].createTimeMillis, 1683243596849);
  EXPECT_EQ(v[1].relationship.type, "child");
  EXPECT_FALSE(v[1].relationship.data.has_value());
  EXPECT_TRUE(v[1].relationship.raw.text.empty());
}

TEST(HlInfoMiscDecode, LeadingVaults)
{
  const auto r = parseFixture<info::LeadingVaults>("leadingVaults.json");
  ASSERT_TRUE(r.ok()) << r.error;
  const auto& v = r.value;

  ASSERT_EQ(v.size(), 1u);
  EXPECT_EQ(v[0].address, "0xdfc24b077bc1425ad1dea75bcb6f8158e10df303");
  EXPECT_EQ(v[0].name, "Hyperliquidity Provider (HLP)");
}

TEST(HlInfoMiscDecode, DelegationsEmpty)
{
  const auto r = parseFixture<info::Delegations>("delegations.json");
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_TRUE(r.value.empty());
}

TEST(HlInfoMiscDecode, DelegationsAsDocumented)
{
  const auto r = parseFixture<info::Delegations>("delegations_doc.json");
  ASSERT_TRUE(r.ok()) << r.error;
  const auto& v = r.value;

  ASSERT_EQ(v.size(), 1u);
  EXPECT_EQ(v[0].validator, "0x0000000000000000000000000000000000000006");
  EXPECT_EQ(v[0].amount.text(), "12060.16529862");
  EXPECT_EQ(v[0].lockedUntilTimestamp, 1735466781353);
}

TEST(HlInfoMiscDecode, DelegatorSummary)
{
  const auto r = parseFixture<info::DelegatorSummary>("delegatorSummary.json");
  ASSERT_TRUE(r.ok()) << r.error;
  const auto& v = r.value;

  EXPECT_EQ(v.delegated.text(), "0.0");
  EXPECT_EQ(v.undelegated.text(), "0.0");
  EXPECT_EQ(v.totalPendingWithdrawal.text(), "0.0");
  EXPECT_EQ(v.nPendingWithdrawals, 0);
}

TEST(HlInfoMiscDecode, DelegatorSummaryAsDocumented)
{
  const auto r = parseFixture<info::DelegatorSummary>("delegatorSummary_doc.json");
  ASSERT_TRUE(r.ok()) << r.error;
  const auto& v = r.value;

  EXPECT_EQ(v.delegated.text(), "12060.16529862");
  EXPECT_EQ(v.undelegated.text(), "0.0");
  EXPECT_EQ(v.totalPendingWithdrawal.text(), "0.0");
  EXPECT_EQ(v.nPendingWithdrawals, 0);
}

TEST(HlInfoMiscDecode, DelegatorHistoryEmpty)
{
  const auto r = hl::parse<info::DelegatorHistory::Response>("[]");
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_TRUE(r.value.empty());
}

TEST(HlInfoMiscDecode, DelegatorHistory)
{
  const auto r = parseFixture<info::DelegatorHistory>("delegatorHistory.json");
  ASSERT_TRUE(r.ok()) << r.error;
  const auto& v = r.value;

  ASSERT_EQ(v.size(), 4u);

  // A finalized withdrawal carries the all-zero hash.
  EXPECT_EQ(v[0].time, 1763266429067);
  EXPECT_EQ(v[0].hash, "0x0000000000000000000000000000000000000000000000000000000000000000");
  EXPECT_EQ(v[0].delta.kind, "withdrawal");
  ASSERT_TRUE(v[0].delta.withdrawal.has_value());
  EXPECT_EQ(v[0].delta.withdrawal->amount.text(), "0.00120204");
  EXPECT_EQ(v[0].delta.withdrawal->phase, "finalized");
  EXPECT_FALSE(v[0].delta.delegate.has_value());
  EXPECT_FALSE(v[0].delta.cDeposit.has_value());
  EXPECT_TRUE(v[0].delta.raw.text.empty());

  EXPECT_EQ(v[1].time, 1762661629014);
  EXPECT_EQ(v[1].hash, "0x1111111111111111111111111111111111111111111111111111111111111111");
  EXPECT_EQ(v[1].delta.kind, "withdrawal");
  ASSERT_TRUE(v[1].delta.withdrawal.has_value());
  EXPECT_EQ(v[1].delta.withdrawal->amount.text(), "0.00120204");
  EXPECT_EQ(v[1].delta.withdrawal->phase, "initiated");
  EXPECT_TRUE(v[1].delta.raw.text.empty());

  EXPECT_EQ(v[2].time, 1762345682036);
  EXPECT_EQ(v[2].hash, "0x2222222222222222222222222222222222222222222222222222222222222222");
  EXPECT_EQ(v[2].delta.kind, "cDeposit");
  ASSERT_TRUE(v[2].delta.cDeposit.has_value());
  EXPECT_EQ(v[2].delta.cDeposit->amount.text(), "0.00120204");
  EXPECT_FALSE(v[2].delta.delegate.has_value());
  EXPECT_FALSE(v[2].delta.withdrawal.has_value());
  EXPECT_TRUE(v[2].delta.raw.text.empty());

  EXPECT_EQ(v[3].time, 1758800923172);
  EXPECT_EQ(v[3].hash, "0x3333333333333333333333333333333333333333333333333333333333333333");
  EXPECT_EQ(v[3].delta.kind, "delegate");
  ASSERT_TRUE(v[3].delta.delegate.has_value());
  EXPECT_EQ(v[3].delta.delegate->validator, "0x0000000000000000000000000000000000000007");
  EXPECT_EQ(v[3].delta.delegate->amount.text(), "19.38453684");
  EXPECT_TRUE(v[3].delta.delegate->isUndelegate);
  EXPECT_FALSE(v[3].delta.cDeposit.has_value());
  EXPECT_FALSE(v[3].delta.withdrawal.has_value());
  EXPECT_TRUE(v[3].delta.raw.text.empty());
}

// A delegation, not an undelegation.
TEST(HlInfoMiscDecode, DelegatorHistoryDelegateAsDocumented)
{
  const auto r = hl::parse<info::DelegatorHistory::Response>(
      R"([{"time":1735380381353,"hash":"0x4444444444444444444444444444444444444444444444444444444444444444","delta":{"delegate":{"validator":"0x0000000000000000000000000000000000000006","amount":"10000.0","isUndelegate":false}}}])");
  ASSERT_TRUE(r.ok()) << r.error;
  const auto& v = r.value;

  ASSERT_EQ(v.size(), 1u);
  EXPECT_EQ(v[0].time, 1735380381353);
  EXPECT_EQ(v[0].hash, "0x4444444444444444444444444444444444444444444444444444444444444444");
  EXPECT_EQ(v[0].delta.kind, "delegate");
  ASSERT_TRUE(v[0].delta.delegate.has_value());
  EXPECT_EQ(v[0].delta.delegate->validator, "0x0000000000000000000000000000000000000006");
  EXPECT_EQ(v[0].delta.delegate->amount.text(), "10000.0");
  EXPECT_FALSE(v[0].delta.delegate->isUndelegate);
}

TEST(HlInfoMiscDecode, DelegatorRewards)
{
  const auto r = parseFixture<info::DelegatorRewards>("delegatorRewards.json");
  ASSERT_TRUE(r.ok()) << r.error;
  const auto& v = r.value;

  ASSERT_EQ(v.size(), 3u);
  EXPECT_EQ(v[0].time, 1758758400226);
  EXPECT_EQ(v[0].source, "delegation");
  EXPECT_EQ(v[0].totalAmount.text(), "0.00116432");
  EXPECT_EQ(v[1].time, 1758672000067);
  EXPECT_EQ(v[1].source, "delegation");
  EXPECT_EQ(v[1].totalAmount.text(), "0.0011646");
  EXPECT_EQ(v[2].time, 1758585600047);
  EXPECT_EQ(v[2].totalAmount.text(), "0.00116204");
}

// The second source of rewards: a validator's commission.
TEST(HlInfoMiscDecode, DelegatorRewardsAsDocumented)
{
  const auto r = parseFixture<info::DelegatorRewards>("delegatorRewards_doc.json");
  ASSERT_TRUE(r.ok()) << r.error;
  const auto& v = r.value;

  ASSERT_EQ(v.size(), 2u);
  EXPECT_EQ(v[0].time, 1736726400073);
  EXPECT_EQ(v[0].source, "delegation");
  EXPECT_EQ(v[0].totalAmount.text(), "0.73117184");
  EXPECT_EQ(v[1].time, 1736726400073);
  EXPECT_EQ(v[1].source, "commission");
  EXPECT_EQ(v[1].totalAmount.text(), "130.76445876");
}

TEST(HlInfoMiscDecode, ValidatorSummaries)
{
  const auto r = parseFixture<info::ValidatorSummaries>("validatorSummaries.json");
  ASSERT_TRUE(r.ok()) << r.error;
  const auto& v = r.value;

  ASSERT_EQ(v.size(), 3u);

  // An active validator: never jailed, so nothing to wait for.
  EXPECT_EQ(v[0].validator, "0x0000000000000000000000000000000000000008");
  EXPECT_EQ(v[0].signer, "0x0000000000000000000000000000000000000009");
  EXPECT_EQ(v[0].name, "B-Harvest");
  EXPECT_EQ(v[0].description,
            "Provides secure validation services for dPoS networks(https://bharvest.io)");
  EXPECT_EQ(v[0].nRecentBlocks, 1);
  EXPECT_EQ(v[0].stake, 514272942741192);
  EXPECT_FALSE(v[0].isJailed);
  EXPECT_FALSE(v[0].unjailableAfter.has_value());
  EXPECT_TRUE(v[0].isActive);
  EXPECT_EQ(v[0].commission.text(), "0.05");
  ASSERT_EQ(v[0].stats.size(), 3u);
  EXPECT_EQ(v[0].stats[0].first, "day");
  EXPECT_EQ(v[0].stats[0].second.uptimeFraction.text(), "1.0");
  EXPECT_EQ(v[0].stats[0].second.predictedApr.text(), "0.0213249154");
  EXPECT_EQ(v[0].stats[0].second.nSamples, 1440);
  EXPECT_EQ(v[0].stats[1].first, "week");
  EXPECT_EQ(v[0].stats[1].second.uptimeFraction.text(), "1.0");
  EXPECT_EQ(v[0].stats[1].second.predictedApr.text(), "0.0213249154");
  EXPECT_EQ(v[0].stats[1].second.nSamples, 10080);
  EXPECT_EQ(v[0].stats[2].first, "month");
  EXPECT_EQ(v[0].stats[2].second.nSamples, 43200);

  // A jailed one: unjailableAfter is a number, here zero.
  EXPECT_EQ(v[1].validator, "0x000000000000000000000000000000000000000a");
  EXPECT_EQ(v[1].signer, "0x000000000000000000000000000000000000000a");
  EXPECT_EQ(v[1].name, "HyperCN X hlscan");
  EXPECT_EQ(v[1].description, "CN community Explorer & RPC");
  EXPECT_EQ(v[1].nRecentBlocks, 0);
  EXPECT_EQ(v[1].stake, 10300000000);
  EXPECT_TRUE(v[1].isJailed);
  ASSERT_TRUE(v[1].unjailableAfter.has_value());
  EXPECT_EQ(*v[1].unjailableAfter, 0);
  EXPECT_FALSE(v[1].isActive);
  EXPECT_EQ(v[1].commission.text(), "0.01");
  ASSERT_EQ(v[1].stats.size(), 3u);
  EXPECT_EQ(v[1].stats[0].second.uptimeFraction.text(), "0.0");
  EXPECT_EQ(v[1].stats[0].second.predictedApr.text(), "0.0");

  // Neither jailed nor active.
  EXPECT_EQ(v[2].name, "Meria");
  EXPECT_EQ(v[2].stake, 127559751782);
  EXPECT_FALSE(v[2].isJailed);
  EXPECT_FALSE(v[2].unjailableAfter.has_value());
  EXPECT_FALSE(v[2].isActive);
  EXPECT_EQ(v[2].commission.text(), "0.029");
}

TEST(HlInfoMiscDecode, BorrowLendUserStateEmpty)
{
  const auto r = parseFixture<info::BorrowLendUserState>("borrowLendUserState.json");
  ASSERT_TRUE(r.ok()) << r.error;
  const auto& v = r.value;

  EXPECT_TRUE(v.tokenToState.empty());
  EXPECT_EQ(v.health, "healthy");
  EXPECT_FALSE(v.healthFactor.has_value());
}

TEST(HlInfoMiscDecode, BorrowLendUserStateAsDocumented)
{
  const auto r = parseFixture<info::BorrowLendUserState>("borrowLendUserState_doc.json");
  ASSERT_TRUE(r.ok()) << r.error;
  const auto& v = r.value;

  ASSERT_EQ(v.tokenToState.size(), 2u);
  EXPECT_EQ(v.tokenToState[0].first, 0);
  EXPECT_EQ(v.tokenToState[0].second.borrow.basis.text(), "0.0");
  EXPECT_EQ(v.tokenToState[0].second.borrow.value.text(), "0.0");
  EXPECT_EQ(v.tokenToState[0].second.supply.basis.text(), "44.69295862");
  EXPECT_EQ(v.tokenToState[0].second.supply.value.text(), "44.69692314");
  EXPECT_EQ(v.tokenToState[1].first, 1105);
  EXPECT_EQ(v.tokenToState[1].second.borrow.basis.text(), "0.0");
  EXPECT_EQ(v.tokenToState[1].second.supply.value.text(), "0.0");
  EXPECT_EQ(v.health, "healthy");
  EXPECT_FALSE(v.healthFactor.has_value());
}

TEST(HlInfoMiscDecode, BorrowLendUserStateWithHealthFactor)
{
  const auto r = hl::parse<info::BorrowLendUserState::Response>(
      R"({"tokenToState":[[0,{"borrow":{"basis":"100.0","value":"100.5"},"supply":{"basis":"0.0","value":"0.0"}}]],"health":"atRisk","healthFactor":"1.0421"})");
  ASSERT_TRUE(r.ok()) << r.error;
  const auto& v = r.value;

  ASSERT_EQ(v.tokenToState.size(), 1u);
  EXPECT_EQ(v.tokenToState[0].second.borrow.basis.text(), "100.0");
  EXPECT_EQ(v.tokenToState[0].second.borrow.value.text(), "100.5");
  EXPECT_EQ(v.health, "atRisk");
  ASSERT_TRUE(v.healthFactor.has_value());
  EXPECT_EQ(v.healthFactor->text(), "1.0421");
}

TEST(HlInfoMiscDecode, BorrowLendReserveState)
{
  const auto r = parseFixture<info::BorrowLendReserveState>("borrowLendReserveState.json");
  ASSERT_TRUE(r.ok()) << r.error;
  const auto& v = r.value;

  EXPECT_EQ(v.borrowYearlyRate.text(), "0.05");
  EXPECT_EQ(v.supplyYearlyRate.text(), "0.0255194062");
  EXPECT_EQ(v.balance.text(), "262547662.5461539924");
  EXPECT_EQ(v.utilization.text(), "0.5670979145");
  EXPECT_EQ(v.oraclePx.text(), "1.0");
  EXPECT_EQ(v.ltv.text(), "0.0");
  EXPECT_EQ(v.totalSupplied.text(), "606482459.5524314642");
  EXPECT_EQ(v.totalBorrowed.text(), "343934937.9864796996");
}

TEST(HlInfoMiscDecode, AllBorrowLendReserveStates)
{
  const auto r = parseFixture<info::AllBorrowLendReserveStates>("allBorrowLendReserveStates.json");
  ASSERT_TRUE(r.ok()) << r.error;
  const auto& v = r.value;

  ASSERT_EQ(v.size(), 3u);
  EXPECT_EQ(v[0].first, 0);
  EXPECT_EQ(v[0].second.borrowYearlyRate.text(), "0.05");
  EXPECT_EQ(v[0].second.supplyYearlyRate.text(), "0.0255177621");
  EXPECT_EQ(v[0].second.balance.text(), "262569842.8641481698");
  EXPECT_EQ(v[0].second.utilization.text(), "0.567061379");
  EXPECT_EQ(v[0].second.oraclePx.text(), "1.0");
  EXPECT_EQ(v[0].second.ltv.text(), "0.0");
  EXPECT_EQ(v[0].second.totalSupplied.text(), "606482510.7810761929");
  EXPECT_EQ(v[0].second.totalBorrowed.text(), "343912808.8971565366");

  EXPECT_EQ(v[1].first, 150);
  EXPECT_EQ(v[1].second.supplyYearlyRate.text(), "0.0");
  EXPECT_EQ(v[1].second.balance.text(), "15626439.2853581104");
  EXPECT_EQ(v[1].second.oraclePx.text(), "58.278619");
  EXPECT_EQ(v[1].second.ltv.text(), "0.65");
  EXPECT_EQ(v[1].second.totalBorrowed.text(), "0.0");

  EXPECT_EQ(v[2].first, 197);
  EXPECT_EQ(v[2].second.oraclePx.text(), "43978.211");
  EXPECT_EQ(v[2].second.ltv.text(), "0.5");
  EXPECT_EQ(v[2].second.totalSupplied.text(), "3815.7574645383");
}

TEST(HlInfoMiscDecode, OutcomeMeta)
{
  const auto r = parseFixture<info::OutcomeMeta>("outcomeMeta.json");
  ASSERT_TRUE(r.ok()) << r.error;
  const auto& v = r.value;

  ASSERT_EQ(v.outcomes.size(), 3u);

  // A recurring outcome: no venue, no deployer fee scale.
  const auto& recurring = v.outcomes[0];
  EXPECT_EQ(recurring.outcome, 58044);
  EXPECT_EQ(recurring.name, "Recurring");
  EXPECT_EQ(recurring.description,
            "class:priceBinary|underlying:BTC|expiry:20261205-0600|targetPrice:51504|period:1d");
  ASSERT_EQ(recurring.sideSpecs.size(), 2u);
  EXPECT_EQ(recurring.sideSpecs[0].name, "Yes");
  EXPECT_FALSE(recurring.sideSpecs[0].token.has_value());
  EXPECT_EQ(recurring.sideSpecs[1].name, "No");
  ASSERT_TRUE(recurring.quoteToken.has_value());
  EXPECT_EQ(*recurring.quoteToken, "USDC");
  EXPECT_FALSE(recurring.venue.has_value());
  EXPECT_FALSE(recurring.deployerFeeScale.has_value());
  EXPECT_FALSE(recurring.deployer.has_value());

  // Deployed from a template: a venue and a fee scale.
  const auto& templated = v.outcomes[1];
  EXPECT_EQ(templated.outcome, 55676);
  EXPECT_EQ(templated.name, "template:sportsContestParticipant2");
  EXPECT_EQ(templated.description, "participant:Bournemouth AFC");
  ASSERT_EQ(templated.sideSpecs.size(), 2u);
  EXPECT_EQ(templated.sideSpecs[0].name, "Yes");
  EXPECT_EQ(templated.sideSpecs[1].name, "No");
  EXPECT_EQ(*templated.quoteToken, "USDC");
  ASSERT_TRUE(templated.venue.has_value());
  EXPECT_EQ(*templated.venue, "out");
  ASSERT_TRUE(templated.deployerFeeScale.has_value());
  EXPECT_EQ(templated.deployerFeeScale->text(), "1.0");

  // A venue without a fee scale.
  const auto& noFeeScale = v.outcomes[2];
  EXPECT_EQ(noFeeScale.outcome, 59236);
  EXPECT_EQ(noFeeScale.name, "template:binaryPrice");
  EXPECT_EQ(noFeeScale.description,
            "perp:xyz:CL|priceDescription:the Hyperliquid xyz:CL perp 15-minute candle close "
            "reference|seconds:1|threshold:82.5|time:20261205-0315");
  EXPECT_EQ(noFeeScale.sideSpecs[0].name, "template:Yes");
  EXPECT_EQ(noFeeScale.sideSpecs[1].name, "template:No");
  EXPECT_EQ(*noFeeScale.venue, "fox");
  EXPECT_FALSE(noFeeScale.deployerFeeScale.has_value());

  ASSERT_TRUE(v.questions.has_value());
  ASSERT_EQ(v.questions->size(), 2u);
  const auto& bucket = (*v.questions)[0];
  EXPECT_EQ(bucket.question, 778);
  EXPECT_EQ(bucket.name, "Recurring");
  EXPECT_EQ(bucket.description,
            "class:priceBucket|underlying:BTC|expiry:20261205-0600|priceThresholds:50473,52534|"
            "period:1d");
  EXPECT_EQ(bucket.fallbackOutcome, 58049);
  ASSERT_EQ(bucket.namedOutcomes.size(), 3u);
  EXPECT_EQ(bucket.namedOutcomes[0], 58050);
  EXPECT_EQ(bucket.namedOutcomes[1], 58051);
  EXPECT_EQ(bucket.namedOutcomes[2], 58052);
  EXPECT_TRUE(bucket.settledNamedOutcomes.empty());

  const auto& contest = (*v.questions)[1];
  EXPECT_EQ(contest.question, 761);
  EXPECT_EQ(contest.name, "template:sportsContestResult");
  EXPECT_EQ(contest.fallbackOutcome, 55675);
  ASSERT_EQ(contest.namedOutcomes.size(), 3u);
  EXPECT_EQ(contest.namedOutcomes[0], 55676);
  EXPECT_EQ(contest.namedOutcomes[2], 55678);

  ASSERT_TRUE(v.deployers.has_value());
  ASSERT_EQ(v.deployers->size(), 2u);
  const auto& skew = (*v.deployers)[0];
  EXPECT_EQ(skew.deployer, "0x000000000000000000000000000000000000000d");
  EXPECT_EQ(skew.venue, "skew");
  ASSERT_EQ(skew.subDeployers.size(), 3u);
  EXPECT_EQ(skew.subDeployers[0].first.name(), "registerAndAssociateNamedOutcomeFromTemplate");
  ASSERT_EQ(skew.subDeployers[0].second.size(), 1u);
  EXPECT_EQ(skew.subDeployers[0].second[0], "0x000000000000000000000000000000000000000e");
  EXPECT_EQ(skew.subDeployers[1].first.name(), "registerQuestionFromTemplate");
  EXPECT_EQ(skew.subDeployers[2].first.name(), "registerStandaloneOutcomeFromTemplate");

  const auto& out = (*v.deployers)[1];
  EXPECT_EQ(out.deployer, "0x000000000000000000000000000000000000000f");
  EXPECT_EQ(out.venue, "out");
  ASSERT_EQ(out.subDeployers.size(), 3u);
  ASSERT_EQ(out.subDeployers[1].second.size(), 3u);
  EXPECT_EQ(out.subDeployers[1].second[0], "0x0000000000000000000000000000000000000010");
  EXPECT_EQ(out.subDeployers[1].second[1], "0x0000000000000000000000000000000000000011");
  EXPECT_EQ(out.subDeployers[1].second[2], "0x0000000000000000000000000000000000000012");

  ASSERT_TRUE(v.feeScale.has_value());
  EXPECT_EQ(v.feeScale->text(), "1.0");
}

// A sub-deployer grant is a string or, like a perp dex's HIP-3* grants, a
// value of another form kept as sent.
TEST(HlInfoMiscDecode, OutcomeDeployerGrantsOfAnyFormDecode)
{
  const auto r = parseFixture<info::OutcomeMeta>("outcomeMeta_object_subdeployer.json");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_TRUE(r.value.deployers.has_value());
  ASSERT_EQ(r.value.deployers->size(), 1u);
  const auto& subs = (*r.value.deployers)[0].subDeployers;
  ASSERT_EQ(subs.size(), 3u);

  EXPECT_EQ(subs[0].first.name(), "registerQuestionFromTemplate");
  EXPECT_EQ(subs[0].second,
            (std::vector<std::string>{"0x000000000000000000000000000000000000000e"}));

  const auto* object = std::get_if<hl::Json>(&subs[1].first.value);
  ASSERT_NE(object, nullptr);
  EXPECT_EQ(object->text, R"({"hip3Star":"registerQuestionFromTemplate"})");
  EXPECT_EQ(subs[1].first.name(), "");
  EXPECT_EQ(subs[1].second,
            (std::vector<std::string>{"0x000000000000000000000000000000000000000e",
                                      "0x0000000000000000000000000000000000000010"}));

  const auto* number = std::get_if<hl::Json>(&subs[2].first.value);
  ASSERT_NE(number, nullptr);
  EXPECT_EQ(number->text, "7");
  EXPECT_TRUE(subs[2].second.empty());
}

// Outcomes only, and an outcome without a quote token.
TEST(HlInfoMiscDecode, OutcomeMetaAsDocumented)
{
  const auto r = parseFixture<info::OutcomeMeta>("outcomeMeta_doc.json");
  ASSERT_TRUE(r.ok()) << r.error;
  const auto& v = r.value;

  ASSERT_EQ(v.outcomes.size(), 1u);
  EXPECT_EQ(v.outcomes[0].outcome, 123);
  EXPECT_EQ(v.outcomes[0].name, "Recurring");
  EXPECT_EQ(v.outcomes[0].description,
            "class:priceBinary|underlying:HYPE|expiry:20260310-1100|targetPrice:34.5|period:3m");
  ASSERT_EQ(v.outcomes[0].sideSpecs.size(), 2u);
  EXPECT_EQ(v.outcomes[0].sideSpecs[0].name, "Yes");
  EXPECT_EQ(v.outcomes[0].sideSpecs[1].name, "No");
  EXPECT_FALSE(v.outcomes[0].quoteToken.has_value());
  EXPECT_FALSE(v.outcomes[0].venue.has_value());
  EXPECT_FALSE(v.questions.has_value());
  EXPECT_FALSE(v.deployers.has_value());
  EXPECT_FALSE(v.feeScale.has_value());
}

TEST(HlInfoMiscDecode, OutcomeTemplates)
{
  const auto r = parseFixture<info::OutcomeTemplates>("outcomeTemplates.json");
  ASSERT_TRUE(r.ok()) << r.error;
  const auto& v = r.value;

  ASSERT_EQ(v.size(), 3u);

  EXPECT_EQ(v[0].id, "binaryPrice");
  EXPECT_EQ(v[0].role.kind, "standaloneOutcome");
  ASSERT_TRUE(v[0].role.standaloneOutcome.has_value());
  ASSERT_EQ(v[0].role.standaloneOutcome->sideNames.size(), 2u);
  EXPECT_EQ(v[0].role.standaloneOutcome->sideNames[0], "Yes");
  EXPECT_EQ(v[0].role.standaloneOutcome->sideNames[1], "No");
  EXPECT_FALSE(v[0].role.questionOutcome.has_value());
  EXPECT_TRUE(v[0].role.raw.text.empty());
  EXPECT_EQ(v[0].name, "{perp} above {threshold} at {time}?");
  EXPECT_EQ(v[0].description,
            "The market resolves to Yes if the {perp} price is above {threshold} at {time}, and "
            "otherwise resolves to No. Settlement is according to the {seconds}-second TWAP of "
            "{priceDescription} price ending at {time}. If {perp} is delisted before this market "
            "settles, settlement is instead according to the {perp} settlement price at "
            "delisting. metadata=category:price|subCategory:N/A|semanticRestriction:This market "
            "must refer to the price of a Hyperliquid perp.");
  ASSERT_EQ(v[0].keywords.size(), 5u);
  EXPECT_EQ(v[0].keywords[0].first, "perp");
  EXPECT_EQ(v[0].keywords[0].second, "hlPerp");
  EXPECT_EQ(v[0].keywords[1].first, "priceDescription");
  EXPECT_EQ(v[0].keywords[1].second, "string");
  EXPECT_EQ(v[0].keywords[2].first, "seconds");
  EXPECT_EQ(v[0].keywords[2].second, "uInt");
  EXPECT_EQ(v[0].keywords[3].first, "threshold");
  EXPECT_EQ(v[0].keywords[3].second, "uDecimal");
  EXPECT_EQ(v[0].keywords[4].first, "time");
  EXPECT_EQ(v[0].keywords[4].second, "dateTime");

  // The role that is a bare string.
  EXPECT_EQ(v[1].id, "policyRateDecision");
  EXPECT_EQ(v[1].role.kind, "question");
  EXPECT_FALSE(v[1].role.standaloneOutcome.has_value());
  EXPECT_FALSE(v[1].role.questionOutcome.has_value());
  EXPECT_TRUE(v[1].role.raw.text.empty());
  EXPECT_EQ(v[1].name, "{institution} {decisionLabel} rate decision");
  ASSERT_EQ(v[1].keywords.size(), 6u);
  EXPECT_EQ(v[1].keywords[0].first, "decisionDeadline");
  EXPECT_EQ(v[1].keywords[0].second, "dateTime");
  EXPECT_EQ(v[1].keywords[5].first, "scheduledDecision");
  EXPECT_EQ(v[1].keywords[5].second, "dateTime");

  EXPECT_EQ(v[2].id, "policyRateDecrease");
  EXPECT_EQ(v[2].role.kind, "questionOutcome");
  ASSERT_TRUE(v[2].role.questionOutcome.has_value());
  EXPECT_EQ(v[2].role.questionOutcome->parent, "policyRateDecision");
  EXPECT_FALSE(v[2].role.standaloneOutcome.has_value());
  EXPECT_TRUE(v[2].role.raw.text.empty());
  EXPECT_EQ(v[2].name, "Decrease");
  EXPECT_EQ(v[2].description,
            "This outcome resolves to Yes if the Decision Value is lower than the Prior Value "
            "under the parent question's rules.");
  EXPECT_TRUE(v[2].keywords.empty());
}

TEST(HlInfoMiscDecode, SettledOutcome)
{
  const auto r = parseFixture<info::SettledOutcome>("settledOutcome.json");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_TRUE(r.value.has_value());
  const auto& v = *r.value;

  EXPECT_EQ(v.spec.outcome, 1);
  EXPECT_EQ(v.spec.name, "Recurring");
  EXPECT_EQ(v.spec.description,
            "class:priceBinary|underlying:BTC|expiry:20260504-0600|targetPrice:78213|period:1d");
  ASSERT_EQ(v.spec.sideSpecs.size(), 2u);
  EXPECT_EQ(v.spec.sideSpecs[0].name, "Yes");
  EXPECT_EQ(v.spec.sideSpecs[1].name, "No");
  ASSERT_TRUE(v.spec.quoteToken.has_value());
  EXPECT_EQ(*v.spec.quoteToken, "USDH");
  EXPECT_FALSE(v.spec.venue.has_value());
  EXPECT_EQ(v.settleFraction.text(), "1.0");
  EXPECT_EQ(v.details, "price:79980");
  EXPECT_FALSE(v.question.has_value());
}

TEST(HlInfoMiscDecode, SettledOutcomeOfAQuestion)
{
  const auto r = parseFixture<info::SettledOutcome>("settledOutcome_sdk.json");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_TRUE(r.value.has_value());
  const auto& v = *r.value;

  EXPECT_EQ(v.spec.outcome, 58050);
  EXPECT_EQ(v.spec.name, "Recurring Named Outcome");
  EXPECT_EQ(v.spec.description, "index:0");
  ASSERT_EQ(v.spec.sideSpecs.size(), 2u);
  EXPECT_EQ(v.spec.sideSpecs[0].name, "Yes");
  ASSERT_TRUE(v.spec.sideSpecs[0].token.has_value());
  EXPECT_EQ(*v.spec.sideSpecs[0].token, 580500);
  EXPECT_EQ(v.spec.sideSpecs[1].name, "No");
  EXPECT_EQ(*v.spec.sideSpecs[1].token, 580501);
  EXPECT_EQ(*v.spec.quoteToken, "USDC");
  ASSERT_TRUE(v.spec.deployer.has_value());
  EXPECT_EQ(*v.spec.deployer, "0x000000000000000000000000000000000000000d");
  EXPECT_EQ(v.settleFraction.text(), "0.0");
  EXPECT_EQ(v.details, "price:52100");

  ASSERT_TRUE(v.question.has_value());
  EXPECT_EQ(v.question->question.kind, "settled");
  ASSERT_TRUE(v.question->question.settled.has_value());
  EXPECT_EQ(*v.question->question.settled, 778);
  EXPECT_FALSE(v.question->question.active.has_value());
  EXPECT_TRUE(v.question->question.raw.text.empty());
  EXPECT_EQ(v.question->name, "Recurring");
  EXPECT_EQ(v.question->description,
            "class:priceBucket|underlying:BTC|expiry:20261205-0600|priceThresholds:50473,52534|"
            "period:1d");
}

TEST(HlInfoMiscDecode, SettledOutcomeOfAnOutcomeThatHasNotSettledIsEmpty)
{
  const auto r = hl::parse<info::SettledOutcome::Response>("null");
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_FALSE(r.value.has_value());
}

TEST(HlInfoMiscDecode, OutcomeDeployerLimitsAsDocumented)
{
  const auto r = parseFixture<info::OutcomeDeployerLimits>("outcomeDeployerLimits_doc.json");
  ASSERT_TRUE(r.ok()) << r.error;
  const auto& v = r.value;

  EXPECT_EQ(v.nDailyOutcomesRemaining, 50);
  EXPECT_EQ(v.nActiveOutcomesRemaining, 14);
}

// The venue can answer HTTP 500 with the body `null`. Should that body reach
// the decoder, it is an error, not an empty value.
TEST(HlInfoMiscDecode, OutcomeDeployerLimitsNullIsAnError)
{
  const auto r = hl::parse<info::OutcomeDeployerLimits::Response>("null");
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "expected object, got null");
}

TEST(HlInfoMiscUnions, UnknownDelegatorDeltaIsKeptAndTheHistoryStillDecodes)
{
  const auto r = hl::parse<info::DelegatorHistory::Response>(
      R"([{"time":1,"hash":"0x01","delta":{"cDeposit":{"amount":"1.0"}}},{"time":2,"hash":"0x02","delta":{"cUndelegateAll":{"validator":"0x0000000000000000000000000000000000000006","amount":"2.5","n":3}}},{"time":3,"hash":"0x03","delta":{"withdrawal":{"amount":"1.0","phase":"initiated"}}}])");
  ASSERT_TRUE(r.ok()) << r.error;
  const auto& v = r.value;

  ASSERT_EQ(v.size(), 3u);
  EXPECT_EQ(v[0].delta.kind, "cDeposit");
  ASSERT_TRUE(v[0].delta.cDeposit.has_value());

  EXPECT_EQ(v[1].time, 2);
  EXPECT_EQ(v[1].hash, "0x02");
  EXPECT_EQ(v[1].delta.kind, "cUndelegateAll");
  EXPECT_FALSE(v[1].delta.delegate.has_value());
  EXPECT_FALSE(v[1].delta.cDeposit.has_value());
  EXPECT_FALSE(v[1].delta.withdrawal.has_value());
  EXPECT_EQ(
      v[1].delta.raw.text,
      R"({"cUndelegateAll":{"validator":"0x0000000000000000000000000000000000000006","amount":"2.5","n":3}})");

  EXPECT_EQ(v[2].delta.kind, "withdrawal");
  ASSERT_TRUE(v[2].delta.withdrawal.has_value());
  EXPECT_EQ(v[2].delta.withdrawal->phase, "initiated");
}

TEST(HlInfoMiscUnions, UnknownTemplateRolesAreKept)
{
  const auto r = hl::parse<info::OutcomeTemplates::Response>(
      R"([{"id":"a","role":"poll","name":"A","description":"","keywords":[]},{"id":"b","role":{"scalarOutcome":{"low":"0","high":"100"}},"name":"B","description":"","keywords":[]},{"id":"c","role":"question","name":"C","description":"","keywords":[]}])");
  ASSERT_TRUE(r.ok()) << r.error;
  const auto& v = r.value;

  ASSERT_EQ(v.size(), 3u);

  // An unknown string: raw is that string as JSON, quotes included.
  EXPECT_EQ(v[0].id, "a");
  EXPECT_EQ(v[0].role.kind, "poll");
  EXPECT_FALSE(v[0].role.standaloneOutcome.has_value());
  EXPECT_FALSE(v[0].role.questionOutcome.has_value());
  EXPECT_EQ(v[0].role.raw.text, R"("poll")");

  EXPECT_EQ(v[1].id, "b");
  EXPECT_EQ(v[1].role.kind, "scalarOutcome");
  EXPECT_FALSE(v[1].role.standaloneOutcome.has_value());
  EXPECT_FALSE(v[1].role.questionOutcome.has_value());
  EXPECT_EQ(v[1].role.raw.text, R"({"scalarOutcome":{"low":"0","high":"100"}})");

  EXPECT_EQ(v[2].id, "c");
  EXPECT_EQ(v[2].role.kind, "question");
  EXPECT_TRUE(v[2].role.raw.text.empty());
}

TEST(HlInfoMiscUnions, UnknownVaultRelationshipIsKept)
{
  const auto r = hl::parse<info::VaultSummaries::Response>(
      R"([{"name":"V","vaultAddress":"0x0000000000000000000000000000000000000003","leader":"0x0000000000000000000000000000000000000001","tvl":"12.5","isClosed":false,"relationship":{"type":"sibling","data":{"of":"0x0000000000000000000000000000000000000004"}},"createTimeMillis":7}])");
  ASSERT_TRUE(r.ok()) << r.error;
  const auto& v = r.value;

  ASSERT_EQ(v.size(), 1u);
  EXPECT_EQ(v[0].name, "V");
  EXPECT_EQ(v[0].tvl.text(), "12.5");
  EXPECT_EQ(v[0].createTimeMillis, 7);
  EXPECT_EQ(v[0].relationship.type, "sibling");
  EXPECT_FALSE(v[0].relationship.data.has_value());
  EXPECT_EQ(v[0].relationship.raw.text,
            R"({"type":"sibling","data":{"of":"0x0000000000000000000000000000000000000004"}})");
}

// "normal" and "child" carry no data; whatever else the object holds is not
// read, so it cannot fail them.
TEST(HlInfoMiscUnions, VaultRelationshipWithoutDataIgnoresExtraKeys)
{
  const auto r = hl::parse<hl::VaultRelationship>(R"({"type":"child","data":{"parent":7}})");
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_EQ(r.value.type, "child");
  EXPECT_FALSE(r.value.data.has_value());
  EXPECT_TRUE(r.value.raw.text.empty());

  const auto normal = hl::parse<hl::VaultRelationship>(R"({"type":"normal"})");
  ASSERT_TRUE(normal.ok()) << normal.error;
  EXPECT_EQ(normal.value.type, "normal");
  EXPECT_FALSE(normal.value.data.has_value());
  EXPECT_TRUE(normal.value.raw.text.empty());
}

TEST(HlInfoMiscUnions, OutcomeQuestionIdVariants)
{
  const auto active = hl::parse<hl::OutcomeQuestionId>(R"({"active":12})");
  ASSERT_TRUE(active.ok()) << active.error;
  EXPECT_EQ(active.value.kind, "active");
  ASSERT_TRUE(active.value.active.has_value());
  EXPECT_EQ(*active.value.active, 12);
  EXPECT_FALSE(active.value.settled.has_value());
  EXPECT_TRUE(active.value.raw.text.empty());

  const auto settled = hl::parse<hl::OutcomeQuestionId>(R"({"settled":778})");
  ASSERT_TRUE(settled.ok()) << settled.error;
  EXPECT_EQ(settled.value.kind, "settled");
  ASSERT_TRUE(settled.value.settled.has_value());
  EXPECT_EQ(*settled.value.settled, 778);
  EXPECT_FALSE(settled.value.active.has_value());
  EXPECT_TRUE(settled.value.raw.text.empty());

  const auto unknown = hl::parse<hl::OutcomeQuestionId>(R"({"pending":778})");
  ASSERT_TRUE(unknown.ok()) << unknown.error;
  EXPECT_EQ(unknown.value.kind, "pending");
  EXPECT_FALSE(unknown.value.active.has_value());
  EXPECT_FALSE(unknown.value.settled.has_value());
  EXPECT_EQ(unknown.value.raw.text, R"({"pending":778})");
}

TEST(HlInfoMiscUnions, UnknownQuestionIdDoesNotFailTheSettledOutcome)
{
  const auto r = hl::parse<info::SettledOutcome::Response>(
      R"({"spec":{"outcome":5,"name":"Recurring Named Outcome","description":"index:1","sideSpecs":[{"name":"Yes"},{"name":"No"}]},"settleFraction":"1.0","details":"price:1","question":{"question":{"voided":9},"name":"Recurring","description":"class:priceBucket"}})");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_TRUE(r.value.has_value());
  const auto& v = *r.value;

  EXPECT_EQ(v.spec.outcome, 5);
  ASSERT_TRUE(v.question.has_value());
  EXPECT_EQ(v.question->question.kind, "voided");
  EXPECT_FALSE(v.question->question.active.has_value());
  EXPECT_FALSE(v.question->question.settled.has_value());
  EXPECT_EQ(v.question->question.raw.text, R"({"voided":9})");
  EXPECT_EQ(v.question->name, "Recurring");
}

TEST(HlInfoMiscOutcomeDescription, DocumentedPriceBinary)
{
  EXPECT_EQ(
      hl::parseOutcomeDescription(
          "class:priceBinary|underlying:BTC|expiry:20260526-0600|targetPrice:77363|period:1d"),
      (DescriptionMap{{"class", "priceBinary"},
                      {"underlying", "BTC"},
                      {"expiry", "20260526-0600"},
                      {"targetPrice", "77363"},
                      {"period", "1d"}}));
}

// The value of priceThresholds is "<lower>,<upper>": the comma is not a
// separator of the description.
TEST(HlInfoMiscOutcomeDescription, DocumentedPriceBucket)
{
  EXPECT_EQ(hl::parseOutcomeDescription("class:priceBucket|underlying:BTC|expiry:20260615-0600|"
                                        "priceThresholds:63250,65831|period:1d"),
            (DescriptionMap{{"class", "priceBucket"},
                            {"underlying", "BTC"},
                            {"expiry", "20260615-0600"},
                            {"priceThresholds", "63250,65831"},
                            {"period", "1d"}}));
}

TEST(HlInfoMiscOutcomeDescription, TextWithoutSeparatorIsOnePart)
{
  EXPECT_EQ(hl::parseOutcomeDescription("index:0"), (DescriptionMap{{"index", "0"}}));
  EXPECT_EQ(hl::parseOutcomeDescription("participant:Bournemouth AFC"),
            (DescriptionMap{{"participant", "Bournemouth AFC"}}));
  // The description of a fallback outcome.
  EXPECT_EQ(hl::parseOutcomeDescription("other"), (DescriptionMap{{"other", ""}}));
}

TEST(HlInfoMiscOutcomeDescription, EmptyStringIsAnEmptyMap)
{
  EXPECT_TRUE(hl::parseOutcomeDescription("").empty());
}

TEST(HlInfoMiscOutcomeDescription, PairWithoutColonIsAKeyWithEmptyValue)
{
  EXPECT_EQ(hl::parseOutcomeDescription("class:priceBinary|recurring|period:1d"),
            (DescriptionMap{{"class", "priceBinary"}, {"recurring", ""}, {"period", "1d"}}));
}

// Split at the first colon only: perp names of builder dexes and URLs carry
// their own.
TEST(HlInfoMiscOutcomeDescription, ValueMayContainColons)
{
  EXPECT_EQ(
      hl::parseOutcomeDescription("perp:xyz:CL|seconds:1|threshold:82.5|time:20261205-0315"),
      (DescriptionMap{
          {"perp", "xyz:CL"}, {"seconds", "1"}, {"threshold", "82.5"}, {"time", "20261205-0315"}}));
  EXPECT_EQ(hl::parseOutcomeDescription(
                "feed:https://data.chain.link/streams/eth-usd-twap-60s-streams|instrument:ETH/USD"),
            (DescriptionMap{{"feed", "https://data.chain.link/streams/eth-usd-twap-60s-streams"},
                            {"instrument", "ETH/USD"}}));
  // Nothing is trimmed: the space after the inner colon stays.
  EXPECT_EQ(hl::parseOutcomeDescription("competition:CS2: PGL Major Singapore S3|season:2026"),
            (DescriptionMap{{"competition", "CS2: PGL Major Singapore S3"}, {"season", "2026"}}));
}

TEST(HlInfoMiscOutcomeDescription, EmptyPartsAreSkipped)
{
  EXPECT_EQ(hl::parseOutcomeDescription("a:1||b:2|"), (DescriptionMap{{"a", "1"}, {"b", "2"}}));
  EXPECT_TRUE(hl::parseOutcomeDescription("|").empty());
}

TEST(HlInfoMiscOutcomeDescription, RepeatedKeyKeepsItsFirstValue)
{
  EXPECT_EQ(hl::parseOutcomeDescription("a:1|b:2|a:3"), (DescriptionMap{{"a", "1"}, {"b", "2"}}));
}

TEST(HlInfoMiscOutcomeDescription, ColonAtTheEndGivesAnEmptyValue)
{
  EXPECT_EQ(hl::parseOutcomeDescription("subCategory:|category:price"),
            (DescriptionMap{{"subCategory", ""}, {"category", "price"}}));
}

TEST(HlInfoMiscErrors, DelegatorSummary)
{
  const auto missing = hl::parse<info::DelegatorSummary::Response>(
      R"({"delegated":"0.0","undelegated":"0.0","totalPendingWithdrawal":"0.0"})");
  EXPECT_FALSE(missing.ok());
  EXPECT_EQ(missing.error, "nPendingWithdrawals: missing");

  const auto wrongDecimal = hl::parse<info::DelegatorSummary::Response>(
      R"({"delegated":12060.5,"undelegated":"0.0","totalPendingWithdrawal":"0.0","nPendingWithdrawals":0})");
  EXPECT_FALSE(wrongDecimal.ok());
  EXPECT_EQ(wrongDecimal.error, "delegated: expected decimal string, got number");

  const auto wrongInteger = hl::parse<info::DelegatorSummary::Response>(
      R"({"delegated":"0.0","undelegated":"0.0","totalPendingWithdrawal":"0.0","nPendingWithdrawals":"0"})");
  EXPECT_FALSE(wrongInteger.ok());
  EXPECT_EQ(wrongInteger.error, "nPendingWithdrawals: expected integer, got string");

  const auto notAnObject = hl::parse<info::DelegatorSummary::Response>("[]");
  EXPECT_FALSE(notAnObject.ok());
  EXPECT_EQ(notAnObject.error, "expected object, got array");
}

TEST(HlInfoMiscErrors, Portfolio)
{
  const auto missing = hl::parse<info::Portfolio::Response>(
      R"([["day",{"accountValueHistory":[[1,"0.0"]],"pnlHistory":[[1,"0.0"]],"vlm":"0.0"}],["week",{"accountValueHistory":[],"pnlHistory":[]}]])");
  EXPECT_FALSE(missing.ok());
  EXPECT_EQ(missing.error, "[1][1].vlm: missing");

  const auto wrongType = hl::parse<info::Portfolio::Response>(
      R"([["day",{"accountValueHistory":[[1,"0.0"],[2,3.5]],"pnlHistory":[],"vlm":"0.0"}]])");
  EXPECT_FALSE(wrongType.ok());
  EXPECT_EQ(wrongType.error,
            "[0][1].accountValueHistory[1][1]: expected decimal string, got number");

  const auto wrongTime = hl::parse<info::Portfolio::Response>(
      R"([["day",{"accountValueHistory":[],"pnlHistory":[["1","0.0"]],"vlm":"0.0"}]])");
  EXPECT_FALSE(wrongTime.ok());
  EXPECT_EQ(wrongTime.error, "[0][1].pnlHistory[0][0]: expected integer, got string");

  const auto shortPair = hl::parse<info::Portfolio::Response>(R"([["day"]])");
  EXPECT_FALSE(shortPair.ok());
  EXPECT_EQ(shortPair.error, "[0]: expected array of at least 2, got 1");

  const auto shortPoint = hl::parse<info::Portfolio::Response>(
      R"([["day",{"accountValueHistory":[[1]],"pnlHistory":[],"vlm":"0.0"}]])");
  EXPECT_FALSE(shortPoint.ok());
  EXPECT_EQ(shortPoint.error, "[0][1].accountValueHistory[0]: expected array of at least 2, got 1");

  const auto notDecimal = hl::parse<info::Portfolio::Response>(
      R"([["day",{"accountValueHistory":[],"pnlHistory":[],"vlm":"N/A"}]])");
  EXPECT_FALSE(notDecimal.ok());
  EXPECT_EQ(notDecimal.error, R"([0][1].vlm: expected decimal, got "N/A")");
}

// Elements past the pair's two are ignored, as unknown keys are: the venue
// may append to a pair without notice.
TEST(HlInfoMiscDecode, PortfolioPairWithMoreElementsDecodes)
{
  const auto r = hl::parse<info::Portfolio::Response>(
      R"([["day",{"accountValueHistory":[[1,"2.5","x"]],"pnlHistory":[],"vlm":"0.0"},"extra"]])");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.size(), 1u);
  EXPECT_EQ(r.value[0].first, "day");
  ASSERT_EQ(r.value[0].second.accountValueHistory.size(), 1u);
  EXPECT_EQ(r.value[0].second.accountValueHistory[0].first, 1);
  EXPECT_EQ(r.value[0].second.accountValueHistory[0].second.text(), "2.5");
}

TEST(HlInfoMiscErrors, DelegatorHistory)
{
  const auto missing = hl::parse<info::DelegatorHistory::Response>(
      R"([{"time":1,"hash":"0x01","delta":{"withdrawal":{"amount":"1.0"}}}])");
  EXPECT_FALSE(missing.ok());
  EXPECT_EQ(missing.error, "[0].delta.withdrawal.phase: missing");

  const auto wrongType = hl::parse<info::DelegatorHistory::Response>(
      R"([{"time":1,"hash":"0x01","delta":{"cDeposit":{"amount":"1.0"}}},{"time":2,"hash":"0x02","delta":{"delegate":{"validator":"0x0000000000000000000000000000000000000006","amount":10000.0,"isUndelegate":false}}}])");
  EXPECT_FALSE(wrongType.ok());
  EXPECT_EQ(wrongType.error, "[1].delta.delegate.amount: expected decimal string, got number");

  const auto wrongFlag = hl::parse<info::DelegatorHistory::Response>(
      R"([{"time":1,"hash":"0x01","delta":{"delegate":{"validator":"0x0000000000000000000000000000000000000006","amount":"1.0","isUndelegate":"false"}}}])");
  EXPECT_FALSE(wrongFlag.ok());
  EXPECT_EQ(wrongFlag.error, "[0].delta.delegate.isUndelegate: expected bool, got string");

  const auto noDelta = hl::parse<info::DelegatorHistory::Response>(R"([{"time":1,"hash":"0x01"}])");
  EXPECT_FALSE(noDelta.ok());
  EXPECT_EQ(noDelta.error, "[0].delta: missing");

  const auto notAnObject = hl::parse<info::DelegatorHistory::Response>(
      R"([{"time":1,"hash":"0x01","delta":"delegate"}])");
  EXPECT_FALSE(notAnObject.ok());
  EXPECT_EQ(notAnObject.error, "[0].delta: expected object, got string");

  const auto noKey =
      hl::parse<info::DelegatorHistory::Response>(R"([{"time":1,"hash":"0x01","delta":{}}])");
  EXPECT_FALSE(noKey.ok());
  EXPECT_EQ(noKey.error, "[0].delta: expected one key, got 0");

  const auto twoKeys = hl::parse<info::DelegatorHistory::Response>(
      R"([{"time":1,"hash":"0x01","delta":{"cDeposit":{"amount":"1.0"},"withdrawal":{"amount":"1.0","phase":"initiated"}}}])");
  EXPECT_FALSE(twoKeys.ok());
  EXPECT_EQ(twoKeys.error, "[0].delta: expected one key, got 2");
}

TEST(HlInfoMiscErrors, BorrowLendUserState)
{
  const auto missing = hl::parse<info::BorrowLendUserState::Response>(
      R"({"tokenToState":[[0,{"borrow":{"basis":"0.0","value":"0.0"},"supply":{"basis":"1.0"}}]],"health":"healthy","healthFactor":null})");
  EXPECT_FALSE(missing.ok());
  EXPECT_EQ(missing.error, "tokenToState[0][1].supply.value: missing");

  const auto wrongIndex = hl::parse<info::BorrowLendUserState::Response>(
      R"({"tokenToState":[["0",{"borrow":{"basis":"0.0","value":"0.0"},"supply":{"basis":"1.0","value":"1.0"}}]],"health":"healthy","healthFactor":null})");
  EXPECT_FALSE(wrongIndex.ok());
  EXPECT_EQ(wrongIndex.error, "tokenToState[0][0]: expected integer, got string");

  const auto noHealth = hl::parse<info::BorrowLendUserState::Response>(R"({"tokenToState":[]})");
  EXPECT_FALSE(noHealth.ok());
  EXPECT_EQ(noHealth.error, "health: missing");
}

TEST(HlInfoMiscErrors, VaultRelationship)
{
  const auto noData = hl::parse<hl::VaultRelationship>(R"({"type":"parent"})");
  EXPECT_FALSE(noData.ok());
  EXPECT_EQ(noData.error, "data: missing");

  const auto noChildren = hl::parse<hl::VaultRelationship>(R"({"type":"parent","data":{}})");
  EXPECT_FALSE(noChildren.ok());
  EXPECT_EQ(noChildren.error, "data.childAddresses: missing");

  const auto wrongChildren =
      hl::parse<hl::VaultRelationship>(R"({"type":"parent","data":{"childAddresses":[7]}})");
  EXPECT_FALSE(wrongChildren.ok());
  EXPECT_EQ(wrongChildren.error, "data.childAddresses[0]: expected string, got number");

  const auto noType = hl::parse<hl::VaultRelationship>(R"({"data":{"childAddresses":[]}})");
  EXPECT_FALSE(noType.ok());
  EXPECT_EQ(noType.error, "type: missing");

  const auto wrongType = hl::parse<hl::VaultRelationship>(R"({"type":1})");
  EXPECT_FALSE(wrongType.ok());
  EXPECT_EQ(wrongType.error, "type: expected string, got number");

  const auto notAnObject = hl::parse<hl::VaultRelationship>(R"("parent")");
  EXPECT_FALSE(notAnObject.ok());
  EXPECT_EQ(notAnObject.error, "expected object, got string");

  // Inside a response the path leads to it.
  const auto nested = hl::parse<info::VaultSummaries::Response>(
      R"([{"name":"V","vaultAddress":"0x0000000000000000000000000000000000000003","leader":"0x0000000000000000000000000000000000000001","tvl":"12.5","isClosed":false,"relationship":{"type":"parent","data":{}},"createTimeMillis":7}])");
  EXPECT_FALSE(nested.ok());
  EXPECT_EQ(nested.error, "[0].relationship.data.childAddresses: missing");
}

TEST(HlInfoMiscErrors, OutcomeTemplateRole)
{
  const auto wrongType = hl::parse<info::OutcomeTemplates::Response>(
      R"([{"id":"a","role":7,"name":"A","description":"","keywords":[]}])");
  EXPECT_FALSE(wrongType.ok());
  EXPECT_EQ(wrongType.error, "[0].role: expected string or object, got number");

  const auto noParent = hl::parse<info::OutcomeTemplates::Response>(
      R"([{"id":"a","role":{"questionOutcome":{}},"name":"A","description":"","keywords":[]}])");
  EXPECT_FALSE(noParent.ok());
  EXPECT_EQ(noParent.error, "[0].role.questionOutcome.parent: missing");

  const auto wrongSides = hl::parse<info::OutcomeTemplates::Response>(
      R"([{"id":"a","role":{"standaloneOutcome":{"sideNames":"Yes"}},"name":"A","description":"","keywords":[]}])");
  EXPECT_FALSE(wrongSides.ok());
  EXPECT_EQ(wrongSides.error, "[0].role.standaloneOutcome.sideNames: expected array, got string");

  const auto noKey = hl::parse<info::OutcomeTemplates::Response>(
      R"([{"id":"a","role":{},"name":"A","description":"","keywords":[]}])");
  EXPECT_FALSE(noKey.ok());
  EXPECT_EQ(noKey.error, "[0].role: expected one key, got 0");

  const auto twoKeys = hl::parse<info::OutcomeTemplates::Response>(
      R"([{"id":"a","role":{"questionOutcome":{"parent":"q"},"standaloneOutcome":{"sideNames":["Yes","No"]}},"name":"A","description":"","keywords":[]}])");
  EXPECT_FALSE(twoKeys.ok());
  EXPECT_EQ(twoKeys.error, "[0].role: expected one key, got 2");

  const auto wrongKeyword = hl::parse<info::OutcomeTemplates::Response>(
      R"([{"id":"a","role":"question","name":"A","description":"","keywords":[["perp","hlPerp"],["seconds"]]}])");
  EXPECT_FALSE(wrongKeyword.ok());
  EXPECT_EQ(wrongKeyword.error, "[0].keywords[1]: expected array of at least 2, got 1");
}

TEST(HlInfoMiscErrors, OutcomeMetaAndSettledOutcome)
{
  const auto noOutcomes = hl::parse<info::OutcomeMeta::Response>(R"({"questions":[]})");
  EXPECT_FALSE(noOutcomes.ok());
  EXPECT_EQ(noOutcomes.error, "outcomes: missing");

  const auto noSideName = hl::parse<info::OutcomeMeta::Response>(
      R"({"outcomes":[{"outcome":1,"name":"Recurring","description":"","sideSpecs":[{"name":"Yes"},{}]}]})");
  EXPECT_FALSE(noSideName.ok());
  EXPECT_EQ(noSideName.error, "outcomes[0].sideSpecs[1].name: missing");

  const auto wrongOutcome = hl::parse<info::OutcomeMeta::Response>(
      R"({"outcomes":[{"outcome":"1","name":"Recurring","description":"","sideSpecs":[]}]})");
  EXPECT_FALSE(wrongOutcome.ok());
  EXPECT_EQ(wrongOutcome.error, "outcomes[0].outcome: expected integer, got string");

  const auto wrongQuestionId = hl::parse<info::SettledOutcome::Response>(
      R"({"spec":{"outcome":5,"name":"N","description":"","sideSpecs":[]},"settleFraction":"1.0","details":"","question":{"question":{"settled":"778"},"name":"Q","description":""}})");
  EXPECT_FALSE(wrongQuestionId.ok());
  EXPECT_EQ(wrongQuestionId.error, "question.question.settled: expected integer, got string");

  const auto questionIdNotAnObject = hl::parse<info::SettledOutcome::Response>(
      R"({"spec":{"outcome":5,"name":"N","description":"","sideSpecs":[]},"settleFraction":"1.0","details":"","question":{"question":778,"name":"Q","description":""}})");
  EXPECT_FALSE(questionIdNotAnObject.ok());
  EXPECT_EQ(questionIdNotAnObject.error, "question.question: expected object, got number");

  const auto noFraction = hl::parse<info::SettledOutcome::Response>(
      R"({"spec":{"outcome":5,"name":"N","description":"","sideSpecs":[]},"details":""})");
  EXPECT_FALSE(noFraction.ok());
  EXPECT_EQ(noFraction.error, "settleFraction: missing");
}

TEST(HlInfoMiscClient, SendPostsTheBodyAndDeliversTheDecodedValue)
{
  auto transport = std::make_shared<FakeTransport>();
  transport->response = fixture("delegatorSummary_doc.json");
  hl::InfoClient client(transport, hl::kMainnetApiUrl);

  const info::DelegatorSummary request{.user = kUser};
  int delivered = 0;
  hl::Result<hl::DelegatorSummary> got;
  client.send(request,
              [&](hl::Result<hl::DelegatorSummary> r)
              {
                ++delivered;
                got = std::move(r);
              });

  ASSERT_EQ(transport->calls.size(), 1u);
  EXPECT_EQ(transport->calls[0].url, "https://api.hyperliquid.xyz/info");
  EXPECT_EQ(transport->calls[0].body,
            R"({"type":"delegatorSummary","user":"0x0000000000000000000000000000000000000001"})");
  EXPECT_EQ(transport->calls[0].body, request.body());

  ASSERT_EQ(delivered, 1);
  ASSERT_TRUE(got.ok()) << got.error;
  EXPECT_EQ(got.value.delegated.text(), "12060.16529862");
  EXPECT_EQ(got.value.undelegated.text(), "0.0");
  EXPECT_EQ(got.value.nPendingWithdrawals, 0);
}

TEST(HlInfoMiscClient, SendWithAnOptionalParameterAndAnOptionalAnswer)
{
  auto transport = std::make_shared<FakeTransport>();
  transport->response = fixture("vaultDetails_sdk.json");
  hl::InfoClient client(transport, hl::kTestnetApiUrl);

  const info::VaultDetails request{.vaultAddress = kHlpVault, .user = kUser};
  int delivered = 0;
  hl::Result<std::optional<hl::VaultDetails>> got;
  client.send(request,
              [&](hl::Result<std::optional<hl::VaultDetails>> r)
              {
                ++delivered;
                got = std::move(r);
              });

  ASSERT_EQ(transport->calls.size(), 1u);
  EXPECT_EQ(transport->calls[0].url, "https://api.hyperliquid-testnet.xyz/info");
  EXPECT_EQ(
      transport->calls[0].body,
      R"({"type":"vaultDetails","vaultAddress":"0xdfc24b077bc1425ad1dea75bcb6f8158e10df303","user":"0x0000000000000000000000000000000000000001"})");

  ASSERT_EQ(delivered, 1);
  ASSERT_TRUE(got.ok()) << got.error;
  ASSERT_TRUE(got.value.has_value());
  EXPECT_EQ(got.value->name, "Hyperliquidity Provider (HLP)");
  ASSERT_TRUE(got.value->followerState.has_value());
  EXPECT_EQ(got.value->followerState->user, kUser);
  EXPECT_EQ(got.value->relationship.type, "normal");
}

TEST(HlInfoMiscClient, SendDeliversATaggedUnion)
{
  auto transport = std::make_shared<FakeTransport>();
  transport->response = fixture("delegatorHistory.json");
  hl::InfoClient client(transport, hl::kMainnetApiUrl);

  int delivered = 0;
  hl::Result<std::vector<hl::DelegatorHistoryEntry>> got;
  client.send(info::DelegatorHistory{.user = kUser},
              [&](hl::Result<std::vector<hl::DelegatorHistoryEntry>> r)
              {
                ++delivered;
                got = std::move(r);
              });

  ASSERT_EQ(transport->calls.size(), 1u);
  EXPECT_EQ(transport->calls[0].body,
            R"({"type":"delegatorHistory","user":"0x0000000000000000000000000000000000000001"})");

  ASSERT_EQ(delivered, 1);
  ASSERT_TRUE(got.ok()) << got.error;
  ASSERT_EQ(got.value.size(), 4u);
  EXPECT_EQ(got.value[2].delta.kind, "cDeposit");
  EXPECT_EQ(got.value[3].delta.kind, "delegate");
  ASSERT_TRUE(got.value[3].delta.delegate.has_value());
  EXPECT_EQ(got.value[3].delta.delegate->amount.text(), "19.38453684");
}

// The transport's error is the callback's error, word for word.
TEST(HlInfoMiscClient, TransportErrorReachesTheCallbackUnchanged)
{
  auto transport = std::make_shared<FakeTransport>();
  transport->error = "HTTP 500: null";
  hl::InfoClient client(transport, hl::kMainnetApiUrl);

  int delivered = 0;
  hl::Result<hl::OutcomeDeployerLimits> got;
  client.send(info::OutcomeDeployerLimits{.venue = "hl"},
              [&](hl::Result<hl::OutcomeDeployerLimits> r)
              {
                ++delivered;
                got = std::move(r);
              });

  ASSERT_EQ(transport->calls.size(), 1u);
  EXPECT_EQ(transport->calls[0].url, "https://api.hyperliquid.xyz/info");
  EXPECT_EQ(transport->calls[0].body, R"({"type":"outcomeDeployerLimits","venue":"hl"})");

  ASSERT_EQ(delivered, 1);
  EXPECT_FALSE(got.ok());
  EXPECT_EQ(got.error, "HTTP 500: null");
  EXPECT_EQ(got.value.nDailyOutcomesRemaining, 0);
  EXPECT_EQ(got.value.nActiveOutcomesRemaining, 0);
}

// The venue answers a request it cannot read with a plain sentence; the error
// must carry it.
TEST(HlInfoMiscClient, AnswerThatIsNotJsonIsAnErrorCarryingTheText)
{
  auto transport = std::make_shared<FakeTransport>();
  transport->response = kNotJson;
  hl::InfoClient client(transport, hl::kMainnetApiUrl);

  int delivered = 0;
  hl::Result<std::vector<hl::ValidatorSummary>> got;
  client.send(info::ValidatorSummaries{},
              [&](hl::Result<std::vector<hl::ValidatorSummary>> r)
              {
                ++delivered;
                got = std::move(r);
              });

  ASSERT_EQ(transport->calls.size(), 1u);
  EXPECT_EQ(transport->calls[0].body, R"({"type":"validatorSummaries"})");

  ASSERT_EQ(delivered, 1);
  EXPECT_FALSE(got.ok());
  EXPECT_NE(got.error.find(kNotJson), std::string::npos) << got.error;
  EXPECT_TRUE(got.value.empty());
}

}  // namespace
