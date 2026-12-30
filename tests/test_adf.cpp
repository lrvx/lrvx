#include <gtest/gtest.h>

#include <cmath>
#include <random>
#include <string>
#include <vector>

#include "lrvx/error/lrvx_error.h"
#include "lrvx/indicator/adf.h"

using namespace lrvx::indicator;

namespace
{

std::vector<double> randomWalk(size_t n, uint32_t seed = 42, double sigma = 1.0)
{
  std::mt19937 rng(seed);
  std::normal_distribution<double> nd(0.0, sigma);
  std::vector<double> y(n);
  y[0] = 0.0;
  for (size_t i = 1; i < n; ++i)
  {
    y[i] = y[i - 1] + nd(rng);
  }
  return y;
}

std::vector<double> stationaryAR1(size_t n, double phi, uint32_t seed = 42, double sigma = 1.0)
{
  std::mt19937 rng(seed);
  std::normal_distribution<double> nd(0.0, sigma);
  std::vector<double> y(n);
  y[0] = nd(rng);
  for (size_t i = 1; i < n; ++i)
  {
    y[i] = phi * y[i - 1] + nd(rng);
  }
  return y;
}

}  // namespace

TEST(ADF, RandomWalkIsNonStationary)
{
  auto y = randomWalk(500);
  auto r = adf(y, 4, AdfRegression::Constant);
  // Random walk: cannot reject the unit-root null at 5%.
  EXPECT_GT(r.test_stat, -2.861);
  EXPECT_GT(r.p_value, 0.05);
  EXPECT_LE(r.used_lag, 4u);
}

TEST(ADF, StationaryAR1IsRejected)
{
  // φ = 0.3 is well inside the unit circle; large sample → easy to reject.
  auto y = stationaryAR1(500, 0.3);
  auto r = adf(y, 4, AdfRegression::Constant);
  EXPECT_LT(r.test_stat, -2.861) << "expected rejection at 5% level, got " << r.test_stat;
  EXPECT_LT(r.p_value, 0.05);
}

TEST(ADF, RegressionStringParse)
{
  auto y = randomWalk(200);
  auto rn = adf(y, 2, std::string("n"));
  auto rc = adf(y, 2, std::string("c"));
  auto rt = adf(y, 2, std::string("ct"));
  EXPECT_TRUE(std::isfinite(rn.test_stat));
  EXPECT_TRUE(std::isfinite(rc.test_stat));
  EXPECT_TRUE(std::isfinite(rt.test_stat));
}

TEST(ADF, InvalidRegressionThrows)
{
  std::vector<double> y(20, 1.0);
  EXPECT_THROW(adf(y, 1, std::string("xx")), lrvx::LrvxError);
}

TEST(ADF, NaNInputThrows)
{
  std::vector<double> y = {1.0, 2.0, std::nan(""), 4.0, 5.0};
  EXPECT_THROW(adf(y, 1), lrvx::LrvxError);
}

TEST(ADF, TooShortInputThrows)
{
  std::vector<double> y = {1.0, 2.0, 3.0};
  EXPECT_THROW(adf(y, 0), lrvx::LrvxError);
}

TEST(ADF, AConstantSeriesIsRefusedByCode)
{
  try
  {
    adf(std::vector<double>(50, 7.0), 0, AdfRegression::Constant);
    FAIL() << "no exception";
  }
  catch (const lrvx::LrvxError& e)
  {
    EXPECT_EQ(e.code(), "E_ADF_004");
  }
}

TEST(ADF, ZeroLagWorks)
{
  auto y = stationaryAR1(200, 0.5);
  auto r = adf(y, 0, AdfRegression::Constant);
  EXPECT_EQ(r.used_lag, 0u);
  EXPECT_TRUE(std::isfinite(r.test_stat));
}

