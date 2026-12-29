#include <gtest/gtest.h>

#include "lrvx/pricing/svi.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <random>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace lrvx::pricing;

namespace
{
// Sample total variance from a known slice at a spread of log-moneyness points.
void sampleSlice(const SVIParams& truth, std::vector<double>& k, std::vector<double>& w,
                 int n = 11, double kLo = -0.5, double kHi = 0.5)
{
  k.clear();
  w.clear();
  for (int i = 0; i < n; ++i)
  {
    const double kk = kLo + (kHi - kLo) * (static_cast<double>(i) / (n - 1));
    k.push_back(kk);
    w.push_back(truth.totalVariance(kk));
  }
}

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
constexpr double kInf = std::numeric_limits<double>::infinity();
constexpr int64_t kMinute = 60'000'000'000;
constexpr int64_t kHour = 60 * kMinute;
constexpr int64_t kDay = 24 * kHour;
constexpr int64_t kNow = 1'700'000'000'000'000'000;

double yearsBetween(int64_t from, int64_t to)
{
  return static_cast<double>(to - from) / (365.0 * static_cast<double>(kDay));
}

// The same numbers on every standard library.
class Random
{
 public:
  explicit Random(uint64_t seed) : _engine(seed) {}
  double real(double lo, double hi)
  {
    return lo + (hi - lo) * (static_cast<double>(_engine() >> 11) * 0x1.0p-53);
  }
  int64_t integer(int64_t lo, int64_t hi)
  {
    return lo + static_cast<int64_t>(_engine() % static_cast<uint64_t>(hi - lo + 1));
  }
  template <typename T>
  void shuffle(std::vector<T>& values)
  {
    for (size_t i = values.size(); i > 1; --i)
    {
      std::swap(values[i - 1], values[static_cast<size_t>(integer(0, static_cast<int64_t>(i) - 1))]);
    }
  }

 private:
  std::mt19937_64 _engine;
};

// The largest error of the fitted vol at the strikes the slice was sampled at.
double worstVolError(const SVIParams& truth, double kLo, double kHi, int n, double t)
{
  std::vector<double> k, w;
  sampleSlice(truth, k, w, n, kLo, kHi);
  const SVIParams fit = calibrateSVI(k, w);
  double worst = 0.0;
  for (const double kk : k)
  {
    worst = std::max(worst, std::fabs(fit.impliedVol(kk, t) - truth.impliedVol(kk, t)));
  }
  return worst;
}

template <typename F>
std::string refusal(F&& call)
{
  try
  {
    call();
  }
  catch (const std::invalid_argument& e)
  {
    return e.what();
  }
  return "no error";
}

std::vector<std::array<double, 6>> values(const VolSurface& surface)
{
  std::vector<std::array<double, 6>> out;
  for (const VolSliceFit& s : surface.slices())
  {
    out.push_back({s.t, s.params.a, s.params.b, s.params.rho, s.params.m, s.params.sigma});
  }
  return out;
}

const std::vector<double> kStrikes{-0.4, -0.3, -0.2, -0.1, 0.0, 0.1, 0.2, 0.3, 0.4};

// A smile whose total variance is an SVI slice at any expiry.
double smileVol(double k, double level)
{
  return level * std::sqrt(SVIParams{0.9, 0.5, -0.3, 0.05, 0.3}.totalVariance(k));
}

DatedVolQuote quoteAt(int64_t tsNs, int64_t expiryNs, double k, double iv)
{
  return {tsNs, yearsBetween(tsNs, expiryNs), k, iv};
}

std::vector<DatedVolQuote> chain(int64_t tsNs, int64_t expiryNs, double level,
                                 const std::vector<double>& strikes = kStrikes)
{
  std::vector<DatedVolQuote> quotes;
  for (const double k : strikes)
  {
    quotes.push_back(quoteAt(tsNs, expiryNs, k, smileVol(k, level)));
  }
  return quotes;
}

std::vector<DatedVolQuote> join(std::vector<DatedVolQuote> all,
                                const std::vector<DatedVolQuote>& more)
{
  all.insert(all.end(), more.begin(), more.end());
  return all;
}

void expectSmile(const VolSurface& surface, double t, double level)
{
  for (const double k : kStrikes)
  {
    EXPECT_NEAR(surface.impliedVol(k, t), smileVol(k, level), 1e-4) << "k=" << k << " t=" << t;
  }
}

struct Observation
{
  int64_t tsNs;
  int64_t expiryNs;
  double k;
  bool usable;
};

// The rules of buildSurfaceAsOf in plain code: for each expiry and strike, the
// indices of the quotes that count.
std::map<int64_t, std::map<double, std::vector<size_t>>> pickQuotes(
    const std::vector<Observation>& seen, int64_t asofNs, int64_t windowNs)
{
  auto live = [&](const Observation& o)
  { return o.usable && o.tsNs <= asofNs && o.expiryNs > asofNs; };
  int64_t newest = 0;
  for (const Observation& o : seen)
  {
    if (live(o))
    {
      newest = std::max(newest, o.tsNs);
    }
  }
  std::map<int64_t, std::map<double, std::vector<size_t>>> picked;
  for (size_t i = 0; i < seen.size(); ++i)
  {
    if (!live(seen[i]) || seen[i].tsNs < newest - windowNs)
    {
      continue;
    }
    std::vector<size_t>& last = picked[seen[i].expiryNs][seen[i].k];
    if (!last.empty() && seen[last.front()].tsNs < seen[i].tsNs)
    {
      last.clear();
    }
    if (last.empty() || seen[last.front()].tsNs == seen[i].tsNs)
    {
      last.push_back(i);
    }
  }
  std::erase_if(picked, [](const auto& expiry)
                { return expiry.second.size() < 5; });
  return picked;
}

// The largest variance is the unit, as for a caller who looks at relative errors.
double rmsError(const SVIParams& p, const std::vector<double>& k, const std::vector<double>& w)
{
  double sum = 0.0;
  for (size_t i = 0; i < k.size(); ++i)
  {
    sum += std::pow(p.totalVariance(k[i]) - w[i], 2);
  }
  return std::sqrt(sum / static_cast<double>(k.size())) / *std::max_element(w.begin(), w.end());
}

std::vector<double> unevenStrikes(Random& random, double lo, double hi, int64_t n)
{
  std::vector<double> k{lo, hi};
  while (static_cast<int64_t>(k.size()) < n)
  {
    k.push_back(random.real(lo, hi));
  }
  std::sort(k.begin(), k.end());
  return k;
}

enum class Limit
{
  None,
  ZeroVariance,  // the minimum of the smile is zero and the points pull it lower
  Rho            // rho is at the end of its range and the points pull it further
};

// Variances around a smile with errors that no change of its parameters makes
// smaller: they are orthogonal to the derivatives of the smile, and at a limit
// they point out of the allowed range. The smile is then the least-squares one of
// its neighbourhood, and the fit must not be worse.
std::vector<double> variancesAround(const SVIParams& p, const std::vector<double>& k, Limit limit,
                                    double noise, Random& random)
{
  const size_t n = k.size();
  const double q = std::sqrt(1.0 - p.rho * p.rho);
  std::vector<std::vector<double>> slopes(5, std::vector<double>(n));
  for (size_t i = 0; i < n; ++i)
  {
    const double z = k[i] - p.m;
    const double r = std::sqrt(z * z + p.sigma * p.sigma);
    // By b, m, sigma, rho and a.
    slopes[0][i] = p.rho * z + r;
    slopes[1][i] = -p.b * (p.rho + z / r);
    slopes[2][i] = p.b * p.sigma / r;
    slopes[3][i] = p.b * z;
    slopes[4][i] = 1.0;
    if (limit == Limit::ZeroVariance)
    {
      // a follows the others so that the minimum stays at zero.
      slopes[0][i] -= p.sigma * q;
      slopes[2][i] -= p.b * q;
      slopes[3][i] += p.b * p.sigma * p.rho / q;
    }
  }
  std::vector<double> outwards;
  if (limit == Limit::ZeroVariance)
  {
    outwards.assign(n, -1.0);
    slopes.pop_back();
  }
  else if (limit == Limit::Rho)
  {
    outwards = slopes[3];
    for (double& v : outwards)
    {
      v *= p.rho;
    }
    slopes.erase(slopes.begin() + 3);
  }

  auto dot = [&](const std::vector<double>& l, const std::vector<double>& r)
  {
    double sum = 0.0;
    for (size_t i = 0; i < n; ++i)
    {
      sum += l[i] * r[i];
    }
    return sum;
  };
  std::vector<double> e(n);
  for (double& v : e)
  {
    v = random.real(-1.0, 1.0);
  }
  std::vector<std::vector<double>> basis;
  slopes.push_back(e);
  for (std::vector<double>& s : slopes)
  {
    for (int pass = 0; pass < 2; ++pass)
    {
      for (const std::vector<double>& u : basis)
      {
        const double along = dot(s, u);
        for (size_t i = 0; i < n; ++i)
        {
          s[i] -= along * u[i];
        }
      }
    }
    const double length = std::sqrt(dot(s, s));
    for (double& v : s)
    {
      v /= length;
    }
    basis.push_back(s);
  }
  e = basis.back();
  const double sign = !outwards.empty() && dot(e, outwards) < 0.0 ? -1.0 : 1.0;

  double top = 0.0;
  for (const double kk : k)
  {
    top = std::max(top, p.totalVariance(kk));
  }
  double size = noise * top;
  for (size_t i = 0; i < n; ++i)
  {
    if (sign * e[i] < 0.0)
    {
      size = std::min(size, 0.9 * p.totalVariance(k[i]) / std::fabs(e[i]));
    }
  }
  std::vector<double> w(n);
  for (size_t i = 0; i < n; ++i)
  {
    w[i] = p.totalVariance(k[i]) + size * sign * e[i];
  }
  return w;
}

// The search can still stop in another hollow of the error, so a slice in a
// thousand is let off, but not one that is worse by a per cent.
void expectNoBetterSmile(Limit limit, uint64_t seed, int slices)
{
  Random random(seed);
  int missed = 0;
  for (int i = 0; i < slices; ++i)
  {
    const double sd = random.real(0.05, 0.8);
    SVIParams best;
    best.b = random.real(0.05, 0.4) * sd;
    best.rho = random.real(-0.7, 0.7);
    best.m = random.real(-0.5, 0.5) * sd;
    best.sigma = random.real(0.2, 1.0) * sd;
    if (limit == Limit::Rho)
    {
      best.rho = random.integer(0, 1) == 0 ? 1.0 - 1e-9 : 1e-9 - 1.0;
    }
    const double lowest = limit == Limit::ZeroVariance ? 0.0 : random.real(0.2, 1.0) * sd * sd;
    best.a = lowest - best.b * best.sigma * std::sqrt(1.0 - best.rho * best.rho);
    const auto k = unevenStrikes(random, best.m - random.real(1.0, 2.5) * sd,
                                 best.m + random.real(1.0, 2.5) * sd, random.integer(8, 25));
    const auto w = variancesAround(best, k, limit, random.real(0.001, 0.05), random);
    const SVIParams fit = calibrateSVI(k, w);
    const double expected = rmsError(best, k, w);
    missed += rmsError(fit, k, w) > expected * 1.0001 + 1e-9 ? 1 : 0;
    EXPECT_LE(rmsError(fit, k, w), expected * 1.01 + 1e-9)
        << "slice " << i << " of " << k.size() << " points, a=" << best.a << " b=" << best.b
        << " rho=" << best.rho << " m=" << best.m << " sigma=" << best.sigma;
    EXPECT_GE(fit.minTotalVariance(), -1e-12 * (std::fabs(fit.a) + fit.b * fit.sigma));
  }
  EXPECT_LE(missed, slices / 1000) << "of " << slices;
}
}  // namespace

