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
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

// SVI (Stochastic Volatility Inspired) implied-volatility surface. A backtest
// that reprices options at a single flat vol is a toy; a serious one marks each
// step to the surface as it was on that date. This builds that surface:
//
//   - A raw-SVI slice fits one expiry's smile with five parameters, calibrated
//     by least squares to observed (log-moneyness, total-variance) points.
//   - A butterfly-arbitrage check (Gatheral's g(k) >= 0) flags a slice whose
//     fit would imply a negative risk-neutral density.
//   - A surface stacks slices across expiries, interpolates in total-variance
//     space, and checks calendar arbitrage (total variance non-decreasing in
//     time). A point-in-time build uses the last quotes stamped on or before an
//     as-of date, so a backtest sees neither the future nor last week's market.
//
// Raw-SVI total variance (Gatheral): for log-moneyness k = ln(K / forward),
//   w(k) = a + b * ( rho * (k - m) + sqrt((k - m)^2 + sigma^2) )
// and the Black-Scholes implied vol is sqrt(w(k) / t).

namespace lrvx::pricing
{

struct SVIParams
{
  double a{0.0};      // vertical shift (minimum total variance level)
  double b{0.0};      // wing slope, b >= 0
  double rho{0.0};    // skew, -1 < rho < 1
  double m{0.0};      // horizontal shift of the smile minimum
  double sigma{0.1};  // smoothness at the money, sigma > 0

  // Total implied variance at log-moneyness k.
  double totalVariance(double k) const
  {
    const double km = k - m;
    return a + b * (rho * km + std::sqrt(km * km + sigma * sigma));
  }

  // First derivative dw/dk.
  double dwdk(double k) const
  {
    const double km = k - m;
    return b * (rho + km / std::sqrt(km * km + sigma * sigma));
  }

  // Second derivative d2w/dk2.
  double d2wdk2(double k) const
  {
    const double km = k - m;
    const double r = km * km + sigma * sigma;
    return b * sigma * sigma / (r * std::sqrt(r));
  }

  // The lowest total variance of the smile. A slice where it is negative has no
  // implied vol around the minimum.
  double minTotalVariance() const { return a + b * sigma * std::sqrt(1.0 - rho * rho); }

  // Black-Scholes implied vol implied by this slice at expiry t (years).
  double impliedVol(double k, double t) const
  {
    const double w = totalVariance(k);
    return (w <= 0.0 || t <= 0.0) ? 0.0 : std::sqrt(w / t);
  }
};

// Gatheral's g(k): a slice is free of butterfly arbitrage iff g(k) >= 0 for all
// k. A negative value means the implied risk-neutral density goes negative.
inline double sviDensityG(const SVIParams& p, double k)
{
  const double w = p.totalVariance(k);
  if (w <= 0.0)
  {
    return std::numeric_limits<double>::quiet_NaN();
  }
  const double wp = p.dwdk(k);
  const double wpp = p.d2wdk2(k);
  const double term1 = 1.0 - k * wp / (2.0 * w);
  const double term2 = (wp * wp / 4.0) * (1.0 / w + 0.25);
  return term1 * term1 - term2 + wpp / 2.0;
}

// True when the slice is butterfly-arbitrage-free across [kLo, kHi].
inline bool isButterflyFree(const SVIParams& p, double kLo = -1.5, double kHi = 1.5,
                            int samples = 100)
{
  for (int i = 0; i <= samples; ++i)
  {
    const double k = kLo + (kHi - kLo) * (static_cast<double>(i) / samples);
    if (sviDensityG(p, k) < -1e-9)
    {
      return false;
    }
  }
  return true;
}

namespace detail
{

// Short for a message: the variances of a short expiry are lost in the six
// decimals of std::to_string.
inline std::string shortNumber(double value)
{
  char text[32];
  std::snprintf(text, sizeof(text), "%.6g", value);
  return text;
}

// The logarithm of the ratio of two doubles is smaller than this.
inline constexpr double kMaxLogMoneyness = 1500.0;

// The best smile for a given m and sigma. Raw SVI is linear in the other three
// parameters, so they come from a least-squares problem and only m and sigma are
// left to search for.
//
// With the strikes on one side of m the root s = sqrt((x - m)^2 + sigma^2) is
// almost a straight line, and all that tells sigma and rho apart is how far it
// bends. That bend, h(x) = s(x) - s(0) - s'(0) * x, is lost when it comes from a
// difference of roots, so it has a formula of its own. The smile is then
// w = level + e * x + b * h with e = b * (rho + s'(0)) and s'(0) = -m / s(0).
class SVISmileAt
{
 public:
  SVISmileAt(const std::vector<double>& x, const std::vector<double>& y, double maxSlope)
      : _x(x), _y(y), _maxSlope(maxSlope), _h(x.size()), _n(static_cast<double>(x.size()))
  {
    for (size_t i = 0; i < x.size(); ++i)
    {
      _meanX += x[i] / _n;
      _meanY += y[i] / _n;
    }
    for (size_t i = 0; i < x.size(); ++i)
    {
      _xx += (x[i] - _meanX) * (x[i] - _meanX);
      _xy += (x[i] - _meanX) * (y[i] - _meanY);
    }
  }

