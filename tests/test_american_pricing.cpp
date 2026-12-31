#include <gtest/gtest.h>

#include "lrvx/pricing/american.h"
#include "lrvx/pricing/black_scholes.h"

#include <cmath>
#include <string>
#include <vector>

using namespace lrvx;
using namespace lrvx::pricing;

// A positive-rate, zero-carry put has a real early-exercise premium: holding the
// option forgoes interest on the strike you'd collect by exercising now.
TEST(AmericanPricingTest, AmericanPutExceedsEuropean)
{
  const double S = 100.0, K = 100.0, T = 1.0, r = 0.08, b = 0.0, vol = 0.30;
  const double amer = binomialPrice(OptionType::PUT, S, K, T, r, b, vol, 500, true);
  const double euro = bsPrice(OptionType::PUT, S, K, T, r, b, vol);
  EXPECT_GT(amer, euro);
  EXPECT_GT(amer, euro + 1e-3);  // premium is economically meaningful, not noise
}

// With no early-exercise check the lattice IS a European pricer and must
// converge to closed-form Black-Scholes as steps grow.
TEST(AmericanPricingTest, CrrConvergesToBlackScholes)
{
  const double S = 100.0, K = 105.0, T = 0.75, r = 0.05, b = 0.05, vol = 0.25;
  const double bs = bsPrice(OptionType::CALL, S, K, T, r, b, vol);

  const double coarse = std::fabs(binomialPrice(OptionType::CALL, S, K, T, r, b, vol, 20, false) - bs);
  const double fine = std::fabs(binomialPrice(OptionType::CALL, S, K, T, r, b, vol, 2000, false) - bs);
  EXPECT_LT(fine, coarse);  // refining the tree reduces the error
  EXPECT_LT(fine, 5e-3);    // and the fine tree is close in absolute terms
}

// An American call with non-negative carry covering the rate (b >= r) is never
// exercised early, so BAW must reproduce the European price exactly.
TEST(AmericanPricingTest, BawCallNoCarryEqualsEuropean)
{
  const double S = 100.0, K = 95.0, T = 0.5, r = 0.05, b = 0.05, vol = 0.20;
  const double baw = bawPrice(OptionType::CALL, S, K, T, r, b, vol);
  const double euro = bsPrice(OptionType::CALL, S, K, T, r, b, vol);
  EXPECT_NEAR(baw, euro, 1e-9);
}

// BAW is an approximation of the true (binomial) American value. Across a grid
// of moneyness it should track a fine tree within a small tolerance.
TEST(AmericanPricingTest, BawTracksBinomialOnGrid)
{
  const double K = 100.0, T = 0.5, r = 0.10, b = -0.04, vol = 0.25;  // b<r -> call premium too
  for (double S : {80.0, 90.0, 100.0, 110.0, 120.0})
  {
    for (OptionType type : {OptionType::CALL, OptionType::PUT})
    {
      const double baw = bawPrice(type, S, K, T, r, b, vol);
      const double tree = binomialPrice(type, S, K, T, r, b, vol, 1500, true);
      EXPECT_NEAR(baw, tree, 0.10) << "S=" << S << " type=" << static_cast<int>(type);
      // BAW must never undervalue the European floor.
      EXPECT_GE(baw, bsPrice(type, S, K, T, r, b, vol) - 1e-6);
    }
  }
}

// Dispatch routes European to Black-Scholes and American to BAW transparently.
TEST(AmericanPricingTest, ExerciseStyleDispatch)
{
  const double S = 100.0, K = 100.0, T = 1.0, r = 0.08, b = 0.0, vol = 0.30;

  const double euro = optionPrice(ExerciseStyle::European, OptionType::PUT, S, K, T, r, b, vol);
  EXPECT_DOUBLE_EQ(euro, bsPrice(OptionType::PUT, S, K, T, r, b, vol));

  const double amer = optionPrice(ExerciseStyle::American, OptionType::PUT, S, K, T, r, b, vol);
  EXPECT_DOUBLE_EQ(amer, bawPrice(OptionType::PUT, S, K, T, r, b, vol));
  EXPECT_GT(amer, euro);  // American put carries the early-exercise premium
}

