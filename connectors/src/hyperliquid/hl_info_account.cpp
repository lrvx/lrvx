/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx-connectors/hyperliquid/hl_info_requests_account.h"
#include "lrvx-connectors/hyperliquid/hl_info_types_account.h"

#include <array>
#include <string_view>
#include <variant>

namespace lrvx::hl
{

namespace
{

template <typename T>
struct MemberOf;

template <typename C, typename M>
struct MemberOf<M C::*>
{
  using Class = C;
};

// Decodes e into the std::optional member Member of the union.
template <auto Member>
bool readVariant(simdjson::dom::element e, typename MemberOf<decltype(Member)>::Class& out,
                 std::string& err)
{
  return decode(e, (out.*Member).emplace(), err);
}

template <typename T>
struct Variant
{
  std::string_view tag;
  bool (*read)(simdjson::dom::element, T&, std::string&);  // nullptr for a variant without data
};

bool readKey(simdjson::dom::object obj, std::string_view key, simdjson::dom::element& child,
             std::string& err)
{
  if (obj.at_key(key).get(child) != simdjson::SUCCESS)
  {
    err = "missing";
    detail::prefixKey(err, key);
    return false;
  }
  return true;
}

// Reads the union tagged by tagKey. A variant's data is the object under
// dataKey, or with an empty dataKey the tagged object itself. A tag that no
// variant names keeps the whole tagged object in raw.
template <typename T, size_t N>
bool decodeTagged(simdjson::dom::element e, std::string_view tagKey, std::string T::*tag,
                  std::string_view dataKey, const std::array<Variant<T>, N>& variants, T& out,
                  std::string& err)
{
  out = T{};
  simdjson::dom::object obj;
  if (e.get(obj) != simdjson::SUCCESS)
  {
    err = detail::expected("object", e);
    return false;
  }
  simdjson::dom::element tagValue;
  if (!readKey(obj, tagKey, tagValue, err))
  {
    return false;
  }
  if (!decode(tagValue, out.*tag, err))
  {
    detail::prefixKey(err, tagKey);
    return false;
  }
  for (const Variant<T>& v : variants)
  {
    if (v.tag != out.*tag)
    {
      continue;
    }
    if (v.read == nullptr)
    {
      return true;
    }
    if (dataKey.empty())
    {
      return v.read(e, out, err);
    }
    simdjson::dom::element data;
    if (!readKey(obj, dataKey, data, err))
    {
      return false;
    }
    if (!v.read(data, out, err))
    {
      detail::prefixKey(err, dataKey);
      return false;
    }
    return true;
  }
  out.raw.text = simdjson::minify(e);
  return true;
}

constexpr std::array<Variant<OrderStatusResponse>, 2> kOrderStatusVariants{{
    {"order", readVariant<&OrderStatusResponse::order>},
    {"unknownOid", nullptr},
}};

constexpr std::array<Variant<LedgerDelta>, 19> kLedgerVariants{{
    {"deposit", readVariant<&LedgerDelta::deposit>},
    {"withdraw", readVariant<&LedgerDelta::withdraw>},
    {"internalTransfer", readVariant<&LedgerDelta::internalTransfer>},
    {"subAccountTransfer", readVariant<&LedgerDelta::subAccountTransfer>},
    {"liquidation", readVariant<&LedgerDelta::liquidation>},
    {"vaultCreate", readVariant<&LedgerDelta::vaultDelta>},
    {"vaultDeposit", readVariant<&LedgerDelta::vaultDelta>},
    {"vaultDistribution", readVariant<&LedgerDelta::vaultDelta>},
    {"vaultWithdraw", readVariant<&LedgerDelta::vaultWithdraw>},
    {"vaultLeaderCommission", readVariant<&LedgerDelta::vaultLeaderCommission>},
    {"spotTransfer", readVariant<&LedgerDelta::spotTransfer>},
    {"accountClassTransfer", readVariant<&LedgerDelta::accountClassTransfer>},
    {"spotGenesis", readVariant<&LedgerDelta::spotGenesis>},
    {"rewardsClaim", readVariant<&LedgerDelta::rewardsClaim>},
    {"send", readVariant<&LedgerDelta::send>},
    {"deployGasAuction", readVariant<&LedgerDelta::deployGasAuction>},
    {"cStakingTransfer", readVariant<&LedgerDelta::cStakingTransfer>},
    {"borrowLend", readVariant<&LedgerDelta::borrowLend>},
    {"activateDexAbstraction", readVariant<&LedgerDelta::activateDexAbstraction>},
}};

constexpr std::array<Variant<UserRole>, 5> kUserRoleVariants{{
    {"missing", nullptr},
    {"user", nullptr},
    {"vault", nullptr},
    {"agent", readVariant<&UserRole::agent>},
    {"subAccount", readVariant<&UserRole::subAccount>},
}};

constexpr std::array<Variant<ReferrerState>, 3> kReferrerStateVariants{{
    {"ready", readVariant<&ReferrerState::ready>},
    {"needToCreateCode", nullptr},
    {"needToTrade", readVariant<&ReferrerState::needToTrade>},
}};

}  // namespace

bool hlDecode(simdjson::dom::element e, OrderStatusResponse& out, std::string& err)
{
  return decodeTagged(e, "status", &OrderStatusResponse::status, "order", kOrderStatusVariants, out,
                      err);
}

bool hlDecode(simdjson::dom::element e, LedgerDelta& out, std::string& err)
{
  return decodeTagged(e, "type", &LedgerDelta::type, "", kLedgerVariants, out, err);
}

bool hlDecode(simdjson::dom::element e, UserRole& out, std::string& err)
{
  return decodeTagged(e, "role", &UserRole::role, "data", kUserRoleVariants, out, err);
}

bool hlDecode(simdjson::dom::element e, ReferrerState& out, std::string& err)
{
  return decodeTagged(e, "stage", &ReferrerState::stage, "data", kReferrerStateVariants, out, err);
}

}  // namespace lrvx::hl