  // Returns the squared error of the best smile and writes its parameters.
  double operator()(double m, double sigma, SVIParams& best)
  {
    const double s0 = std::hypot(m, sigma);
    const double sigma2 = sigma * sigma;
    const double perS0 = 1.0 / s0;
    const size_t n = _x.size();
    for (size_t i = 0; i < n; ++i)
    {
      // h = (s * s0 - q) / s0, and (s * s0)^2 - q^2 = (sigma * x)^2.
      const double x = _x[i];
      const double z = x - m;
      const double q = sigma2 - m * z;
      const double ss0 = std::sqrt(z * z + sigma2) * s0;
      const double bend = sigma2 * x * x / (ss0 + std::fabs(q));
      _h[i] = (q > 0.0 ? bend : ss0 - q) * perS0;
    }
    _meanH = 0.0;
    for (size_t i = 0; i < n; ++i)
    {
      _meanH += _h[i];
    }
    _meanH /= _n;
    _hh = _hx = _hy = 0.0;
    for (size_t i = 0; i < n; ++i)
    {
      const double h = _h[i] - _meanH;
      _hh += h * h;
      _hx += h * (_x[i] - _meanX);
      _hy += h * (_y[i] - _meanY);
    }
    _m = m;
    _sigma = sigma;
    _s0 = s0;

    bool rhoIsOutside = false, isTooSteep = false;
    const double det = _xx * _hh - _hx * _hx;
    if (det > 1e-13 * _xx * _hh)
    {
      const double b = (_xx * _hy - _hx * _xy) / det;
      const double e = (_hh * _xy - _hx * _hy) / det;
      const double rho = e / b + m / s0;
      rhoIsOutside = !(b > 0.0 && std::fabs(rho) <= kMaxRho);
      isTooSteep = !rhoIsOutside && b * (1.0 + std::fabs(rho)) > _maxSlope;
      if (!rhoIsOutside && !isTooSteep)
      {
        const double level = _meanY - e * _meanX - b * _meanH;
        const double a = level + b * (rho * m - s0);
        if (a + b * sigma * std::sqrt((1.0 - rho) * (1.0 + rho)) >= 0.0)
        {
          best = {a, b, rho, m, sigma};
          return error(level, e, b);
        }
      }
    }
    return atTheLimits(rhoIsOutside, isTooSteep, best);
  }

 private:
  static constexpr double kMaxRho = 1.0 - 1e-9;

  double error(double level, double e, double b) const
  {
    double sum = 0.0;
    for (size_t i = 0; i < _x.size(); ++i)
    {
      const double r = level + e * _x[i] + b * _h[i] - _y[i];
      sum += r * r;
    }
    return sum;
  }

  // What held back the best smile with a given rho.
  struct Held
  {
    bool byVariance{false};
    bool bySlope{false};
  };