// Degenerate inputs collapse to intrinsic, never NaN on a well-formed contract.
TEST(AmericanPricingTest, DegenerateInputsAreIntrinsic)
{
  EXPECT_DOUBLE_EQ(binomialPrice(OptionType::CALL, 110.0, 100.0, 0.0, 0.05, 0.0, 0.2, 100, true),
                   10.0);
  EXPECT_DOUBLE_EQ(bawPrice(OptionType::PUT, 90.0, 100.0, 0.0, 0.05, 0.0, 0.2), 10.0);
}

// At the crypto-default rate=0, carry=0: K = 1 - exp(-rate*t) and m = 2*rate/vol^2
// both vanish, and evaluating them separately made BAW divide 0/0 -> NaN, which
// then fell back to the strike as a fake critical price. A rate of exactly zero
// must price the same continuous family BAW handles everywhere else -- this is a
// grid analog of the repository's BawTracksBinomialOnGrid with r=0, b=0 substituted
// for the previous mutation-tested r=0.10, b=-0.04, which used to fail on every
// point in the grid (NaN or a 100% relative error against the tree).
TEST(AmericanPricingTest, BawTracksBinomialAtZeroRate)
{
  const double K = 100.0, T = 1.0, r = 0.0, b = 0.0, vol = 0.3;
  for (double S : {80.0, 90.0, 95.0, 100.0, 105.0, 110.0, 120.0})
  {
    for (OptionType type : {OptionType::CALL, OptionType::PUT})
    {
      const double baw = bawPrice(type, S, K, T, r, b, vol);
      const double tree = binomialPrice(type, S, K, T, r, b, vol, 1500, true);
      ASSERT_FALSE(std::isnan(baw)) << "S=" << S << " type=" << static_cast<int>(type);
      EXPECT_NEAR(baw, tree, 0.10) << "S=" << S << " type=" << static_cast<int>(type);
    }
  }
}

// At a zero rate, calls with any non-negative carry match their European value.
TEST(AmericanPricingTest, ZeroRateCallEqualsEuropeanWhenCarryNonNegative)
{
  const double K = 100.0, T = 1.0, vol = 0.3;
  for (double b : {0.0, 0.05})
  {
    for (double S : {80.0, 100.0, 120.0})
    {
      const double baw = bawPrice(OptionType::CALL, S, K, T, 0.0, b, vol);
      const double euro = bsPrice(OptionType::CALL, S, K, T, 0.0, b, vol);
      ASSERT_FALSE(std::isnan(baw)) << "S=" << S << " b=" << b;
      EXPECT_NEAR(baw, euro, 1e-6) << "S=" << S << " b=" << b;
    }
  }
}

// A put is never worth exercising early when rate <= 0 and carry <= 0: the strike
// received earlier earns nothing. bawPrice has a shortcut for this case, so the
// result is also checked against an independent binomial tree, not just against
// the European price the shortcut returns.
TEST(AmericanPricingTest, ZeroRatePutEqualsEuropeanWhenCarryNonPositive)
{
  const double K = 100.0, T = 1.0, vol = 0.3;
  for (double b : {-0.05, 0.0})
  {
    for (double S : {80.0, 100.0, 120.0})
    {
      const double baw = bawPrice(OptionType::PUT, S, K, T, 0.0, b, vol);
      const double euro = bsPrice(OptionType::PUT, S, K, T, 0.0, b, vol);
      const double tree = binomialPrice(OptionType::PUT, S, K, T, 0.0, b, vol, 2000, true);
      ASSERT_FALSE(std::isnan(baw)) << "S=" << S << " b=" << b;
      EXPECT_NEAR(baw, euro, 1e-4) << "S=" << S << " b=" << b;
      EXPECT_NEAR(baw, tree, 0.05) << "S=" << S << " b=" << b;
    }
  }
}

