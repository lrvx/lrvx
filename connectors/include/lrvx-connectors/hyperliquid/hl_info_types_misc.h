/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx-connectors/hyperliquid/hl_info_types_market.h"
#include "lrvx-connectors/hyperliquid/hl_json.h"

#include <simdjson.h>

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Typed answers of the info endpoint for portfolios, vaults, staking,
// borrow/lend and outcome markets.
//
// Tagged unions: `kind` (`type` for VaultRelationship) holds the tag as sent.
// A known tag fills the member of the same name and leaves `raw` empty. An
// unknown tag is not an error, since the venue adds variants without notice:
// no member is set and `raw` holds the whole union value as minified JSON.

namespace lrvx::hl
{

// A history: [time in ms, value] points, oldest first.
using TimedDecimal = std::pair<int64_t, Decimal>;

struct PortfolioPeriod
{
  std::vector<TimedDecimal> accountValueHistory;
  std::vector<TimedDecimal> pnlHistory;
  Decimal vlm;
};

template <>
struct Schema<PortfolioPeriod>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(PortfolioPeriod, accountValueHistory),
                 LRVX_HL_FIELD(PortfolioPeriod, pnlHistory), LRVX_HL_FIELD(PortfolioPeriod, vlm)};
};

// [period, data] pairs in the venue's order: "day", "week", "month",
// "allTime", then the perp-only "perpDay", "perpWeek", "perpMonth",
// "perpAllTime".
using Portfolio = std::vector<std::pair<std::string, PortfolioPeriod>>;

struct VaultFollower
{
  // An address, or "Leader" for the leader's own share in the followers list.
  std::string user;
  Decimal vaultEquity;
  Decimal pnl;
  Decimal allTimePnl;
  int64_t daysFollowing{0};
  int64_t vaultEntryTime{0};
  int64_t lockupUntil{0};
};

template <>
struct Schema<VaultFollower>
{
  static constexpr auto fields = std::tuple{
      LRVX_HL_FIELD(VaultFollower, user),          LRVX_HL_FIELD(VaultFollower, vaultEquity),
      LRVX_HL_FIELD(VaultFollower, pnl),           LRVX_HL_FIELD(VaultFollower, allTimePnl),
      LRVX_HL_FIELD(VaultFollower, daysFollowing), LRVX_HL_FIELD(VaultFollower, vaultEntryTime),
      LRVX_HL_FIELD(VaultFollower, lockupUntil)};
};

struct VaultRelationshipData
{
  std::vector<std::string> childAddresses;
};

template <>
struct Schema<VaultRelationshipData>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(VaultRelationshipData, childAddresses)};
};

// {"type": "normal"}, {"type": "child"} or
// {"type": "parent", "data": {"childAddresses": [...]}}.
struct VaultRelationship
{
  std::string type;
  std::optional<VaultRelationshipData> data;  // set for "parent" only
  Json raw;                                   // set for an unknown type only
};

// `type` is required. "parent" requires `data`; for "normal" and "child"
// `data` stays empty whatever the object carries.
bool hlDecode(simdjson::dom::element e, VaultRelationship& out, std::string& err);

// The venue sends the rates and the max* amounts as JSON numbers, so they are
// doubles: there is no exact text to keep.
struct VaultDetails
{
  std::string name;
  std::string vaultAddress;
  std::string leader;
  std::string description;
  Portfolio portfolio;
  double apr{0.0};
  // The row of the request's `user`; null when the request named none.
  std::optional<VaultFollower> followerState;
  double leaderFraction{0.0};
  double leaderCommission{0.0};
  std::vector<VaultFollower> followers;
  double maxDistributable{0.0};
  double maxWithdrawable{0.0};
  bool isClosed{false};
  VaultRelationship relationship;
  bool allowDeposits{false};
  bool alwaysCloseOnWithdraw{false};
};

