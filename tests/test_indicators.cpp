#include "lrvx/indicator/adx.h"
#include "lrvx/indicator/atr.h"
#include "lrvx/indicator/autocorrelation.h"
#include "lrvx/indicator/bar_fields.h"
#include "lrvx/indicator/bollinger.h"
#include "lrvx/indicator/cci.h"
#include "lrvx/indicator/chop.h"
#include "lrvx/indicator/correlation.h"
#include "lrvx/indicator/cvd.h"
#include "lrvx/indicator/dema.h"
#include "lrvx/indicator/ema.h"
#include "lrvx/indicator/hma.h"
#include "lrvx/indicator/indicator_pipeline.h"
#include "lrvx/indicator/kama.h"
#include "lrvx/indicator/kurtosis.h"
#include "lrvx/indicator/macd.h"
#include "lrvx/indicator/obv.h"
#include "lrvx/indicator/parkinson_vol.h"
#include "lrvx/indicator/rma.h"
#include "lrvx/indicator/rogers_satchell_vol.h"
#include "lrvx/indicator/rolling_zscore.h"
#include "lrvx/indicator/rsi.h"
#include "lrvx/indicator/shannon_entropy.h"
#include "lrvx/indicator/skewness.h"
#include "lrvx/indicator/slope.h"
#include "lrvx/indicator/sma.h"
#include "lrvx/indicator/stochastic.h"
#include "lrvx/indicator/vwap.h"
#include "lrvx/indicator/wma.h"

#include "lrvx/error/lrvx_error.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

using namespace lrvx;
using namespace lrvx::indicator;

// The buffer overload and the allocating overload run the same inline
// arithmetic, but each call site is its own inlining context: under GCC's
// default -ffp-contract=fast with an FMA-capable -march, one copy can fuse a
// multiply-add that the other rounds twice, and the two results differ by a
// few ULP (seen on Skewness at -O3 -march=x86-64-v3 without LTO). The
// contract is the same value, not the same bits.
#define EXPECT_SAME_VALUE(a, b) EXPECT_NEAR((a), (b), 1e-12 * std::max(1.0, std::abs(b)))

static std::vector<double> prices()
{
  return {44, 44.34, 44.09, 43.61, 44.33, 44.83, 45.10, 45.42, 45.84,
          46.08, 45.89, 46.03, 45.61, 46.28, 46.28, 46.00, 46.03, 46.41,
          46.22, 45.64};
}

TEST(SMA, BasicWindow)
{
  SMA sma(5);
  auto result = sma.compute(prices());
  ASSERT_EQ(result.size(), 20u);
  for (int i = 0; i < 4; ++i)
  {
    EXPECT_TRUE(std::isnan(result[i]));
  }
  EXPECT_NEAR(result[4], (44 + 44.34 + 44.09 + 43.61 + 44.33) / 5.0, 1e-10);
}

TEST(SMA, RollingSum)
{
  SMA sma(3);
  std::vector<double> input = {1, 2, 3, 4, 5};
  auto result = sma.compute(input);
  EXPECT_NEAR(result[2], 2.0, 1e-10);
  EXPECT_NEAR(result[3], 3.0, 1e-10);
  EXPECT_NEAR(result[4], 4.0, 1e-10);
}

TEST(EMA, SmaSeed)
{
  EMA ema(10);
  auto result = ema.compute(prices());
  ASSERT_EQ(result.size(), 20u);
  for (int i = 0; i < 9; ++i)
  {
    EXPECT_TRUE(std::isnan(result[i]));
  }
  // Seed = SMA of first 10 values
  double sum = 0;
  auto p = prices();
  for (int i = 0; i < 10; ++i)
  {
    sum += p[i];
  }
  EXPECT_NEAR(result[9], sum / 10.0, 1e-10);
}

TEST(EMA, ExponentialDecay)
{
  EMA ema(10);
  auto p = prices();
  auto result = ema.compute(p);
  double alpha = 2.0 / 11.0;
  double expected = result[9];
  for (size_t i = 10; i < p.size(); ++i)
  {
    expected = alpha * p[i] + (1.0 - alpha) * expected;
    EXPECT_NEAR(result[i], expected, 1e-10);
  }
}

TEST(EMA, Composition)
{
  // EMA of EMA -- verify compute(span<double>) works
  EMA ema1(5);
  EMA ema2(3);
  auto p = prices();
  auto first = ema1.compute(p);
  auto second = ema2.compute(std::span<const double>(first));
  // second should have NaN where first has NaN + 2 more warmup bars
  EXPECT_TRUE(std::isnan(second[0]));
  bool found = false;
  for (size_t i = 0; i < second.size(); ++i)
  {
    if (!std::isnan(second[i]))
    {
      found = true;
      break;
    }
  }
  EXPECT_TRUE(found);
}

TEST(EMA, WriteToBuffer)
{
  EMA ema(5);
  auto p = prices();
  std::vector<double> buf(p.size());
  ema.compute(p, buf);
  auto alloced = ema.compute(p);
  for (size_t i = 0; i < p.size(); ++i)
  {
    if (std::isnan(alloced[i]))
    {
      EXPECT_TRUE(std::isnan(buf[i]));
    }
    else
    {
      EXPECT_SAME_VALUE(buf[i], alloced[i]);
    }
  }
}

TEST(ATR, WilderSmoothing)
{
  // Construct bars with known H/L/C
  std::vector<double> h = {48.70, 48.72, 48.90, 48.87, 48.82, 49.05, 49.20, 49.35, 49.92, 50.19,
                           50.12, 49.66, 49.88, 50.19, 50.36, 50.57, 50.65, 50.43, 49.63, 50.33};
  std::vector<double> l = {47.79, 48.14, 48.39, 48.37, 48.24, 48.64, 48.94, 48.86, 49.50, 49.87,
                           49.20, 48.90, 49.43, 49.73, 49.26, 50.09, 50.30, 49.21, 48.98, 49.61};
  std::vector<double> c = {48.16, 48.61, 48.75, 48.63, 48.74, 49.03, 49.07, 49.32, 49.91, 50.13,
                           49.53, 49.50, 49.75, 50.03, 49.99, 50.23, 50.33, 49.24, 49.00, 50.29};

  ATR atr(14);
  auto result = atr.compute(h, l, c);
  ASSERT_EQ(result.size(), 20u);

  // TA-Lib: TR[0] = NaN (no prev close), ATR first valid at index period (14)
  for (int i = 0; i < 14; ++i)
  {
    EXPECT_TRUE(std::isnan(result[i]));
  }
  EXPECT_FALSE(std::isnan(result[14]));

  for (size_t i = 14; i < result.size(); ++i)
  {
    EXPECT_FALSE(std::isnan(result[i]));
    EXPECT_GT(result[i], 0.0);
  }
}

TEST(ATR, BarOverload)
{
  // Create bars and verify Bar overload matches raw span overload
  std::vector<Bar> bars(10);
  for (size_t i = 0; i < 10; ++i)
  {
    bars[i].open = Price::fromDouble(100.0 + i);
    bars[i].high = Price::fromDouble(101.0 + i);
    bars[i].low = Price::fromDouble(99.0 + i);
    bars[i].close = Price::fromDouble(100.5 + i);
  }

  ATR atr(5);
  auto fromBars = atr.compute(std::span<const Bar>(bars));

  auto h = indicator::high(std::span<const Bar>(bars));
  auto l = indicator::low(std::span<const Bar>(bars));
  auto c = indicator::close(std::span<const Bar>(bars));
  auto fromSpans = atr.compute(h, l, c);

  ASSERT_EQ(fromBars.size(), fromSpans.size());
  for (size_t i = 0; i < fromBars.size(); ++i)
  {
    if (std::isnan(fromBars[i]))
    {
      EXPECT_TRUE(std::isnan(fromSpans[i]));
    }
    else
    {
      EXPECT_DOUBLE_EQ(fromBars[i], fromSpans[i]);
    }
  }
}

TEST(RSI, BoundaryValues)
{
  // All gains -> RSI should be 100
  std::vector<double> allUp = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
  RSI rsi(14);
  auto result = rsi.compute(allUp);
  for (size_t i = 15; i < result.size(); ++i)
  {
    EXPECT_NEAR(result[i], 100.0, 1e-10);
  }

  // All losses -> RSI should be 0
  std::vector<double> allDown = {16, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1};
  auto result2 = rsi.compute(allDown);
  for (size_t i = 15; i < result2.size(); ++i)
  {
    EXPECT_NEAR(result2[i], 0.0, 1e-10);
  }
}

// A fully flat window (zero average gain AND zero average loss -- no movement
// at all in the seed) used to report 100, the same value as a pure uptrend.
// Read as "overbought", that is backwards: nothing happened. The decided
// convention is the neutral midpoint 50, matching Stochastic's flat-range
// convention below. A pure uptrend (avgLoss == 0, avgGain > 0, covered by
// BoundaryValues above) is a different case and still correctly reports 100.
TEST(RSI, FlatSeedWindowIsNeutralNotOverbought)
{
  RSI rsi(14);
  std::vector<double> flat(20, 100.0);
  auto result = rsi.compute(flat);
  for (size_t i = 14; i < result.size(); ++i)
  {
    EXPECT_NEAR(result[i], 50.0, 1e-10) << "index " << i;
  }
}

// A decline followed by a flat plateau must NOT hit the same branch: avgLoss
// decays geometrically toward zero but never becomes exactly zero, so this
// stays correctly at 0 (maximally oversold), unlike a flat *seed* window.
TEST(RSI, PlateauAfterDeclineStaysZeroNotNeutral)
{
  RSI rsi(14);
  std::vector<double> series;
  for (int i = 20; i >= 1; --i)
  {
    series.push_back(static_cast<double>(i));  // decline
  }
  series.insert(series.end(), 40, 1.0);  // flat plateau at the bottom
  auto result = rsi.compute(series);
  for (size_t i = series.size() - 10; i < series.size(); ++i)
  {
    EXPECT_NEAR(result[i], 0.0, 1e-9) << "index " << i;
  }
}

TEST(RSI, MiddleRange)
{
  RSI rsi(14);
  auto result = rsi.compute(prices());
  for (size_t i = 0; i < 14; ++i)
  {
    EXPECT_TRUE(std::isnan(result[i]));
  }
  EXPECT_FALSE(std::isnan(result[14]));
  for (size_t i = 14; i < result.size(); ++i)
  {
    EXPECT_GE(result[i], 0.0);
    EXPECT_LE(result[i], 100.0);
  }
}

TEST(MACD, ThreeOutputs)
{
  MACD macd(12, 26, 9);
  auto result = macd.compute(prices());
  ASSERT_EQ(result.line.size(), 20u);
  ASSERT_EQ(result.signal.size(), 20u);
  ASSERT_EQ(result.histogram.size(), 20u);
}

TEST(MACD, Composition)
{
  // MACD line values should be finite where signal is valid
  MACD macd(3, 5, 3);
  auto p = prices();
  auto result = macd.compute(p);

  bool hasValid = false;
  for (size_t i = 0; i < p.size(); ++i)
  {
    if (!std::isnan(result.line[i]))
    {
      hasValid = true;
      EXPECT_FALSE(std::isnan(result.signal[i]));
      EXPECT_FALSE(std::isnan(result.histogram[i]));
    }
  }
  EXPECT_TRUE(hasValid);
}

TEST(MACD, HistogramIsLineMinusSignal)
{
  MACD macd(3, 5, 3);
  auto result = macd.compute(prices());
  for (size_t i = 0; i < result.histogram.size(); ++i)
  {
    if (!std::isnan(result.histogram[i]))
    {
      EXPECT_NEAR(result.histogram[i], result.line[i] - result.signal[i], 1e-10);
    }
  }
}

TEST(MACD, WriteToBuffer)
{
  MACD macd(3, 5, 3);
  auto p = prices();
  std::vector<double> line(p.size()), signal(p.size()), hist(p.size());
  macd.compute(p, line, signal, hist);
  auto result = macd.compute(p);
  for (size_t i = 0; i < p.size(); ++i)
  {
    if (std::isnan(result.line[i]))
    {
      EXPECT_TRUE(std::isnan(line[i]));
    }
    else
    {
      EXPECT_DOUBLE_EQ(line[i], result.line[i]);
    }
  }
}

// Edge cases

TEST(SMA, EmptyInput)
{
  SMA sma(5);
  auto result = sma.compute(std::span<const double>{});
  EXPECT_TRUE(result.empty());
}

TEST(EMA, EmptyInput)
{
  EMA ema(5);
  auto result = ema.compute(std::span<const double>{});
  EXPECT_TRUE(result.empty());
}

TEST(ATR, EmptyInput)
{
  ATR atr(5);
  auto result = atr.compute(
      std::span<const double>{}, std::span<const double>{}, std::span<const double>{});
  EXPECT_TRUE(result.empty());
}

TEST(RSI, EmptyInput)
{
  RSI rsi(14);
  auto result = rsi.compute(std::span<const double>{});
  EXPECT_TRUE(result.empty());
}

TEST(MACD, EmptyInput)
{
  MACD macd(3, 5, 3);
  auto result = macd.compute(std::span<const double>{});
  EXPECT_TRUE(result.line.empty());
  EXPECT_TRUE(result.signal.empty());
  EXPECT_TRUE(result.histogram.empty());
}

TEST(SMA, InputShorterThanPeriod)
{
  SMA sma(10);
  std::vector<double> input = {1, 2, 3};
  auto result = sma.compute(input);
  ASSERT_EQ(result.size(), 3u);
  for (auto v : result)
  {
    EXPECT_TRUE(std::isnan(v));
  }
}

TEST(EMA, NaNInputSkipped)
{
  EMA ema(3);
  std::vector<double> input = {std::nan(""), std::nan(""), 1, 2, 3, 4, 5};
  auto result = ema.compute(input);
  // First 2 NaN in input, then EMA seeds at index 4 (3 valid values: 1,2,3)
  EXPECT_TRUE(std::isnan(result[0]));
  EXPECT_TRUE(std::isnan(result[1]));
  EXPECT_TRUE(std::isnan(result[2]));
  EXPECT_TRUE(std::isnan(result[3]));
  EXPECT_FALSE(std::isnan(result[4]));
  EXPECT_NEAR(result[4], 2.0, 1e-10);  // SMA(1,2,3) = 2.0
}

