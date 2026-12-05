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
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

// Typed answers of the info endpoint's account requests: orders, fills,
// TWAPs, balances and positions, funding and ledger history, fees, roles.
// Members are named after their JSON keys; a std::optional member may be
// absent or null.
//
// A tagged union (OrderStatusResponse, LedgerDelta, UserRole, ReferrerState)
// is one struct: the tag, one std::optional member per variant with data, and
// `raw`. A known tag sets its member and leaves `raw` empty. An unknown tag is
// not an error, since the venue adds variants: every member stays empty and
// `raw` holds the tagged object as minified JSON.

namespace lrvx::hl
{

// An order as openOrders lists it.
struct OpenOrder
{
  std::string coin;
  std::string side;  // "B" bid, "A" ask
  Decimal limitPx;
  Decimal sz;  // what is still open
  uint64_t oid{0};
  int64_t timestamp{0};  // ms
  Decimal origSz;
  std::optional<std::string> cloid;  // absent when the order was sent without one
  std::optional<bool> reduceOnly;    // sent only when true
};

template <>
struct Schema<OpenOrder>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(OpenOrder, coin),      LRVX_HL_FIELD(OpenOrder, side),
                 LRVX_HL_FIELD(OpenOrder, limitPx),   LRVX_HL_FIELD(OpenOrder, sz),
                 LRVX_HL_FIELD(OpenOrder, oid),       LRVX_HL_FIELD(OpenOrder, timestamp),
                 LRVX_HL_FIELD(OpenOrder, origSz),    LRVX_HL_FIELD(OpenOrder, cloid),
                 LRVX_HL_FIELD(OpenOrder, reduceOnly)};
};

// The order of frontendOpenOrders, historicalOrders and orderStatus.
struct FrontendOrder
{
  std::string coin;
  std::string side;  // "B" bid, "A" ask
  Decimal limitPx;
  Decimal sz;
  uint64_t oid{0};
  int64_t timestamp{0};          // ms
  std::string triggerCondition;  // "N/A", "Triggered", "Price below 43603"
  bool isTrigger{false};
  Decimal triggerPx;
  std::vector<FrontendOrder> children;  // the TP/SL orders attached to this one
  bool isPositionTpsl{false};
  bool reduceOnly{false};
  std::string orderType;  // "Limit", "Market", "Stop Market", ...
  Decimal origSz;
  std::optional<std::string> tif;    // null on a trigger order not yet triggered, and on old orders
  std::optional<std::string> cloid;  // null when the order was sent without one
};

template <>
struct Schema<FrontendOrder>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(FrontendOrder, coin),
                                            LRVX_HL_FIELD(FrontendOrder, side),
                                            LRVX_HL_FIELD(FrontendOrder, limitPx),
                                            LRVX_HL_FIELD(FrontendOrder, sz),
                                            LRVX_HL_FIELD(FrontendOrder, oid),
                                            LRVX_HL_FIELD(FrontendOrder, timestamp),
                                            LRVX_HL_FIELD(FrontendOrder, triggerCondition),
                                            LRVX_HL_FIELD(FrontendOrder, isTrigger),
                                            LRVX_HL_FIELD(FrontendOrder, triggerPx),
                                            LRVX_HL_FIELD(FrontendOrder, children),
                                            LRVX_HL_FIELD(FrontendOrder, isPositionTpsl),
                                            LRVX_HL_FIELD(FrontendOrder, reduceOnly),
                                            LRVX_HL_FIELD(FrontendOrder, orderType),
                                            LRVX_HL_FIELD(FrontendOrder, origSz),
                                            LRVX_HL_FIELD(FrontendOrder, tif),
                                            LRVX_HL_FIELD(FrontendOrder, cloid)};
};

// historicalOrders lists one entry per state an order went through, so one
// oid can appear as "open" and again as "filled".
struct OrderWithStatus
{
  FrontendOrder order;
  // "open", "filled", "canceled", "triggered", "rejected", "...Canceled", "...Rejected"
  std::string status;
  int64_t statusTimestamp{0};  // ms
};

template <>
struct Schema<OrderWithStatus>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(OrderWithStatus, order), LRVX_HL_FIELD(OrderWithStatus, status),
                 LRVX_HL_FIELD(OrderWithStatus, statusTimestamp)};
};

// Tagged by "status":
//   "order"       {"status":"order","order":{"order":{...},"status":"filled",...}}  -> order
//   "unknownOid"  {"status":"unknownOid"}                                            -> no data
// Any other status: order is empty and raw holds the whole answer.
struct OrderStatusResponse
{
  std::string status;
  std::optional<OrderWithStatus> order;
  Json raw;
};

bool hlDecode(simdjson::dom::element e, OrderStatusResponse& out, std::string& err);

struct FillLiquidation
{
  // Absent on the fills of the liquidated account itself.
  std::optional<std::string> liquidatedUser;
  Decimal markPx;
  std::string method;  // "market" or "backstop"
};

template <>
struct Schema<FillLiquidation>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(FillLiquidation, liquidatedUser),
                 LRVX_HL_FIELD(FillLiquidation, markPx), LRVX_HL_FIELD(FillLiquidation, method)};
};

