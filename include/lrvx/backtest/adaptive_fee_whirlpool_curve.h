/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for
 * full license information.
 */

#pragma once

#include "lrvx/backtest/orca_whirlpool_curve.h"
#include "lrvx/backtest/whirlpool_tick_math.h"
#include "lrvx/util/int/i256.h"
#include "lrvx/util/int/u256.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <utility>
#include <vector>

namespace lrvx
{

// Orca Whirlpool adaptive-fee state, held in the pool's Oracle account.
struct AdaptiveFeeConstants
{
  uint16_t filterPeriod{0};
  uint16_t decayPeriod{0};
  uint16_t reductionFactor{0};
  uint32_t adaptiveFeeControlFactor{0};
  uint32_t maxVolatilityAccumulator{0};
  uint16_t tickGroupSize{0};
  uint16_t majorSwapThresholdTicks{0};
};

struct AdaptiveFeeVariables
{
  uint64_t lastReferenceUpdateTimestamp{0};
  uint64_t lastMajorSwapTimestamp{0};
  uint32_t volatilityReference{0};
  int32_t tickGroupIndexReference{0};
  uint32_t volatilityAccumulator{0};
};

// The Whirlpool FeeRateManager, transcribed from the program. It evolves the
// volatility accumulator across tick groups from a time-decayed reference, and the
// fee rate is static + adaptive(volatility). A swap skips empty ranges in one step.
struct WhirlpoolFeeRateManager
{
  AdaptiveFeeConstants c;

  static constexpr uint32_t kScale = 10000;           // VOLATILITY_ACCUMULATOR_SCALE_FACTOR
  static constexpr uint32_t kReductionDen = 10000;    // REDUCTION_FACTOR_DENOMINATOR
  static constexpr uint32_t kControlDen = 100000;     // ADAPTIVE_FEE_CONTROL_FACTOR_DENOMINATOR
  static constexpr uint32_t kHardLimit = 100000;      // FEE_RATE_HARD_LIMIT (10%)
  static constexpr uint64_t kMaxReferenceAge = 3600;  // MAX_REFERENCE_AGE (1h)

  static int32_t floorDiv(int32_t a, int32_t b)
  {
    const int32_t q = a / b;
    return (a % b != 0 && ((a < 0) != (b < 0))) ? q - 1 : q;
  }

  void updateReference(AdaptiveFeeVariables& v, int32_t tickGroupIndex, uint64_t ts) const
  {
    const uint64_t maxTs = std::max(v.lastReferenceUpdateTimestamp, v.lastMajorSwapTimestamp);
    if (ts < maxTs)
    {
      return;  // the program errors on a backwards timestamp; for replay we hold
    }
    if (ts - v.lastReferenceUpdateTimestamp > kMaxReferenceAge)
    {
      v.tickGroupIndexReference = tickGroupIndex;
      v.volatilityReference = 0;
      v.lastReferenceUpdateTimestamp = ts;
      return;
    }
    const uint64_t elapsed = ts - maxTs;
    if (elapsed < c.filterPeriod)
    {
      return;  // high-frequency trade, references unchanged
    }
    v.tickGroupIndexReference = tickGroupIndex;
    if (elapsed < c.decayPeriod)
    {
      v.volatilityReference = static_cast<uint32_t>(
          static_cast<uint64_t>(v.volatilityAccumulator) * c.reductionFactor / kReductionDen);
    }
    else
    {
      v.volatilityReference = 0;
    }
    v.lastReferenceUpdateTimestamp = ts;
  }

  void updateVolatilityAccumulator(AdaptiveFeeVariables& v, int32_t tickGroupIndex) const
  {
    const uint64_t delta = static_cast<uint64_t>(
        std::abs(static_cast<int64_t>(v.tickGroupIndexReference) - tickGroupIndex));
    const uint64_t va = static_cast<uint64_t>(v.volatilityReference) + delta * kScale;
    v.volatilityAccumulator = static_cast<uint32_t>(std::min<uint64_t>(va, c.maxVolatilityAccumulator));
  }

  uint32_t computeAdaptiveFeeRate(uint32_t volatilityAccumulator) const
  {
    const uint64_t crossed = static_cast<uint64_t>(volatilityAccumulator) * c.tickGroupSize;
    const u256 num = u256(c.adaptiveFeeControlFactor) * (u256(crossed) * u256(crossed));
    const u256 den = u256(kControlDen) * u256(kScale) * u256(kScale);
    const u256 fee = num.isZero() ? u256(0) : (num - u256(1)) / den + u256(1);  // ceil
    return fee > u256(kHardLimit) ? kHardLimit : static_cast<uint32_t>(fee.w[0]);
  }

