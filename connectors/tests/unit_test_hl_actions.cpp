/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * The actions of the Hyperliquid exchange endpoint, byte for byte, and the
 * decoding of its answers. An L1 action is hashed over the msgpack encoding of
 * its JSON, which keeps the key order, so a key out of place makes the venue
 * recover another signer. Offline: no network, no key, no signing.
 */

#include "lrvx-connectors/hyperliquid/hl_actions.h"
#include "lrvx-connectors/hyperliquid/hl_exchange_client.h"
#include "lrvx-connectors/hyperliquid/hl_exchange_types.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <map>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::hl;

namespace
{

constexpr uint64_t kNonce = 1716531066415ULL;
constexpr uint64_t kTestnetNonce = 1700000000123ULL;

// The same two addresses in the case a wallet shows them and in the case the
// venue wants them.
constexpr const char* kAddrMixed = "0xAbCdEf0123456789aBcDeF0123456789ABCDEF01";
constexpr const char* kAddrLower = "0xabcdef0123456789abcdef0123456789abcdef01";
constexpr const char* kAddr2Mixed = "0xFEDCBA9876543210fedcba9876543210FEDCBA98";
constexpr const char* kAddr2Lower = "0xfedcba9876543210fedcba9876543210fedcba98";

constexpr const char* kCloidMixed = "0x1234567890ABCDEF1234567890abcdef";
constexpr const char* kCloidLower = "0x1234567890abcdef1234567890abcdef";

constexpr const char* kToken = "PURR:0xc4bf3f870c0e9465323c0b6ed28096c2";

ActionContext mainnet(uint64_t nonce = kNonce)
{
  ActionContext ctx;
  ctx.isMainnet = true;
  ctx.nonceMs = nonce;
  return ctx;
}

// Testnet, signed under another chain id and with another nonce, so a test
// that compares against it pins all three inputs of a user-signed action.
ActionContext testnet()
{
  ActionContext ctx;
  ctx.isMainnet = false;
  ctx.signatureChainId = "0xa4b1";
  ctx.nonceMs = kTestnetNonce;
  return ctx;
}

hl::Decimal dec(const char* text) { return hl::Decimal{std::string{text}}; }

action::OrderWire limitOrder(int asset, bool isBuy, const char* px, const char* sz,
                             action::Tif tif = action::Tif::Gtc)
{
  action::OrderWire o;
  o.asset = asset;
  o.isBuy = isBuy;
  o.price = dec(px);
  o.size = dec(sz);
  o.type = action::LimitOrderType{tif};
  return o;
}

using FieldList = std::vector<std::pair<std::string_view, std::string_view>>;

template <typename A>
FieldList fieldsOf()
{
  FieldList out;
  for (const TypedField& f : A::fields())
  {
    out.emplace_back(f.name, f.type);
  }
  return out;
}

template <typename F, size_t... I>
void forEachActionImpl(F& f, std::index_sequence<I...>)
{
  (f(std::type_identity<std::tuple_element_t<I, AllActions>>{}), ...);
}

template <typename F>
void forEachAction(F f)
{
  forEachActionImpl(f, std::make_index_sequence<std::tuple_size_v<AllActions>>{});
}

bool isJson(const std::string& text)
{
  simdjson::dom::parser parser;
  simdjson::dom::element root;
  return parser.parse(text.data(), text.size()).get(root) == simdjson::SUCCESS;
}

template <typename A>
constexpr bool kIsL1 = ExchangeAction<A> && !UserSignedAction<A> && A::signing == Signing::L1;

template <typename A>
constexpr bool kIsUserSigned =
    ExchangeAction<A> && UserSignedAction<A> && A::signing == Signing::UserSigned;

static_assert(kIsL1<action::Order>);
static_assert(kIsL1<action::Cancel>);
static_assert(kIsL1<action::CancelByCloid>);
static_assert(kIsL1<action::ScheduleCancel>);
static_assert(kIsL1<action::Modify>);
static_assert(kIsL1<action::BatchModify>);
static_assert(kIsL1<action::TwapOrder>);
static_assert(kIsL1<action::TwapCancel>);
static_assert(kIsL1<action::TrailingStop>);
static_assert(kIsL1<action::UpdateLeverage>);
static_assert(kIsL1<action::UpdateIsolatedMargin>);
static_assert(kIsL1<action::TopUpIsolatedOnlyMargin>);
static_assert(kIsL1<action::AgentSendAsset>);
static_assert(kIsL1<action::VaultTransfer>);
static_assert(kIsL1<action::Hip3LiquidatorTransfer>);
static_assert(kIsL1<action::CreateSubAccount>);
static_assert(kIsL1<action::SubAccountTransfer>);
static_assert(kIsL1<action::SubAccountSpotTransfer>);
static_assert(kIsL1<action::CDeposit2>);
static_assert(kIsL1<action::ClaimRewards>);
static_assert(kIsL1<action::ReserveRequestWeight>);
static_assert(kIsL1<action::Noop>);
static_assert(kIsL1<action::AgentEnableDexAbstraction>);
static_assert(kIsL1<action::AgentSetAbstraction>);
static_assert(kIsL1<action::SetReferrer>);
static_assert(kIsL1<action::EvmUserModify>);
static_assert(kIsL1<action::SplitOutcome>);
static_assert(kIsL1<action::MergeOutcome>);
static_assert(kIsL1<action::MergeQuestion>);
static_assert(kIsL1<action::NegateOutcome>);
static_assert(kIsL1<action::ValidatorL1Stream>);
static_assert(kIsL1<action::AuthorizeAqav2Role>);
static_assert(kIsL1<action::GossipPriorityBid>);

static_assert(kIsUserSigned<action::SendAsset>);
static_assert(kIsUserSigned<action::SendToEvmWithData>);
static_assert(kIsUserSigned<action::UsdSend>);
static_assert(kIsUserSigned<action::SpotSend>);
static_assert(kIsUserSigned<action::Withdraw3>);
static_assert(kIsUserSigned<action::UsdClassTransfer>);
static_assert(kIsUserSigned<action::CDeposit>);
static_assert(kIsUserSigned<action::CWithdraw>);
static_assert(kIsUserSigned<action::TokenDelegate>);
static_assert(kIsUserSigned<action::ApproveAgent>);
static_assert(kIsUserSigned<action::ApproveBuilderFee>);
static_assert(kIsUserSigned<action::UserDexAbstraction>);
static_assert(kIsUserSigned<action::UserSetAbstraction>);

// Every action is exactly one of L1 and user-signed.
template <typename Tuple>
struct EveryActionIsL1OrUserSigned;
template <typename... A>
struct EveryActionIsL1OrUserSigned<std::tuple<A...>>
    : std::bool_constant<((kIsL1<A> != kIsUserSigned<A>) && ...)>
{
};
static_assert(EveryActionIsL1OrUserSigned<AllActions>::value);

static_assert(std::tuple_size_v<AllActions> == 46);

static_assert(std::is_same_v<action::Order::Response, OrderResponse>);
static_assert(std::is_same_v<action::BatchModify::Response, OrderResponse>);
static_assert(std::is_same_v<action::Modify::Response, DefaultResponse>);
static_assert(std::is_same_v<action::Cancel::Response, CancelResponse>);
static_assert(std::is_same_v<action::CancelByCloid::Response, CancelResponse>);
static_assert(std::is_same_v<action::TwapOrder::Response, TwapOrderResponse>);
static_assert(std::is_same_v<action::TwapCancel::Response, TwapCancelResponse>);
static_assert(std::is_same_v<action::TrailingStop::Response, TrailingStopResponse>);
static_assert(std::is_same_v<action::CreateSubAccount::Response, CreateSubAccountResponse>);

template <typename A>
constexpr bool kAnswersDefault = std::is_same_v<typename A::Response, DefaultResponse>;

static_assert(kAnswersDefault<action::ScheduleCancel>);
static_assert(kAnswersDefault<action::UpdateLeverage>);
static_assert(kAnswersDefault<action::UpdateIsolatedMargin>);
static_assert(kAnswersDefault<action::TopUpIsolatedOnlyMargin>);
static_assert(kAnswersDefault<action::SendAsset>);
static_assert(kAnswersDefault<action::AgentSendAsset>);
static_assert(kAnswersDefault<action::SendToEvmWithData>);
static_assert(kAnswersDefault<action::UsdSend>);
static_assert(kAnswersDefault<action::SpotSend>);
static_assert(kAnswersDefault<action::Withdraw3>);
static_assert(kAnswersDefault<action::UsdClassTransfer>);
static_assert(kAnswersDefault<action::VaultTransfer>);
static_assert(kAnswersDefault<action::Hip3LiquidatorTransfer>);
static_assert(kAnswersDefault<action::SubAccountTransfer>);
static_assert(kAnswersDefault<action::SubAccountSpotTransfer>);
static_assert(kAnswersDefault<action::CDeposit>);
static_assert(kAnswersDefault<action::CDeposit2>);
static_assert(kAnswersDefault<action::CWithdraw>);
static_assert(kAnswersDefault<action::TokenDelegate>);
static_assert(kAnswersDefault<action::ClaimRewards>);
static_assert(kAnswersDefault<action::ApproveAgent>);
static_assert(kAnswersDefault<action::ApproveBuilderFee>);
static_assert(kAnswersDefault<action::ReserveRequestWeight>);
static_assert(kAnswersDefault<action::Noop>);
static_assert(kAnswersDefault<action::UserDexAbstraction>);
static_assert(kAnswersDefault<action::AgentEnableDexAbstraction>);
static_assert(kAnswersDefault<action::UserSetAbstraction>);
static_assert(kAnswersDefault<action::AgentSetAbstraction>);
static_assert(kAnswersDefault<action::SetReferrer>);
static_assert(kAnswersDefault<action::EvmUserModify>);
static_assert(kAnswersDefault<action::SplitOutcome>);
static_assert(kAnswersDefault<action::MergeOutcome>);
static_assert(kAnswersDefault<action::MergeQuestion>);
static_assert(kAnswersDefault<action::NegateOutcome>);
static_assert(kAnswersDefault<action::ValidatorL1Stream>);
static_assert(kAnswersDefault<action::AuthorizeAqav2Role>);
static_assert(kAnswersDefault<action::GossipPriorityBid>);

}  // namespace

TEST(HlActionList, WireTypesAreDistinctExceptTheUserOutcomeFamily)
{
  std::map<std::string_view, int> seen;
  forEachAction(
      [&]<typename A>(std::type_identity<A>)
      {
        ++seen[A::type];
      });

  EXPECT_EQ(seen.size(), 43u);
  for (const auto& [type, count] : seen)
  {
    EXPECT_EQ(count, type == "userOutcome" ? 4 : 1) << type;
  }

  EXPECT_EQ(action::SplitOutcome::type, "userOutcome");
  EXPECT_EQ(action::MergeOutcome::type, "userOutcome");
  EXPECT_EQ(action::MergeQuestion::type, "userOutcome");
  EXPECT_EQ(action::NegateOutcome::type, "userOutcome");
}

TEST(HlActionList, WireTypeConstants)
{
  EXPECT_EQ(action::Order::type, "order");
  EXPECT_EQ(action::Cancel::type, "cancel");
  EXPECT_EQ(action::CancelByCloid::type, "cancelByCloid");
  EXPECT_EQ(action::ScheduleCancel::type, "scheduleCancel");
  EXPECT_EQ(action::Modify::type, "modify");
  EXPECT_EQ(action::BatchModify::type, "batchModify");
  EXPECT_EQ(action::TwapOrder::type, "twapOrder");
  EXPECT_EQ(action::TwapCancel::type, "twapCancel");
  EXPECT_EQ(action::TrailingStop::type, "trailingStop");
  EXPECT_EQ(action::UpdateLeverage::type, "updateLeverage");
  EXPECT_EQ(action::UpdateIsolatedMargin::type, "updateIsolatedMargin");
  EXPECT_EQ(action::TopUpIsolatedOnlyMargin::type, "topUpIsolatedOnlyMargin");
  EXPECT_EQ(action::SendAsset::type, "sendAsset");
  EXPECT_EQ(action::AgentSendAsset::type, "agentSendAsset");
  EXPECT_EQ(action::SendToEvmWithData::type, "sendToEvmWithData");
  EXPECT_EQ(action::UsdSend::type, "usdSend");
  EXPECT_EQ(action::SpotSend::type, "spotSend");
  EXPECT_EQ(action::Withdraw3::type, "withdraw3");
  EXPECT_EQ(action::UsdClassTransfer::type, "usdClassTransfer");
  EXPECT_EQ(action::VaultTransfer::type, "vaultTransfer");
  EXPECT_EQ(action::Hip3LiquidatorTransfer::type, "hip3LiquidatorTransfer");
  EXPECT_EQ(action::CreateSubAccount::type, "createSubAccount");
  EXPECT_EQ(action::SubAccountTransfer::type, "subAccountTransfer");
  EXPECT_EQ(action::SubAccountSpotTransfer::type, "subAccountSpotTransfer");
  EXPECT_EQ(action::CDeposit::type, "cDeposit");
  EXPECT_EQ(action::CDeposit2::type, "cDeposit2");
  EXPECT_EQ(action::CWithdraw::type, "cWithdraw");
  EXPECT_EQ(action::TokenDelegate::type, "tokenDelegate");
  EXPECT_EQ(action::ClaimRewards::type, "claimRewards");
  EXPECT_EQ(action::ApproveAgent::type, "approveAgent");
  EXPECT_EQ(action::ApproveBuilderFee::type, "approveBuilderFee");
  EXPECT_EQ(action::ReserveRequestWeight::type, "reserveRequestWeight");
  EXPECT_EQ(action::Noop::type, "noop");
  EXPECT_EQ(action::UserDexAbstraction::type, "userDexAbstraction");
  EXPECT_EQ(action::AgentEnableDexAbstraction::type, "agentEnableDexAbstraction");
  EXPECT_EQ(action::UserSetAbstraction::type, "userSetAbstraction");
  EXPECT_EQ(action::AgentSetAbstraction::type, "agentSetAbstraction");
  EXPECT_EQ(action::SetReferrer::type, "setReferrer");
  EXPECT_EQ(action::EvmUserModify::type, "evmUserModify");
  EXPECT_EQ(action::ValidatorL1Stream::type, "validatorL1Stream");
  EXPECT_EQ(action::AuthorizeAqav2Role::type, "authorizeAqav2Role");
  EXPECT_EQ(action::GossipPriorityBid::type, "gossipPriorityBid");
}

