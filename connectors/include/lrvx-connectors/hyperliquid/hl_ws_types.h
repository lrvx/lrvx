/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx-connectors/hyperliquid/hl_info_types_account.h"
#include "lrvx-connectors/hyperliquid/hl_info_types_market.h"
#include "lrvx-connectors/hyperliquid/hl_info_types_misc.h"
#include "lrvx-connectors/hyperliquid/hl_json.h"

#include <simdjson.h>

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// The "data" element of the websocket feeds' messages. The feeds themselves
// are in hl_ws_subscriptions.h. A message shaped like an info answer decodes
// into the info type (L2Book, Candle, UserFill...); the types here are the
// shapes only the websocket sends.
//
// Unions tagged by their single key (WsUserEvent, WsOutcomeMetaUpdate, WsL2)
// keep the key in `kind`. An unknown key is not an error: every member stays
// empty and `raw` holds the whole object as minified JSON.

namespace lrvx::hl
{

// A partial-update key the venue may send as null. Absent means unchanged;
// null means the value is now null (a book with no mid). `sent` is false
// when absent; `value` is nullopt when absent or null. A field table reads
// absent and null alike, so types with such a member decode via hlDecode.
template <typename T>
struct NullableUpdate
{
  bool sent{false};
  std::optional<T> value;

  friend bool operator==(const NullableUpdate&, const NullableUpdate&) = default;
};

// allMids (deprecated by the venue in favour of fastAssetCtxs).
struct WsAllMids
{
  AllMids mids;
  std::optional<std::string> dex;
};

template <>
struct Schema<WsAllMids>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(WsAllMids, mids), LRVX_HL_FIELD(WsAllMids, dex)};
};

// The best bid and offer, sent only when one of them changed in a block.
struct WsBbo
{
  std::string coin;
  int64_t time{0};  // ms
  // Bid, then ask; null when that side of the book is empty.
  std::pair<std::optional<L2Level>, std::optional<L2Level>> bbo;
};

template <>
struct Schema<WsBbo>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(WsBbo, coin), LRVX_HL_FIELD(WsBbo, time), LRVX_HL_FIELD(WsBbo, bbo)};
};

// activeAssetCtx for a perp.
struct WsActiveAssetCtx
{
  std::string coin;
  PerpAssetCtx ctx;
};

template <>
struct Schema<WsActiveAssetCtx>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(WsActiveAssetCtx, coin), LRVX_HL_FIELD(WsActiveAssetCtx, ctx)};
};

// activeAssetCtx for a spot pair, which arrives on channel activeSpotAssetCtx.
struct WsActiveSpotAssetCtx
{
  std::string coin;
  SpotAssetCtx ctx;
};

template <>
struct Schema<WsActiveSpotAssetCtx>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(WsActiveSpotAssetCtx, coin),
                                            LRVX_HL_FIELD(WsActiveSpotAssetCtx, ctx)};
};

// allDexsAssetCtxs (deprecated by the venue in favour of pac): every perp
// dex's asset contexts, in the order of that dex's universe.
struct WsAllDexsAssetCtxs
{
  // Dex name ("" for the first perp dex) and its contexts.
  std::vector<std::pair<std::string, std::vector<PerpAssetCtx>>> ctxs;
};

template <>
struct Schema<WsAllDexsAssetCtxs>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(WsAllDexsAssetCtxs, ctxs)};
};

// One coin of fastAssetCtxs. The first message holds every coin with both
// keys; later ones hold only the coins that changed, with only the keys that
// changed.
struct WsFastAssetCtx
{
  std::optional<Decimal> markPx;  // absent: unchanged
  NullableUpdate<Decimal> midPx;  // null: the book has no mid
};

// markPx: absent or null gives nullopt. midPx: see NullableUpdate. Other keys
// are ignored. A member's error is prefixed with its key ("midPx: ...").
bool hlDecode(simdjson::dom::element e, WsFastAssetCtx& out, std::string& err);