  uint32_t totalFeeRate(uint32_t staticFee, const AdaptiveFeeVariables& v) const
  {
    const uint32_t total = staticFee + computeAdaptiveFeeRate(v.volatilityAccumulator);
    return total > kHardLimit ? kHardLimit : total;
  }
};

// An adaptive-fee Whirlpool: OrcaWhirlpoolCurve's concentrated-liquidity swap with
// the volatility-driven fee. Each step is bounded to the next tick-group boundary
// so the fee is constant within it; the accumulator updates as groups are crossed.
// The current tick and the swap timestamp come from the pool, the fee state from
// the Oracle account. A swap that is applied moves the current tick with the price, so
// the next one counts its tick groups from where the last one ended.
class AdaptiveFeeWhirlpoolCurve : public OrcaWhirlpoolCurve
{
 public:
  AdaptiveFeeWhirlpoolCurve(u256 sqrtPriceX64, u256 liquidity, uint32_t staticFeeRate,
                            std::vector<ClTick> ticks, int32_t currentTickIndex, uint64_t timestamp,
                            AdaptiveFeeConstants constants, AdaptiveFeeVariables variables)
      : OrcaWhirlpoolCurve(sqrtPriceX64, liquidity, staticFeeRate, std::move(ticks)),
        _tickGroup(constants.tickGroupSize == 0
                       ? 0
                       : WhirlpoolFeeRateManager::floorDiv(currentTickIndex, constants.tickGroupSize)),
        _timestamp(timestamp),
        _mgr{constants},
        _v(variables)
  {
    // The base class reads the side of a tick the price is on off the liquidity,
    // which says nothing for a liquidityNet of 0. Here the pool gives its tick.
    const auto onPrice = [this](const ClTick& tick)
    { return tick.sqrtRatio == _sqrtP; };
    if (std::any_of(_ticks.begin(), _ticks.end(), onPrice))
    {
      const int32_t tick = std::clamp(currentTickIndex, kMinTick, kMaxTick);
      _crossedDown = whirlpool_tick::sqrtPriceFromTick(tick) < _sqrtP;
    }
  }

  const WhirlpoolFeeRateManager& feeManager() const { return _mgr; }
  const AdaptiveFeeVariables& variables() const { return _v; }
  uint64_t timestamp() const { return _timestamp; }

  void setTime(uint64_t unixSeconds) override
  {
    if (unixSeconds > _timestamp)
    {
      _timestamp = unixSeconds;
    }
  }

  u256 amountOut(std::size_t i, std::size_t j, const u256& amountIn) const override
  {
    (void)j;
    return quote(Exact::In, i == 0, amountIn);
  }

  u256 applySwap(std::size_t i, std::size_t j, const u256& amountIn) override
  {
    (void)j;
    return apply(Exact::In, i == 0, amountIn);
  }

  u256 amountInForOutput(std::size_t i, std::size_t j, const u256& amountOut) const override
  {
    (void)j;
    return quote(Exact::Out, i == 0, amountOut);
  }

  u256 applySwapForOutput(std::size_t i, std::size_t j, const u256& amountOut) override
  {
    (void)j;
    return apply(Exact::Out, i == 0, amountOut);
  }

  std::unique_ptr<INTokenCurve> clone() const override
  {
    return std::make_unique<AdaptiveFeeWhirlpoolCurve>(*this);
  }

 private:
  static constexpr int32_t kMinTick = -443636;
  static constexpr int32_t kMaxTick = 443636;

  // Which side of the swap is given. The other one is the result.
  enum class Exact
  {
    In,
    Out,
  };

  u256 quote(Exact exact, bool aToB, const u256& amount) const
  {
    u256 sqrt = _sqrtP;
    u256 L = _L;
    AdaptiveFeeVariables v = _v;
    bool crossedDown = _crossedDown;
    return runAdaptive(exact, aToB, amount, sqrt, L, crossedDown, v);
  }

  static bool isMajorSwap(const u256& preSqrtPrice, const u256& postSqrtPrice,
                          uint16_t majorSwapThresholdTicks)
  {
    const u256 smaller = preSqrtPrice < postSqrtPrice ? preSqrtPrice : postSqrtPrice;
    const u256 larger = preSqrtPrice < postSqrtPrice ? postSqrtPrice : preSqrtPrice;
    const u256 factor =
        whirlpool_tick::sqrtPriceFromTick(static_cast<int32_t>(majorSwapThresholdTicks));
    const u256 q64 = u256::fromDec("18446744073709551616");
    const u256 threshold = mulDiv(smaller, factor, q64);
    return larger >= threshold;
  }

  u256 apply(Exact exact, bool aToB, const u256& amount)
  {
    const u256 preSqrt = _sqrtP;
    u256 sqrt = _sqrtP;
    u256 L = _L;
    AdaptiveFeeVariables v = _v;
    bool crossedDown = _crossedDown;
    const u256 result = runAdaptive(exact, aToB, amount, sqrt, L, crossedDown, v);
    if (!amount.isZero() && isMajorSwap(preSqrt, sqrt, _mgr.c.majorSwapThresholdTicks))
    {
      v.lastMajorSwapTimestamp = _timestamp;
    }
    _sqrtP = sqrt;
    _L = L;
    _crossedDown = crossedDown;
    _v = v;
    if (!amount.isZero() && _mgr.c.tickGroupSize != 0)
    {
      _tickGroup = groupAt(sqrt, crossedDown);
    }
    return result;
  }