// The AIC-based lag search used to compare candidates on a floating sample
// size (n = T - lag - 1, different for every candidate lag), so rescaling the
// series -- dollars to cents, price to log-price, BTC-sized values to
// ETH/BTC-sized ones -- shifted every candidate's AIC by an amount that
// depends on that candidate's lag and flipped which lag AIC preferred. The
// regression itself is scale-invariant (beta and its SE both scale linearly,
// so tau cancels the scale exactly); only the lag *selection* wasn't. Fixing
// the sample to T - max_lag - 1 for every candidate (matching
// statsmodels' adfuller(autolag="AIC")) makes the selected lag, and therefore
// the reported statistic, invariant to a pure rescaling of the input.
TEST(ADF, ScaleInvariantLagSelection)
{
  auto y = stationaryAR1(300, 0.95);
  std::vector<double> scaled(y.size());
  for (size_t i = 0; i < y.size(); ++i)
  {
    scaled[i] = y[i] * 1000.0;
  }

  auto r1 = adf(y, 10, AdfRegression::Constant);
  auto r2 = adf(scaled, 10, AdfRegression::Constant);

  EXPECT_EQ(r1.used_lag, r2.used_lag);
  EXPECT_NEAR(r1.test_stat, r2.test_stat, 1e-6);
  EXPECT_NEAR(r1.p_value, r2.p_value, 1e-9);
}

TEST(ADF, PValueMonotoneInTestStat)
{
  // Ensure p-value monotonicity by feeding two series with very different
  // strengths of mean reversion.
  auto rwalk = randomWalk(400);
  auto stationary = stationaryAR1(400, 0.1);

  auto rWalk = adf(rwalk, 3, AdfRegression::Constant);
  auto rStat = adf(stationary, 3, AdfRegression::Constant);

  EXPECT_LT(rStat.test_stat, rWalk.test_stat);
  EXPECT_LE(rStat.p_value, rWalk.p_value);
}

// p-values of statsmodels 0.15.0, statsmodels.tsa.adfvalues.mackinnonp.
TEST(ADF, PValueMatchesMacKinnon)
{
  struct Row
  {
    AdfRegression reg;
    double tau, p;
  };
  const Row rows[] = {
      // n
      {AdfRegression::None, -25, 0.00000000},
      {AdfRegression::None, -10, 0.00000000},
      {AdfRegression::None, -4, 0.00007327},
      {AdfRegression::None, -3, 0.00266374},
      {AdfRegression::None, -2.566, 0.00996058},
      {AdfRegression::None, -1.941, 0.04990847},
      {AdfRegression::None, -1.617, 0.09989402},
      {AdfRegression::None, -1.05, 0.26452294},
      {AdfRegression::None, -1.03, 0.27614852},
      {AdfRegression::None, -0.443, 0.51939384},
      {AdfRegression::None, 0, 0.68427964},
      {AdfRegression::None, 0.182, 0.74146054},
      {AdfRegression::None, 0.911, 0.90301395},
      {AdfRegression::None, 1.5, 0.96690799},
      {AdfRegression::None, 2.7, 0.99917339},
      {AdfRegression::None, 6, 1.00000000},
      // c
      {AdfRegression::Constant, -25, 0.00000000},
      {AdfRegression::Constant, -10, 0.00000000},
      {AdfRegression::Constant, -5, 0.00002219},
      {AdfRegression::Constant, -4, 0.00141051},
      {AdfRegression::Constant, -3.43, 0.00997771},
      {AdfRegression::Constant, -2.863, 0.04982288},
      {AdfRegression::Constant, -2.2, 0.20624546},
      {AdfRegression::Constant, -1.969, 0.30032870},
      {AdfRegression::Constant, -1.62, 0.47272930},
      {AdfRegression::Constant, -1.6, 0.48359347},
      {AdfRegression::Constant, -0.802, 0.81853388},
      {AdfRegression::Constant, -0.46, 0.89958872},
      {AdfRegression::Constant, 0.1, 0.96606109},
      {AdfRegression::Constant, 1, 0.99426595},
      {AdfRegression::Constant, 2.7, 0.99908702},
      {AdfRegression::Constant, 2.8, 1.00000000},
      // ct
      {AdfRegression::ConstantTrend, -25, 0.00000000},
      {AdfRegression::ConstantTrend, -10, 0.00000000},
      {AdfRegression::ConstantTrend, -5, 0.00020575},
      {AdfRegression::ConstantTrend, -4.5, 0.00150952},
      {AdfRegression::ConstantTrend, -3.958, 0.01007968},
      {AdfRegression::ConstantTrend, -3.411, 0.04993551},
      {AdfRegression::ConstantTrend, -2.9, 0.16221506},
      {AdfRegression::ConstantTrend, -2.88, 0.16911275},
      {AdfRegression::ConstantTrend, -2.557, 0.30007400},
      {AdfRegression::ConstantTrend, -1.969, 0.61821391},
      {AdfRegression::ConstantTrend, -1.421, 0.85464190},
      {AdfRegression::ConstantTrend, -0.861, 0.96014419},
      {AdfRegression::ConstantTrend, -0.3, 0.98951725},
      {AdfRegression::ConstantTrend, 0.2, 0.99577753},
      {AdfRegression::ConstantTrend, 0.69, 0.99702932},
      {AdfRegression::ConstantTrend, 0.8, 1.00000000},
  };
  for (const Row& row : rows)
  {
    EXPECT_NEAR(detail::adfPValue(row.tau, row.reg), row.p, 1e-7)
        << "regression " << static_cast<int>(row.reg) << " statistic " << row.tau;
  }
}

