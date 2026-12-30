/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <optional>
#include <random>
#include <vector>

namespace lrvx
{

// Latency draw distribution for ack-latency knobs (submit / cancel /
// replace). Built-in kinds:
//
//   Constant   — fixed N nanoseconds. Sample is always N.
//   Uniform    — uniform over [lo, hi] nanoseconds. The legacy
//                base+jitter knob lands here (lo = base-jitter,
//                hi = base+jitter).
//   Lognormal  — heavy-tailed, parameterised by median and sigma.
//                exp(mu + sigma * Z) with mu = ln(median).
//   Empirical  — resample with replacement from a recorded
//                histogram of ack times.
//
// Burst correlation models the real-venue observation that when the
// exchange is slow EVERY ack is slow, not just each one independently.
// Implemented as an AR(1) shock on the standard-normal residual (for
// Lognormal); for Empirical the shock picks the rank among the sorted
// recordings, so every recording stays equally likely. rho=0 is the
// independent-draw default; rho near 1 produces long runs of slow or
// fast acks.
class LatencyDistribution
{
 public:
  enum class Kind : uint8_t
  {
    Constant = 0,
    Uniform = 1,
    Lognormal = 2,
    Empirical = 3,
  };

  LatencyDistribution() = default;

  static LatencyDistribution constant(int64_t ns)
  {
    LatencyDistribution d;
    d._kind = Kind::Constant;
    d._base = std::max<int64_t>(0, ns);
    return d;
  }

  static LatencyDistribution uniform(int64_t loNs, int64_t hiNs)
  {
    LatencyDistribution d;
    d._kind = Kind::Uniform;
    if (hiNs < loNs)
    {
      std::swap(loNs, hiNs);
    }
    d._base = std::max<int64_t>(0, loNs);
    d._extent = std::max<int64_t>(0, hiNs);
    return d;
  }

  static LatencyDistribution lognormal(int64_t medianNs, double sigma)
  {
    LatencyDistribution d;
    d._kind = Kind::Lognormal;
    d._base = std::max<int64_t>(1, medianNs);
    d._sigma = std::max(0.0, sigma);
    return d;
  }

  static LatencyDistribution empirical(const std::vector<int64_t>& samplesNs)
  {
    LatencyDistribution d;
    d._kind = Kind::Empirical;
    d._samples.reserve(samplesNs.size());
    for (int64_t s : samplesNs)
    {
      d._samples.push_back(std::max<int64_t>(0, s));
    }
    d._ranked = d._samples;
    std::sort(d._ranked.begin(), d._ranked.end());
    return d;
  }

  // [0..1]. Higher = stronger autocorrelation between consecutive
  // draws. 0 disables (default).
  void setBurstCorrelation(double rho) noexcept
  {
    _rho = std::clamp(rho, 0.0, 0.999);
  }

  double burstCorrelation() const noexcept { return _rho; }
  Kind kind() const noexcept { return _kind; }

  // Median latency for introspection. Constant: the value. Uniform:
  // midpoint. Lognormal: the configured median. Empirical: sorted
  // middle element.
  int64_t medianNs() const
  {
    switch (_kind)
    {
      case Kind::Constant:
        return _base;
      case Kind::Uniform:
        return (_base + _extent) / 2;
      case Kind::Lognormal:
        return _base;
      case Kind::Empirical:
      {
        return _ranked.empty() ? 0 : _ranked[_ranked.size() / 2];
      }
    }
    return 0;
  }

  // True when every draw is zero. The median does not tell: more than half of a
  // recording can be zero.
  bool isInstant() const noexcept
  {
    switch (_kind)
    {
      case Kind::Constant:
        return _base == 0;
      case Kind::Uniform:
        return _extent == 0;
      case Kind::Lognormal:
        return false;
      case Kind::Empirical:
        return _ranked.empty() || _ranked.back() == 0;
    }
    return true;
  }

  // The next draw starts a new series, correlated with nothing before it.
  void restart() noexcept { _lastShock.reset(); }

  // Returns the count of samples held when empirical, 0 otherwise.
  size_t empiricalSampleCount() const noexcept { return _samples.size(); }

  // Sample the next latency in nanoseconds. Updates internal AR(1)
  // state if burst correlation is non-zero. Always returns >= 0.
  int64_t sample(std::mt19937_64& rng)
  {
    switch (_kind)
    {
      case Kind::Constant:
        return _base;

      case Kind::Uniform:
      {
        if (_extent == _base)
        {
          return _base;
        }
        std::uniform_int_distribution<int64_t> dist(_base, _extent);
        const int64_t draw = dist(rng);
        if (_rho > 0.0)
        {
          // AR(1) on normalised position within range.
          double zNew = 2.0 * (static_cast<double>(draw - _base) /
                               static_cast<double>(_extent - _base)) -
                        1.0;
          double pos = (correlated(zNew) + 1.0) * 0.5;
          pos = std::clamp(pos, 0.0, 1.0);
          return static_cast<int64_t>(_base + pos * (_extent - _base));
        }
        return draw;
      }

      case Kind::Lognormal:
      {
        std::normal_distribution<double> dist(0.0, 1.0);
        double z = dist(rng);
        if (_rho > 0.0)
        {
          z = correlated(z);
        }
        const double mu = std::log(static_cast<double>(_base));
        const double value = std::exp(mu + _sigma * z);
        return static_cast<int64_t>(std::max(0.0, value));
      }

      case Kind::Empirical:
      {
        if (_samples.empty())
        {
          return 0;
        }
        if (_rho > 0.0)
        {
          // AR(1) on a standard normal; its CDF gives the rank.
          std::normal_distribution<double> dist(0.0, 1.0);
          const double u = 0.5 * std::erfc(-correlated(dist(rng)) / std::numbers::sqrt2);
          const auto n = _ranked.size();
          return _ranked[std::min(n - 1, static_cast<size_t>(u * static_cast<double>(n)))];
        }
        std::uniform_int_distribution<size_t> dist(0, _samples.size() - 1);
        return _samples[dist(rng)];
      }
    }
    return 0;
  }

 private:
  // The AR(1) step from the last shock to a fresh one. The first shock is taken
  // as drawn: from zero, a long burst would begin near the median every time.
  double correlated(double fresh)
  {
    const double shock =
        _lastShock ? _rho * *_lastShock + std::sqrt(1.0 - _rho * _rho) * fresh : fresh;
    _lastShock = shock;
    return shock;
  }

  Kind _kind{Kind::Constant};
  int64_t _base{0};               // Constant ns / Uniform lo / Lognormal median
  int64_t _extent{0};             // Uniform hi
  double _sigma{0.0};             // Lognormal sigma
  std::vector<int64_t> _samples;  // as recorded
  std::vector<int64_t> _ranked;   // the same, sorted
  double _rho{0.0};
  std::optional<double> _lastShock;
};

}  // namespace lrvx