  u256 boundaryAt(int32_t tickGroupIndex, bool aToB) const
  {
    int32_t t = aToB ? tickGroupIndex * _mgr.c.tickGroupSize
                     : tickGroupIndex * _mgr.c.tickGroupSize + _mgr.c.tickGroupSize;
    t = std::clamp(t, kMinTick, kMaxTick);
    return whirlpool_tick::sqrtPriceFromTick(t);
  }

  // The group of the current tick at a price, the largest tick at or below it.
  // The tick table stores prices, not indices, so find the last group boundary
  // at or below the price. A swap down that crossed a tick leaves the current
  // tick one below it, which is in the lower group when that tick is a boundary.
  int32_t groupAt(const u256& sqrt, bool crossedDown) const
  {
    int32_t lo = WhirlpoolFeeRateManager::floorDiv(kMinTick, _mgr.c.tickGroupSize);
    int32_t hi = WhirlpoolFeeRateManager::floorDiv(kMaxTick, _mgr.c.tickGroupSize);
    while (lo < hi)
    {
      const int32_t mid = lo + (hi - lo + 1) / 2;
      const u256 price = boundaryAt(mid, true);
      if (price < sqrt || (price == sqrt && !crossedDown))
      {
        lo = mid;
      }
      else
      {
        hi = mid - 1;
      }
    }
    return lo;
  }

  u256 runAdaptive(Exact exact, bool aToB, const u256& amount, u256& sqrt, u256& L,
                   bool& crossedDown, AdaptiveFeeVariables& v) const
  {
    if (amount.isZero())
    {
      return u256(0);
    }
    int32_t tgi = _tickGroup;
    _mgr.updateReference(v, tgi, _timestamp);

    const bool adaptive = _mgr.c.adaptiveFeeControlFactor != 0 && _mgr.c.tickGroupSize != 0;
    u256 rem = amount;
    u256 result(0);
    const u256 limit = aToB ? _minSqrt + u256(1) : _maxSqrt - u256(1);
    for (int guard = 0; guard < 8192; ++guard)
    {
      if (rem.isZero() || sqrt == limit)
      {
        break;
      }
      bool hasTick = false;
      u256 tickSqrt(0);
      i256 net(0);
      findNextTick(sqrt, crossedDown, aToB, hasTick, tickSqrt, net);
      u256 tickTarget = limit;
      if (hasTick)
      {
        tickTarget = aToB ? (tickSqrt > limit ? tickSqrt : limit)
                          : (tickSqrt < limit ? tickSqrt : limit);
      }
      if (L.isZero())
      {
        moveTo(tickTarget, hasTick && tickTarget == tickSqrt, net, aToB, sqrt, L, crossedDown);
        if (adaptive)
        {
          // Resume as if a second swap started at the far edge.
          tgi = groupAt(sqrt, crossedDown);
        }
        continue;
      }

      // Bound the step to the next tick-group boundary so the fee is constant
      // within it. When there is no adaptive fee (control factor 0) the program
      // skips the bounding, so the swap is exactly the static OrcaWhirlpoolCurve.
      u256 target = tickTarget;
      if (adaptive)
      {
        const u256 boundary = boundaryAt(tgi, aToB);
        target = aToB ? (tickTarget > boundary ? tickTarget : boundary)
                      : (tickTarget < boundary ? tickTarget : boundary);
      }

      _mgr.updateVolatilityAccumulator(v, tgi);
      const uint32_t fee = _mgr.totalFeeRate(_fee, v);

      u256 amountInStep(0), amountOutStep(0), feeAmount(0);
      u256 sqrtNext;
      if (exact == Exact::In)
      {
        sqrtNext =
            computeStep(sqrt, target, L, rem, aToB, fee, amountInStep, amountOutStep, feeAmount);
        rem = rem - (amountInStep + feeAmount);
        result = result + amountOutStep;
      }
      else
      {
        sqrtNext =
            computeStepOut(sqrt, target, L, rem, aToB, fee, amountInStep, amountOutStep, feeAmount);
        rem = rem - amountOutStep;
        result = result + amountInStep + feeAmount;
      }

      moveTo(sqrtNext, hasTick && sqrtNext == tickSqrt, net, aToB, sqrt, L, crossedDown);
      tgi += aToB ? -1 : 1;  // advance_tick_group, every step
    }
    return result;
  }

  int32_t _tickGroup;  // of the current tick
  uint64_t _timestamp;
  WhirlpoolFeeRateManager _mgr;
  AdaptiveFeeVariables _v;
};

}  // namespace lrvx
