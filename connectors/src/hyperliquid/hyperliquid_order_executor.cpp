/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx-connectors/hyperliquid/hyperliquid_order_executor.h"

#include <lrvx/util/concurrency/thread_body.h>
#include "lrvx-connectors/execution/order_tif.h"
#include "lrvx-connectors/execution/request_outcome.h"
#include "lrvx-connectors/execution/venue_price.h"
#include "lrvx-connectors/hyperliquid/hl_exchange_types.h"
#include "lrvx-connectors/hyperliquid/hl_info_requests_account.h"
#include "lrvx-connectors/hyperliquid/hl_info_requests_market.h"
#include "lrvx-connectors/hyperliquid/hl_json.h"
#include "lrvx-connectors/hyperliquid/hl_signer.h"
#include "lrvx-connectors/net/curl_transport.h"

#include <lrvx/execution/events/order_event.h>
#include <lrvx/log/log.h>
#include <lrvx/util/base/time.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iomanip>
#include <limits>
#include <memory>
#include <mutex>
#include <random>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <variant>
#include <vector>

namespace lrvx
{

namespace hl
{
namespace
{

// The part of the meta answer the executor uses. Read with a table of its
// own rather than as PerpMeta: an entry without szDecimals still gives the
// coin its index (its size precision is then unknown), and an entry without
// a name keeps its slot so the indices after it stay right.
struct MetaCoin
{
  std::optional<std::string> name;
  std::optional<int> szDecimals;
  std::optional<bool> isDelisted;
  std::optional<bool> onlyIsolated;
  std::optional<std::string> marginMode;
};

struct MetaUniverse
{
  std::vector<MetaCoin> universe;
};

// An entry of perpDexs: only the name is used, so an entry whose other
// members change shape still gives the dex its index.
struct DexName
{
  std::optional<std::string> name;
};

// The part of spotMeta the executor uses, read as leniently as MetaCoin: a
// pair or token missing a member is skipped instead of failing the answer.
struct SpotPairRef
{
  std::optional<std::pair<int, int>> tokens;
  std::optional<std::string> name;
  std::optional<int> index;
};

struct SpotTokenRef
{
  std::optional<std::string> name;
  std::optional<int> szDecimals;
  std::optional<int> index;
};

struct SpotUniverse
{
  std::vector<SpotPairRef> universe;
  std::vector<SpotTokenRef> tokens;
};

// The statuses of an order answer, each kept as JSON so one status the
// typed reader refuses does not take the others down with it.
struct RawOrderStatuses
{
  std::vector<Json> statuses;
};

// A "filled" status the typed reader refuses, most likely for want of
// avgPx: the size traded, the price is not known.
struct UnpricedFill
{
  std::optional<Decimal> totalSz;
  std::optional<uint64_t> oid;
};

struct UnpricedFillStatus
{
  std::optional<UnpricedFill> filled;
};

}  // namespace

template <>
struct Schema<MetaCoin>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(MetaCoin, name), LRVX_HL_FIELD(MetaCoin, szDecimals),
                 LRVX_HL_FIELD(MetaCoin, isDelisted), LRVX_HL_FIELD(MetaCoin, onlyIsolated),
                 LRVX_HL_FIELD(MetaCoin, marginMode)};
};

template <>
struct Schema<MetaUniverse>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(MetaUniverse, universe)};
};

template <>
struct Schema<DexName>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(DexName, name)};
};

template <>
struct Schema<SpotPairRef>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(SpotPairRef, tokens), LRVX_HL_FIELD(SpotPairRef, name),
                 LRVX_HL_FIELD(SpotPairRef, index)};
};

template <>
struct Schema<SpotTokenRef>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(SpotTokenRef, name), LRVX_HL_FIELD(SpotTokenRef, szDecimals),
                 LRVX_HL_FIELD(SpotTokenRef, index)};
};

template <>
struct Schema<SpotUniverse>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(SpotUniverse, universe), LRVX_HL_FIELD(SpotUniverse, tokens)};
};

template <>
struct Schema<RawOrderStatuses>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(RawOrderStatuses, statuses)};
};

template <>
struct Schema<UnpricedFill>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(UnpricedFill, totalSz), LRVX_HL_FIELD(UnpricedFill, oid)};
};

template <>
struct Schema<UnpricedFillStatus>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(UnpricedFillStatus, filled)};
};

}  // namespace hl

namespace
{

std::string genCloid128()
{
  std::random_device rd;
  std::uniform_int_distribution<uint64_t> dist;
  uint64_t hi = dist(rd);
  uint64_t lo = dist(rd);

  std::ostringstream oss;
  oss << "0x" << std::hex << std::setfill('0') << std::setw(16) << hi << std::setw(16) << lo;
  return oss.str();
}

uint64_t wallClockMs()
{
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::system_clock::now().time_since_epoch())
                                   .count());
}

std::optional<uint64_t> parseOid(std::string_view text)
{
  uint64_t v = 0;
  const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), v);
  if (text.empty() || ec != std::errc{} || end != text.data() + text.size())
  {
    return std::nullopt;
  }
  return v;
}

std::string transportError(const std::string& err) { return "Transport error: " + err; }

// Whether the order goes to the venue at the price it has here. The market
// types go at one a slippage away from it.
bool sentAtItsPrice(const Order& order)
{
  return order.type == OrderType::LIMIT || order.type == OrderType::STOP_LIMIT ||
         order.type == OrderType::TAKE_PROFIT_LIMIT;
}

// Whether the price and size of the venue's row are this order's.
bool looksLike(const hl::Decimal& limitPx, const hl::Decimal& origSz, const Order& order)
{
  return sentAtItsPrice(order) && limitPx.price() == order.price &&
         origSz.quantity() == order.quantity;
}

// Why a modify whose answer was lost is given up.
std::string notCarriedOut(const std::string& error, const std::string& status)
{
  return "the venue did not carry the modify out (" + error +
         "; orderStatus of the old order: " + status + ")";
}

std::string idList(const std::vector<OrderId>& ids)
{
  std::string out;
  for (OrderId id : ids)
  {
    if (!out.empty())
    {
      out += ",";
    }
    out += std::to_string(id);
  }
  return out;
}

std::optional<hl::action::Tif> hlTif(NormalizedTif tif)
{
  switch (tif)
  {
    case NormalizedTif::GTC:
      return hl::action::Tif::Gtc;
    case NormalizedTif::IOC:
      return hl::action::Tif::Ioc;
    case NormalizedTif::POST_ONLY:
      return hl::action::Tif::Alo;
    case NormalizedTif::FOK:
    case NormalizedTif::UNSUPPORTED:
      return std::nullopt;
  }
  return std::nullopt;
}

// Hyperliquid wire conventions this file relies on:
//
//  - each order's status in an order answer is {"resting":{"oid"}},
//    {"filled":{"totalSz","avgPx","oid"}} or {"error":"..."}; orders in a
//    TP/SL grouping may instead answer with a bare string such as
//    "waitingForTrigger" / "waitingForFill", which carries no oid.
//
// Precision: a size has at most
// szDecimals decimals (szDecimals comes from the meta response); a perp
// price has at most 5 significant figures and at most 6 - szDecimals
// decimals, except that an integer price is always accepted. HL refuses
// anything finer. That grid is HL's tick, and it is applied the way the
// simulator applies a tick (execution/order_price_rule.h): a limit or trigger
// price the strategy chose that is off the grid is refused here with
// price_off_tick / trigger_off_tick, never rounded to a price it did not ask
// for; a price this connector computes (the limit of a market order or of a
// market trigger, which only bounds the fill) is moved onto the grid on the
// side worse for the order's owner. With szDecimals unknown only the
// significant-figure half is checked. A spot pair allows 8 - szDecimals
// decimals, with the base token's szDecimals. A size is never changed either: one that
// is not a whole number of 10^-szDecimals (1.0001 at szDecimals 3) is refused here with
// quantity_off_lot, the reason the simulator gives for the same order
// (execution/order_price_rule.h), and so is one off the lot the registry
// entry declares. SymbolInfo::tickSize is not used here: the registry can
// hold one increment, and HL's depends on the price.
constexpr int kPerpMaxDecimals = 6;
constexpr int kSpotMaxDecimals = 8;
constexpr int kUnknownPrecisionDecimals = 8;
constexpr int kMaxSigFigs = 5;

// The most decimals a price may have, -1 when szDecimals is unknown.
int maxPriceDecimals(HyperliquidAssetClass assetClass, int szDecimals)
{
  const int base = assetClass == HyperliquidAssetClass::Spot ? kSpotMaxDecimals : kPerpMaxDecimals;
  return szDecimals >= 0 ? std::max(0, base - szDecimals) : -1;
}

int64_t pow10Raw(int exp)
{
  int64_t v = 1;
  for (int i = 0; i < exp; ++i)
  {
    v *= 10;
  }
  return v;
}

int decimalDigits(int64_t v)
{
  int n = 1;
  while (v >= 10)
  {
    v /= 10;
    ++n;
  }
  return n;
}

// Whether HL accepts this price as it is. maxDec as maxPriceDecimals gives it.
bool onHlGrid(Price p, int maxDec)
{
  int64_t raw = p.raw();
  if (raw <= 0)
  {
    return false;
  }
  if (raw % Price::Scale == 0)
  {
    return true;
  }
  int decimals = venue_price::kScaleDigits;
  while (raw % 10 == 0)
  {
    raw /= 10;
    --decimals;
  }
  if (maxDec >= 0 && decimals > maxDec)
  {
    return false;
  }
  return decimalDigits(raw) <= kMaxSigFigs;
}

// A computed price moved onto HL's grid at its magnitude, up for a buy and
// down for a sell, so the bound it sets is never tighter than the one asked
// for.
Price snapToHlGrid(Price p, int maxDec, Side side)
{
  const int64_t raw = p.raw();
  if (raw <= 0 || onHlGrid(p, maxDec))
  {
    return p;
  }
  int64_t step = pow10Raw(std::max(0, decimalDigits(raw) - kMaxSigFigs));
  step = std::min<int64_t>(step, Price::Scale);
  if (maxDec >= 0)
  {
    step = std::max(step, pow10Raw(venue_price::kScaleDigits - maxDec));
  }
  return Price::fromRaw(snapAgainstOwner(raw, step, side));
}

// Slippage as a whole number of this many parts of the reference.
constexpr int64_t kSlippageUnit = 100'000'000;

// Market TP/SL on HL carries a 10% slippage tolerance. A market trigger
// still needs a limit price on the wire, with room on the far side of the
// trigger; this is that room.
constexpr int64_t kTriggerMarketSlippage = kSlippageUnit / 10;