// fastAssetCtxs: coin ("BTC", "xyz:NVDA", "@107", "#10") to its update.
using WsFastAssetCtxs = std::map<std::string, WsFastAssetCtx, std::less<>>;

// One perp of pac: a whole context in the first message (without premium and
// impactPxs), then only the keys that changed, or {} when nothing did.
struct WsPerpAssetCtxDiff
{
  std::optional<Decimal> funding;
  std::optional<Decimal> openInterest;
  std::optional<Decimal> prevDayPx;
  std::optional<Decimal> dayNtlVlm;
  NullableUpdate<Decimal> premium;
  std::optional<Decimal> oraclePx;
  std::optional<Decimal> markPx;
  NullableUpdate<Decimal> midPx;
  NullableUpdate<std::pair<Decimal, Decimal>> impactPxs;
  std::optional<Decimal> dayBaseVlm;
};

// Same rules as the WsFastAssetCtx overload.
bool hlDecode(simdjson::dom::element e, WsPerpAssetCtxDiff& out, std::string& err);

// pac: for every perp dex, its name ("" for the first) and one entry per
// asset, at the asset's index in that dex's universe.
using WsPac = std::vector<std::pair<std::string, std::vector<WsPerpAssetCtxDiff>>>;

// One spot pair or outcome side of sac, with the update rule of pac.
struct WsSpotAssetCtxDiff
{
  std::optional<Decimal> prevDayPx;
  std::optional<Decimal> dayNtlVlm;
  std::optional<Decimal> markPx;
  NullableUpdate<Decimal> midPx;
  std::optional<Decimal> circulatingSupply;
  std::optional<Decimal> totalSupply;  // not sent on this feed
  std::optional<Decimal> dayBaseVlm;
};

// Same rules as the WsFastAssetCtx overload.
bool hlDecode(simdjson::dom::element e, WsSpotAssetCtxDiff& out, std::string& err);

// sac: coin ("@107", "PURR/USDC", "#10") to its update.
using WsSac = std::map<std::string, WsSpotAssetCtxDiff, std::less<>>;

// A level a diff adds or changes. The diff carries no order count.
struct WsL2LevelUpdate
{
  Decimal p;  // price
  Decimal s;  // size
};

template <>
struct Schema<WsL2LevelUpdate>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(WsL2LevelUpdate, p), LRVX_HL_FIELD(WsL2LevelUpdate, s)};
};

// A change of the l2 feed's book; see applyL2Diff in hl_ws_subscriptions.h.
struct WsL2Diff
{
  std::string c;  // coin
  int64_t t{0};   // ms
  // Bids, then asks: the levels added or changed, best price first.
  std::pair<std::vector<WsL2LevelUpdate>, std::vector<WsL2LevelUpdate>> l;
  // Bids, then asks: indexes of the removed levels in the book before this
  // diff, in descending order.
  std::pair<std::vector<int>, std::vector<int>> r;
  // The book's spread; sent only for a subscription with aggregation (s).
  std::optional<Decimal> s;
};

template <>
struct Schema<WsL2Diff>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(WsL2Diff, c), LRVX_HL_FIELD(WsL2Diff, t), LRVX_HL_FIELD(WsL2Diff, l),
                 LRVX_HL_FIELD(WsL2Diff, r), LRVX_HL_FIELD(WsL2Diff, s)};
};

// A message of the l2 feed, tagged by its single key:
//   "s"   {"s":{"coin":"BTC","time":...,"levels":[[...],[...]]}}   -> snapshot
//   "u"   {"u":{"c":"BTC","t":...,"l":[[...],[...]],"r":[[...],[...]]}}   -> diff
//   "c"   {"c":"<base64>"}   -> compressed, the text as sent
// The first message after a subscribe is a snapshot of up to 20 levels per
// side; the diffs after it come in either form. "c" holds a WsL2Diff as base64
// of raw DEFLATE; inflateL2Diff (hl_ws_subscriptions.h) reads it.
struct WsL2
{
  std::string kind;
  std::optional<L2Book> snapshot;
  std::optional<WsL2Diff> diff;
  std::optional<std::string> compressed;
  Json raw;
};