TEST(RSI, NaNInputHandled)
{
  RSI rsi(3);
  std::vector<double> input = {std::nan(""), 1, 2, 3, 4, 5, 4, 3, 2, 1};
  auto result = rsi.compute(input);
  // Should not crash, some values should be valid
  bool hasValid = false;
  for (auto v : result)
  {
    if (!std::isnan(v))
    {
      hasValid = true;
      EXPECT_GE(v, 0.0);
      EXPECT_LE(v, 100.0);
    }
  }
  EXPECT_TRUE(hasValid);
}

// The warm-up of the input is not a part of the RSI's own: the RSI of an EMA is
// the RSI of the values that the EMA has.
TEST(RSI, WarmupStartsAtTheFirstValue)
{
  const auto p = prices();
  const auto ema = EMA(5).compute(p);
  const auto result = RSI(4).compute(ema);
  const auto expected = RSI(4).compute(std::span(ema).subspan(4));
  ASSERT_GT(expected.size(), 5u);
  for (size_t i = 0; i < 4; ++i)
  {
    EXPECT_TRUE(std::isnan(result[i])) << i;
  }
  for (size_t i = 0; i < expected.size(); ++i)
  {
    SCOPED_TRACE(i);
    if (i < 4)
    {
      EXPECT_TRUE(std::isnan(expected[i]));
      EXPECT_TRUE(std::isnan(result[i + 4]));
    }
    else
    {
      EXPECT_EQ(result[i + 4], expected[i]);
    }
  }
}

TEST(RSI, NaNInsideWarmupRestartsIt)
{
  const double nan = std::nan("");
  const auto result = RSI(3).compute(std::vector<double>{9, 1, 7, nan, 10, 11, 13, 12, 12});
  for (size_t i = 0; i < 7; ++i)
  {
    EXPECT_TRUE(std::isnan(result[i])) << i;
  }
  // Gains 1 and 2, loss 1.
  EXPECT_DOUBLE_EQ(result[7], 75.0);
  EXPECT_DOUBLE_EQ(result[8], 75.0);
}

TEST(RSI, NaNAfterWarmupHoldsTheLastValue)
{
  const double nan = std::nan("");
  const auto result = RSI(3).compute(std::vector<double>{10, 11, 13, 12, nan, 20, 21});
  EXPECT_DOUBLE_EQ(result[3], 75.0);
  EXPECT_DOUBLE_EQ(result[4], 75.0);
  EXPECT_DOUBLE_EQ(result[5], 75.0);  // No difference yet: the bar before is missing.
  // Gains (3 / 3 * 2 + 1) / 3 = 1, losses 1 / 3 * 2 / 3 = 2 / 9.
  EXPECT_NEAR(result[6], 100.0 - 100.0 / (1.0 + 4.5), 1e-9);
}

TEST(RSI, WithoutAnyValueHasNone)
{
  for (const double v : RSI(3).compute(std::vector<double>(10, std::nan(""))))
  {
    EXPECT_TRUE(std::isnan(v));
  }
  for (const double v : RSI(0).compute(std::vector<double>{1, 2, 3}))
  {
    EXPECT_TRUE(std::isnan(v));
  }
}

// The rolling-sum family (SMA/RMA/Bollinger/VWAP/CCI) used to have no NaN
// handling at all: one bad candle poisoned _period outputs and, worse, the
// underflowed `_period - 1` index on a zero period was a heap-buffer-overflow
// waiting to happen. These five tests are the direct analogs of
// EMA.NaNInputSkipped above, same input, same shape of assertion -- proving
// the rolling-sum family now has the same "poison the window, recover once
// the NaN slides out" contract EMA and RSI already had.

TEST(SMA, NaNInputSkipped)
{
  SMA sma(3);
  std::vector<double> input = {std::nan(""), std::nan(""), 1, 2, 3, 4, 5};
  auto result = sma.compute(input);
  // First 2 NaN in input poison every 3-wide window that overlaps them
  // (indices 0..3); the window [2,3,4] is the first fully clean one.
  EXPECT_TRUE(std::isnan(result[0]));
  EXPECT_TRUE(std::isnan(result[1]));
  EXPECT_TRUE(std::isnan(result[2]));
  EXPECT_TRUE(std::isnan(result[3]));
  EXPECT_FALSE(std::isnan(result[4]));
  EXPECT_NEAR(result[4], 2.0, 1e-10);  // mean(1,2,3)
  EXPECT_NEAR(result[5], 3.0, 1e-10);  // mean(2,3,4)
  EXPECT_NEAR(result[6], 4.0, 1e-10);  // mean(3,4,5)
}

TEST(SMA, NaNInMiddleRecovers)
{
  // A single bad candle mid-series must poison only the windows that overlap
  // it, then recover -- not poison every output for the rest of the series.
  SMA sma(3);
  std::vector<double> input = {1, 2, 3, 4, std::nan(""), 6, 7, 8, 9, 10};
  auto result = sma.compute(input);
  EXPECT_FALSE(std::isnan(result[3]));  // window [1,2,3] is clean
  EXPECT_TRUE(std::isnan(result[4]));   // window [2,3,nan]
  EXPECT_TRUE(std::isnan(result[5]));   // window [3,nan,6]
  EXPECT_TRUE(std::isnan(result[6]));   // window [nan,6,7]
  EXPECT_FALSE(std::isnan(result[7]));  // window [6,7,8] is clean again
  EXPECT_NEAR(result[7], 7.0, 1e-10);
  EXPECT_NEAR(result[9], 9.0, 1e-10);  // window [8,9,10]
}

static void expectSmaStreamMatches(const std::vector<double>& input, const std::vector<double>& batch)
{
  SMA stream(3);
  for (size_t i = 0; i < input.size(); ++i)
  {
    stream.update(input[i]);
    if (std::isnan(batch[i]))
    {
      EXPECT_TRUE(std::isnan(stream.value()));
    }
    else
    {
      EXPECT_SAME_VALUE(stream.value(), batch[i]);
    }
  }
}

// An input leaves nothing behind once it is out of the window, however large it
// was. Every mean is that of a series without it.
TEST(SMA, HugeValueLeavesNoTrace)
{
  for (size_t period : {1u, 2u, 3u, 7u, 20u})
  {
    SCOPED_TRACE(period);
    std::vector<double> clean;
    for (int i = 0; i < 70; ++i)
    {
      clean.push_back(0.1 * (1 + i % 3));
    }
    const SMA sma(period);
    const auto expected = sma.compute(clean);
    for (size_t at : {size_t{0}, period - 1, period, size_t{25}})
    {
      SCOPED_TRACE(at);
      auto input = clean;
      input[at] = 1e15;
      const auto result = sma.compute(input);
      for (size_t i = at + period; i < input.size(); ++i)
      {
        EXPECT_EQ(result[i], expected[i]) << i;
      }
    }
  }
}

TEST(SMA, WindowOfZerosIsZero)
{
  // A volume that stops: 0, and not what is left of the sum.
  const auto result = SMA(3).compute(std::vector<double>{0.1, 0.7, 1234.3, 0.2, 0, 0, 0, 0});
  EXPECT_EQ(result[6], 0.0);
  EXPECT_EQ(result[7], 0.0);
}

TEST(Bollinger, HugeValueLeavesNoTrace)
{
  std::vector<double> clean;
  for (int i = 0; i < 30; ++i)
  {
    clean.push_back(0.1 * (1 + i % 3));
  }
  auto input = clean;
  input[6] = 1e15;
  const Bollinger bollinger(5, 2.0);
  const auto expected = bollinger.compute(clean);
  const auto bands = bollinger.compute(input);
  for (size_t i = 11; i < input.size(); ++i)
  {
    EXPECT_EQ(bands.middle[i], expected.middle[i]) << i;
    EXPECT_EQ(bands.upper[i], expected.upper[i]) << i;
    EXPECT_EQ(bands.lower[i], expected.lower[i]) << i;
  }
}

// An infinite value is treated as missing, like NaN: windows that hold it give
// NaN, and the average comes back once it slides out.
TEST(SMA, InfinityInMiddleRecovers)
{
  SMA sma(3);
  std::vector<double> input = {1, 2, 4, std::numeric_limits<double>::infinity(), 3, 7, 5, 9, 6};
  auto result = sma.compute(input);
  EXPECT_FALSE(std::isnan(result[2]));
  EXPECT_TRUE(std::isnan(result[3]));
  EXPECT_TRUE(std::isnan(result[4]));
  EXPECT_TRUE(std::isnan(result[5]));
  EXPECT_FALSE(std::isnan(result[6]));
  EXPECT_NEAR(result[6], 5.0, 1e-10);
  EXPECT_NEAR(result[7], 7.0, 1e-10);

  expectSmaStreamMatches(input, result);
}

TEST(SMA, NegativeInfinityInMiddleRecovers)
{
  SMA sma(3);
  std::vector<double> input = {1, 2, 4, -std::numeric_limits<double>::infinity(), 3, 7, 5, 9, 6};
  auto result = sma.compute(input);
  EXPECT_FALSE(std::isnan(result[2]));
  EXPECT_TRUE(std::isnan(result[3]));
  EXPECT_TRUE(std::isnan(result[4]));
  EXPECT_TRUE(std::isnan(result[5]));
  EXPECT_FALSE(std::isnan(result[6]));
  EXPECT_NEAR(result[6], 5.0, 1e-10);
  EXPECT_NEAR(result[7], 7.0, 1e-10);

  expectSmaStreamMatches(input, result);
}

TEST(SMA, OppositeInfinitiesInWindowRecovers)
{
  SMA sma(3);
  std::vector<double> input = {1, 2, 4, std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity(), 3, 7, 5, 9, 6};
  auto result = sma.compute(input);
  EXPECT_FALSE(std::isnan(result[2]));
  EXPECT_TRUE(std::isnan(result[3]));
  EXPECT_TRUE(std::isnan(result[4]));
  EXPECT_TRUE(std::isnan(result[5]));
  EXPECT_TRUE(std::isnan(result[6]));
  EXPECT_NEAR(result[7], 5.0, 1e-10);
  EXPECT_NEAR(result[8], 7.0, 1e-10);

  expectSmaStreamMatches(input, result);
}

TEST(SMA, InfinityAtStartRecovers)
{
  SMA sma(3);
  std::vector<double> input = {std::numeric_limits<double>::infinity(), 3, 7, 5, 9, 6};
  auto result = sma.compute(input);
  EXPECT_TRUE(std::isnan(result[0]));
  EXPECT_TRUE(std::isnan(result[1]));
  EXPECT_TRUE(std::isnan(result[2]));
  EXPECT_FALSE(std::isnan(result[3]));
  EXPECT_NEAR(result[3], 5.0, 1e-10);
  EXPECT_NEAR(result[4], 7.0, 1e-10);

  expectSmaStreamMatches(input, result);
}

TEST(SMA, ZeroPeriodIsSafeNotOutOfBounds)
{
  // period=0 has no well-defined window. Before the fix, `_period - 1`
  // underflowed to SIZE_MAX and wrote out of bounds (confirmed by ASan); it
  // must now behave like "insufficient data" instead: never NaN, never a
  // crash, no assumption about output size beyond what compute() promises.
  SMA sma(0);
  std::vector<double> input = {1, 2, 3, 4, 5};
  auto result = sma.compute(input);
  ASSERT_EQ(result.size(), input.size());
  for (double v : result)
  {
    EXPECT_TRUE(std::isnan(v));
  }
}

TEST(RMA, NaNInputSkipped)
{
  RMA rma(3);
  std::vector<double> input = {std::nan(""), std::nan(""), 1, 2, 3, 4, 5};
  auto result = rma.compute(input);
  EXPECT_TRUE(std::isnan(result[0]));
  EXPECT_TRUE(std::isnan(result[1]));
  EXPECT_TRUE(std::isnan(result[2]));
  EXPECT_TRUE(std::isnan(result[3]));
  EXPECT_FALSE(std::isnan(result[4]));
  EXPECT_NEAR(result[4], 2.0, 1e-10);  // seeded as SMA(1,2,3)
  EXPECT_FALSE(std::isnan(result[5]));
  EXPECT_FALSE(std::isnan(result[6]));
}

TEST(RMA, ZeroPeriodIsSafeNotOutOfBounds)
{
  RMA rma(0);
  std::vector<double> input = {1, 2, 3, 4, 5};
  auto result = rma.compute(input);
  ASSERT_EQ(result.size(), input.size());
  for (double v : result)
  {
    EXPECT_TRUE(std::isnan(v));
  }
}

TEST(Bollinger, NaNInputSkipped)
{
  Bollinger bb(3, 2.0);
  std::vector<double> input = {std::nan(""), std::nan(""), 1, 2, 3, 4, 5};
  auto result = bb.compute(input);
  EXPECT_TRUE(std::isnan(result.middle[3]));
  EXPECT_TRUE(std::isnan(result.upper[3]));
  EXPECT_TRUE(std::isnan(result.lower[3]));
  ASSERT_FALSE(std::isnan(result.middle[4]));
  ASSERT_FALSE(std::isnan(result.upper[4]));
  ASSERT_FALSE(std::isnan(result.lower[4]));
  EXPECT_NEAR(result.middle[4], 2.0, 1e-10);
  EXPECT_GT(result.upper[4], result.middle[4]);
  EXPECT_LT(result.lower[4], result.middle[4]);
  EXPECT_FALSE(std::isnan(result.middle[6]));
}

