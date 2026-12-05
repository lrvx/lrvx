/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx-connectors/hyperliquid/hl_json.h"

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

// Typed answers of the info endpoint's market data and metadata requests:
// mids, books, candles, trades, perp and spot universes with their asset
// contexts, perp dex and token metadata, funding, and auctions. The requests
// are in hl_info_requests_market.h. A std::optional member may be absent or
// null.

namespace lrvx::hl
{

// An order or a cancel names its asset by an integer, a book or a trade by a
// coin string. Both derive from the asset's position in the metadata.

// A perp of the first perp dex: its index in the universe of `meta`.
constexpr int perpAssetId(int indexInMeta) noexcept { return indexInMeta; }

// A perp of a builder-deployed dex. perpDexIndex is the dex's index in the
// answer to `perpDexs` (the first perp dex is index 0 there), indexInMeta the
// index in the universe of that dex's `meta`.
constexpr int builderPerpAssetId(int perpDexIndex, int indexInMeta) noexcept
{
  return 100000 + perpDexIndex * 10000 + indexInMeta;
}

// A spot pair. spotIndex is the `index` member of the pair in the universe of
// `spotMeta`, which is neither its position in that array nor a token index.
constexpr int spotAssetId(int spotIndex) noexcept { return 10000 + spotIndex; }

// An outcome side. side is 0 or 1.
constexpr int outcomeEncoding(int outcome, int side) noexcept { return 10 * outcome + side; }
constexpr int outcomeAssetId(int outcome, int side) noexcept
{
  return 100000000 + outcomeEncoding(outcome, side);
}

// The coin of a spot pair, "@107". The one pair the venue names differently
// is PURR/USDC (spot index 0 on mainnet): its coin is "PURR/USDC", which is
// also its `name` in `spotMeta`.
inline std::string spotCoin(int spotIndex) { return "@" + std::to_string(spotIndex); }

// The coin of an outcome side, "#10", and the name of its token, "+10".
inline std::string outcomeCoin(int outcome, int side)
{
  return "#" + std::to_string(outcomeEncoding(outcome, side));
}
inline std::string outcomeTokenName(int outcome, int side)
{
  return "+" + std::to_string(outcomeEncoding(outcome, side));
}

// A list the venue sends as [[name, decimal], ...], sorted by name.
using NamedDecimals = std::vector<std::pair<std::string, Decimal>>;

// A Dutch auction for gas: the perp and spot deploy auctions and the gossip
// priority slots all report this.
struct GasAuction
{
  int64_t startTimeSeconds = 0;
  int64_t durationSeconds = 0;
  Decimal startGas;
  std::optional<Decimal> currentGas;  // null once the auction has ended
  std::optional<Decimal> endGas;      // null while the auction runs
};

template <>
struct Schema<GasAuction>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(GasAuction, startTimeSeconds),
                 LRVX_HL_FIELD(GasAuction, durationSeconds), LRVX_HL_FIELD(GasAuction, startGas),
                 LRVX_HL_FIELD(GasAuction, currentGas), LRVX_HL_FIELD(GasAuction, endGas)};
};

// A decimal the venue may send as a JSON number or as a decimal string.
struct DecimalOrNumber
{
  Decimal value;
};

// A decimal string is kept as is. A JSON integer becomes its digits. Any other
// number becomes the shortest fixed-notation text that reads back as the same
// double (2.5e3 gives "2500"). Anything else fails.
bool hlDecode(simdjson::dom::element e, DecimalOrNumber& out, std::string& err);

// Coin to mid price. With the first perp dex the answer also carries the spot
// pairs ("PURR/USDC", "@107") and the outcome sides ("#10").
using AllMids = std::map<std::string, Decimal, std::less<>>;

struct L2Level
{
  Decimal px;
  Decimal sz;
  int64_t n = 0;  // number of orders resting at the price
};

template <>
struct Schema<L2Level>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(L2Level, px), LRVX_HL_FIELD(L2Level, sz), LRVX_HL_FIELD(L2Level, n)};
};

struct L2Book
{
  std::string coin;
  int64_t time = 0;
  // Bids first, best price first on both sides.
  std::pair<std::vector<L2Level>, std::vector<L2Level>> levels;
  // Sent only when the request asked for aggregation (nSigFigs).
  std::optional<Decimal> spread;