  // The best smile with a given rho, b >= 0, no variance below zero and no wing
  // steeper than the limit.
  double withRho(double rho, SVIParams& p, Held& held) const
  {
    // y = level + b * u, u = slope * x + h. The lowest variance is
    // level + b * bottom.
    const double slope = rho - _m / _s0;
    const double uu = slope * slope * _xx + 2.0 * slope * _hx + _hh;
    const double uy = slope * _xy + _hy;
    const double meanU = slope * _meanX + _meanH;
    const double root = _sigma * std::sqrt((1.0 - rho) * (1.0 + rho));
    const double bottom = rho * _m - _s0 + root;
    const double maxB = _maxSlope / (1.0 + std::fabs(rho));
    double b = uu > 0.0 ? std::clamp(uy / uu, 0.0, maxB) : 0.0;
    double level = _meanY - b * meanU;
    if (level + b * bottom < 0.0)
    {
      // Through zero at the lowest point: y = b * (u - bottom).
      held.byVariance = true;
      const double v = meanU - bottom;
      const double vv = uu + _n * v * v;
      b = vv > 0.0 ? std::clamp((uy + _n * v * _meanY) / vv, 0.0, maxB) : 0.0;
      level = -b * bottom;
    }
    held.bySlope |= b == maxB;
    // The rounding of the larger terms must not take the minimum below zero.
    p = {std::max(-b * root, level + b * (rho * _m - _s0)), b, rho, _m, _sigma};
    return error(level, b * slope, b);
  }

  // The rho of the best smile whose right (side = 1) or left (side = -1) wing is
  // as steep as allowed. There b * rho = side * (_maxSlope - b), which leaves
  // y - side * _maxSlope * x = level + b * (h - g * x).
  double rhoOfTheSteepest(double side) const
  {
    const double g = side + _m / _s0;
    const double uu = g * g * _xx - 2.0 * g * _hx + _hh;
    const double uy = _hy - g * _xy - side * _maxSlope * (_hx - g * _xx);
    return side * (uy > 0.0 ? std::clamp(_maxSlope * uu / uy - 1.0, 0.0, kMaxRho) : kMaxRho);
  }

  // The problem is convex. When the best smile of all is past the limits of rho or
  // of the slope, the best one within them is at one of these limits, unless its
  // variance falls below zero there. Otherwise the error falls towards one rho
  // from both sides.
  // Where slope * _xy + _hy <= 0 the best b is zero and the error does not depend
  // on rho; the search leaves that part out.
  double atTheLimits(bool rhoIsOutside, bool isTooSteep, SVIParams& best) const
  {
    constexpr double kGolden = 0.6180339887498949;
    double lo = -kMaxRho, hi = kMaxRho;
    Held held{false, isTooSteep};
    double bestError = withRho(lo, best, held);
    SVIParams p;
    auto at = [&](double rho)
    {
      const double e = withRho(rho, p, held);
      if (e < bestError)
      {
        bestError = e;
        best = p;
      }
      return e;
    };
    at(hi);
    if (rhoIsOutside || isTooSteep)
    {
      if (held.bySlope)
      {
        at(rhoOfTheSteepest(1.0));
        at(rhoOfTheSteepest(-1.0));
      }
      if (!held.byVariance)
      {
        return bestError;
      }
    }
    if (_xy != 0.0)
    {
      (_xy > 0.0 ? lo : hi) = std::clamp(_m / _s0 - _hy / _xy, -kMaxRho, kMaxRho);
    }
    double left = hi - kGolden * (hi - lo), right = lo + kGolden * (hi - lo);
    double leftError = at(left), rightError = at(right);
    while (hi - lo > 1e-9)
    {
      if (leftError <= rightError)
      {
        hi = right;
        right = left;
        rightError = leftError;
        left = hi - kGolden * (hi - lo);
        leftError = at(left);
      }
      else
      {
        lo = left;
        left = right;
        leftError = rightError;
        right = lo + kGolden * (hi - lo);
        rightError = at(right);
      }
    }
    return bestError;
  }