// The bands are NaN in [firstNan, recovered) and correct from `recovered` on.
static void expectBollingerRecovers(const std::vector<double>& input, size_t firstNan, size_t recovered)
{
  const auto batch = Bollinger(3, 2.0).compute(input);
  for (size_t i = firstNan; i < recovered; ++i)
  {
    EXPECT_TRUE(std::isnan(batch.upper[i]));
    EXPECT_TRUE(std::isnan(batch.middle[i]));
    EXPECT_TRUE(std::isnan(batch.lower[i]));
  }

  const double width = 2.0 * std::sqrt(8.0 / 3.0);
  EXPECT_NEAR(batch.upper[recovered], 5.0 + width, 1e-10);
  EXPECT_NEAR(batch.middle[recovered], 5.0, 1e-10);
  EXPECT_NEAR(batch.lower[recovered], 5.0 - width, 1e-10);
  EXPECT_NEAR(batch.upper[recovered + 1], 7.0 + width, 1e-10);
  EXPECT_NEAR(batch.middle[recovered + 1], 7.0, 1e-10);
  EXPECT_NEAR(batch.lower[recovered + 1], 7.0 - width, 1e-10);

  Bollinger stream(3, 2.0);
  for (size_t i = 0; i < input.size(); ++i)
  {
    stream.update(input[i]);
    if (std::isnan(batch.middle[i]))
    {
      EXPECT_TRUE(std::isnan(stream.upperValue()));
      EXPECT_TRUE(std::isnan(stream.middleValue()));
      EXPECT_TRUE(std::isnan(stream.lowerValue()));
    }
    else
    {
      EXPECT_SAME_VALUE(stream.upperValue(), batch.upper[i]);
      EXPECT_SAME_VALUE(stream.middleValue(), batch.middle[i]);
      EXPECT_SAME_VALUE(stream.lowerValue(), batch.lower[i]);
    }
  }
}

TEST(Bollinger, InfinityInMiddleRecovers)
{
  const double inf = std::numeric_limits<double>::infinity();
  expectBollingerRecovers({1, 2, 4, inf, 3, 7, 5, 9, 6}, 3, 6);
}

TEST(Bollinger, NegativeInfinityInMiddleRecovers)
{
  const double inf = std::numeric_limits<double>::infinity();
  expectBollingerRecovers({1, 2, 4, -inf, 3, 7, 5, 9, 6}, 3, 6);
}

TEST(Bollinger, OppositeInfinitiesInWindowRecovers)
{
  const double inf = std::numeric_limits<double>::infinity();
  expectBollingerRecovers({1, 2, 4, inf, -inf, 3, 7, 5, 9, 6}, 3, 7);
}

TEST(Bollinger, InfinityAtStartRecovers)
{
  const double inf = std::numeric_limits<double>::infinity();
  expectBollingerRecovers({inf, 3, 7, 5, 9, 6}, 0, 3);
}

TEST(Bollinger, ZeroPeriodIsSafeNotOutOfBounds)
{
  Bollinger bb(0, 2.0);
  std::vector<double> input = {1, 2, 3, 4, 5};
  auto result = bb.compute(input);
  ASSERT_EQ(result.middle.size(), input.size());
  for (double v : result.middle)
  {
    EXPECT_TRUE(std::isnan(v));
  }
}

TEST(VWAP, NaNInputSkipped)
{
  VWAP vwap(3);
  std::vector<double> close = {std::nan(""), std::nan(""), 10, 20, 30, 40, 50};
  std::vector<double> volume = {1, 1, 1, 1, 1, 1, 1};
  auto result = vwap.compute(close, volume);
  EXPECT_TRUE(std::isnan(result[2]));
  EXPECT_TRUE(std::isnan(result[3]));
  ASSERT_FALSE(std::isnan(result[4]));
  EXPECT_NEAR(result[4], 20.0, 1e-10);  // vwap(10,20,30) equal volumes
  EXPECT_NEAR(result[5], 30.0, 1e-10);
  EXPECT_NEAR(result[6], 40.0, 1e-10);
}

TEST(VWAP, WindowWithoutVolumeReturnsLastClose)
{
  VWAP vwap(3);
  std::vector<double> close = {100.1, 100.2, 100.3, 100.1, 100.2, 100.3};
  std::vector<double> volume = {0.1, 0.2, 0.3, 0.0, 0.0, 0.0};
  auto result = vwap.compute(close, volume);
  ASSERT_EQ(result.size(), close.size());
  EXPECT_DOUBLE_EQ(result[5], 100.3);
}

TEST(VWAP, StaysInsideTheCloseRangeOfTheWindow)
{
  std::mt19937 rng(20261226);
  std::uniform_real_distribution<double> price(90.0, 110.0);
  std::uniform_real_distribution<double> exponent(-8.0, 8.0);
  std::bernoulli_distribution traded(0.2);

  std::vector<double> close(5000);
  std::vector<double> volume(close.size());
  for (size_t i = 0; i < close.size(); ++i)
  {
    close[i] = price(rng);
    volume[i] = traded(rng) ? std::pow(10.0, exponent(rng)) : 0.0;
  }

  for (size_t window : {1, 2, 5, 20})
  {
    auto result = VWAP(window).compute(close, volume);
    for (size_t i = window - 1; i < close.size(); ++i)
    {
      const auto first = close.begin() + static_cast<std::ptrdiff_t>(i + 1 - window);
      const auto [low, high] = std::minmax_element(first, first + static_cast<std::ptrdiff_t>(window));
      EXPECT_GE(result[i], *low - 1e-9) << "window " << window << ", bar " << i;
      EXPECT_LE(result[i], *high + 1e-9) << "window " << window << ", bar " << i;
    }
  }
}

TEST(VWAP, ZeroWindowIsSafeNotOutOfBounds)
{
  VWAP vwap(0);
  std::vector<double> close = {1, 2, 3, 4, 5};
  std::vector<double> volume = {1, 1, 1, 1, 1};
  auto result = vwap.compute(close, volume);
  ASSERT_EQ(result.size(), close.size());
  for (double v : result)
  {
    EXPECT_TRUE(std::isnan(v));
  }
}

TEST(CCI, NaNInputSkipped)
{
  // CCI has always had its own NaN check on the SMA it builds internally
  // (`if (std::isnan(tpSma[i])) continue;`) -- but that check was useless
  // while SMA itself never recovered from a NaN. Once SMA recovers, CCI does
  // too, with no CCI-specific change needed.
  CCI cci(3);
  std::vector<double> hlc = {std::nan(""), std::nan(""), 10, 20, 30, 40, 50};
  auto result = cci.compute(hlc, hlc, hlc);
  EXPECT_TRUE(std::isnan(result[3]));
  ASSERT_FALSE(std::isnan(result[4]));
  EXPECT_FALSE(std::isnan(result[6]));
}

static void expectCciStreamMatches(const std::vector<double>& input, const std::vector<double>& batch)
{
  CCI stream(3);
  for (size_t i = 0; i < input.size(); ++i)
  {
    stream.update(input[i], input[i], input[i]);
    if (std::isnan(batch[i]))
    {
      EXPECT_TRUE(std::isnan(stream.value()));
    }
    else
    {
      EXPECT_SAME_VALUE(stream.value(), batch[i]);
    }
  }
}

TEST(CCI, InfinityInMiddleRecovers)
{
  CCI cci(3);
  std::vector<double> input = {1, 2, 4, std::numeric_limits<double>::infinity(), 3, 7, 5, 9, 6};
  auto result = cci.compute(input, input, input);
  EXPECT_FALSE(std::isnan(result[2]));
  EXPECT_TRUE(std::isnan(result[3]));
  EXPECT_TRUE(std::isnan(result[4]));
  EXPECT_TRUE(std::isnan(result[5]));
  EXPECT_FALSE(std::isnan(result[6]));
  EXPECT_NEAR(result[6], 0.0, 1e-10);
  EXPECT_NEAR(result[7], 100.0, 1e-10);

  expectCciStreamMatches(input, result);
}

TEST(CCI, NegativeInfinityInMiddleRecovers)
{
  CCI cci(3);
  std::vector<double> input = {1, 2, 4, -std::numeric_limits<double>::infinity(), 3, 7, 5, 9, 6};
  auto result = cci.compute(input, input, input);
  EXPECT_FALSE(std::isnan(result[2]));
  EXPECT_TRUE(std::isnan(result[3]));
  EXPECT_TRUE(std::isnan(result[4]));
  EXPECT_TRUE(std::isnan(result[5]));
  EXPECT_FALSE(std::isnan(result[6]));
  EXPECT_NEAR(result[6], 0.0, 1e-10);
  EXPECT_NEAR(result[7], 100.0, 1e-10);

  expectCciStreamMatches(input, result);
}

TEST(CCI, OppositeInfinitiesInWindowRecovers)
{
  CCI cci(3);
  std::vector<double> input = {1, 2, 4, std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity(), 3, 7, 5, 9, 6};
  auto result = cci.compute(input, input, input);
  EXPECT_FALSE(std::isnan(result[2]));
  EXPECT_TRUE(std::isnan(result[3]));
  EXPECT_TRUE(std::isnan(result[4]));
  EXPECT_TRUE(std::isnan(result[5]));
  EXPECT_TRUE(std::isnan(result[6]));
  EXPECT_NEAR(result[7], 0.0, 1e-10);
  EXPECT_NEAR(result[8], 100.0, 1e-10);

  expectCciStreamMatches(input, result);
}

TEST(CCI, InfinityAtStartRecovers)
{
  CCI cci(3);
  std::vector<double> input = {std::numeric_limits<double>::infinity(), 3, 7, 5, 9, 6};
  auto result = cci.compute(input, input, input);
  EXPECT_TRUE(std::isnan(result[0]));
  EXPECT_TRUE(std::isnan(result[1]));
  EXPECT_TRUE(std::isnan(result[2]));
  EXPECT_FALSE(std::isnan(result[3]));
  EXPECT_NEAR(result[3], 0.0, 1e-10);
  EXPECT_NEAR(result[4], 100.0, 1e-10);

  expectCciStreamMatches(input, result);
}

TEST(CCI, ZeroPeriodIsSafeNotOutOfBounds)
{
  CCI cci(0);
  std::vector<double> hlc = {1, 2, 3, 4, 5};
  auto result = cci.compute(hlc, hlc, hlc);
  ASSERT_EQ(result.size(), hlc.size());
  for (double v : result)
  {
    EXPECT_TRUE(std::isnan(v));
  }
}

// The documented composition pattern (indicator_pipeline.h's own doc comment):
// stack one indicator on top of another node's output, where the upstream
// node's warmup prefix is a normal, expected run of NaN. Before the fix this
// lost 100% of the downstream output (60/60 bars in the audit's repro) because
// the rolling-sum family never recovered from the first NaN it ever saw.
TEST(SMA, ComposedOverWarmupPrefixRecovers)
{
  EMA ema(10);
  auto emaOut = ema.compute(prices());  // 20 bars, 9-bar NaN warmup prefix
  SMA sma(5);
  auto smaOut = sma.compute(emaOut);
  ASSERT_EQ(smaOut.size(), 20u);
  // sma's 5-wide window first fully clears the EMA's NaN prefix (length 9,
  // valid from index 9) at index 9 + 5 - 1 = 13.
  for (size_t i = 0; i < 13; ++i)
  {
    EXPECT_TRUE(std::isnan(smaOut[i])) << "index " << i;
  }
  for (size_t i = 13; i < 20; ++i)
  {
    EXPECT_FALSE(std::isnan(smaOut[i])) << "index " << i;
  }
}

TEST(BarFields, ExtractClose)
{
  std::vector<Bar> bars(5);
  for (size_t i = 0; i < 5; ++i)
  {
    bars[i].close = Price::fromDouble(100.0 + i);
  }
  auto closes = indicator::close(std::span<const Bar>(bars));
  ASSERT_EQ(closes.size(), 5u);
  for (size_t i = 0; i < 5; ++i)
  {
    EXPECT_DOUBLE_EQ(closes[i], 100.0 + i);
  }
}

TEST(BarFields, InPlaceExtract)
{
  std::vector<Bar> bars(3);
  bars[0].high = Price::fromDouble(10.0);
  bars[1].high = Price::fromDouble(20.0);
  bars[2].high = Price::fromDouble(30.0);
  std::vector<double> buf(3);
  indicator::high(std::span<const Bar>(bars), buf);
  EXPECT_DOUBLE_EQ(buf[0], 10.0);
  EXPECT_DOUBLE_EQ(buf[1], 20.0);
  EXPECT_DOUBLE_EQ(buf[2], 30.0);
}

// Slope

TEST(Slope, Basic)
{
  Slope slope(1);
  std::vector<double> input = {10, 12, 11, 15, 13};
  auto result = slope.compute(input);
  EXPECT_TRUE(std::isnan(result[0]));
  EXPECT_NEAR(result[1], 2.0, 1e-10);
  EXPECT_NEAR(result[2], -1.0, 1e-10);
  EXPECT_NEAR(result[3], 4.0, 1e-10);
  EXPECT_NEAR(result[4], -2.0, 1e-10);
}

TEST(Slope, LongerPeriod)
{
  Slope slope(3);
  std::vector<double> input = {10, 12, 11, 15, 13};
  auto result = slope.compute(input);
  EXPECT_TRUE(std::isnan(result[0]));
  EXPECT_TRUE(std::isnan(result[1]));
  EXPECT_TRUE(std::isnan(result[2]));
  EXPECT_NEAR(result[3], (15 - 10) / 3.0, 1e-10);
  EXPECT_NEAR(result[4], (13 - 12) / 3.0, 1e-10);
}

// KAMA

TEST(KAMA, SmaSeed)
{
  KAMA kama(10);
  auto p = prices();
  auto result = kama.compute(p);
  ASSERT_EQ(result.size(), p.size());
  // TA-Lib: KAMA first valid at period (10), seeded from close[period-1]
  for (int i = 0; i < 10; ++i)
  {
    EXPECT_TRUE(std::isnan(result[i]));
  }
  EXPECT_FALSE(std::isnan(result[10]));
  for (size_t i = 10; i < p.size(); ++i)
  {
    EXPECT_FALSE(std::isnan(result[i]));
  }
}

// ADX

