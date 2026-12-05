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

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>

// The info endpoint's market data and metadata requests, each an
// hl::InfoRequest (hl_info_client.h). `weight` is the cost against the 1200
// per minute an IP may spend on REST.
//
// An empty `dex` is left out of the body, which the venue reads as the first
// perp dex, unless the member's comment says the key is required.

namespace lrvx::hl
{

// The candle intervals the venue serves.
inline constexpr std::array<std::string_view, 14> kCandleIntervals{
    "1m", "3m", "5m", "15m", "30m", "1h", "2h", "4h", "8h", "12h", "1d", "3d", "1w", "1M"};

namespace info
{

// Mid price of every coin. A coin with an empty book reports its last trade
// price instead. Spot pairs and outcome sides come only with the first perp
// dex.
struct AllMids
{
  std::string dex;

  using Response = hl::AllMids;
  static constexpr int weight = 2;
  static constexpr std::string_view type = "allMids";
  std::string body() const;
};

// Snapshot of one book: at most 20 levels per side. Null for a coin with no
// book.
struct L2Book
{
  std::string coin;
  // Aggregates the levels to this many significant figures: 2, 3, 4 or 5.
  // Unset is full precision.
  std::optional<int> nSigFigs;
  // 1, 2 or 5. The venue accepts it only together with nSigFigs = 5, and it
  // is written only when nSigFigs is set.
  std::optional<int> mantissa;

  using Response = std::optional<hl::L2Book>;
  static constexpr int weight = 2;
  static constexpr std::string_view type = "l2Book";
  std::string body() const;
};

// Candles of one coin, oldest first, from the candle startTime falls into to
// the one endTime falls into. Only the most recent 5000 candles are
// available. A call costs one more unit of weight per 60 candles returned.
struct CandleSnapshot
{
  std::string coin;      // on a builder-deployed dex with the dex prefix: "xyz:XYZ100"
  std::string interval;  // one of kCandleIntervals
  int64_t startTime = 0;
  std::optional<int64_t> endTime;  // unset is now

  using Response = std::vector<hl::Candle>;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "candleSnapshot";
  std::string body() const;
};

// The latest trades of one coin, newest first. A call costs one more unit of
// weight per 20 trades returned.
struct RecentTrades
{
  std::string coin;

  using Response = std::vector<hl::Trade>;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "recentTrades";
  std::string body() const;
};

// The universe and the margin tables of one perp dex.
struct Meta
{
  std::string dex;

  using Response = hl::PerpMeta;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "meta";
  std::string body() const;
};

// Meta together with each asset's mark price, funding, open interest and the
// rest of its context.
struct MetaAndAssetCtxs
{
  std::string dex;

  using Response = hl::MetaAndAssetCtxs;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "metaAndAssetCtxs";
  std::string body() const;
};

// Meta of every perp dex in one answer.
struct AllPerpMetas
{
  using Response = hl::AllPerpMetas;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "allPerpMetas";
  std::string body() const;
};

// Every perp dex. The position of a dex in the answer is its perpDexIndex
// (see builderPerpAssetId).
struct PerpDexs
{
  using Response = hl::PerpDexs;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "perpDexs";
  std::string body() const;
};

// Open interest and transfer limits of a builder-deployed dex. Null for a dex
// without them.
struct PerpDexLimits
{
  std::string dex;  // required: the venue refuses the empty string here

  using Response = std::optional<hl::PerpDexLimits>;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "perpDexLimits";
  std::string body() const;
};

// Net deposits of a perp dex.
struct PerpDexStatus
{
  std::string dex;  // required: always written, "" is the first perp dex

  using Response = hl::PerpDexStatus;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "perpDexStatus";
  std::string body() const;
};

// The perps of one dex whose open interest is at its cap.
struct PerpsAtOpenInterestCap
{
  std::string dex;

  using Response = hl::PerpsAtOpenInterestCap;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "perpsAtOpenInterestCap";
  std::string body() const;
};

// The auction for deploying a perp on a builder-deployed dex.
struct PerpDeployAuctionStatus
{
  using Response = hl::GasAuction;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "perpDeployAuctionStatus";
  std::string body() const;
};

// Category, description and search hints of one perp. The answer is null for
// a coin without an annotation.
struct PerpAnnotation
{
  std::string coin;