TEST(HlActionList, EveryActionIsAJsonObjectCarryingItsType)
{
  forEachAction(
      [&]<typename A>(std::type_identity<A>)
      {
        const std::string json = A{}.json(mainnet());
        const std::string typeKey = "\"type\":\"" + std::string{A::type} + "\"";
        EXPECT_TRUE(isJson(json)) << json;
        ASSERT_FALSE(json.empty()) << A::type;
        EXPECT_EQ(json.front(), '{') << json;
        EXPECT_EQ(json.back(), '}') << json;
        EXPECT_NE(json.find(typeKey), std::string::npos) << json;
      });
}

// An L1 action is the same bytes on both networks: the network enters its
// signature through the phantom agent, not through the action.
TEST(HlActionList, L1ActionsDoNotDependOnTheNetworkOrTheChainId)
{
  forEachAction(
      [&]<typename A>(std::type_identity<A>)
      {
        if (A::signing != Signing::L1)
        {
          return;
        }
        ActionContext other = testnet();
        other.nonceMs = kNonce;
        const std::string json = A{}.json(mainnet());
        EXPECT_EQ(json, A{}.json(other)) << A::type;
        EXPECT_EQ(json.find("hyperliquidChain"), std::string::npos) << json;
        EXPECT_EQ(json.find("signatureChainId"), std::string::npos) << json;
      });
}

// What a signer needs from a user-signed action: the network, the chain id
// of the signing domain, a value for every field of the EIP-712 struct, and
// the request's nonce under the struct's last field.
TEST(HlActionList, UserSignedActionsCarryTheirSigningInputs)
{
  int userSigned = 0;
  forEachAction(
      [&]<typename A>(std::type_identity<A>)
      {
        if constexpr (UserSignedAction<A>)
        {
          ++userSigned;
          const FieldList fields = fieldsOf<A>();
          ASSERT_GE(fields.size(), 2u) << A::type;
          EXPECT_EQ(fields.front(),
                    (std::pair<std::string_view, std::string_view>{"hyperliquidChain", "string"}))
              << A::type;
          const auto last = fields.back();
          EXPECT_TRUE(last.first == "nonce" || last.first == "time") << A::type;
          EXPECT_EQ(last.second, "uint64") << A::type;
          EXPECT_TRUE(std::string_view{A::primaryType}.starts_with("HyperliquidTransaction:"))
              << A::type;

          const std::string main = A{}.json(mainnet());
          const std::string test = A{}.json(testnet());
          EXPECT_NE(main.find(R"("hyperliquidChain":"Mainnet")"), std::string::npos) << main;
          EXPECT_NE(main.find(R"("signatureChainId":"0x66eee")"), std::string::npos) << main;
          EXPECT_NE(test.find(R"("hyperliquidChain":"Testnet")"), std::string::npos) << test;
          EXPECT_NE(test.find(R"("signatureChainId":"0xa4b1")"), std::string::npos) << test;

          const std::string nonceKey = "\"" + std::string{last.first} + "\":";
          EXPECT_NE(main.find(nonceKey + std::to_string(kNonce)), std::string::npos) << main;
          EXPECT_NE(test.find(nonceKey + std::to_string(kTestnetNonce)), std::string::npos) << test;

          for (const auto& [name, type] : fields)
          {
            EXPECT_NE(main.find("\"" + std::string{name} + "\":"), std::string::npos)
                << A::type << " has no value for the field " << name << ": " << main;
          }
        }
      });
  EXPECT_EQ(userSigned, 13);
}

TEST(HlWireDecimal, ZeroIsZero)
{
  EXPECT_EQ(wireDecimal(Price::fromRaw(0)), "0");
  EXPECT_EQ(wireDecimal(Quantity::fromRaw(0)), "0");
}