// One fill. A perp fill names the coin ("BTC", "xyz:XYZ100" on a builder
// dex), a spot fill names the pair ("PURR/USDC", "@107").
struct UserFill
{
  std::string coin;
  Decimal px;
  Decimal sz;
  std::string side;  // "B" bid, "A" ask
  int64_t time{0};   // ms
  Decimal startPosition;
  std::string dir;  // "Open Long", "Close Short", "Short > Long", "Buy", "Sell", ...
  Decimal closedPnl;
  std::string hash;  // all zeros when no transaction of the user made the fill, e.g. a TWAP slice
  uint64_t oid{0};
  bool crossed{false};  // true when this side was the taker
  Decimal fee;          // negative is a rebate; includes builderFee
  uint64_t tid{0};
  std::string feeToken;
  std::optional<uint64_t> twapId;              // null even on TWAP slices; see TwapSliceFill
  std::optional<Decimal> builderFee;           // absent when zero
  std::optional<Decimal> feeTrialEscrow;       // usually absent
  std::optional<std::string> cloid;            // absent when the order was sent without one
  std::optional<FillLiquidation> liquidation;  // only on a fill that is part of a liquidation
};

template <>
struct Schema<UserFill>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(UserFill, coin),
                                            LRVX_HL_FIELD(UserFill, px),
                                            LRVX_HL_FIELD(UserFill, sz),
                                            LRVX_HL_FIELD(UserFill, side),
                                            LRVX_HL_FIELD(UserFill, time),
                                            LRVX_HL_FIELD(UserFill, startPosition),
                                            LRVX_HL_FIELD(UserFill, dir),
                                            LRVX_HL_FIELD(UserFill, closedPnl),
                                            LRVX_HL_FIELD(UserFill, hash),
                                            LRVX_HL_FIELD(UserFill, oid),
                                            LRVX_HL_FIELD(UserFill, crossed),
                                            LRVX_HL_FIELD(UserFill, fee),
                                            LRVX_HL_FIELD(UserFill, tid),
                                            LRVX_HL_FIELD(UserFill, feeToken),
                                            LRVX_HL_FIELD(UserFill, twapId),
                                            LRVX_HL_FIELD(UserFill, builderFee),
                                            LRVX_HL_FIELD(UserFill, feeTrialEscrow),
                                            LRVX_HL_FIELD(UserFill, cloid),
                                            LRVX_HL_FIELD(UserFill, liquidation)};
};

// A TWAP slice fill. The TWAP id is here; the fill's own twapId is null.
struct TwapSliceFill
{
  UserFill fill;
  uint64_t twapId{0};
};

template <>
struct Schema<TwapSliceFill>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(TwapSliceFill, fill), LRVX_HL_FIELD(TwapSliceFill, twapId)};
};

struct TwapTrigger
{
  Decimal px;
  bool above{false};  // starts when the mark price is above (true) or below (false) px
};

template <>
struct Schema<TwapTrigger>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(TwapTrigger, px), LRVX_HL_FIELD(TwapTrigger, above)};
};

struct TwapState
{
  std::string coin;
  std::string user;
  std::string side;  // "B" bid, "A" ask
  Decimal sz;
  Decimal executedSz;
  Decimal executedNtl;
  int64_t minutes{0};
  bool reduceOnly{false};
  bool randomize{false};
  int64_t timestamp{0};                // ms, when the TWAP was placed
  std::optional<TwapTrigger> trigger;  // null on a TWAP that starts at once
  std::optional<Decimal> stopPx;       // null when no stop price was set
};

template <>
struct Schema<TwapState>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(TwapState, coin),       LRVX_HL_FIELD(TwapState, user),
                 LRVX_HL_FIELD(TwapState, side),       LRVX_HL_FIELD(TwapState, sz),
                 LRVX_HL_FIELD(TwapState, executedSz), LRVX_HL_FIELD(TwapState, executedNtl),
                 LRVX_HL_FIELD(TwapState, minutes),    LRVX_HL_FIELD(TwapState, reduceOnly),
                 LRVX_HL_FIELD(TwapState, randomize),  LRVX_HL_FIELD(TwapState, timestamp),
                 LRVX_HL_FIELD(TwapState, trigger),    LRVX_HL_FIELD(TwapState, stopPx)};
};

struct TwapStatus
{
  // "activated", "finished", "terminated", "error", "waitingForTrigger", "stopped"
  std::string status;
  std::optional<std::string> description;  // only with "error"
};

template <>
struct Schema<TwapStatus>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(TwapStatus, status), LRVX_HL_FIELD(TwapStatus, description)};
};

struct TwapHistoryEntry
{
  int64_t time{0};  // seconds, unlike every other timestamp here
  TwapState state;
  TwapStatus status;
  std::optional<uint64_t> twapId;  // absent on older entries
};

template <>
struct Schema<TwapHistoryEntry>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(TwapHistoryEntry, time), LRVX_HL_FIELD(TwapHistoryEntry, state),
                 LRVX_HL_FIELD(TwapHistoryEntry, status), LRVX_HL_FIELD(TwapHistoryEntry, twapId)};
};

struct MarginSummary
{
  Decimal accountValue;
  Decimal totalNtlPos;
  Decimal totalRawUsd;
  Decimal totalMarginUsed;
};

template <>
struct Schema<MarginSummary>
{
  static constexpr auto fields = std::tuple{
      LRVX_HL_FIELD(MarginSummary, accountValue), LRVX_HL_FIELD(MarginSummary, totalNtlPos),
      LRVX_HL_FIELD(MarginSummary, totalRawUsd), LRVX_HL_FIELD(MarginSummary, totalMarginUsed)};
};

