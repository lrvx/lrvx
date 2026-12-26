/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for
 * full license information.
 */

#pragma once

#include "lrvx/common.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>

namespace lrvx
{

template <size_t MaxExchanges = 8>
class ExchangeClockSync
{
 public:
  struct ClockEstimate
  {
    int64_t offsetNs{0};      // exchange - local (nanoseconds)
    int64_t confidenceNs{0};  // ± uncertainty (2 sigma)
    int64_t latencyNs{0};     // one-way estimate
    uint32_t sampleCount{0};
  };

  bool recordSample(ExchangeId exchange,
                    int64_t localSendNs,
                    int64_t exchangeNs,
                    int64_t localRecvNs)
  {
    if (exchange >= MaxExchanges) [[unlikely]]
    {
      return false;
    }

    int64_t rtt = localRecvNs - localSendNs;

    // Reject impossible values
    if (rtt <= 0 || rtt > 10'000'000'000LL) [[unlikely]]
    {
      return false;  // RTT > 10s or negative
    }
    if (exchangeNs < localSendNs - kMaxDriftNs) [[unlikely]]
    {
      return false;  // Exchange clock > 1 hour behind
    }

    auto& s = _states[exchange];
    int64_t oneWay = rtt / 2;
    int64_t rawOffset = exchangeNs - (localSendNs + oneWay);

    // With steady_clock the offset is decades, so only later samples can be
    // refused for being too far ahead: by their distance to the current offset.
    if (s.sampleCount > 0 && std::abs(rawOffset - s.offsetNs) > kMaxDriftNs) [[unlikely]]
    {
      return false;
    }

    // EMA update (alpha = 0.1)
    if (s.sampleCount == 0)
    {
      s.offsetNs = rawOffset;
      s.latencyNs = oneWay;
      s.varianceAcc = 0;
    }
    else
    {
      s.offsetNs += (rawOffset - s.offsetNs) / 10;
      s.latencyNs = (s.latencyNs * 9 + oneWay) / 10;

      // Variance accumulator for confidence interval
      double diff = static_cast<double>(rawOffset - s.offsetNs);
      s.varianceAcc = (s.varianceAcc * 9 + diff * diff) / 10;
    }

    ++s.sampleCount;
    return true;
  }

  ClockEstimate estimate(ExchangeId exchange) const
  {
    if (exchange >= MaxExchanges)
    {
      return {};
    }

    const auto& s = _states[exchange];
    return {
        .offsetNs = s.offsetNs,
        .confidenceNs = static_cast<int64_t>(2 * std::sqrt(s.varianceAcc)),
        .latencyNs = s.latencyNs,
        .sampleCount = s.sampleCount};
  }

  int64_t toLocalTimeNs(ExchangeId exchange, int64_t exchangeNs) const
  {
    if (exchange >= MaxExchanges)
    {
      return exchangeNs;
    }
    return exchangeNs - _states[exchange].offsetNs;
  }

  int64_t toExchangeTimeNs(ExchangeId exchange, int64_t localNs) const
  {
    if (exchange >= MaxExchanges)
    {
      return localNs;
    }
    return localNs + _states[exchange].offsetNs;
  }

  bool hasSync(ExchangeId exchange) const
  {
    if (exchange >= MaxExchanges)
    {
      return false;
    }
    return _states[exchange].sampleCount > 0;
  }

  static constexpr uint32_t kMinSamplesForReliable = 10;

  bool hasReliableSync(ExchangeId exchange) const
  {
    if (exchange >= MaxExchanges)
    {
      return false;
    }
    return _states[exchange].sampleCount >= kMinSamplesForReliable;
  }

  void reset(ExchangeId exchange)
  {
    if (exchange < MaxExchanges)
    {
      _states[exchange] = ClockState{};
    }
  }

  void resetAll() { _states = {}; }

 private:
  static constexpr int64_t kMaxDriftNs = 3600'000'000'000LL;

  struct ClockState
  {
    int64_t offsetNs{0};
    int64_t latencyNs{0};
    double varianceAcc{0};
    uint32_t sampleCount{0};
  };

  std::array<ClockState, MaxExchanges> _states{};
};

}  // namespace lrvx