// The same rule on a grid that includes a negative rate. Without the shortcut the
// solver finds no real exercise price here, and the result was negative, several
// times too high, or below the European price.
TEST(AmericanPricingTest, PutMatchesBinomialWhenRateAndCarryAreNotPositive)
{
  const double K = 100.0;
  for (double r : {0.0, -0.03})
  {
    for (double b : {0.0, -0.01, -0.05})
    {
      for (double T : {0.1, 1.0})
      {
        for (double vol : {0.2, 0.4})
        {
          for (double S = 60.0; S <= 140.0; S += 10.0)
          {
            const double baw = bawPrice(OptionType::PUT, S, K, T, r, b, vol);
            const double tree = binomialPrice(OptionType::PUT, S, K, T, r, b, vol, 1000, true);
            EXPECT_NEAR(baw, tree, 0.02)
                << "S=" << S << " r=" << r << " b=" << b << " T=" << T << " vol=" << vol;
            EXPECT_DOUBLE_EQ(baw, bsPrice(OptionType::PUT, S, K, T, r, b, vol));
          }
          EXPECT_EQ(bawCriticalPrice(OptionType::PUT, K, T, r, b, vol), 0.0)
              << "r=" << r << " b=" << b << " T=" << T << " vol=" << vol;
        }
      }
    }
  }
}

TEST(AmericanPricingTest, NegativeRatesTrackBinomialAndRespectBothFloors)
{
  struct Case
  {
    OptionType type;
    double rate, carry;
  };
  const Case cases[] = {
      {OptionType::CALL, -0.01, -0.01},
      {OptionType::CALL, -0.01, -0.005},
      {OptionType::CALL, -0.03, -0.03},
      {OptionType::CALL, -0.03, -0.02},
      {OptionType::CALL, -0.03, -0.01},
      {OptionType::CALL, -0.03, 0.0},
      {OptionType::CALL, -0.03, 0.02},
      {OptionType::PUT, -0.01, 0.01},
      {OptionType::PUT, -0.01, 0.02},
      {OptionType::PUT, -0.03, 0.01},
      {OptionType::PUT, -0.03, 0.02},
  };
  const double K = 100.0;
  for (const auto& [type, r, b] : cases)
  {
    for (double T : {0.25, 1.0})
    {
      for (double vol : {0.1, 0.3, 0.8})
      {
        for (double S = 60.0; S <= 250.0; S += 10.0)
        {
          SCOPED_TRACE(testing::Message() << "type=" << static_cast<int>(type) << " r=" << r
                                          << " b=" << b << " T=" << T << " vol=" << vol << " S=" << S);
          const double baw = bawPrice(type, S, K, T, r, b, vol);
          const double tree = binomialPrice(type, S, K, T, r, b, vol, 500, true);
          EXPECT_LT(std::fabs(baw - tree), 0.6);
          EXPECT_GE(baw, bsPrice(type, S, K, T, r, b, vol));
          EXPECT_GE(baw, intrinsic(type, S, K));
        }
      }
    }
  }
}

TEST(AmericanPricingTest, NegativeRatesDistinguishOneBoundaryFromTwo)
{
  // With equal negative carry and rate a call still has a single exercise price.
  EXPECT_NEAR(bawCriticalPrice(OptionType::CALL, 100.0, 1.0, -0.03, -0.03, 0.3), 157.18, 0.005);
  // At carry = rate = -vol^2 / 2 the perpetual exponent is exactly one.
  EXPECT_NEAR(bawCriticalPrice(OptionType::CALL, 100.0, 1.0, -0.03125, -0.03125, 0.25), 141.7813, 0.001);

  // A single threshold would also exercise outside the two-boundary interval.
  EXPECT_TRUE(std::isinf(bawCriticalPrice(OptionType::CALL, 100.0, 1.0, -0.03, -0.01, 0.3)));
  EXPECT_EQ(bawCriticalPrice(OptionType::PUT, 100.0, 1.0, -0.03, 0.01, 0.3), 0.0);
}