  const std::vector<double>& _x;
  const std::vector<double>& _y;
  double _maxSlope;
  std::vector<double> _h;
  double _n;
  double _meanX{0.0}, _meanY{0.0}, _meanH{0.0};
  double _xx{0.0}, _xy{0.0}, _hh{0.0}, _hx{0.0}, _hy{0.0};
  double _m{0.0}, _sigma{1.0}, _s0{1.0};
};

// Nelder-Mead over (m, log sigma). The caller keeps the best point it was asked for.
template <typename Error>
void descend(Error& error, std::array<double, 2> start, double startError, int maxIter)
{
  using Point = std::array<double, 2>;
  using Vertex = std::pair<double, Point>;
  auto at = [&](const Point& p)
  { return Vertex{error(p), p}; };
  std::array<Vertex, 3> simplex{Vertex{startError, start}, at({start[0] + 0.25, start[1]}),
                                at({start[0], start[1] + 0.5})};
  auto distance = [](const Point& p, const Point& q)
  { return std::fabs(p[0] - q[0]) + std::fabs(p[1] - q[1]); };

  for (int iter = 0; iter < maxIter; ++iter)
  {
    std::sort(simplex.begin(), simplex.end());
    Vertex& best = simplex[0];
    Vertex& middle = simplex[1];
    Vertex& worst = simplex[2];
    const double size =
        std::max(distance(middle.second, best.second), distance(worst.second, best.second));
    // Equal errors alone are not the end: two points can lie on opposite sides of
    // the minimum.
    const bool isFlat = worst.first - best.first <= 1e-12 * best.first && size < 1e-6;
    if (worst.first <= 1e-22 || isFlat || size < 1e-10)
    {
      return;
    }
    // Along the line from the middle of the better side through the worst point.
    const Point centre{0.5 * (best.second[0] + middle.second[0]),
                       0.5 * (best.second[1] + middle.second[1])};
    auto along = [&](double step)
    {
      return at({centre[0] + step * (worst.second[0] - centre[0]),
                 centre[1] + step * (worst.second[1] - centre[1])});
    };
    const Vertex reflected = along(-1.0);
    if (reflected.first < best.first)
    {
      const Vertex expanded = along(-2.0);
      worst = expanded.first < reflected.first ? expanded : reflected;
      continue;
    }
    if (reflected.first < middle.first)
    {
      worst = reflected;
      continue;
    }
    const Vertex contracted = along(reflected.first < worst.first ? -0.5 : 0.5);
    if (contracted.first < std::min(reflected.first, worst.first))
    {
      worst = contracted;
      continue;
    }
    for (Vertex* v : {&middle, &worst})
    {
      *v = at({0.5 * (v->second[0] + best.second[0]), 0.5 * (v->second[1] + best.second[1])});
    }
  }
}

// The least-squares smile of points with x in [-1, 1] and y in [0, 1].
inline SVIParams fitUnitSVI(const std::vector<double>& x, const std::vector<double>& y,
                            double maxSlope, int maxIter)
{
  SVISmileAt smileAt(x, y, maxSlope);
  SVIParams best;
  double bestError = std::numeric_limits<double>::infinity();
  auto error = [&](const std::array<double, 2>& p)
  {
    SVIParams smile;
    const double e = smileAt(std::clamp(p[0], -1e3, 1e3),
                             std::exp(std::clamp(p[1], std::log(1e-9), std::log(1e3))), smile);
    if (e < bestError)
    {
      bestError = e;
      best = smile;
    }
    return e;
  };

  // The error can have several minima, a narrow bend at one strike next to the
  // smile of all of them. A coarse look around finds the hollows, and the search
  // starts from the bottom of each.
  constexpr std::array kM{-1.0, -0.75, -0.5, -0.25, 0.0, 0.25, 0.5, 0.75, 1.0};
  constexpr std::array kSigma{0.01, 0.1, 0.3, 1.0, 3.0};
  std::array<std::array<double, kSigma.size()>, kM.size()> coarse;
  for (size_t i = 0; i < kM.size(); ++i)
  {
    for (size_t j = 0; j < kSigma.size(); ++j)
    {
      coarse[i][j] = error({kM[i], std::log(kSigma[j])});
    }
  }
  auto isBottom = [&](size_t i, size_t j)
  {
    for (size_t ni = i > 0 ? i - 1 : 0; ni < std::min(i + 2, kM.size()); ++ni)
    {
      for (size_t nj = j > 0 ? j - 1 : 0; nj < std::min(j + 2, kSigma.size()); ++nj)
      {
        if (coarse[ni][nj] < coarse[i][j])
        {
          return false;
        }
      }
    }
    return true;
  };
  for (size_t i = 0; i < kM.size(); ++i)
  {
    for (size_t j = 0; j < kSigma.size(); ++j)
    {
      if (isBottom(i, j))
      {
        descend(error, {kM[i], std::log(kSigma[j])}, coarse[i][j], maxIter);
      }
    }
  }
  // The triangle can shrink to nothing on a long bend before the bottom.
  const double before = bestError;
  descend(error, {best.m, std::log(best.sigma)}, before, maxIter);
  return best;
}

}  // namespace detail

// Calibrate a raw-SVI slice to observed (log-moneyness, total-variance) points
// by least squares. Throws std::invalid_argument when the lengths differ, when
// there are fewer than the 5 points that 5 parameters need, and when a value is
// not finite, a variance is negative or a strike lies past the logarithm of any
// two doubles.
//
// No wing of the result is steeper than 2: b * (1 + |rho|) <= 2. Total variance
// that grows faster than 2 * |k| allows arbitrage (Lee's moment formula). Quotes
// that are steeper themselves get the best smile within the limit.
inline SVIParams calibrateSVI(const std::vector<double>& k, const std::vector<double>& w,
                              int maxIter = 2000)
{
  if (k.size() != w.size() || k.size() < 5)
  {
    throw std::invalid_argument(
        "log_moneyness and total_variance must have the same length, at least 5; got " +
        std::to_string(k.size()) + " and " + std::to_string(w.size()));
  }
  for (size_t i = 0; i < k.size(); ++i)
  {
    if (!(std::fabs(k[i]) <= detail::kMaxLogMoneyness))
    {
      throw std::invalid_argument("log_moneyness[" + std::to_string(i) +
                                  "] is not finite or is too large");
    }
    if (!std::isfinite(w[i]) || w[i] < 0.0)
    {
      throw std::invalid_argument("total_variance[" + std::to_string(i) +
                                  "] must be finite and not negative, got " +
                                  detail::shortNumber(w[i]));
    }
  }

  // Fitted in units of the slice itself, strikes in [-1, 1] and variances up to 1:
  // the strikes and variances of an expiry an hour away are hundreds of times
  // smaller than those of a year, and a search with one step size and one
  // stopping rule for both would stop before it reached the short smile.
  const auto [kMin, kMax] = std::minmax_element(k.begin(), k.end());
  const double kMid = *kMin + 0.5 * (*kMax - *kMin);
  const double kScale = *kMax > *kMin ? 0.5 * (*kMax - *kMin) : 1.0;
  const double wMax = *std::max_element(w.begin(), w.end());
  const double wScale = wMax > 0.0 ? wMax : 1.0;
  std::vector<double> x(k.size());
  std::vector<double> y(w.size());
  for (size_t i = 0; i < k.size(); ++i)
  {
    x[i] = (k[i] - kMid) / kScale;
    y[i] = w[i] / wScale;
  }

  SVIParams fit = detail::fitUnitSVI(x, y, 2.0 * kScale / wScale, maxIter);
  fit.a *= wScale;
  fit.b *= wScale / kScale;
  fit.m = kMid + fit.m * kScale;
  fit.sigma *= kScale;
  return fit;
}

// One calibrated expiry slice.
struct VolSliceFit
{
  double t{0.0};  // years to expiry
  SVIParams params;
};

// A term structure of SVI slices. Interpolates implied vol at any (k, t):
// raw-SVI within a slice, linear-in-total-variance across slices, time-scaled
// flat extrapolation beyond the first / last expiry.
class VolSurface
{
 public:
  // Slices may be added in any order; they are kept sorted by expiry. Throws
  // std::invalid_argument for an expiry that is not after now and for
  // parameters that are not a smile: b < 0, |rho| >= 1, sigma <= 0, a value that
  // is not finite, or a total variance below zero at some strike.
  void addSlice(double t, const SVIParams& p)
  {
    if (!std::isfinite(t) || t <= 0.0)
    {
      throw std::invalid_argument("t must be positive, got " + detail::shortNumber(t));
    }
    if (!std::isfinite(p.a) || !std::isfinite(p.b) || !std::isfinite(p.rho) ||
        !std::isfinite(p.m) || !std::isfinite(p.sigma) || p.b < 0.0 || std::fabs(p.rho) >= 1.0 ||
        p.sigma <= 0.0)
    {
      throw std::invalid_argument(
          "an SVI slice needs finite values, b >= 0, -1 < rho < 1 and sigma > 0; got a=" +
          detail::shortNumber(p.a) + " b=" + detail::shortNumber(p.b) +
          " rho=" + detail::shortNumber(p.rho) + " m=" + detail::shortNumber(p.m) +
          " sigma=" + detail::shortNumber(p.sigma));
    }
    // Zero is a valid minimum, and a and b * sigma carry rounding errors.
    if (p.minTotalVariance() < -1e-12 * (1.0 + std::fabs(p.a) + p.b * p.sigma))
    {
      throw std::invalid_argument("the total variance of an SVI slice falls to " +
                                  detail::shortNumber(p.minTotalVariance()) +
                                  "; a + b * sigma * sqrt(1 - rho^2) must not be negative");
    }
    _slices.push_back({t, p});
    std::sort(_slices.begin(), _slices.end(),
              [](const VolSliceFit& l, const VolSliceFit& r)
              { return l.t < r.t; });
  }

