/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx-connectors/hyperliquid/hl_info_client.h"
#include "lrvx-connectors/hyperliquid/hl_info_types_account.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <variant>
#include <vector>

// The info endpoint's account and trading requests. Each struct holds the
// parameters of one request and satisfies hl::InfoRequest:
//
//   hl::InfoClient info{transport, hl::kMainnetApiUrl};
//   auto state = info.call(hl::info::ClearinghouseState{.user = address});
//
// A plain member is required. An unset std::optional member or an empty `dex`
// is left out of the body, so the venue applies its default. `user` is the
// account itself (master, sub-account or vault): an agent wallet's address
// gives an empty answer, not an error.
//
// `weight` is the cost against the 1200 per minute an IP may spend on REST.

namespace lrvx::hl::info
{

// The user's open orders. With dex empty: the orders on the first perp dex
// and the spot orders. With a dex name: the orders on that perp dex only.
struct OpenOrders
{
  std::string user;
  std::string dex;

  using Response = std::vector<hl::OpenOrder>;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "openOrders";
  std::string body() const;
};

// The user's open orders with trigger, TP/SL and order type details. dex as
// in OpenOrders.
struct FrontendOpenOrders
{
  std::string user;
  std::string dex;

  using Response = std::vector<hl::FrontendOrder>;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "frontendOpenOrders";
  std::string body() const;
};

// The user's most recent fills, newest first, 2000 at most. Costs additional
// weight per 20 fills returned.
struct UserFills
{
  std::string user;
  // true merges the partial fills of one crossing order against several
  // resting orders, and those of one resting order within one block.
  std::optional<bool> aggregateByTime;

  using Response = std::vector<hl::UserFill>;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "userFills";
  std::string body() const;
};

// The user's fills between startTime and endTime (ms, both inclusive; endTime
// defaults to now), oldest first. 2000 fills per answer at most: to read on,
// ask again with startTime set to the time of the last fill returned. Only
// the 10000 most recent fills can be reached. Costs additional weight per 20
// fills returned.
struct UserFillsByTime
{
  std::string user;
  int64_t startTime{0};
  std::optional<int64_t> endTime;
  std::optional<bool> aggregateByTime;  // as in UserFills

  using Response = std::vector<hl::UserFill>;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "userFillsByTime";
  std::string body() const;
};

// The user's address-based request budget: what was used, the cap earned by
// traded volume, and the surplus.
struct UserRateLimit
{
  std::string user;

  using Response = hl::UserRateLimit;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "userRateLimit";
  std::string body() const;
};

// One order of the user and the state it is in, found by the venue's order id
// (written as a JSON number) or by the client order id the order was sent with
// (a 16-byte hex string, written as a JSON string). An order the venue does
// not know answers with status "unknownOid", not with an error.
struct OrderStatus
{
  std::string user;
  std::variant<uint64_t, std::string> oid;

  using Response = hl::OrderStatusResponse;
  static constexpr int weight = 2;
  static constexpr std::string_view type = "orderStatus";
  std::string body() const;
};

// The user's most recent orders with every state each went through, newest
// first, 2000 entries at most. Costs additional weight per 20 entries
// returned.
struct HistoricalOrders
{
  std::string user;

  using Response = std::vector<hl::OrderWithStatus>;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "historicalOrders";
  std::string body() const;
};

// The fills of the user's TWAP slices, newest first, 2000 at most. Costs
// additional weight per 20 fills returned.
struct UserTwapSliceFills
{
  std::string user;

  using Response = std::vector<hl::TwapSliceFill>;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "userTwapSliceFills";
  std::string body() const;
};

// The fills of the user's TWAP slices between startTime and endTime (ms, both
// inclusive; endTime defaults to now). Paginates as UserFillsByTime does.
// Costs additional weight per 20 fills returned.
struct UserTwapSliceFillsByTime
{
  std::string user;
  int64_t startTime{0};
  std::optional<int64_t> endTime;

  using Response = std::vector<hl::TwapSliceFill>;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "userTwapSliceFillsByTime";
  std::string body() const;
};

// Every state change of the user's TWAP orders, newest first. Costs
// additional weight per 20 entries returned.
struct TwapHistory
{
  std::string user;

  using Response = std::vector<hl::TwapHistoryEntry>;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "twapHistory";
  std::string body() const;
};

// The user's perpetuals account on one perp dex: margin summary and open
// positions. dex empty is the first perp dex. Under a unified account or
// portfolio margin the trading balance is in SpotClearinghouseState instead.
struct ClearinghouseState
{
  std::string user;
  std::string dex;

  using Response = hl::ClearinghouseState;
  static constexpr int weight = 2;
  static constexpr std::string_view type = "clearinghouseState";
  std::string body() const;
};

// The user's token balances.
struct SpotClearinghouseState
{
  std::string user;