template <>
struct Schema<VaultDetails>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(VaultDetails, name),
                                            LRVX_HL_FIELD(VaultDetails, vaultAddress),
                                            LRVX_HL_FIELD(VaultDetails, leader),
                                            LRVX_HL_FIELD(VaultDetails, description),
                                            LRVX_HL_FIELD(VaultDetails, portfolio),
                                            LRVX_HL_FIELD(VaultDetails, apr),
                                            LRVX_HL_FIELD(VaultDetails, followerState),
                                            LRVX_HL_FIELD(VaultDetails, leaderFraction),
                                            LRVX_HL_FIELD(VaultDetails, leaderCommission),
                                            LRVX_HL_FIELD(VaultDetails, followers),
                                            LRVX_HL_FIELD(VaultDetails, maxDistributable),
                                            LRVX_HL_FIELD(VaultDetails, maxWithdrawable),
                                            LRVX_HL_FIELD(VaultDetails, isClosed),
                                            LRVX_HL_FIELD(VaultDetails, relationship),
                                            LRVX_HL_FIELD(VaultDetails, allowDeposits),
                                            LRVX_HL_FIELD(VaultDetails, alwaysCloseOnWithdraw)};
};

struct UserVaultEquity
{
  std::string vaultAddress;
  Decimal equity;
  std::optional<int64_t> lockedUntilTimestamp;
};

template <>
struct Schema<UserVaultEquity>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(UserVaultEquity, vaultAddress),
                                            LRVX_HL_FIELD(UserVaultEquity, equity),
                                            LRVX_HL_FIELD(UserVaultEquity, lockedUntilTimestamp)};
};

struct VaultSummary
{
  std::string name;
  std::string vaultAddress;
  std::string leader;
  Decimal tvl;
  bool isClosed{false};
  VaultRelationship relationship;
  int64_t createTimeMillis{0};
};

template <>
struct Schema<VaultSummary>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(VaultSummary, name),
                                            LRVX_HL_FIELD(VaultSummary, vaultAddress),
                                            LRVX_HL_FIELD(VaultSummary, leader),
                                            LRVX_HL_FIELD(VaultSummary, tvl),
                                            LRVX_HL_FIELD(VaultSummary, isClosed),
                                            LRVX_HL_FIELD(VaultSummary, relationship),
                                            LRVX_HL_FIELD(VaultSummary, createTimeMillis)};
};

struct LeadingVault
{
  std::string address;
  std::string name;
};

template <>
struct Schema<LeadingVault>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(LeadingVault, address), LRVX_HL_FIELD(LeadingVault, name)};
};

struct Delegation
{
  std::string validator;
  Decimal amount;
  int64_t lockedUntilTimestamp{0};
};

template <>
struct Schema<Delegation>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(Delegation, validator), LRVX_HL_FIELD(Delegation, amount),
                 LRVX_HL_FIELD(Delegation, lockedUntilTimestamp)};
};

struct DelegatorSummary
{
  Decimal delegated;
  Decimal undelegated;
  Decimal totalPendingWithdrawal;
  int64_t nPendingWithdrawals{0};
};

template <>
struct Schema<DelegatorSummary>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(DelegatorSummary, delegated),
                                            LRVX_HL_FIELD(DelegatorSummary, undelegated),
                                            LRVX_HL_FIELD(DelegatorSummary, totalPendingWithdrawal),
                                            LRVX_HL_FIELD(DelegatorSummary, nPendingWithdrawals)};
};

// Tokens moved to a validator, or back from it when isUndelegate is set.
struct StakingDelegate
{
  std::string validator;
  Decimal amount;
  bool isUndelegate{false};
};

template <>
struct Schema<StakingDelegate>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(StakingDelegate, validator), LRVX_HL_FIELD(StakingDelegate, amount),
                 LRVX_HL_FIELD(StakingDelegate, isUndelegate)};
};

// A transfer from the spot balance into the staking balance.
struct StakingDeposit
{
  Decimal amount;
};

template <>
struct Schema<StakingDeposit>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(StakingDeposit, amount)};
};

// A transfer from staking back to spot. It appears twice in a history: phase
// "initiated", then "finalized" when the seven-day unstaking queue releases
// it. A finalized entry carries an all-zero hash.
struct StakingWithdrawal
{
  Decimal amount;
  std::string phase;
};

template <>
struct Schema<StakingWithdrawal>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(StakingWithdrawal, amount), LRVX_HL_FIELD(StakingWithdrawal, phase)};
};

// An object whose single key names the variant: {"delegate": {...}},
// {"cDeposit": {...}} or {"withdrawal": {...}}.
struct DelegatorDelta
{
  std::string kind;
  std::optional<StakingDelegate> delegate;
  std::optional<StakingDeposit> cDeposit;
  std::optional<StakingWithdrawal> withdrawal;
  Json raw;
};

