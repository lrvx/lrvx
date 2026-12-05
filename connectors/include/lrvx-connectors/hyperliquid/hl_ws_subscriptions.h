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
#include "lrvx-connectors/hyperliquid/hl_json.h"
#include "lrvx-connectors/hyperliquid/hl_ws_client.h"
#include "lrvx-connectors/hyperliquid/hl_ws_types.h"

#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

// The websocket's feeds, one struct each, for WsClient::subscribe (see the
// Subscription concept in hl_ws_client.h).
//
// json() writes "type" first, leaves out unset optional parameters, and
// lowercases addresses: the venue treats them case-insensitively, so two
// spellings must be one subscription object.
//
// The key joins the parts below with '|'. Addresses are lowercased, since the
// venue reports them so; coins and intervals are kept as given (coins are
// case sensitive: "kPEPE"). A dex part is "" for the first perp dex.
//   coin feeds                      coin                 "BTC"
//   candle                          coin|interval        "BTC|1m"
//   user feeds                      user                 "0xabc..."
//   activeAssetData                 user|coin            "0xabc...|BTC"
//   twapStates, clearinghouseState,
//   openOrders                      user|dex             "0xabc...|" , "0xabc...|xyz"
//   the rest                        empty
// An empty key means the messages cannot tell two subscriptions apart
// (orderUpdates, userEvents and notification do not name the user), so
// WsClient allows one such subscription object per channel and connection.
//
// Two l2Book (or l2) subscriptions for one coin with different aggregation
// both receive both feeds: a message does not say which aggregation it has.

namespace lrvx::hl
{

// Inflates the "c" form of an l2 message and decodes the WsL2Diff inside.
Result<WsL2Diff> inflateL2Diff(std::string_view base64);

// Applies an l2 diff to the book it follows. Per side, first removes the
// levels at the indexes in r (positions before this diff), then sets or adds
// each level of l, matching prices by decimal value ("1.50" equals "1.5").
// A diff carries no order count, so a level it touches gets n = 0. A size of
// zero is kept as sent. Fails and leaves the book unchanged on a coin
// mismatch, an index out of range or repeated, or a price that is not a
// decimal.
bool applyL2Diff(L2Book& book, const WsL2Diff& diff, std::string& err);

namespace sub
{

// {"type":"trades","coin":"BTC"}. Key: coin; keyOf is the coin of the first
// trade, "" for an empty list.
struct Trades
{
  std::string coin;

  using Data = std::vector<Trade>;
  static constexpr std::string_view channel = "trades";
  static constexpr bool compressed = false;

  std::string json() const;
  std::string key() const;
  static std::string keyOf(const Data& data);
};

// {"type":"l2Book","coin":"BTC","nSigFigs":5,"mantissa":2}. nSigFigs is 2 to
// 5 (or unset for full precision); mantissa (1, 2 or 5) only with nSigFigs 5.
// A snapshot of up to 20 levels per side, pushed on a block at least 0.5 s
// after the previous push. Key: coin.
struct L2Book
{
  std::string coin;
  std::optional<int> nSigFigs;
  std::optional<int> mantissa;

  using Data = ::lrvx::hl::L2Book;
  static constexpr std::string_view channel = "l2Book";
  static constexpr bool compressed = false;

  std::string json() const;
  std::string key() const;
  static std::string keyOf(const Data& data);
};

// {"type":"l2","c":"BTC","s":5,"m":2}: a snapshot, then diffs (see WsL2 and
// applyL2Diff). The parameters are those of L2Book under short keys. Key:
// coin; keyOf is "" for an unknown form.
struct L2
{
  std::string coin;
  std::optional<int> nSigFigs;  // "s"
  std::optional<int> mantissa;  // "m"

  using Data = WsL2;
  static constexpr std::string_view channel = "l2";
  static constexpr bool compressed = false;

  std::string json() const;
  std::string key() const;
  static std::string keyOf(const Data& data);
};

// {"type":"bbo","coin":"BTC"}. Key: coin.
struct Bbo
{
  std::string coin;

  using Data = WsBbo;
  static constexpr std::string_view channel = "bbo";
  static constexpr bool compressed = false;

  std::string json() const;
  std::string key() const;
  static std::string keyOf(const Data& data);
};

// {"type":"candle","coin":"BTC","interval":"1m"}. Intervals: "1m", "3m",
// "5m", "15m", "30m", "1h", "2h", "4h", "8h", "12h", "1d", "3d", "1w", "1M".
// One candle per message. Key: coin|interval, from "s" and "i" of the candle.
struct Candle
{
  std::string coin;
  std::string interval;

  using Data = ::lrvx::hl::Candle;
  static constexpr std::string_view channel = "candle";
  static constexpr bool compressed = false;