// Calibrating to points sampled from a known arbitrage-free slice must recover a
// fit that reproduces the same total-variance curve.
TEST(SVISurfaceTest, RecoversKnownSlice)
{
  SVIParams truth{0.04, 0.10, -0.30, 0.0, 0.20};
  ASSERT_TRUE(isButterflyFree(truth));

  std::vector<double> k, w;
  sampleSlice(truth, k, w);
  const SVIParams fit = calibrateSVI(k, w);

  for (size_t i = 0; i < k.size(); ++i)
  {
    EXPECT_NEAR(fit.totalVariance(k[i]), truth.totalVariance(k[i]), 1e-4)
        << "k=" << k[i];
  }
  EXPECT_TRUE(isButterflyFree(fit));
}

// The butterfly check flags a slice whose steep wings imply a negative density.
TEST(SVISurfaceTest, ButterflyArbitrageDetected)
{
  SVIParams sane{0.04, 0.10, -0.30, 0.0, 0.20};
  EXPECT_TRUE(isButterflyFree(sane));

  // Large b with extreme skew bends the smile enough to violate convexity.
  SVIParams arb{0.01, 1.20, -0.99, 0.0, 0.02};
  EXPECT_FALSE(isButterflyFree(arb));
}

// Implied vol from the slice is the square root of total variance over time.
TEST(SVISurfaceTest, ImpliedVolMatchesTotalVariance)
{
  SVIParams p{0.04, 0.10, -0.30, 0.0, 0.20};
  const double t = 0.5;
  const double k = 0.1;
  EXPECT_NEAR(p.impliedVol(k, t), std::sqrt(p.totalVariance(k) / t), 1e-12);
}

// Across two stacked slices the surface interpolates in total variance: at an
// intermediate expiry the vol sits between the two, and total variance is
// monotone in time (calendar-free).
TEST(SVISurfaceTest, SurfaceInterpolatesBetweenSlices)
{
  VolSurface s;
  s.addSlice(0.25, SVIParams{0.03, 0.08, -0.2, 0.0, 0.2});
  s.addSlice(1.00, SVIParams{0.06, 0.10, -0.2, 0.0, 0.2});

  const double k = 0.0;
  const double wLo = s.totalVariance(k, 0.25);
  const double wHi = s.totalVariance(k, 1.00);
  const double wMid = s.totalVariance(k, 0.625);  // midpoint in t
  EXPECT_GT(wMid, wLo);
  EXPECT_LT(wMid, wHi);
  EXPECT_NEAR(wMid, 0.5 * (wLo + wHi), 1e-9);  // linear in variance at the midpoint

  EXPECT_TRUE(s.isCalendarFree());
  EXPECT_GT(s.impliedVol(k, 0.625), 0.0);
}

// A surface whose later expiry has LOWER total variance than an earlier one is
// calendar-arbitrageable.
TEST(SVISurfaceTest, CalendarArbitrageDetected)
{
  VolSurface s;
  s.addSlice(0.25, SVIParams{0.06, 0.08, -0.2, 0.0, 0.2});  // high variance, short expiry
  s.addSlice(1.00, SVIParams{0.03, 0.08, -0.2, 0.0, 0.2});  // lower variance, long expiry
  EXPECT_FALSE(s.isCalendarFree());
}

// The point-in-time build must ignore any quote stamped after the as-of date —
// no lookahead. A whole expiry that only has future quotes must not appear.
TEST(SVISurfaceTest, AsOfDateExcludesFutureQuotes)
{
  SVIParams shape{0.04, 0.10, -0.30, 0.0, 0.20};
  std::vector<DatedVolQuote> quotes;

  // Expiry A (t=0.25): quotes stamped at ts=1000 (past).
  // Expiry B (t=1.00): quotes stamped at ts=5000 (future relative to asof=2000).
  for (int i = 0; i < 7; ++i)
  {
    const double k = -0.4 + 0.8 * (i / 6.0);
    const double ivA = std::sqrt(shape.totalVariance(k) / 0.25);
    const double ivB = std::sqrt(shape.totalVariance(k) / 1.00);
    quotes.push_back({1000, 0.25, k, ivA});
    quotes.push_back({5000, 1.00, k, ivB});
  }

  const VolSurface early = buildSurfaceAsOf(quotes, /*asofNs=*/2000, /*windowNs=*/0);
  ASSERT_EQ(early.sliceCount(), 1u);  // only expiry A survived
  EXPECT_NEAR(early.slices().front().t, 0.25, 1e-9);

  const VolSurface late = buildSurfaceAsOf(quotes, /*asofNs=*/9000, /*windowNs=*/8000);
  ASSERT_EQ(late.sliceCount(), 2u);  // both expiries now visible
}

// A thin expiry (fewer than 5 quotes) cannot identify the 5 SVI parameters and
// is dropped rather than producing a garbage slice.
TEST(SVISurfaceTest, ThinExpiryDropped)
{
  std::vector<DatedVolQuote> quotes;
  for (int i = 0; i < 3; ++i)
  {
    quotes.push_back({100, 0.5, -0.1 + 0.1 * i, 0.6});
  }
  const VolSurface s = buildSurfaceAsOf(quotes, 1000, 0);
  EXPECT_EQ(s.sliceCount(), 0u);
}

// Input that cannot be fitted is refused, and the message says what is wrong.
TEST(SVISurfaceTest, CalibrationRefusesBadInput)
{
  std::vector<double> k, w;
  sampleSlice(SVIParams{0.04, 0.10, -0.30, 0.0, 0.20}, k, w);

  auto message = [](const std::vector<double>& ks, const std::vector<double>& ws) -> std::string
  {
    try
    {
      calibrateSVI(ks, ws);
    }
    catch (const std::invalid_argument& e)
    {
      return e.what();
    }
    return "no error";
  };
  auto with = [](std::vector<double> values, size_t i, double value)
  {
    values[i] = value;
    return values;
  };
  auto first = [](const std::vector<double>& values, size_t n)
  { return std::vector<double>(values.begin(), values.begin() + n); };

  const std::string lengths =
      "log_moneyness and total_variance must have the same length, at least 5; got ";
  EXPECT_EQ(message(k, first(w, 5)), lengths + "11 and 5");
  EXPECT_EQ(message(first(k, 5), w), lengths + "5 and 11");
  EXPECT_EQ(message(k, {}), lengths + "11 and 0");
  EXPECT_EQ(message({}, {}), lengths + "0 and 0");
  EXPECT_EQ(message(first(k, 4), first(w, 4)), lengths + "4 and 4");

  const double nan = std::numeric_limits<double>::quiet_NaN();
  const double inf = std::numeric_limits<double>::infinity();
  EXPECT_EQ(message(with(k, 3, nan), w), "log_moneyness[3] is not finite or is too large");
  EXPECT_EQ(message(with(k, 10, -inf), w), "log_moneyness[10] is not finite or is too large");
  for (const double bad : {nan, inf, -0.01})
  {
    EXPECT_EQ(message(k, with(w, 2, bad)).rfind("total_variance[2] must be finite", 0), 0u) << bad;
  }

  EXPECT_EQ(message(first(k, 5), first(w, 5)), "no error");
  EXPECT_EQ(message(k, with(w, 2, 0.0)), "no error");
}

TEST(SVISurfaceTest, FitReproducesASliceAtEveryExpiryAndStrikeRange)
{
  struct Shape
  {
    double slope, rho, m, sigma;
  };
  const std::vector<Shape> shapes{
      {0.2, -0.3, 0.0, 0.8}, {0.3, 0.0, 0.0, 0.5}, {0.15, 0.2, 0.3, 0.7}, {0.5, 0.5, 0.1, 0.3}};
  // In standard deviations of the underlying over the life of the expiry.
  const std::vector<std::pair<double, double>> ranges{
      {-0.5, 0.5}, {-2.0, 2.0}, {-4.0, 4.0}, {0.0, 2.0}, {-2.0, 0.0}, {0.5, 3.0}, {-3.0, -0.5}};
  for (const double hours : {1.0, 24.0, 7 * 24.0, 30 * 24.0, 365 * 24.0, 3 * 365 * 24.0})
  {
    const double t = hours / (365 * 24.0);
    for (const double vol : {0.2, 0.6, 1.5})
    {
      const double sd = vol * std::sqrt(t);
      for (const Shape& s : shapes)
      {
        SVIParams truth{0.0, s.slope * sd, s.rho, s.m * sd, s.sigma * sd};
        truth.a = 0.9 * sd * sd - truth.b * truth.sigma * std::sqrt(1.0 - s.rho * s.rho);
        for (const auto& [lo, hi] : ranges)
        {
          for (const int n : {5, 9, 31})
          {
            EXPECT_LT(worstVolError(truth, lo * sd, hi * sd, n, t), 1e-3 * vol)
                << "hours=" << hours << " vol=" << vol << " rho=" << s.rho << " strikes " << lo
                << ".." << hi << " n=" << n;
          }
        }
      }
    }
  }
}