// Fails unless the value is an object with exactly one key.
bool hlDecode(simdjson::dom::element e, DelegatorDelta& out, std::string& err);

struct DelegatorHistoryEntry
{
  int64_t time{0};
  std::string hash;
  DelegatorDelta delta;
};

template <>
struct Schema<DelegatorHistoryEntry>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(DelegatorHistoryEntry, time),
                                            LRVX_HL_FIELD(DelegatorHistoryEntry, hash),
                                            LRVX_HL_FIELD(DelegatorHistoryEntry, delta)};
};

struct DelegatorReward
{
  int64_t time{0};
  std::string source;  // "delegation" or "commission"
  Decimal totalAmount;
};

template <>
struct Schema<DelegatorReward>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(DelegatorReward, time), LRVX_HL_FIELD(DelegatorReward, source),
                 LRVX_HL_FIELD(DelegatorReward, totalAmount)};
};

struct ValidatorPeriodStats
{
  Decimal uptimeFraction;
  Decimal predictedApr;
  int64_t nSamples{0};
};

template <>
struct Schema<ValidatorPeriodStats>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(ValidatorPeriodStats, uptimeFraction),
                                            LRVX_HL_FIELD(ValidatorPeriodStats, predictedApr),
                                            LRVX_HL_FIELD(ValidatorPeriodStats, nSamples)};
};

struct ValidatorSummary
{
  std::string validator;
  std::string signer;
  std::string name;
  std::string description;
  int64_t nRecentBlocks{0};
  int64_t stake{0};  // an integer on the wire, not a decimal string
  bool isJailed{false};
  std::optional<int64_t> unjailableAfter;
  bool isActive{false};
  Decimal commission;
  // [period, stats] pairs: "day", "week", "month".
  std::vector<std::pair<std::string, ValidatorPeriodStats>> stats;
};

template <>
struct Schema<ValidatorSummary>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(ValidatorSummary, validator),
                                            LRVX_HL_FIELD(ValidatorSummary, signer),
                                            LRVX_HL_FIELD(ValidatorSummary, name),
                                            LRVX_HL_FIELD(ValidatorSummary, description),
                                            LRVX_HL_FIELD(ValidatorSummary, nRecentBlocks),
                                            LRVX_HL_FIELD(ValidatorSummary, stake),
                                            LRVX_HL_FIELD(ValidatorSummary, isJailed),
                                            LRVX_HL_FIELD(ValidatorSummary, unjailableAfter),
                                            LRVX_HL_FIELD(ValidatorSummary, isActive),
                                            LRVX_HL_FIELD(ValidatorSummary, commission),
                                            LRVX_HL_FIELD(ValidatorSummary, stats)};
};

struct BorrowLendBalance
{
  Decimal basis;
  Decimal value;
};

template <>
struct Schema<BorrowLendBalance>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(BorrowLendBalance, basis), LRVX_HL_FIELD(BorrowLendBalance, value)};
};

struct BorrowLendTokenState
{
  BorrowLendBalance borrow;
  BorrowLendBalance supply;
};

template <>
struct Schema<BorrowLendTokenState>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(BorrowLendTokenState, borrow),
                                            LRVX_HL_FIELD(BorrowLendTokenState, supply)};
};

struct BorrowLendUserState
{
  // [token index, state] pairs.
  std::vector<std::pair<int64_t, BorrowLendTokenState>> tokenToState;
  // "healthy", "atRisk", "marketLiquidatable" or "backstopLiquidatable".
  std::string health;
  // Null while the account borrows nothing.
  std::optional<Decimal> healthFactor;
};

template <>
struct Schema<BorrowLendUserState>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(BorrowLendUserState, tokenToState),
                                            LRVX_HL_FIELD(BorrowLendUserState, health),
                                            LRVX_HL_FIELD(BorrowLendUserState, healthFactor)};
};

struct BorrowLendReserveState
{
  Decimal borrowYearlyRate;
  Decimal supplyYearlyRate;
  Decimal balance;
  Decimal utilization;
  Decimal oraclePx;
  Decimal ltv;
  Decimal totalSupplied;
  Decimal totalBorrowed;
};