  const std::vector<L2Level>& bids() const noexcept { return levels.first; }
  const std::vector<L2Level>& asks() const noexcept { return levels.second; }
};

template <>
struct Schema<L2Book>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(L2Book, coin), LRVX_HL_FIELD(L2Book, time),
                 LRVX_HL_FIELD(L2Book, levels), LRVX_HL_FIELD(L2Book, spread)};
};

struct Candle
{
  int64_t t = 0;  // open time, ms
  int64_t T = 0;  // close time, ms
  std::string s;  // coin
  std::string i;  // interval
  Decimal o;
  Decimal c;
  Decimal h;
  Decimal l;
  Decimal v;      // volume in the base asset
  int64_t n = 0;  // number of trades
};

template <>
struct Schema<Candle>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(Candle, t), LRVX_HL_FIELD(Candle, T), LRVX_HL_FIELD(Candle, s),
                 LRVX_HL_FIELD(Candle, i), LRVX_HL_FIELD(Candle, o), LRVX_HL_FIELD(Candle, c),
                 LRVX_HL_FIELD(Candle, h), LRVX_HL_FIELD(Candle, l), LRVX_HL_FIELD(Candle, v),
                 LRVX_HL_FIELD(Candle, n)};
};

struct Trade
{
  std::string coin;
  std::string side;  // "B" buy, "A" sell
  Decimal px;
  Decimal sz;
  int64_t time = 0;
  // All zeroes for the fill of a TWAP slice, which the venue gives no hash.
  std::string hash;
  uint64_t tid = 0;
  std::pair<std::string, std::string> users;  // buyer, seller
};

template <>
struct Schema<Trade>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(Trade, coin), LRVX_HL_FIELD(Trade, side), LRVX_HL_FIELD(Trade, px),
                 LRVX_HL_FIELD(Trade, sz),   LRVX_HL_FIELD(Trade, time), LRVX_HL_FIELD(Trade, hash),
                 LRVX_HL_FIELD(Trade, tid),  LRVX_HL_FIELD(Trade, users)};
};

struct MarginTier
{
  Decimal lowerBound;  // position notional from which the tier applies
  int maxLeverage = 0;
};

template <>
struct Schema<MarginTier>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(MarginTier, lowerBound), LRVX_HL_FIELD(MarginTier, maxLeverage)};
};

struct MarginTable
{
  std::string description;
  std::vector<MarginTier> marginTiers;
};

template <>
struct Schema<MarginTable>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(MarginTable, description), LRVX_HL_FIELD(MarginTable, marginTiers)};
};

// One entry of a perp universe. Its position in the universe is the asset's
// index (see perpAssetId).
struct PerpAssetMeta
{
  std::string name;  // "BTC"; "xyz:XYZ100" on a builder-deployed dex
  int szDecimals = 0;
  int maxLeverage = 0;
  std::optional<int> marginTableId;
  // The venue sends these two only as `true`.
  std::optional<bool> onlyIsolated;  // deprecated by the venue in favour of marginMode
  std::optional<bool> isDelisted;
  std::optional<std::string> marginMode;  // "strictIsolated" or "noCross"

  // Builder-deployed dexes only.
  std::optional<std::string> growthMode;                // "enabled"
  std::optional<std::string> lastGrowthModeChangeTime;  // usually absent
  // "YYYY-MM-DDThh:mm:ss.fffffffff", no zone.
  std::optional<std::string> lastFeeScaleChangeTime;
  std::optional<Decimal> deployerFeeScale;
};

template <>
struct Schema<PerpAssetMeta>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(PerpAssetMeta, name),
                                            LRVX_HL_FIELD(PerpAssetMeta, szDecimals),
                                            LRVX_HL_FIELD(PerpAssetMeta, maxLeverage),
                                            LRVX_HL_FIELD(PerpAssetMeta, marginTableId),
                                            LRVX_HL_FIELD(PerpAssetMeta, onlyIsolated),
                                            LRVX_HL_FIELD(PerpAssetMeta, isDelisted),
                                            LRVX_HL_FIELD(PerpAssetMeta, marginMode),
                                            LRVX_HL_FIELD(PerpAssetMeta, growthMode),
                                            LRVX_HL_FIELD(PerpAssetMeta, lastGrowthModeChangeTime),
                                            LRVX_HL_FIELD(PerpAssetMeta, lastFeeScaleChangeTime),
                                            LRVX_HL_FIELD(PerpAssetMeta, deployerFeeScale)};
};