TEST(SVISurfaceTest, FitReproducesShallowAndSkewedSmiles)
{
  struct Case
  {
    SVIParams truth;
    double lo, hi;
    int n;
  };
  const std::vector<Case> cases{{{0.10, 0.10, -0.2, 0.0, 0.40}, -0.2, 0.2, 21},
                                {{0.10, 0.20, -0.7, 0.0, 0.20}, 0.0, 0.3, 21},
                                {{0.10, 0.30, 0.0, -0.2, 0.05}, -0.3, 0.3, 11},
                                {{0.04, 0.20, -0.7, -0.1, 0.20}, -0.5, 0.5, 5}};
  for (const Case& c : cases)
  {
    EXPECT_LT(worstVolError(c.truth, c.lo, c.hi, c.n, 0.25), 0.002)
        << "a=" << c.truth.a << " b=" << c.truth.b << " rho=" << c.truth.rho
        << " m=" << c.truth.m << " sigma=" << c.truth.sigma;
  }
}

TEST(SVISurfaceTest, FitReproducesAnySlice)
{
  Random random(1);
  int off = 0;
  double worst = 0.0;
  constexpr int kSlices = 3000;
  for (int i = 0; i < kSlices; ++i)
  {
    const double t = std::exp(random.real(std::log(1.0 / 8760.0), std::log(3.0)));
    const double sd = random.real(0.3, 1.2) * std::sqrt(t);
    SVIParams truth;
    truth.b = random.real(0.05, 0.4) * sd;
    truth.rho = random.real(-0.7, 0.3);
    truth.m = random.real(-0.5, 0.5) * sd;
    truth.sigma = random.real(0.3, 1.5) * sd;
    truth.a = random.real(0.2, 1.0) * sd * sd -
              truth.b * truth.sigma * std::sqrt(1.0 - truth.rho * truth.rho);
    const double centre = random.real(-1.0, 1.0) * sd;
    const double half = random.real(0.5, 3.0) * sd;
    const double error = worstVolError(truth, centre - half, centre + half,
                                       static_cast<int>(random.integer(5, 20)), t);
    off += error > 0.002 ? 1 : 0;
    worst = std::max(worst, error);
  }
  EXPECT_EQ(off, 0) << "of " << kSlices << ", the worst vol is off by " << worst;
}

TEST(SVISurfaceTest, FitIsAValidSliceForAnyAcceptedInput)
{
  Random random(2);
  const std::vector<std::pair<std::string, std::function<double(double)>>> shapes{
      {"noise", [&](double)
       { return random.real(0.0, 1.0); }},
      {"rising line", [](double z)
       { return 1.0 + z; }},
      {"falling line", [](double z)
       { return 1.5 - z; }},
      {"V touching zero", [](double z)
       { return std::fabs(z - 0.25); }},
      {"concave", [](double z)
       { return 1.0 - z * z; }},
      {"constant", [](double)
       { return 1.0; }},
      {"all zero", [](double)
       { return 0.0; }},
      {"one spike", [](double z)
       { return std::fabs(z) < 0.1 ? 1.0 : 0.0; }},
      {"many magnitudes", [&](double)
       { return std::exp(random.real(-300.0, 0.0)); }}};
  for (int round = 0; round < 40; ++round)
  {
    for (const auto& [name, shape] : shapes)
    {
      const int n = round % 4 == 0 ? 5 : static_cast<int>(random.integer(5, 21));
      const double centre = random.real(-1.0, 1.0);
      const double width = round % 8 == 1 ? 0.0 : std::exp(random.real(-8.0, 2.0));
      const double scale = std::exp(random.real(-14.0, 2.0));
      const bool repeated = round % 8 == 2;
      std::vector<double> k, w;
      for (int i = 0; i < n; ++i)
      {
        const double z = 2.0 * (repeated ? i / 2 : i) / (n - 1) - 1.0;
        k.push_back(centre + width * z);
        w.push_back(scale * shape(z));
      }
      SCOPED_TRACE(name + ", " + std::to_string(n) + " points, strikes " + std::to_string(centre) +
                   " +- " + std::to_string(width) + ", scale " + std::to_string(scale));

      const SVIParams fit = calibrateSVI(k, w);
      EXPECT_TRUE(std::isfinite(fit.a) && std::isfinite(fit.b) && std::isfinite(fit.m) &&
                  std::isfinite(fit.sigma));
      EXPECT_GE(fit.b, 0.0);
      EXPECT_LT(std::fabs(fit.rho), 1.0);
      EXPECT_GT(fit.sigma, 0.0);
      EXPECT_GE(fit.minTotalVariance(), -1e-12 * (std::fabs(fit.a) + fit.b * fit.sigma));
      VolSurface surface;
      EXPECT_NO_THROW(surface.addSlice(0.5, fit));

      // A flat slice is one of the candidates, so the fit is never worse.
      double mean = 0.0;
      for (const double v : w)
      {
        mean += v / n;
      }
      const double unit = mean > 0.0 ? mean : 1.0;
      double error = 0.0;
      double flatError = 0.0;
      for (int i = 0; i < n; ++i)
      {
        error += std::pow((fit.totalVariance(k[i]) - w[i]) / unit, 2);
        flatError += std::pow((mean - w[i]) / unit, 2);
      }
      EXPECT_LE(error, flatError * (1.0 + 1e-6) + 1e-9);
    }
  }
}

TEST(SVISurfaceTest, FitReproducesStraightLinesAndCorners)
{
  const std::vector<std::pair<std::string, std::function<double(double)>>> shapes{
      {"rising line", [](double k)
       { return 0.05 + 0.1 * k; }},
      {"falling line", [](double k)
       { return 0.05 - 0.1 * k; }},
      {"line from zero", [](double k)
       { return 0.1 * (k + 0.4); }},
      {"V touching zero", [](double k)
       { return 0.1 * std::fabs(k - 0.1); }},
      {"skewed V", [](double k)
       { return 0.02 + 0.1 * std::fabs(k) - 0.05 * k; }},
      {"flat, then rising", [](double k)
       { return 0.02 + 0.1 * std::max(k, 0.0); }},
      {"constant", [](double)
       { return 0.05; }},
      {"all zero", [](double)
       { return 0.0; }}};
  for (const auto& [name, shape] : shapes)
  {
    for (const int n : {5, 9, 21})
    {
      std::vector<double> k, w;
      for (int i = 0; i < n; ++i)
      {
        k.push_back(-0.4 + 0.8 * i / (n - 1));
        w.push_back(std::max(shape(k.back()), 0.0));
      }
      const SVIParams fit = calibrateSVI(k, w);
      for (int i = 0; i < n; ++i)
      {
        EXPECT_NEAR(fit.totalVariance(k[i]), w[i], 1e-5) << name << " n=" << n << " k=" << k[i];
      }
    }
  }
}

// A corner is the limit of sigma going to zero.
TEST(SVISurfaceTest, FitOfACornerKeepsSigmaAboveZero)
{
  Random random(7);
  for (int i = 0; i < 1500; ++i)
  {
    const int64_t half = random.integer(2, 8);
    const double corner = static_cast<double>(random.integer(-half, half)) / static_cast<double>(half);
    const double level = random.real(0.0, 1.0);
    std::vector<double> k, w;
    for (int64_t j = -half; j <= half; ++j)
    {
      k.push_back(static_cast<double>(j) / static_cast<double>(half));
      w.push_back(level + std::fabs(k.back() - corner));
    }
    const SVIParams fit = calibrateSVI(k, w);
    EXPECT_GT(fit.sigma, 0.0) << "corner " << corner << " level " << level;
    VolSurface surface;
    EXPECT_NO_THROW(surface.addSlice(0.5, fit)) << "corner " << corner << " level " << level;
  }
}

TEST(SVISurfaceTest, FitPassesBetweenRepeatedStrikes)
{
  const SVIParams truth{0.04, 0.10, -0.30, 0.0, 0.20};
  std::vector<double> k, w;
  for (const double kk : kStrikes)
  {
    for (const double off : {-0.002, 0.002})
    {
      k.push_back(kk);
      w.push_back(truth.totalVariance(kk) + off);
    }
  }
  const SVIParams fit = calibrateSVI(k, w);
  for (const double kk : kStrikes)
  {
    EXPECT_NEAR(fit.totalVariance(kk), truth.totalVariance(kk), 1e-5) << "k=" << kk;
  }

  const SVIParams oneStrike =
      calibrateSVI(std::vector<double>(5, 0.1), {0.03, 0.04, 0.05, 0.06, 0.07});
  EXPECT_NEAR(oneStrike.totalVariance(0.1), 0.05, 1e-6);
}

TEST(SVISurfaceTest, FitScalesWithTheInput)
{
  std::vector<double> k, w;
  sampleSlice(SVIParams{0.04, 0.10, -0.30, 0.05, 0.20}, k, w);
  const SVIParams unit = calibrateSVI(k, w);
  // Powers of two scale without rounding.
  for (const double kScale : {1.0 / 1024.0, 1.0, 8.0})
  {
    for (const double wScale : {1.0 / 1048576.0, 1.0, 16.0})
    {
      std::vector<double> ks = k;
      std::vector<double> ws = w;
      for (size_t i = 0; i < k.size(); ++i)
      {
        ks[i] *= kScale;
        ws[i] *= wScale;
      }
      const SVIParams fit = calibrateSVI(ks, ws);
      SCOPED_TRACE(std::to_string(kScale) + " " + std::to_string(wScale));
      EXPECT_DOUBLE_EQ(fit.a, unit.a * wScale);
      EXPECT_DOUBLE_EQ(fit.b, unit.b * wScale / kScale);
      EXPECT_DOUBLE_EQ(fit.rho, unit.rho);
      EXPECT_DOUBLE_EQ(fit.m, unit.m * kScale);
      EXPECT_DOUBLE_EQ(fit.sigma, unit.sigma * kScale);
    }
  }
}