template <>
struct Schema<BorrowLendReserveState>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(BorrowLendReserveState, borrowYearlyRate),
                                            LRVX_HL_FIELD(BorrowLendReserveState, supplyYearlyRate),
                                            LRVX_HL_FIELD(BorrowLendReserveState, balance),
                                            LRVX_HL_FIELD(BorrowLendReserveState, utilization),
                                            LRVX_HL_FIELD(BorrowLendReserveState, oraclePx),
                                            LRVX_HL_FIELD(BorrowLendReserveState, ltv),
                                            LRVX_HL_FIELD(BorrowLendReserveState, totalSupplied),
                                            LRVX_HL_FIELD(BorrowLendReserveState, totalBorrowed)};
};

// [token index, reserve state] pairs, one per token that has a reserve.
using BorrowLendReserveStates = std::vector<std::pair<int64_t, BorrowLendReserveState>>;

// Splits an outcome or question description, `|`-separated `key:value` text
// such as "class:priceBinary|underlying:BTC|period:1d". For each part:
//  - an empty part is skipped;
//  - a part splits at its first colon: "perp:xyz:CL" gives perp -> "xyz:CL";
//  - a part without a colon is a key with an empty value;
//  - nothing is trimmed or unescaped;
//  - a repeated key keeps its first value.
std::map<std::string, std::string, std::less<>> parseOutcomeDescription(std::string_view text);

struct OutcomeSideSpec
{
  std::string name;
  std::optional<int64_t> token;
};

template <>
struct Schema<OutcomeSideSpec>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(OutcomeSideSpec, name), LRVX_HL_FIELD(OutcomeSideSpec, token)};
};

// `name` is "Recurring", "Recurring Named Outcome", "Recurring Fallback",
// "template:<template id>", or "template fallback". For the coin, token and
// asset id of `outcome`, see outcomeAssetId().
struct OutcomeSpec
{
  int64_t outcome{0};
  std::string name;
  // See parseOutcomeDescription(). Not always key:value text: a fallback
  // outcome's is "other" and some are empty.
  std::string description;
  std::vector<OutcomeSideSpec> sideSpecs;
  std::optional<std::string> quoteToken;
  // Only on outcomes deployed from a template.
  std::optional<std::string> venue;
  std::optional<Decimal> deployerFeeScale;
  std::optional<std::string> deployer;
};

template <>
struct Schema<OutcomeSpec>
{
  static constexpr auto fields = std::tuple{
      LRVX_HL_FIELD(OutcomeSpec, outcome),          LRVX_HL_FIELD(OutcomeSpec, name),
      LRVX_HL_FIELD(OutcomeSpec, description),      LRVX_HL_FIELD(OutcomeSpec, sideSpecs),
      LRVX_HL_FIELD(OutcomeSpec, quoteToken),       LRVX_HL_FIELD(OutcomeSpec, venue),
      LRVX_HL_FIELD(OutcomeSpec, deployerFeeScale), LRVX_HL_FIELD(OutcomeSpec, deployer)};
};

// A question groups named outcomes; `fallbackOutcome` is the outcome the
// protocol creates next to them.
struct OutcomeQuestion
{
  int64_t question{0};
  std::string name;
  std::string description;
  int64_t fallbackOutcome{0};
  std::vector<int64_t> namedOutcomes;
  std::vector<int64_t> settledNamedOutcomes;
};

template <>
struct Schema<OutcomeQuestion>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(OutcomeQuestion, question),
                                            LRVX_HL_FIELD(OutcomeQuestion, name),
                                            LRVX_HL_FIELD(OutcomeQuestion, description),
                                            LRVX_HL_FIELD(OutcomeQuestion, fallbackOutcome),
                                            LRVX_HL_FIELD(OutcomeQuestion, namedOutcomes),
                                            LRVX_HL_FIELD(OutcomeQuestion, settledNamedOutcomes)};
};

struct OutcomeDeployer
{
  std::string deployer;
  std::string venue;
  // [action, addresses allowed to send it] pairs.
  std::vector<std::pair<SubDeployerAction, std::vector<std::string>>> subDeployers;
};

template <>
struct Schema<OutcomeDeployer>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(OutcomeDeployer, deployer), LRVX_HL_FIELD(OutcomeDeployer, venue),
                 LRVX_HL_FIELD(OutcomeDeployer, subDeployers)};
};