TEST(ADX, ThreeOutputs)
{
  std::vector<double> h = {48.70, 48.72, 48.90, 48.87, 48.82, 49.05, 49.20, 49.35, 49.92, 50.19,
                           50.12, 49.66, 49.88, 50.19, 50.36, 50.57, 50.65, 50.43, 49.63, 50.33};
  std::vector<double> l = {47.79, 48.14, 48.39, 48.37, 48.24, 48.64, 48.94, 48.86, 49.50, 49.87,
                           49.20, 48.90, 49.43, 49.73, 49.26, 50.09, 50.30, 49.21, 48.98, 49.61};
  std::vector<double> c = {48.16, 48.61, 48.75, 48.63, 48.74, 49.03, 49.07, 49.32, 49.91, 50.13,
                           49.53, 49.50, 49.75, 50.03, 49.99, 50.23, 50.33, 49.24, 49.00, 50.29};

  // ADX(14) needs 2*14+1 = 29 bars minimum. We have 20 -- not enough for ADX.
  // Use a larger dataset.
  std::vector<double> h2, l2, c2;
  for (int rep = 0; rep < 3; ++rep)
  {
    h2.insert(h2.end(), h.begin(), h.end());
    l2.insert(l2.end(), l.begin(), l.end());
    c2.insert(c2.end(), c.begin(), c.end());
  }

  ADX adx(14);
  auto result = adx.compute(h2, l2, c2);
  ASSERT_EQ(result.adx.size(), 60u);
  ASSERT_EQ(result.plus_di.size(), 60u);

  // First valid ADX at index 2*14-1 = 27
  for (size_t i = 0; i < 27; ++i)
  {
    EXPECT_TRUE(std::isnan(result.adx[i]));
  }
  EXPECT_FALSE(std::isnan(result.adx[27]));
  EXPECT_GE(result.adx[27], 0.0);
}

// adx.h claims exact TA-Lib parity. TA-Lib's lookback is `period` bars for
// PLUS_DI/MINUS_DI and `2*period - 1` for ADX, so on n == 2*period bars it
// already has one full ADX value (at index 2*period-1) and `period` DI values
// (from index `period`). The old guard (`n < 2*period + 1`) demanded one bar
// more than that and returned nothing at all on exactly n == 2*period.
TEST(ADX, MatchesTaLibLookbackOnMinimalBarCount)
{
  std::vector<double> h = {48.70, 48.72, 48.90, 48.87, 48.82, 49.05, 49.20, 49.35, 49.92, 50.19};
  std::vector<double> l = {47.79, 48.14, 48.39, 48.37, 48.24, 48.64, 48.94, 48.86, 49.50, 49.87};
  std::vector<double> c = {48.16, 48.61, 48.75, 48.63, 48.74, 49.03, 49.07, 49.32, 49.91, 50.13};
  const size_t period = 5;
  ASSERT_EQ(h.size(), 2 * period);  // exactly the minimal TA-Lib bar count

  ADX adx(period);
  auto result = adx.compute(h, l, c);
  ASSERT_EQ(result.adx.size(), 2 * period);

  for (size_t i = 0; i < period; ++i)
  {
    EXPECT_TRUE(std::isnan(result.plus_di[i])) << "index " << i;
    EXPECT_TRUE(std::isnan(result.minus_di[i])) << "index " << i;
  }
  for (size_t i = period; i < 2 * period; ++i)
  {
    EXPECT_FALSE(std::isnan(result.plus_di[i])) << "index " << i;
    EXPECT_FALSE(std::isnan(result.minus_di[i])) << "index " << i;
  }
  for (size_t i = 0; i + 1 < 2 * period - 1; ++i)
  {
    EXPECT_TRUE(std::isnan(result.adx[i])) << "index " << i;
  }
  EXPECT_FALSE(std::isnan(result.adx[2 * period - 1]));
}

// A perfectly flat instrument has zero true range: TA-Lib writes 0 for
// +DI/-DI/ADX there, not NaN (adx.h's comment claims exact TA-Lib parity, so
// this boundary has to match too, not just the happy path with real movement).
TEST(ADX, FlatTrueRangeWritesZeroNotNaN)
{
  std::vector<double> flat(20, 100.0);
  ADX adx(5);
  auto result = adx.compute(flat, flat, flat);
  for (size_t i = 5; i < 10; ++i)
  {
    EXPECT_NEAR(result.plus_di[i], 0.0, 1e-12) << "index " << i;
    EXPECT_NEAR(result.minus_di[i], 0.0, 1e-12) << "index " << i;
  }
  ASSERT_FALSE(std::isnan(result.adx[9]));
  EXPECT_NEAR(result.adx[9], 0.0, 1e-12);
}

// CHOP

TEST(CHOP, Range)
{
  std::vector<double> h = {48.70, 48.72, 48.90, 48.87, 48.82, 49.05, 49.20, 49.35, 49.92, 50.19,
                           50.12, 49.66, 49.88, 50.19, 50.36, 50.57, 50.65, 50.43, 49.63, 50.33};
  std::vector<double> l = {47.79, 48.14, 48.39, 48.37, 48.24, 48.64, 48.94, 48.86, 49.50, 49.87,
                           49.20, 48.90, 49.43, 49.73, 49.26, 50.09, 50.30, 49.21, 48.98, 49.61};
  std::vector<double> c = {48.16, 48.61, 48.75, 48.63, 48.74, 49.03, 49.07, 49.32, 49.91, 50.13,
                           49.53, 49.50, 49.75, 50.03, 49.99, 50.23, 50.33, 49.24, 49.00, 50.29};

  CHOP chop(14);
  auto result = chop.compute(h, l, c);
  ASSERT_EQ(result.size(), 20u);

  for (size_t i = 0; i < result.size(); ++i)
  {
    if (!std::isnan(result[i]))
    {
      // CHOP should be between 0 and 100
      EXPECT_GE(result[i], 0.0);
      EXPECT_LE(result[i], 100.0);
    }
  }
}

// The choppiness index written out the long way, as an oracle for the kernel.
// A bar's term is its true range against the previous close; the first bar
// has none (NaN), a bar whose true range is NaN repeats the previous term,
// and once a term is NaN every later one is (Wilder's ATR(1) recursion, which
// is what the term has always been computed with). A window with a NaN term,
// or a NaN oldest high or low, or no range, is NaN.
static std::vector<double> referenceChop(const std::vector<double>& h, const std::vector<double>& l,
                                         const std::vector<double>& c, size_t period)
{
  const size_t n = h.size();
  const double nan = std::nan("");
  std::vector<double> term(n, nan);
  for (size_t i = 1; i < n; ++i)
  {
    double tr = nan;
    if (!std::isnan(h[i]) && !std::isnan(l[i]) && !std::isnan(c[i - 1]))
    {
      tr = std::max({h[i] - l[i], std::abs(h[i] - c[i - 1]), std::abs(l[i] - c[i - 1])});
    }
    if (i == 1)
    {
      term[i] = tr;
    }
    else if (std::isnan(tr))
    {
      term[i] = term[i - 1];
    }
    else
    {
      term[i] = std::isnan(term[i - 1]) ? nan : tr;
    }
  }
  std::vector<double> out(n, nan);
  if (period == 0)
  {
    return out;
  }
  for (size_t i = period - 1; i < n; ++i)
  {
    const size_t first = i + 1 - period;
    double sum = 0.0;
    bool complete = true;
    for (size_t j = first; j <= i; ++j)
    {
      if (std::isnan(term[j]))
      {
        complete = false;
        break;
      }
      sum += term[j];
    }
    if (!complete)
    {
      continue;
    }
    double highest = h[first];
    double lowest = l[first];
    for (size_t j = first + 1; j <= i; ++j)
    {
      highest = h[j] > highest ? h[j] : highest;
      lowest = l[j] < lowest ? l[j] : lowest;
    }
    const double range = highest - lowest;
    if (range > 0 && sum > 0)
    {
      out[i] = 100.0 * std::log10(sum / range) / std::log10(static_cast<double>(period));
    }
  }
  return out;
}

static uint64_t chopBits(double v)
{
  uint64_t b = 0;
  std::memcpy(&b, &v, sizeof b);
  return b;
}

TEST(CHOP, MatchesTheLongFormBitForBit)
{
  std::mt19937 rng(20261112);
  std::normal_distribution<double> walk(0.0, 1.0);
  std::uniform_real_distribution<double> spread(0.0, 2.0);
  std::uniform_real_distribution<double> unit(0.0, 1.0);
  const size_t n = 3000;
  std::vector<double> h(n), l(n), c(n);
  double px = 100.0;
  for (size_t i = 0; i < n; ++i)
  {
    const double open = px;
    px += unit(rng) < 0.2 ? 0.0 : walk(rng);
    c[i] = px;
    h[i] = std::max(open, px) + (unit(rng) < 0.2 ? 0.0 : spread(rng));
    l[i] = std::min(open, px) - (unit(rng) < 0.2 ? 0.0 : spread(rng));
  }
  const double nan = std::nan("");
  for (size_t i : {200u, 201u, 202u, 900u, 1700u})
  {
    c[i] = nan;
  }
  for (size_t i : {450u, 1300u})
  {
    h[i] = nan;
  }
  for (size_t i : {700u, 2100u})
  {
    l[i] = nan;
  }

  for (size_t period : {0u, 1u, 2u, 3u, 14u, 50u})
  {
    const auto want = referenceChop(h, l, c, period);
    const auto got = CHOP(period).compute(h, l, c);
    CHOP stream(period);
    size_t finite = 0;
    for (size_t i = 0; i < n; ++i)
    {
      stream.update(h[i], l[i], c[i]);
      ASSERT_EQ(chopBits(got[i]), chopBits(want[i]))
          << "period " << period << " bar " << i << ": " << got[i] << " vs " << want[i];
      ASSERT_EQ(chopBits(stream.value()), chopBits(want[i])) << "period " << period << " bar " << i;
      finite += std::isfinite(want[i]) ? 1 : 0;
    }
    if (period >= 2)
    {
      EXPECT_GT(finite, n / 2) << "period " << period;
    }
  }

  // The first bar has no previous close, so a window that includes it is
  // never complete: the first value is at index `period`.
  const auto out = CHOP(14).compute(h, l, c);
  EXPECT_TRUE(std::isnan(out[13]));
  EXPECT_TRUE(std::isfinite(out[14]));
}

TEST(CHOP, StreamingResetStartsOver)
{
  std::vector<double> h = {10, 11, 12, 11, 13, 12, 14};
  std::vector<double> l = {9, 9.5, 10, 10, 11, 10.5, 12};
  std::vector<double> c = {9.5, 10.5, 11, 10.5, 12.5, 11, 13};
  CHOP s(3);
  for (size_t i = 0; i < h.size(); ++i)
  {
    s.update(h[i], l[i], c[i]);
  }
  const double last = s.value();
  ASSERT_TRUE(s.ready());
  s.reset();
  EXPECT_EQ(s.count(), 0u);
  EXPECT_FALSE(s.ready());
  for (size_t i = 0; i < h.size(); ++i)
  {
    s.update(h[i], l[i], c[i]);
  }
  EXPECT_EQ(chopBits(s.value()), chopBits(last));
  EXPECT_EQ(s.count(), h.size());
}

// OBV

TEST(OBV, CumulativeVolume)
{
  std::vector<double> close = {10, 11, 10.5, 12, 11.5};
  std::vector<double> vol = {100, 200, 150, 300, 250};

  OBV obv;
  auto result = obv.compute(close, vol);
  ASSERT_EQ(result.size(), 5u);
  // TA-Lib: OBV[0] = volume[0]
  EXPECT_DOUBLE_EQ(result[0], 100.0);        // volume[0]
  EXPECT_DOUBLE_EQ(result[1], 100.0 + 200);  // up: +200
  EXPECT_DOUBLE_EQ(result[2], 300.0 - 150);  // down: -150
  EXPECT_DOUBLE_EQ(result[3], 150.0 + 300);  // up: +300
  EXPECT_DOUBLE_EQ(result[4], 450.0 - 250);  // down: -250
}

TEST(OBV, EmptyInput)
{
  OBV obv;
  auto result = obv.compute(std::span<const double>{}, std::span<const double>{});
  EXPECT_TRUE(result.empty());
}

// One bar without a volume does not end the series.
TEST(OBV, MissingVolumeAddsNothing)
{
  const double nan = std::nan("");
  const std::vector<double> close = {10, 11, 12, 11, 12};
  EXPECT_EQ(OBV().compute(close, std::vector<double>{100, 200, nan, 50, 30}),
            (std::vector<double>{100, 300, 300, 250, 280}));
  EXPECT_EQ(OBV().compute(close, std::vector<double>{nan, 200, 10, 50, 30}),
            (std::vector<double>{0, 200, 210, 160, 190}));
}

// Bollinger

TEST(Bollinger, ThreeBands)
{
  Bollinger bb(5, 2.0);
  auto p = prices();
  auto result = bb.compute(p);
  ASSERT_EQ(result.upper.size(), p.size());
  ASSERT_EQ(result.middle.size(), p.size());
  ASSERT_EQ(result.lower.size(), p.size());

  for (size_t i = 4; i < p.size(); ++i)
  {
    EXPECT_FALSE(std::isnan(result.middle[i]));
    EXPECT_FALSE(std::isnan(result.upper[i]));
    EXPECT_FALSE(std::isnan(result.lower[i]));
    EXPECT_GT(result.upper[i], result.middle[i]);
    EXPECT_LT(result.lower[i], result.middle[i]);
  }
}

TEST(Bollinger, MiddleIsSma)
{
  Bollinger bb(5, 2.0);
  SMA sma(5);
  auto p = prices();
  auto bbResult = bb.compute(p);
  auto smaResult = sma.compute(p);

  for (size_t i = 0; i < p.size(); ++i)
  {
    if (!std::isnan(bbResult.middle[i]))
    {
      EXPECT_NEAR(bbResult.middle[i], smaResult[i], 1e-10);
    }
  }
}

TEST(RMA, WilderSmoothing)
{
  RMA rma(5);
  auto p = prices();
  auto result = rma.compute(p);
  ASSERT_EQ(result.size(), p.size());
  for (int i = 0; i < 4; ++i)
  {
    EXPECT_TRUE(std::isnan(result[i]));
  }
  EXPECT_FALSE(std::isnan(result[4]));
  double sum = 0;
  for (int i = 0; i < 5; ++i)
  {
    sum += p[i];
  }
  EXPECT_NEAR(result[4], sum / 5.0, 1e-10);
}

TEST(DEMA, HasOutput)
{
  DEMA dema(5);
  auto result = dema.compute(prices());
  ASSERT_EQ(result.size(), 20u);
  bool found = false;
  for (auto v : result)
  {
    if (!std::isnan(v))
    {
      found = true;
    }
  }
  EXPECT_TRUE(found);
}

TEST(TEMA, HasOutput)
{
  TEMA tema(5);
  auto result = tema.compute(prices());
  ASSERT_EQ(result.size(), 20u);
  bool found = false;
  for (auto v : result)
  {
    if (!std::isnan(v))
    {
      found = true;
    }
  }
  EXPECT_TRUE(found);
}

