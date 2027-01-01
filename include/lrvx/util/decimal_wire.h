/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * Decimal <-> fixed-point wire helpers for text protocols. Parsing goes
 * straight from a decimal string into the engine's fixed-point raw value with
 * NO double round-trip: exponents, signs, excess precision, overflow, empty
 * and trailing garbage are all rejected rather than silently coerced. Printing
 * emits the exact minimal decimal (no trailing zeros, no fixed "%f" padding).
 *
 * Price::Scale and Quantity::Scale are the same power of ten, so one scale
 * serves both.
 *
 * These live in the core because both ends of a text session need them and the
 * two ends have to agree byte for byte: the venue codecs read and write decimals
 * on the server side, the FIX initiator (lrvx/connector/fix) on the client side.
 * A single implementation is what keeps them from drifting apart.
 */
#pragma once

#include "lrvx/common.h"

#include <charconv>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>

namespace lrvx::decwire
{

static_assert(Price::Scale == Quantity::Scale, "shared fixed-point scale");

inline constexpr int64_t kScale = Price::Scale;

// What a scale has to be: any other one has no exact decimal.
inline constexpr bool powerOfTen(int64_t v)
{
  while (v > 1 && v % 10 == 0)
  {
    v /= 10;
  }
  return v == 1;
}

// Digits after the point that a power-of-ten scale carries.
inline constexpr int fracDigitsOf(int64_t scale)
{
  int d = 0;
  for (; scale > 1; scale /= 10)
  {
    ++d;
  }
  return d;
}

inline constexpr int kFracDigits = fracDigitsOf(kScale);
inline constexpr int kMaxFracDigits = std::numeric_limits<int64_t>::digits10;

// Unsigned decimal string -> fixed-point raw at `scale`, a power of ten.
// Returns false on an empty string, a sign, an exponent, digits the scale
// cannot carry (zeros past it lose nothing and are read), trailing non-digits,
// or overflow.
inline bool parse(std::string_view t, int64_t& out, int64_t scale)
{
  constexpr uint64_t kMax = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
  const uint64_t unit = static_cast<uint64_t>(scale);
  size_t i = 0;
  uint64_t ip = 0;
  while (i < t.size() && t[i] >= '0' && t[i] <= '9')
  {
    const uint64_t digit = static_cast<uint64_t>(t[i] - '0');
    if (ip > (kMax - digit) / 10)
    {
      return false;
    }
    ip = ip * 10 + digit;
    ++i;
  }
  if (i == 0 || ip > kMax / unit)
  {
    return false;
  }
  uint64_t frac = 0;
  if (i < t.size() && t[i] == '.')
  {
    const size_t first = ++i;
    uint64_t place = unit;
    while (i < t.size() && t[i] >= '0' && t[i] <= '9')
    {
      const uint64_t digit = static_cast<uint64_t>(t[i] - '0');
      if (place == 1 && digit != 0)
      {
        return false;  // more precision than the fixed-point carries
      }
      place = place > 1 ? place / 10 : 1;
      frac += digit * place;
      ++i;
    }
    if (i == first)
    {
      return false;
    }
  }
  if (i != t.size())
  {
    return false;  // sign, exponent, or other trailing characters
  }
  const uint64_t scaled = ip * unit;
  if (scaled > kMax - frac)
  {
    return false;
  }
  out = static_cast<int64_t>(scaled + frac);
  return true;
}

inline bool parse(std::string_view t, int64_t& out) { return parse(t, out, kScale); }

inline void appendU64(std::string& o, uint64_t v)
{
  char buf[20];
  const auto r = std::to_chars(buf, buf + sizeof(buf), v);
  o.append(buf, static_cast<size_t>(r.ptr - buf));
}

// Append raw/scale as an exact minimal decimal (trailing zeros trimmed).
// `scale` is a power of ten.
inline void append(std::string& o, int64_t raw, int64_t scale)
{
  uint64_t u;
  if (raw < 0)
  {
    o.push_back('-');
    u = ~static_cast<uint64_t>(raw) + 1;
  }
  else
  {
    u = static_cast<uint64_t>(raw);
  }
  const uint64_t unit = static_cast<uint64_t>(scale);
  appendU64(o, u / unit);
  uint64_t frac = u % unit;
  if (frac != 0)
  {
    char digits[kMaxFracDigits];
    const int width = fracDigitsOf(scale);
    for (int d = width - 1; d >= 0; --d)
    {
      digits[d] = static_cast<char>('0' + frac % 10);
      frac /= 10;
    }
    int len = width;
    while (len > 0 && digits[len - 1] == '0')
    {
      --len;
    }
    o.push_back('.');
    o.append(digits, static_cast<size_t>(len));
  }
}

inline void append(std::string& o, int64_t raw) { append(o, raw, kScale); }

}  // namespace lrvx::decwire