struct OutcomeMeta
{
  std::vector<OutcomeSpec> outcomes;
  std::optional<std::vector<OutcomeQuestion>> questions;
  std::optional<std::vector<OutcomeDeployer>> deployers;
  std::optional<Decimal> feeScale;
};

template <>
struct Schema<OutcomeMeta>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(OutcomeMeta, outcomes), LRVX_HL_FIELD(OutcomeMeta, questions),
                 LRVX_HL_FIELD(OutcomeMeta, deployers), LRVX_HL_FIELD(OutcomeMeta, feeScale)};
};

struct StandaloneOutcomeRole
{
  std::vector<std::string> sideNames;
};

template <>
struct Schema<StandaloneOutcomeRole>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(StandaloneOutcomeRole, sideNames)};
};

struct QuestionOutcomeRole
{
  std::string parent;  // id of the question template
};

template <>
struct Schema<QuestionOutcomeRole>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(QuestionOutcomeRole, parent)};
};

// What a template deploys: the string "question" (no member), or an object
// with one key, {"standaloneOutcome": {"sideNames": [...]}} or
// {"questionOutcome": {"parent": "<question template id>"}}. `kind` is the
// string or the key.
struct OutcomeTemplateRole
{
  std::string kind;
  std::optional<StandaloneOutcomeRole> standaloneOutcome;
  std::optional<QuestionOutcomeRole> questionOutcome;
  Json raw;
};

// An unknown string is kept in `raw` as JSON, quotes included. Fails on an
// object without exactly one key, and on anything but a string or an object.
bool hlDecode(simdjson::dom::element e, OutcomeTemplateRole& out, std::string& err);

struct OutcomeTemplate
{
  std::string id;
  OutcomeTemplateRole role;
  // `name` and `description` carry {keyword} placeholders.
  std::string name;
  std::string description;
  // [keyword, value type] pairs; types include "string", "shortString",
  // "dateTime", "uInt", "uDecimal" and "hlPerp".
  std::vector<std::pair<std::string, std::string>> keywords;
};

template <>
struct Schema<OutcomeTemplate>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(OutcomeTemplate, id), LRVX_HL_FIELD(OutcomeTemplate, role),
                 LRVX_HL_FIELD(OutcomeTemplate, name), LRVX_HL_FIELD(OutcomeTemplate, description),
                 LRVX_HL_FIELD(OutcomeTemplate, keywords)};
};

// The question of a settled outcome, keyed by the question's state:
// {"active": 778} or {"settled": 778}.
struct OutcomeQuestionId
{
  std::string kind;
  std::optional<int64_t> active;
  std::optional<int64_t> settled;
  Json raw;
};

// Fails unless the value is an object with exactly one key.
bool hlDecode(simdjson::dom::element e, OutcomeQuestionId& out, std::string& err);

struct SettledOutcomeQuestion
{
  OutcomeQuestionId question;
  std::string name;
  std::string description;
};

template <>
struct Schema<SettledOutcomeQuestion>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(SettledOutcomeQuestion, question),
                                            LRVX_HL_FIELD(SettledOutcomeQuestion, name),
                                            LRVX_HL_FIELD(SettledOutcomeQuestion, description)};
};

struct SettledOutcome
{
  OutcomeSpec spec;
  // "1.0" resolved to Yes, "0.0" to No.
  Decimal settleFraction;
  // Free text from the settlement, e.g. "price:79980".
  std::string details;
  // Only for a named outcome of a question.
  std::optional<SettledOutcomeQuestion> question;
};

template <>
struct Schema<SettledOutcome>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(SettledOutcome, spec), LRVX_HL_FIELD(SettledOutcome, settleFraction),
                 LRVX_HL_FIELD(SettledOutcome, details), LRVX_HL_FIELD(SettledOutcome, question)};
};

struct OutcomeDeployerLimits
{
  int64_t nDailyOutcomesRemaining{0};
  int64_t nActiveOutcomesRemaining{0};
};

template <>
struct Schema<OutcomeDeployerLimits>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(OutcomeDeployerLimits, nDailyOutcomesRemaining),
                 LRVX_HL_FIELD(OutcomeDeployerLimits, nActiveOutcomesRemaining)};
};

}  // namespace lrvx::hl
