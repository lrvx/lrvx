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
#include "lrvx-connectors/hyperliquid/hl_info_types_misc.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

// Requests to the info endpoint for portfolios, vaults, staking, borrow/lend
// and outcome markets.
//
// Each is an hl::InfoRequest (hl_info_client.h). `weight` is the cost against
// the 1200 per minute an IP may spend on REST. An unset optional parameter is
// left out of the body. Addresses are sent as given.

namespace lrvx::hl::info
{

// Account value and PnL histories of `user` over the periods day, week,
// month and all time, for the whole account and for perps alone.
struct Portfolio
{
  std::string user;

  using Response = hl::Portfolio;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "portfolio";
  std::string body() const;
};

// A vault: its description, portfolio, followers and relationship to other
// vaults. With `user` set, the answer's followerState is that user's own
// follower row. The answer is null for an address that is not a vault.
struct VaultDetails
{
  std::string vaultAddress;
  std::optional<std::string> user;

  using Response = std::optional<hl::VaultDetails>;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "vaultDetails";
  std::string body() const;
};

// The vaults `user` has deposited into, with the equity held in each.
struct UserVaultEquities
{
  std::string user;

  using Response = std::vector<hl::UserVaultEquity>;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "userVaultEquities";
  std::string body() const;
};

// Recently created vaults (under about two hours old), so often empty.
struct VaultSummaries
{
  using Response = std::vector<hl::VaultSummary>;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "vaultSummaries";
  std::string body() const;
};

// The vaults `user` leads.
struct LeadingVaults
{
  std::string user;

  using Response = std::vector<hl::LeadingVault>;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "leadingVaults";
  std::string body() const;
};

// The validators `user` delegates to, with the amount at each.
struct Delegations
{
  std::string user;

  using Response = std::vector<hl::Delegation>;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "delegations";
  std::string body() const;
};

// The staking balance of `user`: delegated, undelegated and pending
// withdrawal.
struct DelegatorSummary
{
  std::string user;

  using Response = hl::DelegatorSummary;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "delegatorSummary";
  std::string body() const;
};

// The staking events of `user`, newest first: delegations, deposits into
// staking and withdrawals from it. Costs additional weight per 20 items
// returned.
struct DelegatorHistory
{
  std::string user;

  using Response = std::vector<hl::DelegatorHistoryEntry>;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "delegatorHistory";
  std::string body() const;
};

// The staking rewards of `user`, newest first. Costs additional weight per 20
// items returned.
struct DelegatorRewards
{
  std::string user;

  using Response = std::vector<hl::DelegatorReward>;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "delegatorRewards";
  std::string body() const;
};

// Every validator with its stake, state, commission and uptime statistics.
struct ValidatorSummaries
{
  using Response = std::vector<hl::ValidatorSummary>;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "validatorSummaries";
  std::string body() const;
};

// What `user` supplies and borrows per token, and the health of the account.
struct BorrowLendUserState
{
  std::string user;

  using Response = hl::BorrowLendUserState;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "borrowLendUserState";
  std::string body() const;
};

// The lending reserve of one token: rates, utilisation, totals.
struct BorrowLendReserveState
{
  int64_t token{0};  // token index, not a spot pair index

  using Response = hl::BorrowLendReserveState;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "borrowLendReserveState";
  std::string body() const;
};

// The lending reserves of all tokens that have one.
struct AllBorrowLendReserveStates
{
  using Response = hl::BorrowLendReserveStates;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "allBorrowLendReserveStates";
  std::string body() const;
};

// The live outcomes and questions of the outcome markets, and who may deploy
// them.
struct OutcomeMeta
{
  using Response = hl::OutcomeMeta;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "outcomeMeta";
  std::string body() const;
};

// All templates outcomes and questions are deployed from.
struct OutcomeTemplates
{
  using Response = std::vector<hl::OutcomeTemplate>;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "outcomeTemplates";
  std::string body() const;
};

// How one outcome settled. The answer is null for an outcome that has not
// settled.
struct SettledOutcome
{
  int64_t outcome{0};

  using Response = std::optional<hl::SettledOutcome>;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "settledOutcome";
  std::string body() const;
};

// How many more outcomes the deployer of `venue` may register today and keep
// active.
struct OutcomeDeployerLimits
{
  std::string venue;

  using Response = hl::OutcomeDeployerLimits;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "outcomeDeployerLimits";
  std::string body() const;
};

using MiscRequests = std::tuple<Portfolio, VaultDetails, UserVaultEquities, VaultSummaries,
                                LeadingVaults, Delegations, DelegatorSummary, DelegatorHistory,
                                DelegatorRewards, ValidatorSummaries, BorrowLendUserState,
                                BorrowLendReserveState, AllBorrowLendReserveStates, OutcomeMeta,
                                OutcomeTemplates, SettledOutcome, OutcomeDeployerLimits>;

}  // namespace lrvx::hl::info