  size_t sliceCount() const { return _slices.size(); }
  const std::vector<VolSliceFit>& slices() const { return _slices; }

  // Total implied variance at (k, t). Empty surface returns 0.
  double totalVariance(double k, double t) const
  {
    if (_slices.empty() || t <= 0.0)
    {
      return 0.0;
    }
    if (t <= _slices.front().t)
    {
      // Flat-vol extrapolation: variance proportional to time.
      const auto& s = _slices.front();
      return s.params.totalVariance(k) * (t / s.t);
    }
    if (t >= _slices.back().t)
    {
      const auto& s = _slices.back();
      return s.params.totalVariance(k) * (t / s.t);
    }
    // Linear in total variance between the bracketing slices.
    for (size_t i = 1; i < _slices.size(); ++i)
    {
      if (t <= _slices[i].t)
      {
        const auto& lo = _slices[i - 1];
        const auto& hi = _slices[i];
        const double wLo = lo.params.totalVariance(k);
        const double wHi = hi.params.totalVariance(k);
        const double frac = (t - lo.t) / (hi.t - lo.t);
        return wLo + (wHi - wLo) * frac;
      }
    }
    return _slices.back().params.totalVariance(k);
  }

  // Black-Scholes implied vol at (k, t) — the value a backtest marks to.
  double impliedVol(double k, double t) const
  {
    const double w = totalVariance(k, t);
    return (w <= 0.0 || t <= 0.0) ? 0.0 : std::sqrt(w / t);
  }