TEST(AmericanPricingTest, NegativeRatesRespectEuropeanFloorNearZero)
{
  const double S = 101.0, K = 100.0, T = 1.0 / 12.0, r = -1e-6, vol = 0.01;
  const double euro = bsPrice(OptionType::CALL, S, K, T, r, r, vol);
  ASSERT_GT(euro, S - K);
  EXPECT_GE(bawPrice(OptionType::CALL, S, K, T, r, r, vol), euro);
}

// The three prices reported in issue #1054.
TEST(AmericanPricingTest, PutIsNeverNegativeOrBelowEuropeanAtNonPositiveRate)
{
  struct Case
  {
    double spot, t, vol, rate, carry, european;
  };
  for (const Case& c : {Case{115.65, 0.325, 0.206, -0.0014, 0.0, 0.654},
                        Case{103.80, 1.83, 1.144, -0.0303, 0.0, 58.425},
                        Case{88.08, 0.1, 0.4, 0.0, -0.05, 13.267}})
  {
    EXPECT_NEAR(bawPrice(OptionType::PUT, c.spot, 100.0, c.t, c.rate, c.carry, c.vol), c.european,
                1e-3)
        << "spot=" << c.spot;
  }
}

// The opposite carry sign is the genuine early-exercise regime for each type
// (call: carry < rate; put: carry > rate) -- BAW must diverge from the
// European price there and track the tree instead, so the two tests above are
// not vacuously true across all carries.
TEST(AmericanPricingTest, ZeroRateGenuineEarlyExerciseRegimeDivergesFromEuropean)
{
  const double K = 100.0, T = 1.0, S = 100.0, vol = 0.3;

  const double callBaw = bawPrice(OptionType::CALL, S, K, T, 0.0, -0.05, vol);
  const double callEuro = bsPrice(OptionType::CALL, S, K, T, 0.0, -0.05, vol);
  const double callTree = binomialPrice(OptionType::CALL, S, K, T, 0.0, -0.05, vol, 2000, true);
  EXPECT_GT(callBaw, callEuro + 0.1);
  EXPECT_NEAR(callBaw, callTree, 0.05);

  const double putBaw = bawPrice(OptionType::PUT, S, K, T, 0.0, 0.05, vol);
  const double putEuro = bsPrice(OptionType::PUT, S, K, T, 0.0, 0.05, vol);
  const double putTree = binomialPrice(OptionType::PUT, S, K, T, 0.0, 0.05, vol, 2000, true);
  EXPECT_GT(putBaw, putEuro + 0.1);
  EXPECT_NEAR(putBaw, putTree, 0.1);
}

// BAW must vary continuously as rate -> 0, not jump from a real price to NaN
// exactly at the boundary.
TEST(AmericanPricingTest, ContinuousAsRateApproachesZero)
{
  const double K = 100.0, S = 100.0, T = 1.0, b = 0.0, vol = 0.3;
  const double atZero = bawPrice(OptionType::PUT, S, K, T, 0.0, b, vol);
  const double nearZero = bawPrice(OptionType::PUT, S, K, T, 1e-8, b, vol);
  ASSERT_FALSE(std::isnan(atZero));
  ASSERT_FALSE(std::isnan(nearZero));
  EXPECT_NEAR(atZero, nearZero, 1e-4);
}

