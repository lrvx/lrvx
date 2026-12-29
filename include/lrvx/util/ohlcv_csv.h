/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/common.h"
#include "lrvx/error/lrvx_error.h"
#include "lrvx/util/c_locale_number.h"

#include <array>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>

namespace lrvx::util
{

enum class CsvColumns
{
  CloseOnly,
  Ohlcv
};
enum class CsvHeader
{
  Skip,
  Detect
};

struct OhlcvCsvRow
{
  int64_t timestampNs{};
  double open{}, high{}, low{}, close{}, volume{};
};

namespace detail
{

// A raw CSV timestamp has no unit. Keep the existing s/ms/us/ns cutoffs,
// checking the multiplication before it can overflow. Never use this guess
// on an API argument that is already in nanoseconds.
inline int64_t csvTimestamp(const std::string& field)
{
  std::string_view text{field};
  // Float columns can write whole timestamps with a decimal suffix.
  // Strip only a nonempty run of zeros, without rounding through double.
  if (const auto dot = text.find('.'); dot != std::string_view::npos)
  {
    if (dot + 1 == text.size() || text.find_first_not_of('0', dot + 1) != std::string_view::npos)
    {
      throw std::invalid_argument("expected an integer timestamp");
    }
    text = text.substr(0, dot);
  }
  if (text.starts_with('+'))
  {
    text.remove_prefix(1);
    if (text.starts_with('-'))
    {
      throw std::invalid_argument("expected an integer timestamp");
    }
  }
  int64_t t = 0;
  const auto end = text.data() + text.size();
  const auto result = std::from_chars(text.data(), end, t);
  if (result.ec != std::errc{} || result.ptr != end)
  {
    throw std::invalid_argument("expected a 64-bit integer timestamp");
  }
  const int64_t scale = t < 1'000'000'000'000LL           ? 1'000'000'000
                        : t < 1'000'000'000'000'000LL     ? 1'000'000
                        : t < 1'000'000'000'000'000'000LL ? 1'000
                                                          : 1;
  if (t > std::numeric_limits<int64_t>::max() / scale ||
      t < std::numeric_limits<int64_t>::min() / scale)
  {
    throw std::out_of_range("timestamp outside nanosecond range");
  }
  return t * scale;
}

inline double csvNumber(const std::string& field, const char* name, bool volume = false)
{
  std::size_t used = 0;
  double value = 0;
  try
  {
    value = stodC(field, &used);
  }
  catch (const std::logic_error&)
  {
    throw std::invalid_argument(std::string("invalid ") + name);
  }
  if (used != field.size() || !std::isfinite(value))
  {
    throw std::invalid_argument(std::string("expected a finite number for ") + name);
  }
  // Decimal::fromDouble saturates on overflow, and tiny prices round to zero.
  const double scaled = value * (volume ? Volume::Scale : Price::Scale);
  if (scaled >= 0x1p63)
  {
    throw std::out_of_range(std::string(name) + " outside fixed-point range");
  }
  if (volume ? value < 0 : scaled < 0.5)
  {
    throw std::invalid_argument(volume ? "negative volume" : std::string(name) + " must round to a positive price");
  }
  return value;
}

}  // namespace detail

// Read only the columns the caller uses, but check the width first: a missing
// close must never shift the volume into its place. Ignore trailing columns.
template <typename OnBar>
void readOhlcvCsv(const std::string& path, CsvColumns columns, CsvHeader header, OnBar&& onBar)
{
  errno = 0;
  std::ifstream input{path};
  if (!input.is_open())
  {
    const int error = errno;
    std::string why = "cannot open '" + path + "'";
    if (error)
    {
      why += std::string(": ") + std::strerror(error);
    }
    throw LrvxError("E_IO_001", why);
  }

  constexpr auto space = " \t\r\n\v\f";
  std::string line;
  std::array<std::string, 6> fields;
  std::size_t lineNo = 0;
  std::size_t required = 6;
  bool detectHeader = header == CsvHeader::Detect;
  while (std::getline(input, line))
  {
    ++lineNo;
    if (line.find_first_not_of(space) == std::string::npos)
    {
      continue;
    }
    std::size_t count = 0;
    std::string_view rest(line);
    while (count < fields.size())
    {
      const auto comma = rest.find(',');
      const auto field = rest.substr(0, comma);
      const auto start = field.find_first_not_of(space);
      fields[count++].assign(start == std::string_view::npos
                                 ? std::string_view{}
                                 : field.substr(start, field.find_last_not_of(space) - start + 1));
      if (comma == std::string_view::npos)
      {
        break;
      }
      rest.remove_prefix(comma + 1);
    }
    // Skip consumes physical line 1, even when the blank-line check above
    // already skipped it. Detect examines the first nonempty line.
    if (lineNo == 1 && header == CsvHeader::Skip)
    {
      if (columns == CsvColumns::CloseOnly && count == 5)
      {
        required = 5;
      }
      continue;
    }
    if (detectHeader)
    {
      detectHeader = false;
      // QuickJS also accepts headerless files. Do not mistake a numeric
      // timestamp that overflowed for a header.
      const auto& ts = fields[0];
      if (!ts.empty() && ts.find_first_not_of("+-.0123456789") != std::string::npos)
      {
        continue;
      }
    }

    OhlcvCsvRow row;
    try
    {
      if (count < required)
      {
        throw std::invalid_argument("expected at least " + std::to_string(required) + " columns");
      }
      row.timestampNs = detail::csvTimestamp(fields[0]);
      if (columns == CsvColumns::Ohlcv)
      {
        row.open = detail::csvNumber(fields[1], "open");
        row.high = detail::csvNumber(fields[2], "high");
        row.low = detail::csvNumber(fields[3], "low");
      }
      row.close = detail::csvNumber(fields[4], "close");
      if (columns == CsvColumns::Ohlcv)
      {
        row.volume = detail::csvNumber(fields[5], "volume", true);
      }
    }
    catch (const std::logic_error& e)
    {
      // A byte limit can split a UTF-8 sequence. Bindings must still be
      // able to decode the diagnostic, even for an arbitrary input encoding.
      auto excerpt = line.substr(0, 120);
      for (char& c : excerpt)
      {
        if (c < ' ' || c > '~')
        {
          c = '?';
        }
      }
      throw LrvxError("E_VAL_002", "'" + path + "' line " + std::to_string(lineNo) +
                                       ": " + e.what() + ", got '" + excerpt + "'");
    }
    onBar(row);
  }
  if (input.bad())
  {
    throw LrvxError("E_IO_001", "cannot read '" + path + "' after line " + std::to_string(lineNo));
  }
}

}  // namespace lrvx::util