  // Calendar-arbitrage-free iff total variance is non-decreasing in time at
  // every sampled log-moneyness. Checked on the calibrated slices.
  bool isCalendarFree(double kLo = -1.5, double kHi = 1.5, int samples = 50) const
  {
    for (int s = 0; s <= samples; ++s)
    {
      const double k = kLo + (kHi - kLo) * (static_cast<double>(s) / samples);
      for (size_t i = 1; i < _slices.size(); ++i)
      {
        if (_slices[i].params.totalVariance(k) < _slices[i - 1].params.totalVariance(k) - 1e-9)
        {
          return false;
        }
      }
    }
    return true;
  }

 private:
  std::vector<VolSliceFit> _slices;
};

// A timestamped vol observation, for point-in-time surface builds.
struct DatedVolQuote
{
  int64_t tsNs{0};  // observation time
  double t{0.0};    // years of 365 days to expiry at observation
  double k{0.0};    // log-moneyness ln(strike / forward)
  double iv{0.0};   // observed Black-Scholes implied vol
};

// Build the surface as it was at asofNs, from the last quotes stamped on or
// before it. Nothing later is read, which keeps a backtest honest, and nothing
// stamped more than windowNs before the newest of those quotes either, so
// yesterday's market is not averaged into today's.
//
// windowNs is the time one pass over the option chain takes: 0 when a snapshot
// carries a single timestamp. Within the window a quote replaces the earlier
// ones at the same log-moneyness.
//
// The time to expiry of a slice counts from asofNs, and an expiry that has
// passed by then is left out. An expiry and those up to tBucket years after it
// are calibrated together, at the time to expiry of the newest quote among them.
// An expiry with fewer than 5 strikes cannot identify
// the 5 SVI parameters and is skipped, and so is a quote whose t or iv is not
// positive. Throws std::invalid_argument when windowNs or tBucket is negative or
// a quote stamped on or before asofNs holds a value that is not finite or is too
// large: a k past the logarithm of any two doubles, a vol whose total variance
// overflows.
inline VolSurface buildSurfaceAsOf(const std::vector<DatedVolQuote>& quotes, int64_t asofNs,
                                   int64_t windowNs, double tBucket = 1e-4)
{
  if (windowNs < 0)
  {
    throw std::invalid_argument("window_ns must not be negative, got " + std::to_string(windowNs));
  }
  if (!(tBucket >= 0.0))
  {
    throw std::invalid_argument("tBucket must not be negative, got " +
                                detail::shortNumber(tBucket));
  }
  constexpr double kNsPerYear = 365.0 * 24.0 * 3600.0 * 1e9;
  // Unsigned, so that stamps at the two ends of int64 do not overflow.
  auto elapsed = [](int64_t from, int64_t to)
  { return static_cast<uint64_t>(to) - static_cast<uint64_t>(from); };

  // Years to expiry at asofNs, zero for a quote that is not used. The years are
  // rounded, so an expiry at asofNs itself can come out a few nanoseconds later:
  // the last microsecond counts as over.
  constexpr double kOverYears = 1e3 / kNsPerYear;
  auto yearsLeft = [&](const DatedVolQuote& q)
  {
    if (q.tsNs > asofNs || q.t <= 0.0 || q.iv <= 0.0)
    {
      return 0.0;
    }
    const double left = q.t - static_cast<double>(elapsed(q.tsNs, asofNs)) / kNsPerYear;
    return left > kOverYears ? left : 0.0;
  };

  int64_t newest = std::numeric_limits<int64_t>::min();
  for (size_t i = 0; i < quotes.size(); ++i)
  {
    const DatedVolQuote& q = quotes[i];
    if (q.tsNs <= asofNs && (!(std::fabs(q.k) <= detail::kMaxLogMoneyness) || !std::isfinite(q.iv * q.iv * q.t)))
    {
      throw std::invalid_argument("quotes[" + std::to_string(i) +
                                  "] holds a value that is not finite or is too large");
    }
    if (yearsLeft(q) > 0.0)
    {
      newest = std::max(newest, q.tsNs);
    }
  }
  std::vector<DatedVolQuote> used;
  for (DatedVolQuote q : quotes)
  {
    q.t = yearsLeft(q);
    if (q.t > 0.0 && elapsed(q.tsNs, newest) <= static_cast<uint64_t>(windowNs))
    {
      used.push_back(q);
    }
  }
  std::sort(used.begin(), used.end(),
            [](const DatedVolQuote& l, const DatedVolQuote& r)
            { return l.t < r.t; });

  VolSurface surface;
  std::vector<double> ks;
  std::vector<double> ws;
  for (auto first = used.begin(); first != used.end();)
  {
    auto last = first + 1;
    while (last != used.end() && last->t - first->t <= tBucket)
    {
      ++last;
    }
    const double expiry = std::max_element(first, last, [](const auto& l, const auto& r)
                                           { return l.tsNs < r.tsNs; })
                              ->t;
    // Down to the vol, so that the order of the quotes changes nothing.
    std::sort(first, last, [](const DatedVolQuote& l, const DatedVolQuote& r)
              { return std::tie(l.k, r.tsNs, l.iv) < std::tie(r.k, l.tsNs, r.iv); });

    ks.clear();
    ws.clear();
    size_t strikes = 0;
    int64_t strikeTs = 0;
    for (auto q = first; q != last; ++q)
    {
      if (q == first || q->k != (q - 1)->k)
      {
        ++strikes;
        strikeTs = q->tsNs;
      }
      // A call and a put of one strike share a timestamp, and both count.
      if (q->tsNs == strikeTs)
      {
        ks.push_back(q->k);
        ws.push_back(q->iv * q->iv * expiry);
      }
    }
    if (strikes >= 5)
    {
      surface.addSlice(expiry, calibrateSVI(ks, ws));
    }
    first = last;
  }
  return surface;
}

}  // namespace lrvx::pricing