// Fails unless e is an object with exactly one key. "c" is kept in
// compressed and also inflated into diff, so every diff arrives in diff
// whichever form the venue chose. Errors are prefixed with the key
// ("u.t: missing").
bool hlDecode(simdjson::dom::element e, WsL2& out, std::string& err);

// One change of the outcome metadata, tagged by its single key:
//   "outcomeCreated"    {"outcomeCreated":{"outcome":59260,...}}   -> outcomeCreated
//   "outcomeSettled"    {"outcomeSettled":59252}                     -> outcomeSettled
//   "questionUpdated"   {"questionUpdated":{"question":778,...}}    -> questionUpdated
//   "questionSettled"   {"questionSettled":777}                      -> questionSettled
struct WsOutcomeMetaUpdate
{
  std::string kind;
  std::optional<OutcomeSpec> outcomeCreated;
  std::optional<int64_t> outcomeSettled;  // the outcome
  std::optional<OutcomeQuestion> questionUpdated;
  std::optional<int64_t> questionSettled;  // the question
  Json raw;
};

// Fails unless e is an object with exactly one key. Errors are prefixed with
// the key ("outcomeSettled: expected integer, got object").
bool hlDecode(simdjson::dom::element e, WsOutcomeMetaUpdate& out, std::string& err);

// outcomeMetaUpdates: the changes of one block.
using WsOutcomeMetaUpdates = std::vector<WsOutcomeMetaUpdate>;

struct WsNotification
{
  std::string notification;  // free text
};

template <>
struct Schema<WsNotification>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(WsNotification, notification)};
};

struct WsWebData3UserState
{
  std::optional<std::string> agentAddress;  // null without an agent
  std::optional<int64_t> agentValidUntil;   // ms; null without an agent
  Decimal cumLedger;
  int64_t serverTime{0};  // ms
  bool isVault{false};
  std::string user;
  std::optional<bool> optOutOfSpotDusting;  // sent only when true
  // The venue sends abstraction ("unifiedAccount", "portfolioMargin",
  // "disabled") rather than dexAbstractionEnabled.
  std::optional<bool> dexAbstractionEnabled;
  std::optional<std::string> abstraction;
};

template <>
struct Schema<WsWebData3UserState>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(WsWebData3UserState, agentAddress),
                 LRVX_HL_FIELD(WsWebData3UserState, agentValidUntil),
                 LRVX_HL_FIELD(WsWebData3UserState, cumLedger),
                 LRVX_HL_FIELD(WsWebData3UserState, serverTime),
                 LRVX_HL_FIELD(WsWebData3UserState, isVault),
                 LRVX_HL_FIELD(WsWebData3UserState, user),
                 LRVX_HL_FIELD(WsWebData3UserState, optOutOfSpotDusting),
                 LRVX_HL_FIELD(WsWebData3UserState, dexAbstractionEnabled),
                 LRVX_HL_FIELD(WsWebData3UserState, abstraction)};
};

// One perp dex in webData3, in the order of perpDexs.
struct WsPerpDexState
{
  Decimal totalVaultEquity;
  std::optional<PerpsAtOpenInterestCap> perpsAtOpenInterestCap;  // absent when none is at its cap
  std::optional<std::vector<LeadingVault>> leadingVaults;
};

template <>
struct Schema<WsPerpDexState>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(WsPerpDexState, totalVaultEquity),
                                            LRVX_HL_FIELD(WsPerpDexState, perpsAtOpenInterestCap),
                                            LRVX_HL_FIELD(WsPerpDexState, leadingVaults)};
};

// webData3: what the venue's frontend shows about a user.
struct WsWebData3
{
  WsWebData3UserState userState;
  std::vector<WsPerpDexState> perpDexStates;
};

template <>
struct Schema<WsWebData3>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(WsWebData3, userState), LRVX_HL_FIELD(WsWebData3, perpDexStates)};
};