struct PerpMeta
{
  std::vector<PerpAssetMeta> universe;
  // Table id and table.
  std::vector<std::pair<int, MarginTable>> marginTables;
  // Index of the token the dex margins in (0 is USDC).
  std::optional<int> collateralToken;
};

template <>
struct Schema<PerpMeta>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(PerpMeta, universe), LRVX_HL_FIELD(PerpMeta, marginTables),
                 LRVX_HL_FIELD(PerpMeta, collateralToken)};
};

// The live state of one perp. An asset nobody quotes (a delisted one, an
// illiquid one) has null midPx, premium and impactPxs.
struct PerpAssetCtx
{
  Decimal funding;
  Decimal openInterest;
  Decimal prevDayPx;
  Decimal dayNtlVlm;
  std::optional<Decimal> premium;
  Decimal oraclePx;
  Decimal markPx;
  std::optional<Decimal> midPx;
  std::optional<std::pair<Decimal, Decimal>> impactPxs;  // bid, ask
  std::optional<Decimal> dayBaseVlm;
};

template <>
struct Schema<PerpAssetCtx>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(PerpAssetCtx, funding),   LRVX_HL_FIELD(PerpAssetCtx, openInterest),
                 LRVX_HL_FIELD(PerpAssetCtx, prevDayPx), LRVX_HL_FIELD(PerpAssetCtx, dayNtlVlm),
                 LRVX_HL_FIELD(PerpAssetCtx, premium),   LRVX_HL_FIELD(PerpAssetCtx, oraclePx),
                 LRVX_HL_FIELD(PerpAssetCtx, markPx),    LRVX_HL_FIELD(PerpAssetCtx, midPx),
                 LRVX_HL_FIELD(PerpAssetCtx, impactPxs), LRVX_HL_FIELD(PerpAssetCtx, dayBaseVlm)};
};

// The universe and, at the same indices, each asset's context.
using MetaAndAssetCtxs = std::pair<PerpMeta, std::vector<PerpAssetCtx>>;

// One PerpMeta per perp dex, in the order of `perpDexs`.
using AllPerpMetas = std::vector<PerpMeta>;

// What a sub-deployer is allowed to send. A deployer action is a string
// ("setOracle"); a HIP-3* operation is an object ({"hip3Star":"setOracle"}).
// The set is open, so any non-string value is kept as JSON.
struct SubDeployerAction
{
  std::variant<std::string, Json> value;

  // The string form; empty for any other.
  std::string_view name() const noexcept
  {
    const std::string* s = std::get_if<std::string>(&value);
    return s != nullptr ? std::string_view{*s} : std::string_view{};
  }

  friend bool operator==(const SubDeployerAction&, const SubDeployerAction&) = default;
};

// Never fails.
bool hlDecode(simdjson::dom::element e, SubDeployerAction& out, std::string& err);

struct PerpDex
{
  std::string name;
  std::string fullName;
  std::string deployer;
  std::optional<std::string> oracleUpdater;
  std::optional<std::string> feeRecipient;
  NamedDecimals assetToStreamingOiCap;
  NamedDecimals assetToFundingMultiplier;
  // Each action and the addresses allowed to send it.
  std::optional<std::vector<std::pair<SubDeployerAction, std::vector<std::string>>>> subDeployers;
  std::optional<NamedDecimals> assetToFundingInterestRate;
  std::optional<NamedDecimals> assetToFundingClamp;
};

template <>
struct Schema<PerpDex>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(PerpDex, name),
                                            LRVX_HL_FIELD(PerpDex, fullName),
                                            LRVX_HL_FIELD(PerpDex, deployer),
                                            LRVX_HL_FIELD(PerpDex, oracleUpdater),
                                            LRVX_HL_FIELD(PerpDex, feeRecipient),
                                            LRVX_HL_FIELD(PerpDex, assetToStreamingOiCap),
                                            LRVX_HL_FIELD(PerpDex, assetToFundingMultiplier),
                                            LRVX_HL_FIELD(PerpDex, subDeployers),
                                            LRVX_HL_FIELD(PerpDex, assetToFundingInterestRate),
                                            LRVX_HL_FIELD(PerpDex, assetToFundingClamp)};
};