// {"type":"cross","value":40} or {"type":"isolated","value":20,"rawUsd":"-95.059824"}.
struct Leverage
{
  std::string type;
  int value{0};
  std::optional<Decimal> rawUsd;  // only with "isolated"
};

template <>
struct Schema<Leverage>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(Leverage, type), LRVX_HL_FIELD(Leverage, value),
                 LRVX_HL_FIELD(Leverage, rawUsd)};
};

struct CumFunding
{
  Decimal allTime;
  Decimal sinceOpen;
  Decimal sinceChange;
};

template <>
struct Schema<CumFunding>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(CumFunding, allTime), LRVX_HL_FIELD(CumFunding, sinceOpen),
                 LRVX_HL_FIELD(CumFunding, sinceChange)};
};

struct PerpPosition
{
  std::string coin;
  Decimal szi;  // signed: negative is short
  Leverage leverage;
  Decimal entryPx;
  Decimal positionValue;
  Decimal unrealizedPnl;
  Decimal returnOnEquity;
  std::optional<Decimal> liquidationPx;  // null when the position cannot be liquidated as it stands
  Decimal marginUsed;
  int maxLeverage{0};
  CumFunding cumFunding;
};

template <>
struct Schema<PerpPosition>
{
  static constexpr auto fields = std::tuple{
      LRVX_HL_FIELD(PerpPosition, coin),           LRVX_HL_FIELD(PerpPosition, szi),
      LRVX_HL_FIELD(PerpPosition, leverage),       LRVX_HL_FIELD(PerpPosition, entryPx),
      LRVX_HL_FIELD(PerpPosition, positionValue),  LRVX_HL_FIELD(PerpPosition, unrealizedPnl),
      LRVX_HL_FIELD(PerpPosition, returnOnEquity), LRVX_HL_FIELD(PerpPosition, liquidationPx),
      LRVX_HL_FIELD(PerpPosition, marginUsed),     LRVX_HL_FIELD(PerpPosition, maxLeverage),
      LRVX_HL_FIELD(PerpPosition, cumFunding)};
};

struct AssetPosition
{
  std::string type;  // "oneWay"
  PerpPosition position;
};

template <>
struct Schema<AssetPosition>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(AssetPosition, type), LRVX_HL_FIELD(AssetPosition, position)};
};

// The perpetuals account on one perp dex.
struct ClearinghouseState
{
  MarginSummary marginSummary;
  MarginSummary crossMarginSummary;
  Decimal crossMaintenanceMarginUsed;
  Decimal withdrawable;
  std::vector<AssetPosition> assetPositions;
  int64_t time{0};  // ms
};

template <>
struct Schema<ClearinghouseState>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(ClearinghouseState, marginSummary),
                 LRVX_HL_FIELD(ClearinghouseState, crossMarginSummary),
                 LRVX_HL_FIELD(ClearinghouseState, crossMaintenanceMarginUsed),
                 LRVX_HL_FIELD(ClearinghouseState, withdrawable),
                 LRVX_HL_FIELD(ClearinghouseState, assetPositions),
                 LRVX_HL_FIELD(ClearinghouseState, time)};
};

struct ActiveAssetData
{
  std::string user;
  std::string coin;
  Leverage leverage;
  // Two undocumented values each, likely [buy, sell]: on a long account the second is larger,
  // since a sell can close the long and open a short.
  std::pair<Decimal, Decimal> maxTradeSzs;
  std::pair<Decimal, Decimal> availableToTrade;
  Decimal markPx;
};

template <>
struct Schema<ActiveAssetData>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(ActiveAssetData, user),
                                            LRVX_HL_FIELD(ActiveAssetData, coin),
                                            LRVX_HL_FIELD(ActiveAssetData, leverage),
                                            LRVX_HL_FIELD(ActiveAssetData, maxTradeSzs),
                                            LRVX_HL_FIELD(ActiveAssetData, availableToTrade),
                                            LRVX_HL_FIELD(ActiveAssetData, markPx)};
};

struct SpotBalance
{
  std::string coin;
  std::optional<int> token;  // absent on a balance that is not a spot token, e.g. coin "+1230"
  Decimal total;
  Decimal hold;
  Decimal entryNtl;
  // The four below are for an account that borrows or lends; usually absent.
  std::optional<Decimal> spotHold;
  std::optional<Decimal> ltv;
  std::optional<Decimal> borrowed;
  std::optional<Decimal> supplied;
};

template <>
struct Schema<SpotBalance>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(SpotBalance, coin),     LRVX_HL_FIELD(SpotBalance, token),
                 LRVX_HL_FIELD(SpotBalance, total),    LRVX_HL_FIELD(SpotBalance, hold),
                 LRVX_HL_FIELD(SpotBalance, entryNtl), LRVX_HL_FIELD(SpotBalance, spotHold),
                 LRVX_HL_FIELD(SpotBalance, ltv),      LRVX_HL_FIELD(SpotBalance, borrowed),
                 LRVX_HL_FIELD(SpotBalance, supplied)};
};

// A balance held in escrow on its way to or from the EVM side.
struct EvmEscrow
{
  std::string coin;
  int token{0};
  Decimal total;
};

template <>
struct Schema<EvmEscrow>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(EvmEscrow, coin), LRVX_HL_FIELD(EvmEscrow, token),
                 LRVX_HL_FIELD(EvmEscrow, total)};
};

