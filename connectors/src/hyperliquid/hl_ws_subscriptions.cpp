/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx-connectors/hyperliquid/hl_ws_subscriptions.h"

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace lrvx::hl
{

namespace
{

std::string lowerAscii(std::string_view s)
{
  std::string out{s};
  for (char& c : out)
  {
    if (c >= 'A' && c <= 'Z')
    {
      c = static_cast<char>(c - 'A' + 'a');
    }
  }
  return out;
}

std::string joinKey(std::string_view a, std::string_view b)
{
  std::string out;
  out.reserve(a.size() + 1 + b.size());
  out.append(a);
  out.push_back('|');
  out.append(b);
  return out;
}

std::string userDexKey(std::string_view user, const std::optional<std::string>& dex)
{
  return joinKey(lowerAscii(user), dex ? std::string_view{*dex} : std::string_view{});
}

std::string typeOnly(std::string_view type) { return JsonObject{}.add("type", type).str(); }

std::string userOnly(std::string_view type, std::string_view user)
{
  return JsonObject{}.add("type", type).add("user", lowerAscii(user)).str();
}

std::string coinOnly(std::string_view type, std::string_view coin)
{
  return JsonObject{}.add("type", type).add("coin", coin).str();
}

std::string userDex(std::string_view type, std::string_view user,
                    const std::optional<std::string>& dex)
{
  return JsonObject{}.add("type", type).add("user", lowerAscii(user)).addOpt("dex", dex).str();
}

struct PricedLevel
{
  Price price;
  L2Level level;
};

// Marks the levels r removes, refusing an index outside the side or named twice.
bool markRemoved(const std::vector<int>& r, size_t size, std::vector<bool>& removed,
                 std::string& err)
{
  removed.assign(size, false);
  for (const int index : r)
  {
    if (index < 0 || static_cast<size_t>(index) >= size)
    {
      err = "removed index out of range";
      return false;
    }
    if (removed[static_cast<size_t>(index)])
    {
      err = "removed index repeated";
      return false;
    }
    removed[static_cast<size_t>(index)] = true;
  }
  return true;
}

bool applySide(const std::vector<L2Level>& before, const std::vector<bool>& removed,
               const std::vector<WsL2LevelUpdate>& updates, bool descending,
               std::vector<L2Level>& after, std::string& err)
{
  std::vector<PricedLevel> levels;
  levels.reserve(before.size() + updates.size());
  for (size_t i = 0; i < before.size(); ++i)
  {
    if (removed[i])
    {
      continue;
    }
    const std::optional<Price> price = before[i].px.price();
    if (!price)
    {
      err = "invalid price";
      return false;
    }
    levels.push_back(PricedLevel{*price, before[i]});
  }
  for (const WsL2LevelUpdate& u : updates)
  {
    const std::optional<Price> price = u.p.price();
    if (!price)
    {
      err = "invalid price";
      return false;
    }
    const auto same = std::find_if(levels.begin(), levels.end(),
                                   [&](const PricedLevel& l)
                                   {
                                     return l.price == *price;
                                   });
    if (same != levels.end())
    {
      same->level.sz = u.s;
      same->level.n = 0;
    }
    else
    {
      levels.push_back(PricedLevel{*price, L2Level{u.p, u.s, 0}});
    }
  }
  std::stable_sort(levels.begin(), levels.end(),
                   [descending](const PricedLevel& a, const PricedLevel& b)
                   {
                     return descending ? b.price < a.price : a.price < b.price;
                   });
  after.clear();
  after.reserve(levels.size());
  for (PricedLevel& l : levels)
  {
    after.push_back(std::move(l.level));
  }
  return true;
}

}  // namespace

Result<WsL2Diff> inflateL2Diff(std::string_view base64)
{
  const std::optional<std::string> text = inflateBase64(base64);
  if (!text)
  {
    Result<WsL2Diff> r;
    r.error = "not base64 of a DEFLATE stream";
    return r;
  }
  return parse<WsL2Diff>(*text);
}

bool applyL2Diff(L2Book& book, const WsL2Diff& diff, std::string& err)
{
  if (diff.c != book.coin)
  {
    err = "diff for " + diff.c + " on the book of " + book.coin;
    return false;
  }
  std::vector<bool> removedBids;
  std::vector<bool> removedAsks;
  if (!markRemoved(diff.r.first, book.levels.first.size(), removedBids, err) ||
      !markRemoved(diff.r.second, book.levels.second.size(), removedAsks, err))
  {
    return false;
  }
  std::vector<L2Level> bids;
  std::vector<L2Level> asks;
  if (!applySide(book.levels.first, removedBids, diff.l.first, true, bids, err) ||
      !applySide(book.levels.second, removedAsks, diff.l.second, false, asks, err))
  {
    return false;
  }
  book.levels.first = std::move(bids);
  book.levels.second = std::move(asks);
  book.time = diff.t;
  if (diff.s)
  {
    book.spread = diff.s;
  }
  return true;
}

namespace sub
{

std::string Trades::json() const { return coinOnly("trades", coin); }
std::string Trades::key() const { return coin; }
std::string Trades::keyOf(const Data& data) { return data.empty() ? std::string{} : data[0].coin; }

std::string L2Book::json() const
{
  return JsonObject{}
      .add("type", "l2Book")
      .add("coin", coin)
      .addOpt("nSigFigs", nSigFigs)
      .addOpt("mantissa", mantissa)
      .str();
}
std::string L2Book::key() const { return coin; }
std::string L2Book::keyOf(const Data& data) { return data.coin; }

std::string L2::json() const
{
  return JsonObject{}
      .add("type", "l2")
      .add("c", coin)
      .addOpt("s", nSigFigs)
      .addOpt("m", mantissa)
      .str();
}
std::string L2::key() const { return coin; }
std::string L2::keyOf(const Data& data)
{
  if (data.snapshot)
  {
    return data.snapshot->coin;
  }
  if (data.diff)
  {
    return data.diff->c;
  }
  return {};
}

std::string Bbo::json() const { return coinOnly("bbo", coin); }
std::string Bbo::key() const { return coin; }
std::string Bbo::keyOf(const Data& data) { return data.coin; }

std::string Candle::json() const
{
  return JsonObject{}.add("type", "candle").add("coin", coin).add("interval", interval).str();
}
std::string Candle::key() const { return joinKey(coin, interval); }
std::string Candle::keyOf(const Data& data) { return joinKey(data.s, data.i); }

std::string ActiveAssetCtx::json() const { return coinOnly("activeAssetCtx", coin); }
std::string ActiveAssetCtx::key() const { return coin; }
std::string ActiveAssetCtx::keyOf(const Data& data) { return data.coin; }

std::string ActiveSpotAssetCtx::json() const { return coinOnly("activeAssetCtx", coin); }
std::string ActiveSpotAssetCtx::key() const { return coin; }
std::string ActiveSpotAssetCtx::keyOf(const Data& data) { return data.coin; }

std::string FastAssetCtxs::json() const { return typeOnly("fastAssetCtxs"); }
std::string FastAssetCtxs::key() const { return {}; }
std::string FastAssetCtxs::keyOf(const Data&) { return {}; }

std::string Pac::json() const { return typeOnly("pac"); }
std::string Pac::key() const { return {}; }
std::string Pac::keyOf(const Data&) { return {}; }

std::string Sac::json() const { return typeOnly("sac"); }
std::string Sac::key() const { return {}; }
std::string Sac::keyOf(const Data&) { return {}; }

std::string AllMids::json() const
{
  return JsonObject{}.add("type", "allMids").addOpt("dex", dex).str();
}
std::string AllMids::key() const { return {}; }
std::string AllMids::keyOf(const Data&) { return {}; }

std::string AllDexsAssetCtxs::json() const { return typeOnly("allDexsAssetCtxs"); }
std::string AllDexsAssetCtxs::key() const { return {}; }
std::string AllDexsAssetCtxs::keyOf(const Data&) { return {}; }

std::string OutcomeMetaUpdates::json() const { return typeOnly("outcomeMetaUpdates"); }
std::string OutcomeMetaUpdates::key() const { return {}; }
std::string OutcomeMetaUpdates::keyOf(const Data&) { return {}; }

std::string Notification::json() const { return userOnly("notification", user); }
std::string Notification::key() const { return {}; }
std::string Notification::keyOf(const Data&) { return {}; }

std::string WebData3::json() const { return userOnly("webData3", user); }
std::string WebData3::key() const { return lowerAscii(user); }
std::string WebData3::keyOf(const Data& data) { return lowerAscii(data.userState.user); }

std::string TwapStates::json() const { return userDex("twapStates", user, dex); }
std::string TwapStates::key() const { return userDexKey(user, dex); }
std::string TwapStates::keyOf(const Data& data) { return joinKey(lowerAscii(data.user), data.dex); }

std::string ClearinghouseState::json() const { return userDex("clearinghouseState", user, dex); }
std::string ClearinghouseState::key() const { return userDexKey(user, dex); }
std::string ClearinghouseState::keyOf(const Data& data)
{
  return joinKey(lowerAscii(data.user), data.dex);
}

std::string OpenOrders::json() const { return userDex("openOrders", user, dex); }
std::string OpenOrders::key() const { return userDexKey(user, dex); }
std::string OpenOrders::keyOf(const Data& data) { return joinKey(lowerAscii(data.user), data.dex); }

std::string OrderUpdates::json() const { return userOnly("orderUpdates", user); }
std::string OrderUpdates::key() const { return {}; }
std::string OrderUpdates::keyOf(const Data&) { return {}; }

std::string UserEvents::json() const { return userOnly("userEvents", user); }
std::string UserEvents::key() const { return {}; }
std::string UserEvents::keyOf(const Data&) { return {}; }

std::string UserFills::json() const
{
  return JsonObject{}
      .add("type", "userFills")
      .add("user", lowerAscii(user))
      .addOpt("aggregateByTime", aggregateByTime)
      .str();
}
std::string UserFills::key() const { return lowerAscii(user); }
std::string UserFills::keyOf(const Data& data) { return lowerAscii(data.user); }

std::string UserFundings::json() const { return userOnly("userFundings", user); }
std::string UserFundings::key() const { return lowerAscii(user); }
std::string UserFundings::keyOf(const Data& data) { return lowerAscii(data.user); }

std::string UserNonFundingLedgerUpdates::json() const
{
  return userOnly("userNonFundingLedgerUpdates", user);
}
std::string UserNonFundingLedgerUpdates::key() const { return lowerAscii(user); }
std::string UserNonFundingLedgerUpdates::keyOf(const Data& data) { return lowerAscii(data.user); }

std::string ActiveAssetData::json() const
{
  return JsonObject{}
      .add("type", "activeAssetData")
      .add("user", lowerAscii(user))
      .add("coin", coin)
      .str();
}
std::string ActiveAssetData::key() const { return joinKey(lowerAscii(user), coin); }
std::string ActiveAssetData::keyOf(const Data& data)
{
  return joinKey(lowerAscii(data.user), data.coin);
}

std::string UserTwapSliceFills::json() const { return userOnly("userTwapSliceFills", user); }
std::string UserTwapSliceFills::key() const { return lowerAscii(user); }
std::string UserTwapSliceFills::keyOf(const Data& data) { return lowerAscii(data.user); }

std::string UserTwapHistory::json() const { return userOnly("userTwapHistory", user); }
std::string UserTwapHistory::key() const { return lowerAscii(user); }
std::string UserTwapHistory::keyOf(const Data& data) { return lowerAscii(data.user); }

std::string SpotState::json() const
{
  return JsonObject{}
      .add("type", "spotState")
      .add("user", lowerAscii(user))
      .addOpt("isPortfolioMargin", isPortfolioMargin)
      .str();
}
std::string SpotState::key() const { return lowerAscii(user); }
std::string SpotState::keyOf(const Data& data) { return lowerAscii(data.user); }

std::string AllDexsClearinghouseState::json() const
{
  return userOnly("allDexsClearinghouseState", user);
}
std::string AllDexsClearinghouseState::key() const { return lowerAscii(user); }
std::string AllDexsClearinghouseState::keyOf(const Data& data) { return lowerAscii(data.user); }

}  // namespace sub

}  // namespace lrvx::hl