// Element i describes perp dex i. Element 0 is null: the first perp dex has
// no deployer.
using PerpDexs = std::vector<std::optional<PerpDex>>;

struct PerpDexLimits
{
  Decimal totalOiCap;
  Decimal oiSzCapPerPerp;
  Decimal maxTransferNtl;
  NamedDecimals coinToOiCap;
};

template <>
struct Schema<PerpDexLimits>
{
  static constexpr auto fields = std::tuple{
      LRVX_HL_FIELD(PerpDexLimits, totalOiCap), LRVX_HL_FIELD(PerpDexLimits, oiSzCapPerPerp),
      LRVX_HL_FIELD(PerpDexLimits, maxTransferNtl), LRVX_HL_FIELD(PerpDexLimits, coinToOiCap)};
};

struct PerpDexStatus
{
  Decimal totalNetDeposit;
};

template <>
struct Schema<PerpDexStatus>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(PerpDexStatus, totalNetDeposit)};
};

// Coins whose open interest is at its cap.
using PerpsAtOpenInterestCap = std::vector<std::string>;

struct PerpAnnotation
{
  std::string category;
  std::string description;
  std::optional<std::string> displayName;
  std::optional<std::vector<std::string>> keywords;
};

template <>
struct Schema<PerpAnnotation>
{
  static constexpr auto fields = std::tuple{
      LRVX_HL_FIELD(PerpAnnotation, category), LRVX_HL_FIELD(PerpAnnotation, description),
      LRVX_HL_FIELD(PerpAnnotation, displayName), LRVX_HL_FIELD(PerpAnnotation, keywords)};
};

// An annotation without its description.
struct PerpConciseAnnotation
{
  std::string category;
  std::optional<std::string> displayName;
  std::optional<std::vector<std::string>> keywords;
};

template <>
struct Schema<PerpConciseAnnotation>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(PerpConciseAnnotation, category),
                                            LRVX_HL_FIELD(PerpConciseAnnotation, displayName),
                                            LRVX_HL_FIELD(PerpConciseAnnotation, keywords)};
};

// Coin and category. Only annotated perps are listed.
using PerpCategories = std::vector<std::pair<std::string, std::string>>;

// Coin and annotation. Only annotated perps are listed.
using PerpConciseAnnotations = std::vector<std::pair<std::string, PerpConciseAnnotation>>;

struct FundingHistoryEntry
{
  std::string coin;
  Decimal fundingRate;
  Decimal premium;
  int64_t time = 0;
};

template <>
struct Schema<FundingHistoryEntry>
{
  static constexpr auto fields = std::tuple{
      LRVX_HL_FIELD(FundingHistoryEntry, coin), LRVX_HL_FIELD(FundingHistoryEntry, fundingRate),
      LRVX_HL_FIELD(FundingHistoryEntry, premium), LRVX_HL_FIELD(FundingHistoryEntry, time)};
};

struct PredictedFunding
{
  Decimal fundingRate;
  int64_t nextFundingTime = 0;
  std::optional<int> fundingIntervalHours;
};

template <>
struct Schema<PredictedFunding>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(PredictedFunding, fundingRate),
                                            LRVX_HL_FIELD(PredictedFunding, nextFundingTime),
                                            LRVX_HL_FIELD(PredictedFunding, fundingIntervalHours)};
};

// Venue name ("HlPerp", "BinPerp", "BybitPerp") and its prediction, null when
// the venue does not list the coin.
using VenuePredictedFunding = std::pair<std::string, std::optional<PredictedFunding>>;

// Coin and its prediction on each venue.
using PredictedFundings = std::vector<std::pair<std::string, std::vector<VenuePredictedFunding>>>;

struct EvmContract
{
  std::string address;
  // Decimals of the EVM token minus weiDecimals; negative for some tokens.
  int evm_extra_wei_decimals = 0;
};

template <>
struct Schema<EvmContract>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(EvmContract, address),
                                            LRVX_HL_FIELD(EvmContract, evm_extra_wei_decimals)};
};

struct SpotToken
{
  std::string name;
  int szDecimals = 0;
  int weiDecimals = 0;
  int index = 0;  // the token index, not its position in the array
  std::string tokenId;
  bool isCanonical = false;
  std::optional<EvmContract> evmContract;
  std::optional<std::string> fullName;
  std::optional<Decimal> deployerTradingFeeShare;
  std::optional<std::string> deployerLabel;
};