// Token balances. Under a unified account or portfolio margin this holds the
// trading balance for both spot and perps.
struct SpotClearinghouseState
{
  std::vector<SpotBalance> balances;
  // [token, amount] pairs; sent only for a unified account.
  std::optional<std::vector<std::pair<int, Decimal>>> tokenToAvailableAfterMaintenance;
  // The five below are for portfolio margin and EVM escrow; usually absent.
  std::optional<bool> portfolioMarginEnabled;
  std::optional<std::vector<EvmEscrow>> evmEscrows;
  std::optional<Decimal> portfolioMarginRatio;
  // [token, ratio] pairs.
  std::optional<std::vector<std::pair<int, Decimal>>> tokenToPortfolioBorrowRatio;
  std::optional<std::vector<std::pair<int, Decimal>>> tokenToPortfolioSupplyRatio;
};

template <>
struct Schema<SpotClearinghouseState>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(SpotClearinghouseState, balances),
                 LRVX_HL_FIELD(SpotClearinghouseState, tokenToAvailableAfterMaintenance),
                 LRVX_HL_FIELD(SpotClearinghouseState, portfolioMarginEnabled),
                 LRVX_HL_FIELD(SpotClearinghouseState, evmEscrows),
                 LRVX_HL_FIELD(SpotClearinghouseState, portfolioMarginRatio),
                 LRVX_HL_FIELD(SpotClearinghouseState, tokenToPortfolioBorrowRatio),
                 LRVX_HL_FIELD(SpotClearinghouseState, tokenToPortfolioSupplyRatio)};
};

struct FundingDelta
{
  std::string type;  // "funding"
  std::string coin;
  Decimal usdc;  // signed: negative is paid
  Decimal szi;
  Decimal fundingRate;
  std::optional<int64_t> nSamples;  // usually null
};

template <>
struct Schema<FundingDelta>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(FundingDelta, type),        LRVX_HL_FIELD(FundingDelta, coin),
                 LRVX_HL_FIELD(FundingDelta, usdc),        LRVX_HL_FIELD(FundingDelta, szi),
                 LRVX_HL_FIELD(FundingDelta, fundingRate), LRVX_HL_FIELD(FundingDelta, nSamples)};
};

struct UserFunding
{
  int64_t time{0};  // ms
  std::string hash;
  FundingDelta delta;
};

template <>
struct Schema<UserFunding>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(UserFunding, time), LRVX_HL_FIELD(UserFunding, hash),
                 LRVX_HL_FIELD(UserFunding, delta)};
};

struct LedgerDeposit
{
  Decimal usdc;
};

template <>
struct Schema<LedgerDeposit>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(LedgerDeposit, usdc)};
};

struct LedgerWithdraw
{
  Decimal usdc;
  int64_t nonce{0};
  Decimal fee;
};

template <>
struct Schema<LedgerWithdraw>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(LedgerWithdraw, usdc), LRVX_HL_FIELD(LedgerWithdraw, nonce),
                 LRVX_HL_FIELD(LedgerWithdraw, fee)};
};

struct LedgerInternalTransfer
{
  Decimal usdc;
  std::string user;
  std::string destination;
  Decimal fee;
};

template <>
struct Schema<LedgerInternalTransfer>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(LedgerInternalTransfer, usdc),
                                            LRVX_HL_FIELD(LedgerInternalTransfer, user),
                                            LRVX_HL_FIELD(LedgerInternalTransfer, destination),
                                            LRVX_HL_FIELD(LedgerInternalTransfer, fee)};
};

struct LedgerSubAccountTransfer
{
  Decimal usdc;
  std::string user;
  std::string destination;
};

template <>
struct Schema<LedgerSubAccountTransfer>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(LedgerSubAccountTransfer, usdc),
                                            LRVX_HL_FIELD(LedgerSubAccountTransfer, user),
                                            LRVX_HL_FIELD(LedgerSubAccountTransfer, destination)};
};

struct LedgerLiquidatedPosition
{
  std::string coin;
  Decimal szi;
};

template <>
struct Schema<LedgerLiquidatedPosition>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(LedgerLiquidatedPosition, coin),
                                            LRVX_HL_FIELD(LedgerLiquidatedPosition, szi)};
};

struct LedgerLiquidation
{
  std::optional<Decimal> liquidatedNtlPos;
  Decimal accountValue;      // of the isolated position when leverageType is "Isolated"
  std::string leverageType;  // "Cross" or "Isolated"
  std::vector<LedgerLiquidatedPosition> liquidatedPositions;
};

template <>
struct Schema<LedgerLiquidation>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(LedgerLiquidation, liquidatedNtlPos),
                                            LRVX_HL_FIELD(LedgerLiquidation, accountValue),
                                            LRVX_HL_FIELD(LedgerLiquidation, leverageType),
                                            LRVX_HL_FIELD(LedgerLiquidation, liquidatedPositions)};
};

// The data of "vaultCreate", "vaultDeposit" and "vaultDistribution".
struct LedgerVaultDelta
{
  std::string vault;
  Decimal usdc;
  std::optional<Decimal> fee;  // with "vaultCreate" only
};

template <>
struct Schema<LedgerVaultDelta>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(LedgerVaultDelta, vault), LRVX_HL_FIELD(LedgerVaultDelta, usdc),
                 LRVX_HL_FIELD(LedgerVaultDelta, fee)};
};

