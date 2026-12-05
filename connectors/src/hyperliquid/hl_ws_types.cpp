/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx-connectors/hyperliquid/hl_ws_types.h"

#include "lrvx-connectors/hyperliquid/hl_ws_subscriptions.h"

#include <array>
#include <string>
#include <string_view>

namespace lrvx::hl
{

namespace
{

// Absent or null gives nullopt, as for an optional member of a field table.
template <typename T>
bool readOptional(simdjson::dom::object obj, std::string_view key, std::optional<T>& out,
                  std::string& err)
{
  simdjson::dom::element child;
  if (obj.at_key(key).get(child) != simdjson::SUCCESS)
  {
    out = std::nullopt;
    return true;
  }
  if (!decode(child, out, err))
  {
    detail::prefixKey(err, key);
    return false;
  }
  return true;
}

template <typename T>
bool readNullable(simdjson::dom::object obj, std::string_view key, NullableUpdate<T>& out,
                  std::string& err)
{
  out = NullableUpdate<T>{};
  simdjson::dom::element child;
  if (obj.at_key(key).get(child) != simdjson::SUCCESS)
  {
    return true;
  }
  out.sent = true;
  if (child.is_null())
  {
    return true;
  }
  if (!decode(child, out.value.emplace(), err))
  {
    detail::prefixKey(err, key);
    return false;
  }
  return true;
}

bool asObject(simdjson::dom::element e, simdjson::dom::object& obj, std::string& err)
{
  if (e.get(obj) != simdjson::SUCCESS)
  {
    err = detail::expected("object", e);
    return false;
  }
  return true;
}

template <typename T>
struct MemberOf;

template <typename C, typename M>
struct MemberOf<std::optional<M> C::*>
{
  using Class = C;
};

template <auto Member>
bool readMember(simdjson::dom::element e, typename MemberOf<decltype(Member)>::Class& out,
                std::string& err)
{
  return decode(e, (out.*Member).emplace(), err);
}

template <typename T>
struct KeyVariant
{
  std::string_view key;
  bool (*read)(simdjson::dom::element, T&, std::string&);
};

// Reads a union whose variant is named by the object's single key.
template <typename T, size_t N>
bool decodeSingleKey(simdjson::dom::element e, const std::array<KeyVariant<T>, N>& variants, T& out,
                     std::string& err)
{
  out = T{};
  simdjson::dom::object obj;
  if (!asObject(e, obj, err))
  {
    return false;
  }
  const size_t keys = obj.size();
  if (keys != 1)
  {
    err = "expected one key, got " + std::to_string(keys);
    return false;
  }
  const simdjson::dom::key_value_pair kv = *obj.begin();
  out.kind.assign(kv.key);
  for (const KeyVariant<T>& v : variants)
  {
    if (v.key != kv.key)
    {
      continue;
    }
    if (!v.read(kv.value, out, err))
    {
      detail::prefixKey(err, kv.key);
      return false;
    }
    return true;
  }
  out.raw.text = simdjson::minify(e);
  return true;
}

bool readCompressedL2(simdjson::dom::element e, WsL2& out, std::string& err)
{
  std::string_view text;
  if (e.get(text) != simdjson::SUCCESS)
  {
    err = detail::expected("string", e);
    return false;
  }
  out.compressed.emplace(text);
  Result<WsL2Diff> diff = inflateL2Diff(text);
  if (!diff.ok())
  {
    err = std::move(diff.error);
    return false;
  }
  out.diff = std::move(diff.value);
  return true;
}

constexpr std::array<KeyVariant<WsL2>, 3> kL2Variants{{
    {"s", readMember<&WsL2::snapshot>},
    {"u", readMember<&WsL2::diff>},
    {"c", readCompressedL2},
}};

constexpr std::array<KeyVariant<WsOutcomeMetaUpdate>, 4> kOutcomeMetaVariants{{
    {"outcomeCreated", readMember<&WsOutcomeMetaUpdate::outcomeCreated>},
    {"outcomeSettled", readMember<&WsOutcomeMetaUpdate::outcomeSettled>},
    {"questionUpdated", readMember<&WsOutcomeMetaUpdate::questionUpdated>},
    {"questionSettled", readMember<&WsOutcomeMetaUpdate::questionSettled>},
}};

constexpr std::array<KeyVariant<WsUserEvent>, 6> kUserEventVariants{{
    {"fills", readMember<&WsUserEvent::fills>},
    {"funding", readMember<&WsUserEvent::funding>},
    {"liquidation", readMember<&WsUserEvent::liquidation>},
    {"nonUserCancel", readMember<&WsUserEvent::nonUserCancel>},
    {"twapHistory", readMember<&WsUserEvent::twapHistory>},
    {"twapSliceFills", readMember<&WsUserEvent::twapSliceFills>},
}};

}  // namespace

bool hlDecode(simdjson::dom::element e, WsFastAssetCtx& out, std::string& err)
{
  out = WsFastAssetCtx{};
  simdjson::dom::object obj;
  return asObject(e, obj, err) && readOptional(obj, "markPx", out.markPx, err) &&
         readNullable(obj, "midPx", out.midPx, err);
}

bool hlDecode(simdjson::dom::element e, WsPerpAssetCtxDiff& out, std::string& err)
{
  out = WsPerpAssetCtxDiff{};
  simdjson::dom::object obj;
  return asObject(e, obj, err) && readOptional(obj, "funding", out.funding, err) &&
         readOptional(obj, "openInterest", out.openInterest, err) &&
         readOptional(obj, "prevDayPx", out.prevDayPx, err) &&
         readOptional(obj, "dayNtlVlm", out.dayNtlVlm, err) &&
         readNullable(obj, "premium", out.premium, err) &&
         readOptional(obj, "oraclePx", out.oraclePx, err) &&
         readOptional(obj, "markPx", out.markPx, err) &&
         readNullable(obj, "midPx", out.midPx, err) &&
         readNullable(obj, "impactPxs", out.impactPxs, err) &&
         readOptional(obj, "dayBaseVlm", out.dayBaseVlm, err);
}

bool hlDecode(simdjson::dom::element e, WsSpotAssetCtxDiff& out, std::string& err)
{
  out = WsSpotAssetCtxDiff{};
  simdjson::dom::object obj;
  return asObject(e, obj, err) && readOptional(obj, "prevDayPx", out.prevDayPx, err) &&
         readOptional(obj, "dayNtlVlm", out.dayNtlVlm, err) &&
         readOptional(obj, "markPx", out.markPx, err) &&
         readNullable(obj, "midPx", out.midPx, err) &&
         readOptional(obj, "circulatingSupply", out.circulatingSupply, err) &&
         readOptional(obj, "totalSupply", out.totalSupply, err) &&
         readOptional(obj, "dayBaseVlm", out.dayBaseVlm, err);
}

bool hlDecode(simdjson::dom::element e, WsL2& out, std::string& err)
{
  return decodeSingleKey(e, kL2Variants, out, err);
}

bool hlDecode(simdjson::dom::element e, WsOutcomeMetaUpdate& out, std::string& err)
{
  return decodeSingleKey(e, kOutcomeMetaVariants, out, err);
}

bool hlDecode(simdjson::dom::element e, WsUserEvent& out, std::string& err)
{
  return decodeSingleKey(e, kUserEventVariants, out, err);
}

}  // namespace lrvx::hl