template <>
struct Schema<SpotToken>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(SpotToken, name),
                                            LRVX_HL_FIELD(SpotToken, szDecimals),
                                            LRVX_HL_FIELD(SpotToken, weiDecimals),
                                            LRVX_HL_FIELD(SpotToken, index),
                                            LRVX_HL_FIELD(SpotToken, tokenId),
                                            LRVX_HL_FIELD(SpotToken, isCanonical),
                                            LRVX_HL_FIELD(SpotToken, evmContract),
                                            LRVX_HL_FIELD(SpotToken, fullName),
                                            LRVX_HL_FIELD(SpotToken, deployerTradingFeeShare),
                                            LRVX_HL_FIELD(SpotToken, deployerLabel)};
};

struct SpotPair
{
  std::pair<int, int> tokens;  // base and quote token index
  std::string name;            // the pair's coin: "PURR/USDC", "@107"
  int index = 0;               // the spot index (see spotAssetId), not the position in the array
  bool isCanonical = false;
};

template <>
struct Schema<SpotPair>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(SpotPair, tokens), LRVX_HL_FIELD(SpotPair, name),
                 LRVX_HL_FIELD(SpotPair, index), LRVX_HL_FIELD(SpotPair, isCanonical)};
};

struct SpotMeta
{
  std::vector<SpotPair> universe;
  std::vector<SpotToken> tokens;
};

template <>
struct Schema<SpotMeta>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(SpotMeta, universe), LRVX_HL_FIELD(SpotMeta, tokens)};
};

// The live state of one spot pair or outcome side. Unlike the perp contexts
// these are not in the order of the universe: match them by coin.
struct SpotAssetCtx
{
  Decimal prevDayPx;
  Decimal dayNtlVlm;
  Decimal markPx;
  std::optional<Decimal> midPx;
  std::optional<Decimal> circulatingSupply;
  std::optional<std::string> coin;
  std::optional<Decimal> totalSupply;
  std::optional<Decimal> dayBaseVlm;
};

template <>
struct Schema<SpotAssetCtx>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(SpotAssetCtx, prevDayPx),
                                            LRVX_HL_FIELD(SpotAssetCtx, dayNtlVlm),
                                            LRVX_HL_FIELD(SpotAssetCtx, markPx),
                                            LRVX_HL_FIELD(SpotAssetCtx, midPx),
                                            LRVX_HL_FIELD(SpotAssetCtx, circulatingSupply),
                                            LRVX_HL_FIELD(SpotAssetCtx, coin),
                                            LRVX_HL_FIELD(SpotAssetCtx, totalSupply),
                                            LRVX_HL_FIELD(SpotAssetCtx, dayBaseVlm)};
};

using SpotMetaAndAssetCtxs = std::pair<SpotMeta, std::vector<SpotAssetCtx>>;

// Address and balance.
using UserBalances = std::vector<std::pair<std::string, Decimal>>;
// Token index and balance.
using TokenBalances = std::vector<std::pair<int, Decimal>>;

struct SpotTokenSpec
{
  std::string name;
  int szDecimals = 0;
  int weiDecimals = 0;
};

template <>
struct Schema<SpotTokenSpec>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(SpotTokenSpec, name), LRVX_HL_FIELD(SpotTokenSpec, szDecimals),
                 LRVX_HL_FIELD(SpotTokenSpec, weiDecimals)};
};

// A token whose deployment the user has started and not finished.
struct SpotDeployTokenState
{
  int token = 0;
  SpotTokenSpec spec;
  std::optional<std::string> fullName;
  std::optional<Decimal> deployerTradingFeeShare;
  std::vector<int> spots;
  // A number, a decimal string or null.
  std::optional<DecimalOrNumber> maxSupply;
  Decimal hyperliquidityGenesisBalance;
  Decimal totalGenesisBalanceWei;
  UserBalances userGenesisBalances;
  TokenBalances existingTokenGenesisBalances;
  std::optional<std::vector<std::string>> blacklistUsers;
};