struct LedgerVaultWithdraw
{
  std::string vault;
  std::string user;
  Decimal requestedUsd;
  Decimal commission;
  Decimal closingCost;
  Decimal basis;
  Decimal netWithdrawnUsd;
};

template <>
struct Schema<LedgerVaultWithdraw>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(LedgerVaultWithdraw, vault),
                                            LRVX_HL_FIELD(LedgerVaultWithdraw, user),
                                            LRVX_HL_FIELD(LedgerVaultWithdraw, requestedUsd),
                                            LRVX_HL_FIELD(LedgerVaultWithdraw, commission),
                                            LRVX_HL_FIELD(LedgerVaultWithdraw, closingCost),
                                            LRVX_HL_FIELD(LedgerVaultWithdraw, basis),
                                            LRVX_HL_FIELD(LedgerVaultWithdraw, netWithdrawnUsd)};
};

struct LedgerVaultLeaderCommission
{
  std::string user;
  Decimal usdc;
};

template <>
struct Schema<LedgerVaultLeaderCommission>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(LedgerVaultLeaderCommission, user),
                                            LRVX_HL_FIELD(LedgerVaultLeaderCommission, usdc)};
};

struct LedgerSpotTransfer
{
  std::string token;
  Decimal amount;
  Decimal usdcValue;
  std::string user;
  std::string destination;
  Decimal fee;
  std::optional<Decimal> nativeTokenFee;
  std::optional<int64_t> nonce;
  std::optional<std::string> feeToken;
};

template <>
struct Schema<LedgerSpotTransfer>
{
  static constexpr auto fields = std::tuple{
      LRVX_HL_FIELD(LedgerSpotTransfer, token),          LRVX_HL_FIELD(LedgerSpotTransfer, amount),
      LRVX_HL_FIELD(LedgerSpotTransfer, usdcValue),      LRVX_HL_FIELD(LedgerSpotTransfer, user),
      LRVX_HL_FIELD(LedgerSpotTransfer, destination),    LRVX_HL_FIELD(LedgerSpotTransfer, fee),
      LRVX_HL_FIELD(LedgerSpotTransfer, nativeTokenFee), LRVX_HL_FIELD(LedgerSpotTransfer, nonce),
      LRVX_HL_FIELD(LedgerSpotTransfer, feeToken)};
};

// A transfer between the perp and the spot balance of the same account.
struct LedgerAccountClassTransfer
{
  Decimal usdc;
  bool toPerp{false};
};

template <>
struct Schema<LedgerAccountClassTransfer>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(LedgerAccountClassTransfer, usdc),
                                            LRVX_HL_FIELD(LedgerAccountClassTransfer, toPerp)};
};

struct LedgerSpotGenesis
{
  std::string token;
  Decimal amount;
};

template <>
struct Schema<LedgerSpotGenesis>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(LedgerSpotGenesis, token), LRVX_HL_FIELD(LedgerSpotGenesis, amount)};
};

struct LedgerRewardsClaim
{
  Decimal amount;
  std::optional<std::string> token;
};

template <>
struct Schema<LedgerRewardsClaim>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(LedgerRewardsClaim, amount),
                                            LRVX_HL_FIELD(LedgerRewardsClaim, token)};
};

// A transfer of any token between two accounts or between two balances of
// one account.
struct LedgerSend
{
  std::string user;
  std::string destination;
  std::string sourceDex;  // "" the first perp dex, "spot" the spot balance, else a perp dex name
  std::string destinationDex;  // as sourceDex
  std::string token;
  Decimal amount;
  Decimal usdcValue;
  Decimal fee;
  Decimal nativeTokenFee;
  int64_t nonce{0};
  std::string feeToken;  // "" when no fee was charged
};

template <>
struct Schema<LedgerSend>
{
  static constexpr auto fields = std::tuple{
      LRVX_HL_FIELD(LedgerSend, user),           LRVX_HL_FIELD(LedgerSend, destination),
      LRVX_HL_FIELD(LedgerSend, sourceDex),      LRVX_HL_FIELD(LedgerSend, destinationDex),
      LRVX_HL_FIELD(LedgerSend, token),          LRVX_HL_FIELD(LedgerSend, amount),
      LRVX_HL_FIELD(LedgerSend, usdcValue),      LRVX_HL_FIELD(LedgerSend, fee),
      LRVX_HL_FIELD(LedgerSend, nativeTokenFee), LRVX_HL_FIELD(LedgerSend, nonce),
      LRVX_HL_FIELD(LedgerSend, feeToken)};
};

struct LedgerDeployGasAuction
{
  std::string token;
  Decimal amount;
};

template <>
struct Schema<LedgerDeployGasAuction>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(LedgerDeployGasAuction, token),
                                            LRVX_HL_FIELD(LedgerDeployGasAuction, amount)};
};

// A transfer between the spot balance and the staking balance.
struct LedgerCStakingTransfer
{
  std::string token;
  Decimal amount;
  bool isDeposit{false};  // true into staking, false out of it
};

template <>
struct Schema<LedgerCStakingTransfer>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(LedgerCStakingTransfer, token),
                                            LRVX_HL_FIELD(LedgerCStakingTransfer, amount),
                                            LRVX_HL_FIELD(LedgerCStakingTransfer, isDeposit)};
};

struct LedgerBorrowLend
{
  std::string token;
  std::string operation;  // "supply", "withdraw", "repay", "borrow"
  Decimal amount;
  Decimal interestAmount;
};