  std::string json() const;
  std::string key() const;
  static std::string keyOf(const Data& data);
};

// {"type":"activeAssetCtx","coin":"BTC"} for a perp. The same subscription
// for a spot coin is answered on another channel with another shape: use
// ActiveSpotAssetCtx for it. Key: coin.
struct ActiveAssetCtx
{
  std::string coin;

  using Data = WsActiveAssetCtx;
  static constexpr std::string_view channel = "activeAssetCtx";
  static constexpr bool compressed = false;

  std::string json() const;
  std::string key() const;
  static std::string keyOf(const Data& data);
};

// {"type":"activeAssetCtx","coin":"@107"} for a spot pair, answered on
// channel activeSpotAssetCtx. Key: coin.
struct ActiveSpotAssetCtx
{
  std::string coin;

  using Data = WsActiveSpotAssetCtx;
  static constexpr std::string_view channel = "activeSpotAssetCtx";
  static constexpr bool compressed = false;

  std::string json() const;
  std::string key() const;
  static std::string keyOf(const Data& data);
};

// {"type":"fastAssetCtxs"}: mark and mid of every coin of every market. Key:
// empty.
struct FastAssetCtxs
{
  using Data = WsFastAssetCtxs;
  static constexpr std::string_view channel = "fastAssetCtxs";
  static constexpr bool compressed = true;

  std::string json() const;
  std::string key() const;
  static std::string keyOf(const Data& data);
};

// {"type":"pac"}: perp asset contexts of every perp dex. Key: empty.
struct Pac
{
  using Data = WsPac;
  static constexpr std::string_view channel = "pac";
  static constexpr bool compressed = true;

  std::string json() const;
  std::string key() const;
  static std::string keyOf(const Data& data);
};

// {"type":"sac"}: spot asset contexts. Key: empty.
struct Sac
{
  using Data = WsSac;
  static constexpr std::string_view channel = "sac";
  static constexpr bool compressed = true;

  std::string json() const;
  std::string key() const;
  static std::string keyOf(const Data& data);
};

// {"type":"allMids"} or {"type":"allMids","dex":"xyz"}. Deprecated by the
// venue in favour of FastAssetCtxs. Without dex the mids of the first perp
// dex, with the spot pairs and outcome sides. Key: empty, since a message
// does not name its dex: one dex per connection.
struct AllMids
{
  std::optional<std::string> dex;

  using Data = WsAllMids;
  static constexpr std::string_view channel = "allMids";
  static constexpr bool compressed = false;

  std::string json() const;
  std::string key() const;
  static std::string keyOf(const Data& data);
};

// {"type":"allDexsAssetCtxs"}. Deprecated by the venue in favour of Pac. Key:
// empty.
struct AllDexsAssetCtxs
{
  using Data = WsAllDexsAssetCtxs;
  static constexpr std::string_view channel = "allDexsAssetCtxs";
  static constexpr bool compressed = false;

  std::string json() const;
  std::string key() const;
  static std::string keyOf(const Data& data);
};

// {"type":"outcomeMetaUpdates"}. Key: empty.
struct OutcomeMetaUpdates
{
  using Data = WsOutcomeMetaUpdates;
  static constexpr std::string_view channel = "outcomeMetaUpdates";
  static constexpr bool compressed = false;

  std::string json() const;
  std::string key() const;
  static std::string keyOf(const Data& data);
};

// In the user feeds, user is the account's address (master or sub-account);
// an agent wallet's address gives an empty feed.

// {"type":"notification","user":"0x..."}. Key: empty (a message does not
// name the user).
struct Notification
{
  std::string user;

  using Data = WsNotification;
  static constexpr std::string_view channel = "notification";
  static constexpr bool compressed = false;

  std::string json() const;
  std::string key() const;
  static std::string keyOf(const Data& data);
};

// {"type":"webData3","user":"0x..."}. Key: user, from userState.user.
struct WebData3
{
  std::string user;

  using Data = WsWebData3;
  static constexpr std::string_view channel = "webData3";
  static constexpr bool compressed = false;

  std::string json() const;
  std::string key() const;
  static std::string keyOf(const Data& data);
};

// {"type":"twapStates","user":"0x...","dex":"xyz"}. Key: user|dex.
struct TwapStates
{
  std::string user;
  std::optional<std::string> dex;

  using Data = WsTwapStates;
  static constexpr std::string_view channel = "twapStates";
  static constexpr bool compressed = false;

  std::string json() const;
  std::string key() const;
  static std::string keyOf(const Data& data);
};

// {"type":"clearinghouseState","user":"0x...","dex":"xyz"}. Key: user|dex.
struct ClearinghouseState
{
  std::string user;
  std::optional<std::string> dex;

  using Data = WsClearinghouseState;
  static constexpr std::string_view channel = "clearinghouseState";
  static constexpr bool compressed = false;

  std::string json() const;
  std::string key() const;
  static std::string keyOf(const Data& data);
};

// {"type":"openOrders","user":"0x...","dex":"xyz"}. Key: user|dex.
struct OpenOrders
{
  std::string user;
  std::optional<std::string> dex;