TEST(SVISurfaceTest, MinTotalVarianceIsTheLowestPointOfTheSmile)
{
  const SVIParams p{0.02, 0.4, -0.6, 0.1, 0.25};
  double lowest = kInf;
  for (int i = -4000; i <= 4000; ++i)
  {
    lowest = std::min(lowest, p.totalVariance(i / 2000.0));
  }
  EXPECT_NEAR(p.minTotalVariance(), 0.02 + 0.4 * 0.25 * 0.8, 1e-15);
  EXPECT_NEAR(p.minTotalVariance(), lowest, 1e-7);
}

TEST(SVISurfaceTest, AddSliceRefusesWhatIsNotASmile)
{
  const SVIParams good{0.04, 0.10, -0.30, 0.0, 0.20};
  VolSurface surface;
  surface.addSlice(0.5, good);
  const auto before = values(surface);

  auto with = [&](double SVIParams::*field, double value)
  {
    SVIParams p = good;
    p.*field = value;
    return p;
  };
  struct Case
  {
    double t;
    SVIParams params;
    std::string expected;
  };
  const std::vector<Case> cases{
      {0.0, good, "t must be positive, got 0"},
      {-0.25, good, "t must be positive, got -0.25"},
      {kNaN, good, "t must be positive, got nan"},
      {kInf, good, "t must be positive, got inf"},
      {1.0, with(&SVIParams::a, kNaN), "a=nan"},
      {1.0, with(&SVIParams::a, kInf), "a=inf"},
      {1.0, with(&SVIParams::b, -0.125), "b=-0.125"},
      {1.0, with(&SVIParams::b, -1e-9), "b=-1e-09"},
      {1.0, with(&SVIParams::b, kNaN), "b=nan"},
      {1.0, with(&SVIParams::b, kInf), "b=inf"},
      {1.0, with(&SVIParams::rho, 1.0), "rho=1"},
      {1.0, with(&SVIParams::rho, -1.0), "rho=-1"},
      {1.0, with(&SVIParams::rho, 1.5), "rho=1.5"},
      {1.0, with(&SVIParams::rho, kNaN), "rho=nan"},
      {1.0, with(&SVIParams::m, kNaN), "m=nan"},
      {1.0, with(&SVIParams::m, -kInf), "m=-inf"},
      {1.0, with(&SVIParams::sigma, 0.0), "sigma=0"},
      {1.0, with(&SVIParams::sigma, -0.2), "sigma=-0.2"},
      {1.0, with(&SVIParams::sigma, kNaN), "sigma=nan"},
      {1.0, with(&SVIParams::sigma, kInf), "sigma=inf"},
      {1.0, {-0.05, 0.10, 0.6, 0.0, 0.25}, "falls to -0.03;"},
      {1.0, {-0.01, 0.0, 0.0, 0.0, 0.25}, "falls to -0.01;"},
      // The size of the variances of an expiry an hour away.
      {1.0 / 8760.0, {-3e-6, 1e-4, 0.0, 0.0, 0.01}, "falls to -2e-06;"}};
  for (const Case& c : cases)
  {
    const std::string message = refusal([&]
                                        { surface.addSlice(c.t, c.params); });
    EXPECT_NE(message.find(c.expected), std::string::npos) << c.expected << " | " << message;
    EXPECT_EQ(values(surface), before) << c.expected;
  }

  surface.addSlice(0.25, good);
  EXPECT_EQ(surface.sliceCount(), 2u);
}

TEST(SVISurfaceTest, AddSliceAcceptsAMinimumOfExactlyZero)
{
  VolSurface surface;
  EXPECT_NO_THROW(surface.addSlice(1.0, {0.0, 0.0, 0.0, 0.0, 0.1}));
  Random random(3);
  for (int i = 0; i < 1000; ++i)
  {
    SVIParams p;
    p.b = std::exp(random.real(-10.0, 3.0));
    p.rho = random.real(-0.999, 0.999);
    p.sigma = std::exp(random.real(-10.0, 3.0));
    p.a = -(p.b * p.sigma * std::sqrt(1.0 - p.rho * p.rho));
    EXPECT_NO_THROW(surface.addSlice(1.0, p)) << p.b << " " << p.rho << " " << p.sigma;
  }
}

TEST(SVISurfaceTest, NothingAfterTheCutoffMatters)
{
  const int64_t expiry = kNow + 30 * kDay;
  const auto seen = join(chain(kNow, expiry, 0.6), chain(kNow, expiry + 60 * kDay, 0.5));
  const auto expected = values(buildSurfaceAsOf(seen, kNow, kHour));
  ASSERT_EQ(expected.size(), 2u);

  auto all = join(chain(kNow + 1, expiry, 1.4), seen);
  all = join(all, chain(kNow + kHour, kNow + 2 * kHour, 0.9));
  for (const double bad : {kNaN, kInf, -kInf, 0.0, -1.0})
  {
    all.push_back({kNow + 1, bad, 0.0, 0.5});
    all.push_back({kNow + 1, 0.5, bad, 0.5});
    all.push_back({kNow + 1, 0.5, 0.0, bad});
    all.push_back({std::numeric_limits<int64_t>::max(), bad, bad, bad});
  }
  EXPECT_EQ(values(buildSurfaceAsOf(all, kNow, kHour)), expected);
}

TEST(SVISurfaceTest, AQuoteStampedAtTheCutoffIsUsed)
{
  const auto quotes = chain(kNow, kNow + 30 * kDay, 0.6);
  EXPECT_EQ(buildSurfaceAsOf(quotes, kNow, 0).sliceCount(), 1u);
  EXPECT_EQ(buildSurfaceAsOf(quotes, kNow - 1, 0).sliceCount(), 0u);
}

TEST(SVISurfaceTest, TheWindowCountsBackFromTheNewestQuoteAndHasBothEnds)
{
  const int64_t newest = kNow - 3 * kHour;
  const int64_t near = kNow + 30 * kDay;
  const int64_t far = kNow + 90 * kDay;
  auto count = [&](int64_t age, int64_t window)
  {
    const auto quotes = join(chain(newest - age, near, 0.6), chain(newest, far, 0.5));
    return buildSurfaceAsOf(quotes, kNow, window).sliceCount();
  };
  EXPECT_EQ(count(0, 0), 2u);
  EXPECT_EQ(count(1, 0), 1u);
  EXPECT_EQ(count(kMinute, kMinute), 2u);
  EXPECT_EQ(count(kMinute + 1, kMinute), 1u);
  EXPECT_EQ(count(kDay, std::numeric_limits<int64_t>::max()), 2u);
}

TEST(SVISurfaceTest, OlderQuotesNeverChangeTheSurface)
{
  const int64_t expiry = kNow + 30 * kDay;
  const auto last = chain(kNow - kMinute, expiry, 0.6);
  const auto expected = values(buildSurfaceAsOf(last, kNow, kMinute));
  ASSERT_EQ(expected.size(), 1u);

  auto all = last;
  for (int64_t age = 1; age <= 10; ++age)
  {
    // Strikes of their own, and an expiry nobody quotes any more.
    all = join(all, chain(kNow - 2 * kMinute - age, expiry, 1.2, {-0.35, -0.2, 0.0, 0.15, 0.5}));
    all = join(all, chain(kNow - age * kDay, kNow + 60 * kDay, 0.9));
  }
  EXPECT_EQ(values(buildSurfaceAsOf(all, kNow, kMinute)), expected);
}

TEST(SVISurfaceTest, TheLaterQuoteOfAStrikeWins)
{
  const int64_t expiry = kNow + 30 * kDay;
  const auto last = chain(kNow, expiry, 0.6);
  const auto quotes = join(join(chain(kNow - 1, expiry, 0.9), last),
                           chain(kNow - kMinute, expiry, 0.3));
  EXPECT_EQ(values(buildSurfaceAsOf(quotes, kNow, kHour)),
            values(buildSurfaceAsOf(last, kNow, kHour)));

  // Only the strikes quoted again are replaced.
  auto partly = chain(kNow - kMinute, expiry, 0.6);
  partly[2].iv = 0.9;
  partly[6].iv = 0.2;
  partly.push_back(quoteAt(kNow, expiry, kStrikes[2], smileVol(kStrikes[2], 0.6)));
  partly.push_back(quoteAt(kNow, expiry, kStrikes[6], smileVol(kStrikes[6], 0.6)));
  const VolSurface surface = buildSurfaceAsOf(partly, kNow, kHour);
  ASSERT_EQ(surface.sliceCount(), 1u);
  expectSmile(surface, yearsBetween(kNow, expiry), 0.6);
}

TEST(SVISurfaceTest, QuotesOfAStrikeWithEqualStampsBothCount)
{
  const int64_t expiry = kNow + 365 * kDay;
  std::vector<DatedVolQuote> quotes;
  for (const double k : kStrikes)
  {
    // Around the smile in total variance, which is what the fit averages.
    const double w = std::pow(smileVol(k, 0.6), 2);
    quotes.push_back(quoteAt(kNow, expiry, k, std::sqrt(w * 1.1)));
    quotes.push_back(quoteAt(kNow, expiry, k, std::sqrt(w * 0.9)));
  }
  const VolSurface surface = buildSurfaceAsOf(quotes, kNow, 0);
  ASSERT_EQ(surface.sliceCount(), 1u);
  expectSmile(surface, 1.0, 0.6);
}

