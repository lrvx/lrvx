/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/error/lrvx_error.h"

#include <cstdint>
#include <string>

// Trading calendar: when is a market open? Crypto runs 24/7; equities and
// futures trade only during a session. A backtest that fills an equity order at
// 3am is fiction, so the harness consults a calendar before submitting.
//
// The session is expressed in UTC minutes-of-day plus a weekday mask, so it is
// deterministic and needs no timezone database. DST is intentionally out of
// scope: usEquityRegularHours() encodes the EST window (UTC-5); for a
// DST-exact backtest, build an explicit session() per period.

namespace lrvx
{

class TradingCalendar
{
 public:
  // Default: 24/7 (crypto).
  TradingCalendar() = default;

  static TradingCalendar always() { return TradingCalendar(); }

  // A weekday session window in UTC minutes-of-day [openMinUtc, closeMinUtc),
  // active on weekdayMask (bit 0 = Sunday, bit 1 = Monday, ... bit 6 = Saturday).
  // When the close is earlier than the open, the session goes on into the next
  // day. The mask means the day on which the session opens: with Monday to
  // Friday, 22:00-05:00 is open early on Saturday, and closed early on Monday.
  // Throws when open and close are equal, when the open is outside 0 to 1439, or
  // the close outside 0 to 1440.
  static TradingCalendar session(int openMinUtc, int closeMinUtc, uint8_t weekdayMask)
  {
    if (openMinUtc < 0 || openMinUtc > 1439 || closeMinUtc < 0 || closeMinUtc > 1440 ||
        openMinUtc == closeMinUtc)
    {
      throw LrvxError("E_VAL_002",
                      "TradingCalendar::session: open must be from 0 to 1439, close from 0 to 1440, "
                      "and they must differ, got open=" +
                          std::to_string(openMinUtc) + ", close=" + std::to_string(closeMinUtc));
    }
    TradingCalendar c;
    c._always = false;
    c._openMin = openMinUtc;
    c._closeMin = closeMinUtc;
    c._weekdayMask = weekdayMask;
    return c;
  }

  // US equity regular hours: 09:30-16:00 ET, Monday-Friday. Encoded in UTC as
  // 14:30-21:00 (EST, UTC-5). 0x3E = Mon..Fri.
  static TradingCalendar usEquityRegularHours() { return session(14 * 60 + 30, 21 * 60, 0x3E); }

  bool isAlwaysOpen() const { return _always; }

  // True when the market is open at the given UTC timestamp (nanoseconds since
  // the Unix epoch). A 24/7 calendar is always open; a session calendar checks
  // the minute-of-day window and the weekday on which that session opened.
  bool isOpen(int64_t tsNs) const
  {
    if (_always)
    {
      return true;
    }
    if (tsNs < 0)
    {
      return false;
    }
    constexpr int64_t kNsPerDay = 86'400'000'000'000LL;
    constexpr int64_t kNsPerMinute = 60'000'000'000LL;
    const int64_t days = tsNs / kNsPerDay;
    const int64_t minuteOfDay = (tsNs % kNsPerDay) / kNsPerMinute;
    // 1970-01-01 was a Thursday; with Sunday = 0 that is weekday 4.
    const int dow = static_cast<int>(((days % 7) + 4) % 7);
    if (_openMin < _closeMin)
    {
      return opensOn(dow) && minuteOfDay >= _openMin && minuteOfDay < _closeMin;
    }
    // Over midnight: the evening of today's session, or the rest of yesterday's.
    return (minuteOfDay >= _openMin && opensOn(dow)) ||
           (minuteOfDay < _closeMin && opensOn((dow + 6) % 7));
  }

 private:
  bool opensOn(int dow) const { return (_weekdayMask & (1u << dow)) != 0; }

  bool _always{true};
  int _openMin{0};
  int _closeMin{1440};
  uint8_t _weekdayMask{0x7F};
};

}  // namespace lrvx