TEST(ADF, TheUnitDoesNotChangeTheAnswer)
{
  const auto y = randomWalk(300, 2);
  for (const char* reg : {"n", "c", "ct"})
  {
    const auto expected = adf(y, 4, std::string(reg));
    for (double unit : {1e-200, 1e-12, 1e-6, 1e6, 1e200, -3.0})
    {
      SCOPED_TRACE(testing::Message() << reg << " times " << unit);
      std::vector<double> scaled(y);
      for (double& v : scaled)
      {
        v *= unit;
      }
      const auto r = adf(scaled, 4, std::string(reg));
      EXPECT_NEAR(r.test_stat, expected.test_stat, 1e-9);
      EXPECT_NEAR(r.p_value, expected.p_value, 1e-9);
      EXPECT_EQ(r.used_lag, expected.used_lag);
    }
  }
}

// A price that is large against its own moves. Without a constant in the
// regression the level is a part of the question, so "n" is not here.
TEST(ADF, TheLevelDoesNotChangeTheAnswerWithAConstant)
{
  const auto y = randomWalk(300, 2);
  for (const char* reg : {"c", "ct"})
  {
    const auto expected = adf(y, 4, std::string(reg));
    for (double unit : {1.0, 0.01, 0.001, 0.0001})
    {
      SCOPED_TRACE(testing::Message() << reg << " times " << unit);
      std::vector<double> price(y);
      for (double& v : price)
      {
        v = 60000.0 + v * unit;
      }
      const auto r = adf(price, 4, std::string(reg));
      EXPECT_NEAR(r.test_stat, expected.test_stat, 1e-5);
      EXPECT_NEAR(r.p_value, expected.p_value, 1e-5);
      EXPECT_EQ(r.used_lag, expected.used_lag);
    }
  }
}

TEST(ADF, AConstantOrAStraightLineIsRefused)
{
  const auto code = [](const std::vector<double>& y, size_t maxLag, const char* reg) -> std::string
  {
    try
    {
      adf(y, maxLag, std::string(reg));
    }
    catch (const lrvx::LrvxError& e)
    {
      return e.code();
    }
    return "none";
  };

  for (size_t maxLag : {0u, 1u, 4u})
  {
    for (double level : {0.0, 0.1, 7.0, 1e-12, 60000.3})
    {
      for (const char* reg : {"n", "c", "ct"})
      {
        EXPECT_EQ(code(std::vector<double>(300, level), maxLag, reg), "E_ADF_004")
            << level << " " << reg << " " << maxLag;
      }
      // 0.1 has no exact double, so the steps of this line differ by rounding.
      std::vector<double> line(300);
      for (size_t i = 0; i < line.size(); ++i)
      {
        line[i] = level + 0.1 * static_cast<double>(i);
      }
      for (const char* reg : {"c", "ct"})
      {
        EXPECT_EQ(code(line, maxLag, reg), "E_ADF_004") << level << " line " << reg << " " << maxLag;
      }
    }
  }
}