  using Response = hl::SpotClearinghouseState;
  static constexpr int weight = 2;
  static constexpr std::string_view type = "spotClearinghouseState";
  std::string body() const;
};

// The user's leverage in one coin and the sizes it may still trade there.
// coin is named as everywhere on this endpoint: "BTC", "xyz:XYZ100" on a
// builder dex.
struct ActiveAssetData
{
  std::string user;
  std::string coin;

  using Response = hl::ActiveAssetData;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "activeAssetData";
  std::string body() const;
};

// The user's funding payments between startTime and endTime (ms, both
// inclusive; endTime defaults to now), oldest first. 500 entries per answer
// at most: to read on, ask again with startTime set to the time of the last
// entry returned. Costs additional weight per 20 entries returned.
struct UserFunding
{
  std::string user;
  int64_t startTime{0};
  std::optional<int64_t> endTime;

  using Response = std::vector<hl::UserFunding>;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "userFunding";
  std::string body() const;
};

// The user's ledger entries other than funding (deposits, withdrawals,
// transfers, liquidations, vault and staking movements) between startTime and
// endTime (ms, both inclusive; endTime defaults to now), oldest first.
// Paginates as UserFunding does.
struct UserNonFundingLedgerUpdates
{
  std::string user;
  int64_t startTime{0};
  std::optional<int64_t> endTime;

  using Response = std::vector<hl::LedgerUpdate>;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "userNonFundingLedgerUpdates";
  std::string body() const;
};

// The venue's fee schedule, the user's volume of the last days and the rates
// the user pays.
struct UserFees
{
  std::string user;

  using Response = hl::UserFees;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "userFees";
  std::string body() const;
};

// What an address is: a user, an agent wallet (and whose), a vault, a
// sub-account (and whose), or unknown to the venue.
struct UserRole
{
  std::string user;

  using Response = hl::UserRole;
  static constexpr int weight = 60;
  static constexpr std::string_view type = "userRole";
  std::string body() const;
};

// The sub-accounts of a master account, each with its perpetuals and spot
// state. The answer is null, not an empty list, for an account that has
// none.
struct SubAccounts
{
  std::string user;

  using Response = std::optional<std::vector<hl::SubAccount>>;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "subAccounts";
  std::string body() const;
};

// The named agents (API wallets) approved to sign for the user.
struct ExtraAgents
{
  std::string user;

  using Response = std::vector<hl::ExtraAgent>;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "extraAgents";
  std::string body() const;
};

// How the user's balances are pooled: "default", "disabled",
// "unifiedAccount", "portfolioMargin" or "dexAbstraction".
struct UserAbstraction
{
  std::string user;

  using Response = std::string;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "userAbstraction";
  std::string body() const;
};

// Whether the user enabled HIP-3 dex abstraction. Mainnet may reject this
// request with HTTP 422; UserAbstraction reports the same as "dexAbstraction".
struct UserDexAbstraction
{
  std::string user;

  using Response = bool;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "userDexAbstraction";
  std::string body() const;
};

// The user's referral state: who referred it, its rewards, and the users it
// referred.
struct Referral
{
  std::string user;

  using Response = hl::Referral;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "referral";
  std::string body() const;
};

// The highest fee the user approved for one builder, in tenths of a basis
// point: 1 is 0.001%. 0 for a builder the user has not approved.
struct MaxBuilderFee
{
  std::string user;
  std::string builder;

  using Response = int64_t;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "maxBuilderFee";
  std::string body() const;
};

// The addresses of the builders the user approved a fee for.
struct ApprovedBuilders
{
  std::string user;

  using Response = std::vector<std::string>;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "approvedBuilders";
  std::string body() const;
};

// The signers and the threshold of a multi-sig account. The answer is null
// for an account that is not multi-sig.
struct UserToMultiSigSigners
{
  std::string user;

  using Response = std::optional<hl::MultiSigSigners>;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "userToMultiSigSigners";
  std::string body() const;
};

// Whether the user has VIP status.
struct IsVip
{
  std::string user;

  using Response = std::optional<bool>;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "isVip";
  std::string body() const;
};

// Whether the user accepted the terms and may use the venue.
struct LegalCheck
{
  std::string user;

  using Response = hl::LegalCheck;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "legalCheck";
  std::string body() const;
};

// Every request of this file, for code that walks them all.
using AccountRequests =
    std::tuple<OpenOrders, FrontendOpenOrders, UserFills, UserFillsByTime, UserRateLimit,
               OrderStatus, HistoricalOrders, UserTwapSliceFills, UserTwapSliceFillsByTime,
               TwapHistory, ClearinghouseState, SpotClearinghouseState, ActiveAssetData,
               UserFunding, UserNonFundingLedgerUpdates, UserFees, UserRole, SubAccounts,
               ExtraAgents, UserAbstraction, UserDexAbstraction, Referral, MaxBuilderFee,
               ApprovedBuilders, UserToMultiSigSigners, IsVip, LegalCheck>;

}  // namespace lrvx::hl::info