  using Response = std::optional<hl::PerpAnnotation>;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "perpAnnotation";
  std::string body() const;
};

// The category of every annotated perp.
struct PerpCategories
{
  using Response = hl::PerpCategories;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "perpCategories";
  std::string body() const;
};

// The annotation of every annotated perp, without the descriptions.
struct PerpConciseAnnotations
{
  using Response = hl::PerpConciseAnnotations;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "perpConciseAnnotations";
  std::string body() const;
};

// Funding rates of one coin with time in [startTime, endTime], oldest first.
// At most 500 entries come back: for a longer range ask again with startTime
// set to the last time returned. A call costs one more unit of weight per 20
// entries returned.
struct FundingHistory
{
  std::string coin;
  int64_t startTime = 0;
  std::optional<int64_t> endTime;  // unset is now

  using Response = std::vector<hl::FundingHistoryEntry>;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "fundingHistory";
  std::string body() const;
};

// The funding rate each venue is expected to charge next, per coin. First
// perp dex only.
struct PredictedFundings
{
  using Response = hl::PredictedFundings;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "predictedFundings";
  std::string body() const;
};

// Every spot token and spot pair.
struct SpotMeta
{
  using Response = hl::SpotMeta;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "spotMeta";
  std::string body() const;
};

// SpotMeta together with the context of every spot pair and outcome side.
struct SpotMetaAndAssetCtxs
{
  using Response = hl::SpotMetaAndAssetCtxs;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "spotMetaAndAssetCtxs";
  std::string body() const;
};

// The token deployments one user has in progress, and the auction for the
// right to deploy a token.
struct SpotDeployState
{
  std::string user;  // 42-character hexadecimal address

  using Response = hl::SpotDeployState;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "spotDeployState";
  std::string body() const;
};

// The auction for deploying a spot pair between two existing tokens.
struct SpotPairDeployAuctionStatus
{
  using Response = hl::GasAuction;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "spotPairDeployAuctionStatus";
  std::string body() const;
};

// Supply, prices and genesis of one token. The answer lists every genesis
// holder, so for a widely held token it is megabytes long.
struct TokenDetails
{
  std::string tokenId;  // 34-character hexadecimal id, `tokenId` in spotMeta

  using Response = hl::TokenDetails;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "tokenDetails";
  std::string body() const;
};

// The venue's clock and whether it runs in a special mode.
struct ExchangeStatus
{
  using Response = hl::ExchangeStatus;
  static constexpr int weight = 2;
  static constexpr std::string_view type = "exchangeStatus";
  std::string body() const;
};

// One margin table of a perp dex, by the id an asset's marginTableId names.
struct MarginTable
{
  int id = 0;
  std::string dex;

  using Response = hl::MarginTable;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "marginTable";
  std::string body() const;
};

// The largest notional a market order may have, by the asset's maximum
// leverage.
struct MaxMarketOrderNtls
{
  using Response = hl::MaxMarketOrderNtls;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "maxMarketOrderNtls";
  std::string body() const;
};

// The gossip priority slots: who won each slot's previous auction, which is
// the ordering nodes apply now, and the auctions running for the next one.
struct GossipPriorityAuctionStatus
{
  using Response = hl::GossipPriorityAuctionStatus;
  static constexpr int weight = 20;
  static constexpr std::string_view type = "gossipPriorityAuctionStatus";
  std::string body() const;
};

using MarketRequests =
    std::tuple<AllMids, L2Book, CandleSnapshot, RecentTrades, Meta, MetaAndAssetCtxs, AllPerpMetas,
               PerpDexs, PerpDexLimits, PerpDexStatus, PerpsAtOpenInterestCap,
               PerpDeployAuctionStatus, PerpAnnotation, PerpCategories, PerpConciseAnnotations,
               FundingHistory, PredictedFundings, SpotMeta, SpotMetaAndAssetCtxs, SpotDeployState,
               SpotPairDeployAuctionStatus, TokenDetails, ExchangeStatus, MarginTable,
               MaxMarketOrderNtls, GossipPriorityAuctionStatus>;

}  // namespace info

}  // namespace lrvx::hl