template <>
struct Schema<LedgerBorrowLend>
{
  static constexpr auto fields = std::tuple{
      LRVX_HL_FIELD(LedgerBorrowLend, token), LRVX_HL_FIELD(LedgerBorrowLend, operation),
      LRVX_HL_FIELD(LedgerBorrowLend, amount), LRVX_HL_FIELD(LedgerBorrowLend, interestAmount)};
};

struct LedgerActivateDexAbstraction
{
  std::string dex;
  std::string token;
  Decimal amount;
};

template <>
struct Schema<LedgerActivateDexAbstraction>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(LedgerActivateDexAbstraction, dex),
                                            LRVX_HL_FIELD(LedgerActivateDexAbstraction, token),
                                            LRVX_HL_FIELD(LedgerActivateDexAbstraction, amount)};
};

// Tagged by "type", with the variant's fields next to the tag. Tag -> member:
//   "deposit"                 deposit
//   "withdraw"                withdraw
//   "internalTransfer"        internalTransfer
//   "subAccountTransfer"      subAccountTransfer
//   "liquidation"             liquidation
//   "vaultCreate", "vaultDeposit", "vaultDistribution"   vaultDelta
//   "vaultWithdraw"           vaultWithdraw
//   "vaultLeaderCommission"   vaultLeaderCommission
//   "spotTransfer"            spotTransfer
//   "accountClassTransfer"    accountClassTransfer
//   "spotGenesis"             spotGenesis
//   "rewardsClaim"            rewardsClaim
//   "send"                    send
//   "deployGasAuction"        deployGasAuction
//   "cStakingTransfer"        cStakingTransfer
//   "borrowLend"              borrowLend
//   "activateDexAbstraction"  activateDexAbstraction
// Any other type: every member is empty and raw holds the whole delta object.
struct LedgerDelta
{
  std::string type;
  std::optional<LedgerDeposit> deposit;
  std::optional<LedgerWithdraw> withdraw;
  std::optional<LedgerInternalTransfer> internalTransfer;
  std::optional<LedgerSubAccountTransfer> subAccountTransfer;
  std::optional<LedgerLiquidation> liquidation;
  std::optional<LedgerVaultDelta> vaultDelta;
  std::optional<LedgerVaultWithdraw> vaultWithdraw;
  std::optional<LedgerVaultLeaderCommission> vaultLeaderCommission;
  std::optional<LedgerSpotTransfer> spotTransfer;
  std::optional<LedgerAccountClassTransfer> accountClassTransfer;
  std::optional<LedgerSpotGenesis> spotGenesis;
  std::optional<LedgerRewardsClaim> rewardsClaim;
  std::optional<LedgerSend> send;
  std::optional<LedgerDeployGasAuction> deployGasAuction;
  std::optional<LedgerCStakingTransfer> cStakingTransfer;
  std::optional<LedgerBorrowLend> borrowLend;
  std::optional<LedgerActivateDexAbstraction> activateDexAbstraction;
  Json raw;
};

bool hlDecode(simdjson::dom::element e, LedgerDelta& out, std::string& err);

// A ledger entry other than a funding payment.
struct LedgerUpdate
{
  int64_t time{0};  // ms
  std::string hash;
  LedgerDelta delta;
};

template <>
struct Schema<LedgerUpdate>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(LedgerUpdate, time), LRVX_HL_FIELD(LedgerUpdate, hash),
                 LRVX_HL_FIELD(LedgerUpdate, delta)};
};

// The user's address-based request budget.
struct UserRateLimit
{
  Decimal cumVlm;
  int64_t nRequestsUsed{0};
  int64_t nRequestsCap{0};
  int64_t nRequestsSurplus{0};
};

template <>
struct Schema<UserRateLimit>
{
  static constexpr auto fields = std::tuple{
      LRVX_HL_FIELD(UserRateLimit, cumVlm), LRVX_HL_FIELD(UserRateLimit, nRequestsUsed),
      LRVX_HL_FIELD(UserRateLimit, nRequestsCap), LRVX_HL_FIELD(UserRateLimit, nRequestsSurplus)};
};

struct DailyUserVlm
{
  std::string date;  // "YYYY-MM-DD"
  Decimal userCross;
  Decimal userAdd;
  Decimal exchange;
};

template <>
struct Schema<DailyUserVlm>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(DailyUserVlm, date), LRVX_HL_FIELD(DailyUserVlm, userCross),
                 LRVX_HL_FIELD(DailyUserVlm, userAdd), LRVX_HL_FIELD(DailyUserVlm, exchange)};
};

struct VipFeeTier
{
  Decimal ntlCutoff;
  Decimal cross;
  Decimal add;
  Decimal spotCross;
  Decimal spotAdd;
};

template <>
struct Schema<VipFeeTier>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(VipFeeTier, ntlCutoff), LRVX_HL_FIELD(VipFeeTier, cross),
                 LRVX_HL_FIELD(VipFeeTier, add), LRVX_HL_FIELD(VipFeeTier, spotCross),
                 LRVX_HL_FIELD(VipFeeTier, spotAdd)};
};

struct MmFeeTier
{
  Decimal makerFractionCutoff;
  Decimal add;
};

template <>
struct Schema<MmFeeTier>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(MmFeeTier, makerFractionCutoff), LRVX_HL_FIELD(MmFeeTier, add)};
};

struct FeeTiers
{
  std::vector<VipFeeTier> vip;
  std::vector<MmFeeTier> mm;
};