  using Data = WsOpenOrders;
  static constexpr std::string_view channel = "openOrders";
  static constexpr bool compressed = false;

  std::string json() const;
  std::string key() const;
  static std::string keyOf(const Data& data);
};

// {"type":"orderUpdates","user":"0x..."}. Key: empty (a message does not
// name the user).
struct OrderUpdates
{
  std::string user;

  using Data = std::vector<WsOrderUpdate>;
  static constexpr std::string_view channel = "orderUpdates";
  static constexpr bool compressed = false;

  std::string json() const;
  std::string key() const;
  static std::string keyOf(const Data& data);
};

// {"type":"userEvents","user":"0x..."}, answered on channel "user". Key:
// empty (a message does not name the user).
struct UserEvents
{
  std::string user;

  using Data = WsUserEvent;
  static constexpr std::string_view channel = "user";
  static constexpr bool compressed = false;

  std::string json() const;
  std::string key() const;
  static std::string keyOf(const Data& data);
};

// {"type":"userFills","user":"0x...","aggregateByTime":false}. Key: user.
struct UserFills
{
  std::string user;
  // Merges the partial fills of one order in one block into one entry. An
  // order ledger counting fills must leave it off.
  std::optional<bool> aggregateByTime;

  using Data = WsUserFills;
  static constexpr std::string_view channel = "userFills";
  static constexpr bool compressed = false;

  std::string json() const;
  std::string key() const;
  static std::string keyOf(const Data& data);
};

// {"type":"userFundings","user":"0x..."}. Key: user.
struct UserFundings
{
  std::string user;

  using Data = WsUserFundings;
  static constexpr std::string_view channel = "userFundings";
  static constexpr bool compressed = false;

  std::string json() const;
  std::string key() const;
  static std::string keyOf(const Data& data);
};

// {"type":"userNonFundingLedgerUpdates","user":"0x..."}. Key: user.
struct UserNonFundingLedgerUpdates
{
  std::string user;

  using Data = WsUserNonFundingLedgerUpdates;
  static constexpr std::string_view channel = "userNonFundingLedgerUpdates";
  static constexpr bool compressed = false;

  std::string json() const;
  std::string key() const;
  static std::string keyOf(const Data& data);
};

// {"type":"activeAssetData","user":"0x...","coin":"BTC"}, perps only. Key:
// user|coin.
struct ActiveAssetData
{
  std::string user;
  std::string coin;

  using Data = ::lrvx::hl::ActiveAssetData;
  static constexpr std::string_view channel = "activeAssetData";
  static constexpr bool compressed = false;

  std::string json() const;
  std::string key() const;
  static std::string keyOf(const Data& data);
};

// {"type":"userTwapSliceFills","user":"0x..."}. Key: user.
struct UserTwapSliceFills
{
  std::string user;

  using Data = WsUserTwapSliceFills;
  static constexpr std::string_view channel = "userTwapSliceFills";
  static constexpr bool compressed = false;

  std::string json() const;
  std::string key() const;
  static std::string keyOf(const Data& data);
};

// {"type":"userTwapHistory","user":"0x..."}. Key: user.
struct UserTwapHistory
{
  std::string user;

  using Data = WsUserTwapHistory;
  static constexpr std::string_view channel = "userTwapHistory";
  static constexpr bool compressed = false;

  std::string json() const;
  std::string key() const;
  static std::string keyOf(const Data& data);
};

// {"type":"spotState","user":"0x...","isPortfolioMargin":true}. Key: user.
struct SpotState
{
  std::string user;
  std::optional<bool> isPortfolioMargin;

  using Data = WsSpotState;
  static constexpr std::string_view channel = "spotState";
  static constexpr bool compressed = false;

  std::string json() const;
  std::string key() const;
  static std::string keyOf(const Data& data);
};

// {"type":"allDexsClearinghouseState","user":"0x..."}. Key: user.
struct AllDexsClearinghouseState
{
  std::string user;

  using Data = WsAllDexsClearinghouseState;
  static constexpr std::string_view channel = "allDexsClearinghouseState";
  static constexpr bool compressed = false;

  std::string json() const;
  std::string key() const;
  static std::string keyOf(const Data& data);
};

// Every feed above.
using AllSubscriptions =
    std::tuple<Notification, WebData3, TwapStates, ClearinghouseState, OpenOrders, Candle, L2Book,
               Trades, OrderUpdates, UserEvents, UserFills, UserFundings,
               UserNonFundingLedgerUpdates, ActiveAssetCtx, ActiveSpotAssetCtx, ActiveAssetData,
               UserTwapSliceFills, UserTwapHistory, Bbo, SpotState, AllDexsClearinghouseState,
               OutcomeMetaUpdates, FastAssetCtxs, L2, Pac, Sac, AllMids, AllDexsAssetCtxs>;

}  // namespace sub

}  // namespace lrvx::hl