// twapStates: the user's running TWAPs on one perp dex.
struct WsTwapStates
{
  std::string dex;  // "" for the first perp dex
  std::string user;
  std::vector<std::pair<uint64_t, TwapState>> states;  // twap id and state
};

template <>
struct Schema<WsTwapStates>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(WsTwapStates, dex), LRVX_HL_FIELD(WsTwapStates, user),
                 LRVX_HL_FIELD(WsTwapStates, states)};
};

// clearinghouseState: the user's perp account on one perp dex.
struct WsClearinghouseState
{
  std::string dex;  // "" for the first perp dex
  std::string user;
  ClearinghouseState clearinghouseState;
};

template <>
struct Schema<WsClearinghouseState>
{
  static constexpr auto fields = std::tuple{
      LRVX_HL_FIELD(WsClearinghouseState, dex), LRVX_HL_FIELD(WsClearinghouseState, user),
      LRVX_HL_FIELD(WsClearinghouseState, clearinghouseState)};
};

// openOrders: the user's open orders on one perp dex, in the frontend's
// shape.
struct WsOpenOrders
{
  std::string dex;  // "" for the first perp dex
  std::string user;
  std::vector<FrontendOrder> orders;
};

template <>
struct Schema<WsOpenOrders>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(WsOpenOrders, dex), LRVX_HL_FIELD(WsOpenOrders, user),
                 LRVX_HL_FIELD(WsOpenOrders, orders)};
};

struct WsSpotState
{
  std::string user;
  SpotClearinghouseState spotState;
};

template <>
struct Schema<WsSpotState>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(WsSpotState, user), LRVX_HL_FIELD(WsSpotState, spotState)};
};

struct WsAllDexsClearinghouseState
{
  std::string user;
  // Dex name ("" for the first perp dex) and the account on it.
  std::vector<std::pair<std::string, ClearinghouseState>> clearinghouseStates;
};

template <>
struct Schema<WsAllDexsClearinghouseState>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(WsAllDexsClearinghouseState, user),
                 LRVX_HL_FIELD(WsAllDexsClearinghouseState, clearinghouseStates)};
};

// One element of orderUpdates: an order and the state it entered at
// statusTimestamp.
struct WsOrderUpdate
{
  OpenOrder order;
  // "open", "filled", "canceled", "triggered", "rejected", "marginCanceled",
  // and the other "...Canceled" / "...Rejected" values of orderStatus.
  std::string status;
  int64_t statusTimestamp{0};  // ms
};

template <>
struct Schema<WsOrderUpdate>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(WsOrderUpdate, order), LRVX_HL_FIELD(WsOrderUpdate, status),
                 LRVX_HL_FIELD(WsOrderUpdate, statusTimestamp)};
};

// A funding payment as userFundings and userEvents send it: flat, without
// the hash and the "type" of the info endpoint's UserFunding.
struct WsUserFunding
{
  int64_t time{0};  // ms
  std::string coin;
  Decimal usdc;  // signed: negative is paid
  Decimal szi;
  Decimal fundingRate;
  std::optional<int64_t> nSamples;  // null on most entries
};

template <>
struct Schema<WsUserFunding>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(WsUserFunding, time),        LRVX_HL_FIELD(WsUserFunding, coin),
                 LRVX_HL_FIELD(WsUserFunding, usdc),        LRVX_HL_FIELD(WsUserFunding, szi),
                 LRVX_HL_FIELD(WsUserFunding, fundingRate), LRVX_HL_FIELD(WsUserFunding, nSamples)};
};

// A liquidation of the user's account, as userEvents sends it.
struct WsLiquidation
{
  uint64_t lid{0};
  std::string liquidator;
  std::string liquidated_user;
  Decimal liquidated_ntl_pos;
  Decimal liquidated_account_value;
};

template <>
struct Schema<WsLiquidation>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(WsLiquidation, lid), LRVX_HL_FIELD(WsLiquidation, liquidator),
                 LRVX_HL_FIELD(WsLiquidation, liquidated_user),
                 LRVX_HL_FIELD(WsLiquidation, liquidated_ntl_pos),
                 LRVX_HL_FIELD(WsLiquidation, liquidated_account_value)};
};