template <>
struct Schema<SpotDeployTokenState>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(SpotDeployTokenState, token),
                 LRVX_HL_FIELD(SpotDeployTokenState, spec),
                 LRVX_HL_FIELD(SpotDeployTokenState, fullName),
                 LRVX_HL_FIELD(SpotDeployTokenState, deployerTradingFeeShare),
                 LRVX_HL_FIELD(SpotDeployTokenState, spots),
                 LRVX_HL_FIELD(SpotDeployTokenState, maxSupply),
                 LRVX_HL_FIELD(SpotDeployTokenState, hyperliquidityGenesisBalance),
                 LRVX_HL_FIELD(SpotDeployTokenState, totalGenesisBalanceWei),
                 LRVX_HL_FIELD(SpotDeployTokenState, userGenesisBalances),
                 LRVX_HL_FIELD(SpotDeployTokenState, existingTokenGenesisBalances),
                 LRVX_HL_FIELD(SpotDeployTokenState, blacklistUsers)};
};

struct SpotDeployState
{
  std::vector<SpotDeployTokenState> states;
  GasAuction gasAuction;  // the token deploy auction
};

template <>
struct Schema<SpotDeployState>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(SpotDeployState, states),
                                            LRVX_HL_FIELD(SpotDeployState, gasAuction)};
};

struct TokenGenesis
{
  UserBalances userBalances;
  TokenBalances existingTokenBalances;
  std::optional<std::vector<std::string>> blacklistUsers;
};

template <>
struct Schema<TokenGenesis>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(TokenGenesis, userBalances),
                                            LRVX_HL_FIELD(TokenGenesis, existingTokenBalances),
                                            LRVX_HL_FIELD(TokenGenesis, blacklistUsers)};
};

// genesis.userBalances of a widely held token can run to megabytes.
struct TokenDetails
{
  std::string name;
  Decimal maxSupply;
  Decimal totalSupply;
  Decimal circulatingSupply;
  int szDecimals = 0;
  int weiDecimals = 0;
  std::optional<Decimal> midPx;
  Decimal markPx;
  Decimal prevDayPx;
  // Null, like the three members below it, for a token that was not deployed
  // through the auction (USDC).
  std::optional<TokenGenesis> genesis;
  std::optional<std::string> deployer;  // null for HYPE as well, which has a genesis
  std::optional<Decimal> deployGas;
  std::optional<std::string> deployTime;  // "YYYY-MM-DDThh:mm:ss.fff", no zone
  Decimal seededUsdc;
  UserBalances nonCirculatingUserBalances;
  Decimal futureEmissions;
};

template <>
struct Schema<TokenDetails>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(TokenDetails, name),
                                            LRVX_HL_FIELD(TokenDetails, maxSupply),
                                            LRVX_HL_FIELD(TokenDetails, totalSupply),
                                            LRVX_HL_FIELD(TokenDetails, circulatingSupply),
                                            LRVX_HL_FIELD(TokenDetails, szDecimals),
                                            LRVX_HL_FIELD(TokenDetails, weiDecimals),
                                            LRVX_HL_FIELD(TokenDetails, midPx),
                                            LRVX_HL_FIELD(TokenDetails, markPx),
                                            LRVX_HL_FIELD(TokenDetails, prevDayPx),
                                            LRVX_HL_FIELD(TokenDetails, genesis),
                                            LRVX_HL_FIELD(TokenDetails, deployer),
                                            LRVX_HL_FIELD(TokenDetails, deployGas),
                                            LRVX_HL_FIELD(TokenDetails, deployTime),
                                            LRVX_HL_FIELD(TokenDetails, seededUsdc),
                                            LRVX_HL_FIELD(TokenDetails, nonCirculatingUserBalances),
                                            LRVX_HL_FIELD(TokenDetails, futureEmissions)};
};

struct ExchangeStatus
{
  int64_t time = 0;  // the venue's clock, ms
  // Null in normal operation; otherwise kept as JSON, having no fixed shape.
  std::optional<Json> specialStatuses;
};

template <>
struct Schema<ExchangeStatus>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(ExchangeStatus, time),
                                            LRVX_HL_FIELD(ExchangeStatus, specialStatuses)};
};

// An asset's maximum leverage and the largest notional a market order on such
// an asset may have, highest leverage first.
using MaxMarketOrderNtls = std::vector<std::pair<int, Decimal>>;

// first: per slot, the IP address that won the previous auction, null when
// nobody did. second: per slot, the auction now running.
using GossipPriorityAuctionStatus =
    std::pair<std::vector<std::optional<std::string>>, std::vector<GasAuction>>;

}  // namespace lrvx::hl
