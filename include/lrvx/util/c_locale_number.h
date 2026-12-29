/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * Reading and writing a double with a dot as the decimal separator, whatever
 * the locale of the process.
 *
 * std::stod, strtod and snprintf follow the C locale, which a program sets
 * with setlocale(LC_ALL, "") (Python: locale.setlocale(locale.LC_ALL, "")).
 * Under a locale that writes a comma (de_DE, fr_FR, ru_RU, ...) they read
 * "101.75" as 101 and write 0.5 as "0,5". Every place that reads a number
 * from a file, a CSV or a request calls these instead.
 *
 * strtodC is strtod in the "C" locale, through strtod_l (_strtod_l on
 * Windows) and a locale object made once, so it accepts exactly what strtod
 * accepts there: leading white space, a sign, an exponent, hex, inf and nan.
 * std::from_chars refuses " 100.5" and "+100.5", which strtod accepts, and its
 * double overload does not build on older macOS. Nothing here calls setlocale
 * or uselocale.
 */
#pragma once

#include <cerrno>
#include <charconv>
#include <clocale>
#include <cstddef>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <system_error>

#if defined(__APPLE__) || defined(__FreeBSD__)
#include <xlocale.h>
#endif

namespace lrvx::util
{

namespace detail
{

#if defined(_WIN32)
inline _locale_t cNumericLocale() noexcept
{
  static const _locale_t loc = _create_locale(LC_NUMERIC, "C");
  return loc;
}
#else
inline locale_t cNumericLocale() noexcept
{
  static const locale_t loc = newlocale(LC_NUMERIC_MASK, "C", static_cast<locale_t>(0));
  return loc;
}
#endif

}  // namespace detail

// strtod as it reads in the "C" locale: same accepted text, same `end`, same
// errno (ERANGE on overflow and underflow).
inline double strtodC(const char* s, char** end) noexcept
{
#if defined(_WIN32)
  return _strtod_l(s, end, detail::cNumericLocale());
#else
  return strtod_l(s, end, detail::cNumericLocale());
#endif
}

// std::stod read in the "C" locale: throws std::invalid_argument when no
// number starts the text and std::out_of_range when it does not fit, and
// stores in *idx how many characters were read. errno is left as it was.
inline double stodC(const std::string& s, std::size_t* idx = nullptr)
{
  const int savedErrno = errno;
  errno = 0;
  char* end = nullptr;
  const double v = strtodC(s.c_str(), &end);
  const int err = errno;
  errno = savedErrno;
  if (end == s.c_str())
  {
    throw std::invalid_argument("stod");
  }
  if (err == ERANGE)
  {
    throw std::out_of_range("stod");
  }
  if (idx != nullptr)
  {
    *idx = static_cast<std::size_t>(end - s.c_str());
  }
  return v;
}

// snprintf("%.*g", precision, v) with a dot: std::to_chars in the general
// format with a precision is defined as that printf form in the "C" locale.
inline std::string formatDoubleG(double v, int precision)
{
  char buf[64];
  const auto r = std::to_chars(buf, buf + sizeof(buf), v, std::chars_format::general, precision);
  if (r.ec != std::errc{})
  {
    throw std::length_error("formatDoubleG: no room for the number");
  }
  return std::string(buf, r.ptr);
}

// The shortest plain decimal that reads back as `v`: 100000, 0.1, never 1e+05.
inline std::string formatDouble(double v)
{
  char buf[400];  // the longest double takes 327: a sign, "0." and 324 decimals
  const auto r = std::to_chars(buf, buf + sizeof(buf), v, std::chars_format::fixed);
  if (r.ec != std::errc{})
  {
    throw std::length_error("formatDouble: no room for the number");
  }
  return std::string(buf, r.ptr);
}

}  // namespace lrvx::util
