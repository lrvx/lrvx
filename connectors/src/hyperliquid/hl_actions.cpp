/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx-connectors/hyperliquid/hl_actions.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

namespace lrvx::hl
{

namespace
{

template <typename T>
Decimal fixedPointText(T value)
{
  static_assert(T::Scale > 1);
  constexpr uint64_t kScale = static_cast<uint64_t>(T::Scale);
  constexpr int kDigits = []
  {
    int n = 0;
    for (uint64_t s = kScale; s > 1; s /= 10)
    {
      ++n;
    }
    return n;
  }();

  const int64_t raw = value.raw();
  if (raw != 0 && value.scale() != T::Scale)
  {
    return Decimal{};
  }
  // Negating INT64_MIN overflows, so the magnitude is taken in unsigned.
  const uint64_t magnitude =
      raw < 0 ? uint64_t{0} - static_cast<uint64_t>(raw) : static_cast<uint64_t>(raw);

  std::string text;
  if (raw < 0)
  {
    text.push_back('-');
  }
  text += std::to_string(magnitude / kScale);

  uint64_t fraction = magnitude % kScale;
  if (fraction != 0)
  {
    std::array<char, kDigits> digits{};
    for (int i = kDigits - 1; i >= 0; --i)
    {
      digits[i] = static_cast<char>('0' + fraction % 10);
      fraction /= 10;
    }
    int used = kDigits;
    while (digits[used - 1] == '0')
    {
      --used;
    }
    text.push_back('.');
    text.append(digits.data(), static_cast<size_t>(used));
  }
  return Decimal{std::move(text)};
}

// The venue parses addresses (and client order ids) as bytes and lowercases
// them before hashing, so a signature over any other case recovers another
// signer.
std::string lower(std::string_view s)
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

void addUserSignedTail(JsonObject& o, const ActionContext& ctx)
{
  o.add("signatureChainId", ctx.signatureChainId);
  o.add("hyperliquidChain", ctx.hyperliquidChain());
}

std::string_view tifText(action::Tif tif)
{
  switch (tif)
  {
    case action::Tif::Alo:
      return "Alo";
    case action::Tif::Ioc:
      return "Ioc";
    case action::Tif::Gtc:
      return "Gtc";
  }
  return "Gtc";
}

std::string_view groupingText(action::Grouping g)
{
  switch (g)
  {
    case action::Grouping::Na:
      return "na";
    case action::Grouping::NormalTpsl:
      return "normalTpsl";
    case action::Grouping::PositionTpsl:
      return "positionTpsl";
  }
  return "na";
}

std::string orderTypeJson(const action::OrderType& type)
{
  if (const auto* limit = std::get_if<action::LimitOrderType>(&type))
  {
    return JsonObject{}.addRaw("limit", JsonObject{}.add("tif", tifText(limit->tif)).str()).str();
  }
  const auto& trigger = std::get<action::TriggerOrderType>(type);
  return JsonObject{}
      .addRaw("trigger", JsonObject{}
                             .add("isMarket", trigger.isMarket)
                             .add("triggerPx", trigger.triggerPx)
                             .add("tpsl", trigger.tpsl == action::Tpsl::Tp ? "tp" : "sl")
                             .str())
      .str();
}

std::string orderWireJson(const action::OrderWire& o)
{
  JsonObject w;
  w.add("a", o.asset)
      .add("b", o.isBuy)
      .add("p", o.price)
      .add("s", o.size)
      .add("r", o.reduceOnly)
      .addRaw("t", orderTypeJson(o.type));
  if (o.cloid)
  {
    w.add("c", lower(*o.cloid));
  }
  return w.str();
}

void addOid(JsonObject& o, const action::OidOrCloid& oid)
{
  if (const auto* id = std::get_if<uint64_t>(&oid))
  {
    o.add("oid", *id);
  }
  else
  {
    o.add("oid", lower(std::get<std::string>(oid)));
  }
}

std::string builderJson(const action::Builder& b)
{
  JsonObject o;
  o.add("b", lower(b.address)).add("f", b.fee);
  if (!b.subBuilders.empty())
  {
    JsonArray subs;
    for (const action::SubBuilder& sub : b.subBuilders)
    {
      subs.addRaw(JsonObject{}.add("b", lower(sub.address)).add("s", sub.share).str());
    }
    o.addRaw("s", subs.str());
  }
  return o.str();
}

std::string_view abstractionName(action::Abstraction a)
{
  switch (a)
  {
    case action::Abstraction::Disabled:
      return "disabled";
    case action::Abstraction::UnifiedAccount:
      return "unifiedAccount";
    case action::Abstraction::PortfolioMargin:
      return "portfolioMargin";
  }
  return "disabled";
}

std::string_view abstractionCode(action::Abstraction a)
{
  switch (a)
  {
    case action::Abstraction::Disabled:
      return "i";
    case action::Abstraction::UnifiedAccount:
      return "u";
    case action::Abstraction::PortfolioMargin:
      return "p";
  }
  return "i";
}

void addOptionalDecimal(JsonObject& o, std::string_view key, const std::optional<Decimal>& value)
{
  if (value)
  {
    o.add(key, *value);
  }
  else
  {
    o.addNull(key);
  }
}

using Problem = std::optional<std::string>;

Problem problem(std::string_view member, std::string_view what, std::string_view got)
{
  std::string out{member};
  out += ' ';
  out += what;
  out += ": \"";
  out += got;
  out += '"';
  return out;
}

bool hasNonzeroDigit(std::string_view text)
{
  for (char c : text)
  {
    if (c >= '1' && c <= '9')
    {
      return true;
    }
  }
  return false;
}

Problem notDecimal(std::string_view member, const Decimal& d)
{
  return d.valid() ? Problem{} : problem(member, "is not a decimal", d.text());
}

Problem notPositive(std::string_view member, const Decimal& d)
{
  if (Problem p = notDecimal(member, d))
  {
    return p;
  }
  return d.text().front() != '-' && hasNonzeroDigit(d.text())
             ? Problem{}
             : problem(member, "must be positive", d.text());
}

Problem negative(std::string_view member, const Decimal& d)
{
  if (Problem p = notDecimal(member, d))
  {
    return p;
  }
  return d.text().front() == '-' && hasNonzeroDigit(d.text())
             ? problem(member, "must not be negative", d.text())
             : Problem{};
}

bool isHex(char c)
{
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

bool prefixedHex(std::string_view s, size_t digits)
{
  if (s.size() != digits + 2 || s[0] != '0' || (s[1] != 'x' && s[1] != 'X'))
  {
    return false;
  }
  for (char c : s.substr(2))
  {
    if (!isHex(c))
    {
      return false;
    }
  }
  return true;
}

Problem notAddress(std::string_view member, std::string_view s)
{
  return prefixedHex(s, 40) ? Problem{}
                            : problem(member, "is not an address (0x and 40 hex digits)", s);
}

Problem notCloid(std::string_view member, std::string_view s)
{
  return prefixedHex(s, 32) ? Problem{}
                            : problem(member, "is not a client order id (0x and 32 hex digits)", s);
}

Problem emptyText(std::string_view member, std::string_view s)
{
  return s.empty() ? problem(member, "is empty", s) : Problem{};
}

Problem emptyList(std::string_view member, size_t size)
{
  return size == 0 ? Problem{std::string{member} + " is empty"} : Problem{};
}

std::string indexed(std::string_view member, size_t i)
{
  return std::string{member} + "[" + std::to_string(i) + "]";
}

// sizeMayBeZero: an order of a positionTpsl action, where "0" is the whole
// position.
Problem wireProblem(const std::string& prefix, const action::OrderWire& w, bool sizeMayBeZero)
{
  if (Problem p = notPositive(prefix + "price", w.price))
  {
    return p;
  }
  if (Problem p =
          sizeMayBeZero ? negative(prefix + "size", w.size) : notPositive(prefix + "size", w.size))
  {
    return p;
  }
  if (const auto* trigger = std::get_if<action::TriggerOrderType>(&w.type))
  {
    if (Problem p = notPositive(prefix + "triggerPx", trigger->triggerPx))
    {
      return p;
    }
  }
  if (w.cloid)
  {
    return notCloid(prefix + "cloid", *w.cloid);
  }
  return std::nullopt;
}

Problem oidProblem(const std::string& member, const action::OidOrCloid& oid)
{
  if (const auto* cloid = std::get_if<std::string>(&oid))
  {
    return notCloid(member, *cloid);
  }
  return std::nullopt;
}

Problem builderProblem(const action::Builder& b)
{
  if (Problem p = notAddress("builder.address", b.address))
  {
    return p;
  }
  constexpr int kMaxBuilderFee = 1000;
  if (b.fee < 0 || b.fee > kMaxBuilderFee)
  {
    return problem("builder.fee", "is not within 0..1000 tenths of a basis point (1%)",
                   std::to_string(b.fee));
  }
  for (size_t i = 0; i < b.subBuilders.size(); ++i)
  {
    if (Problem p =
            notAddress(indexed("builder.subBuilders", i) + ".address", b.subBuilders[i].address))
    {
      return p;
    }
  }
  return std::nullopt;
}

// A positive decimal followed by "%", as the venue writes a percent.
bool isPercent(std::string_view s)
{
  if (s.size() < 2 || s.back() != '%')
  {
    return false;
  }
  const std::string_view number = s.substr(0, s.size() - 1);
  return Decimal::isDecimal(number) && number.front() != '-' && hasNonzeroDigit(number);
}

uint64_t wallClockMs()
{
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::system_clock::now().time_since_epoch())
                                   .count());
}

std::string withType(std::string_view type) { return JsonObject{}.add("type", type).str(); }

}  // namespace