TEST(SVISurfaceTest, TimeToExpiryCountsFromTheCutoff)
{
  const int64_t expiry = kNow + 10 * kDay;
  for (const int64_t age : {int64_t{0}, kMinute, 9 * kDay, 300 * kDay})
  {
    const VolSurface surface = buildSurfaceAsOf(chain(kNow - age, expiry, 0.6), kNow, 0);
    ASSERT_EQ(surface.sliceCount(), 1u);
    EXPECT_NEAR(surface.slices()[0].t, 10.0 / 365.0, 1e-14);
    expectSmile(surface, 10.0 / 365.0, 0.6);
  }
}

TEST(SVISurfaceTest, AnExpiryThatHasPassedIsGoneAndDoesNotMoveTheWindow)
{
  const auto live = chain(kNow - 3 * kHour, kNow + 30 * kDay, 0.6);
  const auto expected = values(buildSurfaceAsOf(live, kNow, 0));
  ASSERT_EQ(expected.size(), 1u);
  for (const int64_t ago : {int64_t{0}, kMinute, kHour})
  {
    const auto passed = chain(kNow - 2 * kHour, kNow - ago, 1.0);
    EXPECT_EQ(buildSurfaceAsOf(passed, kNow, 0).sliceCount(), 0u);
    EXPECT_EQ(values(buildSurfaceAsOf(join(passed, live), kNow, 0)), expected);
  }
  EXPECT_EQ(buildSurfaceAsOf(chain(kNow - 2 * kHour, kNow + kMinute, 1.0), kNow, 0).sliceCount(), 1u);
}

TEST(SVISurfaceTest, AnExpiryAtTheCutoffIsGoneHoweverItsTimeWasRounded)
{
  const auto live = chain(kNow - 3 * kHour, kNow + 30 * kDay, 0.6);
  const auto expected = values(buildSurfaceAsOf(live, kNow, 0));
  std::vector<int64_t> stillThere;
  for (int64_t minutes = 1; minutes <= 120; ++minutes)
  {
    auto passed = chain(kNow - minutes * kMinute, kNow, 1.0);
    for (DatedVolQuote& q : passed)
    {
      q.t = static_cast<double>(minutes * kMinute) / 1e9 / 86400.0 / 365.0;
    }
    if (buildSurfaceAsOf(passed, kNow, 0).sliceCount() != 0 ||
        values(buildSurfaceAsOf(join(passed, live), kNow, 0)) != expected)
    {
      stillThere.push_back(minutes);
    }
  }
  EXPECT_EQ(stillThere, std::vector<int64_t>{}) << "minutes from the quotes to the expiry";
}

TEST(SVISurfaceTest, QuotesOfOneExpirySeenAtDifferentTimesAreOneSlice)
{
  const int64_t expiry = kNow + 30 * kDay;
  std::vector<DatedVolQuote> quotes;
  for (size_t i = 0; i < kStrikes.size(); ++i)
  {
    const int64_t tsNs = kNow - static_cast<int64_t>(i) * 3 * kHour;
    quotes.push_back(quoteAt(tsNs, expiry, kStrikes[i], smileVol(kStrikes[i], 0.6)));
  }
  const VolSurface surface = buildSurfaceAsOf(quotes, kNow, kDay);
  ASSERT_EQ(surface.sliceCount(), 1u);
  EXPECT_NEAR(surface.slices()[0].t, 30.0 / 365.0, 1e-12);
  expectSmile(surface, 30.0 / 365.0, 0.6);
}

TEST(SVISurfaceTest, ExpiriesADayApartStayTwo)
{
  // Quoted a day apart as well, so that both have the same time to expiry when quoted.
  const auto quotes = join(chain(kNow - kDay, kNow + 6 * kDay, 0.9), chain(kNow, kNow + 7 * kDay, 0.5));
  const VolSurface surface = buildSurfaceAsOf(quotes, kNow, kDay);
  ASSERT_EQ(surface.sliceCount(), 2u);
  expectSmile(surface, surface.slices()[0].t, 0.9);
  expectSmile(surface, surface.slices()[1].t, 0.5);
  EXPECT_NEAR(surface.slices()[0].t, 6.0 / 365.0, 1e-12);
  EXPECT_NEAR(surface.slices()[1].t, 7.0 / 365.0, 1e-12);
}

TEST(SVISurfaceTest, ExpiriesWithinTheBucketAreCalibratedTogether)
{
  const int64_t expiry = kNow + 30 * kDay;
  const auto quotes = join(chain(kNow, expiry, 0.6, {-0.4, -0.2, 0.0, 0.2}),
                           chain(kNow, expiry + 30 * kMinute, 0.6, {-0.3, -0.1, 0.1, 0.3}));
  const VolSurface joined = buildSurfaceAsOf(quotes, kNow, 0);
  ASSERT_EQ(joined.sliceCount(), 1u);
  EXPECT_NEAR(joined.slices()[0].t, 30.0 / 365.0, 1e-4);
  EXPECT_NEAR(joined.impliedVol(0.0, 30.0 / 365.0), smileVol(0.0, 0.6), 1e-3);
  EXPECT_EQ(buildSurfaceAsOf(quotes, kNow, 0, 1e-5).sliceCount(), 0u);
}

TEST(SVISurfaceTest, ExpiriesAreNotJoinedThroughTheOnesBetweenThem)
{
  // Half an hour from one to the next, two and a half hours from end to end.
  std::vector<DatedVolQuote> quotes;
  for (int i = 0; i < 6; ++i)
  {
    quotes = join(quotes, chain(kNow, kNow + 30 * kDay + i * 30 * kMinute, 0.6));
  }
  // An hour, a little more for the rounding of the years.
  const double hour = 1.001 / (365.0 * 24.0);
  const VolSurface surface = buildSurfaceAsOf(quotes, kNow, 0, hour);
  ASSERT_EQ(surface.sliceCount(), 2u);
  EXPECT_GT(surface.slices()[1].t - surface.slices()[0].t, hour);
}

TEST(SVISurfaceTest, AnExpiryNeedsFiveStrikesNotFiveQuotes)
{
  const int64_t expiry = kNow + 30 * kDay;
  const std::vector<double> four{-0.2, -0.1, 0.1, 0.2};
  auto quotes = chain(kNow, expiry, 0.6, four);
  quotes = join(quotes, chain(kNow, expiry, 0.61, four));
  quotes = join(quotes, chain(kNow - kMinute, expiry, 0.62, four));
  EXPECT_EQ(buildSurfaceAsOf(quotes, kNow, kHour).sliceCount(), 0u);

  quotes.push_back(quoteAt(kNow - kMinute, expiry, 0.0, 0.6));
  EXPECT_EQ(buildSurfaceAsOf(quotes, kNow, kHour).sliceCount(), 1u);
  EXPECT_EQ(buildSurfaceAsOf(quotes, kNow, 0).sliceCount(), 0u);

  // A thin expiry takes nothing from the others.
  const auto wide = chain(kNow, kNow + 90 * kDay, 0.5);
  EXPECT_EQ(values(buildSurfaceAsOf(join(chain(kNow, expiry, 0.6, four), wide), kNow, 0)),
            values(buildSurfaceAsOf(wide, kNow, 0)));
}

TEST(SVISurfaceTest, QuotesWithoutVolOrTimeAreSkippedAndDoNotMoveTheWindow)
{
  const auto good = chain(kNow - kHour, kNow + 30 * kDay, 0.6);
  const auto expected = values(buildSurfaceAsOf(good, kNow, 0));
  ASSERT_EQ(expected.size(), 1u);
  for (const double bad : {0.0, -0.0, -0.5})
  {
    auto quotes = good;
    quotes.push_back({kNow, 0.5, 0.0, bad});
    quotes.push_back({kNow, bad, 0.0, 0.5});
    quotes.push_back({kNow - kHour, 30.0 / 365.0, 0.0, bad});
    EXPECT_EQ(values(buildSurfaceAsOf(quotes, kNow, 0)), expected) << bad;
  }
}

TEST(SVISurfaceTest, ANonFiniteValueSeenByTheCutoffIsRefusedWithItsIndex)
{
  const auto good = chain(kNow, kNow + 30 * kDay, 0.6);
  // The last one is far outside the window.
  for (const int64_t tsNs : {kNow, kNow - kMinute, kNow - 100 * kDay})
  {
    for (const double bad : {kNaN, kInf, -kInf})
    {
      for (double DatedVolQuote::*field : {&DatedVolQuote::t, &DatedVolQuote::k, &DatedVolQuote::iv})
      {
        auto quotes = good;
        DatedVolQuote broken{tsNs, 0.5, 0.0, 0.5};
        broken.*field = bad;
        quotes.insert(quotes.begin() + 7, broken);
        EXPECT_EQ(refusal([&]
                          { buildSurfaceAsOf(quotes, kNow, 0); }),
                  "quotes[7] holds a value that is not finite or is too large");
      }
    }
  }
}

TEST(SVISurfaceTest, AVolWhoseVarianceOverflowsIsRefusedWithItsIndex)
{
  auto quotes = chain(kNow, kNow + 30 * kDay, 0.6);
  quotes[3].iv = 1e200;
  EXPECT_EQ(refusal([&]
                    { buildSurfaceAsOf(quotes, kNow, 0); }),
            "quotes[3] holds a value that is not finite or is too large");
}

TEST(SVISurfaceTest, ANegativeWindowIsRefused)
{
  const auto quotes = chain(kNow, kNow + 30 * kDay, 0.6);
  EXPECT_EQ(refusal([&]
                    { buildSurfaceAsOf(quotes, kNow, -1); }),
            "window_ns must not be negative, got -1");
  EXPECT_EQ(refusal([&]
                    { buildSurfaceAsOf({}, kNow, std::numeric_limits<int64_t>::min()); }),
            "window_ns must not be negative, got -9223372036854775808");
}

TEST(SVISurfaceTest, NoUsableQuotesGiveAnEmptySurface)
{
  EXPECT_EQ(buildSurfaceAsOf({}, kNow, 0).sliceCount(), 0u);
  const VolSurface surface = buildSurfaceAsOf(chain(kNow + 1, kNow + kDay, 0.6), kNow, kDay);
  EXPECT_EQ(surface.sliceCount(), 0u);
  EXPECT_EQ(surface.impliedVol(0.0, 0.5), 0.0);
}