TEST(WMA, WeighsTheNewestMost)
{
  const std::vector<double> x = {1, 2, 4, 8, 16, 32, 64};
  const auto out = WMA(3).compute(x);
  ASSERT_EQ(out.size(), x.size());
  EXPECT_TRUE(std::isnan(out[0]));
  EXPECT_TRUE(std::isnan(out[1]));
  for (size_t i = 2; i < x.size(); ++i)
  {
    EXPECT_DOUBLE_EQ(out[i], (x[i - 2] + 2 * x[i - 1] + 3 * x[i]) / 6);
  }
}

TEST(HMA, MatchesThreeWmas)
{
  const std::vector<double> x = {1, 2, 4, 8, 16, 32, 64};
  const auto out = HMA(4).compute(x);
  const auto half = WMA(2).compute(x);
  const auto full = WMA(4).compute(x);
  ASSERT_EQ(out.size(), x.size());
  for (size_t i = 0; i < 4; ++i)
  {
    EXPECT_TRUE(std::isnan(out[i]));
  }
  for (size_t i = 4; i < x.size(); ++i)
  {
    const double before = 2 * half[i - 1] - full[i - 1];
    const double now = 2 * half[i] - full[i];
    EXPECT_DOUBLE_EQ(out[i], (before + 2 * now) / 3);
  }
}

TEST(WMA, PeriodsWithoutAWindowGiveNaN)
{
  const std::vector<double> x = {1, 2, 3};
  for (const auto& out : {WMA(0).compute(x), HMA(0).compute(x), HMA(1).compute(x)})
  {
    ASSERT_EQ(out.size(), x.size());
    for (double v : out)
    {
      EXPECT_TRUE(std::isnan(v));
    }
  }
}

TEST(Stochastic, KAndD)
{
  std::vector<double> h = {48.70, 48.72, 48.90, 48.87, 48.82, 49.05, 49.20, 49.35, 49.92, 50.19,
                           50.12, 49.66, 49.88, 50.19, 50.36, 50.57, 50.65, 50.43, 49.63, 50.33};
  std::vector<double> l = {47.79, 48.14, 48.39, 48.37, 48.24, 48.64, 48.94, 48.86, 49.50, 49.87,
                           49.20, 48.90, 49.43, 49.73, 49.26, 50.09, 50.30, 49.21, 48.98, 49.61};
  std::vector<double> c = {48.16, 48.61, 48.75, 48.63, 48.74, 49.03, 49.07, 49.32, 49.91, 50.13,
                           49.53, 49.50, 49.75, 50.03, 49.99, 50.23, 50.33, 49.24, 49.00, 50.29};
  Stochastic stoch(5, 3);
  auto result = stoch.compute(h, l, c);
  ASSERT_EQ(result.k.size(), 20u);
  for (size_t i = 6; i < 20; ++i)
  {
    EXPECT_FALSE(std::isnan(result.k[i]));
    EXPECT_GE(result.k[i], 0.0);
    EXPECT_LE(result.k[i], 100.0);
  }
}

TEST(CCI, Range)
{
  std::vector<double> h = {48.70, 48.72, 48.90, 48.87, 48.82, 49.05, 49.20, 49.35, 49.92, 50.19,
                           50.12, 49.66, 49.88, 50.19, 50.36, 50.57, 50.65, 50.43, 49.63, 50.33};
  std::vector<double> l = {47.79, 48.14, 48.39, 48.37, 48.24, 48.64, 48.94, 48.86, 49.50, 49.87,
                           49.20, 48.90, 49.43, 49.73, 49.26, 50.09, 50.30, 49.21, 48.98, 49.61};
  std::vector<double> c = {48.16, 48.61, 48.75, 48.63, 48.74, 49.03, 49.07, 49.32, 49.91, 50.13,
                           49.53, 49.50, 49.75, 50.03, 49.99, 50.23, 50.33, 49.24, 49.00, 50.29};
  CCI cci(14);
  auto result = cci.compute(h, l, c);
  ASSERT_EQ(result.size(), 20u);
  for (size_t i = 13; i < 20; ++i)
  {
    EXPECT_FALSE(std::isnan(result[i]));
  }
}

TEST(VWAP, Rolling)
{
  std::vector<double> close = {100, 101, 102, 103, 104};
  std::vector<double> volume = {1000, 2000, 1500, 3000, 2500};
  VWAP vwap(3);
  auto result = vwap.compute(close, volume);
  ASSERT_EQ(result.size(), 5u);
  EXPECT_TRUE(std::isnan(result[0]));
  EXPECT_FALSE(std::isnan(result[2]));
  double expected = (100 * 1000.0 + 101 * 2000.0 + 102 * 1500.0) / (1000.0 + 2000.0 + 1500.0);
  EXPECT_NEAR(result[2], expected, 1e-10);
}

TEST(CVD, Cumulative)
{
  std::vector<double> o = {100, 100, 100, 100, 100};
  std::vector<double> h = {102, 102, 102, 102, 102};
  std::vector<double> l = {98, 98, 98, 98, 98};
  std::vector<double> c = {101, 99, 101, 99, 101};
  std::vector<double> v = {100, 100, 100, 100, 100};
  CVD cvd;
  auto result = cvd.compute(o, h, l, c, v);
  ASSERT_EQ(result.size(), 5u);
  EXPECT_GT(result[0], 0);
  EXPECT_LT(result[1], result[0]);
}

TEST(CVD, MissingValueAddsNothing)
{
  const double nan = std::nan("");
  // Every clean bar closes half of its range above its open: +50 of 100.
  const std::vector<std::vector<double>> good = {std::vector<double>(4, 100.0),
                                                 std::vector<double>(4, 102.0),
                                                 std::vector<double>(4, 98.0),
                                                 std::vector<double>(4, 102.0),
                                                 std::vector<double>(4, 100.0)};
  for (size_t series = 0; series < good.size(); ++series)
  {
    SCOPED_TRACE(series);
    auto b = good;
    b[series][1] = nan;
    EXPECT_EQ(CVD().compute(b[0], b[1], b[2], b[3], b[4]),
              (std::vector<double>{50, 50, 100, 150}));
  }
}

TEST(CVD, MissingTakerVolumeAddsNothing)
{
  const double nan = std::nan("");
  EXPECT_EQ(CVD().compute(std::vector<double>{100, nan, 100, 100},
                          std::vector<double>{80, 80, nan, 30}),
            (std::vector<double>{60, 60, 60, 20}));
}

TEST(IndicatorGraph, DependencyResolution)
{
  IndicatorGraph g;
  std::vector<Bar> bars(20);
  for (size_t i = 0; i < 20; ++i)
  {
    bars[i].close = Price::fromDouble(100.0 + i);
    bars[i].high = Price::fromDouble(101.0 + i);
    bars[i].low = Price::fromDouble(99.0 + i);
  }
  g.setBars(0, bars);
  g.addNode("ema5", {}, [](IndicatorGraph& g, SymbolId sym)
            { return EMA(5).compute(g.close(sym)); });
  g.addNode("slope1", {"ema5"}, [](IndicatorGraph& g, SymbolId sym)
            { return Slope(1).compute(*g.get(sym, "ema5")); });
  auto& slope = g.require(0, "slope1");
  ASSERT_EQ(slope.size(), 20u);
  auto* ema = g.get(0, "ema5");
  ASSERT_NE(ema, nullptr);
}

TEST(IndicatorGraph, CircularDependencyThrows)
{
  IndicatorGraph g;
  std::vector<Bar> bars(10);
  for (auto& b : bars)
  {
    b.close = Price::fromDouble(100.0);
  }
  g.setBars(0, bars);
  g.addNode("a", {"b"}, [](IndicatorGraph&, SymbolId)
            { return std::vector<double>{}; });
  g.addNode("b", {"a"}, [](IndicatorGraph&, SymbolId)
            { return std::vector<double>{}; });
  EXPECT_THROW(g.require(0, "a"), lrvx::LrvxError);
}

// A node whose compute function throws once used to poison _computing
// permanently: nothing erased the "in progress" marker on the exception path,
// so every later require() for that node reported a phantom circular
// dependency instead of retrying. Neither invalidate() nor a full reset()
// used to clear it either. A scope guard (RAII) around _computing now erases
// the marker on every exit path, so the node recovers as soon as its compute
// function stops throwing.
TEST(IndicatorGraph, RecoversAfterComputeThrows)
{
  IndicatorGraph g;
  std::vector<Bar> bars(1);
  bars[0].close = Price::fromDouble(100.0);
  g.setBars(0, bars);

  bool shouldThrow = true;
  int calls = 0;
  g.addNode("flaky", {},
            [&](IndicatorGraph&, SymbolId) -> std::vector<double>
            {
              ++calls;
              if (shouldThrow)
              {
                throw std::runtime_error("transient");
              }
              return std::vector<double>{42.0};
            });

  EXPECT_THROW(g.require(0, "flaky"), std::runtime_error);
  EXPECT_EQ(calls, 1);

  // The cause is gone, but nothing has invalidated the cache -- require()
  // must still be able to retry rather than reporting a circular dependency
  // left over from the failed attempt.
  shouldThrow = false;
  auto& result = g.require(0, "flaky");
  ASSERT_EQ(result.size(), 1u);
  EXPECT_DOUBLE_EQ(result[0], 42.0);
  EXPECT_EQ(calls, 2);
}

// Same recovery, exercised through current() (which already swallows the
// exception into NaN by contract) and through the explicit invalidation
// paths, so a caller who invalidates instead of relying on the next
// require() also gets a working node back.
TEST(IndicatorGraph, CurrentRecoversAfterComputeThrowsAndInvalidate)
{
  IndicatorGraph g;
  std::vector<Bar> bars(1);
  bars[0].close = Price::fromDouble(100.0);
  g.setBars(0, bars);

  bool shouldThrow = true;
  g.addNode("flaky", {},
            [&](IndicatorGraph&, SymbolId) -> std::vector<double>
            {
              if (shouldThrow)
              {
                throw std::runtime_error("transient");
              }
              return std::vector<double>{7.0};
            });

  EXPECT_TRUE(std::isnan(g.current(0, "flaky")));

  shouldThrow = false;
  g.invalidateAll();
  EXPECT_DOUBLE_EQ(g.current(0, "flaky"), 7.0);
}

namespace
{
std::string currentError(IndicatorGraph& g, const std::string& name)
{
  try
  {
    g.current(0, name);
    return "none";
  }
  catch (const lrvx::LrvxError& e)
  {
    return e.code();
  }
}

std::vector<double> closeTimes(IndicatorGraph& g, SymbolId sym, double factor)
{
  std::vector<double> out = g.close(sym);
  for (double& v : out)
  {
    v *= factor;
  }
  return out;
}
}  // namespace

TEST(IndicatorGraph, CurrentThrowsForUnknownNamesAndCycles)
{
  IndicatorGraph g;
  auto twice = [](IndicatorGraph& g, SymbolId sym)
  { return closeTimes(g, sym, 2.0); };
  g.addNode("fast", {}, twice);
  g.addNode("typo", {"fast", "fats"}, twice);
  g.addNode("a", {"b"}, twice);
  g.addNode("b", {"a"}, twice);
  g.addNode("self", {"self"}, twice);
  // Two nodes that share a dependency are not a cycle.
  g.addNode("left", {"fast"}, twice);
  g.addNode("both", {"left", "fast"}, twice);

  // The same before the first bar and after it.
  for (int bars = 0; bars < 2; ++bars)
  {
    EXPECT_EQ(currentError(g, "fats"), "E_GRAPH_001");
    EXPECT_EQ(currentError(g, "typo"), "E_GRAPH_001");
    EXPECT_EQ(currentError(g, "a"), "E_GRAPH_002");
    EXPECT_EQ(currentError(g, "self"), "E_GRAPH_002");
    EXPECT_EQ(std::isnan(g.current(0, "both")), bars == 0);

    Bar bar;
    bar.close = Price::fromDouble(3.0);
    g.step(0, bar);
  }
  EXPECT_DOUBLE_EQ(g.current(0, "both"), 6.0);

  g.reset(0);
  EXPECT_TRUE(std::isnan(g.current(0, "both")));
}

TEST(IndicatorGraph, ReplacedNodeDropsCachedResults)
{
  IndicatorGraph g;
  g.addNode("base", {}, [](IndicatorGraph& g, SymbolId sym)
            { return closeTimes(g, sym, 2.0); });
  g.addNode("plus_one", {"base"},
            [](IndicatorGraph& g, SymbolId sym)
            {
              auto out = *g.get(sym, "base");
              for (double& v : out)
              {
                v += 1.0;
              }
              return out;
            });
  Bar bar;
  bar.close = Price::fromDouble(3.0);
  g.step(0, bar);
  g.step(1, bar);
  EXPECT_DOUBLE_EQ(g.current(0, "plus_one"), 7.0);
  EXPECT_DOUBLE_EQ(g.require(1, "plus_one").back(), 7.0);

  g.addNode("base", {}, [](IndicatorGraph& g, SymbolId sym)
            { return closeTimes(g, sym, 10.0); });
  EXPECT_DOUBLE_EQ(g.current(0, "base"), 30.0);
  EXPECT_DOUBLE_EQ(g.current(0, "plus_one"), 31.0);
  EXPECT_DOUBLE_EQ(g.require(1, "plus_one").back(), 31.0);
}

TEST(IndicatorGraph, CacheInvalidation)
{
  IndicatorGraph g;
  std::vector<Bar> bars(10);
  for (size_t i = 0; i < 10; ++i)
  {
    bars[i].close = Price::fromDouble(100.0 + i);
  }
  g.setBars(0, bars);
  g.addNode("ema3", {}, [](IndicatorGraph& g, SymbolId sym)
            { return EMA(3).compute(g.close(sym)); });
  auto& r1 = g.require(0, "ema3");
  double first = r1[9];
  bars[9].close = Price::fromDouble(200.0);
  g.setBars(0, bars);
  auto& r2 = g.require(0, "ema3");
  EXPECT_NE(r2[9], first);
}

// Skewness