Decimal wireDecimal(Price value) { return fixedPointText(value); }

Decimal wireDecimal(Quantity value) { return fixedPointText(value); }

namespace action
{

std::string Order::json(const ActionContext&) const
{
  JsonArray wires;
  for (const OrderWire& o : orders)
  {
    wires.addRaw(orderWireJson(o));
  }
  JsonObject a;
  a.add("type", type).addRaw("orders", wires.str());
  if (const auto* g = std::get_if<Grouping>(&grouping))
  {
    a.add("grouping", groupingText(*g));
  }
  else
  {
    a.addRaw("grouping", JsonObject{}.add("p", std::get<OrderPriority>(grouping).p).str());
  }
  if (builder)
  {
    a.addRaw("builder", builderJson(*builder));
  }
  return a.str();
}

std::string Cancel::json(const ActionContext&) const
{
  JsonArray list;
  for (const CancelWire& c : cancels)
  {
    list.addRaw(JsonObject{}.add("a", c.asset).add("o", c.oid).str());
  }
  return JsonObject{}.add("type", type).addRaw("cancels", list.str()).addIf(fast, "f", true).str();
}

std::string CancelByCloid::json(const ActionContext&) const
{
  JsonArray list;
  for (const CancelByCloidWire& c : cancels)
  {
    list.addRaw(JsonObject{}.add("asset", c.asset).add("cloid", lower(c.cloid)).str());
  }
  return JsonObject{}.add("type", type).addRaw("cancels", list.str()).addIf(fast, "f", true).str();
}

std::string ScheduleCancel::json(const ActionContext&) const
{
  return JsonObject{}.add("type", type).addOpt("time", time).str();
}

std::string Modify::json(const ActionContext&) const
{
  JsonObject a;
  a.add("type", type);
  addOid(a, oid);
  a.addRaw("order", orderWireJson(order)).addIf(alwaysPlace, "a", true);
  return a.str();
}

std::string BatchModify::json(const ActionContext&) const
{
  JsonArray list;
  for (const ModifyWire& m : modifies)
  {
    JsonObject one;
    addOid(one, m.oid);
    one.addRaw("order", orderWireJson(m.order));
    list.addRaw(one.str());
  }
  return JsonObject{}
      .add("type", type)
      .addRaw("modifies", list.str())
      .addIf(alwaysPlace, "a", true)
      .str();
}

std::string TwapOrder::json(const ActionContext&) const
{
  return JsonObject{}
      .add("type", type)
      .addRaw("twap", JsonObject{}
                          .add("a", asset)
                          .add("b", isBuy)
                          .add("s", size)
                          .add("r", reduceOnly)
                          .add("m", minutes)
                          .add("t", randomize)
                          .str())
      .str();
}

std::string TwapCancel::json(const ActionContext&) const
{
  return JsonObject{}.add("type", type).add("a", asset).add("t", twapId).str();
}

std::string TrailingStop::json(const ActionContext&) const
{
  JsonObject r;
  if (const auto* pct = std::get_if<RetracementPct>(&retracement))
  {
    r.add("pct", pct->pct);
  }
  else
  {
    r.add("px", std::get<RetracementPx>(retracement).px);
  }
  JsonObject a;
  a.add("type", type)
      .add("asset", asset)
      .add("isBuy", isBuy)
      .add("sz", sz)
      .add("reduceOnly", reduceOnly)
      .addRaw("retracement", r.str());
  addOptionalDecimal(a, "activationPx", activationPx);
  return a.str();
}

std::string UpdateLeverage::json(const ActionContext&) const
{
  return JsonObject{}
      .add("type", type)
      .add("asset", asset)
      .add("isCross", isCross)
      .add("leverage", leverage)
      .str();
}

std::string UpdateIsolatedMargin::json(const ActionContext&) const
{
  return JsonObject{}
      .add("type", type)
      .add("asset", asset)
      .add("isBuy", isBuy)
      .add("ntli", ntli)
      .str();
}

std::string TopUpIsolatedOnlyMargin::json(const ActionContext&) const
{
  return JsonObject{}.add("type", type).add("asset", asset).add("leverage", leverage).str();
}

std::string SendAsset::json(const ActionContext& ctx) const
{
  JsonObject a;
  a.add("type", type)
      .add("destination", lower(destination))
      .add("sourceDex", sourceDex)
      .add("destinationDex", destinationDex)
      .add("token", token)
      .add("amount", amount)
      .add("fromSubAccount", lower(fromSubAccount))
      .add("nonce", ctx.nonceMs);
  addUserSignedTail(a, ctx);
  return a.str();
}

std::span<const TypedField> SendAsset::fields()
{
  static constexpr std::array<TypedField, 8> kFields{{{"hyperliquidChain", "string"},
                                                      {"destination", "string"},
                                                      {"sourceDex", "string"},
                                                      {"destinationDex", "string"},
                                                      {"token", "string"},
                                                      {"amount", "string"},
                                                      {"fromSubAccount", "string"},
                                                      {"nonce", "uint64"}}};
  return kFields;
}

std::string AgentSendAsset::json(const ActionContext& ctx) const
{
  return JsonObject{}
      .add("type", type)
      .add("destination", lower(destination))
      .add("sourceDex", sourceDex)
      .add("destinationDex", destinationDex)
      .add("token", token)
      .add("amount", amount)
      .add("fromSubAccount", lower(fromSubAccount))
      .add("nonce", ctx.nonceMs)
      .str();
}

std::string SendToEvmWithData::json(const ActionContext& ctx) const
{
  const bool hex = addressEncoding == AddressEncoding::Hex;
  JsonObject a;
  a.add("type", type);
  addUserSignedTail(a, ctx);
  a.add("token", token)
      .add("amount", amount)
      .add("sourceDex", sourceDex)
      .add("destinationRecipient", hex ? lower(destinationRecipient) : destinationRecipient)
      .add("addressEncoding", hex ? "hex" : "base58")
      .add("destinationChainId", destinationChainId)
      .add("gasLimit", gasLimit)
      .add("data", data)
      .add("nonce", ctx.nonceMs);
  return a.str();
}

std::span<const TypedField> SendToEvmWithData::fields()
{
  static constexpr std::array<TypedField, 10> kFields{{{"hyperliquidChain", "string"},
                                                       {"token", "string"},
                                                       {"amount", "string"},
                                                       {"sourceDex", "string"},
                                                       {"destinationRecipient", "string"},
                                                       {"addressEncoding", "string"},
                                                       {"destinationChainId", "uint32"},
                                                       {"gasLimit", "uint64"},
                                                       {"data", "bytes"},
                                                       {"nonce", "uint64"}}};
  return kFields;
}

std::string UsdSend::json(const ActionContext& ctx) const
{
  JsonObject a;
  a.add("destination", lower(destination))
      .add("amount", amount)
      .add("time", ctx.nonceMs)
      .add("type", type);
  addUserSignedTail(a, ctx);
  return a.str();
}

std::span<const TypedField> UsdSend::fields()
{
  static constexpr std::array<TypedField, 4> kFields{{{"hyperliquidChain", "string"},
                                                      {"destination", "string"},
                                                      {"amount", "string"},
                                                      {"time", "uint64"}}};
  return kFields;
}

std::string SpotSend::json(const ActionContext& ctx) const
{
  JsonObject a;
  a.add("destination", lower(destination))
      .add("amount", amount)
      .add("token", token)
      .add("time", ctx.nonceMs)
      .add("type", type);
  addUserSignedTail(a, ctx);
  return a.str();
}

std::span<const TypedField> SpotSend::fields()
{
  static constexpr std::array<TypedField, 5> kFields{{{"hyperliquidChain", "string"},
                                                      {"destination", "string"},
                                                      {"token", "string"},
                                                      {"amount", "string"},
                                                      {"time", "uint64"}}};
  return kFields;
}

std::string Withdraw3::json(const ActionContext& ctx) const
{
  JsonObject a;
  a.add("destination", lower(destination))
      .add("amount", amount)
      .add("time", ctx.nonceMs)
      .add("type", type);
  addUserSignedTail(a, ctx);
  return a.str();
}

std::span<const TypedField> Withdraw3::fields()
{
  static constexpr std::array<TypedField, 4> kFields{{{"hyperliquidChain", "string"},
                                                      {"destination", "string"},
                                                      {"amount", "string"},
                                                      {"time", "uint64"}}};
  return kFields;
}

std::string UsdClassTransfer::json(const ActionContext& ctx) const
{
  std::string amountText = amount.text();
  if (subaccount && !subaccount->empty())
  {
    amountText += " subaccount:";
    amountText += lower(*subaccount);
  }
  JsonObject a;
  a.add("type", type).add("amount", amountText).add("toPerp", toPerp).add("nonce", ctx.nonceMs);
  addUserSignedTail(a, ctx);
  return a.str();
}

std::span<const TypedField> UsdClassTransfer::fields()
{
  static constexpr std::array<TypedField, 4> kFields{{{"hyperliquidChain", "string"},
                                                      {"amount", "string"},
                                                      {"toPerp", "bool"},
                                                      {"nonce", "uint64"}}};
  return kFields;
}

std::string VaultTransfer::json(const ActionContext&) const
{
  return JsonObject{}
      .add("type", type)
      .add("vaultAddress", lower(vaultAddress))
      .add("isDeposit", isDeposit)
      .add("usd", usd)
      .str();
}

std::string Hip3LiquidatorTransfer::json(const ActionContext&) const
{
  return JsonObject{}
      .add("type", type)
      .add("dex", dex)
      .add("ntl", ntl)
      .add("isDeposit", isDeposit)
      .str();
}

std::string CreateSubAccount::json(const ActionContext&) const
{
  return JsonObject{}.add("type", type).add("name", name).str();
}

std::string SubAccountTransfer::json(const ActionContext&) const
{
  return JsonObject{}
      .add("type", type)
      .add("subAccountUser", lower(subAccountUser))
      .add("isDeposit", isDeposit)
      .add("usd", usd)
      .str();
}

std::string SubAccountSpotTransfer::json(const ActionContext&) const
{
  return JsonObject{}
      .add("type", type)
      .add("subAccountUser", lower(subAccountUser))
      .add("isDeposit", isDeposit)
      .add("token", token)
      .add("amount", amount)
      .str();
}

std::string CDeposit::json(const ActionContext& ctx) const
{
  JsonObject a;
  a.add("type", type);
  addUserSignedTail(a, ctx);
  a.add("wei", wei).add("nonce", ctx.nonceMs);
  return a.str();
}

std::span<const TypedField> CDeposit::fields()
{
  static constexpr std::array<TypedField, 3> kFields{
      {{"hyperliquidChain", "string"}, {"wei", "uint64"}, {"nonce", "uint64"}}};
  return kFields;
}

std::string CDeposit2::json(const ActionContext&) const
{
  return JsonObject{}.add("type", type).add("wei", wei).str();
}

std::string CWithdraw::json(const ActionContext& ctx) const
{
  JsonObject a;
  a.add("type", type);
  addUserSignedTail(a, ctx);
  a.add("wei", wei).add("nonce", ctx.nonceMs);
  return a.str();
}

std::span<const TypedField> CWithdraw::fields()
{
  static constexpr std::array<TypedField, 3> kFields{
      {{"hyperliquidChain", "string"}, {"wei", "uint64"}, {"nonce", "uint64"}}};
  return kFields;
}

std::string TokenDelegate::json(const ActionContext& ctx) const
{
  JsonObject a;
  a.add("validator", lower(validator))
      .add("wei", wei)
      .add("isUndelegate", isUndelegate)
      .add("nonce", ctx.nonceMs)
      .add("type", type);
  addUserSignedTail(a, ctx);
  return a.str();
}

std::span<const TypedField> TokenDelegate::fields()
{
  static constexpr std::array<TypedField, 5> kFields{{{"hyperliquidChain", "string"},
                                                      {"validator", "address"},
                                                      {"wei", "uint64"},
                                                      {"isUndelegate", "bool"},
                                                      {"nonce", "uint64"}}};
  return kFields;
}

std::string ClaimRewards::json(const ActionContext&) const { return withType(type); }

std::string ApproveAgent::json(const ActionContext& ctx) const
{
  JsonObject a;
  a.add("type", type)
      .add("agentAddress", lower(agentAddress))
      .add("agentName", agentName)
      .add("nonce", ctx.nonceMs);
  addUserSignedTail(a, ctx);
  return a.str();
}

std::span<const TypedField> ApproveAgent::fields()
{
  static constexpr std::array<TypedField, 4> kFields{{{"hyperliquidChain", "string"},
                                                      {"agentAddress", "address"},
                                                      {"agentName", "string"},
                                                      {"nonce", "uint64"}}};
  return kFields;
}

std::string ApproveBuilderFee::json(const ActionContext& ctx) const
{
  JsonObject a;
  a.add("maxFeeRate", maxFeeRate)
      .add("builder", lower(builder))
      .add("nonce", ctx.nonceMs)
      .add("type", type);
  addUserSignedTail(a, ctx);
  return a.str();
}

std::span<const TypedField> ApproveBuilderFee::fields()
{
  static constexpr std::array<TypedField, 4> kFields{{{"hyperliquidChain", "string"},
                                                      {"maxFeeRate", "string"},
                                                      {"builder", "address"},
                                                      {"nonce", "uint64"}}};
  return kFields;
}

std::string ReserveRequestWeight::json(const ActionContext&) const
{
  JsonObject a;
  a.add("type", type).add("weight", weight);
  if (destination)
  {
    a.add("destination", lower(*destination));
  }
  return a.str();
}

std::string Noop::json(const ActionContext&) const { return withType(type); }

std::string UserDexAbstraction::json(const ActionContext& ctx) const
{
  JsonObject a;
  a.add("type", type).add("user", lower(user)).add("enabled", enabled).add("nonce", ctx.nonceMs);
  addUserSignedTail(a, ctx);
  return a.str();
}

std::span<const TypedField> UserDexAbstraction::fields()
{
  static constexpr std::array<TypedField, 4> kFields{{{"hyperliquidChain", "string"},
                                                      {"user", "address"},
                                                      {"enabled", "bool"},
                                                      {"nonce", "uint64"}}};
  return kFields;
}

std::string AgentEnableDexAbstraction::json(const ActionContext&) const { return withType(type); }

std::string UserSetAbstraction::json(const ActionContext& ctx) const
{
  JsonObject a;
  a.add("type", type)
      .add("user", lower(user))
      .add("abstraction", abstractionName(abstraction))
      .add("nonce", ctx.nonceMs);
  addUserSignedTail(a, ctx);
  return a.str();
}

std::span<const TypedField> UserSetAbstraction::fields()
{
  static constexpr std::array<TypedField, 4> kFields{{{"hyperliquidChain", "string"},
                                                      {"user", "address"},
                                                      {"abstraction", "string"},
                                                      {"nonce", "uint64"}}};
  return kFields;
}

std::string AgentSetAbstraction::json(const ActionContext&) const
{
  return JsonObject{}.add("type", type).add("abstraction", abstractionCode(abstraction)).str();
}

std::string SetReferrer::json(const ActionContext&) const
{
  return JsonObject{}.add("type", type).add("code", code).str();
}

std::string EvmUserModify::json(const ActionContext&) const
{
  return JsonObject{}.add("type", type).add("usingBigBlocks", usingBigBlocks).str();
}

std::string SplitOutcome::json(const ActionContext&) const
{
  return JsonObject{}
      .add("type", type)
      .addRaw("splitOutcome", JsonObject{}.add("outcome", outcome).add("amount", amount).str())
      .str();
}

std::string MergeOutcome::json(const ActionContext&) const
{
  JsonObject inner;
  inner.add("outcome", outcome);
  addOptionalDecimal(inner, "amount", amount);
  return JsonObject{}.add("type", type).addRaw("mergeOutcome", inner.str()).str();
}

std::string MergeQuestion::json(const ActionContext&) const
{
  JsonObject inner;
  inner.add("question", question);
  addOptionalDecimal(inner, "amount", amount);
  return JsonObject{}.add("type", type).addRaw("mergeQuestion", inner.str()).str();
}

std::string NegateOutcome::json(const ActionContext&) const
{
  return JsonObject{}
      .add("type", type)
      .addRaw("negateOutcome", JsonObject{}
                                   .add("question", question)
                                   .add("outcome", outcome)
                                   .add("amount", amount)
                                   .str())
      .str();
}

std::string ValidatorL1Stream::json(const ActionContext&) const
{
  return JsonObject{}.add("type", type).add("riskFreeRate", riskFreeRate).str();
}

std::string AuthorizeAqav2Role::json(const ActionContext&) const
{
  return JsonObject{}
      .add("type", type)
      .add("token", token)
      .add("role", role == Aqav2Role::Technical ? "technical" : "treasury")
      .str();
}

std::string GossipPriorityBid::json(const ActionContext&) const
{
  return JsonObject{}
      .add("type", type)
      .add("slotId", slotId)
      .add("ip", ip)
      .add("maxGas", maxGas)
      .str();
}

std::optional<std::string> Order::validate() const
{
  if (Problem p = emptyList("orders", orders.size()))
  {
    return p;
  }
  const auto* g = std::get_if<Grouping>(&grouping);
  const bool positionTpsl = g && *g == Grouping::PositionTpsl;
  for (size_t i = 0; i < orders.size(); ++i)
  {
    if (Problem p = wireProblem(indexed("orders", i) + ".", orders[i], positionTpsl))
    {
      return p;
    }
  }
  return builder ? builderProblem(*builder) : std::nullopt;
}

std::optional<std::string> Cancel::validate() const { return emptyList("cancels", cancels.size()); }

std::optional<std::string> CancelByCloid::validate() const
{
  if (Problem p = emptyList("cancels", cancels.size()))
  {
    return p;
  }
  for (size_t i = 0; i < cancels.size(); ++i)
  {
    if (Problem p = notCloid(indexed("cancels", i) + ".cloid", cancels[i].cloid))
    {
      return p;
    }
  }
  return std::nullopt;
}

std::optional<std::string> ScheduleCancel::validate() const
{
  constexpr uint64_t kMinLeadMs = 5000;
  if (time && *time < wallClockMs() + kMinLeadMs)
  {
    return problem("time", "is not at least 5 s ahead", std::to_string(*time));
  }
  return std::nullopt;
}

std::optional<std::string> Modify::validate() const
{
  if (Problem p = oidProblem("oid", oid))
  {
    return p;
  }
  return wireProblem("order.", order, false);
}

std::optional<std::string> BatchModify::validate() const
{
  if (Problem p = emptyList("modifies", modifies.size()))
  {
    return p;
  }
  for (size_t i = 0; i < modifies.size(); ++i)
  {
    const std::string prefix = indexed("modifies", i);
    if (Problem p = oidProblem(prefix + ".oid", modifies[i].oid))
    {
      return p;
    }
    if (Problem p = wireProblem(prefix + ".order.", modifies[i].order, false))
    {
      return p;
    }
  }
  return std::nullopt;
}

std::optional<std::string> TwapOrder::validate() const
{
  if (Problem p = notPositive("size", size))
  {
    return p;
  }
  if (minutes < 5 || minutes > 1440)
  {
    return problem("minutes", "is not within 5..1440", std::to_string(minutes));
  }
  return std::nullopt;
}

std::optional<std::string> TrailingStop::validate() const
{
  if (Problem p = notPositive("sz", sz))
  {
    return p;
  }
  if (const auto* pct = std::get_if<RetracementPct>(&retracement))
  {
    if (!isPercent(pct->pct))
    {
      return problem("retracement", "is not a positive percent", pct->pct);
    }
  }
  else if (Problem p = notPositive("retracement", std::get<RetracementPx>(retracement).px))
  {
    return p;
  }
  return activationPx ? notPositive("activationPx", *activationPx) : std::nullopt;
}

std::optional<std::string> UpdateLeverage::validate() const
{
  return leverage < 1 ? problem("leverage", "is below 1", std::to_string(leverage)) : std::nullopt;
}

std::optional<std::string> UpdateIsolatedMargin::validate() const
{
  return ntli == 0 ? problem("ntli", "is 0", "0") : std::nullopt;
}

std::optional<std::string> TopUpIsolatedOnlyMargin::validate() const
{
  return notPositive("leverage", leverage);
}

std::optional<std::string> SendAsset::validate() const
{
  if (Problem p = notAddress("destination", destination))
  {
    return p;
  }
  if (Problem p = emptyText("token", token))
  {
    return p;
  }
  if (Problem p = notPositive("amount", amount))
  {
    return p;
  }
  return fromSubAccount.empty() ? std::nullopt : notAddress("fromSubAccount", fromSubAccount);
}

std::optional<std::string> AgentSendAsset::validate() const
{
  if (Problem p = notAddress("destination", destination))
  {
    return p;
  }
  if (Problem p = emptyText("token", token))
  {
    return p;
  }
  if (Problem p = notPositive("amount", amount))
  {
    return p;
  }
  return fromSubAccount.empty() ? std::nullopt : notAddress("fromSubAccount", fromSubAccount);
}

std::optional<std::string> SendToEvmWithData::validate() const
{
  if (Problem p = emptyText("token", token))
  {
    return p;
  }
  if (Problem p = notPositive("amount", amount))
  {
    return p;
  }
  if (Problem p = addressEncoding == AddressEncoding::Hex
                      ? notAddress("destinationRecipient", destinationRecipient)
                      : emptyText("destinationRecipient", destinationRecipient))
  {
    return p;
  }
  if (data.size() < 2 || data.size() % 2 != 0 || !prefixedHex(data, data.size() - 2))
  {
    return problem("data", "is not 0x and an even number of hex digits", data);
  }
  return std::nullopt;
}

std::optional<std::string> UsdSend::validate() const
{
  if (Problem p = notAddress("destination", destination))
  {
    return p;
  }
  return notPositive("amount", amount);
}

std::optional<std::string> SpotSend::validate() const
{
  if (Problem p = notAddress("destination", destination))
  {
    return p;
  }
  if (Problem p = emptyText("token", token))
  {
    return p;
  }
  return notPositive("amount", amount);
}

std::optional<std::string> Withdraw3::validate() const
{
  if (Problem p = notAddress("destination", destination))
  {
    return p;
  }
  return notPositive("amount", amount);
}

std::optional<std::string> UsdClassTransfer::validate() const
{
  if (Problem p = notPositive("amount", amount))
  {
    return p;
  }
  return subaccount ? notAddress("subaccount", *subaccount) : std::nullopt;
}

std::optional<std::string> VaultTransfer::validate() const
{
  if (Problem p = notAddress("vaultAddress", vaultAddress))
  {
    return p;
  }
  return usd == 0 ? problem("usd", "is 0", "0") : std::nullopt;
}

std::optional<std::string> Hip3LiquidatorTransfer::validate() const
{
  constexpr uint64_t kStep = 1'000'000'000;
  if (ntl == 0 || ntl % kStep != 0)
  {
    return problem("ntl", "is not a positive multiple of 1000000000", std::to_string(ntl));
  }
  return std::nullopt;
}

std::optional<std::string> SubAccountTransfer::validate() const
{
  if (Problem p = notAddress("subAccountUser", subAccountUser))
  {
    return p;
  }
  return usd == 0 ? problem("usd", "is 0", "0") : std::nullopt;
}

std::optional<std::string> SubAccountSpotTransfer::validate() const
{
  if (Problem p = notAddress("subAccountUser", subAccountUser))
  {
    return p;
  }
  if (Problem p = emptyText("token", token))
  {
    return p;
  }
  return notPositive("amount", amount);
}

}  // namespace action

}  // namespace lrvx::hl