// reference * (1 +/- slip / kSlippageUnit), rounded to 5 significant figures
// (from 100000 up to an integer), a tie going up for a buy and down for a
// sell. Zero when the result is zero or does not fit.
Price slippedPrice(Price reference, Side side, int64_t slip)
{
  const int64_t raw = reference.raw();
  if (raw <= 0 || slip < 0 || slip >= kSlippageUnit)
  {
    return Price{};
  }
  constexpr int64_t kMax = std::numeric_limits<int64_t>::max();
  const int64_t factor = side == Side::BUY ? kSlippageUnit + slip : kSlippageUnit - slip;

  // raw * factor / kSlippageUnit split so no product leaves int64: the
  // exact value is whole + frac / kSlippageUnit raw units.
  const int64_t high = raw / kSlippageUnit;
  const int64_t lowProduct = (raw % kSlippageUnit) * factor;
  if (high > (kMax - lowProduct / kSlippageUnit) / factor)
  {
    return Price{};
  }
  const int64_t whole = high * factor + lowProduct / kSlippageUnit;
  const int64_t frac = lowProduct % kSlippageUnit;

  constexpr int64_t kIntegerFrom = int64_t{100'000} * Price::Scale;
  const int64_t step = whole < kIntegerFrom
                           ? pow10Raw(std::max(0, decimalDigits(whole) - kMaxSigFigs))
                           : Price::Scale;

  // The part below the step, compared with half a step. With a step of 10 or
  // more the half is a whole raw unit, so frac only matters at a step of 1.
  const int64_t below = whole % step;
  bool up = false;
  if (step == 1)
  {
    const int64_t twice = 2 * frac;
    up = twice > kSlippageUnit || (twice == kSlippageUnit && side == Side::BUY);
  }
  else
  {
    const int64_t half = step / 2;
    up = below > half || (below == half && (frac > 0 || side == Side::BUY));
  }
  int64_t rounded = whole - below;
  if (up)
  {
    if (rounded > kMax - step)
    {
      return Price{};
    }
    rounded += step;
  }
  return Price::fromRaw(rounded);
}

constexpr int kQuantityScaleDecimals = 8;
static_assert(Quantity::Scale == 100'000'000, "HL sizes assume 8 fixed-point decimals");

// HL's size step for an asset, 10^-szDecimals, as a raw quantity. With
// szDecimals unknown it is the smallest quantity there is, which every size
// is a whole number of.
int64_t hlSizeStepRaw(int szDecimals)
{
  const int decimals = std::clamp(szDecimals >= 0 ? szDecimals : kUnknownPrecisionDecimals, 0,
                                  kQuantityScaleDecimals);
  int64_t step = 1;
  for (int i = decimals; i < kQuantityScaleDecimals; ++i)
  {
    step *= 10;
  }
  return step;
}

bool isTriggerType(OrderType t)
{
  return t == OrderType::STOP_MARKET || t == OrderType::STOP_LIMIT ||
         t == OrderType::TAKE_PROFIT_MARKET || t == OrderType::TAKE_PROFIT_LIMIT;
}

// An order the venue keeps untriggered until a price is reached: a fast
// cancel cannot reach it and a modify cannot produce it.
bool restsUntriggered(OrderType t) { return isTriggerType(t) || t == OrderType::TRAILING_STOP; }

// What an event about an order the tracker does not hold can say of it.
Order unknownOrder(OrderId id)
{
  Order order{};
  order.id = id;
  return order;
}

// The tif for a non-trigger order: HL's "limit" object, used both for
// resting limit orders and IOC-priced market
// orders. Empty for ICEBERG (no HL primitive), TRAILING_STOP (its own
// action), FOK and GTD (no tif); such an order is rejected, never sent as a
// plain Gtc limit.
std::optional<hl::action::Tif> hlLimitTifOrReject(const Order& order)
{
  if (order.type == OrderType::TRAILING_STOP || order.type == OrderType::ICEBERG)
  {
    return std::nullopt;
  }
  if (order.type == OrderType::MARKET)
  {
    return hl::action::Tif::Ioc;
  }
  return hlTif(normalizeTif(order.timeInForce, order.flags.postOnly));
}

// What the venue answers to the actions it does not take on a spot pair.
constexpr std::string_view kVenueSpotReduceOnly = "Reduce-only is invalid for spot trading.";
constexpr std::string_view kVenueSpotTrigger =
    "Placing trigger orders is not enabled on spot trading yet.";
constexpr std::string_view kVenueSpotTrailing =
    "Placing trailing stop orders is not enabled on spot trading yet.";
constexpr std::string_view kVenueSpotNoMargin = "Spot not supported";

std::string spotRefusal(std::string_view what, const std::string& symbol,
                        std::string_view venueAnswer)
{
  return std::string{what} + " is not available on the spot pair " + symbol +
         " (the venue answers \"" + std::string{venueAnswer} + "\")";
}

// The most a builder may charge on one order, in tenths of a basis point of
// its notional: 0.1% on a perp, 1% on a spot pair.
constexpr int kBuilderFeeCapPerp = 100;
constexpr int kBuilderFeeCapSpot = 1000;

std::string builderFeeRefusal(const std::optional<hl::action::Builder>& builder,
                              HyperliquidAssetClass assetClass)
{
  if (!builder)
  {
    return {};
  }
  const bool spot = assetClass == HyperliquidAssetClass::Spot;
  const int cap = spot ? kBuilderFeeCapSpot : kBuilderFeeCapPerp;
  if (builder->fee <= cap)
  {
    return {};
  }
  return "the builder fee of " + std::to_string(builder->fee) +
         " tenths of a basis point is above the venue's cap for a " + (spot ? "spot" : "perp") +
         " order, " + std::to_string(cap) + " (" + (spot ? "1%" : "0.1%") + ")";
}

struct WireBuild
{
  hl::action::OrderWire wire;
  std::string error;  // non-empty: the order has no valid HL wire, reject it
};

// The quantity checks every order shares: positive, on the registry entry's
// lot, and a whole number of the venue's size step.
const char* sizeRejection(const Order& order, const SymbolInfo& info, int szDecimals)
{
  if (order.quantity.raw() <= 0)
  {
    return "order size is not positive";
  }
  if (const char* offLot = venue_price::offLotReason(order, info))
  {
    return offLot;
  }
  if (order.quantity.raw() % hlSizeStepRaw(szDecimals) != 0)
  {
    return kRejectQuantityOffLot;
  }
  return nullptr;
}

WireBuild buildOrderWire(const Order& order, const SymbolInfo& info,
                         HyperliquidAssetClass assetClass, int asset, int szDecimals,
                         const std::string& cloid)
{
  WireBuild out;
  Price limitPx = order.price;
  const int maxDec = maxPriceDecimals(assetClass, szDecimals);

  if (assetClass == HyperliquidAssetClass::Spot)
  {
    if (isTriggerType(order.type))
    {
      out.error = spotRefusal("a trigger order", info.symbol, kVenueSpotTrigger);
      return out;
    }
    if (order.flags.reduceOnly != 0)
    {
      out.error = spotRefusal("reduce-only", info.symbol, kVenueSpotReduceOnly);
      return out;
    }
  }

  if (const char* bad = sizeRejection(order, info, szDecimals))
  {
    out.error = bad;
    return out;
  }

  if (isTriggerType(order.type))
  {
    if (order.triggerPrice.raw() <= 0)
    {
      out.error = "trigger order without a trigger price";
      return out;
    }
    const bool isMarket =
        order.type == OrderType::STOP_MARKET || order.type == OrderType::TAKE_PROFIT_MARKET;
    const bool isStop = order.type == OrderType::STOP_MARKET || order.type == OrderType::STOP_LIMIT;
    if (!onHlGrid(order.triggerPrice, maxDec))
    {
      out.error = kRejectTriggerOffTick;
      return out;
    }
    if (isMarket)
    {
      // Always derived from the trigger, never taken from order.price: a
      // caller that sets price = trigger for a stop-market (which the
      // backtester ignores) would otherwise send a stop with no room to fill.
      limitPx = snapToHlGrid(slippedPrice(order.triggerPrice, order.side, kTriggerMarketSlippage),
                             maxDec, order.side);
    }
    else if (order.price.raw() <= 0)
    {
      out.error = "conditional limit order without a limit price";
      return out;
    }
    else if (!onHlGrid(order.price, maxDec))
    {
      out.error = kRejectPriceOffTick;
      return out;
    }
    out.wire.type =
        hl::action::TriggerOrderType{isMarket, hl::wireDecimal(order.triggerPrice),
                                     isStop ? hl::action::Tpsl::Sl : hl::action::Tpsl::Tp};
  }
  else
  {
    auto tif = hlLimitTifOrReject(order);
    if (!tif)
    {
      out.error = "order type " + std::to_string(static_cast<int>(order.type)) +
                  " / time in force is not supported on Hyperliquid";
      return out;
    }
    if (order.price.raw() <= 0)
    {
      out.error = order.type == OrderType::MARKET
                      ? "market order without a price: Hyperliquid has no market primitive, "
                        "set order.price (marketPriceWithSlippage) for the IOC limit"
                      : "limit order without a price";
      return out;
    }
    if (order.type == OrderType::MARKET)
    {
      // The IOC limit of a market order bounds the fill; it is not a price
      // the order rests at, so it is moved onto the grid rather than refused.
      limitPx = snapToHlGrid(order.price, maxDec, order.side);
    }
    else if (!onHlGrid(order.price, maxDec))
    {
      out.error = kRejectPriceOffTick;
      return out;
    }
    out.wire.type = hl::action::LimitOrderType{*tif};
  }

  if (limitPx.raw() <= 0)
  {
    out.error = "order price rounds to zero";
    return out;
  }

  out.wire.asset = asset;
  out.wire.isBuy = order.side == Side::BUY;
  out.wire.price = hl::wireDecimal(limitPx);
  out.wire.size = hl::wireDecimal(order.quantity);
  out.wire.reduceOnly = order.flags.reduceOnly != 0;
  if (!cloid.empty())
  {
    out.wire.cloid = cloid;
  }
  return out;
}

const hl::action::Tif* limitTifOf(const hl::action::OrderWire& wire)
{
  const auto* limit = std::get_if<hl::action::LimitOrderType>(&wire.type);
  return limit ? &limit->tif : nullptr;
}

// The venue takes an order priority only when every order of the action is
// Ioc, or every order is an Alo that is not reduce-only.
template <typename Legs>
bool priorityAllowed(const Legs& legs)
{
  const bool allIoc = std::all_of(legs.begin(), legs.end(),
                                  [](const auto& leg)
                                  {
                                    const auto* tif = limitTifOf(leg.wire);
                                    return tif && *tif == hl::action::Tif::Ioc;
                                  });
  const bool allPlainAlo =
      std::all_of(legs.begin(), legs.end(),
                  [](const auto& leg)
                  {
                    const auto* tif = limitTifOf(leg.wire);
                    return tif && *tif == hl::action::Tif::Alo && !leg.wire.reduceOnly;
                  });
  return allIoc || allPlainAlo;
}

std::string_view groupingName(
    const std::variant<hl::action::Grouping, hl::action::OrderPriority>& g)
{
  if (const auto* grouping = std::get_if<hl::action::Grouping>(&g))
  {
    switch (*grouping)
    {
      case hl::action::Grouping::Na:
        return "na";
      case hl::action::Grouping::NormalTpsl:
        return "normalTpsl";
      case hl::action::Grouping::PositionTpsl:
        return "positionTpsl";
    }
  }
  return "priority";
}

// A retracement in basis points as the venue's percent string: 125 is
// "1.25%", 100 is "1%".
std::string percentOfBasisPoints(int32_t bps)
{
  std::string out = std::to_string(bps / 100);
  const int frac = bps % 100;
  if (frac != 0)
  {
    out += '.';
    out += static_cast<char>('0' + frac / 10);
    if (frac % 10 != 0)
    {
      out += static_cast<char>('0' + frac % 10);
    }
  }
  return out + "%";
}

// The first per-order error of an answer that carries statuses, for actions
// whose answer is otherwise read as a plain success.
std::optional<std::string> firstStatusError(std::string_view raw)
{
  auto statuses = hl::decodeExchangeResponse<hl::RawOrderStatuses>(raw);
  if (!statuses)
  {
    return std::nullopt;
  }
  for (const auto& json : statuses.value.statuses)
  {
    auto st = hl::parse<hl::OrderStatus>(json.text);
    if (st && st.value.error)
    {
      return *st.value.error;
    }
  }
  return std::nullopt;
}

// Neither setLeverage nor the other account actions carry an OrderId to
// report against; kNoOrderId only names that for the rate-limit gate.
constexpr OrderId kNoOrderId = 0;

constexpr std::string_view kExchangeSuffix = "/exchange";

bool endsWithExchange(const std::string& url)
{
  return url.size() > kExchangeSuffix.size() && std::string_view(url).ends_with(kExchangeSuffix);
}

std::string stripExchange(const std::string& url)
{
  return url.substr(0, url.size() - kExchangeSuffix.size());
}

// The API base an /exchange URL belongs to. Any other URL is taken as the
// base itself, and actions then go to <url>/exchange. The asset map is read
// from <base>/info: asset indices differ between the two networks, and an
// order signed with the other network's index goes to the wrong market.
std::string apiBaseOf(const std::string& restUrl)
{
  return endsWithExchange(restUrl) ? stripExchange(restUrl) : restUrl;
}

// The authority of a URL (host and port), lowercase.
std::string hostOf(std::string_view url)
{
  const size_t scheme = url.find("://");
  if (scheme != std::string_view::npos)
  {
    url.remove_prefix(scheme + 3);
  }
  url = url.substr(0, url.find_first_of("/?#"));
  std::string out{url};
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char c)
                 {
                   return static_cast<char>(std::tolower(c));
                 });
  return out;
}

bool isCancelStatus(std::string_view s)
{
  return s == "canceled" || s.ends_with("Canceled") || s == "scheduledCancel" ||
         s == "internalCancel";
}

bool isRejectStatus(std::string_view s) { return s == "rejected" || s.ends_with("Rejected"); }

// The dex an openOrders request names for a symbol: the builder dex's name,
// "" for the first perp dex and spot.
std::string dexOf(HyperliquidAssetClass assetClass, const std::string& symbol)
{
  return assetClass == HyperliquidAssetClass::BuilderPerp ? symbol.substr(0, symbol.find(':'))
                                                          : std::string{};
}

// The asset map has to be there before the first order is serialized. The
// constructor waits for it this long. A retry from the order path does not
// wait at all: it starts the request and refuses the action that found the
// map empty, and the response loads the map for the actions that follow.
constexpr auto kInitialMetaWait = std::chrono::milliseconds(15000);
constexpr auto kAssetRetryInterval = std::chrono::milliseconds(2000);

// The venue refuses a scheduled cancel less than this far ahead.
constexpr int64_t kMinScheduleCancelLeadMs = 5000;

constexpr int kTwapMinMinutes = 5;
constexpr int kTwapMaxMinutes = 1440;

// updateIsolatedMargin counts in 1e-6 USDC.
constexpr int64_t kMicroUsdRaw = Volume::Scale / 1'000'000;
static_assert(Volume::Scale % 1'000'000 == 0);

}  // namespace

Price marketPriceWithSlippage(Price reference, Side side, double slippage)
{
  if (!(slippage >= 0.0 && slippage < 1.0))
  {
    return Price{};
  }
  return slippedPrice(reference, side, std::llround(slippage * static_cast<double>(kSlippageUnit)));
}

template <typename Policies>
HyperliquidOrderExecutorT<Policies>::HyperliquidOrderExecutorT(
    std::shared_ptr<hl::ExchangeClient> exchange, std::shared_ptr<hl::InfoClient> info,
    SymbolRegistry* registry, OrderTracker* orderTracker, std::shared_ptr<ILogger> logger,
    HyperliquidExecutorOptions options)
    : _registry(registry),
      _orderTracker(orderTracker),
      _logger(std::move(logger)),
      _exchange(std::move(exchange)),
      _info(std::move(info)),
      _lifeline(std::make_shared<Lifeline>())
{
  setUp(std::move(options), true);
}

template <typename Policies>
HyperliquidOrderExecutorT<Policies>::HyperliquidOrderExecutorT(LegacySetup setup,
                                                               SymbolRegistry* registry,
                                                               OrderTracker* orderTracker,
                                                               std::shared_ptr<ILogger> logger)
    : _registry(registry),
      _orderTracker(orderTracker),
      _logger(std::move(logger)),
      _exchange(std::make_shared<hl::ExchangeClient>(
          setup.transport, apiBaseOf(setup.restUrl),
          hl::makeDaemonSigner(std::move(setup.privateKeyHex)), setup.mainnet)),
      _info(std::make_shared<hl::InfoClient>(setup.transport, apiBaseOf(setup.restUrl))),
      _lifeline(std::make_shared<Lifeline>())
{
  if (!endsWithExchange(setup.restUrl))
  {
    _logger->warn("[HL] rest url " + setup.restUrl +
                  " does not end with /exchange; reading the asset map from " + _info->url() +
                  " and sending actions to " + _exchange->url());
  }
  HyperliquidExecutorOptions options;
  if (setup.vaultAddress && !setup.vaultAddress->empty())
  {
    options.vaultAddress = std::move(setup.vaultAddress);
  }
  if (!setup.accountAddress.empty())
  {
    options.accountAddress = std::move(setup.accountAddress);
  }
  options.rateLimit = std::move(setup.rateLimit);
  options.timeout = std::move(setup.timeout);
  setUp(std::move(options), false);
}

template <typename Policies>
HyperliquidOrderExecutorT<Policies>::HyperliquidOrderExecutorT(
    std::string url, std::string privateKey, SymbolRegistry* registry, OrderTracker* orderTracker,
    std::shared_ptr<ILogger> logger, std::string accountAddress,
    std::optional<std::string> vaultAddress, bool mainnet)
    : HyperliquidOrderExecutorT(
          LegacySetup{std::make_shared<CurlTransport>(), std::move(url), std::move(privateKey),
                      std::move(accountAddress), std::move(vaultAddress), mainnet, std::nullopt,
                      std::nullopt},
          registry, orderTracker, std::move(logger))
{
}

template <typename Policies>
HyperliquidOrderExecutorT<Policies>::HyperliquidOrderExecutorT(
    std::unique_ptr<ITransport> transport, std::string url, std::string privateKey,
    SymbolRegistry* registry, OrderTracker* orderTracker, std::shared_ptr<ILogger> logger,
    std::string accountAddress, std::optional<std::string> vaultAddress, bool mainnet)
    : HyperliquidOrderExecutorT(
          LegacySetup{std::shared_ptr<ITransport>(std::move(transport)), std::move(url),
                      std::move(privateKey), std::move(accountAddress), std::move(vaultAddress),
                      mainnet, std::nullopt, std::nullopt},
          registry, orderTracker, std::move(logger))
{
}

template <typename Policies>
template <typename P, typename>
HyperliquidOrderExecutorT<Policies>::HyperliquidOrderExecutorT(
    std::string url, std::string privateKey, SymbolRegistry* registry, OrderTracker* orderTracker,
    std::shared_ptr<ILogger> logger, std::string accountAddress,
    std::optional<std::string> vaultAddress, bool mainnet, RateLimitConfig rateLimitConfig)
    : HyperliquidOrderExecutorT(
          LegacySetup{std::make_shared<CurlTransport>(), std::move(url), std::move(privateKey),
                      std::move(accountAddress), std::move(vaultAddress), mainnet,
                      std::move(rateLimitConfig), std::nullopt},
          registry, orderTracker, std::move(logger))
{
}

template <typename Policies>
template <typename P, typename>
HyperliquidOrderExecutorT<Policies>::HyperliquidOrderExecutorT(
    std::string url, std::string privateKey, SymbolRegistry* registry, OrderTracker* orderTracker,
    std::shared_ptr<ILogger> logger, std::string accountAddress,
    std::optional<std::string> vaultAddress, bool mainnet, OrderTimeoutConfig timeoutConfig)
    : HyperliquidOrderExecutorT(
          LegacySetup{std::make_shared<CurlTransport>(), std::move(url), std::move(privateKey),
                      std::move(accountAddress), std::move(vaultAddress), mainnet, std::nullopt,
                      std::move(timeoutConfig)},
          registry, orderTracker, std::move(logger))
{
}