// The simulator must never reach an exercise threshold when bawPrice returns
// the European price for non-negative carry covering the rate.
TEST(AmericanPricingTest, CriticalPriceUnreachableWhenCarryCoversRate)
{
  // b == r: at the crypto default (both zero) the unguarded quadratic formula
  // used to divide 0/0 and fall back to `strike` -- exactly reachable and wrong.
  EXPECT_TRUE(std::isinf(bawCriticalPrice(OptionType::CALL, 100.0, 1.0, 0.0, 0.0, 0.3)));
  EXPECT_TRUE(std::isinf(bawCriticalPrice(OptionType::CALL, 100.0, 1.0, 0.05, 0.05, 0.2)));
  // b > r: the unguarded formula lands on a finite, spot-reachable number.
  EXPECT_TRUE(std::isinf(bawCriticalPrice(OptionType::CALL, 100.0, 1.0, 0.05, 0.08, 0.3)));

  // b < r is the genuine early-exercise regime for a call: the critical price
  // must stay finite and unaffected by the guard.
  const double crit = bawCriticalPrice(OptionType::CALL, 100.0, 0.5, 0.05, 0.0, 0.25);
  EXPECT_TRUE(std::isfinite(crit));
  EXPECT_GT(crit, 100.0);

  // A put with rate <= 0 and carry <= 0 is never exercised early either: the
  // strike received earlier earns nothing. No spot is low enough, so the critical
  // price is 0. That includes the crypto default.
  EXPECT_EQ(bawCriticalPrice(OptionType::PUT, 100.0, 1.0, 0.0, 0.0, 0.3), 0.0);
  EXPECT_EQ(bawCriticalPrice(OptionType::PUT, 100.0, 1.0, -0.03, -0.05, 0.3), 0.0);

  // With a positive rate the strike does earn interest: the critical price must be
  // a genuine boundary between 0 and the strike.
  const double critPut = bawCriticalPrice(OptionType::PUT, 100.0, 1.0, 0.05, 0.0, 0.3);
  EXPECT_GT(critPut, 0.0);
  EXPECT_LT(critPut, 100.0);
}

namespace
{

struct SmallVolCase
{
  OptionType type;
  double strike, t, rate, vol;
};

// Spot is 100 and carry is equal to the rate.
std::vector<SmallVolCase> smallVolGrid()
{
  std::vector<SmallVolCase> cases;
  for (OptionType type : {OptionType::CALL, OptionType::PUT})
  {
    for (double strike = 80.0; strike <= 130.0; strike += 10.0)
    {
      for (double t : {0.25, 1.0, 5.0})
      {
        for (double rate : {-0.05, 0.0, 0.05, 0.2})
        {
          for (double vol : {0.0, 1e-20, 1e-6, 0.001, 0.005, 0.01, 0.05})
          {
            cases.push_back({type, strike, t, rate, vol});
          }
        }
      }
    }
  }
  return cases;
}

std::string describe(const SmallVolCase& c)
{
  return "type=" + std::to_string(static_cast<int>(c.type)) + " K=" + std::to_string(c.strike) +
         " T=" + std::to_string(c.t) + " r=" + std::to_string(c.rate) +
         " vol=" + std::to_string(c.vol);
}

// Up-probability of the usual tree; NaN when u == d.
double crrProbability(const SmallVolCase& c, int steps)
{
  const double dt = c.t / steps;
  const double u = std::exp(c.vol * std::sqrt(dt));
  return (std::exp(c.rate * dt) - 1.0 / u) / (u - 1.0 / u);
}

}  // namespace

// The three examples of issue #1074.
TEST(AmericanPricingTest, ZeroAndSmallVolatilityExamples)
{
  EXPECT_NEAR(binomialPrice(OptionType::PUT, 80, 100, 1, 0.08, 0.08, 0.0, 200, true), 20.0, 1e-10);
  EXPECT_DOUBLE_EQ(bawPrice(OptionType::CALL, 105, 100, 1, 0.08, 0.08, 0.0),
                   bsPrice(OptionType::CALL, 105, 100, 1, 0.08, 0.08, 0.0));
  EXPECT_NEAR(binomialPrice(OptionType::CALL, 100, 100, 5, 0.05, 0.05, 0.005, 200, false), 22.119922,
              1e-6);
  EXPECT_NEAR(binomialPrice(OptionType::PUT, 100, 130, 5, 0.05, 0.05, 0.005, 200, false), 1.320344,
              1e-6);
}