template <>
struct Schema<FeeTiers>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(FeeTiers, vip), LRVX_HL_FIELD(FeeTiers, mm)};
};

struct StakingDiscountTier
{
  Decimal bpsOfMaxSupply;
  Decimal discount;
};

template <>
struct Schema<StakingDiscountTier>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(StakingDiscountTier, bpsOfMaxSupply),
                                            LRVX_HL_FIELD(StakingDiscountTier, discount)};
};

struct FeeSchedule
{
  Decimal cross;
  Decimal add;
  Decimal spotCross;
  Decimal spotAdd;
  FeeTiers tiers;
  Decimal referralDiscount;
  std::vector<StakingDiscountTier> stakingDiscountTiers;
};

template <>
struct Schema<FeeSchedule>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(FeeSchedule, cross),
                                            LRVX_HL_FIELD(FeeSchedule, add),
                                            LRVX_HL_FIELD(FeeSchedule, spotCross),
                                            LRVX_HL_FIELD(FeeSchedule, spotAdd),
                                            LRVX_HL_FIELD(FeeSchedule, tiers),
                                            LRVX_HL_FIELD(FeeSchedule, referralDiscount),
                                            LRVX_HL_FIELD(FeeSchedule, stakingDiscountTiers)};
};

// Links a trading account to the account that stakes for it. Types
// "requested" and "tradingUser" carry stakingUser; "stakingUser" carries
// tradingUser.
struct StakingLink
{
  std::string type;
  std::optional<std::string> stakingUser;
  std::optional<std::string> tradingUser;
};

template <>
struct Schema<StakingLink>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(StakingLink, type), LRVX_HL_FIELD(StakingLink, stakingUser),
                 LRVX_HL_FIELD(StakingLink, tradingUser)};
};

struct UserFees
{
  std::vector<DailyUserVlm> dailyUserVlm;
  FeeSchedule feeSchedule;
  Decimal userCrossRate;
  Decimal userAddRate;
  Decimal userSpotCrossRate;
  Decimal userSpotAddRate;
  Decimal activeReferralDiscount;
  std::optional<Json> trial;  // usually null; no fixed shape
  // The wire key is feeTrialEscrow, not feeTrialReward.
  std::optional<Decimal> feeTrialEscrow;
  std::optional<int64_t> nextTrialAvailableTimestamp;  // null when no trial is scheduled
  std::optional<StakingLink> stakingLink;              // null when no staking account is linked
  StakingDiscountTier activeStakingDiscount;
};

template <>
struct Schema<UserFees>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(UserFees, dailyUserVlm),
                                            LRVX_HL_FIELD(UserFees, feeSchedule),
                                            LRVX_HL_FIELD(UserFees, userCrossRate),
                                            LRVX_HL_FIELD(UserFees, userAddRate),
                                            LRVX_HL_FIELD(UserFees, userSpotCrossRate),
                                            LRVX_HL_FIELD(UserFees, userSpotAddRate),
                                            LRVX_HL_FIELD(UserFees, activeReferralDiscount),
                                            LRVX_HL_FIELD(UserFees, trial),
                                            LRVX_HL_FIELD(UserFees, feeTrialEscrow),
                                            LRVX_HL_FIELD(UserFees, nextTrialAvailableTimestamp),
                                            LRVX_HL_FIELD(UserFees, stakingLink),
                                            LRVX_HL_FIELD(UserFees, activeStakingDiscount)};
};

struct UserRoleAgent
{
  std::string user;  // the account the agent signs for
};

template <>
struct Schema<UserRoleAgent>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(UserRoleAgent, user)};
};

struct UserRoleSubAccount
{
  std::string master;
};

template <>
struct Schema<UserRoleSubAccount>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(UserRoleSubAccount, master)};
};

// Tagged by "role", with the variant's fields under "data":
//   "missing", "user", "vault"   no data
//   "agent"                      {"role":"agent","data":{"user":"0x..."}}          -> agent
//   "subAccount"                 {"role":"subAccount","data":{"master":"0x..."}}   -> subAccount
// Any other role: both members are empty and raw holds the whole answer.
struct UserRole
{
  std::string role;
  std::optional<UserRoleAgent> agent;
  std::optional<UserRoleSubAccount> subAccount;
  Json raw;
};

bool hlDecode(simdjson::dom::element e, UserRole& out, std::string& err);

struct SubAccount
{
  std::string name;
  std::string subAccountUser;
  std::string master;
  ClearinghouseState clearinghouseState;  // on the first perp dex
  SpotClearinghouseState spotState;
};

template <>
struct Schema<SubAccount>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(SubAccount, name), LRVX_HL_FIELD(SubAccount, subAccountUser),
                 LRVX_HL_FIELD(SubAccount, master), LRVX_HL_FIELD(SubAccount, clearinghouseState),
                 LRVX_HL_FIELD(SubAccount, spotState)};
};

// An agent (API wallet) approved to sign for the account.
struct ExtraAgent
{
  std::string name;
  std::string address;
  std::optional<int64_t> validUntil;  // ms; null when the approval does not expire
};

template <>
struct Schema<ExtraAgent>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(ExtraAgent, name), LRVX_HL_FIELD(ExtraAgent, address),
                 LRVX_HL_FIELD(ExtraAgent, validUntil)};
};

// The signers of a multi-sig account.
struct MultiSigSigners
{
  std::vector<std::string> authorizedUsers;
  int threshold{0};
};