TEST(Skewness, BasicComputation)
{
  Skewness skew(5);
  std::vector<double> input = {1, 2, 3, 4, 10};
  auto result = skew.compute(input);
  ASSERT_EQ(result.size(), 5u);
  for (int i = 0; i < 4; ++i)
  {
    EXPECT_TRUE(std::isnan(result[i]));
  }
  EXPECT_FALSE(std::isnan(result[4]));
  EXPECT_GT(result[4], 0.0);
}

TEST(Skewness, SymmetricDistribution)
{
  Skewness skew(5);
  std::vector<double> input = {1, 2, 3, 4, 5};
  auto result = skew.compute(input);
  EXPECT_NEAR(result[4], 0.0, 1e-10);
}

TEST(Skewness, ZeroStd)
{
  Skewness skew(3);
  std::vector<double> input = {5, 5, 5};
  auto result = skew.compute(input);
  EXPECT_TRUE(std::isnan(result[2]));
}

TEST(Skewness, EmptyInput)
{
  Skewness skew(3);
  auto result = skew.compute(std::span<const double>{});
  EXPECT_TRUE(result.empty());
}

TEST(Skewness, WriteToBuffer)
{
  Skewness skew(5);
  auto p = prices();
  std::vector<double> buf(p.size());
  skew.compute(p, buf);
  auto alloced = skew.compute(p);
  for (size_t i = 0; i < p.size(); ++i)
  {
    if (std::isnan(alloced[i]))
    {
      EXPECT_TRUE(std::isnan(buf[i]));
    }
    else
    {
      EXPECT_SAME_VALUE(buf[i], alloced[i]);
    }
  }
}

// Kurtosis

TEST(Kurtosis, BasicComputation)
{
  Kurtosis kurt(5);
  std::vector<double> input = {1, 2, 3, 4, 100};
  auto result = kurt.compute(input);
  ASSERT_EQ(result.size(), 5u);
  for (int i = 0; i < 4; ++i)
  {
    EXPECT_TRUE(std::isnan(result[i]));
  }
  EXPECT_FALSE(std::isnan(result[4]));
  EXPECT_GT(result[4], 0.0);
}

TEST(Kurtosis, ZeroStd)
{
  Kurtosis kurt(4);
  std::vector<double> input = {5, 5, 5, 5};
  auto result = kurt.compute(input);
  EXPECT_TRUE(std::isnan(result[3]));
}

TEST(Kurtosis, EmptyInput)
{
  Kurtosis kurt(4);
  auto result = kurt.compute(std::span<const double>{});
  EXPECT_TRUE(result.empty());
}

TEST(Kurtosis, WriteToBuffer)
{
  Kurtosis kurt(5);
  auto p = prices();
  std::vector<double> buf(p.size());
  kurt.compute(p, buf);
  auto alloced = kurt.compute(p);
  for (size_t i = 0; i < p.size(); ++i)
  {
    if (std::isnan(alloced[i]))
    {
      EXPECT_TRUE(std::isnan(buf[i]));
    }
    else
    {
      EXPECT_SAME_VALUE(buf[i], alloced[i]);
    }
  }
}

// RollingZScore

TEST(RollingZScore, BasicComputation)
{
  RollingZScore zscore(5);
  std::vector<double> input = {10, 10, 10, 10, 10};
  auto result = zscore.compute(input);
  for (int i = 0; i < 4; ++i)
  {
    EXPECT_TRUE(std::isnan(result[i]));
  }
  EXPECT_TRUE(std::isnan(result[4]));
}

TEST(RollingZScore, MeanIsZero)
{
  RollingZScore zscore(3);
  std::vector<double> input = {1, 2, 3, 2, 1};
  auto result = zscore.compute(input);
  EXPECT_FALSE(std::isnan(result[2]));
}

TEST(RollingZScore, EmptyInput)
{
  RollingZScore zscore(3);
  auto result = zscore.compute(std::span<const double>{});
  EXPECT_TRUE(result.empty());
}

TEST(RollingZScore, WriteToBuffer)
{
  RollingZScore zscore(5);
  auto p = prices();
  std::vector<double> buf(p.size());
  zscore.compute(p, buf);
  auto alloced = zscore.compute(p);
  for (size_t i = 0; i < p.size(); ++i)
  {
    if (std::isnan(alloced[i]))
    {
      EXPECT_TRUE(std::isnan(buf[i]));
    }
    else
    {
      EXPECT_SAME_VALUE(buf[i], alloced[i]);
    }
  }
}

// ShannonEntropy

TEST(ShannonEntropy, ZeroEntropy)
{
  ShannonEntropy ent(5, 10);
  std::vector<double> input = {5, 5, 5, 5, 5};
  auto result = ent.compute(input);
  EXPECT_DOUBLE_EQ(result[4], 0.0);
}

// A non-finite value used to be converted to a bin index, which is
// undefined: NaN landed in the first bin on arm64 and the last on x86. It
// now poisons exactly the windows that hold it.
TEST(ShannonEntropy, NonFiniteInputPoisonsOnlyItsWindows)
{
  const double nan = std::nan("");
  const double inf = std::numeric_limits<double>::infinity();
  for (double bad : {nan, inf, -inf})
  {
    std::vector<double> in = {1, 2, 3, 4, 5, bad, 7, 8, 9, 10, 11, 12};
    ShannonEntropy ent(4, 4);
    const auto out = ent.compute(in);
    ASSERT_EQ(out.size(), in.size());
    EXPECT_TRUE(std::isfinite(out[3]));
    EXPECT_TRUE(std::isfinite(out[4]));
    for (size_t i = 5; i <= 8; ++i)
    {
      EXPECT_TRUE(std::isnan(out[i])) << "window ending at " << i << " holds the bad value";
    }
    EXPECT_TRUE(std::isfinite(out[9]));
    EXPECT_TRUE(std::isfinite(out[11]));
  }
}

TEST(ShannonEntropy, MaxEntropy)
{
  ShannonEntropy ent(10, 10);
  std::vector<double> input = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
  auto result = ent.compute(input);
  EXPECT_GT(result[9], 0.8);
  EXPECT_LE(result[9], 1.0);
}

TEST(ShannonEntropy, EmptyInput)
{
  ShannonEntropy ent(5);
  auto result = ent.compute(std::span<const double>{});
  EXPECT_TRUE(result.empty());
}

TEST(ShannonEntropy, WarmupPeriod)
{
  ShannonEntropy ent(5, 10);
  auto result = ent.compute(prices());
  for (int i = 0; i < 4; ++i)
  {
    EXPECT_TRUE(std::isnan(result[i]));
  }
  EXPECT_FALSE(std::isnan(result[4]));
}

// ParkinsonVol

TEST(ParkinsonVol, BasicComputation)
{
  std::vector<double> h = {48.70, 48.72, 48.90, 48.87, 48.82, 49.05, 49.20, 49.35, 49.92, 50.19};
  std::vector<double> l = {47.79, 48.14, 48.39, 48.37, 48.24, 48.64, 48.94, 48.86, 49.50, 49.87};

  ParkinsonVol pv(5);
  auto result = pv.compute(h, l);
  ASSERT_EQ(result.size(), 10u);
  for (int i = 0; i < 4; ++i)
  {
    EXPECT_TRUE(std::isnan(result[i]));
  }
  EXPECT_FALSE(std::isnan(result[4]));
  EXPECT_GT(result[4], 0.0);
}

TEST(ParkinsonVol, EqualHighLow)
{
  std::vector<double> h = {10, 10, 10, 10, 10};
  std::vector<double> l = {10, 10, 10, 10, 10};
  ParkinsonVol pv(5);
  auto result = pv.compute(h, l);
  EXPECT_DOUBLE_EQ(result[4], 0.0);
}

TEST(ParkinsonVol, EmptyInput)
{
  ParkinsonVol pv(5);
  auto result = pv.compute(std::span<const double>{}, std::span<const double>{});
  EXPECT_TRUE(result.empty());
}

TEST(ParkinsonVol, BarOverload)
{
  std::vector<Bar> bars(10);
  for (size_t i = 0; i < 10; ++i)
  {
    bars[i].high = Price::fromDouble(101.0 + i);
    bars[i].low = Price::fromDouble(99.0 + i);
  }
  ParkinsonVol pv(5);
  auto fromBars = pv.compute(std::span<const Bar>(bars));

  std::vector<double> h(10), l(10);
  for (size_t i = 0; i < 10; ++i)
  {
    h[i] = bars[i].high.toDouble();
    l[i] = bars[i].low.toDouble();
  }
  auto fromSpans = pv.compute(h, l);

  for (size_t i = 0; i < 10; ++i)
  {
    if (std::isnan(fromBars[i]))
    {
      EXPECT_TRUE(std::isnan(fromSpans[i]));
    }
    else
    {
      EXPECT_NEAR(fromBars[i], fromSpans[i], 1e-10);
    }
  }
}

// RogersSatchellVol

TEST(RogersSatchellVol, BasicComputation)
{
  std::vector<double> o = {100, 101, 102, 103, 104};
  std::vector<double> h = {102, 103, 104, 105, 106};
  std::vector<double> l = {98, 99, 100, 101, 102};
  std::vector<double> c = {101, 102, 103, 104, 105};

  RogersSatchellVol rsv(3);
  auto result = rsv.compute(o, h, l, c);
  ASSERT_EQ(result.size(), 5u);
  for (int i = 0; i < 2; ++i)
  {
    EXPECT_TRUE(std::isnan(result[i]));
  }
  EXPECT_FALSE(std::isnan(result[2]));
  EXPECT_GT(result[2], 0.0);
}

TEST(RogersSatchellVol, FlatBars)
{
  std::vector<double> v = {100, 100, 100, 100, 100};
  RogersSatchellVol rsv(3);
  auto result = rsv.compute(v, v, v, v);
  EXPECT_DOUBLE_EQ(result[2], 0.0);
}

// A missing bar is not a calm one: the volatility is unknown while it is in the
// window, and comes back after that.
TEST(RogersSatchellVol, WindowWithAMissingBarGivesNaN)
{
  const std::vector<std::vector<double>> good = {{100, 101, 102, 103, 104, 105, 106},
                                                 {102, 103, 104, 105, 106, 107, 108},
                                                 {98, 99, 100, 101, 102, 103, 104},
                                                 {101, 102, 103, 104, 105, 106, 107}};
  const RogersSatchellVol rsv(3);
  const auto clean = rsv.compute(good[0], good[1], good[2], good[3]);
  for (size_t series = 0; series < good.size(); ++series)
  {
    for (double bad : {std::nan(""), 0.0, -1.0})
    {
      SCOPED_TRACE(testing::Message() << "series " << series << ", value " << bad);
      auto bars = good;
      bars[series][3] = bad;
      const auto result = rsv.compute(bars[0], bars[1], bars[2], bars[3]);
      EXPECT_EQ(result[2], clean[2]);
      for (size_t i = 3; i < 6; ++i)
      {
        EXPECT_TRUE(std::isnan(result[i])) << i << ": " << result[i];
      }
      EXPECT_EQ(result[6], clean[6]);
    }
  }
}

TEST(RogersSatchellVol, EmptyInput)
{
  RogersSatchellVol rsv(3);
  auto result = rsv.compute(std::span<const double>{}, std::span<const double>{},
                            std::span<const double>{}, std::span<const double>{});
  EXPECT_TRUE(result.empty());
}

TEST(RogersSatchellVol, BarOverload)
{
  std::vector<Bar> bars(10);
  for (size_t i = 0; i < 10; ++i)
  {
    bars[i].open = Price::fromDouble(100.0 + i);
    bars[i].high = Price::fromDouble(102.0 + i);
    bars[i].low = Price::fromDouble(98.0 + i);
    bars[i].close = Price::fromDouble(101.0 + i);
  }
  RogersSatchellVol rsv(5);
  auto fromBars = rsv.compute(std::span<const Bar>(bars));

  std::vector<double> o(10), h(10), l(10), c(10);
  for (size_t i = 0; i < 10; ++i)
  {
    o[i] = bars[i].open.toDouble();
    h[i] = bars[i].high.toDouble();
    l[i] = bars[i].low.toDouble();
    c[i] = bars[i].close.toDouble();
  }
  auto fromSpans = rsv.compute(o, h, l, c);

  for (size_t i = 0; i < 10; ++i)
  {
    if (std::isnan(fromBars[i]))
    {
      EXPECT_TRUE(std::isnan(fromSpans[i]));
    }
    else
    {
      EXPECT_NEAR(fromBars[i], fromSpans[i], 1e-10);
    }
  }
}

// Correlation

TEST(Correlation, PerfectPositive)
{
  Correlation corr(5);
  std::vector<double> x = {1, 2, 3, 4, 5};
  std::vector<double> y = {2, 4, 6, 8, 10};
  auto result = corr.compute(x, y);
  EXPECT_NEAR(result[4], 1.0, 1e-10);
}

TEST(Correlation, PerfectNegative)
{
  Correlation corr(5);
  std::vector<double> x = {1, 2, 3, 4, 5};
  std::vector<double> y = {10, 8, 6, 4, 2};
  auto result = corr.compute(x, y);
  EXPECT_NEAR(result[4], -1.0, 1e-10);
}

TEST(Correlation, ConstantSeries)
{
  Correlation corr(5);
  std::vector<double> x = {1, 2, 3, 4, 5};
  std::vector<double> y = {5, 5, 5, 5, 5};
  auto result = corr.compute(x, y);
  EXPECT_TRUE(std::isnan(result[4]));
}

TEST(Correlation, WarmupPeriod)
{
  Correlation corr(5);
  auto p = prices();
  std::vector<double> p2(p.rbegin(), p.rend());
  auto result = corr.compute(p, p2);
  for (int i = 0; i < 4; ++i)
  {
    EXPECT_TRUE(std::isnan(result[i]));
  }
  EXPECT_FALSE(std::isnan(result[4]));
}

TEST(Correlation, EmptyInput)
{
  Correlation corr(3);
  auto result = corr.compute(std::span<const double>{}, std::span<const double>{});
  EXPECT_TRUE(result.empty());
}

