/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx-connectors/hyperliquid/hl_exchange_types.h"

#include <string>
#include <string_view>

namespace lrvx::hl
{

namespace
{

// Decodes the value under key into a fresh T held by slot. A failure is
// reported under the key, and slot is left empty.
template <typename T>
bool decodeVariant(simdjson::dom::element value, std::string_view key, std::optional<T>& slot,
                   std::string& err)
{
  slot.emplace();
  if (!decode(value, *slot, err))
  {
    slot.reset();
    detail::prefixKey(err, key);
    return false;
  }
  return true;
}

}  // namespace

bool hlDecode(simdjson::dom::element e, OrderStatus& out, std::string& err)
{
  out = OrderStatus{};
  std::string_view text;
  if (e.get(text) == simdjson::SUCCESS)
  {
    out.state = std::string{text};
    return true;
  }
  simdjson::dom::object obj;
  if (e.get(obj) != simdjson::SUCCESS)
  {
    err = detail::expected("order status", e);
    return false;
  }
  simdjson::dom::element child;
  if (obj.at_key("resting").get(child) == simdjson::SUCCESS)
  {
    return decodeVariant(child, "resting", out.resting, err);
  }
  if (obj.at_key("filled").get(child) == simdjson::SUCCESS)
  {
    return decodeVariant(child, "filled", out.filled, err);
  }
  if (obj.at_key("error").get(child) == simdjson::SUCCESS)
  {
    return decodeVariant(child, "error", out.error, err);
  }
  err = "unknown order status";
  return false;
}

bool hlDecode(simdjson::dom::element e, CancelStatus& out, std::string& err)
{
  out = CancelStatus{};
  std::string_view text;
  if (e.get(text) == simdjson::SUCCESS)
  {
    if (text == "success")
    {
      out.success = true;
      return true;
    }
    err = "unknown cancel status";
    return false;
  }
  simdjson::dom::object obj;
  if (e.get(obj) != simdjson::SUCCESS)
  {
    err = detail::expected("cancel status", e);
    return false;
  }
  simdjson::dom::element child;
  if (obj.at_key("error").get(child) != simdjson::SUCCESS)
  {
    err = "unknown cancel status";
    return false;
  }
  if (!decode(child, out.error, err))
  {
    out.error.clear();
    detail::prefixKey(err, "error");
    return false;
  }
  return true;
}

bool hlDecode(simdjson::dom::element e, TwapOrderStatus& out, std::string& err)
{
  out = TwapOrderStatus{};
  simdjson::dom::object obj;
  if (e.get(obj) != simdjson::SUCCESS)
  {
    err = detail::expected("twap status", e);
    return false;
  }
  simdjson::dom::element child;
  if (obj.at_key("running").get(child) == simdjson::SUCCESS)
  {
    return decodeVariant(child, "running", out.running, err);
  }
  if (obj.at_key("error").get(child) == simdjson::SUCCESS)
  {
    return decodeVariant(child, "error", out.error, err);
  }
  err = "unknown twap status";
  return false;
}

bool hlDecode(simdjson::dom::element e, CreateSubAccountResponse& out, std::string& err)
{
  std::string_view text;
  if (e.get(text) != simdjson::SUCCESS)
  {
    out = CreateSubAccountResponse{};
    err = detail::expected("string", e);
    return false;
  }
  out.subAccountUser = std::string{text};
  return true;
}

}  // namespace lrvx::hl