template <>
struct Schema<MultiSigSigners>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(MultiSigSigners, authorizedUsers),
                                            LRVX_HL_FIELD(MultiSigSigners, threshold)};
};

struct LegalCheck
{
  bool acceptedTerms{false};
  bool userAllowed{false};
  std::string restrictions;  // "n", "a", "o" or "u"; meaning undocumented
};

template <>
struct Schema<LegalCheck>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(LegalCheck, acceptedTerms), LRVX_HL_FIELD(LegalCheck, userAllowed),
                 LRVX_HL_FIELD(LegalCheck, restrictions)};
};

struct ReferredBy
{
  std::string referrer;
  std::string code;
};

template <>
struct Schema<ReferredBy>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(ReferredBy, referrer), LRVX_HL_FIELD(ReferredBy, code)};
};

struct ReferralTokenState
{
  Decimal cumVlm;
  Decimal unclaimedRewards;
  Decimal claimedRewards;
  Decimal builderRewards;
};

template <>
struct Schema<ReferralTokenState>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(ReferralTokenState, cumVlm),
                                            LRVX_HL_FIELD(ReferralTokenState, unclaimedRewards),
                                            LRVX_HL_FIELD(ReferralTokenState, claimedRewards),
                                            LRVX_HL_FIELD(ReferralTokenState, builderRewards)};
};

struct ReferredUserTokenState
{
  Decimal cumVlm;
  Decimal cumRewardedFeesSinceReferred;
  Decimal cumFeesRewardedToReferrer;
};

template <>
struct Schema<ReferredUserTokenState>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(ReferredUserTokenState, cumVlm),
                 LRVX_HL_FIELD(ReferredUserTokenState, cumRewardedFeesSinceReferred),
                 LRVX_HL_FIELD(ReferredUserTokenState, cumFeesRewardedToReferrer)};
};

struct ReferredUserState
{
  Decimal cumVlm;
  Decimal cumRewardedFeesSinceReferred;
  Decimal cumFeesRewardedToReferrer;
  int64_t timeJoined{0};  // ms
  std::string user;
  // [token, state] pairs.
  std::optional<std::vector<std::pair<int, ReferredUserTokenState>>> tokenToState;
};

template <>
struct Schema<ReferredUserState>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(ReferredUserState, cumVlm),
                 LRVX_HL_FIELD(ReferredUserState, cumRewardedFeesSinceReferred),
                 LRVX_HL_FIELD(ReferredUserState, cumFeesRewardedToReferrer),
                 LRVX_HL_FIELD(ReferredUserState, timeJoined),
                 LRVX_HL_FIELD(ReferredUserState, user),
                 LRVX_HL_FIELD(ReferredUserState, tokenToState)};
};

struct ReferrerReady
{
  std::string code;
  std::optional<int> nReferrals;
  std::vector<ReferredUserState> referralStates;
};

template <>
struct Schema<ReferrerReady>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(ReferrerReady, code), LRVX_HL_FIELD(ReferrerReady, nReferrals),
                 LRVX_HL_FIELD(ReferrerReady, referralStates)};
};

struct ReferrerNeedToTrade
{
  Decimal required;  // the volume still to trade before a code can be created
};

template <>
struct Schema<ReferrerNeedToTrade>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(ReferrerNeedToTrade, required)};
};

// Tagged by "stage", with the variant's fields under "data":
//   "ready"             {"code":"...","referralStates":[...]}  -> ready
//   "needToCreateCode"  no data
//   "needToTrade"       {"required":"10000.0"}                 -> needToTrade
// Any other stage: both members are empty and raw holds the whole object.
struct ReferrerState
{
  std::string stage;
  std::optional<ReferrerReady> ready;
  std::optional<ReferrerNeedToTrade> needToTrade;
  Json raw;
};

bool hlDecode(simdjson::dom::element e, ReferrerState& out, std::string& err);

// A reward of the legacy referral programme. Newer claims are ledger updates
// of type "rewardsClaim".
struct ReferralReward
{
  Decimal earned;
  Decimal vlm;
  Decimal referralVlm;
  int64_t time{0};  // ms
};

template <>
struct Schema<ReferralReward>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(ReferralReward, earned), LRVX_HL_FIELD(ReferralReward, vlm),
                 LRVX_HL_FIELD(ReferralReward, referralVlm), LRVX_HL_FIELD(ReferralReward, time)};
};

struct Referral
{
  std::optional<ReferredBy> referredBy;  // null when nobody referred the account
  // The four totals count USDC only; tokenToState has them per token.
  Decimal cumVlm;
  Decimal unclaimedRewards;
  Decimal claimedRewards;
  Decimal builderRewards;
  ReferrerState referrerState;
  std::vector<ReferralReward> rewardHistory;
  std::vector<std::pair<int, ReferralTokenState>> tokenToState;  // [token, state] pairs
};

template <>
struct Schema<Referral>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(Referral, referredBy),       LRVX_HL_FIELD(Referral, cumVlm),
                 LRVX_HL_FIELD(Referral, unclaimedRewards), LRVX_HL_FIELD(Referral, claimedRewards),
                 LRVX_HL_FIELD(Referral, builderRewards),   LRVX_HL_FIELD(Referral, referrerState),
                 LRVX_HL_FIELD(Referral, rewardHistory),    LRVX_HL_FIELD(Referral, tokenToState)};
};

}  // namespace lrvx::hl