// A window is correlated by how its values move, wherever they lie. Adding a
// constant that every value can hold exactly changes nothing.
TEST(Correlation, FarFromZeroGivesTheSameAsNearZero)
{
  // Steps of 1/128, so every sum below is exact.
  const std::vector<double> x = {0, 3, 1, 4, 1, 5, 9, 2, 6, 5, 3, 5, 8, 9, 7, 9};
  const std::vector<double> y = {2, 7, 1, 8, 2, 8, 1, 8, 2, 8, 4, 5, 9, 0, 4, 5};
  const auto at = [](const std::vector<double>& v, double level)
  {
    std::vector<double> out;
    for (double d : v)
    {
      out.push_back(level + d / 128.0);
    }
    return out;
  };
  const Correlation corr(8);
  const auto expected = corr.compute(at(x, 0.0), at(y, 0.0));
  for (double level : {100.0, 100'000.0, 1e9, 1e12})
  {
    SCOPED_TRACE(level);
    const auto actual = corr.compute(at(x, level), at(y, level));
    for (size_t i = 7; i < x.size(); ++i)
    {
      EXPECT_NEAR(actual[i], expected[i], 1e-9) << i;
    }
  }
}

TEST(Correlation, WithTheTimeInNanosecondsStaysInRange)
{
  std::vector<double> time, price;
  for (int i = 0; i < 40; ++i)
  {
    time.push_back(1'798'611'600e9 + 60e9 * i);  // one bar a minute
    price.push_back(100.0 + i);
  }
  const auto result = Correlation(10).compute(time, price);
  for (size_t i = 9; i < result.size(); ++i)
  {
    EXPECT_LE(result[i], 1.0) << i;
    EXPECT_NEAR(result[i], 1.0, 1e-9) << i;
  }
}

// Flat windows: every value equal. The mean of equal prices is often one
// rounding error away from the price, so each indicator is run over many prices.

namespace
{

constexpr size_t kFlatPeriod = 20;
constexpr size_t kFlatRun = 40;

// 30 moving values, 40 equal ones, 30 moving values.
std::vector<double> moveFlatMove(double price)
{
  std::vector<double> out;
  for (size_t i = 0; i < 100; ++i)
  {
    const bool flat = i >= 30 && i < 30 + kFlatRun;
    out.push_back(flat ? price : price * (1.0 + 0.01 * std::sin(static_cast<double>(i))));
  }
  return out;
}

std::vector<double> flatPrices()
{
  std::vector<double> out = {100.0, 0.1, 0.3, 67123.45, 1e-8, 1.1e9, -0.7, 0.0};
  std::mt19937 rng(7);
  std::uniform_real_distribution<double> u(0.0001, 100000.0);
  for (int i = 0; i < 200; ++i)
  {
    out.push_back(u(rng));
  }
  return out;
}

// `step` feeds input i to the streaming instance and returns its value. The
// windows that end in [firstFlat, lastFlat] are flat. `check` gets the output
// of each of them.
template <typename Step, typename Check>
void expectFlatWindows(const std::vector<double>& batch, size_t firstFlat, size_t lastFlat,
                       bool moves, Step step, Check check)
{
  for (size_t i = 0; i < batch.size(); ++i)
  {
    const double streamed = step(i);
    if (i >= firstFlat && i <= lastFlat)
    {
      check(batch[i]);
      check(streamed);
    }
    else if (moves && i >= 2 * kFlatPeriod && i > lastFlat)
    {
      EXPECT_TRUE(std::isfinite(batch[i])) << "index " << i;
      EXPECT_TRUE(std::isfinite(streamed)) << "index " << i;
    }
  }
}

template <typename Indicator>
void expectNanOnFlatWindows()
{
  for (double price : flatPrices())
  {
    SCOPED_TRACE(price);
    const auto input = moveFlatMove(price);
    Indicator live(kFlatPeriod);
    expectFlatWindows(
        Indicator(kFlatPeriod).compute(input), 30 + kFlatPeriod - 1, 30 + kFlatRun - 1,
        price != 0.0,
        [&](size_t i)
        {
          live.update(input[i]);
          return live.value();
        },
        [](double v)
        { EXPECT_TRUE(std::isnan(v)) << v; });
  }
}

}  // namespace

TEST(FlatWindow, RollingZScoreIsNaN) { expectNanOnFlatWindows<RollingZScore>(); }
TEST(FlatWindow, SkewnessIsNaN) { expectNanOnFlatWindows<Skewness>(); }
TEST(FlatWindow, KurtosisIsNaN) { expectNanOnFlatWindows<Kurtosis>(); }

TEST(FlatWindow, AutoCorrelationIsNaNWhenEitherSideIsFlat)
{
  constexpr size_t kLag = 3;
  for (double price : flatPrices())
  {
    SCOPED_TRACE(price);
    const auto input = moveFlatMove(price);
    AutoCorrelation live(kFlatPeriod, kLag);
    // The lagged side stays flat for `kLag` more steps than the current one.
    expectFlatWindows(
        AutoCorrelation(kFlatPeriod, kLag).compute(input), 30 + kFlatPeriod - 1,
        30 + kFlatRun - 1 + kLag, price != 0.0,
        [&](size_t i)
        {
          live.update(input[i]);
          return live.value();
        },
        [](double v)
        { EXPECT_TRUE(std::isnan(v)) << v; });
  }
}

TEST(FlatWindow, CorrelationIsNaNWhenEitherInputIsFlat)
{
  std::vector<double> moving;
  for (size_t i = 0; i < 100; ++i)
  {
    moving.push_back(50.0 + std::cos(static_cast<double>(i)));
  }
  for (double price : flatPrices())
  {
    SCOPED_TRACE(price);
    const auto input = moveFlatMove(price);
    for (bool flatFirst : {true, false})
    {
      const auto& x = flatFirst ? input : moving;
      const auto& y = flatFirst ? moving : input;
      Correlation live(kFlatPeriod);
      expectFlatWindows(
          Correlation(kFlatPeriod).compute(x, y), 30 + kFlatPeriod - 1, 30 + kFlatRun - 1,
          price != 0.0,
          [&](size_t i)
          {
            live.update(x[i], y[i]);
            return live.value();
          },
          [](double v)
          { EXPECT_TRUE(std::isnan(v)) << v; });
    }
  }
}

TEST(FlatWindow, CciIsZero)
{
  for (double price : flatPrices())
  {
    SCOPED_TRACE(price);
    const auto input = moveFlatMove(price);
    CCI live(kFlatPeriod);
    expectFlatWindows(
        CCI(kFlatPeriod).compute(input, input, input), 30 + kFlatPeriod - 1, 30 + kFlatRun - 1,
        price != 0.0,
        [&](size_t i)
        {
          live.update(input[i], input[i], input[i]);
          return live.value();
        },
        [](double v)
        { EXPECT_EQ(v, 0.0); });
  }
}

TEST(FlatWindow, NearlyFlatWindowStillHasAValue)
{
  std::vector<double> input(kFlatPeriod, 100.0);
  input.back() = 100.01;
  EXPECT_NEAR(RollingZScore(kFlatPeriod).compute(input).back(), 4.2485, 1e-3);
  EXPECT_GT(CCI(kFlatPeriod).compute(input, input, input).back(), 0.0);
}

// Contract tests: warmup NaN for all single-input indicators

TEST(Contract, WarmupAllSingleIndicators)
{
  auto p = prices();
  auto check = [&](const std::string& name, const std::vector<double>& result, size_t warmup)
  {
    for (size_t i = 0; i < warmup && i < result.size(); ++i)
    {
      EXPECT_TRUE(std::isnan(result[i])) << name << " should be NaN at index " << i;
    }
    if (result.size() > warmup)
    {
      EXPECT_FALSE(std::isnan(result[warmup])) << name << " should be valid at index " << warmup;
    }
  };

  check("SMA(5)", SMA(5).compute(p), 4);
  check("EMA(5)", EMA(5).compute(p), 4);
  check("RMA(5)", RMA(5).compute(p), 4);
  check("RSI(5)", RSI(5).compute(p), 5);
  check("Slope(3)", Slope(3).compute(p), 3);
  check("KAMA(5)", KAMA(5).compute(p), 5);
  check("Skewness(5)", Skewness(5).compute(p), 4);
  check("Kurtosis(5)", Kurtosis(5).compute(p), 4);
  check("RollingZScore(5)", RollingZScore(5).compute(p), 4);
  check("ShannonEntropy(5)", ShannonEntropy(5).compute(p), 4);
}

TEST(Contract, EmptyAllSingleIndicators)
{
  std::span<const double> empty{};
  EXPECT_TRUE(SMA(5).compute(empty).empty());
  EXPECT_TRUE(EMA(5).compute(empty).empty());
  EXPECT_TRUE(RMA(5).compute(empty).empty());
  EXPECT_TRUE(RSI(5).compute(empty).empty());
  EXPECT_TRUE(Slope(3).compute(empty).empty());
  EXPECT_TRUE(KAMA(5).compute(empty).empty());
  EXPECT_TRUE(Skewness(5).compute(empty).empty());
  EXPECT_TRUE(Kurtosis(5).compute(empty).empty());
  EXPECT_TRUE(RollingZScore(5).compute(empty).empty());
  EXPECT_TRUE(ShannonEntropy(5).compute(empty).empty());
}

// ---------------------------------------------------------------------------
// Issue #954: NaN gap recovery for MACD, KAMA, ATR and ADX
// ---------------------------------------------------------------------------

namespace
{

void expectSameOrBothNaN(double got, double want, double tol, const char* label, size_t idx)
{
  if (std::isnan(want))
  {
    EXPECT_TRUE(std::isnan(got)) << label << " index " << idx << ": expected NaN, got " << got;
  }
  else
  {
    ASSERT_FALSE(std::isnan(got)) << label << " index " << idx << ": expected " << want << ", got NaN";
    EXPECT_NEAR(got, want, tol) << label << " index " << idx;
  }
}

void expectMacdStreamMatchesBatch(const MACD& spec, size_t fast, size_t slow, size_t signal,
                                  const std::vector<double>& input)
{
  const auto batch = spec.compute(input);
  MACD stream(fast, slow, signal);
  ASSERT_EQ(batch.line.size(), input.size());
  for (size_t i = 0; i < input.size(); ++i)
  {
    stream.update(input[i]);
    expectSameOrBothNaN(stream.value(), batch.line[i], 0.0, "MACD.stream.line", i);
    expectSameOrBothNaN(stream.signalValue(), batch.signal[i], 0.0, "MACD.stream.signal", i);
    expectSameOrBothNaN(stream.histogramValue(), batch.histogram[i], 0.0, "MACD.stream.hist", i);
  }
}

void expectKamaStreamMatchesBatch(size_t period, const std::vector<double>& input)
{
  KAMA batchInd(period);
  const auto batch = batchInd.compute(input);
  KAMA stream(period);
  ASSERT_EQ(batch.size(), input.size());
  for (size_t i = 0; i < input.size(); ++i)
  {
    stream.update(input[i]);
    expectSameOrBothNaN(stream.value(), batch[i], 0.0, "KAMA.stream", i);
  }
}

void expectAtrStreamMatchesBatch(size_t period, const std::vector<double>& h,
                                 const std::vector<double>& l, const std::vector<double>& c)
{
  ATR batchInd(period);
  const auto batch = batchInd.compute(h, l, c);
  ATR stream(period);
  ASSERT_EQ(batch.size(), h.size());
  for (size_t i = 0; i < h.size(); ++i)
  {
    stream.update(h[i], l[i], c[i]);
    expectSameOrBothNaN(stream.value(), batch[i], 0.0, "ATR.stream", i);
  }
}

// Hand-verified reference values for MACD(3, 5, 2) on {10, 11, 13, 12, 16, 15, 19}:
//   alpha_fast = 1/2, alpha_slow = 1/3, alpha_sig = 2/3
//   t=4 (16): slow = 62/5, fast = 41/3, line = 19/15 (signal warmup 1/2)
//   t=5 (15): slow = 39.8/3, fast = 43/3, line = 16/15, signal = 7/6, hist = -0.1
//   t=6 (19): slow = 136.6/9, fast = 50/3, line = 67/45, signal = 373/270, hist = 29/270
constexpr double kMacdLine5 = 16.0 / 15.0;
constexpr double kMacdSig5 = 7.0 / 6.0;
constexpr double kMacdHist5 = -0.1;
constexpr double kMacdLine6 = 67.0 / 45.0;
constexpr double kMacdSig6 = 373.0 / 270.0;
constexpr double kMacdHist6 = 29.0 / 270.0;

// Hand-verified reference values for ADX(3) on 7 bars b0..b6:
//   b0=(10,8,9), b1=(12,9,11), b2=(15,11,14), b3=(15,8,9),
//   b4=(18,10,17), b5=(19,13,18), b6=(17,11,12)
constexpr double kAdxPdi3 = 200.0 / 7.0;
constexpr double kAdxNdi3 = 180.0 / 7.0;
constexpr double kAdxDx3 = 100.0 / 19.0;
constexpr double kAdxPdi4 = 4700.0 / 151.0;
constexpr double kAdxNdi4 = 1800.0 / 151.0;
constexpr double kAdxDx4 = 2900.0 / 65.0;
constexpr double kAdxPdi5 = 12100.0 / 464.0;
constexpr double kAdxNdi5 = 3600.0 / 464.0;
constexpr double kAdxDx5 = 8500.0 / 157.0;
constexpr double kAdxVal5 = (kAdxDx3 + kAdxDx4 + kAdxDx5) / 3.0;
constexpr double kAdxPdi6 = 24200.0 / 1495.0;
constexpr double kAdxNdi6 = 23400.0 / 1495.0;
constexpr double kAdxDx6 = 200.0 / 119.0;
constexpr double kAdxVal6 = (kAdxVal5 * 2.0 + kAdxDx6) / 3.0;

}  // namespace

TEST(MACD, NaNInsideSlowWarmupRestartsWholeWarmup)
{
  const double nan = std::nan("");
  // NaN arrives at index 4, after fast (3) would have collected values, before slow (5) completes.
  const std::vector<double> input = {100, 102, 104, 106, nan, 10, 11, 13, 12, 16, 15, 19};
  MACD macd(3, 5, 2);
  const auto r = macd.compute(input);
  ASSERT_EQ(r.line.size(), input.size());
  for (size_t i = 0; i < 10; ++i)
  {
    EXPECT_TRUE(std::isnan(r.line[i])) << "line index " << i;
    EXPECT_TRUE(std::isnan(r.signal[i])) << "signal index " << i;
    EXPECT_TRUE(std::isnan(r.histogram[i])) << "histogram index " << i;
  }
  EXPECT_NEAR(r.line[10], kMacdLine5, 1e-12);
  EXPECT_NEAR(r.signal[10], kMacdSig5, 1e-12);
  EXPECT_NEAR(r.histogram[10], kMacdHist5, 1e-12);
  EXPECT_NEAR(r.line[11], kMacdLine6, 1e-12);
  EXPECT_NEAR(r.signal[11], kMacdSig6, 1e-12);
  EXPECT_NEAR(r.histogram[11], kMacdHist6, 1e-12);

  expectMacdStreamMatchesBatch(macd, 3, 5, 2, input);
}

TEST(MACD, NaNInsideSignalWarmupRestartsWholeWarmup)
{
  const double nan = std::nan("");
  // NaN arrives at index 5, after fast/slow seeded at index 4, while signal (2) is still warming up.
  const std::vector<double> input = {100, 102, 104, 106, 108, nan, 10, 11, 13, 12, 16, 15, 19};
  MACD macd(3, 5, 2);
  const auto r = macd.compute(input);
  ASSERT_EQ(r.line.size(), input.size());
  for (size_t i = 0; i < 11; ++i)
  {
    EXPECT_TRUE(std::isnan(r.line[i])) << "line index " << i;
    EXPECT_TRUE(std::isnan(r.signal[i])) << "signal index " << i;
    EXPECT_TRUE(std::isnan(r.histogram[i])) << "histogram index " << i;
  }
  EXPECT_NEAR(r.line[11], kMacdLine5, 1e-12);
  EXPECT_NEAR(r.signal[11], kMacdSig5, 1e-12);
  EXPECT_NEAR(r.histogram[11], kMacdHist5, 1e-12);
  EXPECT_NEAR(r.line[12], kMacdLine6, 1e-12);
  EXPECT_NEAR(r.signal[12], kMacdSig6, 1e-12);
  EXPECT_NEAR(r.histogram[12], kMacdHist6, 1e-12);

  expectMacdStreamMatchesBatch(macd, 3, 5, 2, input);
}

TEST(MACD, NaNAfterWarmupHoldsLastValueAndState)
{
  const double nan = std::nan("");
  const std::vector<double> input = {10, 11, 13, 12, 16, 15, nan, nan, 19};
  MACD macd(3, 5, 2);
  const auto r = macd.compute(input);
  ASSERT_EQ(r.line.size(), input.size());
  for (size_t i = 0; i < 5; ++i)
  {
    EXPECT_TRUE(std::isnan(r.line[i])) << "line index " << i;
  }
  for (size_t i = 5; i <= 7; ++i)
  {
    EXPECT_NEAR(r.line[i], kMacdLine5, 1e-12) << "index " << i;
    EXPECT_NEAR(r.signal[i], kMacdSig5, 1e-12) << "index " << i;
    EXPECT_NEAR(r.histogram[i], kMacdHist5, 1e-12) << "index " << i;
  }
  EXPECT_NEAR(r.line[8], kMacdLine6, 1e-12);
  EXPECT_NEAR(r.signal[8], kMacdSig6, 1e-12);
  EXPECT_NEAR(r.histogram[8], kMacdHist6, 1e-12);

  expectMacdStreamMatchesBatch(macd, 3, 5, 2, input);
}

TEST(KAMA, NaNInsideWarmupRestartsWarmup)
{
  const double nan = std::nan("");
  // period=3 (window size 4), fast=2 (fr=2/3), slow=30 (sr=2/31).
  // Clean tail {10,11,12,13,15}: seed=12, kama[5]=112/9, kama[6]=1100/81.
  const std::vector<double> input = {100, nan, 10, 11, 12, 13, 15};
  const auto r = KAMA(3).compute(input);
  ASSERT_EQ(r.size(), input.size());
  for (size_t i = 0; i < 5; ++i)
  {
    EXPECT_TRUE(std::isnan(r[i])) << "index " << i;
  }
  EXPECT_NEAR(r[5], 112.0 / 9.0, 1e-12);
  EXPECT_NEAR(r[6], 1100.0 / 81.0, 1e-12);

  expectKamaStreamMatchesBatch(3, input);
}

TEST(KAMA, NaNAfterWarmupReturnsNaNInWindowThenContinuesFromLastValid)
{
  const double nan = std::nan("");
  // period=3: kama[3]=112/9. Gap at 4 poisons windows ending at 4,5,6,7.
  // At 8, window is {15,16,17,19} (er=1, sc=4/9), continuing from prev=112/9 -> 1244/81.
  const std::vector<double> input = {10, 11, 12, 13, nan, 15, 16, 17, 19};
  const auto r = KAMA(3).compute(input);
  ASSERT_EQ(r.size(), input.size());
  for (size_t i = 0; i < 3; ++i)
  {
    EXPECT_TRUE(std::isnan(r[i])) << "index " << i;
  }
  EXPECT_NEAR(r[3], 112.0 / 9.0, 1e-12);
  for (size_t i = 4; i <= 7; ++i)
  {
    EXPECT_TRUE(std::isnan(r[i])) << "index " << i;
  }
  EXPECT_NEAR(r[8], 1244.0 / 81.0, 1e-12);

  expectKamaStreamMatchesBatch(3, input);
}

TEST(ATR, NaNInsideWarmupRestartsWarmup)
{
  const double nan = std::nan("");
  // Bar 2 is missing; bar 3 has no previous close so TR[3] is unknown.
  // Fresh warm-up TRs: bar 4 (3), bar 5 (6), bar 6 (9) -> ATR[6]=6.0, ATR[7]=8.0.
  const std::vector<double> h = {100, 105, nan, 110, 103, 106, 113, 122};
  const std::vector<double> l = {99, 100, nan, 100, 100, 100, 104, 110};
  const std::vector<double> c = {100, 102, nan, 100, 102, 104, 110, 120};
  const auto r = ATR(3).compute(h, l, c);
  ASSERT_EQ(r.size(), h.size());
  for (size_t i = 0; i < 6; ++i)
  {
    EXPECT_TRUE(std::isnan(r[i])) << "index " << i;
  }
  EXPECT_NEAR(r[6], 6.0, 1e-12);
  EXPECT_NEAR(r[7], 8.0, 1e-12);

  expectAtrStreamMatchesBatch(3, h, l, c);
}

TEST(ATR, NaNAfterWarmupHoldsLastValueAcrossGapAndNextBar)
{
  const double nan = std::nan("");
  // TR[1]=3, TR[2]=6, TR[3]=9 -> ATR[3]=6.0.
  // Bar 4 is missing (TR[4]=NaN), bar 5 has NaN prev close (TR[5]=NaN).
  // Bar 6 has TR[6]=12 -> ATR[6]=(1/3)*12 + (2/3)*6.0 = 8.0.
  const std::vector<double> h = {100, 103, 106, 113, nan, 150, 132};
  const std::vector<double> l = {99, 100, 100, 104, nan, 100, 120};
  const std::vector<double> c = {100, 102, 104, 110, nan, 120, 130};
  const auto r = ATR(3).compute(h, l, c);
  ASSERT_EQ(r.size(), h.size());
  for (size_t i = 0; i < 3; ++i)
  {
    EXPECT_TRUE(std::isnan(r[i])) << "index " << i;
  }
  for (size_t i = 3; i <= 5; ++i)
  {
    EXPECT_NEAR(r[i], 6.0, 1e-12) << "index " << i;
  }
  EXPECT_NEAR(r[6], 8.0, 1e-12);

  expectAtrStreamMatchesBatch(3, h, l, c);
}

TEST(ADX, NaNInsideDiWarmupRestartsWarmup)
{
  const double nan = std::nan("");
  // Gap at index 2 during DI warm-up; b0 at index 3 becomes the new anchor.
  const std::vector<double> h = {50, 55, nan, 10, 12, 15, 15, 18, 19, 17};
  const std::vector<double> l = {45, 48, nan, 8, 9, 11, 8, 10, 13, 11};
  const std::vector<double> c = {47, 52, nan, 9, 11, 14, 9, 17, 18, 12};
  const auto r = ADX(3).compute(h, l, c);
  ASSERT_EQ(r.adx.size(), h.size());
  for (size_t i = 0; i < 6; ++i)
  {
    EXPECT_TRUE(std::isnan(r.plus_di[i])) << "plus_di index " << i;
    EXPECT_TRUE(std::isnan(r.minus_di[i])) << "minus_di index " << i;
  }
  for (size_t i = 0; i < 8; ++i)
  {
    EXPECT_TRUE(std::isnan(r.adx[i])) << "adx index " << i;
  }
  EXPECT_NEAR(r.plus_di[6], kAdxPdi3, 1e-12);
  EXPECT_NEAR(r.minus_di[6], kAdxNdi3, 1e-12);
  EXPECT_NEAR(r.plus_di[7], kAdxPdi4, 1e-12);
  EXPECT_NEAR(r.minus_di[7], kAdxNdi4, 1e-12);
  EXPECT_NEAR(r.plus_di[8], kAdxPdi5, 1e-12);
  EXPECT_NEAR(r.minus_di[8], kAdxNdi5, 1e-12);
  EXPECT_NEAR(r.adx[8], kAdxVal5, 1e-12);
  EXPECT_NEAR(r.plus_di[9], kAdxPdi6, 1e-12);
  EXPECT_NEAR(r.minus_di[9], kAdxNdi6, 1e-12);
  EXPECT_NEAR(r.adx[9], kAdxVal6, 1e-12);
}

TEST(ADX, NaNInsideAdxWarmupHoldsDiAndRestartsAdxWarmup)
{
  const double nan = std::nan("");
  // DI seeds at index 3 (b3). Gap at index 4 holds DI; index 5 repeats b3 as the new anchor so DI
  // still holds and DX is unknown. Valid DX values resume at indices 6, 7, 8 (using b3->b4,
  // b4->b5, b5->b6).
  const std::vector<double> h = {10, 12, 15, 15, nan, 15, 18, 19, 17};
  const std::vector<double> l = {8, 9, 11, 8, nan, 8, 10, 13, 11};
  const std::vector<double> c = {9, 11, 14, 9, nan, 9, 17, 18, 12};
  const auto r = ADX(3).compute(h, l, c);
  ASSERT_EQ(r.adx.size(), h.size());
  for (size_t i = 3; i <= 5; ++i)
  {
    EXPECT_NEAR(r.plus_di[i], kAdxPdi3, 1e-12) << "plus_di index " << i;
    EXPECT_NEAR(r.minus_di[i], kAdxNdi3, 1e-12) << "minus_di index " << i;
  }
  for (size_t i = 0; i < 8; ++i)
  {
    EXPECT_TRUE(std::isnan(r.adx[i])) << "adx index " << i;
  }
  // Indices 6, 7, 8 use the exact same diffs as b3->b4, b4->b5, b5->b6.
  EXPECT_NEAR(r.plus_di[6], kAdxPdi4, 1e-12);
  EXPECT_NEAR(r.minus_di[6], kAdxNdi4, 1e-12);
  EXPECT_NEAR(r.plus_di[7], kAdxPdi5, 1e-12);
  EXPECT_NEAR(r.minus_di[7], kAdxNdi5, 1e-12);
  EXPECT_NEAR(r.plus_di[8], kAdxPdi6, 1e-12);
  EXPECT_NEAR(r.minus_di[8], kAdxNdi6, 1e-12);
  EXPECT_NEAR(r.adx[8], (kAdxDx4 + kAdxDx5 + kAdxDx6) / 3.0, 1e-12);
}

TEST(ADX, NaNAfterWarmupHoldsLastValuesNotZero)
{
  const double nan = std::nan("");
  // Gap at index 6 (after ADX seeds at index 5). Index 7 re-anchors at b5, index 8 applies b5->b6.
  const std::vector<double> h = {10, 12, 15, 15, 18, 19, nan, 19, 17};
  const std::vector<double> l = {8, 9, 11, 8, 10, 13, nan, 13, 11};
  const std::vector<double> c = {9, 11, 14, 9, 17, 18, nan, 18, 12};
  const auto r = ADX(3).compute(h, l, c);
  ASSERT_EQ(r.adx.size(), h.size());
  for (size_t i = 5; i <= 7; ++i)
  {
    EXPECT_NEAR(r.plus_di[i], kAdxPdi5, 1e-12) << "plus_di index " << i;
    EXPECT_NEAR(r.minus_di[i], kAdxNdi5, 1e-12) << "minus_di index " << i;
    EXPECT_NEAR(r.adx[i], kAdxVal5, 1e-12) << "adx index " << i;
  }
  EXPECT_NEAR(r.plus_di[8], kAdxPdi6, 1e-12);
  EXPECT_NEAR(r.minus_di[8], kAdxNdi6, 1e-12);
  EXPECT_NEAR(r.adx[8], kAdxVal6, 1e-12);
}

TEST(ADX, PartialNaNBarAfterWarmupHoldsLastValues)
{
  const double nan = std::nan("");
  for (int field = 0; field < 3; ++field)
  {
    std::vector<double> h = {10, 12, 15, 15, 18, 19, 25, 19, 17};
    std::vector<double> l = {8, 9, 11, 8, 10, 13, 15, 13, 11};
    std::vector<double> c = {9, 11, 14, 9, 17, 18, 20, 18, 12};
    if (field == 0)
    {
      h[6] = nan;
    }
    else if (field == 1)
    {
      l[6] = nan;
    }
    else
    {
      c[6] = nan;
    }
    const auto r = ADX(3).compute(h, l, c);
    for (size_t i = 5; i <= 7; ++i)
    {
      EXPECT_NEAR(r.plus_di[i], kAdxPdi5, 1e-12) << "field " << field << " plus_di index " << i;
      EXPECT_NEAR(r.minus_di[i], kAdxNdi5, 1e-12) << "field " << field << " minus_di index " << i;
      EXPECT_NEAR(r.adx[i], kAdxVal5, 1e-12) << "field " << field << " adx index " << i;
    }
    EXPECT_NEAR(r.plus_di[8], kAdxPdi6, 1e-12) << "field " << field;
    EXPECT_NEAR(r.minus_di[8], kAdxNdi6, 1e-12) << "field " << field;
    EXPECT_NEAR(r.adx[8], kAdxVal6, 1e-12) << "field " << field;
  }
}
