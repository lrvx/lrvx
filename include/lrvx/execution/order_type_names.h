/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace lrvx
{

/// The names of lrvx::OrderType, indexed by its value: the one table for
/// handing an order type to user code as a string and for taking it back.
inline constexpr const char* kOrderTypeNamesLower[] = {
    "limit",
    "market",
    "stop_market",
    "stop_limit",
    "tp_market",
    "tp_limit",
    "trailing_stop",
    "iceberg",
};

inline constexpr std::size_t kOrderTypeNameCount =
    sizeof(kOrderTypeNamesLower) / sizeof(kOrderTypeNamesLower[0]);

inline const char* orderTypeNameLower(uint8_t code)
{
  return code < kOrderTypeNameCount ? kOrderTypeNamesLower[code] : "unknown";
}

/// Returns false and leaves *out untouched for an unrecognized name.
inline bool orderTypeCodeFromName(const std::string& name, uint8_t* out)
{
  for (std::size_t i = 0; i < kOrderTypeNameCount; ++i)
  {
    if (name == kOrderTypeNamesLower[i])
    {
      *out = static_cast<uint8_t>(i);
      return true;
    }
  }
  return false;
}

/// The accepted names, comma-separated, for an error message.
inline std::string orderTypeNameList()
{
  std::string out;
  for (std::size_t i = 0; i < kOrderTypeNameCount; ++i)
  {
    if (i != 0)
    {
      out += ", ";
    }
    out += kOrderTypeNamesLower[i];
  }
  return out;
}

/// The one wording for refusing an order-type string. It names what it was
/// handed and what it accepts, because the caller typed one of those and needs
/// to see the other.
inline std::string unknownOrderTypeMessage(const std::string& name)
{
  return "unknown order type '" + name + "'; expected one of: " + orderTypeNameList();
}

}  // namespace lrvx