template <typename Policies>
template <typename P, typename>
HyperliquidOrderExecutorT<Policies>::HyperliquidOrderExecutorT(
    std::string url, std::string privateKey, SymbolRegistry* registry, OrderTracker* orderTracker,
    std::shared_ptr<ILogger> logger, std::string accountAddress,
    std::optional<std::string> vaultAddress, bool mainnet, RateLimitConfig rateLimitConfig,
    OrderTimeoutConfig timeoutConfig)
    : HyperliquidOrderExecutorT(
          LegacySetup{std::make_shared<CurlTransport>(), std::move(url), std::move(privateKey),
                      std::move(accountAddress), std::move(vaultAddress), mainnet,
                      std::move(rateLimitConfig), std::move(timeoutConfig)},
          registry, orderTracker, std::move(logger))
{
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::setUp(HyperliquidExecutorOptions options,
                                                bool defaultPolicies)
{
  _ledger = options.ledger ? std::move(options.ledger) : std::make_shared<HyperliquidOrderLedger>();

  if (options.rateLimit)
  {
    _policies.rateLimit.init(std::move(*options.rateLimit));
  }
  else if (defaultPolicies)
  {
    _policies.rateLimit.init(RateLimitConfig{});
  }
  if (options.timeout || defaultPolicies)
  {
    _policies.timeout.init(options.timeout ? std::move(*options.timeout) : OrderTimeoutConfig{});
    _policies.timeout.start();
  }
  options.rateLimit.reset();
  options.timeout.reset();
  _options = std::move(options);

  _setupError = clientMismatch();
  if (!_setupError.empty())
  {
    _logger->error("[HL] " + _setupError + "; the executor refuses every call");
    std::lock_guard lock(_assetMutex);
    for (auto& st : _assetClasses)
    {
      st.lastError = _setupError;
    }
    return;
  }
  loadAssetIds();
}

template <typename Policies>
std::string HyperliquidOrderExecutorT<Policies>::clientMismatch() const
{
  if (!_exchange || !_info)
  {
    return {};
  }
  const std::string exchangeHost = hostOf(_exchange->url());
  const std::string infoHost = hostOf(_info->url());
  if (exchangeHost != infoHost)
  {
    return "the exchange client sends to " + exchangeHost + " but the info client reads " +
           infoHost + ": the asset numbering it reads need not be the one the venue applies";
  }
  const bool mainnetHost = infoHost == hostOf(hl::kMainnetApiUrl);
  const bool testnetHost = infoHost == hostOf(hl::kTestnetApiUrl);
  if (_exchange->isMainnet() && testnetHost)
  {
    return "the exchange client signs for mainnet but its clients are on the testnet host " +
           infoHost;
  }
  if (!_exchange->isMainnet() && mainnetHost)
  {
    return "the exchange client signs for the testnet but its clients are on the mainnet host " +
           infoHost;
  }
  return {};
}

template <typename Policies>
std::string HyperliquidOrderExecutorT<Policies>::queryUser() const
{
  if (_options.vaultAddress && !_options.vaultAddress->empty())
  {
    return *_options.vaultAddress;
  }
  return _options.accountAddress.value_or(std::string{});
}

template <typename Policies>
HyperliquidOrderExecutorT<Policies>::~HyperliquidOrderExecutorT()
{
  // Deferred requests post through the clients, so the sender thread stops
  // first. Closing the lifeline waits out answers handled on other threads
  // and turns later ones into no-ops; an answer on this thread checks the
  // lifeline after the caller's callback returns (callUser).
  _policies.rateLimit.stop();
  if (!_lifeline->close())
  {
    _exchange.reset();
    _info.reset();
    return;
  }
  // This thread may be the transport's own, and these may be the last
  // references to the transport: its destructor would join this thread.
  try
  {
    makeThread(
        "hl-executor-release",
        [life = _lifeline, exchange = std::move(_exchange), info = std::move(_info)]() mutable
        {
          life->awaitIdle();
          exchange.reset();
          info.reset();
        })
        .detach();
  }
  catch (const std::system_error&)
  {
    // No thread to release them on: keeping the clients alive for good is a
    // leak, releasing them here could be a self-join.
    new std::pair<std::shared_ptr<hl::ExchangeClient>, std::shared_ptr<hl::InfoClient>>(
        std::move(_exchange), std::move(_info));
  }
}

namespace
{

constexpr std::array<HyperliquidAssetClass, 3> kAllAssetClasses{
    HyperliquidAssetClass::Perp, HyperliquidAssetClass::BuilderPerp, HyperliquidAssetClass::Spot};

size_t classIndex(HyperliquidAssetClass c) { return static_cast<size_t>(c); }

const char* className(HyperliquidAssetClass c)
{
  switch (c)
  {
    case HyperliquidAssetClass::Perp:
      return "perp";
    case HyperliquidAssetClass::BuilderPerp:
      return "builder-dex perp";
    case HyperliquidAssetClass::Spot:
      return "spot";
  }
  return "?";
}

// The class an engine symbol names by its spelling (see HyperliquidAssetClass),
// or nothing with the reason in why.
std::optional<HyperliquidAssetClass> classOfSymbol(std::string_view symbol, std::string& why)
{
  if (symbol.starts_with("#"))
  {
    why = std::string{symbol} + " is an outcome side, which this executor does not trade";
    return std::nullopt;
  }
  if (symbol.starts_with("@") || symbol.find('/') != std::string_view::npos)
  {
    return HyperliquidAssetClass::Spot;
  }
  if (symbol.find(':') != std::string_view::npos)
  {
    return HyperliquidAssetClass::BuilderPerp;
  }
  return HyperliquidAssetClass::Perp;
}

// The readers below fill a class's map (State::assets, and State::ambiguous
// for spot) and return why the answer gives no map, empty when it does.

// A perp's entry in the map. marginMode "noCross" allows isolated margin
// only, "strictIsolated" also forbids removing margin from an open position,
// and the deprecated onlyIsolated means one of the two.
template <typename Asset>
Asset perpAsset(const hl::MetaCoin& coin, int asset)
{
  Asset out;
  out.asset = asset;
  out.szDecimals = coin.szDecimals.value_or(-1);
  out.delisted = coin.isDelisted.value_or(false);
  if (coin.marginMode == "noCross" || coin.marginMode == "strictIsolated")
  {
    out.isolatedOnly = "marginMode \"" + *coin.marginMode + "\"";
    out.strictIsolated = coin.marginMode == "strictIsolated";
  }
  else if (coin.onlyIsolated.value_or(false))
  {
    out.isolatedOnly = "onlyIsolated";
  }
  return out;
}

template <typename State>
std::string readPerpMeta(std::string_view text, State& out)
{
  auto meta = hl::parse<hl::MetaUniverse>(text);
  if (!meta)
  {
    return "meta: not readable (" + meta.error + ")";
  }
  for (size_t idx = 0; idx < meta.value.universe.size(); ++idx)
  {
    const auto& coin = meta.value.universe[idx];
    if (coin.name)
    {
      out.assets[*coin.name] = perpAsset<typename decltype(out.assets)::mapped_type>(
          coin, hl::perpAssetId(static_cast<int>(idx)));
    }
  }
  return out.assets.empty() ? "meta: listed no coins" : "";
}

// Dex i of perpDexs is entry i of allPerpMetas. The two are separate answers,
// so a dex is taken only when every coin of its entry carries the name
// perpDexs gives it: an entry under the wrong index would send orders to
// another dex's market. Dexes left out are described in `skipped`.
template <typename State>
std::string readBuilderDexes(std::string_view dexsText, std::string_view metasText, State& out,
                             std::string& skipped)
{
  auto dexs = hl::parse<std::vector<std::optional<hl::DexName>>>(dexsText);
  if (!dexs)
  {
    return "perpDexs: not readable (" + dexs.error + ")";
  }
  auto metas = hl::parse<std::vector<hl::MetaUniverse>>(metasText);
  if (!metas)
  {
    return "allPerpMetas: not readable (" + metas.error + ")";
  }
  auto skip = [&](const std::string& what)
  {
    skipped += (skipped.empty() ? "" : "; ") + what;
  };
  if (dexs.value.size() != metas.value.size())
  {
    skip("perpDexs lists " + std::to_string(dexs.value.size()) + " dexes, allPerpMetas " +
         std::to_string(metas.value.size()));
  }
  constexpr size_t kAssetsPerDex = 10000;
  const size_t count = std::min(dexs.value.size(), metas.value.size());
  for (size_t i = 1; i < count; ++i)
  {
    const auto& universe = metas.value[i].universe;
    const auto& dex = dexs.value[i];
    if (!dex || !dex->name || dex->name->empty())
    {
      if (!universe.empty())
      {
        skip("dex " + std::to_string(i) + " has no name in perpDexs");
      }
      continue;
    }
    if (universe.size() > kAssetsPerDex)
    {
      skip("dex " + *dex->name + " lists more than 10000 coins");
      continue;
    }
    const std::string prefix = *dex->name + ":";
    const auto stray = std::find_if(universe.begin(), universe.end(),
                                    [&](const hl::MetaCoin& c)
                                    {
                                      return c.name && !c.name->starts_with(prefix);
                                    });
    if (stray != universe.end())
    {
      skip("dex " + std::to_string(i) + " is " + *dex->name +
           " in perpDexs but allPerpMetas lists " + *stray->name + " there");
      continue;
    }
    for (size_t j = 0; j < universe.size(); ++j)
    {
      if (universe[j].name)
      {
        out.assets[*universe[j].name] = perpAsset<typename decltype(out.assets)::mapped_type>(
            universe[j], hl::builderPerpAssetId(static_cast<int>(i), static_cast<int>(j)));
      }
    }
  }
  return out.assets.empty() ? "perpDexs/allPerpMetas: listed no builder-deployed perp" : "";
}

// Each pair under its coin, and under BASE/QUOTE in token names when that
// spelling is not a coin itself and names this pair only.
template <typename State>
std::string readSpotMeta(std::string_view text, State& out)
{
  auto meta = hl::parse<hl::SpotUniverse>(text);
  if (!meta)
  {
    return "spotMeta: not readable (" + meta.error + ")";
  }
  std::unordered_map<int, const hl::SpotTokenRef*> tokens;
  for (const auto& t : meta.value.tokens)
  {
    if (t.index)
    {
      tokens[*t.index] = &t;
    }
  }
  auto token = [&](int index) -> const hl::SpotTokenRef*
  {
    auto it = tokens.find(index);
    return it == tokens.end() ? nullptr : it->second;
  };

  std::unordered_map<std::string, std::vector<std::string>> spellings;
  for (const auto& pair : meta.value.universe)
  {
    if (!pair.name || !pair.index)
    {
      continue;
    }
    const auto* base = pair.tokens ? token(pair.tokens->first) : nullptr;
    const auto* quote = pair.tokens ? token(pair.tokens->second) : nullptr;
    auto& asset = out.assets[*pair.name];
    asset.asset = hl::spotAssetId(*pair.index);
    asset.szDecimals = base ? base->szDecimals.value_or(-1) : -1;
    if (base && quote && base->name && quote->name)
    {
      spellings[*base->name + "/" + *quote->name].push_back(*pair.name);
    }
  }
  for (const auto& [spelling, coins] : spellings)
  {
    const bool isCoin = std::find(coins.begin(), coins.end(), spelling) != coins.end() ||
                        out.assets.contains(spelling);
    if (isCoin)
    {
      continue;
    }
    if (coins.size() == 1)
    {
      out.assets[spelling] = out.assets.at(coins.front());
      continue;
    }
    std::string list;
    for (const auto& c : coins)
    {
      list += (list.empty() ? "" : ", ") + c;
    }
    out.ambiguous[spelling] = list;
  }
  return out.assets.empty() ? "spotMeta: listed no pairs" : "";
}

}  // namespace

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::loadAssetIds()
{
  std::vector<HyperliquidAssetClass> classes;
  for (auto c : kAllAssetClasses)
  {
    if (_options.assetClasses.has(c))
    {
      classes.push_back(c);
    }
  }
  fetchAssetClasses(classes, kInitialMetaWait);
}

template <typename Policies>
bool HyperliquidOrderExecutorT<Policies>::assetsLoaded() const
{
  std::lock_guard lock(_assetMutex);
  for (auto c : kAllAssetClasses)
  {
    if (_options.assetClasses.has(c) && !_assetClasses[classIndex(c)].loaded)
    {
      return false;
    }
  }
  return true;
}

template <typename Policies>
bool HyperliquidOrderExecutorT<Policies>::assetsLoaded(HyperliquidAssetClass assetClass) const
{
  std::lock_guard lock(_assetMutex);
  return _options.assetClasses.has(assetClass) && _assetClasses[classIndex(assetClass)].loaded;
}

template <typename Policies>
std::string HyperliquidOrderExecutorT<Policies>::assetLoadError(
    HyperliquidAssetClass assetClass) const
{
  if (!_options.assetClasses.has(assetClass))
  {
    return "not enabled";
  }
  std::lock_guard lock(_assetMutex);
  const auto& st = _assetClasses[classIndex(assetClass)];
  return st.loaded ? std::string{} : st.lastError;
}

template <typename Policies>
bool HyperliquidOrderExecutorT<Policies>::ensureAssetClass(HyperliquidAssetClass assetClass)
{
  {
    std::lock_guard lock(_assetMutex);
    auto& st = _assetClasses[classIndex(assetClass)];
    if (st.loaded)
    {
      return true;
    }
    // Checked and claimed under one lock, so threads that all find the map
    // empty send one request between them, not one each.
    const auto now = std::chrono::steady_clock::now();
    if (st.attempted && now - st.lastAttempt < kAssetRetryInterval)
    {
      return false;
    }
    st.attempted = true;
    st.lastAttempt = now;
  }
  fetchAssetClasses({assetClass}, std::nullopt);
  return assetsLoaded(assetClass);
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::setClassLoaded(HyperliquidAssetClass assetClass,
                                                         AssetClassState loaded)
{
  const size_t count = loaded.assets.size();
  {
    std::lock_guard lock(_assetMutex);
    auto& st = _assetClasses[classIndex(assetClass)];
    st.assets = std::move(loaded.assets);
    st.ambiguous = std::move(loaded.ambiguous);
    st.loaded = true;
    st.lastError.clear();
  }
  _logger->info("[HL] asset map " + std::string{className(assetClass)} + " " +
                std::to_string(count));
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::setClassFailed(HyperliquidAssetClass assetClass,
                                                         const std::string& error)
{
  {
    std::lock_guard lock(_assetMutex);
    _assetClasses[classIndex(assetClass)].lastError = error;
  }
  _logger->error("[HL] " + std::string{className(assetClass)} + " asset map not loaded (" + error +
                 "), will retry");
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::fetchAssetClasses(
    const std::vector<HyperliquidAssetClass>& classes,
    std::optional<std::chrono::milliseconds> wait)
{
  if (classes.empty())
  {
    return;
  }
  if (!_info)
  {
    _logger->error("[HL] no info client; asset map not loaded");
    for (auto c : classes)
    {
      setClassFailed(c, "no info client");
    }
    return;
  }

  // The client answers on the transport's thread (or inline, for a fake),
  // hence the shared state and the bound: a venue that never answers must not
  // hold the caller for longer than `wait`, and without a `wait` the caller is
  // not held at all. An answer that arrives after the wait still loads its
  // class's map.
  struct Pending
  {
    std::mutex mutex;
    std::condition_variable cv;
    size_t left{0};

    void done()
    {
      {
        std::lock_guard<std::mutex> lock(mutex);
        --left;
      }
      cv.notify_all();
    }
  };
  auto pending = std::make_shared<Pending>();
  pending->left = classes.size();

  auto install = [this](HyperliquidAssetClass c, AssetClassState state, const std::string& error)
  {
    if (error.empty())
    {
      setClassLoaded(c, std::move(state));
    }
    else
    {
      setClassFailed(c, error);
    }
  };

  for (auto c : classes)
  {
    switch (c)
    {
      case HyperliquidAssetClass::Perp:
        _info->sendRaw(hl::info::Meta{}.body(),
                       guarded(_lifeline,
                               [install, pending](hl::Result<std::string> raw)
                               {
                                 AssetClassState state;
                                 std::string error =
                                     raw ? readPerpMeta(raw.value, state) : "meta: " + raw.error;
                                 install(HyperliquidAssetClass::Perp, std::move(state), error);
                                 pending->done();
                               }));
        break;
      case HyperliquidAssetClass::Spot:
        _info->sendRaw(hl::info::SpotMeta{}.body(),
                       guarded(_lifeline,
                               [install, pending](hl::Result<std::string> raw)
                               {
                                 AssetClassState state;
                                 std::string error = raw ? readSpotMeta(raw.value, state)
                                                         : "spotMeta: " + raw.error;
                                 install(HyperliquidAssetClass::Spot, std::move(state), error);
                                 pending->done();
                               }));
        break;
      case HyperliquidAssetClass::BuilderPerp:
      {
        // Two answers make one map: whichever arrives second reads both.
        struct Pair
        {
          std::mutex mutex;
          std::optional<hl::Result<std::string>> dexs;
          std::optional<hl::Result<std::string>> metas;
        };
        auto both = std::make_shared<Pair>();
        auto arrive = [this, install, pending, both](bool isDexs, hl::Result<std::string> raw)
        {
          hl::Result<std::string> dexs;
          hl::Result<std::string> metas;
          {
            std::lock_guard lock(both->mutex);
            (isDexs ? both->dexs : both->metas) = std::move(raw);
            if (!both->dexs || !both->metas)
            {
              return;
            }
            dexs = std::move(*both->dexs);
            metas = std::move(*both->metas);
          }
          AssetClassState state;
          std::string error;
          std::string skipped;
          if (!dexs)
          {
            error = "perpDexs: " + dexs.error;
          }
          if (!metas)
          {
            error += (error.empty() ? "" : "; ") + ("allPerpMetas: " + metas.error);
          }
          if (error.empty())
          {
            error = readBuilderDexes(dexs.value, metas.value, state, skipped);
          }
          if (!skipped.empty())
          {
            _logger->warn("[HL] builder-dex perps left out: " + skipped);
          }
          install(HyperliquidAssetClass::BuilderPerp, std::move(state), error);
          pending->done();
        };
        _info->sendRaw(hl::info::PerpDexs{}.body(),
                       guarded(_lifeline,
                               [arrive](hl::Result<std::string> raw) mutable
                               {
                                 arrive(true, std::move(raw));
                               }));
        _info->sendRaw(hl::info::AllPerpMetas{}.body(),
                       guarded(_lifeline,
                               [arrive](hl::Result<std::string> raw) mutable
                               {
                                 arrive(false, std::move(raw));
                               }));
        break;
      }
    }
  }

  if (!wait)
  {
    return;
  }
  std::unique_lock<std::mutex> lock(pending->mutex);
  if (!pending->cv.wait_for(lock, *wait,
                            [&pending]
                            {
                              return pending->left == 0;
                            }))
  {
    _logger->error("[HL] asset metadata did not answer in time; will retry the classes missing");
  }
}

template <typename Policies>
typename HyperliquidOrderExecutorT<Policies>::AssetRef
HyperliquidOrderExecutorT<Policies>::resolveAsset(SymbolId symbol)
{
  AssetRef ref;
  auto info = _registry->getSymbolInfo(symbol);
  if (!_setupError.empty())
  {
    if (info)
    {
      ref.info = *info;
    }
    ref.error = _setupError;
    return ref;
  }
  if (!info)
  {
    ref.error = "unknown symbol id";
    return ref;
  }
  ref.info = *info;
  const std::string& name = info->symbol;
  std::string why;
  const auto assetClass = classOfSymbol(name, why);
  if (!assetClass)
  {
    ref.error = why;
    return ref;
  }
  ref.assetClass = *assetClass;
  const std::string cls = className(*assetClass);
  if (!_options.assetClasses.has(*assetClass))
  {
    ref.error = name + " is a " + cls +
                " symbol and that class is not enabled (HyperliquidExecutorOptions::assetClasses)";
    return ref;
  }
  if (!ensureAssetClass(*assetClass))
  {
    std::lock_guard lock(_assetMutex);
    ref.error = cls + " asset map not loaded (" + _assetClasses[classIndex(*assetClass)].lastError +
                "); no asset index for " + name;
    return ref;
  }
  std::lock_guard lock(_assetMutex);
  const auto& st = _assetClasses[classIndex(*assetClass)];
  if (auto it = st.assets.find(name); it != st.assets.end())
  {
    ref.asset = it->second.asset;
    ref.szDecimals = it->second.szDecimals;
    ref.delisted = it->second.delisted;
    ref.isolatedOnly = it->second.isolatedOnly;
    ref.strictIsolated = it->second.strictIsolated;
    return ref;
  }
  if (auto it = st.ambiguous.find(name); it != st.ambiguous.end())
  {
    ref.error =
        name + " names more than one spot pair (" + it->second + "); name the pair by its coin";
    return ref;
  }
  ref.error = "the " + cls + " asset map does not list " + name;
  return ref;
}

template <typename Policies>
std::string HyperliquidOrderExecutorT<Policies>::orderRefusal(const AssetRef& ref,
                                                              bool carriesBuilder) const
{
  if (ref.delisted)
  {
    return ref.info.symbol + " is delisted (isDelisted in its meta entry); no order is sent on it";
  }
  return carriesBuilder ? builderFeeRefusal(_options.builder, ref.assetClass) : std::string{};
}

template <typename Policies>
template <typename F, typename... Args>
bool HyperliquidOrderExecutorT<Policies>::callUser(const F& f, Args&&... args)
{
  // Taken before the call: the executor may be gone after it.
  const std::shared_ptr<Lifeline> life = _lifeline;
  if (f)
  {
    f(std::forward<Args>(args)...);
  }
  return life->isOpen();
}

template <typename Policies>
hl::SendOptions HyperliquidOrderExecutorT<Policies>::sendOptions() const
{
  hl::SendOptions o;
  if (_options.vaultAddress && !_options.vaultAddress->empty())
  {
    o.vaultAddress = *_options.vaultAddress;
  }
  if (_options.expiresAfter)
  {
    o.expiresAfterMs = wallClockMs() + static_cast<uint64_t>(_options.expiresAfter->count());
  }
  return o;
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::post(
    std::string body, std::function<void(hl::Result<std::string>)> onAnswer)
{
  _exchange->post(std::move(body), guarded(_lifeline, std::move(onAnswer)));
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::postOrder(
    std::string body, std::function<void(hl::Result<std::string>, bool sent)> onAnswer)
{
  // An answer on another thread, or on this one after post() returned, is
  // the transport's report of a request it sent, unless it says otherwise.
  auto returned = std::make_shared<std::atomic<bool>>(false);
  const std::thread::id caller = std::this_thread::get_id();
  _exchange->post(
      std::move(body),
      guarded(_lifeline,
              [returned, caller, onAnswer = std::move(onAnswer)](hl::Result<std::string> raw)
              {
                const bool sent = (returned->load() || std::this_thread::get_id() != caller) &&
                                  !requestNotSent(raw.error);
                onAnswer(std::move(raw), sent);
              }));
  returned->store(true);
}

template <typename Policies>
template <typename R>
void HyperliquidOrderExecutorT<Policies>::pollVenue(
    R request, std::function<bool(const hl::Result<typename R::Response>&)> settle,
    std::function<void(const std::string& lastFailure)> giveUp)
{
  pollVenueWith<typename R::Response>(
      [request = std::move(request)](hl::InfoClient& info)
      {
        return info.call(request);
      },
      std::move(settle), std::move(giveUp));
}

template <typename Policies>
template <typename T>
void HyperliquidOrderExecutorT<Policies>::pollVenueWith(
    std::function<hl::Result<T>(hl::InfoClient&)> ask,
    std::function<bool(const hl::Result<T>&)> settle,
    std::function<void(const std::string& lastFailure)> giveUp)
{
  if (!_info)
  {
    giveUp("no info client");
    return;
  }
  // The thread holds the info client itself and enters the lifeline only to
  // act on an answer, so destruction never waits for a request in flight.
  auto run = [life = _lifeline, info = _info, schedule = _options.venueQueryBackoff,
              ask = std::move(ask), settle = std::move(settle), giveUp = std::move(giveUp)]
  {
    std::string last = "no attempt was made";
    for (const auto wait : schedule)
    {
      if (!life->sleepFor(wait))
      {
        return;
      }
      const auto answer = ask(*info);
      if (!life->enter())
      {
        return;
      }
      LifelineLease lease{life.get()};
      if (settle(answer))
      {
        return;
      }
      last = answer ? std::string{"the answer did not settle it"} : answer.error;
    }
    if (!life->enter())
    {
      return;
    }
    LifelineLease lease{life.get()};
    giveUp(last);
  };
  try
  {
    makeThread("hl-venue-query", std::move(run)).detach();
  }
  catch (const std::system_error& e)
  {
    _logger->error(std::string{"[HL] no thread to ask the venue on: "} + e.what());
  }
}

template <typename Policies>
template <typename A>
void HyperliquidOrderExecutorT<Policies>::sendForResult(const A& action, const std::string& what,
                                                        ResultCallback onResult)
{
  auto fail = [&](const std::string& reason)
  {
    LRVX_LOG_ERROR("[HL] " << what << ": " << reason);
    std::ignore = callUser(onResult, false, reason);
  };

  auto body = _exchange->signedBody(action, sendOptions());
  if (!body)
  {
    fail(body.error);
    return;
  }
  _logger->info("[HL] " + what + " action=" + action.json(hl::ActionContext{}));

  post(std::move(body.value),
       [this, what, onResult](hl::Result<std::string> raw)
       {
         std::string reason;
         if (!raw)
         {
           reason = transportError(raw.error);
         }
         else if (auto r = hl::decodeExchangeResponse<typename A::Response>(raw.value); !r)
         {
           reason = r.error;
         }
         if (reason.empty())
         {
           _logger->info("[HL] " + what + " accepted");
         }
         else
         {
           _logger->error("[HL] " + what + " failed: " + reason);
         }
         if (!callUser(onResult, reason.empty(), reason))
         {
           return;
         }
       });
}

template <typename Policies>
bool HyperliquidOrderExecutorT<Policies>::mayPublish(OrderId key, OrderEventStatus status)
{
  return _ledger->claimStatus(key, status) || !_ledger->knows(key);
}

template <typename Policies>
HyperliquidOrderLedger::Turn HyperliquidOrderExecutorT<Policies>::takeTurn(OrderId key)
{
  HyperliquidOrderLedger::Turn turn = _ledger->turn(key);
  if (!turn.held())
  {
    _logger->warn("[HL] order " + std::to_string(_ledger->idOf(key)) +
                  ": the user stream held the order's publishing turn past the ledger's wait; "
                  "its events go out without it and may reach the bus out of order");
  }
  return turn;
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::publishRejection(const Order& order,
                                                           const std::string& reason)
{
  LRVX_LOG_ERROR("[HL] " << reason << " (orderId=" << order.id << ")");
  if (!_orderBus)
  {
    return;
  }
  OrderEvent ev;
  ev.status = OrderEventStatus::REJECTED;
  ev.order = order;
  ev.rejectReason = reason;
  ev.publishNs = nowMonoNanos();
  _orderBus->publish(std::move(ev));
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::publishRegisteredRejection(
    const HyperliquidLedgerOrder& order, const std::string& reason)
{
  const auto turn = takeTurn(order.key);
  const bool first = _ledger->claimStatus(order.key, OrderEventStatus::REJECTED);
  // Before the event: whoever hears it may send another order under this id.
  complete(order.key);
  if (!first)
  {
    LRVX_LOG_WARN("[HL] " << reason << " (orderId=" << order.id
                          << "): not published, the order's end was reported already");
    return;
  }
  publishRejection(order, reason);
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::endRejected(const HyperliquidLedgerOrder& order,
                                                      const std::string& cloid,
                                                      const std::string& reason)
{
  const auto turn = takeTurn(order.key);
  if (idReused(order.key, cloid))
  {
    return;
  }
  _ledger->trackRejected(*_orderTracker, order.key, reason);
  publishRegisteredRejection(order, reason);
}

template <typename Policies>
bool HyperliquidOrderExecutorT<Policies>::idReused(OrderId key, const std::string& cloid,
                                                   std::optional<uint64_t> oid) const
{
  bool reused = false;
  if (!cloid.empty())
  {
    reused = _ledger->reused(key, cloid);
  }
  else if (oid && _ledger->knows(key))
  {
    const auto owner = _ledger->findByOid(*oid);
    reused = !owner || owner->key != key;
  }
  if (reused)
  {
    _logger->info("[HL] a late answer about order " + std::to_string(_ledger->idOf(key)) +
                  " (cloid " + cloid +
                  ") is dropped: that order was rejected, and its id names "
                  "another one by now");
  }
  return reused;
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::publishCancelRejected(const HyperliquidLedgerOrder& order,
                                                                const std::string& reason)
{
  LRVX_LOG_ERROR("[HL] cancel rejected: " << reason << " (orderId=" << order.id << ")");
  const auto turn = takeTurn(order.key);
  if (!_orderBus || _ledger->terminalStatus(order.key))
  {
    return;
  }
  OrderEvent ev;
  ev.status = OrderEventStatus::REJECTED;
  ev.order = order;
  ev.rejectReason = "cancel rejected: " + reason;
  ev.publishNs = nowMonoNanos();
  _orderBus->publish(std::move(ev));
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::publishReplaceRejected(
    const HyperliquidLedgerOrder& order, const Order& newOrder, const std::string& reason)
{
  LRVX_LOG_ERROR("[HL] replace rejected: " << reason << " (orderId=" << order.id << ")");
  const auto turn = takeTurn(order.key);
  if (!_orderBus)
  {
    return;
  }
  OrderEvent ev;
  ev.status = OrderEventStatus::REPLACE_REJECTED;
  ev.order = order;
  ev.newOrder = newOrder;
  ev.rejectReason = reason;
  ev.publishNs = nowMonoNanos();
  _orderBus->publish(std::move(ev));
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::publishReplaced(const Order& order, const Order& newOrder)
{
  if (!_orderBus)
  {
    return;
  }
  OrderEvent ev;
  ev.status = OrderEventStatus::REPLACED;
  ev.order = order;
  ev.newOrder = newOrder;
  ev.publishNs = nowMonoNanos();
  _orderBus->publish(std::move(ev));
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::publishDueReplaced(const HyperliquidLedgerOrder& old)
{
  std::optional<HyperliquidOrderLedger::Replace> replace = _ledger->takeReplace(old.key);
  if (!replace)
  {
    return;
  }
  _ledger->trackReplacement(*_orderTracker, old.id, replace->newOrder.key);
  if (replace->submitted && _orderBus)
  {
    OrderEvent ev;
    ev.status = OrderEventStatus::SUBMITTED;
    ev.order = replace->order;
    ev.publishNs = nowMonoNanos();
    _orderBus->publish(std::move(ev));
  }
  publishReplaced(replace->order, replace->newOrder);
}

// A client-side rate-limit refusal never reached the venue; this event is
// its only trace. Deliberately does not touch
// OrderTracker -- unlike publishRejection there was no submission attempt to
// mark rejected. Same shape as the Bitget executor's.
template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::publishRateLimited(const HyperliquidLedgerOrder& order,
                                                             bool live)
{
  LRVX_LOG_WARN("[HL] client-side rate limit refused orderId=" << order.id);
  const auto turn = live ? takeTurn(order.key) : HyperliquidOrderLedger::Turn{};
  if (!_orderBus || (live && !mayPublish(order.key, OrderEventStatus::REJECTED_RATE_LIMIT)))
  {
    return;
  }
  OrderEvent ev;
  ev.status = OrderEventStatus::REJECTED_RATE_LIMIT;
  ev.order = order;
  ev.rejectReason = "client-side rate limit";
  ev.publishNs = nowMonoNanos();
  _orderBus->publish(std::move(ev));
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::publishStatus(const HyperliquidLedgerOrder& order,
                                                        OrderEventStatus status,
                                                        const std::string& reason)
{
  const auto turn = takeTurn(order.key);
  if (!_orderBus || !mayPublish(order.key, status))
  {
    return;
  }
  OrderEvent ev;
  ev.status = status;
  ev.order = order;
  ev.rejectReason = reason;
  ev.publishNs = nowMonoNanos();
  _orderBus->publish(std::move(ev));
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::publishFill(const HyperliquidLedgerOrder& order,
                                                      Quantity fillQty, Price fillPrice,
                                                      Quantity cumulative, bool complete)
{
  if (!_orderBus)
  {
    return;
  }
  const auto turn = takeTurn(order.key);
  // A completing fill is FILLED unless another terminal status went out
  // first; then it still goes out, as PARTIALLY_FILLED.
  const bool filled = complete && mayPublish(order.key, OrderEventStatus::FILLED);
  OrderEvent ev;
  ev.status = filled ? OrderEventStatus::FILLED : OrderEventStatus::PARTIALLY_FILLED;
  ev.order = order;
  ev.order.filledQuantity = cumulative;
  ev.fillQty = fillQty;
  ev.fillPrice = fillPrice;
  ev.publishNs = nowMonoNanos();
  _orderBus->publish(std::move(ev));
}

// A fill the venue has not priced is never published as a fill: Price has no
// unset state, so a position tracker would book the cost basis at zero. The
// missing avgPx is logged as a malformed response; the quantity still goes
// out on the order, not as a position-moving fill.
template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::publishUnpricedFill(const HyperliquidLedgerOrder& order,
                                                              Quantity filled)
{
  _logger->error(
      "[HL] venue reported a fill with no usable avgPx; publishing the order state without a "
      "fill rather than booking a position at price 0");
  const auto turn = takeTurn(order.key);
  if (!_orderBus || !mayPublish(order.key, OrderEventStatus::ACCEPTED))
  {
    return;
  }
  OrderEvent held;
  held.status = OrderEventStatus::ACCEPTED;
  held.order = order;
  held.order.filledQuantity = filled;
  held.publishNs = nowMonoNanos();
  _orderBus->publish(std::move(held));
}

template <typename Policies>
std::optional<typename HyperliquidOrderExecutorT<Policies>::NamedOrder>
HyperliquidOrderExecutorT<Policies>::named(OrderId id) const
{
  const auto state = _orderTracker->get(id);
  if (!state)
  {
    return std::nullopt;
  }
  NamedOrder out;
  if (const auto known = _ledger->findById(id); known && known->key != id)
  {
    // A replacement that kept the id. The tracker may still hold the order it
    // replaced: a user stream without a tracker leaves that to the executor.
    out.order = *known;
    out.oid = _ledger->oidOf(known->key);
    out.cloid = _ledger->cloidOf(known->key);
  }
  else
  {
    out.order = HyperliquidLedgerOrder(state->localOrder);
    out.oid = parseOid(state->exchangeOrderId);
    if (!out.oid)
    {
      // Learnt since, from the user stream.
      out.oid = _ledger->oidOf(id);
    }
    out.cloid = state->clientOrderId;
  }
  out.replaced = state->status == OrderEventStatus::REPLACED || _ledger->replaced(out.order.key);
  return out;
}

template <typename Policies>
HyperliquidLedgerOrder HyperliquidOrderExecutorT<Policies>::namedNow(
    const HyperliquidLedgerOrder& order) const
{
  const auto now = _ledger->findByCloid(_ledger->cloidOf(order.key));
  return now && now->id == order.id && now->key != order.key ? *now : order;
}

template <typename Policies>
bool HyperliquidOrderExecutorT<Policies>::registerOrder(HyperliquidLedgerOrder& order,
                                                        const std::string& cloid,
                                                        std::string_view venueCloid)
{
  // A late answer about an earlier order under this id sees both or neither.
  const auto turn = takeTurn(order.key);
  // The user stream resolves fills through the ledger: an order it does not
  // know would have its fills reported as someone else's.
  const std::optional<OrderId> key = _ledger->registerOrder(cloid, order);
  if (!key)
  {
    publishRejection(order, "order id " + std::to_string(order.id) +
                                " is already registered in the order ledger");
    return false;
  }
  order.key = *key;
  if (!_orderTracker->onSubmitted(order, "", venueCloid))
  {
    publishRegisteredRejection(order, _orderTracker->exists(order.id)
                                          ? std::string(kRejectDuplicateOrderId)
                                          : "the order tracker is full of live orders: create it "
                                            "with a larger capacity");
    return false;
  }
  return true;
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::learnOwnOid(const HyperliquidLedgerOrder& order,
                                                      uint64_t oid)
{
  if (_ledger->bindOwnOid(order.key, oid) || !_ledger->findByOid(oid))
  {
    _ledger->trackOid(*_orderTracker, order.key, oid);
  }
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::submitOrder(const Order& order)
{
  _policies.rateLimit.gate(
      order.id,
      [this, order]
      {
        sendSubmitOrder(order);
      },
      [this, order]
      {
        publishRateLimited(HyperliquidLedgerOrder(order), false);
      });
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::sendSubmitOrder(const Order& order)
{
  if (order.type == OrderType::TRAILING_STOP)
  {
    sendTrailingStop(order);
    return;
  }
  const AssetRef ref = resolveAsset(order.symbol);
  if (!ref.error.empty())
  {
    publishRejection(order, ref.error);
    return;
  }
  if (auto why = orderRefusal(ref, true); !why.empty())
  {
    publishRejection(order, why);
    return;
  }
  OrderLeg leg{HyperliquidLedgerOrder(order), {}, genCloid128()};
  auto built =
      buildOrderWire(order, ref.info, ref.assetClass, ref.asset, ref.szDecimals, leg.cloid);
  if (!built.error.empty())
  {
    publishRejection(order, built.error);
    return;
  }
  leg.wire = std::move(built.wire);

  std::vector<OrderLeg> legs;
  legs.push_back(std::move(leg));
  sendOrderAction(std::move(legs), hl::action::Grouping::Na);
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::submitOrders(std::span<const Order> orders)
{
  if (orders.empty())
  {
    return;
  }
  std::vector<Order> batch(orders.begin(), orders.end());
  const OrderId gateId = batch.front().id;
  _policies.rateLimit.gate(
      gateId,
      [this, batch]
      {
        sendSubmitOrders(batch);
      },
      [this, batch]
      {
        for (const auto& order : batch)
        {
          publishRateLimited(HyperliquidLedgerOrder(order), false);
        }
      });
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::sendSubmitOrders(const std::vector<Order>& orders)
{
  std::vector<OrderLeg> legs;
  for (const auto& order : orders)
  {
    if (restsUntriggered(order.type))
    {
      publishRejection(order,
                       "a trigger or trailing-stop order cannot be sent in a batch; submit it "
                       "alone");
      continue;
    }
    const AssetRef ref = resolveAsset(order.symbol);
    if (!ref.error.empty())
    {
      publishRejection(order, ref.error);
      continue;
    }
    if (auto why = orderRefusal(ref, true); !why.empty())
    {
      publishRejection(order, why);
      continue;
    }
    OrderLeg leg{HyperliquidLedgerOrder(order), {}, genCloid128()};
    auto built =
        buildOrderWire(order, ref.info, ref.assetClass, ref.asset, ref.szDecimals, leg.cloid);
    if (!built.error.empty())
    {
      publishRejection(order, built.error);
      continue;
    }
    leg.wire = std::move(built.wire);
    legs.push_back(std::move(leg));
  }
  if (!legs.empty())
  {
    sendOrderAction(std::move(legs), hl::action::Grouping::Na);
  }
}

template <typename Policies>
std::vector<typename HyperliquidOrderExecutorT<Policies>::OrderLeg>
HyperliquidOrderExecutorT<Policies>::registerLegs(std::vector<OrderLeg> legs)
{
  std::vector<OrderLeg> out;
  out.reserve(legs.size());
  for (auto& leg : legs)
  {
    if (registerOrder(leg.order, leg.cloid, leg.cloid))
    {
      out.push_back(std::move(leg));
    }
  }
  return out;
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::sendOrderAction(std::vector<OrderLeg> legs,
                                                          hl::action::Grouping grouping)
{
  legs = registerLegs(std::move(legs));
  if (legs.empty())
  {
    return;
  }

  hl::action::Order action;
  action.orders.reserve(legs.size());
  for (const auto& leg : legs)
  {
    action.orders.push_back(leg.wire);
  }
  if (grouping == hl::action::Grouping::Na && _options.priorityRate && priorityAllowed(legs))
  {
    action.grouping = hl::action::OrderPriority{*_options.priorityRate};
  }
  else
  {
    action.grouping = grouping;
  }
  action.builder = _options.builder;

  auto body = _exchange->signedBody(action, sendOptions());
  if (!body)
  {
    for (const auto& leg : legs)
    {
      endRejected(leg.order, leg.cloid, body.error);
    }
    return;
  }

  std::vector<OrderId> ids;
  for (const auto& leg : legs)
  {
    ids.push_back(leg.order.id);
  }
  // The signed body carries the signature; the log gets the action only.
  _logger->info("[HL] order grouping=" + std::string(groupingName(action.grouping)) +
                " localIds=" + idList(ids) + " action=" + action.json(hl::ActionContext{}));

  std::vector<TimeoutOrderTracker::Wait> waits;
  for (const auto& leg : legs)
  {
    waits.push_back(_policies.timeout.trackSubmit(leg.order.id));
  }

  auto sharedLegs = std::make_shared<std::vector<OrderLeg>>(std::move(legs));
  postOrder(std::move(body.value),
            [this, sharedLegs, waits = std::move(waits)](hl::Result<std::string> raw, bool sent)
            {
              for (const auto wait : waits)
              {
                _policies.timeout.clear(wait);
              }
              if (!raw && sent)
              {
                onLostOrderAnswer(*sharedLegs, transportError(raw.error));
                return;
              }
              onOrderAnswer(*sharedLegs, raw);
            });
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::onOrderAnswer(const std::vector<OrderLeg>& legs,
                                                        const hl::Result<std::string>& raw)
{
  auto rejectAll = [&](const std::string& reason)
  {
    for (const auto& leg : legs)
    {
      endRejected(leg.order, leg.cloid, reason);
    }
  };

  if (!raw)
  {
    rejectAll(transportError(raw.error));
    return;
  }
  // The venue answers HTTP 200 regardless: a top-level "err", or one status
  // per submitted order, in send order.
  auto answer = hl::decodeExchangeResponse<hl::RawOrderStatuses>(raw.value);
  if (!answer)
  {
    rejectAll(answer.error);
    return;
  }
  const auto& statuses = answer.value.statuses;
  for (size_t i = 0; i < legs.size(); ++i)
  {
    if (i >= statuses.size())
    {
      endRejected(legs[i].order, legs[i].cloid, "Order response carried no status");
      continue;
    }
    onOrderStatus(legs[i], statuses[i]);
  }
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::onOrderStatus(const OrderLeg& leg, const hl::Json& status)
{
  const HyperliquidLedgerOrder& order = leg.order;
  const bool trigger = isTriggerType(order.type);
  // All of the answer's events for the order go out under one turn, so the
  // stream's events come entirely before or after them.
  const auto turn = takeTurn(order.key);
  if (idReused(order.key, leg.cloid))
  {
    return;
  }

  auto decoded = hl::parse<hl::OrderStatus>(status.text);
  if (!decoded)
  {
    auto unpriced = hl::parse<hl::UnpricedFillStatus>(status.text);
    if (unpriced && unpriced.value.filled)
    {
      const auto& fill = *unpriced.value.filled;
      const Quantity filled =
          fill.totalSz ? fill.totalSz->quantity().value_or(Quantity{}) : Quantity{};
      if (fill.oid)
      {
        learnOwnOid(order, *fill.oid);
      }
      // No fill is published, so the tracker learns none: the user stream's
      // fills of the order carry prices and reach it through the ledger.
      publishStatus(order, OrderEventStatus::SUBMITTED);
      publishUnpricedFill(order, filled);
      return;
    }
    // An unknown status shape: the order may be live at the venue, so it stays
    // in the tracker and is cancellable by its cloid.
    _logger->warn("[HL] unrecognised order status in submit response: " + decoded.error);
    publishStatus(order, OrderEventStatus::SUBMITTED);
    return;
  }

  const hl::OrderStatus& st = decoded.value;
  if (st.state)
  {
    // A TP/SL leg acknowledged with a bare string ("waitingForTrigger",
    // "waitingForFill"): live, no oid yet, cancellable by its cloid.
    publishStatus(order, OrderEventStatus::SUBMITTED);
    if (trigger)
    {
      publishStatus(order, OrderEventStatus::PENDING_TRIGGER);
    }
    return;
  }

  if (st.error)
  {
    // The order did reach the venue, so its sequence starts with SUBMITTED.
    publishStatus(order, OrderEventStatus::SUBMITTED);
    endRejected(order, leg.cloid, *st.error);
    return;
  }

  if (st.filled)
  {
    const auto& fill = *st.filled;
    learnOwnOid(order, fill.oid);
    publishStatus(order, OrderEventStatus::SUBMITTED);
    const auto qty = fill.totalSz.quantity();
    const auto avgPx = fill.avgPx.price();
    if (!qty || qty->raw() <= 0 || !avgPx || avgPx->raw() <= 0)
    {
      publishUnpricedFill(order, qty.value_or(Quantity{}));
      return;
    }
    // The bus and the tracker get only what the user stream has not
    // published already.
    if (auto inc = _ledger->onInlineTotal(order.key, *qty, *avgPx))
    {
      _ledger->trackFills(*_orderTracker, order.key);
      publishFill(order, inc->qty, inc->price, inc->cumulative, inc->complete);
      if (inc->complete)
      {
        complete(order.key);
      }
    }
    return;
  }

  // Resting; a trigger order also answers "resting" until it triggers, and
  // gets PENDING_TRIGGER after SUBMITTED, as in a backtest.
  learnOwnOid(order, st.resting->oid);
  publishStatus(order, OrderEventStatus::SUBMITTED);
  if (trigger)
  {
    publishStatus(order, OrderEventStatus::PENDING_TRIGGER);
  }
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::onLostOrderAnswer(const std::vector<OrderLeg>& legs,
                                                            const std::string& error)
{
  const std::string user = queryUser();
  for (const auto& leg : legs)
  {
    _logger->warn("[HL] the answer to order " + std::to_string(leg.order.id) + " (cloid " +
                  leg.cloid + ") was lost after it was sent (" + error +
                  "); it stays pending and is cancellable by its cloid");
    if (user.empty())
    {
      _logger->error("[HL] order " + std::to_string(leg.order.id) +
                     ": no account address (HyperliquidExecutorOptions::accountAddress or "
                     "vaultAddress) to ask the venue about it with; it stays pending");
      continue;
    }
    pollVenue(
        hl::info::OrderStatus{user, leg.cloid},
        [this, leg, error](const hl::Result<hl::OrderStatusResponse>& answer)
        {
          return answer && settleLostOrder(leg, error, answer.value);
        },
        [this, leg](const std::string& last)
        {
          _logger->error("[HL] order " + std::to_string(leg.order.id) + " (cloid " + leg.cloid +
                         "): the venue's orderStatus did not tell what became of it (" + last +
                         "); it stays pending");
        });
  }
}

template <typename Policies>
bool HyperliquidOrderExecutorT<Policies>::settleLostOrder(const OrderLeg& leg,
                                                          const std::string& error,
                                                          const hl::OrderStatusResponse& answer)
{
  const HyperliquidLedgerOrder& order = leg.order;
  const auto turn = takeTurn(order.key);
  if (idReused(order.key, leg.cloid))
  {
    return true;
  }
  if (answer.status == "unknownOid")
  {
    endRejected(
        order, leg.cloid,
        "the order never reached the venue (" + error + "; orderStatus by cloid: unknownOid)");
    return true;
  }
  if (!answer.order)
  {
    _logger->warn("[HL] orderStatus of order " + std::to_string(order.id) +
                  " answered in a shape this connector does not know: " + answer.raw.text);
    return false;
  }
  const auto& found = *answer.order;
  const std::string& status = found.status;
  const uint64_t oid = found.order.oid;
  // With a modify in flight the cloid may name its replacement already.
  if (sentAtItsPrice(order) && _ledger->replacePending(order.key) && !_ledger->oidOf(order.key) &&
      !looksLike(found.order.limitPx, found.order.origSz, order))
  {
    return false;
  }
  // Once replaced, the cloid names the replacement in the ledger: a bind
  // through it would hand this order's oid to the replacement.
  if (!_ledger->replaced(order.key))
  {
    _ledger->bindOid(leg.cloid, oid);
  }
  // A modify went through while the answer was lost (possibly committed by
  // the bind above). The order's end is the replace; the status under the
  // cloid is the replacement's, not this order's.
  if (_ledger->replaced(order.key))
  {
    _logger->info("[HL] order " + std::to_string(order.id) +
                  " whose answer was lost has been replaced");
    publishDueReplaced(order);
    return true;
  }
  // The venue keeps naming that order under the cloid, so asking by it again
  // cannot tell more; only an oid of the order's own can.
  if (const auto owner = _ledger->findByOid(oid); !owner || owner->key != order.key)
  {
    const std::string named =
        "(cloid " + leg.cloid + "): orderStatus by its cloid names oid " + std::to_string(oid) +
        " (" + status + "), which is " +
        (owner
             ? "order " + std::to_string(owner->id) + "'s"
             : std::string{"refused for this order by the ledger (a modify of it was given up)"}) +
        ", not this order's";
    if (const auto own = _ledger->oidOf(order.key))
    {
      _logger->warn("[HL] order " + std::to_string(order.id) + " " + named +
                    "; asking for it by its own oid " + std::to_string(*own));
      askLostOrderByOid(leg, *own);
      return true;
    }
    _logger->error("[HL] order " + std::to_string(order.id) + " " + named +
                   "; it has no oid of its own to ask by and stays pending");
    return true;
  }
  if (mayBeReplaced(order.key, status))
  {
    return false;
  }
  applyLostOrderStatus(order, leg.cloid, found);
  return true;
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::askLostOrderByOid(const OrderLeg& leg, uint64_t oid)
{
  pollVenue(
      hl::info::OrderStatus{queryUser(), oid},
      [this, leg, oid](const hl::Result<hl::OrderStatusResponse>& answer)
      {
        return answer && settleLostOrderByOid(leg, oid, answer.value);
      },
      [this, leg, oid](const std::string& last)
      {
        _logger->error("[HL] order " + std::to_string(leg.order.id) + " (oid " +
                       std::to_string(oid) +
                       "): the venue's orderStatus by its oid did not tell what became of it (" +
                       last + "); it stays pending");
      });
}

template <typename Policies>
bool HyperliquidOrderExecutorT<Policies>::settleLostOrderByOid(
    const OrderLeg& leg, uint64_t oid, const hl::OrderStatusResponse& answer)
{
  const HyperliquidLedgerOrder& order = leg.order;
  const auto turn = takeTurn(order.key);
  if (idReused(order.key, leg.cloid))
  {
    return true;
  }
  if (_ledger->replaced(order.key))
  {
    _logger->info("[HL] order " + std::to_string(order.id) +
                  " whose answer was lost has been replaced");
    publishDueReplaced(order);
    return true;
  }
  if (!answer.order || answer.order->order.oid != oid)
  {
    _logger->warn("[HL] orderStatus of order " + std::to_string(order.id) + " by its oid " +
                  std::to_string(oid) + " does not describe that oid: " +
                  (answer.raw.text.empty() ? answer.status : answer.raw.text));
    return false;
  }
  if (mayBeReplaced(order.key, answer.order->status))
  {
    return false;
  }
  applyLostOrderStatus(order, leg.cloid, *answer.order);
  return true;
}

template <typename Policies>
bool HyperliquidOrderExecutorT<Policies>::mayBeReplaced(OrderId key,
                                                        const std::string& status) const
{
  return isCancelStatus(status) && _ledger->replacePending(key);
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::applyLostOrderStatus(const HyperliquidLedgerOrder& order,
                                                               const std::string& cloid,
                                                               const hl::OrderWithStatus& found)
{
  const std::string& status = found.status;
  const uint64_t oid = found.order.oid;
  _logger->info("[HL] order " + std::to_string(order.id) + " whose answer was lost is " + status +
                " at the venue (oid " + std::to_string(oid) + ")");
  if (isRejectStatus(status))
  {
    publishStatus(order, OrderEventStatus::SUBMITTED);
    endRejected(order, cloid, status);
    return;
  }

  _ledger->trackOid(*_orderTracker, order.key, oid);
  publishStatus(order, OrderEventStatus::SUBMITTED);
  if (status == "open")
  {
    if (isTriggerType(order.type))
    {
      publishStatus(order, OrderEventStatus::PENDING_TRIGGER);
    }
  }
  else if (status == "triggered")
  {
    publishStatus(order, OrderEventStatus::TRIGGERED);
  }
  else if (isCancelStatus(status))
  {
    _ledger->trackCanceled(*_orderTracker, order.key);
    publishStatus(order, OrderEventStatus::CANCELED, status);
    complete(order.key);
  }
  else if (status == "filled")
  {
    const auto orig = found.order.origSz.quantity();
    const auto left = found.order.sz.quantity();
    publishUnpricedFill(order, orig && left ? *orig - *left : order.quantity);
    complete(order.key);
  }
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::sendTrailingStop(const Order& submitted)
{
  HyperliquidLedgerOrder order(submitted);
  const AssetRef ref = resolveAsset(order.symbol);
  if (!ref.error.empty())
  {
    publishRejection(order, ref.error);
    return;
  }
  if (auto why = orderRefusal(ref, false); !why.empty())
  {
    publishRejection(order, why);
    return;
  }
  if (ref.assetClass == HyperliquidAssetClass::Spot)
  {
    publishRejection(order, spotRefusal("a trailing stop", ref.info.symbol, kVenueSpotTrailing));
    return;
  }
  if (const char* bad = sizeRejection(order, ref.info, ref.szDecimals))
  {
    publishRejection(order, bad);
    return;
  }
  const bool byPrice = order.trailingOffset.raw() > 0;
  const bool byRate = order.trailingCallbackRate > 0;
  if (byPrice == byRate || order.trailingOffset.raw() < 0 || order.trailingCallbackRate < 0)
  {
    publishRejection(order,
                     "a trailing stop needs exactly one of a positive trailingOffset and a "
                     "positive trailingCallbackRate");
    return;
  }
  if (order.triggerPrice.raw() < 0 ||
      (order.triggerPrice.raw() > 0 &&
       !onHlGrid(order.triggerPrice, maxPriceDecimals(ref.assetClass, ref.szDecimals))))
  {
    publishRejection(order, kRejectTriggerOffTick);
    return;
  }

  hl::action::TrailingStop action;
  action.asset = ref.asset;
  action.isBuy = order.side == Side::BUY;
  action.sz = hl::wireDecimal(order.quantity);
  action.reduceOnly = order.flags.reduceOnly != 0;
  if (byPrice)
  {
    action.retracement = hl::action::RetracementPx{hl::wireDecimal(order.trailingOffset)};
  }
  else
  {
    action.retracement =
        hl::action::RetracementPct{percentOfBasisPoints(order.trailingCallbackRate)};
  }
  if (order.triggerPrice.raw() > 0)
  {
    action.activationPx = hl::wireDecimal(order.triggerPrice);
  }

  // The wire has no cloid, so the ledger gets one of this executor's making;
  // the stream resolves the order by the oid bound to it below.
  const std::string cloid = genCloid128();
  if (!registerOrder(order, cloid, ""))
  {
    return;
  }

  auto body = _exchange->signedBody(action, sendOptions());
  if (!body)
  {
    endRejected(order, cloid, body.error);
    return;
  }
  _logger->info("[HL] trailingStop localIds=" + std::to_string(order.id) +
                " action=" + action.json(hl::ActionContext{}));
  const auto wait = _policies.timeout.trackSubmit(order.id);

  postOrder(std::move(body.value),
            [this, order, cloid, wait](hl::Result<std::string> raw, bool sent)
            {
              _policies.timeout.clear(wait);
              if (!raw && sent)
              {
                _logger->error("[HL] the answer to trailing stop " + std::to_string(order.id) +
                               " was lost after it was sent (" + transportError(raw.error) +
                               "); it stays pending: it may rest at the venue, which cannot be "
                               "asked about it without a cloid: look for it in "
                               "frontendOpenOrders");
                return;
              }
              if (!raw)
              {
                endRejected(order, cloid, transportError(raw.error));
                return;
              }
              auto answer = hl::decodeExchangeResponse<hl::TrailingStopResponse>(raw.value);
              if (!answer)
              {
                endRejected(order, cloid, answer.error);
                return;
              }
              const auto turn = takeTurn(order.key);
              if (idReused(order.key, cloid))
              {
                return;
              }
              learnOwnOid(order, answer.value.oid);
              publishStatus(order, OrderEventStatus::SUBMITTED);
              publishStatus(order, OrderEventStatus::PENDING_TRIGGER);
            });
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::placePosTpsl(SymbolId symbol, Side positionSide,
                                                       Price slTrigger, Price tpTrigger,
                                                       Quantity qty, OrderId slLocalId,
                                                       OrderId tpLocalId)
{
  const OrderId gateId = slTrigger.raw() > 0 ? slLocalId : tpLocalId;
  _policies.rateLimit.gate(
      gateId,
      [this, symbol, positionSide, slTrigger, tpTrigger, qty, slLocalId, tpLocalId]
      {
        sendPlacePosTpsl(symbol, positionSide, slTrigger, tpTrigger, qty, slLocalId, tpLocalId);
      },
      [this, symbol, positionSide, slTrigger, tpTrigger, qty, slLocalId, tpLocalId]
      {
        // A protective stop that never left the process is worth an event:
        // the position is unprotected and only this connector knows it.
        const Side closing = positionSide == Side::BUY ? Side::SELL : Side::BUY;
        auto refused = [&](OrderId id, OrderType type, Price trigger)
        {
          Order o;
          o.id = id;
          o.symbol = symbol;
          o.side = closing;
          o.type = type;
          o.triggerPrice = trigger;
          o.quantity = qty;
          o.flags.reduceOnly = 1;
          publishRateLimited(HyperliquidLedgerOrder(o), false);
        };
        if (slTrigger.raw() > 0)
        {
          refused(slLocalId, OrderType::STOP_MARKET, slTrigger);
        }
        if (tpTrigger.raw() > 0)
        {
          refused(tpLocalId, OrderType::TAKE_PROFIT_MARKET, tpTrigger);
        }
      });
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::sendPlacePosTpsl(SymbolId symbol, Side positionSide,
                                                           Price slTrigger, Price tpTrigger,
                                                           Quantity qty, OrderId slLocalId,
                                                           OrderId tpLocalId)
{
  const Side closing = positionSide == Side::BUY ? Side::SELL : Side::BUY;

  std::vector<OrderLeg> legs;
  auto addLeg = [&](OrderId id, OrderType type, Price trigger)
  {
    Order o;
    o.id = id;
    o.symbol = symbol;
    o.side = closing;
    o.type = type;
    o.triggerPrice = trigger;
    o.quantity = qty;
    o.flags.reduceOnly = 1;
    legs.push_back(OrderLeg{HyperliquidLedgerOrder(o), {}, genCloid128()});
  };
  // SL first, then TP.
  if (slTrigger.raw() > 0)
  {
    addLeg(slLocalId, OrderType::STOP_MARKET, slTrigger);
  }
  if (tpTrigger.raw() > 0)
  {
    addLeg(tpLocalId, OrderType::TAKE_PROFIT_MARKET, tpTrigger);
  }

  if (legs.empty())
  {
    LRVX_LOG_ERROR("[HL] placePosTpsl: neither a stop-loss nor a take-profit trigger was given");
    return;
  }

  // Every failure below rejects the whole bracket: sending half of what the
  // caller asked for would leave it believing the other half is on the venue.
  auto rejectAll = [&](const std::string& reason)
  {
    for (const auto& leg : legs)
    {
      publishRejection(leg.order, "placePosTpsl: " + reason);
    }
  };

  for (const auto& leg : legs)
  {
    if (leg.order.id == 0)
    {
      rejectAll("every leg needs a local order id to be tracked and cancelled by");
      return;
    }
  }
  if (qty.raw() <= 0)
  {
    rejectAll("size must be positive");
    return;
  }
  if (slTrigger.raw() > 0 && tpTrigger.raw() > 0)
  {
    const bool ordered = positionSide == Side::BUY ? slTrigger.raw() < tpTrigger.raw()
                                                   : slTrigger.raw() > tpTrigger.raw();
    if (!ordered)
    {
      rejectAll("stop-loss and take-profit are on the wrong sides of each other for this position");
      return;
    }
  }

  const AssetRef ref = resolveAsset(symbol);
  if (!ref.error.empty())
  {
    rejectAll(ref.error);
    return;
  }
  if (ref.assetClass == HyperliquidAssetClass::Spot)
  {
    rejectAll(spotRefusal("a position TP/SL", ref.info.symbol, kVenueSpotTrigger));
    return;
  }
  if (auto why = orderRefusal(ref, true); !why.empty())
  {
    rejectAll(why);
    return;
  }

  for (auto& leg : legs)
  {
    auto built =
        buildOrderWire(leg.order, ref.info, ref.assetClass, ref.asset, ref.szDecimals, leg.cloid);
    if (!built.error.empty())
    {
      rejectAll(built.error);
      return;
    }
    leg.wire = std::move(built.wire);
  }

  sendOrderAction(std::move(legs), hl::action::Grouping::PositionTpsl);
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::cancelOrder(OrderId localId)
{
  cancelOrders({&localId, 1});
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::cancelOrders(std::span<const OrderId> ids)
{
  if (ids.empty())
  {
    return;
  }
  // Resolved before the gate so a refused cancel is reported against the
  // order it targeted instead of vanishing while the tracker keeps reporting
  // that order live. An unknown order goes through the gate as well: its
  // submit may still be waiting there.
  std::vector<OrderId> batch(ids.begin(), ids.end());
  std::vector<HyperliquidLedgerOrder> locals;
  for (OrderId id : batch)
  {
    const auto target = named(id);
    locals.push_back(target ? target->order : HyperliquidLedgerOrder(unknownOrder(id)));
  }
  const OrderId gateId = batch.front();
  _policies.rateLimit.gate(
      gateId,
      [this, batch]
      {
        sendCancels(batch);
      },
      [this, locals]
      {
        for (const auto& local : locals)
        {
          publishRateLimited(namedNow(local), true);
        }
      });
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::sendCancels(const std::vector<OrderId>& localIds)
{
  // [by oid][fast]: a fast cancel cannot reach a trigger order, and one action
  // names its orders either by oid or by cloid.
  std::vector<CancelTarget> groups[2][2];
  for (OrderId id : localIds)
  {
    const auto target = named(id);
    if (!target)
    {
      publishCancelRejected(HyperliquidLedgerOrder(unknownOrder(id)),
                            _ledger->replacePending(id)
                                ? "the modify that places it is not confirmed yet: cancel the "
                                  "order it replaces, or wait for REPLACED"
                                : std::string(kRejectUnknownOrder));
      continue;
    }
    CancelTarget t;
    t.order = target->order;
    const AssetRef ref = resolveAsset(t.order.symbol);
    if (!ref.error.empty())
    {
      publishCancelRejected(t.order, ref.error);
      continue;
    }
    t.asset = ref.asset;
    t.cloid = target->cloid;
    t.modifying = _ledger->replacePending(t.order.key);
    // While a modify is unanswered, the order or its replacement may be the
    // live one: the cloid names whichever is.
    if (t.cloid.empty() || !t.modifying)
    {
      t.oid = target->oid;
    }
    if (!t.oid && t.cloid.empty())
    {
      publishCancelRejected(t.order, "neither an exchange order id nor a cloid is known for it");
      continue;
    }
    t.trigger = restsUntriggered(t.order.type);
    const bool fast = _options.fastCancel && !t.trigger;
    groups[t.oid ? 1 : 0][fast ? 1 : 0].push_back(std::move(t));
  }
  sendCancelGroup(std::move(groups[1][1]), true, true);
  sendCancelGroup(std::move(groups[1][0]), true, false);
  sendCancelGroup(std::move(groups[0][1]), false, true);
  sendCancelGroup(std::move(groups[0][0]), false, false);
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::sendCancelGroup(std::vector<CancelTarget> targets,
                                                          bool byOid, bool fast)
{
  if (targets.empty())
  {
    return;
  }

  hl::Result<std::string> body;
  std::string actionJson;
  std::string_view type;
  if (byOid)
  {
    hl::action::Cancel action;
    action.fast = fast;
    for (const auto& t : targets)
    {
      action.cancels.push_back({t.asset, *t.oid});
    }
    body = _exchange->signedBody(action, sendOptions());
    actionJson = action.json(hl::ActionContext{});
    type = hl::action::Cancel::type;
  }
  else
  {
    hl::action::CancelByCloid action;
    action.fast = fast;
    for (const auto& t : targets)
    {
      action.cancels.push_back({t.asset, t.cloid});
    }
    body = _exchange->signedBody(action, sendOptions());
    actionJson = action.json(hl::ActionContext{});
    type = hl::action::CancelByCloid::type;
  }
  if (!body)
  {
    for (const auto& t : targets)
    {
      publishCancelRejected(t.order, body.error);
    }
    return;
  }

  std::vector<OrderId> ids;
  for (auto& t : targets)
  {
    ids.push_back(t.order.id);
    t.wait = _policies.timeout.trackCancel(t.order.id);
  }
  _logger->info("[HL] " + std::string(type) + " localId=" + idList(ids) + " action=" + actionJson);

  auto shared = std::make_shared<std::vector<CancelTarget>>(std::move(targets));
  post(std::move(body.value),
       [this, shared, byOid](hl::Result<std::string> raw)
       {
         const auto& targets = *shared;
         for (const auto& t : targets)
         {
           _policies.timeout.clear(t.wait);
         }
         auto refuse = [this](const CancelTarget& t, const std::string& reason)
         {
           const auto turn = takeTurn(t.order.key);
           if (!idReused(t.order.key, t.cloid, t.oid))
           {
             publishCancelRejected(namedNow(t.order), reason);
           }
         };
         if (!raw)
         {
           for (const auto& t : targets)
           {
             refuse(t, transportError(raw.error));
           }
           return;
         }
         // A top-level "ok" alone is not a cancel: each order's own status can
         // still be an error, and that order then stays live at the venue.
         auto answer = hl::decodeExchangeResponse<hl::CancelResponse>(raw.value);
         if (!answer)
         {
           for (const auto& t : targets)
           {
             refuse(t, answer.error);
           }
           return;
         }
         const auto& statuses = answer.value.statuses;
         std::vector<CancelTarget> byLedgerCloid;
         for (size_t i = 0; i < targets.size(); ++i)
         {
           const auto& t = targets[i];
           if (i >= statuses.size())
           {
             refuse(t, "the answer carried no status for this cancel");
             continue;
           }
           if (statuses[i].isSuccess())
           {
             const auto turn = takeTurn(t.order.key);
             if (idReused(t.order.key, t.cloid, t.oid))
             {
               continue;
             }
             // The cloid has passed to the replacement when a modify sent
             // before this cancel went through.
             const std::optional<OrderId> ended =
                 byOid ? std::optional{t.order.key}
                       : _ledger->cancelConfirmed(t.order.key, t.cloid);
             if (!ended)
             {
               _logger->info("[HL] cancel of order " + std::to_string(t.order.id) +
                             " is confirmed; whether it ended the order or its replacement is "
                             "known once the modify is");
               continue;
             }
             _policies.timeout.clearPending(_ledger->idOf(*ended));
             _ledger->trackCanceled(*_orderTracker, *ended);
             complete(*ended);
           }
           else if (std::string cloid = byOid && t.modifying ? _ledger->cloidOf(t.order.key) : "";
                    !cloid.empty())
           {
             // A trailing stop rests under no cloid, so the cancel named its oid;
             // the modify sent before it went through and placed an order under
             // this one.
             CancelTarget again = t;
             again.oid.reset();
             again.cloid = std::move(cloid);
             byLedgerCloid.push_back(std::move(again));
           }
           else
           {
             refuse(t, statuses[i].error);
           }
         }
         sendCancelGroup(std::move(byLedgerCloid), false, false);
       });
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::replaceOrder(OrderId oldLocalId, const Order& n)
{
  // An unknown order goes through the gate as well: its submit may still be
  // waiting there.
  HyperliquidLedgerOrder local(n, oldLocalId);
  local.id = oldLocalId;
  if (const auto target = named(oldLocalId))
  {
    local = target->order;
  }
  _policies.rateLimit.gate(
      oldLocalId,
      [this, oldLocalId, n]
      {
        sendReplaceOrder(oldLocalId, n);
      },
      [this, local]
      {
        publishRateLimited(namedNow(local), true);
      });
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::sendReplaceOrder(OrderId oldLocalId, const Order& n)
{
  const auto target = named(oldLocalId);
  if (!target)
  {
    HyperliquidLedgerOrder unknown(n, oldLocalId);
    unknown.id = oldLocalId;
    publishReplaceRejected(unknown, n, kRejectUnknownOrder);
    return;
  }

  const HyperliquidLedgerOrder& current = target->order;
  // The replacement answers for it by now, under the same cloid at the venue.
  if (target->replaced)
  {
    publishReplaceRejected(current, n, kRejectUnknownOrder);
    return;
  }

  // An id the ledger alone holds is the replacement of a modify in flight, or a
  // finished order whose late fills still resolve to it.
  if (n.id != oldLocalId && (_orderTracker->get(n.id) || _ledger->knows(n.id)))
  {
    publishReplaceRejected(current, n,
                           "replaceOrder: the replacement takes the id of the order it replaces or "
                           "one of its own; " +
                               std::to_string(n.id) + " already names another order");
    return;
  }

  // A trailing stop rests at the venue under no cloid. Its replacement goes out
  // under the one the ledger keeps the stop by.
  const std::string cloid = target->cloid.empty() ? _ledger->cloidOf(current.key) : target->cloid;

  // HL's modify without always_place takes a non-trigger order only, with
  // tif Alo or a Gtc that would not execute, which the venue overrides to
  // Alo. This connector does not
  // send always_place: it places the new order even when the cancel of the
  // old one failed, which for a stop means two of them. A trigger order is
  // therefore replaced by cancelling it and submitting a new one, and a
  // modify that names one is refused here rather than by the venue.
  if (restsUntriggered(n.type))
  {
    publishReplaceRejected(current, n,
                           "replaceOrder: Hyperliquid's modify takes a non-trigger order; cancel "
                           "the trigger order and submit a new one (oldLocalId " +
                               std::to_string(oldLocalId) + ")");
    return;
  }

  const AssetRef ref = resolveAsset(n.symbol);
  if (!ref.error.empty())
  {
    publishReplaceRejected(current, n, ref.error);
    return;
  }
  if (auto why = orderRefusal(ref, false); !why.empty())
  {
    publishReplaceRejected(current, n, why);
    return;
  }
  auto built = buildOrderWire(n, ref.info, ref.assetClass, ref.asset, ref.szDecimals, cloid);
  if (!built.error.empty())
  {
    publishReplaceRejected(current, n, built.error);
    return;
  }

  hl::action::Modify action;
  action.order = std::move(built.wire);
  if (target->oid)
  {
    action.oid = *target->oid;
  }
  else if (!target->cloid.empty())
  {
    // A leg the venue acknowledged without an oid (a bare "waitingForFill",
    // or a status shape this connector does not know) is addressed by cloid.
    action.oid = target->cloid;
  }
  else
  {
    publishReplaceRejected(current, n,
                           "replaceOrder: neither an exchange order id nor a cloid is known for "
                           "localId " +
                               std::to_string(oldLocalId));
    return;
  }

  // Announced before the request leaves: the venue's frame for the modify
  // can come before its answer, and its new oid must reach the replacement.
  HyperliquidLedgerOrder replacement(n);
  if (const auto key =
          cloid.empty() ? std::optional{n.id} : _ledger->beginReplace(cloid, current.key, n))
  {
    replacement.key = *key;
  }
  else
  {
    // The user stream can have reported an earlier modify carried out just now.
    publishReplaceRejected(
        current, n,
        _ledger->replaced(current.key)
            ? std::string{kRejectUnknownOrder}
            : "replaceOrder: the order ledger cannot take the replacement of localId " +
                  std::to_string(oldLocalId) +
                  " (the order has ended there, or a modify of it is in flight)");
    return;
  }

  auto body = _exchange->signedBody(action, sendOptions());
  if (!body)
  {
    if (!cloid.empty())
    {
      _ledger->abortReplace(cloid, replacement.key);
    }
    publishReplaceRejected(current, n, body.error);
    return;
  }

  _logger->info("[HL] modify localId=" + std::to_string(oldLocalId) + " newLocalId=" +
                std::to_string(n.id) + " action=" + action.json(hl::ActionContext{}));

  const auto wait = _policies.timeout.trackReplace(oldLocalId);

  ModifyRequest modify{current, replacement, cloid, target->oid,
                       dexOf(ref.assetClass, ref.info.symbol)};
  postOrder(std::move(body.value),
            [this, modify = std::move(modify), wait](hl::Result<std::string> raw, bool sent)
            {
              _policies.timeout.clear(wait);
              if (!raw)
              {
                const std::string error = transportError(raw.error);
                const auto http = readHttpError(raw.error);
                // For an order the ledger does not know nothing ties the
                // replacement to this modify.
                if (!sent || modify.cloid.empty() || (http && isHttpRefusal(*http)))
                {
                  rejectModify(modify, error);
                  return;
                }
                onLostModifyAnswer(modify, error);
                return;
              }
              const auto answer =
                  hl::decodeExchangeResponse<hl::action::Modify::Response>(raw.value);
              const std::optional<std::string> refusal =
                  answer ? firstStatusError(raw.value) : std::optional{answer.error};
              if (refusal)
              {
                rejectModify(modify, *refusal);
                return;
              }
              finishModify(modify);
            });
}

template <typename Policies>
bool HyperliquidOrderExecutorT<Policies>::rejectModify(const ModifyRequest& modify,
                                                       const std::string& reason)
{
  const auto turn = takeTurn(modify.order.key);
  if (idReused(modify.order.key, modify.cloid, modify.oid))
  {
    publishReplaceRejected(modify.order, modify.replacement, reason);
    return false;
  }
  // A replacement known all the same was committed by the user stream.
  if (!modify.cloid.empty() && !_ledger->abortReplace(modify.cloid, modify.replacement.key) &&
      _ledger->knows(modify.replacement.key))
  {
    _logger->warn("[HL] modify localId=" + std::to_string(modify.order.id) +
                  " newLocalId=" + std::to_string(modify.replacement.id) + ": " + reason +
                  "; the venue had already reported the replacement, which stands");
    finishModify(modify);
    return false;
  }
  publishReplaceRejected(modify.order, modify.replacement, reason);
  if (_ledger->canceled(modify.order.key))
  {
    _ledger->trackCanceled(*_orderTracker, modify.order.key);
    _ledger->complete(modify.order.key);
  }
  return true;
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::leaveModifyOpen(const ModifyRequest& modify)
{
  _ledger->leaveReplaceOpen(modify.order.key, modify.replacement.key);
  publishFailedReplace(modify.order.key);
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::complete(OrderId key)
{
  _ledger->complete(key);
  publishFailedReplace(key);
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::publishFailedReplace(OrderId key)
{
  if (const auto failed = _ledger->takeFailedReplace(key))
  {
    publishReplaceRejected(failed->order, failed->newOrder, HyperliquidOrderLedger::kFailedReplace);
  }
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::finishModify(const ModifyRequest& modify)
{
  const HyperliquidLedgerOrder& old = modify.order;
  const HyperliquidLedgerOrder& n = modify.replacement;
  // Both turns: a REPLACED the stream published is out first, and no event of
  // the replacement goes out before the REPLACED published here.
  {
    const auto oldTurn = takeTurn(old.key);
    const auto newTurn = takeTurn(n.key);
    if (idReused(old.key, modify.cloid, modify.oid))
    {
      publishReplaceRejected(old, n, "the order it replaces was rejected");
      return;
    }
    if (modify.cloid.empty())
    {
      _orderTracker->onReplaced(old.id, n, "", "");
      publishReplaced(old, n);
    }
    else
    {
      _ledger->commitReplace(modify.cloid, n.key);
      _ledger->trackReplacement(*_orderTracker, old.id, n.key);
      publishDueReplaced(old);
    }
  }
  if (modify.cloid.empty())
  {
    _logger->error("[HL] modify localId=" + std::to_string(old.id) +
                   " newLocalId=" + std::to_string(n.id) +
                   ": this executor did not send the order and knows no cloid of it, so the "
                   "replacement has neither an oid nor a cloid here and cannot be cancelled "
                   "through this executor");
    return;
  }
  // The modify's answer carries no oid; the stream may have bound it already.
  if (!_ledger->oidOf(n.key))
  {
    learnReplacementOid(modify);
  }
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::onLostModifyAnswer(const ModifyRequest& modify,
                                                             const std::string& error)
{
  const std::string what = "[HL] modify localId=" + std::to_string(modify.order.id) +
                           " newLocalId=" + std::to_string(modify.replacement.id) + " (cloid " +
                           modify.cloid + ")";
  _logger->warn(what + ": the answer was lost after it was sent (" + error +
                "); the replace stays pending and a cancel of the old order goes by cloid");
  const std::string user = queryUser();
  if (user.empty())
  {
    _logger->error(what +
                   ": no account address (HyperliquidExecutorOptions::accountAddress or "
                   "vaultAddress) to ask the venue about it with; it stays pending until the "
                   "user stream reports the replacement or the order's end");
    leaveModifyOpen(modify);
    return;
  }

  auto ask = [ledger = _ledger, oldKey = modify.order.key, sentOid = modify.oid,
              byCloid = hl::info::OrderStatus{user, modify.cloid},
              open = hl::info::OpenOrders{user, modify.dex}](hl::InfoClient& info)
  {
    // By the old order's own oid once it is known: under the cloid the venue
    // may name either.
    hl::info::OrderStatus old = byCloid;
    if (const auto own = ledger->oidOf(oldKey); own || sentOid)
    {
      old.oid = own ? *own : *sentOid;
    }
    hl::Result<ModifyTrace> out;
    auto status = info.call(old);
    if (!status)
    {
      out.error = std::move(status.error);
      return out;
    }
    out.value.old = std::move(status.value);
    if (!out.value.old.order || !isCancelStatus(out.value.old.order->status))
    {
      return out;
    }
    // A modify carried out reads as a cancel of the old order. openOrders
    // shows a replacement that rests, orderStatus by the cloid one that ended.
    const uint64_t oldOid = out.value.old.order->order.oid;
    const std::string& cloid = std::get<std::string>(byCloid.oid);
    const auto resting = info.call(open);
    if (!resting)
    {
      out.error = resting.error;
      return out;
    }
    for (const auto& o : resting.value)
    {
      if (o.cloid == cloid && o.oid != oldOid)
      {
        out.value.resting = o;
        return out;
      }
    }
    auto named = info.call(byCloid);
    if (!named)
    {
      out.error = std::move(named.error);
      return out;
    }
    if (named.value.order && named.value.order->order.oid != oldOid)
    {
      out.value.named = std::move(named.value.order);
    }
    return out;
  };

  // The last answer, when it leaves the modify open: the old order still
  // rests, or it was canceled and no replacement shows. An answer that came
  // before a failed question may be out of date and does not count.
  auto unsettled = std::make_shared<std::optional<hl::OrderWithStatus>>();
  pollVenueWith<ModifyTrace>(
      std::move(ask),
      [this, modify, error, unsettled](const hl::Result<ModifyTrace>& answer)
      {
        unsettled->reset();
        return answer && settleLostModify(modify, error, answer.value, *unsettled);
      },
      [this, modify, error, unsettled, what](const std::string& last)
      {
        const auto turn = takeTurn(modify.order.key);
        if (idReused(modify.order.key, modify.cloid, modify.oid) ||
            _ledger->replaced(modify.order.key))
        {
          finishModify(modify);
          return;
        }
        if (!*unsettled)
        {
          _logger->error(what + ": the venue did not tell what became of it (" + last +
                         "); it stays pending until the user stream reports the replacement or "
                         "the order's end");
          leaveModifyOpen(modify);
          return;
        }
        const hl::OrderWithStatus& found = **unsettled;
        if (rejectModify(modify, notCarriedOut(error, found.status)) &&
            isCancelStatus(found.status))
        {
          applyLostOrderStatus(modify.order, modify.cloid, found);
        }
      });
}

template <typename Policies>
bool HyperliquidOrderExecutorT<Policies>::settleLostModify(
    const ModifyRequest& modify, const std::string& error, const ModifyTrace& trace,
    std::optional<hl::OrderWithStatus>& unsettled)
{
  const OrderId oldKey = modify.order.key;
  const OrderId newKey = modify.replacement.key;
  const auto turn = takeTurn(oldKey);
  if (idReused(oldKey, modify.cloid, modify.oid) || _ledger->replaced(oldKey))
  {
    finishModify(modify);
    return true;
  }
  if (!trace.old.order)
  {
    if (trace.old.status == "unknownOid")
    {
      rejectModify(modify, notCarriedOut(error, trace.old.status));
      return true;
    }
    _logger->warn("[HL] orderStatus of order " + std::to_string(modify.order.id) +
                  " answered in a shape this connector does not know: " + trace.old.raw.text);
    return false;
  }

  auto carriedOut = [&](uint64_t oid, const hl::OrderWithStatus* status)
  {
    // Nothing of the replacement goes out before its REPLACED.
    const auto newTurn = takeTurn(newKey);
    _ledger->commitReplace(modify.cloid, newKey);
    _ledger->bindOwnOid(newKey, oid);
    finishModify(modify);
    if (status)
    {
      applyLostOrderStatus(modify.replacement, modify.cloid, *status);
    }
    return true;
  };
  const hl::FrontendOrder& told = trace.old.order->order;
  std::optional<OrderId> owner = ownerOf(modify, told.oid, told.limitPx, told.origSz);
  if (!owner && (trace.resting || trace.named))
  {
    // The venue has placed another order under the cloid since.
    owner = oldKey;
  }
  if (owner == newKey)
  {
    return carriedOut(told.oid, &*trace.old.order);
  }
  if (owner == oldKey)
  {
    learnOwnOid(modify.order, told.oid);
    // The venue had the order, whether or not its own answer was lost too.
    publishStatus(modify.order, OrderEventStatus::SUBMITTED);
  }
  if (const auto& o = trace.resting)
  {
    const auto restingOwner = ownerOf(modify, o->oid, o->limitPx, o->origSz);
    if (restingOwner == newKey)
    {
      return carriedOut(o->oid, nullptr);
    }
    if (restingOwner == oldKey)
    {
      learnOwnOid(modify.order, o->oid);
      publishStatus(modify.order, OrderEventStatus::SUBMITTED);
      unsettled.emplace().status = "open";
      return false;
    }
  }
  if (const auto& o = trace.named;
      o && ownerOf(modify, o->order.oid, o->order.limitPx, o->order.origSz) == newKey)
  {
    return carriedOut(o->order.oid, &*o);
  }
  if (owner != oldKey)
  {
    // An earlier order, or one of the two that nothing tells apart yet.
    return false;
  }
  const std::string& status = trace.old.order->status;
  if (status == "open" || status == "triggered" || isCancelStatus(status))
  {
    unsettled = trace.old.order;
    return false;
  }
  rejectModify(modify, notCarriedOut(error, status));
  return true;
}

template <typename Policies>
std::optional<OrderId> HyperliquidOrderExecutorT<Policies>::ownerOf(const ModifyRequest& modify,
                                                                    uint64_t oid,
                                                                    const hl::Decimal& limitPx,
                                                                    const hl::Decimal& origSz) const
{
  const OrderId oldKey = modify.order.key;
  const OrderId newKey = modify.replacement.key;
  const auto known = _ledger->find(modify.cloid, oid);
  if (!known)
  {
    return newKey;
  }
  if (known->key != oldKey || _ledger->oidOf(oldKey))
  {
    return known->key;
  }
  if (!looksLike(limitPx, origSz, modify.replacement))
  {
    return oldKey;
  }
  return looksLike(limitPx, origSz, modify.order) ? std::nullopt : std::optional{newKey};
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::learnReplacementOid(const ModifyRequest& modify)
{
  const OrderId id = modify.replacement.id;
  const std::string user = queryUser();
  if (user.empty())
  {
    _logger->warn("[HL] replacement " + std::to_string(id) +
                  ": no account address to read its oid from openOrders with; it is addressed "
                  "by its cloid until the user stream reports the oid");
    return;
  }
  pollVenue(
      hl::info::OpenOrders{user, modify.dex},
      [this, id, key = modify.replacement.key,
       modify](const hl::Result<std::vector<hl::OpenOrder>>& answer)
      {
        const auto turn = takeTurn(key);
        if (idReused(key, modify.cloid))
        {
          return true;
        }
        if (const auto bound = _ledger->oidOf(key))
        {
          _ledger->trackOid(*_orderTracker, key, *bound);
          return true;
        }
        const auto state = _orderTracker->get(id);
        if (!state || state->isTerminal() || _ledger->replaced(key))
        {
          return true;
        }
        // With the next modify in flight the row may be its replacement's.
        if (!answer || _ledger->replacePending(key))
        {
          return false;
        }
        for (const auto& o : answer.value)
        {
          if (o.cloid == modify.cloid &&
              ownerOf(modify, o.oid, o.limitPx, o.origSz) == std::optional{key} &&
              _ledger->bindOwnOid(key, o.oid))
          {
            _ledger->trackOid(*_orderTracker, key, o.oid);
            _logger->info("[HL] replacement " + std::to_string(id) + " is oid " +
                          std::to_string(o.oid) + " (openOrders)");
            return true;
          }
        }
        return false;
      },
      [this, id, modify](const std::string& last)
      {
        _logger->error("[HL] replacement " + std::to_string(id) + " (cloid " + modify.cloid +
                       "): its oid did not show in openOrders (" + last +
                       "); it is addressed by its cloid");
      });
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::setLeverage(SymbolId symbol, int leverage, bool isCross,
                                                      LeverageCallback onResult)
{
  _policies.rateLimit.gate(
      kNoOrderId,
      [this, symbol, leverage, isCross, onResult]
      {
        sendSetLeverage(symbol, leverage, isCross, onResult);
      },
      [symbol, onResult]
      {
        LRVX_LOG_WARN("[HL] setLeverage for symbol " << symbol
                                                     << " refused by the client-side rate limit");
        if (onResult)
        {
          onResult(false, "client-side rate limit");
        }
      });
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::sendSetLeverage(SymbolId symbol, int leverage,
                                                          bool isCross, LeverageCallback onResult)
{
  auto fail = [&](const std::string& reason)
  {
    LRVX_LOG_ERROR("[HL] setLeverage: " << reason);
    std::ignore = callUser(onResult, false, reason);
  };

  if (leverage < 1)
  {
    fail("leverage must be at least 1, got " + std::to_string(leverage));
    return;
  }
  const AssetRef ref = resolveAsset(symbol);
  if (!ref.error.empty())
  {
    fail(ref.error);
    return;
  }
  if (ref.assetClass == HyperliquidAssetClass::Spot)
  {
    fail(spotRefusal("leverage", ref.info.symbol, kVenueSpotNoMargin));
    return;
  }
  if (isCross && !ref.isolatedOnly.empty())
  {
    fail(ref.info.symbol + " takes isolated margin only (" + ref.isolatedOnly +
         " in its meta entry); set its leverage with isCross false");
    return;
  }
  hl::action::UpdateLeverage action;
  action.asset = ref.asset;
  action.isCross = isCross;
  action.leverage = leverage;
  sendForResult(action, "updateLeverage " + ref.info.symbol, std::move(onResult));
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::updateIsolatedMargin(SymbolId symbol, Volume amount,
                                                               ResultCallback onResult)
{
  _policies.rateLimit.gate(
      kNoOrderId,
      [this, symbol, amount, onResult]
      {
        sendUpdateIsolatedMargin(symbol, amount, onResult);
      },
      [onResult]
      {
        if (onResult)
        {
          onResult(false, "client-side rate limit");
        }
      });
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::sendUpdateIsolatedMargin(SymbolId symbol, Volume amount,
                                                                   ResultCallback onResult)
{
  auto fail = [&](const std::string& reason)
  {
    LRVX_LOG_ERROR("[HL] updateIsolatedMargin: " << reason);
    std::ignore = callUser(onResult, false, reason);
  };

  if (amount.raw() == 0 || amount.raw() % kMicroUsdRaw != 0)
  {
    fail("the amount must be a nonzero whole number of 0.000001 USDC");
    return;
  }
  const AssetRef ref = resolveAsset(symbol);
  if (!ref.error.empty())
  {
    fail(ref.error);
    return;
  }
  if (ref.assetClass == HyperliquidAssetClass::Spot)
  {
    fail(spotRefusal("isolated margin", ref.info.symbol, kVenueSpotNoMargin));
    return;
  }
  if (amount.raw() < 0 && ref.strictIsolated)
  {
    fail(ref.info.symbol +
         " is marginMode \"strictIsolated\" in its meta entry: margin cannot be removed from its "
         "position");
    return;
  }
  hl::action::UpdateIsolatedMargin action;
  action.asset = ref.asset;
  action.isBuy = true;
  action.ntli = amount.raw() / kMicroUsdRaw;
  sendForResult(action, "updateIsolatedMargin " + ref.info.symbol, std::move(onResult));
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::scheduleCancel(std::optional<UnixNanos> at,
                                                         ResultCallback onResult)
{
  _policies.rateLimit.gate(
      kNoOrderId,
      [this, at, onResult]
      {
        sendScheduleCancel(at, onResult);
      },
      [onResult]
      {
        if (onResult)
        {
          onResult(false, "client-side rate limit");
        }
      });
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::sendScheduleCancel(std::optional<UnixNanos> at,
                                                             ResultCallback onResult)
{
  if (!_setupError.empty())
  {
    LRVX_LOG_ERROR("[HL] scheduleCancel: " << _setupError);
    std::ignore = callUser(onResult, false, _setupError);
    return;
  }
  hl::action::ScheduleCancel action;
  if (at)
  {
    const int64_t atMs = at->raw() / kNsPerMs;
    const int64_t earliest = static_cast<int64_t>(wallClockMs()) + kMinScheduleCancelLeadMs;
    if (atMs < earliest)
    {
      const std::string reason = "a scheduled cancel must be at least 5 s ahead";
      LRVX_LOG_ERROR("[HL] scheduleCancel: " << reason);
      std::ignore = callUser(onResult, false, reason);
      return;
    }
    action.time = static_cast<uint64_t>(atMs);
  }
  sendForResult(action, "scheduleCancel", std::move(onResult));
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::submitTwap(const HyperliquidTwapRequest& request,
                                                     TwapCallback onResult)
{
  _policies.rateLimit.gate(
      kNoOrderId,
      [this, request, onResult]
      {
        sendTwap(request, onResult);
      },
      [onResult]
      {
        if (onResult)
        {
          onResult(hl::Result<uint64_t>{{}, "client-side rate limit"});
        }
      });
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::sendTwap(const HyperliquidTwapRequest& request,
                                                   TwapCallback onResult)
{
  auto fail = [&](const std::string& reason)
  {
    LRVX_LOG_ERROR("[HL] twapOrder: " << reason);
    std::ignore = callUser(onResult, hl::Result<uint64_t>{{}, reason});
  };

  if (request.minutes < kTwapMinMinutes || request.minutes > kTwapMaxMinutes)
  {
    fail("TWAP minutes must be within 5..1440, got " + std::to_string(request.minutes));
    return;
  }
  const AssetRef ref = resolveAsset(request.symbol);
  if (!ref.error.empty())
  {
    fail(ref.error);
    return;
  }
  if (auto why = orderRefusal(ref, false); !why.empty())
  {
    fail(why);
    return;
  }
  if (ref.assetClass == HyperliquidAssetClass::Spot && request.reduceOnly)
  {
    fail(spotRefusal("a reduce-only TWAP", ref.info.symbol, kVenueSpotReduceOnly));
    return;
  }
  if (request.quantity.raw() <= 0)
  {
    fail("TWAP size is not positive");
    return;
  }
  if (request.quantity.raw() % hlSizeStepRaw(ref.szDecimals) != 0)
  {
    fail(kRejectQuantityOffLot);
    return;
  }

  hl::action::TwapOrder action;
  action.asset = ref.asset;
  action.isBuy = request.side == Side::BUY;
  action.size = hl::wireDecimal(request.quantity);
  action.reduceOnly = request.reduceOnly;
  action.minutes = request.minutes;
  action.randomize = request.randomize;

  auto body = _exchange->signedBody(action, sendOptions());
  if (!body)
  {
    fail(body.error);
    return;
  }
  _logger->info("[HL] twapOrder " + ref.info.symbol +
                " action=" + action.json(hl::ActionContext{}));

  post(std::move(body.value),
       [this, onResult](hl::Result<std::string> raw)
       {
         hl::Result<uint64_t> out;
         if (!raw)
         {
           out.error = transportError(raw.error);
         }
         else if (auto answer = hl::decodeExchangeResponse<hl::TwapOrderResponse>(raw.value);
                  !answer)
         {
           out.error = answer.error;
         }
         else if (answer.value.status.error)
         {
           out.error = *answer.value.status.error;
         }
         else
         {
           out.value = *answer.value.status.twapId();
         }
         if (!out.ok())
         {
           _logger->error("[HL] twapOrder failed: " + out.error);
         }
         if (!callUser(onResult, std::move(out)))
         {
           return;
         }
       });
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::cancelTwap(SymbolId symbol, uint64_t twapId,
                                                     ResultCallback onResult)
{
  _policies.rateLimit.gate(
      kNoOrderId,
      [this, symbol, twapId, onResult]
      {
        sendCancelTwap(symbol, twapId, onResult);
      },
      [onResult]
      {
        if (onResult)
        {
          onResult(false, "client-side rate limit");
        }
      });
}

template <typename Policies>
void HyperliquidOrderExecutorT<Policies>::sendCancelTwap(SymbolId symbol, uint64_t twapId,
                                                         ResultCallback onResult)
{
  auto fail = [&](const std::string& reason)
  {
    LRVX_LOG_ERROR("[HL] twapCancel: " << reason);
    std::ignore = callUser(onResult, false, reason);
  };

  const AssetRef ref = resolveAsset(symbol);
  if (!ref.error.empty())
  {
    fail(ref.error);
    return;
  }
  hl::action::TwapCancel action;
  action.asset = ref.asset;
  action.twapId = twapId;

  auto body = _exchange->signedBody(action, sendOptions());
  if (!body)
  {
    fail(body.error);
    return;
  }
  _logger->info("[HL] twapCancel " + ref.info.symbol +
                " action=" + action.json(hl::ActionContext{}));

  post(std::move(body.value),
       [this, onResult](hl::Result<std::string> raw)
       {
         std::string reason;
         if (!raw)
         {
           reason = transportError(raw.error);
         }
         else if (auto answer = hl::decodeExchangeResponse<hl::TwapCancelResponse>(raw.value);
                  !answer)
         {
           reason = answer.error;
         }
         else if (!answer.value.status.isSuccess())
         {
           reason = answer.value.status.error;
         }
         if (!reason.empty())
         {
           _logger->error("[HL] twapCancel failed: " + reason);
         }
         if (!callUser(onResult, reason.empty(), reason))
         {
           return;
         }
       });
}

template class HyperliquidOrderExecutorT<NoPolicies>;
template class HyperliquidOrderExecutorT<WithRateLimit>;
template class HyperliquidOrderExecutorT<WithTimeout>;
template class HyperliquidOrderExecutorT<FullPolicies>;

}  // namespace lrvx