TEST(HlWireDecimal, IntegersHaveNoFractionAndNoDot)
{
  EXPECT_EQ(wireDecimal(Price::fromRaw(100'000'000)), "1");
  EXPECT_EQ(wireDecimal(Price::fromRaw(10'000'000'000)), "100");
  EXPECT_EQ(wireDecimal(Price::fromRaw(6'000'000'000'000)), "60000");
  EXPECT_EQ(wireDecimal(Quantity::fromRaw(100'000'000)), "1");
  EXPECT_EQ(wireDecimal(Quantity::fromRaw(1'000'000'000)), "10");
}

TEST(HlWireDecimal, TrailingZerosAreDropped)
{
  EXPECT_EQ(wireDecimal(Price::fromRaw(150'000'000)), "1.5");
  EXPECT_EQ(wireDecimal(Price::fromRaw(167'010'000'000)), "1670.1");
  EXPECT_EQ(wireDecimal(Price::fromRaw(189'140'000'000)), "1891.4");
  EXPECT_EQ(wireDecimal(Quantity::fromRaw(1'470'000)), "0.0147");
  EXPECT_EQ(wireDecimal(Quantity::fromRaw(2'000'000)), "0.02");
  EXPECT_EQ(wireDecimal(Quantity::fromRaw(10'000'000)), "0.1");
  // A zero inside the fraction is a digit, not padding.
  EXPECT_EQ(wireDecimal(Price::fromRaw(100'500'000)), "1.005");
  EXPECT_EQ(wireDecimal(Quantity::fromRaw(1'000'100'000)), "10.001");
}

TEST(HlWireDecimal, SmallestRepresentableValueKeepsAllEightDecimals)
{
  EXPECT_EQ(wireDecimal(Price::fromRaw(1)), "0.00000001");
  EXPECT_EQ(wireDecimal(Quantity::fromRaw(1)), "0.00000001");
  EXPECT_EQ(wireDecimal(Price::fromRaw(10)), "0.0000001");
  EXPECT_EQ(wireDecimal(Price::fromRaw(12'345'678)), "0.12345678");
  EXPECT_EQ(wireDecimal(Price::fromRaw(100'000'001)), "1.00000001");
}

TEST(HlWireDecimal, NegativeValuesCarryASign)
{
  EXPECT_EQ(wireDecimal(Price::fromRaw(-150'000'000)), "-1.5");
  EXPECT_EQ(wireDecimal(Price::fromRaw(-100'000'000)), "-1");
  EXPECT_EQ(wireDecimal(Price::fromRaw(-1)), "-0.00000001");
  EXPECT_EQ(wireDecimal(Quantity::fromRaw(-50'000'000)), "-0.5");
  EXPECT_EQ(wireDecimal(Quantity::fromRaw(-1'470'000)), "-0.0147");
}

TEST(HlWireDecimal, LargeValuesAreExact)
{
  EXPECT_EQ(wireDecimal(Price::fromRaw(12'345'678'912'345'678)), "123456789.12345678");
  EXPECT_EQ(wireDecimal(Price::fromRaw(1'000'000'000'000'000'000)), "10000000000");
  EXPECT_EQ(wireDecimal(Price::fromRaw(std::numeric_limits<int64_t>::max())),
            "92233720368.54775807");
  EXPECT_EQ(wireDecimal(Quantity::fromRaw(std::numeric_limits<int64_t>::max())),
            "92233720368.54775807");
  // The one value whose magnitude does not fit an int64.
  EXPECT_EQ(wireDecimal(Price::fromRaw(std::numeric_limits<int64_t>::min())),
            "-92233720368.54775808");
  EXPECT_EQ(wireDecimal(Quantity::fromRaw(std::numeric_limits<int64_t>::min())),
            "-92233720368.54775808");
}

TEST(HlWireDecimal, ReadsBackToTheSameValue)
{
  for (const int64_t raw : {int64_t{0}, int64_t{1}, int64_t{150'000'000}, int64_t{-1'470'000},
                            int64_t{12'345'678'912'345'678}, std::numeric_limits<int64_t>::max()})
  {
    const auto price = wireDecimal(Price::fromRaw(raw)).price();
    ASSERT_TRUE(price.has_value()) << raw;
    EXPECT_EQ(price->raw(), raw);
    const auto quantity = wireDecimal(Quantity::fromRaw(raw)).quantity();
    ASSERT_TRUE(quantity.has_value()) << raw;
    EXPECT_EQ(quantity->raw(), raw);
  }
}

// 1.5 held at a per-symbol scale of 1e6 has the raw 1500000, which read at
// the default scale is 0.015: written out it would be a hundred times off.
TEST(HlWireDecimal, ValueAtAnotherRuntimeScaleIsRefused)
{
#if LRVX_SCALE_CHECKS
  const Price price = Price::withScale(1'500'000, 1'000'000);
  const Quantity size = Quantity::withScale(1'500'000, 1'000'000);
  ASSERT_EQ(price.scale(), 1'000'000);
  EXPECT_TRUE(wireDecimal(price).empty()) << wireDecimal(price).text();
  EXPECT_TRUE(wireDecimal(size).empty()) << wireDecimal(size).text();

  // Rescaled to the default first, it is written.
  EXPECT_EQ(wireDecimal(price.rescale(1'000'000, Price::Scale)), "1.5");
  EXPECT_EQ(wireDecimal(size.rescale(1'000'000, Quantity::Scale)), "1.5");
  // A zero carries no scale worth refusing.
  EXPECT_EQ(wireDecimal(Price::withScale(0, 1'000'000)), "0");
#else
  GTEST_SKIP() << "the runtime scale is recorded only with LRVX_SCALE_CHECKS";
#endif
}

TEST(HlActionOrder, OneLimitOrder)
{
  action::Order a;
  a.orders.push_back(limitOrder(1, true, "100", "100"));
  EXPECT_EQ(
      a.json(mainnet()),
      R"({"type":"order","orders":[{"a":1,"b":true,"p":"100","s":"100","r":false,"t":{"limit":{"tif":"Gtc"}}}],"grouping":"na"})");
}

TEST(HlActionOrder, CloidIsTheLastKeyOfTheOrder)
{
  action::Order a;
  a.orders.push_back(limitOrder(1, true, "100", "100"));
  a.orders.back().cloid = "0x00000000000000000000000000000001";
  EXPECT_EQ(
      a.json(mainnet()),
      R"({"type":"order","orders":[{"a":1,"b":true,"p":"100","s":"100","r":false,"t":{"limit":{"tif":"Gtc"}},"c":"0x00000000000000000000000000000001"}],"grouping":"na"})");
}

// "builder" comes after "grouping".
TEST(HlActionOrder, EveryOptionalMember)
{
  action::Order a;
  a.orders.push_back(limitOrder(4, false, "1670.1", "0.0147", action::Tif::Alo));
  a.orders.back().reduceOnly = true;
  a.orders.back().cloid = kCloidMixed;

  action::OrderWire stop;
  stop.asset = 4;
  stop.isBuy = true;
  stop.price = dec("1800");
  stop.size = dec("0.0147");
  stop.reduceOnly = true;
  stop.type = action::TriggerOrderType{true, dec("1750.5"), action::Tpsl::Sl};
  a.orders.push_back(stop);

  a.grouping = action::Grouping::NormalTpsl;
  a.builder = action::Builder{kAddrMixed, 10, {action::SubBuilder{kAddr2Mixed, 50000}}};

  EXPECT_EQ(
      a.json(mainnet()),
      R"({"type":"order","orders":[)"
      R"({"a":4,"b":false,"p":"1670.1","s":"0.0147","r":true,"t":{"limit":{"tif":"Alo"}},"c":"0x1234567890abcdef1234567890abcdef"},)"
      R"({"a":4,"b":true,"p":"1800","s":"0.0147","r":true,"t":{"trigger":{"isMarket":true,"triggerPx":"1750.5","tpsl":"sl"}}})"
      R"(],"grouping":"normalTpsl",)"
      R"("builder":{"b":"0xabcdef0123456789abcdef0123456789abcdef01","f":10,"s":[{"b":"0xfedcba9876543210fedcba9876543210fedcba98","s":50000}]}})");
}

TEST(HlActionOrder, TimeInForceValues)
{
  for (const auto& [tif, text] :
       {std::pair{action::Tif::Alo, "Alo"}, std::pair{action::Tif::Ioc, "Ioc"},
        std::pair{action::Tif::Gtc, "Gtc"}})
  {
    action::Order a;
    a.orders.push_back(limitOrder(0, true, "60000", "0.001", tif));
    EXPECT_EQ(
        a.json(mainnet()),
        std::string{
            R"({"type":"order","orders":[{"a":0,"b":true,"p":"60000","s":"0.001","r":false,"t":{"limit":{"tif":")"} +
            text + R"("}}}],"grouping":"na"})");
  }
}

TEST(HlActionOrder, TriggerOrderTakeProfitLimit)
{
  action::Order a;
  action::OrderWire tp;
  tp.asset = 0;
  tp.isBuy = false;
  tp.price = dec("70000");
  tp.size = dec("0.001");
  tp.reduceOnly = true;
  tp.type = action::TriggerOrderType{false, dec("69000"), action::Tpsl::Tp};
  a.orders.push_back(tp);
  a.grouping = action::Grouping::PositionTpsl;
  EXPECT_EQ(
      a.json(mainnet()),
      R"({"type":"order","orders":[{"a":0,"b":false,"p":"70000","s":"0.001","r":true,"t":{"trigger":{"isMarket":false,"triggerPx":"69000","tpsl":"tp"}}}],"grouping":"positionTpsl"})");
}

TEST(HlActionOrder, PriorityTakesThePlaceOfTheGrouping)
{
  action::Order a;
  a.orders.push_back(limitOrder(0, true, "60000", "0.001", action::Tif::Ioc));
  a.grouping = action::OrderPriority{12345};
  EXPECT_EQ(
      a.json(mainnet()),
      R"({"type":"order","orders":[{"a":0,"b":true,"p":"60000","s":"0.001","r":false,"t":{"limit":{"tif":"Ioc"}}}],"grouping":{"p":12345}})");
}

TEST(HlActionOrder, BuilderWithoutSubBuildersHasNoSubBuilderKey)
{
  action::Order a;
  a.orders.push_back(limitOrder(1, true, "100", "100"));
  a.builder = action::Builder{kAddrMixed, 1, {}};
  EXPECT_EQ(
      a.json(mainnet()),
      R"({"type":"order","orders":[{"a":1,"b":true,"p":"100","s":"100","r":false,"t":{"limit":{"tif":"Gtc"}}}],"grouping":"na","builder":{"b":"0xabcdef0123456789abcdef0123456789abcdef01","f":1}})");
}

TEST(HlActionOrder, SeveralSubBuildersKeepTheirOrder)
{
  action::Order a;
  a.orders.push_back(limitOrder(1, true, "100", "100"));
  a.builder = action::Builder{
      kAddrLower, 100, {action::SubBuilder{kAddr2Mixed, 1}, action::SubBuilder{kAddrMixed, 99999}}};
  EXPECT_EQ(
      a.json(mainnet()),
      R"({"type":"order","orders":[{"a":1,"b":true,"p":"100","s":"100","r":false,"t":{"limit":{"tif":"Gtc"}}}],"grouping":"na",)"
      R"("builder":{"b":"0xabcdef0123456789abcdef0123456789abcdef01","f":100,"s":[{"b":"0xfedcba9876543210fedcba9876543210fedcba98","s":1},{"b":"0xabcdef0123456789abcdef0123456789abcdef01","s":99999}]}})");
}

TEST(HlActionOrder, NoOrders)
{
  EXPECT_EQ(action::Order{}.json(mainnet()), R"({"type":"order","orders":[],"grouping":"na"})");
}

TEST(HlActionCancel, OneCancel)
{
  action::Cancel a;
  a.cancels.push_back({1, 77738308});
  EXPECT_EQ(a.json(mainnet()), R"({"type":"cancel","cancels":[{"a":1,"o":77738308}]})");
}

TEST(HlActionCancel, SeveralCancelsWithTheFastFlag)
{
  action::Cancel a;
  a.cancels.push_back({1, 77738308});
  a.cancels.push_back({10000, 5});
  a.fast = true;
  EXPECT_EQ(a.json(mainnet()),
            R"({"type":"cancel","cancels":[{"a":1,"o":77738308},{"a":10000,"o":5}],"f":true})");
}

TEST(HlActionCancel, FastFalseIsNeverWritten)
{
  action::Cancel a;
  a.cancels.push_back({1, 2});
  a.fast = false;
  EXPECT_EQ(a.json(mainnet()).find("\"f\""), std::string::npos);

  action::CancelByCloid b;
  b.cancels.push_back({1, kCloidLower});
  b.fast = false;
  EXPECT_EQ(b.json(mainnet()).find("\"f\""), std::string::npos);
}

TEST(HlActionCancel, OrderIdsBeyondThirtyTwoBits)
{
  action::Cancel a;
  a.cancels.push_back({0, 123456789012345ULL});
  EXPECT_EQ(a.json(mainnet()), R"({"type":"cancel","cancels":[{"a":0,"o":123456789012345}]})");
}

TEST(HlActionCancelByCloid, OneCancel)
{
  action::CancelByCloid a;
  a.cancels.push_back({1, kCloidMixed});
  EXPECT_EQ(
      a.json(mainnet()),
      R"({"type":"cancelByCloid","cancels":[{"asset":1,"cloid":"0x1234567890abcdef1234567890abcdef"}]})");
}

TEST(HlActionCancelByCloid, SeveralCancelsWithTheFastFlag)
{
  action::CancelByCloid a;
  a.cancels.push_back({1, kCloidLower});
  a.cancels.push_back({10000, "0x00000000000000000000000000000001"});
  a.fast = true;
  EXPECT_EQ(
      a.json(mainnet()),
      R"({"type":"cancelByCloid","cancels":[{"asset":1,"cloid":"0x1234567890abcdef1234567890abcdef"},{"asset":10000,"cloid":"0x00000000000000000000000000000001"}],"f":true})");
}

TEST(HlActionScheduleCancel, WithoutTimeRemovesTheSchedule)
{
  EXPECT_EQ(action::ScheduleCancel{}.json(mainnet()), R"({"type":"scheduleCancel"})");
}

TEST(HlActionScheduleCancel, WithTime)
{
  action::ScheduleCancel a;
  a.time = 1716531071415ULL;
  EXPECT_EQ(a.json(mainnet()), R"({"type":"scheduleCancel","time":1716531071415})");
}

TEST(HlActionModify, ByOrderId)
{
  action::Modify a;
  a.oid = uint64_t{77738308};
  a.order = limitOrder(1, true, "100", "100");
  EXPECT_EQ(
      a.json(mainnet()),
      R"({"type":"modify","oid":77738308,"order":{"a":1,"b":true,"p":"100","s":"100","r":false,"t":{"limit":{"tif":"Gtc"}}}})");
}

TEST(HlActionModify, ByCloidWithEveryOptionalMember)
{
  action::Modify a;
  a.oid = std::string{kCloidMixed};
  a.order = limitOrder(1, true, "100", "100", action::Tif::Alo);
  a.order.cloid = "0x00000000000000000000000000000001";
  a.alwaysPlace = true;
  EXPECT_EQ(
      a.json(mainnet()),
      R"({"type":"modify","oid":"0x1234567890abcdef1234567890abcdef","order":{"a":1,"b":true,"p":"100","s":"100","r":false,"t":{"limit":{"tif":"Alo"}},"c":"0x00000000000000000000000000000001"},"a":true})");
}

TEST(HlActionModify, AlwaysPlaceFalseIsNeverWritten)
{
  action::Modify a;
  a.oid = uint64_t{1};
  a.order = limitOrder(1, true, "100", "100");
  a.alwaysPlace = false;
  // The order's own "a" (the asset) is there; a second one would be the flag.
  const std::string json = a.json(mainnet());
  EXPECT_EQ(json.find("\"a\":"), json.rfind("\"a\":")) << json;

  action::BatchModify b;
  b.modifies.push_back({uint64_t{1}, limitOrder(1, true, "100", "100")});
  b.alwaysPlace = false;
  const std::string batch = b.json(mainnet());
  EXPECT_EQ(batch.find("\"a\":"), batch.rfind("\"a\":")) << batch;
}

TEST(HlActionBatchModify, OneModify)
{
  action::BatchModify a;
  a.modifies.push_back({uint64_t{77738308}, limitOrder(1, true, "100", "100")});
  EXPECT_EQ(
      a.json(mainnet()),
      R"({"type":"batchModify","modifies":[{"oid":77738308,"order":{"a":1,"b":true,"p":"100","s":"100","r":false,"t":{"limit":{"tif":"Gtc"}}}}]})");
}

TEST(HlActionBatchModify, SeveralModifiesWithEveryOptionalMember)
{
  action::BatchModify a;
  a.modifies.push_back({uint64_t{77738308}, limitOrder(1, true, "100", "100")});

  action::OrderWire stop;
  stop.asset = 4;
  stop.isBuy = false;
  stop.price = dec("1500");
  stop.size = dec("0.5");
  stop.reduceOnly = true;
  stop.type = action::TriggerOrderType{true, dec("1550"), action::Tpsl::Sl};
  stop.cloid = kCloidMixed;
  a.modifies.push_back({std::string{kCloidMixed}, stop});
  a.alwaysPlace = true;

  EXPECT_EQ(
      a.json(mainnet()),
      R"({"type":"batchModify","modifies":[)"
      R"({"oid":77738308,"order":{"a":1,"b":true,"p":"100","s":"100","r":false,"t":{"limit":{"tif":"Gtc"}}}},)"
      R"({"oid":"0x1234567890abcdef1234567890abcdef","order":{"a":4,"b":false,"p":"1500","s":"0.5","r":true,"t":{"trigger":{"isMarket":true,"triggerPx":"1550","tpsl":"sl"}},"c":"0x1234567890abcdef1234567890abcdef"}})"
      R"(],"a":true})");
}

TEST(HlActionTwapOrder, Body)
{
  action::TwapOrder a;
  a.asset = 0;
  a.isBuy = true;
  a.size = dec("1.5");
  a.reduceOnly = false;
  a.minutes = 30;
  a.randomize = true;
  EXPECT_EQ(a.json(mainnet()),
            R"({"type":"twapOrder","twap":{"a":0,"b":true,"s":"1.5","r":false,"m":30,"t":true}})");
}

TEST(HlActionTwapOrder, TheOtherValueOfEveryFlag)
{
  action::TwapOrder a;
  a.asset = 10000;
  a.isBuy = false;
  a.size = dec("250");
  a.reduceOnly = true;
  a.minutes = 1440;
  a.randomize = false;
  EXPECT_EQ(
      a.json(mainnet()),
      R"({"type":"twapOrder","twap":{"a":10000,"b":false,"s":"250","r":true,"m":1440,"t":false}})");
}

TEST(HlActionTwapCancel, Body)
{
  action::TwapCancel a;
  a.asset = 0;
  a.twapId = 77738308;
  EXPECT_EQ(a.json(mainnet()), R"({"type":"twapCancel","a":0,"t":77738308})");
}

TEST(HlActionTrailingStop, PercentRetracementWithoutActivationWritesNull)
{
  action::TrailingStop a;
  a.asset = 0;
  a.isBuy = false;
  a.sz = dec("0.5");
  a.reduceOnly = true;
  a.retracement = action::RetracementPct{"1.234%"};
  EXPECT_EQ(
      a.json(mainnet()),
      R"({"type":"trailingStop","asset":0,"isBuy":false,"sz":"0.5","reduceOnly":true,"retracement":{"pct":"1.234%"},"activationPx":null})");
}

TEST(HlActionTrailingStop, PriceRetracementWithActivation)
{
  action::TrailingStop a;
  a.asset = 3;
  a.isBuy = true;
  a.sz = dec("0.5");
  a.reduceOnly = false;
  a.retracement = action::RetracementPx{dec("250")};
  a.activationPx = dec("65000");
  EXPECT_EQ(
      a.json(mainnet()),
      R"({"type":"trailingStop","asset":3,"isBuy":true,"sz":"0.5","reduceOnly":false,"retracement":{"px":"250"},"activationPx":"65000"})");
}

TEST(HlActionUpdateLeverage, Cross)
{
  action::UpdateLeverage a;
  a.asset = 1;
  a.isCross = true;
  a.leverage = 20;
  EXPECT_EQ(a.json(mainnet()),
            R"({"type":"updateLeverage","asset":1,"isCross":true,"leverage":20})");
}

TEST(HlActionUpdateLeverage, Isolated)
{
  action::UpdateLeverage a;
  a.asset = 110000;
  a.isCross = false;
  a.leverage = 3;
  EXPECT_EQ(a.json(mainnet()),
            R"({"type":"updateLeverage","asset":110000,"isCross":false,"leverage":3})");
}

TEST(HlActionUpdateIsolatedMargin, AddOneDollar)
{
  action::UpdateIsolatedMargin a;
  a.asset = 1;
  a.ntli = 1'000'000;
  EXPECT_EQ(a.json(mainnet()),
            R"({"type":"updateIsolatedMargin","asset":1,"isBuy":true,"ntli":1000000})");
}

TEST(HlActionUpdateIsolatedMargin, RemoveIsANegativeAmount)
{
  action::UpdateIsolatedMargin a;
  a.asset = 1;
  a.isBuy = false;
  a.ntli = -2'500'000;
  EXPECT_EQ(a.json(mainnet()),
            R"({"type":"updateIsolatedMargin","asset":1,"isBuy":false,"ntli":-2500000})");
}

TEST(HlActionTopUpIsolatedOnlyMargin, LeverageIsADecimalString)
{
  action::TopUpIsolatedOnlyMargin a;
  a.asset = 1;
  a.leverage = dec("3.5");
  EXPECT_EQ(a.json(mainnet()), R"({"type":"topUpIsolatedOnlyMargin","asset":1,"leverage":"3.5"})");
}

TEST(HlActionSendAsset, FromTheAccountItselfOnMainnet)
{
  action::SendAsset a;
  a.destination = kAddrMixed;
  a.sourceDex = "";
  a.destinationDex = "spot";
  a.token = kToken;
  a.amount = dec("0.01");
  EXPECT_EQ(
      a.json(mainnet()),
      R"({"type":"sendAsset","destination":"0xabcdef0123456789abcdef0123456789abcdef01","sourceDex":"","destinationDex":"spot","token":"PURR:0xc4bf3f870c0e9465323c0b6ed28096c2","amount":"0.01","fromSubAccount":"","nonce":1716531066415,"signatureChainId":"0x66eee","hyperliquidChain":"Mainnet"})");
}

TEST(HlActionSendAsset, FromASubAccountOnTestnet)
{
  action::SendAsset a;
  a.destination = kAddrMixed;
  a.sourceDex = "xyz";
  a.destinationDex = "";
  a.token = kToken;
  a.amount = dec("12.5");
  a.fromSubAccount = kAddr2Mixed;
  EXPECT_EQ(
      a.json(testnet()),
      R"({"type":"sendAsset","destination":"0xabcdef0123456789abcdef0123456789abcdef01","sourceDex":"xyz","destinationDex":"","token":"PURR:0xc4bf3f870c0e9465323c0b6ed28096c2","amount":"12.5","fromSubAccount":"0xfedcba9876543210fedcba9876543210fedcba98","nonce":1700000000123,"signatureChainId":"0xa4b1","hyperliquidChain":"Testnet"})");
}

TEST(HlActionSendAsset, Eip712Struct)
{
  EXPECT_EQ(action::SendAsset::primaryType, "HyperliquidTransaction:SendAsset");
  EXPECT_EQ(fieldsOf<action::SendAsset>(), (FieldList{{"hyperliquidChain", "string"},
                                                      {"destination", "string"},
                                                      {"sourceDex", "string"},
                                                      {"destinationDex", "string"},
                                                      {"token", "string"},
                                                      {"amount", "string"},
                                                      {"fromSubAccount", "string"},
                                                      {"nonce", "uint64"}}));
}

TEST(HlActionAgentSendAsset, FromTheAccountItself)
{
  action::AgentSendAsset a;
  a.destination = kAddrMixed;
  a.sourceDex = "";
  a.destinationDex = "spot";
  a.token = kToken;
  a.amount = dec("0.01");
  EXPECT_EQ(
      a.json(mainnet()),
      R"({"type":"agentSendAsset","destination":"0xabcdef0123456789abcdef0123456789abcdef01","sourceDex":"","destinationDex":"spot","token":"PURR:0xc4bf3f870c0e9465323c0b6ed28096c2","amount":"0.01","fromSubAccount":"","nonce":1716531066415})");
}

TEST(HlActionAgentSendAsset, FromASubAccountWithAnotherNonce)
{
  action::AgentSendAsset a;
  a.destination = kAddrMixed;
  a.sourceDex = "spot";
  a.destinationDex = "xyz";
  a.token = kToken;
  a.amount = dec("7");
  a.fromSubAccount = kAddr2Mixed;
  EXPECT_EQ(
      a.json(mainnet(42)),
      R"({"type":"agentSendAsset","destination":"0xabcdef0123456789abcdef0123456789abcdef01","sourceDex":"spot","destinationDex":"xyz","token":"PURR:0xc4bf3f870c0e9465323c0b6ed28096c2","amount":"7","fromSubAccount":"0xfedcba9876543210fedcba9876543210fedcba98","nonce":42})");
}

TEST(HlActionSendToEvmWithData, HexRecipientOnMainnet)
{
  action::SendToEvmWithData a;
  a.token = kToken;
  a.amount = dec("0.01");
  a.sourceDex = "spot";
  a.destinationRecipient = kAddrMixed;
  a.addressEncoding = action::AddressEncoding::Hex;
  a.destinationChainId = 42161;
  a.gasLimit = 200000;
  EXPECT_EQ(
      a.json(mainnet()),
      R"({"type":"sendToEvmWithData","signatureChainId":"0x66eee","hyperliquidChain":"Mainnet","token":"PURR:0xc4bf3f870c0e9465323c0b6ed28096c2","amount":"0.01","sourceDex":"spot","destinationRecipient":"0xabcdef0123456789abcdef0123456789abcdef01","addressEncoding":"hex","destinationChainId":42161,"gasLimit":200000,"data":"0x","nonce":1716531066415})");
}

// A base58 recipient is case-sensitive and must reach the venue untouched.
TEST(HlActionSendToEvmWithData, Base58RecipientWithDataOnTestnet)
{
  action::SendToEvmWithData a;
  a.token = kToken;
  a.amount = dec("3");
  a.sourceDex = "";
  a.destinationRecipient = "7EcDhSYGxXyscszYEp35KHN8vvw3svAuLKTzXwCFLtV";
  a.addressEncoding = action::AddressEncoding::Base58;
  a.destinationChainId = 4294967295u;
  a.gasLimit = 5'000'000'000ULL;
  a.data = "0xdeadbeef";
  EXPECT_EQ(
      a.json(testnet()),
      R"({"type":"sendToEvmWithData","signatureChainId":"0xa4b1","hyperliquidChain":"Testnet","token":"PURR:0xc4bf3f870c0e9465323c0b6ed28096c2","amount":"3","sourceDex":"","destinationRecipient":"7EcDhSYGxXyscszYEp35KHN8vvw3svAuLKTzXwCFLtV","addressEncoding":"base58","destinationChainId":4294967295,"gasLimit":5000000000,"data":"0xdeadbeef","nonce":1700000000123})");
}

TEST(HlActionSendToEvmWithData, Eip712Struct)
{
  EXPECT_EQ(action::SendToEvmWithData::primaryType, "HyperliquidTransaction:SendToEvmWithData");
  EXPECT_EQ(fieldsOf<action::SendToEvmWithData>(), (FieldList{{"hyperliquidChain", "string"},
                                                              {"token", "string"},
                                                              {"amount", "string"},
                                                              {"sourceDex", "string"},
                                                              {"destinationRecipient", "string"},
                                                              {"addressEncoding", "string"},
                                                              {"destinationChainId", "uint32"},
                                                              {"gasLimit", "uint64"},
                                                              {"data", "bytes"},
                                                              {"nonce", "uint64"}}));
}

TEST(HlActionUsdSend, Mainnet)
{
  action::UsdSend a;
  a.destination = kAddrMixed;
  a.amount = dec("1");
  EXPECT_EQ(
      a.json(mainnet()),
      R"({"destination":"0xabcdef0123456789abcdef0123456789abcdef01","amount":"1","time":1716531066415,"type":"usdSend","signatureChainId":"0x66eee","hyperliquidChain":"Mainnet"})");
}

TEST(HlActionUsdSend, Testnet)
{
  action::UsdSend a;
  a.destination = kAddr2Mixed;
  a.amount = dec("1234.56");
  EXPECT_EQ(
      a.json(testnet()),
      R"({"destination":"0xfedcba9876543210fedcba9876543210fedcba98","amount":"1234.56","time":1700000000123,"type":"usdSend","signatureChainId":"0xa4b1","hyperliquidChain":"Testnet"})");
}

TEST(HlActionUsdSend, Eip712Struct)
{
  EXPECT_EQ(action::UsdSend::primaryType, "HyperliquidTransaction:UsdSend");
  EXPECT_EQ(fieldsOf<action::UsdSend>(), (FieldList{{"hyperliquidChain", "string"},
                                                    {"destination", "string"},
                                                    {"amount", "string"},
                                                    {"time", "uint64"}}));
}

TEST(HlActionSpotSend, Mainnet)
{
  action::SpotSend a;
  a.destination = kAddrMixed;
  a.token = "PURR:0xc1fb593aeffbeb02f85e0308e9956a90";
  a.amount = dec("0.1");
  EXPECT_EQ(
      a.json(mainnet()),
      R"({"destination":"0xabcdef0123456789abcdef0123456789abcdef01","amount":"0.1","token":"PURR:0xc1fb593aeffbeb02f85e0308e9956a90","time":1716531066415,"type":"spotSend","signatureChainId":"0x66eee","hyperliquidChain":"Mainnet"})");
}

TEST(HlActionSpotSend, Testnet)
{
  action::SpotSend a;
  a.destination = kAddr2Mixed;
  a.token = kToken;
  a.amount = dec("25");
  EXPECT_EQ(
      a.json(testnet()),
      R"({"destination":"0xfedcba9876543210fedcba9876543210fedcba98","amount":"25","token":"PURR:0xc4bf3f870c0e9465323c0b6ed28096c2","time":1700000000123,"type":"spotSend","signatureChainId":"0xa4b1","hyperliquidChain":"Testnet"})");
}

TEST(HlActionSpotSend, Eip712Struct)
{
  EXPECT_EQ(action::SpotSend::primaryType, "HyperliquidTransaction:SpotSend");
  EXPECT_EQ(fieldsOf<action::SpotSend>(), (FieldList{{"hyperliquidChain", "string"},
                                                     {"destination", "string"},
                                                     {"token", "string"},
                                                     {"amount", "string"},
                                                     {"time", "uint64"}}));
}

TEST(HlActionWithdraw3, Mainnet)
{
  action::Withdraw3 a;
  a.destination = kAddrMixed;
  a.amount = dec("100");
  EXPECT_EQ(
      a.json(mainnet()),
      R"({"destination":"0xabcdef0123456789abcdef0123456789abcdef01","amount":"100","time":1716531066415,"type":"withdraw3","signatureChainId":"0x66eee","hyperliquidChain":"Mainnet"})");
}

TEST(HlActionWithdraw3, Testnet)
{
  action::Withdraw3 a;
  a.destination = kAddr2Mixed;
  a.amount = dec("5.5");
  EXPECT_EQ(
      a.json(testnet()),
      R"({"destination":"0xfedcba9876543210fedcba9876543210fedcba98","amount":"5.5","time":1700000000123,"type":"withdraw3","signatureChainId":"0xa4b1","hyperliquidChain":"Testnet"})");
}

// The struct is named Withdraw, not Withdraw3.
TEST(HlActionWithdraw3, Eip712Struct)
{
  EXPECT_EQ(action::Withdraw3::primaryType, "HyperliquidTransaction:Withdraw");
  EXPECT_EQ(fieldsOf<action::Withdraw3>(), (FieldList{{"hyperliquidChain", "string"},
                                                      {"destination", "string"},
                                                      {"amount", "string"},
                                                      {"time", "uint64"}}));
}

TEST(HlActionUsdClassTransfer, SpotToPerpOnMainnet)
{
  action::UsdClassTransfer a;
  a.amount = dec("1");
  a.toPerp = true;
  EXPECT_EQ(
      a.json(mainnet()),
      R"({"type":"usdClassTransfer","amount":"1","toPerp":true,"nonce":1716531066415,"signatureChainId":"0x66eee","hyperliquidChain":"Mainnet"})");
}

TEST(HlActionUsdClassTransfer, ForASubAccountOnTestnet)
{
  action::UsdClassTransfer a;
  a.amount = dec("12.5");
  a.toPerp = false;
  a.subaccount = kAddrMixed;
  EXPECT_EQ(
      a.json(testnet()),
      R"({"type":"usdClassTransfer","amount":"12.5 subaccount:0xabcdef0123456789abcdef0123456789abcdef01","toPerp":false,"nonce":1700000000123,"signatureChainId":"0xa4b1","hyperliquidChain":"Testnet"})");
}

// An empty subaccount names no subaccount: "1 subaccount:" would be no
// address at all.
TEST(HlActionUsdClassTransfer, EmptySubAccountIsTheAccountItself)
{
  action::UsdClassTransfer a;
  a.amount = dec("1");
  a.toPerp = true;
  a.subaccount = "";
  EXPECT_EQ(
      a.json(mainnet()),
      R"({"type":"usdClassTransfer","amount":"1","toPerp":true,"nonce":1716531066415,"signatureChainId":"0x66eee","hyperliquidChain":"Mainnet"})");
}

TEST(HlActionUsdClassTransfer, Eip712Struct)
{
  EXPECT_EQ(action::UsdClassTransfer::primaryType, "HyperliquidTransaction:UsdClassTransfer");
  EXPECT_EQ(fieldsOf<action::UsdClassTransfer>(), (FieldList{{"hyperliquidChain", "string"},
                                                             {"amount", "string"},
                                                             {"toPerp", "bool"},
                                                             {"nonce", "uint64"}}));
}

TEST(HlActionVaultTransfer, Deposit)
{
  action::VaultTransfer a;
  a.vaultAddress = kAddrMixed;
  a.isDeposit = true;
  a.usd = 5'000'000;
  EXPECT_EQ(
      a.json(mainnet()),
      R"({"type":"vaultTransfer","vaultAddress":"0xabcdef0123456789abcdef0123456789abcdef01","isDeposit":true,"usd":5000000})");
}

TEST(HlActionVaultTransfer, Withdraw)
{
  action::VaultTransfer a;
  a.vaultAddress = kAddr2Mixed;
  a.isDeposit = false;
  a.usd = 123'456'789'012ULL;
  EXPECT_EQ(
      a.json(mainnet()),
      R"({"type":"vaultTransfer","vaultAddress":"0xfedcba9876543210fedcba9876543210fedcba98","isDeposit":false,"usd":123456789012})");
}

TEST(HlActionHip3LiquidatorTransfer, Deposit)
{
  action::Hip3LiquidatorTransfer a;
  a.dex = "xyz";
  a.ntl = 1'000'000'000;
  a.isDeposit = true;
  EXPECT_EQ(a.json(mainnet()),
            R"({"type":"hip3LiquidatorTransfer","dex":"xyz","ntl":1000000000,"isDeposit":true})");
}

TEST(HlActionHip3LiquidatorTransfer, Withdraw)
{
  action::Hip3LiquidatorTransfer a;
  a.dex = "test";
  a.ntl = 25'000'000'000ULL;
  a.isDeposit = false;
  EXPECT_EQ(
      a.json(mainnet()),
      R"({"type":"hip3LiquidatorTransfer","dex":"test","ntl":25000000000,"isDeposit":false})");
}

TEST(HlActionCreateSubAccount, Body)
{
  action::CreateSubAccount a;
  a.name = "example";
  EXPECT_EQ(a.json(mainnet()), R"({"type":"createSubAccount","name":"example"})");
}

TEST(HlActionCreateSubAccount, NameIsEscaped)
{
  action::CreateSubAccount a;
  a.name = "a\"b\\c";
  EXPECT_EQ(a.json(mainnet()), R"({"type":"createSubAccount","name":"a\"b\\c"})");
}

TEST(HlActionSubAccountTransfer, Deposit)
{
  action::SubAccountTransfer a;
  a.subAccountUser = kAddrMixed;
  a.isDeposit = true;
  a.usd = 1'000'000;
  EXPECT_EQ(
      a.json(mainnet()),
      R"({"type":"subAccountTransfer","subAccountUser":"0xabcdef0123456789abcdef0123456789abcdef01","isDeposit":true,"usd":1000000})");
}

TEST(HlActionSubAccountTransfer, Withdraw)
{
  action::SubAccountTransfer a;
  a.subAccountUser = kAddr2Mixed;
  a.isDeposit = false;
  a.usd = 1;
  EXPECT_EQ(
      a.json(mainnet()),
      R"({"type":"subAccountTransfer","subAccountUser":"0xfedcba9876543210fedcba9876543210fedcba98","isDeposit":false,"usd":1})");
}

TEST(HlActionSubAccountSpotTransfer, Deposit)
{
  action::SubAccountSpotTransfer a;
  a.subAccountUser = kAddrMixed;
  a.isDeposit = true;
  a.token = kToken;
  a.amount = dec("1.23");
  EXPECT_EQ(
      a.json(mainnet()),
      R"({"type":"subAccountSpotTransfer","subAccountUser":"0xabcdef0123456789abcdef0123456789abcdef01","isDeposit":true,"token":"PURR:0xc4bf3f870c0e9465323c0b6ed28096c2","amount":"1.23"})");
}

TEST(HlActionSubAccountSpotTransfer, Withdraw)
{
  action::SubAccountSpotTransfer a;
  a.subAccountUser = kAddr2Mixed;
  a.isDeposit = false;
  a.token = kToken;
  a.amount = dec("400");
  EXPECT_EQ(
      a.json(mainnet()),
      R"({"type":"subAccountSpotTransfer","subAccountUser":"0xfedcba9876543210fedcba9876543210fedcba98","isDeposit":false,"token":"PURR:0xc4bf3f870c0e9465323c0b6ed28096c2","amount":"400"})");
}

TEST(HlActionCDeposit, Mainnet)
{
  action::CDeposit a;
  a.wei = 100'000'000;
  EXPECT_EQ(
      a.json(mainnet()),
      R"({"type":"cDeposit","signatureChainId":"0x66eee","hyperliquidChain":"Mainnet","wei":100000000,"nonce":1716531066415})");
}

TEST(HlActionCDeposit, Testnet)
{
  action::CDeposit a;
  a.wei = 1;
  EXPECT_EQ(
      a.json(testnet()),
      R"({"type":"cDeposit","signatureChainId":"0xa4b1","hyperliquidChain":"Testnet","wei":1,"nonce":1700000000123})");
}

TEST(HlActionCDeposit, Eip712Struct)
{
  EXPECT_EQ(action::CDeposit::primaryType, "HyperliquidTransaction:CDeposit");
  EXPECT_EQ(fieldsOf<action::CDeposit>(),
            (FieldList{{"hyperliquidChain", "string"}, {"wei", "uint64"}, {"nonce", "uint64"}}));
}

TEST(HlActionCDeposit2, Body)
{
  action::CDeposit2 a;
  a.wei = 100'000'000;
  EXPECT_EQ(a.json(mainnet()), R"({"type":"cDeposit2","wei":100000000})");
}

TEST(HlActionCWithdraw, Mainnet)
{
  action::CWithdraw a;
  a.wei = 100'000'000;
  EXPECT_EQ(
      a.json(mainnet()),
      R"({"type":"cWithdraw","signatureChainId":"0x66eee","hyperliquidChain":"Mainnet","wei":100000000,"nonce":1716531066415})");
}

TEST(HlActionCWithdraw, Testnet)
{
  action::CWithdraw a;
  a.wei = 18'446'744'073'709'551'615ULL;
  EXPECT_EQ(
      a.json(testnet()),
      R"({"type":"cWithdraw","signatureChainId":"0xa4b1","hyperliquidChain":"Testnet","wei":18446744073709551615,"nonce":1700000000123})");
}

TEST(HlActionCWithdraw, Eip712Struct)
{
  EXPECT_EQ(action::CWithdraw::primaryType, "HyperliquidTransaction:CWithdraw");
  EXPECT_EQ(fieldsOf<action::CWithdraw>(),
            (FieldList{{"hyperliquidChain", "string"}, {"wei", "uint64"}, {"nonce", "uint64"}}));
}

TEST(HlActionTokenDelegate, DelegateOnMainnet)
{
  action::TokenDelegate a;
  a.validator = kAddrMixed;
  a.wei = 100'000'000;
  a.isUndelegate = false;
  EXPECT_EQ(
      a.json(mainnet()),
      R"({"validator":"0xabcdef0123456789abcdef0123456789abcdef01","wei":100000000,"isUndelegate":false,"nonce":1716531066415,"type":"tokenDelegate","signatureChainId":"0x66eee","hyperliquidChain":"Mainnet"})");
}

TEST(HlActionTokenDelegate, UndelegateOnTestnet)
{
  action::TokenDelegate a;
  a.validator = kAddr2Mixed;
  a.wei = 5;
  a.isUndelegate = true;
  EXPECT_EQ(
      a.json(testnet()),
      R"({"validator":"0xfedcba9876543210fedcba9876543210fedcba98","wei":5,"isUndelegate":true,"nonce":1700000000123,"type":"tokenDelegate","signatureChainId":"0xa4b1","hyperliquidChain":"Testnet"})");
}

TEST(HlActionTokenDelegate, Eip712Struct)
{
  EXPECT_EQ(action::TokenDelegate::primaryType, "HyperliquidTransaction:TokenDelegate");
  EXPECT_EQ(fieldsOf<action::TokenDelegate>(), (FieldList{{"hyperliquidChain", "string"},
                                                          {"validator", "address"},
                                                          {"wei", "uint64"},
                                                          {"isUndelegate", "bool"},
                                                          {"nonce", "uint64"}}));
}

TEST(HlActionClaimRewards, Body)
{
  EXPECT_EQ(action::ClaimRewards{}.json(mainnet()), R"({"type":"claimRewards"})");
}

TEST(HlActionApproveAgent, UnnamedOnMainnet)
{
  action::ApproveAgent a;
  a.agentAddress = kAddrMixed;
  EXPECT_EQ(
      a.json(mainnet()),
      R"({"type":"approveAgent","agentAddress":"0xabcdef0123456789abcdef0123456789abcdef01","agentName":"","nonce":1716531066415,"signatureChainId":"0x66eee","hyperliquidChain":"Mainnet"})");
}

TEST(HlActionApproveAgent, NamedWithExpiryOnTestnet)
{
  action::ApproveAgent a;
  a.agentAddress = kAddr2Mixed;
  a.agentName = "bot valid_until 1716617466415";
  EXPECT_EQ(
      a.json(testnet()),
      R"({"type":"approveAgent","agentAddress":"0xfedcba9876543210fedcba9876543210fedcba98","agentName":"bot valid_until 1716617466415","nonce":1700000000123,"signatureChainId":"0xa4b1","hyperliquidChain":"Testnet"})");
}

TEST(HlActionApproveAgent, Eip712Struct)
{
  EXPECT_EQ(action::ApproveAgent::primaryType, "HyperliquidTransaction:ApproveAgent");
  EXPECT_EQ(fieldsOf<action::ApproveAgent>(), (FieldList{{"hyperliquidChain", "string"},
                                                         {"agentAddress", "address"},
                                                         {"agentName", "string"},
                                                         {"nonce", "uint64"}}));
}

TEST(HlActionApproveBuilderFee, Mainnet)
{
  action::ApproveBuilderFee a;
  a.maxFeeRate = "0.001%";
  a.builder = kAddrMixed;
  EXPECT_EQ(
      a.json(mainnet()),
      R"({"maxFeeRate":"0.001%","builder":"0xabcdef0123456789abcdef0123456789abcdef01","nonce":1716531066415,"type":"approveBuilderFee","signatureChainId":"0x66eee","hyperliquidChain":"Mainnet"})");
}

TEST(HlActionApproveBuilderFee, Testnet)
{
  action::ApproveBuilderFee a;
  a.maxFeeRate = "1%";
  a.builder = kAddr2Mixed;
  EXPECT_EQ(
      a.json(testnet()),
      R"({"maxFeeRate":"1%","builder":"0xfedcba9876543210fedcba9876543210fedcba98","nonce":1700000000123,"type":"approveBuilderFee","signatureChainId":"0xa4b1","hyperliquidChain":"Testnet"})");
}

TEST(HlActionApproveBuilderFee, Eip712Struct)
{
  EXPECT_EQ(action::ApproveBuilderFee::primaryType, "HyperliquidTransaction:ApproveBuilderFee");
  EXPECT_EQ(fieldsOf<action::ApproveBuilderFee>(), (FieldList{{"hyperliquidChain", "string"},
                                                              {"maxFeeRate", "string"},
                                                              {"builder", "address"},
                                                              {"nonce", "uint64"}}));
}

TEST(HlActionReserveRequestWeight, ForTheAccountItselfHasNoDestinationKey)
{
  action::ReserveRequestWeight a;
  a.weight = 100;
  EXPECT_EQ(a.json(mainnet()), R"({"type":"reserveRequestWeight","weight":100})");
}

TEST(HlActionReserveRequestWeight, ForAnotherUser)
{
  action::ReserveRequestWeight a;
  a.weight = 2500;
  a.destination = kAddrMixed;
  EXPECT_EQ(
      a.json(mainnet()),
      R"({"type":"reserveRequestWeight","weight":2500,"destination":"0xabcdef0123456789abcdef0123456789abcdef01"})");
}

TEST(HlActionNoop, Body) { EXPECT_EQ(action::Noop{}.json(mainnet()), R"({"type":"noop"})"); }

TEST(HlActionUserDexAbstraction, EnableOnMainnet)
{
  action::UserDexAbstraction a;
  a.user = kAddrMixed;
  a.enabled = true;
  EXPECT_EQ(
      a.json(mainnet()),
      R"({"type":"userDexAbstraction","user":"0xabcdef0123456789abcdef0123456789abcdef01","enabled":true,"nonce":1716531066415,"signatureChainId":"0x66eee","hyperliquidChain":"Mainnet"})");
}

TEST(HlActionUserDexAbstraction, DisableOnTestnet)
{
  action::UserDexAbstraction a;
  a.user = kAddr2Mixed;
  a.enabled = false;
  EXPECT_EQ(
      a.json(testnet()),
      R"({"type":"userDexAbstraction","user":"0xfedcba9876543210fedcba9876543210fedcba98","enabled":false,"nonce":1700000000123,"signatureChainId":"0xa4b1","hyperliquidChain":"Testnet"})");
}

TEST(HlActionUserDexAbstraction, Eip712Struct)
{
  EXPECT_EQ(action::UserDexAbstraction::primaryType, "HyperliquidTransaction:UserDexAbstraction");
  EXPECT_EQ(fieldsOf<action::UserDexAbstraction>(), (FieldList{{"hyperliquidChain", "string"},
                                                               {"user", "address"},
                                                               {"enabled", "bool"},
                                                               {"nonce", "uint64"}}));
}

TEST(HlActionAgentEnableDexAbstraction, Body)
{
  EXPECT_EQ(action::AgentEnableDexAbstraction{}.json(mainnet()),
            R"({"type":"agentEnableDexAbstraction"})");
}

TEST(HlActionUserSetAbstraction, UnifiedAccountOnMainnet)
{
  action::UserSetAbstraction a;
  a.user = kAddrMixed;
  a.abstraction = action::Abstraction::UnifiedAccount;
  EXPECT_EQ(
      a.json(mainnet()),
      R"({"type":"userSetAbstraction","user":"0xabcdef0123456789abcdef0123456789abcdef01","abstraction":"unifiedAccount","nonce":1716531066415,"signatureChainId":"0x66eee","hyperliquidChain":"Mainnet"})");
}

TEST(HlActionUserSetAbstraction, PortfolioMarginOnTestnet)
{
  action::UserSetAbstraction a;
  a.user = kAddr2Mixed;
  a.abstraction = action::Abstraction::PortfolioMargin;
  EXPECT_EQ(
      a.json(testnet()),
      R"({"type":"userSetAbstraction","user":"0xfedcba9876543210fedcba9876543210fedcba98","abstraction":"portfolioMargin","nonce":1700000000123,"signatureChainId":"0xa4b1","hyperliquidChain":"Testnet"})");
}

TEST(HlActionUserSetAbstraction, Disabled)
{
  action::UserSetAbstraction a;
  a.user = kAddrLower;
  a.abstraction = action::Abstraction::Disabled;
  EXPECT_EQ(
      a.json(mainnet()),
      R"({"type":"userSetAbstraction","user":"0xabcdef0123456789abcdef0123456789abcdef01","abstraction":"disabled","nonce":1716531066415,"signatureChainId":"0x66eee","hyperliquidChain":"Mainnet"})");
}

TEST(HlActionUserSetAbstraction, Eip712Struct)
{
  EXPECT_EQ(action::UserSetAbstraction::primaryType, "HyperliquidTransaction:UserSetAbstraction");
  EXPECT_EQ(fieldsOf<action::UserSetAbstraction>(), (FieldList{{"hyperliquidChain", "string"},
                                                               {"user", "address"},
                                                               {"abstraction", "string"},
                                                               {"nonce", "uint64"}}));
}

TEST(HlActionAgentSetAbstraction, OneLetterCodes)
{
  action::AgentSetAbstraction a;
  a.abstraction = action::Abstraction::Disabled;
  EXPECT_EQ(a.json(mainnet()), R"({"type":"agentSetAbstraction","abstraction":"i"})");
  a.abstraction = action::Abstraction::UnifiedAccount;
  EXPECT_EQ(a.json(mainnet()), R"({"type":"agentSetAbstraction","abstraction":"u"})");
  a.abstraction = action::Abstraction::PortfolioMargin;
  EXPECT_EQ(a.json(mainnet()), R"({"type":"agentSetAbstraction","abstraction":"p"})");
}

TEST(HlActionSetReferrer, Body)
{
  action::SetReferrer a;
  a.code = "ASDFASDF";
  EXPECT_EQ(a.json(mainnet()), R"({"type":"setReferrer","code":"ASDFASDF"})");
}

TEST(HlActionEvmUserModify, BothValues)
{
  action::EvmUserModify a;
  a.usingBigBlocks = true;
  EXPECT_EQ(a.json(mainnet()), R"({"type":"evmUserModify","usingBigBlocks":true})");
  a.usingBigBlocks = false;
  EXPECT_EQ(a.json(mainnet()), R"({"type":"evmUserModify","usingBigBlocks":false})");
}

TEST(HlActionUserOutcome, Split)
{
  action::SplitOutcome a;
  a.outcome = 1;
  a.amount = dec("123.0");
  EXPECT_EQ(a.json(mainnet()),
            R"({"type":"userOutcome","splitOutcome":{"outcome":1,"amount":"123.0"}})");
}

TEST(HlActionUserOutcome, MergeOutcomeOfEverything)
{
  action::MergeOutcome a;
  a.outcome = 1;
  EXPECT_EQ(a.json(mainnet()),
            R"({"type":"userOutcome","mergeOutcome":{"outcome":1,"amount":null}})");
}

TEST(HlActionUserOutcome, MergeOutcomeOfAnAmount)
{
  action::MergeOutcome a;
  a.outcome = 17;
  a.amount = dec("5");
  EXPECT_EQ(a.json(mainnet()),
            R"({"type":"userOutcome","mergeOutcome":{"outcome":17,"amount":"5"}})");
}

TEST(HlActionUserOutcome, MergeQuestionOfEverything)
{
  action::MergeQuestion a;
  a.question = 2;
  EXPECT_EQ(a.json(mainnet()),
            R"({"type":"userOutcome","mergeQuestion":{"question":2,"amount":null}})");
}

TEST(HlActionUserOutcome, MergeQuestionOfAnAmount)
{
  action::MergeQuestion a;
  a.question = 2;
  a.amount = dec("0.5");
  EXPECT_EQ(a.json(mainnet()),
            R"({"type":"userOutcome","mergeQuestion":{"question":2,"amount":"0.5"}})");
}

TEST(HlActionUserOutcome, Negate)
{
  action::NegateOutcome a;
  a.question = 2;
  a.outcome = 1;
  a.amount = dec("7.5");
  EXPECT_EQ(a.json(mainnet()),
            R"({"type":"userOutcome","negateOutcome":{"question":2,"outcome":1,"amount":"7.5"}})");
}

TEST(HlActionValidatorL1Stream, Body)
{
  action::ValidatorL1Stream a;
  a.riskFreeRate = dec("0.04");
  EXPECT_EQ(a.json(mainnet()), R"({"type":"validatorL1Stream","riskFreeRate":"0.04"})");
}

TEST(HlActionAuthorizeAqav2Role, BothRoles)
{
  action::AuthorizeAqav2Role a;
  a.token = 0;
  a.role = action::Aqav2Role::Technical;
  EXPECT_EQ(a.json(mainnet()), R"({"type":"authorizeAqav2Role","token":0,"role":"technical"})");
  a.token = 150;
  a.role = action::Aqav2Role::Treasury;
  EXPECT_EQ(a.json(mainnet()), R"({"type":"authorizeAqav2Role","token":150,"role":"treasury"})");
}

TEST(HlActionGossipPriorityBid, TheDocumentationExample)
{
  action::GossipPriorityBid a;
  a.slotId = 0;
  a.ip = "1.2.3.4";
  a.maxGas = 100'000'000;
  EXPECT_EQ(a.json(mainnet()),
            R"({"type":"gossipPriorityBid","slotId":0,"ip":"1.2.3.4","maxGas":100000000})");
}

TEST(HlActionGossipPriorityBid, AnotherSlot)
{
  action::GossipPriorityBid a;
  a.slotId = 2;
  a.ip = "2001:db8::1";
  a.maxGas = 10'000'000;
  EXPECT_EQ(a.json(mainnet()),
            R"({"type":"gossipPriorityBid","slotId":2,"ip":"2001:db8::1","maxGas":10000000})");
}

namespace
{

void expectLowercased(const std::string& json, std::string_view what)
{
  EXPECT_NE(json.find(kAddrLower), std::string::npos) << what << ": " << json;
  EXPECT_EQ(json.find("AbCdEf"), std::string::npos) << what << ": " << json;
  EXPECT_EQ(json.find("ABCDEF"), std::string::npos) << what << ": " << json;
}

}  // namespace

TEST(HlActionAddresses, AreLowercasedInEveryActionThatCarriesOne)
{
  {
    action::Order a;
    a.orders.push_back(limitOrder(1, true, "100", "100"));
    a.builder = action::Builder{kAddrMixed, 1, {action::SubBuilder{kAddrMixed, 1}}};
    const std::string json = a.json(mainnet());
    expectLowercased(json, "order builder");
    // Both the builder and the sub-builder.
    EXPECT_NE(json.find(kAddrLower), json.rfind(kAddrLower)) << json;
  }
  {
    action::SendAsset a;
    a.destination = kAddrMixed;
    a.fromSubAccount = kAddrMixed;
    const std::string json = a.json(mainnet());
    expectLowercased(json, "sendAsset");
    EXPECT_NE(json.find(kAddrLower), json.rfind(kAddrLower)) << json;
  }
  {
    action::AgentSendAsset a;
    a.destination = kAddrMixed;
    a.fromSubAccount = kAddrMixed;
    const std::string json = a.json(mainnet());
    expectLowercased(json, "agentSendAsset");
    EXPECT_NE(json.find(kAddrLower), json.rfind(kAddrLower)) << json;
  }
  {
    action::SendToEvmWithData a;
    a.destinationRecipient = kAddrMixed;
    a.addressEncoding = action::AddressEncoding::Hex;
    expectLowercased(a.json(mainnet()), "sendToEvmWithData");
  }
  {
    action::UsdSend a;
    a.destination = kAddrMixed;
    expectLowercased(a.json(mainnet()), "usdSend");
  }
  {
    action::SpotSend a;
    a.destination = kAddrMixed;
    expectLowercased(a.json(mainnet()), "spotSend");
  }
  {
    action::Withdraw3 a;
    a.destination = kAddrMixed;
    expectLowercased(a.json(mainnet()), "withdraw3");
  }
  {
    action::UsdClassTransfer a;
    a.amount = dec("1");
    a.subaccount = kAddrMixed;
    expectLowercased(a.json(mainnet()), "usdClassTransfer");
  }
  {
    action::VaultTransfer a;
    a.vaultAddress = kAddrMixed;
    expectLowercased(a.json(mainnet()), "vaultTransfer");
  }
  {
    action::SubAccountTransfer a;
    a.subAccountUser = kAddrMixed;
    expectLowercased(a.json(mainnet()), "subAccountTransfer");
  }
  {
    action::SubAccountSpotTransfer a;
    a.subAccountUser = kAddrMixed;
    expectLowercased(a.json(mainnet()), "subAccountSpotTransfer");
  }
  {
    action::TokenDelegate a;
    a.validator = kAddrMixed;
    expectLowercased(a.json(mainnet()), "tokenDelegate");
  }
  {
    action::ApproveAgent a;
    a.agentAddress = kAddrMixed;
    expectLowercased(a.json(mainnet()), "approveAgent");
  }
  {
    action::ApproveBuilderFee a;
    a.builder = kAddrMixed;
    expectLowercased(a.json(mainnet()), "approveBuilderFee");
  }
  {
    action::ReserveRequestWeight a;
    a.destination = kAddrMixed;
    expectLowercased(a.json(mainnet()), "reserveRequestWeight");
  }
  {
    action::UserDexAbstraction a;
    a.user = kAddrMixed;
    expectLowercased(a.json(mainnet()), "userDexAbstraction");
  }
  {
    action::UserSetAbstraction a;
    a.user = kAddrMixed;
    expectLowercased(a.json(mainnet()), "userSetAbstraction");
  }
}

TEST(HlActionAddresses, ThePrefixIsLowercasedToo)
{
  action::UsdSend a;
  a.destination = "0XABCDEF0123456789ABCDEF0123456789ABCDEF01";
  a.amount = dec("1");
  const std::string json = a.json(mainnet());
  EXPECT_NE(json.find(R"("destination":"0xabcdef0123456789abcdef0123456789abcdef01")"),
            std::string::npos)
      << json;
}

// Lowercasing is for addresses and client order ids. A token name, a DEX
// name, a referral code and an agent name are case-sensitive text.
TEST(HlActionAddresses, OtherTextKeepsItsCase)
{
  action::SpotSend send;
  send.destination = kAddrMixed;
  send.token = "PURR:0xC4BF3F870C0E9465323C0B6ED28096C2";
  send.amount = dec("1");
  EXPECT_NE(send.json(mainnet()).find(R"("token":"PURR:0xC4BF3F870C0E9465323C0B6ED28096C2")"),
            std::string::npos);

  action::SetReferrer referrer;
  referrer.code = "MixedCase";
  EXPECT_EQ(referrer.json(mainnet()), R"({"type":"setReferrer","code":"MixedCase"})");

  action::ApproveAgent agent;
  agent.agentAddress = kAddrMixed;
  agent.agentName = "MyBot";
  EXPECT_NE(agent.json(mainnet()).find(R"("agentName":"MyBot")"), std::string::npos);

  action::Hip3LiquidatorTransfer liquidator;
  liquidator.dex = "XyZ";
  EXPECT_NE(liquidator.json(mainnet()).find(R"("dex":"XyZ")"), std::string::npos);
}

TEST(HlExchangeAnswer, OrderResting)
{
  const auto r = decodeExchangeResponse<OrderResponse>(R"({
   "status":"ok",
   "response":{
      "type":"order",
      "data":{
         "statuses":[
            {
               "resting":{
                  "oid":77738308
               }
            }
         ]
      }
   }
})");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.statuses.size(), 1u);
  const OrderStatus& s = r.value.statuses[0];
  EXPECT_TRUE(s.isResting());
  EXPECT_FALSE(s.isFilled());
  EXPECT_FALSE(s.isError());
  EXPECT_FALSE(s.isWaitingForFill());
  EXPECT_FALSE(s.isWaitingForTrigger());
  ASSERT_TRUE(s.resting.has_value());
  EXPECT_EQ(s.resting->oid, 77738308u);
  EXPECT_FALSE(s.resting->cloid.has_value());
  EXPECT_EQ(s.oid(), std::optional<uint64_t>{77738308});
  EXPECT_FALSE(s.cloid().has_value());
  EXPECT_FALSE(s.filled.has_value());
  EXPECT_FALSE(s.error.has_value());
  EXPECT_FALSE(s.state.has_value());
}

TEST(HlExchangeAnswer, OrderRefusedIndividually)
{
  const auto r = decodeExchangeResponse<OrderResponse>(R"({
   "status":"ok",
   "response":{
      "type":"order",
      "data":{
         "statuses":[
            {
               "error":"Order must have minimum value of $10."
            }
         ]
      }
   }
})");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.statuses.size(), 1u);
  const OrderStatus& s = r.value.statuses[0];
  EXPECT_TRUE(s.isError());
  EXPECT_FALSE(s.isResting());
  EXPECT_FALSE(s.isFilled());
  ASSERT_TRUE(s.error.has_value());
  EXPECT_EQ(*s.error, "Order must have minimum value of $10.");
  EXPECT_FALSE(s.oid().has_value());
  EXPECT_FALSE(s.resting.has_value());
  EXPECT_FALSE(s.filled.has_value());
  EXPECT_FALSE(s.state.has_value());
}

TEST(HlExchangeAnswer, OrderFilled)
{
  const auto r = decodeExchangeResponse<OrderResponse>(R"({
   "status":"ok",
   "response":{
      "type":"order",
      "data":{
         "statuses":[
            {
               "filled":{
                  "totalSz":"0.02",
                  "avgPx":"1891.4",
                  "oid":77747314
               }
            }
         ]
      }
   }
})");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.statuses.size(), 1u);
  const OrderStatus& s = r.value.statuses[0];
  EXPECT_TRUE(s.isFilled());
  EXPECT_FALSE(s.isResting());
  EXPECT_FALSE(s.isError());
  ASSERT_TRUE(s.filled.has_value());
  EXPECT_EQ(s.filled->totalSz, "0.02");
  EXPECT_EQ(s.filled->avgPx, "1891.4");
  EXPECT_EQ(s.filled->oid, 77747314u);
  EXPECT_FALSE(s.filled->cloid.has_value());
  EXPECT_EQ(s.oid(), std::optional<uint64_t>{77747314});
  EXPECT_FALSE(s.cloid().has_value());
  EXPECT_EQ(s.filled->totalSz.quantity(), std::optional<Quantity>{Quantity::fromRaw(2'000'000)});
  EXPECT_EQ(s.filled->avgPx.price(), std::optional<Price>{Price::fromRaw(189'140'000'000)});
}

// An order sent with a client order id gets it back next to the oid.
TEST(HlExchangeAnswer, OrderStatusesEchoTheCloid)
{
  const auto r = decodeExchangeResponse<OrderResponse>(
      R"({"status":"ok","response":{"type":"order","data":{"statuses":[)"
      R"({"resting":{"oid":1,"cloid":"0x1234567890abcdef1234567890abcdef"}},)"
      R"({"filled":{"totalSz":"1","avgPx":"2","oid":2,"cloid":"0x00000000000000000000000000000001"}})"
      R"(]}}})");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.statuses.size(), 2u);
  EXPECT_EQ(r.value.statuses[0].resting->cloid,
            std::optional<std::string>{"0x1234567890abcdef1234567890abcdef"});
  EXPECT_EQ(r.value.statuses[0].cloid(),
            std::optional<std::string_view>{"0x1234567890abcdef1234567890abcdef"});
  EXPECT_EQ(r.value.statuses[1].filled->cloid,
            std::optional<std::string>{"0x00000000000000000000000000000001"});
  EXPECT_EQ(r.value.statuses[1].cloid(),
            std::optional<std::string_view>{"0x00000000000000000000000000000001"});
}

// The children of a TP/SL group answer with a bare string and no oid.
TEST(HlExchangeAnswer, OrderWaitingStatuses)
{
  const auto r = decodeExchangeResponse<OrderResponse>(
      R"({"status":"ok","response":{"type":"order","data":{"statuses":[{"resting":{"oid":10}},"waitingForFill","waitingForTrigger"]}}})");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.statuses.size(), 3u);
  EXPECT_TRUE(r.value.statuses[0].isResting());

  const OrderStatus& fill = r.value.statuses[1];
  EXPECT_TRUE(fill.isWaitingForFill());
  EXPECT_FALSE(fill.isWaitingForTrigger());
  EXPECT_FALSE(fill.isResting());
  EXPECT_FALSE(fill.isFilled());
  EXPECT_FALSE(fill.isError());
  EXPECT_EQ(fill.state, std::optional<std::string>{"waitingForFill"});
  EXPECT_FALSE(fill.oid().has_value());

  const OrderStatus& trigger = r.value.statuses[2];
  EXPECT_TRUE(trigger.isWaitingForTrigger());
  EXPECT_FALSE(trigger.isWaitingForFill());
  EXPECT_FALSE(trigger.isError());
  EXPECT_EQ(trigger.state, std::optional<std::string>{"waitingForTrigger"});
}

// A bare string this code has no name for is kept, not refused: the order
// was accepted, and the caller can still read what the venue said.
TEST(HlExchangeAnswer, OrderUnnamedBareStatusIsKept)
{
  const auto r = decodeExchangeResponse<OrderResponse>(
      R"({"status":"ok","response":{"type":"order","data":{"statuses":["somethingNew"]}}})");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.statuses.size(), 1u);
  EXPECT_EQ(r.value.statuses[0].state, std::optional<std::string>{"somethingNew"});
  EXPECT_FALSE(r.value.statuses[0].isWaitingForFill());
  EXPECT_FALSE(r.value.statuses[0].isWaitingForTrigger());
  EXPECT_FALSE(r.value.statuses[0].isError());
}

TEST(HlExchangeAnswer, OrderBatchWithMixedStatuses)
{
  const auto r = decodeExchangeResponse<OrderResponse>(
      R"({"status":"ok","response":{"type":"order","data":{"statuses":[)"
      R"({"resting":{"oid":77738308}},)"
      R"({"error":"Order must have minimum value of $10."},)"
      R"({"filled":{"totalSz":"0.02","avgPx":"1891.4","oid":77747314}},)"
      R"("waitingForTrigger",)"
      R"({"error":"Insufficient margin to place order."})"
      R"(]}}})");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.statuses.size(), 5u);
  EXPECT_TRUE(r.value.statuses[0].isResting());
  EXPECT_EQ(r.value.statuses[0].oid(), std::optional<uint64_t>{77738308});
  EXPECT_TRUE(r.value.statuses[1].isError());
  EXPECT_EQ(*r.value.statuses[1].error, "Order must have minimum value of $10.");
  EXPECT_TRUE(r.value.statuses[2].isFilled());
  EXPECT_EQ(r.value.statuses[2].oid(), std::optional<uint64_t>{77747314});
  EXPECT_TRUE(r.value.statuses[3].isWaitingForTrigger());
  EXPECT_TRUE(r.value.statuses[4].isError());
  EXPECT_EQ(*r.value.statuses[4].error, "Insufficient margin to place order.");
}

// The venue refuses a whole action in pre-validation with status "err" and
// the reason as a plain string; there are no per-order statuses then.
TEST(HlExchangeAnswer, WholeActionRefusalIsTheErrorOfTheResult)
{
  const std::string_view refusal =
      R"({"status":"err","response":"Order price cannot be more than 80% away from the reference price"})";

  const auto order = decodeExchangeResponse<OrderResponse>(refusal);
  EXPECT_FALSE(order.ok());
  EXPECT_EQ(order.error, "Order price cannot be more than 80% away from the reference price");
  EXPECT_TRUE(order.value.statuses.empty());

  const auto cancel = decodeExchangeResponse<CancelResponse>(refusal);
  EXPECT_FALSE(cancel.ok());
  EXPECT_EQ(cancel.error, "Order price cannot be more than 80% away from the reference price");
  EXPECT_TRUE(cancel.value.statuses.empty());

  const auto twap = decodeExchangeResponse<TwapOrderResponse>(refusal);
  EXPECT_EQ(twap.error, "Order price cannot be more than 80% away from the reference price");
  EXPECT_FALSE(twap.value.status.isRunning());

  const auto twapCancel = decodeExchangeResponse<TwapCancelResponse>(refusal);
  EXPECT_EQ(twapCancel.error, "Order price cannot be more than 80% away from the reference price");
  EXPECT_FALSE(twapCancel.value.status.isSuccess());

  const auto trailing = decodeExchangeResponse<TrailingStopResponse>(refusal);
  EXPECT_EQ(trailing.error, "Order price cannot be more than 80% away from the reference price");

  const auto subAccount = decodeExchangeResponse<CreateSubAccountResponse>(refusal);
  EXPECT_EQ(subAccount.error, "Order price cannot be more than 80% away from the reference price");

  const auto plain = decodeExchangeResponse<DefaultResponse>(refusal);
  EXPECT_FALSE(plain.ok());
  EXPECT_EQ(plain.error, "Order price cannot be more than 80% away from the reference price");
}

TEST(HlExchangeAnswer, CancelSuccess)
{
  const auto r = decodeExchangeResponse<CancelResponse>(R"({
   "status":"ok",
   "response":{
      "type":"cancel",
      "data":{
         "statuses":[
            "success"
         ]
      }
   }
})");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.statuses.size(), 1u);
  EXPECT_TRUE(r.value.statuses[0].isSuccess());
  EXPECT_FALSE(r.value.statuses[0].isError());
  EXPECT_TRUE(r.value.statuses[0].success);
  EXPECT_TRUE(r.value.statuses[0].error.empty());
}

TEST(HlExchangeAnswer, CancelError)
{
  const auto r = decodeExchangeResponse<CancelResponse>(R"({
   "status":"ok",
   "response":{
      "type":"cancel",
      "data":{
         "statuses":[
            {
               "error":"Order was never placed, already canceled, or filled."
            }
         ]
      }
   }
})");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.statuses.size(), 1u);
  EXPECT_TRUE(r.value.statuses[0].isError());
  EXPECT_FALSE(r.value.statuses[0].isSuccess());
  EXPECT_FALSE(r.value.statuses[0].success);
  EXPECT_EQ(r.value.statuses[0].error, "Order was never placed, already canceled, or filled.");
}

TEST(HlExchangeAnswer, CancelBatchWithMixedStatuses)
{
  const auto r = decodeExchangeResponse<CancelResponse>(
      R"({"status":"ok","response":{"type":"cancel","data":{"statuses":["success",{"error":"Order was never placed, already canceled, or filled."},"success"]}}})");
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.statuses.size(), 3u);
  EXPECT_TRUE(r.value.statuses[0].isSuccess());
  EXPECT_TRUE(r.value.statuses[1].isError());
  EXPECT_EQ(r.value.statuses[1].error, "Order was never placed, already canceled, or filled.");
  EXPECT_TRUE(r.value.statuses[2].isSuccess());
  EXPECT_TRUE(r.value.statuses[2].error.empty());
}

TEST(HlExchangeAnswer, TwapRunning)
{
  const auto r = decodeExchangeResponse<TwapOrderResponse>(R"({
   "status":"ok",
   "response":{
      "type":"twapOrder",
      "data":{
         "status": {
            "running":{
               "twapId":77738308
            }
         }
      }
   }
})");
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_TRUE(r.value.status.isRunning());
  EXPECT_FALSE(r.value.status.isError());
  ASSERT_TRUE(r.value.status.running.has_value());
  EXPECT_EQ(r.value.status.running->twapId, 77738308u);
  EXPECT_EQ(r.value.status.twapId(), std::optional<uint64_t>{77738308});
  EXPECT_FALSE(r.value.status.error.has_value());
}

TEST(HlExchangeAnswer, TwapError)
{
  // The text holds ')"', so the raw string needs a delimiter.
  const auto r = decodeExchangeResponse<TwapOrderResponse>(R"json({
   "status":"ok",
   "response":{
      "type":"twapOrder",
      "data":{
         "status": {
            "error":"Invalid TWAP duration: 1 min(s)"
         }
      }
   }
})json");
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_TRUE(r.value.status.isError());
  EXPECT_FALSE(r.value.status.isRunning());
  EXPECT_EQ(r.value.status.error, std::optional<std::string>{"Invalid TWAP duration: 1 min(s)"});
  EXPECT_FALSE(r.value.status.twapId().has_value());
  EXPECT_FALSE(r.value.status.running.has_value());
}

TEST(HlExchangeAnswer, TwapCancelSuccess)
{
  const auto r = decodeExchangeResponse<TwapCancelResponse>(R"({
   "status":"ok",
   "response":{
      "type":"twapCancel",
      "data":{
         "status": "success"
      }
   }
})");
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_TRUE(r.value.status.isSuccess());
  EXPECT_FALSE(r.value.status.isError());
  EXPECT_TRUE(r.value.status.error.empty());
}

TEST(HlExchangeAnswer, TwapCancelError)
{
  const auto r = decodeExchangeResponse<TwapCancelResponse>(R"({
   "status":"ok",
   "response":{
      "type":"twapCancel",
      "data":{
         "status": {
            "error": "TWAP was never placed, already canceled, or filled."
         }
      }
   }
})");
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_TRUE(r.value.status.isError());
  EXPECT_FALSE(r.value.status.isSuccess());
  EXPECT_EQ(r.value.status.error, "TWAP was never placed, already canceled, or filled.");
}

TEST(HlExchangeAnswer, TrailingStopOid)
{
  const auto r = decodeExchangeResponse<TrailingStopResponse>(R"({
   "status":"ok",
   "response":{
      "type":"trailingStop",
      "data":{
         "oid":77738308
      }
   }
})");
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_EQ(r.value.oid, 77738308u);
}

// "data" is the address itself, not an object.
TEST(HlExchangeAnswer, CreateSubAccountAddress)
{
  const auto r = decodeExchangeResponse<CreateSubAccountResponse>(
      R"({"status":"ok","response":{"type":"createSubAccount","data":"0xabcdef0123456789abcdef0123456789abcdef01"}})");
  ASSERT_TRUE(r.ok()) << r.error;
  EXPECT_EQ(r.value.subAccountUser, kAddrLower);
}

TEST(HlExchangeAnswer, Default)
{
  const auto r =
      decodeExchangeResponse<DefaultResponse>(R"({"status":"ok","response":{"type":"default"}})");
  EXPECT_TRUE(r.ok()) << r.error;
  EXPECT_TRUE(r.error.empty());
}

// A typed answer accepts fields it does not know: the venue adds them
// without notice.
TEST(HlExchangeAnswer, UnknownFieldsAreIgnored)
{
  const auto order = decodeExchangeResponse<OrderResponse>(
      R"({"status":"ok","extra":1,"response":{"type":"order","more":true,"data":{"new":[],"statuses":[{"resting":{"oid":5,"added":"x"}}]}}})");
  ASSERT_TRUE(order.ok()) << order.error;
  ASSERT_EQ(order.value.statuses.size(), 1u);
  EXPECT_EQ(order.value.statuses[0].oid(), std::optional<uint64_t>{5});

  const auto trailing = decodeExchangeResponse<TrailingStopResponse>(
      R"({"status":"ok","response":{"type":"trailingStop","data":{"oid":9,"cloid":null}}})");
  ASSERT_TRUE(trailing.ok()) << trailing.error;
  EXPECT_EQ(trailing.value.oid, 9u);
}

TEST(HlExchangeAnswer, EmptyStatusLists)
{
  const auto order = decodeExchangeResponse<OrderResponse>(
      R"({"status":"ok","response":{"type":"order","data":{"statuses":[]}}})");
  ASSERT_TRUE(order.ok()) << order.error;
  EXPECT_TRUE(order.value.statuses.empty());

  const auto cancel = decodeExchangeResponse<CancelResponse>(
      R"({"status":"ok","response":{"type":"cancel","data":{"statuses":[]}}})");
  ASSERT_TRUE(cancel.ok()) << cancel.error;
  EXPECT_TRUE(cancel.value.statuses.empty());
}

// A gateway in front of the venue answers some failures with a sentence.
TEST(HlExchangeAnswerMalformed, NotJson)
{
  const auto order = decodeExchangeResponse<OrderResponse>("upstream connect error");
  EXPECT_FALSE(order.ok());
  EXPECT_EQ(order.error, "not JSON: upstream connect error");
  EXPECT_TRUE(order.value.statuses.empty());

  EXPECT_EQ(decodeExchangeResponse<CancelResponse>("<html>502</html>").error,
            "not JSON: <html>502</html>");
  EXPECT_EQ(decodeExchangeResponse<TwapOrderResponse>("").error, "not JSON: ");
  EXPECT_EQ(decodeExchangeResponse<DefaultResponse>("oops").error, "not JSON: oops");
}

TEST(HlExchangeAnswerMalformed, NoStatus)
{
  const std::string_view text = R"({"response":{"type":"order","data":{"statuses":[]}}})";
  const std::string expected = "no status in the answer: " + std::string{text};

  const auto order = decodeExchangeResponse<OrderResponse>(text);
  EXPECT_FALSE(order.ok());
  EXPECT_EQ(order.error, expected);

  EXPECT_EQ(decodeExchangeResponse<CancelResponse>(text).error, expected);
  EXPECT_EQ(decodeExchangeResponse<TrailingStopResponse>(text).error, expected);
  EXPECT_EQ(decodeExchangeResponse<DefaultResponse>(text).error, expected);
}

TEST(HlExchangeAnswerMalformed, OkWithoutDataForATypedAnswer)
{
  const std::string_view noData = R"({"status":"ok","response":{"type":"default"}})";
  const std::string expected = "no response.data in the answer: " + std::string{noData};

  const auto order = decodeExchangeResponse<OrderResponse>(noData);
  EXPECT_FALSE(order.ok());
  EXPECT_EQ(order.error, expected);
  EXPECT_TRUE(order.value.statuses.empty());

  EXPECT_EQ(decodeExchangeResponse<CancelResponse>(noData).error, expected);
  EXPECT_EQ(decodeExchangeResponse<TwapOrderResponse>(noData).error, expected);
  EXPECT_EQ(decodeExchangeResponse<TwapCancelResponse>(noData).error, expected);
  EXPECT_EQ(decodeExchangeResponse<TrailingStopResponse>(noData).error, expected);
  EXPECT_EQ(decodeExchangeResponse<CreateSubAccountResponse>(noData).error, expected);

  const std::string_view noResponse = R"({"status":"ok"})";
  EXPECT_EQ(decodeExchangeResponse<OrderResponse>(noResponse).error,
            "no response.data in the answer: " + std::string{noResponse});
}

TEST(HlExchangeAnswerMalformed, OrderDataOfTheWrongShape)
{
  const auto wrap = [](std::string_view data)
  {
    return R"({"status":"ok","response":{"type":"order","data":)" + std::string{data} + "}}";
  };

  EXPECT_EQ(decodeExchangeResponse<OrderResponse>(wrap("{}")).error, "statuses: missing");
  EXPECT_EQ(decodeExchangeResponse<OrderResponse>(wrap(R"({"statuses":{}})")).error,
            "statuses: expected array, got object");
  EXPECT_EQ(decodeExchangeResponse<OrderResponse>(wrap(R"({"statuses":[{}]})")).error,
            "statuses[0]: unknown order status");
  EXPECT_EQ(
      decodeExchangeResponse<OrderResponse>(wrap(R"({"statuses":[{"queued":{"oid":1}}]})")).error,
      "statuses[0]: unknown order status");
  EXPECT_EQ(
      decodeExchangeResponse<OrderResponse>(wrap(R"({"statuses":["waitingForFill",7]})")).error,
      "statuses[1]: expected order status, got number");
  EXPECT_EQ(decodeExchangeResponse<OrderResponse>(wrap(R"({"statuses":[null]})")).error,
            "statuses[0]: expected order status, got null");
  EXPECT_EQ(decodeExchangeResponse<OrderResponse>(wrap(R"({"statuses":[{"resting":{}}]})")).error,
            "statuses[0].resting.oid: missing");
  EXPECT_EQ(decodeExchangeResponse<OrderResponse>(wrap(R"({"statuses":[{"resting":{"oid":"7"}}]})"))
                .error,
            "statuses[0].resting.oid: expected unsigned integer, got string");
  EXPECT_EQ(decodeExchangeResponse<OrderResponse>(
                wrap(R"({"statuses":[{"filled":{"totalSz":"1","oid":3}}]})"))
                .error,
            "statuses[0].filled.avgPx: missing");
  EXPECT_EQ(decodeExchangeResponse<OrderResponse>(
                wrap(R"({"statuses":[{"filled":{"totalSz":1,"avgPx":"2","oid":3}}]})"))
                .error,
            "statuses[0].filled.totalSz: expected decimal string, got number");
  EXPECT_EQ(decodeExchangeResponse<OrderResponse>(wrap(R"({"statuses":[{"error":5}]})")).error,
            "statuses[0].error: expected string, got number");

  // One bad status fails the answer as a whole, and nothing half-read is
  // left behind.
  const auto partial =
      decodeExchangeResponse<OrderResponse>(wrap(R"({"statuses":[{"resting":{"oid":1}},{}]})"));
  EXPECT_FALSE(partial.ok());
  EXPECT_EQ(partial.error, "statuses[1]: unknown order status");
  EXPECT_TRUE(partial.value.statuses.empty());
}

TEST(HlExchangeAnswerMalformed, CancelDataOfTheWrongShape)
{
  const auto wrap = [](std::string_view data)
  {
    return R"({"status":"ok","response":{"type":"cancel","data":)" + std::string{data} + "}}";
  };

  EXPECT_EQ(decodeExchangeResponse<CancelResponse>(wrap("{}")).error, "statuses: missing");
  EXPECT_EQ(decodeExchangeResponse<CancelResponse>(wrap(R"({"statuses":["done"]})")).error,
            "statuses[0]: unknown cancel status");
  EXPECT_EQ(decodeExchangeResponse<CancelResponse>(wrap(R"({"statuses":["success",{}]})")).error,
            "statuses[1]: unknown cancel status");
  EXPECT_EQ(decodeExchangeResponse<CancelResponse>(wrap(R"({"statuses":[true]})")).error,
            "statuses[0]: expected cancel status, got bool");
  EXPECT_EQ(decodeExchangeResponse<CancelResponse>(wrap(R"({"statuses":[{"error":{}}]})")).error,
            "statuses[0].error: expected string, got object");
}

TEST(HlExchangeAnswerMalformed, TwapDataOfTheWrongShape)
{
  const auto wrap = [](std::string_view data)
  {
    return R"({"status":"ok","response":{"type":"twapOrder","data":)" + std::string{data} + "}}";
  };

  EXPECT_EQ(decodeExchangeResponse<TwapOrderResponse>(wrap("{}")).error, "status: missing");
  EXPECT_EQ(decodeExchangeResponse<TwapOrderResponse>(wrap(R"({"status":{}})")).error,
            "status: unknown twap status");
  EXPECT_EQ(decodeExchangeResponse<TwapOrderResponse>(wrap(R"({"status":"running"})")).error,
            "status: expected twap status, got string");
  EXPECT_EQ(decodeExchangeResponse<TwapOrderResponse>(wrap(R"({"status":{"running":{}}})")).error,
            "status.running.twapId: missing");
  EXPECT_EQ(decodeExchangeResponse<TwapOrderResponse>(wrap(R"({"status":{"error":1}})")).error,
            "status.error: expected string, got number");

  EXPECT_EQ(decodeExchangeResponse<TwapCancelResponse>(wrap("{}")).error, "status: missing");
  EXPECT_EQ(decodeExchangeResponse<TwapCancelResponse>(wrap(R"({"status":"cancelled"})")).error,
            "status: unknown cancel status");
  EXPECT_EQ(decodeExchangeResponse<TwapCancelResponse>(wrap(R"({"status":3})")).error,
            "status: expected cancel status, got number");
}

TEST(HlExchangeAnswerMalformed, TrailingStopAndSubAccountDataOfTheWrongShape)
{
  EXPECT_EQ(decodeExchangeResponse<TrailingStopResponse>(
                R"({"status":"ok","response":{"type":"trailingStop","data":{}}})")
                .error,
            "oid: missing");
  EXPECT_EQ(decodeExchangeResponse<TrailingStopResponse>(
                R"({"status":"ok","response":{"type":"trailingStop","data":{"oid":-1}}})")
                .error,
            "oid: integer out of range");
  EXPECT_EQ(decodeExchangeResponse<TrailingStopResponse>(
                R"({"status":"ok","response":{"type":"trailingStop","data":[1]}})")
                .error,
            "expected object, got array");

  const auto subAccount = decodeExchangeResponse<CreateSubAccountResponse>(
      R"({"status":"ok","response":{"type":"createSubAccount","data":{"address":"0x1"}}})");
  EXPECT_FALSE(subAccount.ok());
  EXPECT_EQ(subAccount.error, "expected string, got object");
  EXPECT_TRUE(subAccount.value.subAccountUser.empty());
}

TEST(HlExchangeTypes, DefaultOrderStatusIsNothing)
{
  const OrderStatus s;
  EXPECT_FALSE(s.isResting());
  EXPECT_FALSE(s.isFilled());
  EXPECT_FALSE(s.isError());
  EXPECT_FALSE(s.isWaitingForFill());
  EXPECT_FALSE(s.isWaitingForTrigger());
  EXPECT_FALSE(s.oid().has_value());
  EXPECT_FALSE(s.cloid().has_value());
}

TEST(HlExchangeTypes, OrderStatusAccessors)
{
  OrderStatus resting;
  resting.resting = RestingOrder{42, std::string{kCloidLower}};
  EXPECT_TRUE(resting.isResting());
  EXPECT_EQ(resting.oid(), std::optional<uint64_t>{42});
  EXPECT_EQ(resting.cloid(), std::optional<std::string_view>{kCloidLower});

  OrderStatus filled;
  filled.filled = FilledOrder{dec("0.02"), dec("1891.4"), 43, std::nullopt};
  EXPECT_TRUE(filled.isFilled());
  EXPECT_EQ(filled.oid(), std::optional<uint64_t>{43});
  EXPECT_FALSE(filled.cloid().has_value());

  OrderStatus error;
  error.error = "Insufficient margin to place order.";
  EXPECT_TRUE(error.isError());
  EXPECT_FALSE(error.oid().has_value());

  OrderStatus waiting;
  waiting.state = std::string{OrderStatus::kWaitingForTrigger};
  EXPECT_TRUE(waiting.isWaitingForTrigger());
  EXPECT_FALSE(waiting.isWaitingForFill());
  waiting.state = std::string{OrderStatus::kWaitingForFill};
  EXPECT_TRUE(waiting.isWaitingForFill());
  EXPECT_FALSE(waiting.isWaitingForTrigger());
}

// A status nobody filled in must not read as a success.
TEST(HlExchangeTypes, DefaultCancelAndTwapStatusesAreNotSuccess)
{
  const CancelStatus cancel;
  EXPECT_FALSE(cancel.isSuccess());
  EXPECT_TRUE(cancel.isError());

  const TwapOrderStatus twap;
  EXPECT_FALSE(twap.isRunning());
  EXPECT_FALSE(twap.isError());
  EXPECT_FALSE(twap.twapId().has_value());

  const TwapCancelResponse twapCancel;
  EXPECT_FALSE(twapCancel.status.isSuccess());
}

// Only "ok" is a success: any other status is a refusal, and the refusal is
// reported in the venue's words whatever shape they come in.
TEST(HlExchangeAnswerMalformed, StatusOtherThanOkIsARefusal)
{
  const auto unknown = decodeExchangeResponse<OrderResponse>(
      R"({"status":"pending","response":{"type":"order","data":{"statuses":["success"]}}})");
  EXPECT_FALSE(unknown.ok());
  EXPECT_TRUE(unknown.value.statuses.empty());
  EXPECT_EQ(decodeDefaultResponse(R"({"status":"pending"})").error, "status pending");
  EXPECT_EQ(decodeDefaultResponse(R"({"status":"err"})").error, "status err");
  EXPECT_EQ(decodeDefaultResponse(R"({"status":"err","response":""})").error, "status err");
  EXPECT_EQ(decodeDefaultResponse(R"({"status":"err","response":{"code":7,"msg":"no"}})").error,
            R"({"code":7,"msg":"no"})");
  EXPECT_EQ(decodeExchangeResponse<CancelResponse>(R"({"status":"err","response":[1,2]})").error,
            "[1,2]");
}

namespace
{

template <typename T>
bool decodeInto(std::string_view json, T& out, std::string& err)
{
  simdjson::dom::parser parser;
  simdjson::dom::element e;
  if (parser.parse(json.data(), json.size()).get(e) != simdjson::SUCCESS)
  {
    err = "not JSON";
    return false;
  }
  return hlDecode(e, out, err);
}

}  // namespace

TEST(HlExchangeTypes, DecodingIntoAUsedStatusLeavesNothingBehind)
{
  OrderStatus status;
  std::string err;
  ASSERT_TRUE(decodeInto(R"({"resting":{"oid":7}})", status, err)) << err;
  ASSERT_TRUE(status.isResting());

  ASSERT_TRUE(decodeInto(R"("waitingForFill")", status, err)) << err;
  EXPECT_TRUE(status.isWaitingForFill());
  EXPECT_FALSE(status.isResting());
  EXPECT_FALSE(status.oid().has_value());

  ASSERT_TRUE(decodeInto(R"({"error":"Insufficient margin"})", status, err)) << err;
  EXPECT_TRUE(status.isError());
  EXPECT_FALSE(status.state.has_value());

  CancelStatus cancel;
  ASSERT_TRUE(decodeInto(R"({"error":"Order was never placed"})", cancel, err)) << err;
  ASSERT_TRUE(cancel.isError());
  ASSERT_TRUE(decodeInto(R"("success")", cancel, err)) << err;
  EXPECT_TRUE(cancel.isSuccess());
  EXPECT_TRUE(cancel.error.empty());

  TwapOrderStatus twap;
  ASSERT_TRUE(decodeInto(R"({"running":{"twapId":3}})", twap, err)) << err;
  ASSERT_TRUE(twap.isRunning());
  ASSERT_TRUE(decodeInto(R"({"error":"too small"})", twap, err)) << err;
  EXPECT_TRUE(twap.isError());
  EXPECT_FALSE(twap.isRunning());
}