// With no volatility the best time to exercise can lie between now and expiry.
// The price goes from 100 to e^0.25 * 100 in five years, and the value of
// exercising is highest when it reaches r*K / (r - b) = 120.
TEST(AmericanPricingTest, ZeroVolatilityExercisesOnTheWay)
{
  const double r = 0.10, b = 0.05, K = 60.0;
  const double best = std::log(120.0 / 100.0) / b;
  const double exact = std::exp(-r * best) * (120.0 - K);
  ASSERT_GT(exact, bsPrice(OptionType::CALL, 100, K, 5, r, b, 0.0) + 0.1);
  EXPECT_NEAR(binomialPrice(OptionType::CALL, 100, K, 5, r, b, 0.0, 200, true), exact, 1e-3);
}

// Where the usual tree has no valid probability, the tree along the forward price
// is used, and it is close to the exact price.
TEST(AmericanPricingTest, TreeMatchesBlackScholesWhenTheUsualProbabilityIsInvalid)
{
  const int steps = 200;
  int checked = 0;
  for (const auto& c : smallVolGrid())
  {
    const double p = crrProbability(c, steps);
    if (p >= 0.0 && p <= 1.0)
    {
      continue;
    }
    ++checked;
    EXPECT_NEAR(binomialPrice(c.type, 100, c.strike, c.t, c.rate, c.rate, c.vol, steps, false),
                bsPrice(c.type, 100, c.strike, c.t, c.rate, c.rate, c.vol), 0.01)
        << describe(c);
  }
  EXPECT_GT(checked, 400);
}

// Prices of the usual tree, taken before the tree along the forward was added.
TEST(AmericanPricingTest, UsualTreeIsUnchanged)
{
  EXPECT_NEAR(binomialPrice(OptionType::PUT, 100, 100, 1, 0.08, 0, 0.3, 200, true), 11.217669785455211, 1e-10);
  EXPECT_NEAR(binomialPrice(OptionType::CALL, 100, 105, 0.75, 0.05, 0.05, 0.25, 50, false), 8.1230698402369725, 1e-10);
  EXPECT_NEAR(binomialPrice(OptionType::CALL, 100, 90, 1, 0.05, -0.04, 0.2, 100, true), 11.600188137183807, 1e-10);
  EXPECT_NEAR(binomialPrice(OptionType::PUT, 100, 95, 1, -0.05, -0.05, 0.01, 200, false), 0.31169146826156569, 1e-10);
}

TEST(AmericanPricingTest, NeverCheaperThanEuropeanOrExercisingNow)
{
  // The compiler may round the same formula differently in two places.
  constexpr double kRounding = 1e-12;
  for (const auto& c : smallVolGrid())
  {
    SCOPED_TRACE(describe(c));
    const double now = intrinsic(c.type, 100, c.strike);
    // The European price of the same tree, because both carry its step error.
    const double tree = binomialPrice(c.type, 100, c.strike, c.t, c.rate, c.rate, c.vol, 200, true);
    EXPECT_TRUE(std::isfinite(tree));
    EXPECT_GE(tree, now);
    EXPECT_GE(tree, binomialPrice(c.type, 100, c.strike, c.t, c.rate, c.rate, c.vol, 200, false) - kRounding);
    if (c.rate > 0.0)
    {
      for (double carry : {c.rate, c.rate - 0.03, 0.0})
      {
        const double baw = bawPrice(c.type, 100, c.strike, c.t, c.rate, carry, c.vol);
        EXPECT_TRUE(std::isfinite(baw));
        EXPECT_GE(baw, now);
        EXPECT_GE(baw, bsPrice(c.type, 100, c.strike, c.t, c.rate, carry, c.vol) - kRounding);
      }
    }
  }
}