// An order of the user the venue canceled.
struct WsNonUserCancel
{
  std::string coin;
  uint64_t oid{0};
};

template <>
struct Schema<WsNonUserCancel>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(WsNonUserCancel, coin), LRVX_HL_FIELD(WsNonUserCancel, oid)};
};

// A message of userEvents, tagged by its single key:
//   "fills"            {"fills":[{...UserFill}]}                -> fills
//   "funding"          {"funding":{...WsUserFunding}}           -> funding
//   "liquidation"      {"liquidation":{...WsLiquidation}}       -> liquidation
//   "nonUserCancel"    {"nonUserCancel":[{"coin":..,"oid":..}]}  -> nonUserCancel
//   "twapHistory"      {"twapHistory":[{...TwapHistoryEntry}]}   -> twapHistory
//   "twapSliceFills"   {"twapSliceFills":[{...TwapSliceFill}]}   -> twapSliceFills
struct WsUserEvent
{
  std::string kind;
  std::optional<std::vector<UserFill>> fills;
  std::optional<WsUserFunding> funding;
  std::optional<WsLiquidation> liquidation;
  std::optional<std::vector<WsNonUserCancel>> nonUserCancel;
  std::optional<std::vector<TwapHistoryEntry>> twapHistory;
  std::optional<std::vector<TwapSliceFill>> twapSliceFills;
  Json raw;
};

// Fails unless e is an object with exactly one key. Errors are prefixed with
// the key ("fills[0].oid: missing").
bool hlDecode(simdjson::dom::element e, WsUserEvent& out, std::string& err);

// The streaming user feeds: a first message with isSnapshot true carrying the
// most recent entries, then messages with the new ones (isSnapshot false or
// absent).

struct WsUserFills
{
  std::optional<bool> isSnapshot;
  std::string user;
  std::vector<UserFill> fills;
};

template <>
struct Schema<WsUserFills>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(WsUserFills, isSnapshot), LRVX_HL_FIELD(WsUserFills, user),
                 LRVX_HL_FIELD(WsUserFills, fills)};
};

struct WsUserFundings
{
  std::optional<bool> isSnapshot;
  std::string user;
  std::vector<WsUserFunding> fundings;
};

template <>
struct Schema<WsUserFundings>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(WsUserFundings, isSnapshot), LRVX_HL_FIELD(WsUserFundings, user),
                 LRVX_HL_FIELD(WsUserFundings, fundings)};
};

struct WsUserNonFundingLedgerUpdates
{
  std::optional<bool> isSnapshot;
  std::string user;
  std::vector<LedgerUpdate> nonFundingLedgerUpdates;
};

template <>
struct Schema<WsUserNonFundingLedgerUpdates>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(WsUserNonFundingLedgerUpdates, isSnapshot),
                 LRVX_HL_FIELD(WsUserNonFundingLedgerUpdates, user),
                 LRVX_HL_FIELD(WsUserNonFundingLedgerUpdates, nonFundingLedgerUpdates)};
};

struct WsUserTwapSliceFills
{
  std::optional<bool> isSnapshot;
  std::string user;
  std::vector<TwapSliceFill> twapSliceFills;
};

template <>
struct Schema<WsUserTwapSliceFills>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(WsUserTwapSliceFills, isSnapshot),
                                            LRVX_HL_FIELD(WsUserTwapSliceFills, user),
                                            LRVX_HL_FIELD(WsUserTwapSliceFills, twapSliceFills)};
};

struct WsUserTwapHistory
{
  std::optional<bool> isSnapshot;
  std::string user;
  std::vector<TwapHistoryEntry> history;
};

template <>
struct Schema<WsUserTwapHistory>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(WsUserTwapHistory, isSnapshot),
                 LRVX_HL_FIELD(WsUserTwapHistory, user), LRVX_HL_FIELD(WsUserTwapHistory, history)};
};

}  // namespace lrvx::hl