TEST(SVISurfaceTest, StampsAtTheEndsOfInt64)
{
  constexpr int64_t kFirst = std::numeric_limits<int64_t>::min();
  constexpr int64_t kLast = std::numeric_limits<int64_t>::max();
  auto at = [](int64_t tsNs, double t, double level)
  {
    auto quotes = chain(kNow, kNow + kDay, level);
    for (DatedVolQuote& q : quotes)
    {
      q.tsNs = tsNs;
      q.t = t;
    }
    return quotes;
  };
  // 2^64 ns from the first stamp to the last.
  const double span = 0x1.0p64 / (365.0 * static_cast<double>(kDay));

  const VolSurface oldest = buildSurfaceAsOf(at(kFirst, 600.0, 0.6), kLast, 0);
  ASSERT_EQ(oldest.sliceCount(), 1u);
  EXPECT_NEAR(oldest.slices()[0].t, 600.0 - span, 1e-9);
  EXPECT_EQ(buildSurfaceAsOf(at(kFirst, 500.0, 0.6), kLast, 0).sliceCount(), 0u);

  EXPECT_EQ(buildSurfaceAsOf(at(kFirst, 0.5, 0.6), kFirst, 0).sliceCount(), 1u);
  EXPECT_EQ(buildSurfaceAsOf(at(kLast, 0.5, 0.6), kFirst, kLast).sliceCount(), 0u);

  // The widest window reaches 2^63 - 1 ns back.
  const auto newest = at(kLast, 1.0, 0.6);
  EXPECT_EQ(buildSurfaceAsOf(join(newest, at(0, 400.0, 0.5)), kLast, kLast).sliceCount(), 2u);
  EXPECT_EQ(buildSurfaceAsOf(join(newest, at(-1, 400.0, 0.5)), kLast, kLast).sliceCount(), 1u);
  EXPECT_EQ(buildSurfaceAsOf(join(newest, at(kFirst, 700.0, 0.5)), kLast, kLast).sliceCount(), 1u);
}

TEST(SVISurfaceTest, TheOrderOfTheQuotesDoesNotMatter)
{
  std::vector<DatedVolQuote> quotes;
  for (int64_t age = 0; age < 4; ++age)
  {
    for (const int64_t days : {2, 3, 30})
    {
      quotes = join(quotes, chain(kNow - age * kMinute, kNow + days * kDay, 0.5 + 0.1 * age));
    }
  }
  const auto expected = values(buildSurfaceAsOf(quotes, kNow, 2 * kMinute));
  ASSERT_EQ(expected.size(), 3u);
  Random random(4);
  for (int i = 0; i < 20; ++i)
  {
    random.shuffle(quotes);
    ASSERT_EQ(values(buildSurfaceAsOf(quotes, kNow, 2 * kMinute)), expected);
  }
}

TEST(SVISurfaceTest, TheOrderOfQuotesWithEqualStampsDoesNotMatter)
{
  const std::vector<double> calls{0.81, 0.41, 0.57, 0.63, 0.79, 0.84, 0.34};
  const std::vector<double> puts{0.41, 0.45, 0.35, 0.76, 0.90, 0.74, 0.72};
  std::vector<DatedVolQuote> quotes;
  for (size_t i = 0; i < calls.size(); ++i)
  {
    const double k = -0.4 + 0.8 * static_cast<double>(i) / 6.0;
    quotes.push_back({100, 0.25, k, calls[i]});
    quotes.push_back({100, 0.25, k, puts[i]});
  }
  const auto expected = values(buildSurfaceAsOf(quotes, 100, 0));
  Random random(5);
  for (int i = 0; i < 20; ++i)
  {
    random.shuffle(quotes);
    ASSERT_EQ(values(buildSurfaceAsOf(quotes, 100, 0)), expected);
  }
}

// The quotes that count lie on an exact smile, one per expiry, and all the others
// far from it: a quote taken or dropped by mistake shows in the vols.
TEST(SVISurfaceTest, RandomHistoriesMatchAPlainModel)
{
  Random random(6);
  const std::vector<int64_t> lives{-2 * kHour, -kMinute, 0, kMinute, kHour, kDay, 2 * kDay, 30 * kDay, 400 * kDay};
  size_t compared = 0;
  size_t empty = 0;
  for (int history = 0; history < 1000; ++history)
  {
    SCOPED_TRACE("history " + std::to_string(history));
    const int64_t asofNs = kNow + random.integer(0, kDay);
    const int64_t windowNs = random.integer(0, 20) * kMinute;
    std::vector<int64_t> expiries;
    for (int i = 0; i < 4; ++i)
    {
      expiries.push_back(asofNs + lives[static_cast<size_t>(random.integer(0, 8))]);
    }
    std::vector<Observation> seen;
    const int64_t count = random.integer(0, 200);
    for (int64_t i = 0; i < count; ++i)
    {
      const int64_t tsNs = asofNs - random.integer(-5, 40) * kMinute;
      const int64_t expiryNs = expiries[static_cast<size_t>(random.integer(0, 3))];
      seen.push_back({tsNs, expiryNs, kStrikes[static_cast<size_t>(random.integer(0, 8))],
                      expiryNs > tsNs && random.integer(0, 9) != 0});
    }
    const auto picked = pickQuotes(seen, asofNs, windowNs);

    std::map<int64_t, double> level;
    for (const int64_t expiryNs : expiries)
    {
      level[expiryNs] = random.real(0.3, 1.0);
    }
    std::vector<DatedVolQuote> quotes;
    for (const Observation& o : seen)
    {
      const double off = random.integer(0, 1) == 0 ? 0.5 : 1.6;
      DatedVolQuote q = quoteAt(o.tsNs, o.expiryNs, o.k, off * smileVol(o.k, level[o.expiryNs]));
      if (!o.usable && q.t > 0.0)
      {
        (random.integer(0, 1) == 0 ? q.t : q.iv) = random.integer(0, 1) == 0 ? 0.0 : -0.3;
      }
      if (o.tsNs > asofNs && random.integer(0, 1) == 0)
      {
        q.iv = kNaN;
      }
      quotes.push_back(q);
    }
    for (const auto& [expiryNs, strikes] : picked)
    {
      for (const auto& [k, indices] : strikes)
      {
        for (size_t i = 0; i < indices.size(); ++i)
        {
          // A pair with equal stamps has the smile in the middle of its variances.
          const double side = i + 1 == indices.size() && i % 2 == 0 ? 0.0 : (i % 2 == 0 ? 0.1 : -0.1);
          quotes[indices[i]].iv = smileVol(k, level[expiryNs]) * std::sqrt(1.0 + side);
        }
      }
    }

    const VolSurface surface = buildSurfaceAsOf(quotes, asofNs, windowNs);
    ASSERT_EQ(surface.sliceCount(), picked.size());
    empty += picked.empty() ? 1 : 0;
    size_t slice = 0;
    for (const auto& [expiryNs, strikes] : picked)
    {
      const double t = yearsBetween(asofNs, expiryNs);
      EXPECT_NEAR(surface.slices()[slice].t, t, 1e-12);
      for (const auto& [k, indices] : strikes)
      {
        const double vol = smileVol(k, level[expiryNs]);
        EXPECT_NEAR(surface.slices()[slice].params.impliedVol(k, t), vol, 0.01)
            << "expiry in " << t << " k=" << k;
      }
      ++slice;
      ++compared;
    }
  }
  EXPECT_GT(compared, 500u);
  EXPECT_GT(empty, 50u);
}

TEST(SVISurfaceTest, TheLastMicrosecondBeforeAnExpiryCountsAsOver)
{
  auto count = [](int64_t leftNs)
  { return buildSurfaceAsOf(chain(kNow, kNow + leftNs, 0.6), kNow, 0).sliceCount(); };
  EXPECT_EQ(count(100), 0u);
  EXPECT_EQ(count(1000), 0u);
  EXPECT_EQ(count(1100), 1u);
}

TEST(SVISurfaceTest, ABucketOfZeroJoinsTheQuotesOfOneExpiry)
{
  const auto quotes = join(chain(kNow, kNow + 30 * kDay, 0.6), chain(kNow, kNow + 31 * kDay, 0.5));
  EXPECT_EQ(buildSurfaceAsOf(quotes, kNow, 0, 0.0).sliceCount(), 2u);
}

TEST(SVISurfaceTest, ExpiriesInOneBucketKeepTheirVolsAndTakeTheTimeOfTheNewestQuote)
{
  const int64_t near = kNow + 2 * kHour;
  const int64_t far = near + 30 * kMinute;
  const std::vector<double> even{-0.4, -0.2, 0.0, 0.2, 0.4};
  const std::vector<double> odd{-0.3, -0.1, 0.1, 0.3};
  for (const bool farIsNewest : {true, false})
  {
    const auto quotes = join(chain(farIsNewest ? kNow - kMinute : kNow, near, 0.6, even),
                             chain(farIsNewest ? kNow : kNow - kMinute, far, 0.6, odd));
    const VolSurface surface = buildSurfaceAsOf(quotes, kNow, kMinute);
    ASSERT_EQ(surface.sliceCount(), 1u);
    const double t = yearsBetween(kNow, farIsNewest ? far : near);
    EXPECT_NEAR(surface.slices()[0].t, t, 1e-14);
    for (const double k : kStrikes)
    {
      EXPECT_NEAR(surface.impliedVol(k, t), smileVol(k, 0.6), 1e-4) << "k=" << k;
    }
  }
}

TEST(SVISurfaceTest, AWindowWiderThanTheHistoryDoesNotWrapAround)
{
  constexpr int64_t kFirst = std::numeric_limits<int64_t>::min();
  auto quotes = chain(kNow, kNow + 30 * kDay, 0.6);
  for (DatedVolQuote& q : quotes)
  {
    q.tsNs = kFirst + 5;
  }
  EXPECT_EQ(buildSurfaceAsOf(quotes, kFirst + 5, 6).sliceCount(), 1u);
  EXPECT_EQ(buildSurfaceAsOf(quotes, kFirst + 5, std::numeric_limits<int64_t>::max()).sliceCount(), 1u);
}

