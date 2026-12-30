#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numbers>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "lrvx/error/lrvx_error.h"

namespace lrvx::indicator
{

// Augmented Dickey-Fuller (ADF) stationarity test.
//
//   adf(x, max_lag, regression="c")
//
// Tests the null H0: y has a unit root (non-stationary) against the
// alternative H1: y is (trend-)stationary.
//
// Regression modes:
//   "n"  — no constant, no trend
//   "c"  — constant (drift)
//   "ct" — constant + linear trend
//
// Returns: { test_stat, p_value, used_lag }.
//   test_stat = β / SE(β) for the coefficient on y[t-1] in the regression
//      Δy[t] = α + δ*t + β*y[t-1] + Σ γ_i * Δy[t-i] + ε
//   used_lag = lag chosen via AIC over [0 .. max_lag]
//   p_value  = asymptotic, from the response surface of MacKinnon (1994), the
//              one statsmodels uses.
//
// The answer does not depend on the unit of the series, and with a constant in
// the regression not on its level either.
//
// Inherently batch over a window — no streaming variant.

enum class AdfRegression : uint8_t
{
  None = 0,          // "n"
  Constant = 1,      // "c"
  ConstantTrend = 2  // "ct"
};

inline AdfRegression parseAdfRegression(const std::string& s)
{
  if (s == "n")
  {
    return AdfRegression::None;
  }
  if (s == "c")
  {
    return AdfRegression::Constant;
  }
  if (s == "ct")
  {
    return AdfRegression::ConstantTrend;
  }
  throw lrvx::LrvxError(
      "E_ADF_001",
      "adf: regression must be one of \"n\", \"c\", or \"ct\".");
}

struct AdfResult
{
  double test_stat;
  double p_value;
  size_t used_lag;
};

namespace detail
{

[[noreturn]] inline void throwSingular()
{
  throw lrvx::LrvxError("E_ADF_004",
                        "adf: singular regression matrix; input may be constant or degenerate.");
}

// OLS via normal equations: solve (X^T X) β = X^T y, return β plus the
// residual sum-of-squares and the diagonal of (X^T X)^{-1} for SE estimates.
//
// Uses Gauss-Jordan elimination on the augmented (X^T X | I | X^T y) matrix.
// Every column of X is divided by its length first, so that one relative limit
// tells a singular matrix whatever the size of the data; beta and covDiag are
// given back for the columns as they came.
struct OlsFit
{
  std::vector<double> beta;     // size k
  std::vector<double> covDiag;  // diag of (X^T X)^{-1}
  double rss;                   // residual sum of squares
  size_t n;                     // sample size
  size_t k;                     // number of regressors
};

inline OlsFit olsFit(std::vector<double> X, size_t n, size_t k, const std::vector<double>& y)
{
  std::vector<double> length(k, 0.0);
  for (size_t a = 0; a < k; ++a)
  {
    double sumSq = 0.0;
    for (size_t i = 0; i < n; ++i)
    {
      sumSq += X[i * k + a] * X[i * k + a];
    }
    length[a] = std::sqrt(sumSq);
    if (length[a] == 0.0)
    {
      throwSingular();
    }
    for (size_t i = 0; i < n; ++i)
    {
      X[i * k + a] /= length[a];
    }
  }

  // X is row-major n x k. y is size n.
  std::vector<double> XtX(k * k, 0.0);
  std::vector<double> Xty(k, 0.0);

  for (size_t i = 0; i < n; ++i)
  {
    for (size_t a = 0; a < k; ++a)
    {
      double xa = X[i * k + a];
      Xty[a] += xa * y[i];
      for (size_t b = 0; b < k; ++b)
      {
        XtX[a * k + b] += xa * X[i * k + b];
      }
    }
  }

  // The columns have length 1, so a pivot is the part of a column, squared, that
  // the columns before it do not explain.
  constexpr double kSingular = 1e-13;

  // Augment [XtX | I] and run Gauss-Jordan to invert.
  std::vector<double> aug(k * (2 * k), 0.0);
  for (size_t i = 0; i < k; ++i)
  {
    for (size_t j = 0; j < k; ++j)
    {
      aug[i * (2 * k) + j] = XtX[i * k + j];
    }
    aug[i * (2 * k) + k + i] = 1.0;
  }

  for (size_t col = 0; col < k; ++col)
  {
    // Partial pivoting
    size_t pivot = col;
    double best = std::abs(aug[col * (2 * k) + col]);
    for (size_t r = col + 1; r < k; ++r)
    {
      double v = std::abs(aug[r * (2 * k) + col]);
      if (v > best)
      {
        best = v;
        pivot = r;
      }
    }
    if (best < kSingular)
    {
      throwSingular();
    }
    if (pivot != col)
    {
      for (size_t j = 0; j < 2 * k; ++j)
      {
        std::swap(aug[col * (2 * k) + j], aug[pivot * (2 * k) + j]);
      }
    }

    double piv = aug[col * (2 * k) + col];
    for (size_t j = 0; j < 2 * k; ++j)
    {
      aug[col * (2 * k) + j] /= piv;
    }
    for (size_t r = 0; r < k; ++r)
    {
      if (r == col)
      {
        continue;
      }
      double factor = aug[r * (2 * k) + col];
      if (factor == 0.0)
      {
        continue;
      }
      for (size_t j = 0; j < 2 * k; ++j)
      {
        aug[r * (2 * k) + j] -= factor * aug[col * (2 * k) + j];
      }
    }
  }

  // β = (XtX)^{-1} * Xty
  std::vector<double> beta(k, 0.0);
  for (size_t i = 0; i < k; ++i)
  {
    double s = 0.0;
    for (size_t j = 0; j < k; ++j)
    {
      s += aug[i * (2 * k) + k + j] * Xty[j];
    }
    beta[i] = s;
  }

  std::vector<double> covDiag(k, 0.0);
  for (size_t i = 0; i < k; ++i)
  {
    covDiag[i] = aug[i * (2 * k) + k + i];
  }

  // RSS
  double rss = 0.0;
  for (size_t i = 0; i < n; ++i)
  {
    double pred = 0.0;
    for (size_t a = 0; a < k; ++a)
    {
      pred += X[i * k + a] * beta[a];
    }
    double r = y[i] - pred;
    rss += r * r;
  }

  for (size_t i = 0; i < k; ++i)
  {
    beta[i] /= length[i];
    covDiag[i] /= length[i] * length[i];
  }

  return OlsFit{std::move(beta), std::move(covDiag), rss, n, k};
}

// Build the ADF regression for a given lag, comparing it against candidates
// up to maxLag on a FIXED sample.
//
// `lag` picks how many Δy lag terms this candidate regression carries;
// `maxLag` picks the sample window: every candidate starts at the same row
// x[maxLag+1], not at its own x[lag+1]. This matches the statsmodels
// adfuller(autolag="AIC") convention and is what makes AIC comparisons
// meaningful across lags -- comparing regressions fit on different numbers
// of observations lets AIC's n*ln(rss/n) term (not just the fit itself)
// swing the winner, which makes the chosen lag (and therefore the test
// statistic and the stationarity verdict) depend on how many observations
// happen to be available, and on nothing more principled than that.
// Returns true if regression succeeded; fit is populated.
inline bool buildAdfRegression(std::span<const double> x, size_t lag, size_t maxLag,
                               AdfRegression reg, OlsFit& outFit, size_t& outBetaIdx)
{
  const size_t T = x.size();
  // We need x[t-1] and x[t-1-lag] for every candidate up to maxLag, so the
  // first usable t -- for every candidate alike -- is maxLag+1.
  if (T <= maxLag + 1)
  {
    return false;
  }
  const size_t start = maxLag + 1;
  const size_t n = T - start;

  // Number of regressors:
  //   1 for y[t-1]
  // + lag terms for Δy[t-1] .. Δy[t-lag]
  // + intercept and/or trend
  size_t k = 1 + lag;
  if (reg == AdfRegression::Constant)
  {
    k += 1;
  }
  else if (reg == AdfRegression::ConstantTrend)
  {
    k += 2;
  }

  if (n <= k)
  {
    return false;
  }

  std::vector<double> X(n * k, 0.0);
  std::vector<double> y(n, 0.0);

  for (size_t i = 0; i < n; ++i)
  {
    size_t t = start + i;
    y[i] = x[t] - x[t - 1];

    size_t col = 0;
    if (reg == AdfRegression::Constant || reg == AdfRegression::ConstantTrend)
    {
      X[i * k + col++] = 1.0;
    }
    if (reg == AdfRegression::ConstantTrend)
    {
      // Trend term — start at 1 to mirror conventional formulations.
      X[i * k + col++] = static_cast<double>(i + 1);
    }
    outBetaIdx = col;
    X[i * k + col++] = x[t - 1];

    for (size_t L = 1; L <= lag; ++L)
    {
      X[i * k + col++] = x[t - L] - x[t - L - 1];
    }
  }

  outFit = olsFit(std::move(X), n, k, y);
  return true;
}

// Asymptotic p-value of the statistic for one series (N = 1): the normal CDF of a
// polynomial in the statistic, one for the left tail and one for the rest.
// J. G. MacKinnon, "Approximate Asymptotic Distribution Functions for Unit-Root
// and Cointegration Tests", Journal of Business & Economic Statistics 12 (1994),
// tables 3 and 4.
inline double adfPValue(double tau, AdfRegression reg)
{
  struct Surface
  {
    double min;       // below it p is 0
    double leftTail;  // up to it the polynomial for small p is used
    double max;       // above it p is 1
    std::array<double, 3> small;
    std::array<double, 4> large;
  };
  static constexpr Surface kNone{-19.04,
                                 -1.04,
                                 std::numeric_limits<double>::infinity(),
                                 {0.6344, 1.2378, 0.032496},
                                 {0.4797, 0.93557, -0.06999, 0.033066}};
  static constexpr Surface kConstant{-18.83,
                                     -1.61,
                                     2.74,
                                     {2.1659, 1.4412, 0.038269},
                                     {1.7339, 0.93202, -0.12745, -0.010368}};
  static constexpr Surface kTrend{-16.18,
                                  -2.89,
                                  0.7,
                                  {3.2512, 1.6047, 0.049588},
                                  {2.5261, 0.61654, -0.37956, -0.060285}};

  const Surface& f = reg == AdfRegression::None            ? kNone
                     : reg == AdfRegression::ConstantTrend ? kTrend
                                                           : kConstant;
  if (tau > f.max)
  {
    return 1.0;
  }
  if (tau < f.min)
  {
    return 0.0;
  }
  const double z =
      tau <= f.leftTail
          ? f.small[0] + tau * (f.small[1] + tau * f.small[2])
          : f.large[0] + tau * (f.large[1] + tau * (f.large[2] + tau * f.large[3]));
  return 0.5 * std::erfc(-z / std::numbers::sqrt2);
}

// The series the regression is run on. With a constant in the regression the
// level does not matter, so the first value is taken off before anything is
// squared: a price that is large against its own moves would lose its digits
// there. The result is then scaled by a power of two, which is exact, to around
// 1. The statistic is the same for every scale, but the squares of very small or
// very large numbers do not fit a double.
//
// `rounding` is what the rounding of the input can put into one step of it. A
// regression that leaves no more than that has nothing to test: the series is a
// straight line, or follows its own past exactly.
struct AdfSeries
{
  std::vector<double> values;
  double rounding;
};

inline AdfSeries adfNormalize(std::span<const double> x, AdfRegression reg)
{
  std::vector<double> z(x.begin(), x.end());
  if (std::all_of(z.begin(), z.end(), [&](double v)
                  { return v == z.front(); }))
  {
    throwSingular();
  }
  double largestInput = 0.0;
  for (double v : z)
  {
    largestInput = std::max(largestInput, std::abs(v));
  }
  double rounding = 8.0 * std::numeric_limits<double>::epsilon() * largestInput;
  if (reg != AdfRegression::None)
  {
    for (double& v : z)
    {
      v -= x.front();
    }
  }
  double largest = 0.0;
  for (double v : z)
  {
    largest = std::max(largest, std::abs(v));
  }
  if (std::isfinite(largest))
  {
    const int exponent = std::ilogb(largest);
    for (double& v : z)
    {
      v = std::scalbn(v, -exponent);
    }
    rounding = std::scalbn(rounding, -exponent);
  }
  return {std::move(z), rounding};
}

}  // namespace detail

inline AdfResult adf(std::span<const double> x, size_t max_lag,
                     AdfRegression reg = AdfRegression::Constant)
{
  if (x.size() < 4)
  {
    throw lrvx::LrvxError(
        "E_ADF_002",
        "adf: input too short; need at least 4 observations.");
  }
  for (double v : x)
  {
    if (std::isnan(v))
    {
      throw lrvx::LrvxError(
          "E_ADF_003",
          "adf: input array contains NaN values; clean the series before testing.");
    }
  }

  const detail::AdfSeries series = detail::adfNormalize(x, reg);

  // AIC-based lag selection over [0 .. max_lag]. Pick the lag minimising AIC.
  size_t bestLag = 0;
  double bestAic = std::numeric_limits<double>::infinity();
  detail::OlsFit bestFit;
  size_t bestBetaIdx = 0;
  bool found = false;

  for (size_t lag = 0; lag <= max_lag; ++lag)
  {
    detail::OlsFit fit;
    size_t betaIdx = 0;
    if (!detail::buildAdfRegression(series.values, lag, max_lag, reg, fit, betaIdx))
    {
      break;
    }
    if (fit.rss <= static_cast<double>(fit.n) * series.rounding * series.rounding)
    {
      detail::throwSingular();
    }
    // AIC = n * ln(rss/n) + 2*k.
    double aic = static_cast<double>(fit.n) * std::log(fit.rss / static_cast<double>(fit.n)) +
                 2.0 * static_cast<double>(fit.k);
    if (aic < bestAic)
    {
      bestAic = aic;
      bestLag = lag;
      bestFit = std::move(fit);
      bestBetaIdx = betaIdx;
      found = true;
    }
  }

  if (!found)
  {
    throw lrvx::LrvxError(
        "E_ADF_002",
        "adf: input too short for the requested max_lag and regression.");
  }

  // t-statistic for the y[t-1] coefficient.
  double beta = bestFit.beta[bestBetaIdx];
  double sigma2 = bestFit.rss / static_cast<double>(bestFit.n - bestFit.k);
  if (sigma2 <= 0.0 || bestFit.covDiag[bestBetaIdx] <= 0.0)
  {
    throw lrvx::LrvxError(
        "E_ADF_004",
        "adf: degenerate regression — input may be constant or numerically unstable.");
  }
  double se = std::sqrt(sigma2 * bestFit.covDiag[bestBetaIdx]);
  double tau = beta / se;

  return AdfResult{tau, detail::adfPValue(tau, reg), bestLag};
}

inline AdfResult adf(std::span<const double> x, size_t max_lag, const std::string& regression)
{
  return adf(x, max_lag, parseAdfRegression(regression));
}

}  // namespace lrvx::indicator
