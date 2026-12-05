/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx-connectors/hyperliquid/hl_info_requests_market.h"
#include "lrvx-connectors/hyperliquid/hl_info_types_market.h"

#include <charconv>
#include <system_error>

namespace lrvx::hl
{

bool hlDecode(simdjson::dom::element e, DecimalOrNumber& out, std::string& err)
{
  switch (e.type())
  {
    case simdjson::dom::element_type::STRING:
    {
      std::string_view sv;
      (void)e.get(sv);
      if (!Decimal::isDecimal(sv))
      {
        err = detail::notDecimal(sv);
        return false;
      }
      out.value = Decimal{std::string{sv}};
      return true;
    }
    case simdjson::dom::element_type::INT64:
    {
      int64_t v = 0;
      (void)e.get(v);
      out.value = Decimal{std::to_string(v)};
      return true;
    }
    case simdjson::dom::element_type::UINT64:
    {
      uint64_t v = 0;
      (void)e.get(v);
      out.value = Decimal{std::to_string(v)};
      return true;
    }
    case simdjson::dom::element_type::DOUBLE:
    {
      double v = 0;
      (void)e.get(v);
      // The largest finite double written in fixed notation has 309 digits.
      char buf[400];
      const auto [end, ec] = std::to_chars(buf, buf + sizeof(buf), v, std::chars_format::fixed);
      if (ec != std::errc{})
      {
        err = "number out of range";
        return false;
      }
      out.value = Decimal{std::string{buf, end}};
      return true;
    }
    default:
      err = detail::expected("decimal string or number", e);
      return false;
  }
}

bool hlDecode(simdjson::dom::element e, SubDeployerAction& out, std::string&)
{
  std::string_view sv;
  if (e.get(sv) == simdjson::SUCCESS)
  {
    out.value = std::string{sv};
  }
  else
  {
    out.value = Json{simdjson::minify(e)};
  }
  return true;
}

namespace info
{

namespace
{

JsonObject withType(std::string_view type)
{
  JsonObject o;
  o.add("type", type);
  return o;
}

std::string typeOnly(std::string_view type) { return withType(type).str(); }

std::string typeAndOptionalDex(std::string_view type, const std::string& dex)
{
  return withType(type).addIf(!dex.empty(), "dex", dex).str();
}

}  // namespace

std::string AllMids::body() const { return typeAndOptionalDex(type, dex); }

std::string L2Book::body() const
{
  JsonObject o = withType(type);
  o.add("coin", coin);
  if (nSigFigs)
  {
    o.add("nSigFigs", *nSigFigs);
    o.addOpt("mantissa", mantissa);
  }
  return o.str();
}

std::string CandleSnapshot::body() const
{
  JsonObject req;
  req.add("coin", coin).add("interval", interval).add("startTime", startTime);
  req.addOpt("endTime", endTime);
  return withType(type).addRaw("req", req.str()).str();
}

std::string RecentTrades::body() const { return withType(type).add("coin", coin).str(); }

std::string Meta::body() const { return typeAndOptionalDex(type, dex); }

std::string MetaAndAssetCtxs::body() const { return typeAndOptionalDex(type, dex); }

std::string AllPerpMetas::body() const { return typeOnly(type); }

std::string PerpDexs::body() const { return typeOnly(type); }

std::string PerpDexLimits::body() const { return withType(type).add("dex", dex).str(); }

std::string PerpDexStatus::body() const { return withType(type).add("dex", dex).str(); }

std::string PerpsAtOpenInterestCap::body() const { return typeAndOptionalDex(type, dex); }

std::string PerpDeployAuctionStatus::body() const { return typeOnly(type); }

std::string PerpAnnotation::body() const { return withType(type).add("coin", coin).str(); }

std::string PerpCategories::body() const { return typeOnly(type); }

std::string PerpConciseAnnotations::body() const { return typeOnly(type); }

std::string FundingHistory::body() const
{
  return withType(type)
      .add("coin", coin)
      .add("startTime", startTime)
      .addOpt("endTime", endTime)
      .str();
}

std::string PredictedFundings::body() const { return typeOnly(type); }

std::string SpotMeta::body() const { return typeOnly(type); }

std::string SpotMetaAndAssetCtxs::body() const { return typeOnly(type); }

std::string SpotDeployState::body() const { return withType(type).add("user", user).str(); }

std::string SpotPairDeployAuctionStatus::body() const { return typeOnly(type); }

std::string TokenDetails::body() const { return withType(type).add("tokenId", tokenId).str(); }

std::string ExchangeStatus::body() const { return typeOnly(type); }

std::string MarginTable::body() const
{
  return withType(type).add("id", id).addIf(!dex.empty(), "dex", dex).str();
}

std::string MaxMarketOrderNtls::body() const { return typeOnly(type); }

std::string GossipPriorityAuctionStatus::body() const { return typeOnly(type); }

}  // namespace info

}  // namespace lrvx::hl