TEST(SVISurfaceTest, TheOrderOfPairsWithEqualStampsDoesNotMatter)
{
  Random random(8);
  for (int history = 0; history < 30; ++history)
  {
    std::vector<DatedVolQuote> quotes;
    for (const double k : kStrikes)
    {
      quotes.push_back(quoteAt(kNow, kNow + 90 * kDay, k, smileVol(k, 0.6) + random.real(0.0, 0.3)));
      quotes.push_back(quoteAt(kNow, kNow + 90 * kDay, k, smileVol(k, 0.6) - random.real(0.0, 0.3)));
    }
    const auto expected = values(buildSurfaceAsOf(quotes, kNow, 0));
    for (int i = 0; i < 5; ++i)
    {
      random.shuffle(quotes);
      ASSERT_EQ(values(buildSurfaceAsOf(quotes, kNow, 0)), expected) << "history " << history;
    }
  }
}

TEST(SVISurfaceTest, CalibrationNamesTheVarianceItRefuses)
{
  const std::vector<double> k{-0.2, -0.1, 0.0, 0.1, 0.2};
  const std::string message = refusal([&]
                                      { calibrateSVI(k, {0.05, 0.04, -0.25, 0.04, 0.05}); });
  EXPECT_NE(message.find("total_variance[2]"), std::string::npos) << message;
  EXPECT_NE(message.find("got -0.25"), std::string::npos) << message;
}

TEST(SVISurfaceTest, FitDoesNotDependOnWhereTheStrikesLie)
{
  for (const double centre : {-8.0, -2.0, 0.0, 2.0, 8.0})
  {
    for (const double half : {0.02, 0.1, 0.5})
    {
      SVIParams truth{0.0, 0.05 / half, -0.3, centre + 0.1 * half, 0.6 * half};
      truth.a = 0.04 - truth.b * truth.sigma * std::sqrt(1.0 - truth.rho * truth.rho);
      EXPECT_LT(worstVolError(truth, centre - half, centre + half, 11, 0.25), 1e-4)
          << "strikes " << centre << " +- " << half;
    }
  }
}

TEST(SVISurfaceTest, FitTakesThePointsInAnyOrder)
{
  Random random(9);
  const SVIParams truth{0.0002, 0.002, -0.30, 0.0, 0.006};
  std::vector<std::pair<double, double>> points;
  for (int i = 0; i < 9; ++i)
  {
    const double k = -0.02 + 0.005 * i;
    points.push_back({k, truth.totalVariance(k)});
  }
  for (int round = 0; round < 50; ++round)
  {
    random.shuffle(points);
    std::vector<double> k, w;
    for (const auto& [strike, variance] : points)
    {
      k.push_back(strike);
      w.push_back(variance);
    }
    const SVIParams fit = calibrateSVI(k, w);
    for (size_t i = 0; i < k.size(); ++i)
    {
      ASSERT_NEAR(fit.totalVariance(k[i]), w[i], 1e-6 * 0.0002) << "round " << round;
    }
  }
}

// Flat on one side needs rho next to 1, and a corner sigma next to 0.
TEST(SVISurfaceTest, FitReachesTheLimitsOfRhoAndSigma)
{
  const std::vector<std::pair<std::string, std::function<double(double)>>> shapes{
      {"flat, then rising", [](double k)
       { return 0.02 + 0.1 * std::max(k, 0.0); }},
      {"falling, then flat", [](double k)
       { return 0.02 + 0.1 * std::max(-k, 0.0); }},
      {"zero, then rising", [](double k)
       { return 0.1 * std::max(k, 0.0); }}};
  for (const auto& [name, shape] : shapes)
  {
    for (const int n : {5, 9, 21})
    {
      std::vector<double> k, w;
      for (int i = 0; i < n; ++i)
      {
        k.push_back(-0.4 + 0.8 * i / (n - 1));
        w.push_back(shape(k.back()));
      }
      const SVIParams fit = calibrateSVI(k, w);
      for (int i = 0; i < n; ++i)
      {
        EXPECT_NEAR(fit.totalVariance(k[i]), w[i], 5e-8) << name << " n=" << n << " k=" << k[i];
      }
    }
  }
}

// Smiles where a coarser search stops at another one, 0.005 to 0.1 of vol away.
TEST(SVISurfaceTest, FitReproducesSmilesThatAreHardToFind)
{
  struct Case
  {
    SVIParams truth;
    double lo, hi;
    int n;
  };
  const std::vector<Case> cases{// Strikes over [-1, 1], not half of it.
                                {{0.11, 0.152, 0.298, 0.0176, 0.0796}, -0.803, 1.75, 16},
                                {{0.0369, 0.125, -0.303, 0.119, 0.135}, -0.542, 0.794, 9},
                                {{0.0407, 0.156, 0.461, -0.148, 0.444}, -1.06, 1.8, 7},
                                // A start at the lowest variance.
                                {{0.0293, 0.151, 0.274, 0.513, 0.163}, -0.434, 1.11, 11},
                                {{0.0262, 0.223, 0.202, -0.238, 0.0721}, -0.418, 0.513, 18},
                                // More than one restart.
                                {{0.216, 0.518, 0.318, -0.633, 0.13}, -1.02, 1.88, 17},
                                {{0.0551, 0.297, -0.085, -0.654, 0.138}, -0.805, 0.953, 14},
                                {{0.0134, 0.0724, -0.182, -0.0839, 0.00702}, -0.056, 0.363, 10}};
  for (const Case& c : cases)
  {
    EXPECT_LT(worstVolError(c.truth, c.lo, c.hi, c.n, 0.25), 0.001)
        << "a=" << c.truth.a << " b=" << c.truth.b << " rho=" << c.truth.rho
        << " m=" << c.truth.m << " sigma=" << c.truth.sigma;
  }
}

TEST(SVISurfaceTest, AddSliceRefusesASmallNegativeMinimum)
{
  // The variance of a minute at a vol of 0.6 is 7e-7.
  VolSurface surface;
  const std::string message = refusal([&]
                                      { surface.addSlice(1.0 / 525600.0, {-6e-8, 1e-6, 0.0, 0.0, 0.01}); });
  EXPECT_NE(message.find("falls to -5e-08;"), std::string::npos) << message;
  EXPECT_EQ(surface.sliceCount(), 0u);
}

TEST(SVISurfaceTest, AddSliceAcceptsAMinimumOfZeroHoweverLargeTheTermsAre)
{
  Random random(10);
  VolSurface surface;
  for (int i = 0; i < 1000; ++i)
  {
    SVIParams p;
    p.b = std::exp(random.real(3.0, 12.0));
    p.rho = random.real(-0.999, 0.999);
    p.sigma = std::exp(random.real(3.0, 12.0));
    p.a = -p.b * (p.sigma * std::sqrt(1.0 - p.rho * p.rho));
    EXPECT_NO_THROW(surface.addSlice(1.0, p)) << p.b << " " << p.rho << " " << p.sigma;
  }
}

TEST(SVISurfaceTest, SlicesAreSortedInWhateverOrderTheyWereAdded)
{
  const std::vector<std::pair<double, SVIParams>> slices{{0.25, {0.03, 0.08, -0.2, 0.0, 0.2}},
                                                         {0.50, {0.05, 0.08, -0.2, 0.0, 0.2}},
                                                         {1.00, {0.09, 0.08, -0.2, 0.0, 0.2}}};
  for (const std::array<size_t, 3>& order :
       {std::array<size_t, 3>{0, 1, 2}, {0, 2, 1}, {1, 0, 2}, {1, 2, 0}, {2, 0, 1}, {2, 1, 0}})
  {
    VolSurface surface;
    for (const size_t i : order)
    {
      surface.addSlice(slices[i].first, slices[i].second);
    }
    SCOPED_TRACE(std::to_string(order[0]) + std::to_string(order[1]) + std::to_string(order[2]));
    EXPECT_NEAR(surface.totalVariance(0.0, 0.125), 0.046 / 2, 1e-12);
    EXPECT_NEAR(surface.totalVariance(0.0, 0.375), (0.046 + 0.066) / 2, 1e-12);
    EXPECT_NEAR(surface.totalVariance(0.0, 0.75), (0.066 + 0.106) / 2, 1e-12);
    EXPECT_NEAR(surface.totalVariance(0.0, 2.0), 0.106 * 2, 1e-12);
    EXPECT_TRUE(surface.isCalendarFree());
  }
}

TEST(SVISurfaceTest, ImpliedVolIsZeroWithoutTimeOrVariance)
{
  const SVIParams good{0.04, 0.10, -0.30, 0.0, 0.20};
  const SVIParams negative{-0.05, 0.10, 0.0, 0.0, 0.20};
  VolSurface surface;
  EXPECT_EQ(surface.impliedVol(0.0, 0.0), 0.0);
  surface.addSlice(0.5, good);
  for (const double t : {0.0, -0.5})
  {
    EXPECT_EQ(good.impliedVol(0.1, t), 0.0) << t;
    EXPECT_EQ(surface.impliedVol(0.1, t), 0.0) << t;
  }
  EXPECT_EQ(negative.impliedVol(0.0, 0.5), 0.0);
}

TEST(SVISurfaceTest, FitReproducesASmileWithItsMinimumLeftOfTheMiddle)
{
  struct Case
  {
    SVIParams truth;
    double lo, hi;
    int n;
  };
  const std::vector<Case> cases{{{0.115, 0.433, 0.698, -0.44, 0.118}, -0.787, 0.843, 7},
                                {{0.0225, 0.295, -0.543, -0.443, 0.119}, -0.523, 0.663, 20},
                                {{0.0253, 0.142, 0.0479, -0.251, 0.0817}, -0.431, 0.705, 19},
                                {{0.0807, 0.0941, 0.25, -0.229, 0.13}, -0.518, 1.59, 20},
                                {{0.166, 0.0669, -0.623, -0.0509, 0.0682}, -0.0958, 0.64, 21}};
  for (const Case& c : cases)
  {
    SVIParams mirrored = c.truth;
    mirrored.rho = -mirrored.rho;
    mirrored.m = -mirrored.m;
    EXPECT_LT(worstVolError(mirrored, -c.hi, -c.lo, c.n, 0.25), 0.002) << "mirrored m=" << c.truth.m;
    EXPECT_LT(worstVolError(c.truth, c.lo, c.hi, c.n, 0.25), 0.002)
        << "a=" << c.truth.a << " b=" << c.truth.b << " rho=" << c.truth.rho
        << " m=" << c.truth.m << " sigma=" << c.truth.sigma;
  }
}