namespace lrvx::hl::info
{

namespace
{

JsonObject request(std::string_view type, const std::string& user)
{
  JsonObject body;
  body.add("type", type).add("user", user);
  return body;
}

}  // namespace

std::string OpenOrders::body() const
{
  return request(type, user).addIf(!dex.empty(), "dex", dex).str();
}

std::string FrontendOpenOrders::body() const
{
  return request(type, user).addIf(!dex.empty(), "dex", dex).str();
}

std::string UserFills::body() const
{
  return request(type, user).addOpt("aggregateByTime", aggregateByTime).str();
}

std::string UserFillsByTime::body() const
{
  return request(type, user)
      .add("startTime", startTime)
      .addOpt("endTime", endTime)
      .addOpt("aggregateByTime", aggregateByTime)
      .str();
}

std::string UserRateLimit::body() const { return request(type, user).str(); }

std::string OrderStatus::body() const
{
  JsonObject body = request(type, user);
  std::visit(
      [&body](const auto& id)
      {
        body.add("oid", id);
      },
      oid);
  return body.str();
}

std::string HistoricalOrders::body() const { return request(type, user).str(); }

std::string UserTwapSliceFills::body() const { return request(type, user).str(); }

std::string UserTwapSliceFillsByTime::body() const
{
  return request(type, user).add("startTime", startTime).addOpt("endTime", endTime).str();
}

std::string TwapHistory::body() const { return request(type, user).str(); }

std::string ClearinghouseState::body() const
{
  return request(type, user).addIf(!dex.empty(), "dex", dex).str();
}

std::string SpotClearinghouseState::body() const { return request(type, user).str(); }

std::string ActiveAssetData::body() const { return request(type, user).add("coin", coin).str(); }

std::string UserFunding::body() const
{
  return request(type, user).add("startTime", startTime).addOpt("endTime", endTime).str();
}

std::string UserNonFundingLedgerUpdates::body() const
{
  return request(type, user).add("startTime", startTime).addOpt("endTime", endTime).str();
}

std::string UserFees::body() const { return request(type, user).str(); }

std::string UserRole::body() const { return request(type, user).str(); }

std::string SubAccounts::body() const { return request(type, user).str(); }

std::string ExtraAgents::body() const { return request(type, user).str(); }

std::string UserAbstraction::body() const { return request(type, user).str(); }

std::string UserDexAbstraction::body() const { return request(type, user).str(); }

std::string Referral::body() const { return request(type, user).str(); }

std::string MaxBuilderFee::body() const
{
  return request(type, user).add("builder", builder).str();
}

std::string ApprovedBuilders::body() const { return request(type, user).str(); }

std::string UserToMultiSigSigners::body() const { return request(type, user).str(); }

std::string IsVip::body() const { return request(type, user).str(); }

std::string LegalCheck::body() const { return request(type, user).str(); }

}  // namespace lrvx::hl::info