TEST(SVISurfaceTest, ASmallNegativeVarianceIsReadableInTheMessage)
{
  const std::string message = refusal([&]
                                      { calibrateSVI({-0.02, -0.01, 0.0, 0.01, 0.02}, {1e-6, 1e-6, -1e-7, 1e-6, 1e-6}); });
  EXPECT_NE(message.find("got -1e-07"), std::string::npos) << message;
}

TEST(SVISurfaceTest, AStrikeNoTwoPricesCanHaveIsRefused)
{
  for (const double k : {-1e308, -1501.0, 1501.0, 1e308})
  {
    auto quotes = chain(kNow, kNow + 30 * kDay, 0.6);
    quotes[2].k = k;
    EXPECT_EQ(refusal([&]
                      { buildSurfaceAsOf(quotes, kNow, 0); }),
              "quotes[2] holds a value that is not finite or is too large")
        << k;
    EXPECT_EQ(refusal([&]
                      { calibrateSVI({-0.1, 0.0, k, 0.1, 0.2}, std::vector<double>(5, 0.04)); }),
              "log_moneyness[2] is not finite or is too large")
        << k;
  }
}

TEST(SVISurfaceTest, AStrikeAtTheLimitGivesFiniteVols)
{
  for (const double k : {-1500.0, 1500.0})
  {
    auto quotes = chain(kNow, kNow + 30 * kDay, 0.6);
    quotes[0].k = k;
    const auto surface = buildSurfaceAsOf(quotes, kNow, 0);
    ASSERT_EQ(surface.sliceCount(), 1u);
    EXPECT_TRUE(std::isfinite(surface.impliedVol(0.0, 30.0 / 365.0))) << k;
  }
}

TEST(SVISurfaceTest, ABucketBelowZeroIsRefused)
{
  const auto quotes = chain(kNow, kNow + 30 * kDay, 0.6);
  EXPECT_EQ(refusal([&]
                    { buildSurfaceAsOf(quotes, kNow, 0, -1e-9); }),
            "tBucket must not be negative, got -1e-09");
  EXPECT_NE(refusal([&]
                    { buildSurfaceAsOf(quotes, kNow, 0, std::nan("")); }),
            "no error");
}

// Evenly spaced strikes have their mean in the middle, where a good part of the
// sums of the fit is zero.
TEST(SVISurfaceTest, FitReproducesASmileAtUnevenStrikes)
{
  Random random(11);
  for (int i = 0; i < 1000; ++i)
  {
    const double sd = random.real(0.02, 0.8);
    SVIParams truth{0.0, random.real(0.05, 0.4) * sd, random.real(-0.8, 0.4),
                    random.real(-0.5, 0.5) * sd, random.real(0.1, 1.5) * sd};
    truth.a = random.real(0.2, 1.0) * sd * sd -
              truth.b * truth.sigma * std::sqrt(1.0 - truth.rho * truth.rho);
    const double centre = random.real(-1.0, 1.0) * sd;
    const double half = random.real(0.5, 3.0) * sd;
    const auto k = unevenStrikes(random, centre - half, centre + half, random.integer(5, 20));
    std::vector<double> w;
    for (const double kk : k)
    {
      w.push_back(truth.totalVariance(kk));
    }
    EXPECT_LT(rmsError(calibrateSVI(k, w), k, w), 1e-6)
        << "slice " << i << " of " << k.size() << " points, a=" << truth.a << " b=" << truth.b
        << " rho=" << truth.rho << " m=" << truth.m << " sigma=" << truth.sigma;
  }
}

TEST(SVISurfaceTest, FitOfNoisyVolsIsTheLeastSquaresSmile)
{
  expectNoBetterSmile(Limit::None, 12, 1000);
}

TEST(SVISurfaceTest, FitOfNoisyVolsIsTheLeastSquaresSmileWithItsMinimumAtZero)
{
  expectNoBetterSmile(Limit::ZeroVariance, 13, 1000);
}

TEST(SVISurfaceTest, FitOfNoisyVolsIsTheLeastSquaresSmileWithRhoAtItsLimit)
{
  expectNoBetterSmile(Limit::Rho, 14, 1000);
}

// A line and a corner with a flat side have no best rho below 1.
TEST(SVISurfaceTest, FitKeepsRhoInsideItsRange)
{
  Random random(15);
  for (int i = 0; i < 6000; ++i)
  {
    const int64_t n = random.integer(5, 13);
    const double corner = i % 3 == 0 ? -1.0 : random.real(-1.0, 1.0);
    const double level = random.real(0.0, 1.0);
    const double side = i % 2 == 0 ? 1.0 : -1.0;
    std::vector<double> k, w;
    for (int64_t j = 0; j < n; ++j)
    {
      const double z = 2.0 * static_cast<double>(j) / static_cast<double>(n - 1) - 1.0;
      k.push_back(side * z);
      w.push_back(level + std::max(z - corner, 0.0));
    }
    const SVIParams fit = calibrateSVI(k, w);
    ASSERT_LT(std::fabs(fit.rho), 1.0) << "corner " << corner << " level " << level << " side " << side;
    VolSurface surface;
    ASSERT_NO_THROW(surface.addSlice(0.5, fit)) << "corner " << corner << " level " << level;
  }
}

// Noisy vols whose error has several minima, with the lowest error known from a
// search over a fine grid and from many starts over all five parameters.
TEST(SVISurfaceTest, FitFindsTheLowestOfSeveralHollows)
{
  struct Case
  {
    std::vector<double> k, w;
    double best;
  };
  const std::vector<Case> cases{
      {{-0.087, -0.082, -0.078, -0.053, -0.034, -0.031, 0.095},
       {0.001742, 0.001574, 0.00154, 0.001216, 0.0009838, 0.001049, 0.002452},
       0.0117181},
      {{-0.148, -0.126, -0.042, -0.038, 0.16},
       {0.006637, 0.006405, 0.005366, 0.005357, 0.007562},
       0.00145448},
      {{-0.172, -0.131, -0.094, -0.08, -0.072, -0.05},
       {0.02465, 0.02167, 0.01921, 0.01834, 0.01784, 0.01647},
       0.000662211},
      {{-0.082, -0.059, 0.022, 0.088, 0.089},
       {0.007946, 0.007379, 0.006584, 0.007156, 0.007514},
       0.0112663},
      {{-0.056, 0.272, 0.349, 0.437, 0.503},
       {0.01305, 0.01526, 0.01612, 0.01738, 0.01865},
       0.000203636},
      {{-0.28, -0.177, 0.13, 0.244, 0.286, 0.384},
       {0.016, 0.01368, 0.01224, 0.01455, 0.01588, 0.0204},
       0.000571807},
      {{-0.059, -0.052, 0.017, 0.031, 0.038},
       {0.0007335, 0.0007054, 0.0007194, 0.0008017, 0.0008592},
       0.00084906}};
  for (const Case& c : cases)
  {
    EXPECT_LE(rmsError(calibrateSVI(c.k, c.w), c.k, c.w), c.best * 1.001) << "strikes from " << c.k[0];
  }
}

// Over a part of the range of rho the best smile is flat, and the error the same.
TEST(SVISurfaceTest, FitFindsTheBestRhoBeyondThoseThatGiveAFlatSmile)
{
  struct Case
  {
    std::vector<double> k, w;
    double best;
  };
  const std::vector<Case> cases{
      {{-0.866, -0.311, 0.428, 0.49, 0.613},
       {0.05962, 0.3261, 0.713, 0.8668, 1.08},
       0.044233},
      {{-0.08, -0.06, -0.035, -0.014, -0.01},
       {0.001791, 0.003292, 0.005251, 0.008476, 0.01049},
       0.0299799},
      {{0.01, 0.015, 0.03, 0.037, 0.067, 0.071, 0.078},
       {0.002786, 0.0006669, 0.005894, 0.007089, 0.0102, 0.01316, 0.0185},
       0.0790154},
      {{0.0, 0.035, 0.043, 0.095, 0.12},
       {0.001195, 0.001725, 0.001857, 0.002774, 0.003431},
       0.0083705}};
  for (const Case& c : cases)
  {
    EXPECT_LE(rmsError(calibrateSVI(c.k, c.w), c.k, c.w), c.best * 1.001) << "strikes from " << c.k[0];
  }
}

// The search stops on the way to an exact smile whose strikes are all on one side
// of its minimum. The error at the strikes is small, the parameters are far off.
TEST(SVISurfaceTest, FitReproducesASmileOutsideTheStrikesToo)
{
  struct Case
  {
    SVIParams truth;
    double lo, hi;
    int n;
  };
  const std::vector<Case> cases{{{0.17308, 0.1478, -0.46, 0.2413, 0.1296}, -0.928, -0.107, 7},
                                {{0.02035, 0.0254, -0.069, 0.0471, 0.0344}, -0.268, -0.045, 9}};
  for (const Case& c : cases)
  {
    std::vector<double> k, w;
    sampleSlice(c.truth, k, w, c.n, c.lo, c.hi);
    const SVIParams fit = calibrateSVI(k, w);
    EXPECT_LT(rmsError(fit, k, w), 1e-7) << "m=" << c.truth.m;
    const double outside = c.hi + 0.5 * (c.hi - c.lo);
    EXPECT_NEAR(fit.impliedVol(outside, 1.0) / c.truth.impliedVol(outside, 1.0), 1.0, 0.01) << "m=" << c.truth.m;
  }
}
