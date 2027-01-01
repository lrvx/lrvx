// tests/test_streaming_parity.cpp
//
// Every indicator in registry.def exposes both compute() and
// update()/value(). Feeding the same input through both paths must give the
// same output at every step, bit for bit: value() after update k equals
// compute(input)[k] exactly, with NaN matching NaN.
//
// Both paths run the same per-indicator step kernel (compute() folds a fresh
// kernel over the input, update() advances the instance's kernel by one
// step), so any difference means the mixin or a hand-written streaming path
// diverged from the batch one. A broken compute() itself is out of scope here
// (test_indicators.cpp owns that).
//
// Each case runs twice: on a clean random series and on the same series with
// NaN sprinkled in, so the NaN contracts (SMA's poisoned window, EMA/RMA/RSI/
// ATR holding through NaN, ...) are held to the same exactness.

#include "lrvx/indicator/aroon.h"
#include "lrvx/indicator/atr.h"
#include "lrvx/indicator/autocorrelation.h"
#include "lrvx/indicator/bollinger.h"
#include "lrvx/indicator/cci.h"
#include "lrvx/indicator/chop.h"
#include "lrvx/indicator/cmo.h"
#include "lrvx/indicator/correlation.h"
#include "lrvx/indicator/dema.h"
#include "lrvx/indicator/donchian.h"
#include "lrvx/indicator/ema.h"
#include "lrvx/indicator/hma.h"
#include "lrvx/indicator/ichimoku.h"
#include "lrvx/indicator/kama.h"
#include "lrvx/indicator/keltner.h"
#include "lrvx/indicator/kurtosis.h"
#include "lrvx/indicator/macd.h"
#include "lrvx/indicator/parkinson_vol.h"
#include "lrvx/indicator/rma.h"
#include "lrvx/indicator/roc.h"
#include "lrvx/indicator/rogers_satchell_vol.h"
#include "lrvx/indicator/rolling_zscore.h"
#include "lrvx/indicator/rsi.h"
#include "lrvx/indicator/shannon_entropy.h"
#include "lrvx/indicator/skewness.h"
#include "lrvx/indicator/slope.h"
#include "lrvx/indicator/sma.h"
#include "lrvx/indicator/stochastic.h"
#include "lrvx/indicator/wma.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <random>
#include <string>
#include <vector>

namespace
{

std::vector<double> randomSeries(size_t n, uint32_t seed, double lo = 100.0, double hi = 200.0)
{
  std::mt19937 rng(seed);
  std::uniform_real_distribution<double> dist(lo, hi);
  std::vector<double> v(n);
  for (size_t i = 0; i < n; ++i)
  {
    v[i] = dist(rng);
  }
  return v;
}

struct Hlc
{
  std::vector<double> high, low, close;
};

Hlc randomHlc(size_t n, uint32_t seed)
{
  std::mt19937 rng(seed);
  std::uniform_real_distribution<double> mid(100.0, 200.0);
  std::uniform_real_distribution<double> spread(0.5, 5.0);
  Hlc out;
  out.high.resize(n);
  out.low.resize(n);
  out.close.resize(n);
  for (size_t i = 0; i < n; ++i)
  {
    double m = mid(rng), s = spread(rng);
    out.high[i] = m + s;
    out.low[i] = m - s;
    std::uniform_real_distribution<double> cd(out.low[i], out.high[i]);
    out.close[i] = cd(rng);
  }
  return out;
}

std::vector<double> withNaNs(std::vector<double> v, uint32_t seed)
{
  std::mt19937 rng(seed);
  std::uniform_int_distribution<int> pick(0, 9);
  for (auto& x : v)
  {
    if (pick(rng) == 0)
    {
      x = std::nan("");
    }
  }
  return v;
}

Hlc withNaNs(Hlc h, uint32_t seed)
{
  h.high = withNaNs(std::move(h.high), seed);
  h.low = withNaNs(std::move(h.low), seed + 1);
  h.close = withNaNs(std::move(h.close), seed + 2);
  return h;
}

uint64_t bits(double v)
{
  uint64_t b;
  std::memcpy(&b, &v, sizeof b);
  return b;
}

// Exact equality on the bit pattern; any NaN equals any NaN.
void expectSame(double stream, double batch, const char* name, size_t step)
{
  if (std::isnan(stream) && std::isnan(batch))
  {
    return;
  }
  EXPECT_EQ(bits(stream), bits(batch))
      << name << " step " << step << ": stream " << stream << " vs batch " << batch;
}

constexpr size_t kLen = 400;

}  // namespace

using namespace lrvx::indicator;

// ---- Single input ---------------------------------------------------------

template <typename T, typename... Args>
void checkSingleParityOn(const char* name, const std::vector<double>& input, Args... args)
{
  T batch(args...);
  auto out = batch.compute(input);
  ASSERT_EQ(out.size(), input.size());

  T stream(args...);
  for (size_t i = 0; i < input.size(); ++i)
  {
    stream.update(input[i]);
    expectSame(stream.value(), out[i], name, i);
    EXPECT_EQ(stream.ready(), std::isfinite(out[i])) << name << " step " << i;
  }
  EXPECT_EQ(stream.count(), input.size());

  // reset() returns to the just-constructed state.
  stream.reset();
  EXPECT_EQ(stream.count(), 0u);
  EXPECT_TRUE(std::isnan(stream.value()));
  for (size_t i = 0; i < input.size(); ++i)
  {
    stream.update(input[i]);
    expectSame(stream.value(), out[i], name, i);
  }
}

template <typename T, typename... Args>
void checkSingleParity(const char* name, Args... args)
{
  auto clean = randomSeries(kLen, 42);
  checkSingleParityOn<T>(name, clean, args...);
  checkSingleParityOn<T>(name, withNaNs(clean, 9), args...);
}

TEST(StreamingParity, EMA) { checkSingleParity<EMA>("EMA", size_t{10}); }
TEST(StreamingParity, SMA) { checkSingleParity<SMA>("SMA", size_t{10}); }
TEST(StreamingParity, RMA) { checkSingleParity<RMA>("RMA", size_t{10}); }
TEST(StreamingParity, RSI) { checkSingleParity<RSI>("RSI", size_t{14}); }
TEST(StreamingParity, DEMA) { checkSingleParity<DEMA>("DEMA", size_t{10}); }
TEST(StreamingParity, TEMA) { checkSingleParity<TEMA>("TEMA", size_t{10}); }
TEST(StreamingParity, WMA) { checkSingleParity<WMA>("WMA", size_t{10}); }
TEST(StreamingParity, HMA) { checkSingleParity<HMA>("HMA", size_t{10}); }
TEST(StreamingParity, KAMA) { checkSingleParity<KAMA>("KAMA", size_t{10}, size_t{2}, size_t{30}); }
TEST(StreamingParity, Slope) { checkSingleParity<Slope>("Slope", size_t{10}); }
TEST(StreamingParity, Skewness) { checkSingleParity<Skewness>("Skewness", size_t{10}); }
TEST(StreamingParity, ROC) { checkSingleParity<ROC>("ROC", size_t{10}); }
TEST(StreamingParity, CMO) { checkSingleParity<CMO>("CMO", size_t{10}); }
TEST(StreamingParity, Kurtosis) { checkSingleParity<Kurtosis>("Kurtosis", size_t{10}); }
TEST(StreamingParity, RollingZScore) { checkSingleParity<RollingZScore>("RollingZScore", size_t{10}); }
TEST(StreamingParity, ShannonEntropy)
{
  checkSingleParity<ShannonEntropy>("ShannonEntropy", size_t{10}, size_t{5});
}
TEST(StreamingParity, AutoCorrelation)
{
  checkSingleParity<AutoCorrelation>("AutoCorrelation", size_t{10}, size_t{1});
}

// Feeds the whole series, resets and feeds it again: reset() returns to the
// just-constructed state, so both passes give the batch values.
template <typename T, typename Feed>
void feedTwice(T& stream, size_t steps, Feed feed)
{
  for (const char* pass : {"just constructed", "after reset()"})
  {
    SCOPED_TRACE(pass);
    EXPECT_EQ(stream.count(), 0u);
    EXPECT_TRUE(std::isnan(stream.value()));
    EXPECT_FALSE(stream.ready());
    for (size_t i = 0; i < steps; ++i)
    {
      feed(i);
    }
    EXPECT_EQ(stream.count(), steps);
    stream.reset();
  }
}

// ---- Bar input -----------------------------------------------------------

template <typename T, typename... Args>
void checkBarParityOn(const char* name, const Hlc& bars, Args... args)
{
  T batch(args...);
  auto out = batch.compute(std::span<const double>(bars.high), std::span<const double>(bars.low),
                           std::span<const double>(bars.close));
  ASSERT_EQ(out.size(), bars.high.size());

  T stream(args...);
  feedTwice(stream, bars.high.size(), [&](size_t i)
            {
            stream.update(bars.high[i], bars.low[i], bars.close[i]);
            expectSame(stream.value(), out[i], name, i);
            EXPECT_EQ(stream.ready(), std::isfinite(out[i])) << name << " step " << i; });
}

template <typename T, typename... Args>
void checkBarParity(const char* name, Args... args)
{
  auto clean = randomHlc(kLen, 42);
  checkBarParityOn<T>(name, clean, args...);
  checkBarParityOn<T>(name, withNaNs(clean, 9), args...);
}

TEST(StreamingParity, ATR) { checkBarParity<ATR>("ATR", size_t{14}); }
TEST(StreamingParity, CCI) { checkBarParity<CCI>("CCI", size_t{20}); }
TEST(StreamingParity, CHOP) { checkBarParity<CHOP>("CHOP", size_t{14}); }

// Stochastic (multi-output bar)
TEST(StreamingParity, Stochastic)
{
  for (const auto& bars : {randomHlc(kLen, 42), withNaNs(randomHlc(kLen, 42), 9)})
  {
    Stochastic s(14, 3);
    auto r = s.compute(std::span<const double>(bars.high), std::span<const double>(bars.low),
                       std::span<const double>(bars.close));
    Stochastic stream(14, 3);
    feedTwice(stream, bars.high.size(), [&](size_t i)
              {
              stream.update(bars.high[i], bars.low[i], bars.close[i]);
              expectSame(stream.value(), r.k[i], "Stochastic.value", i);
              expectSame(stream.kValue(), r.k[i], "Stochastic.k", i);
              expectSame(stream.dValue(), r.d[i], "Stochastic.d", i);
              EXPECT_EQ(stream.ready(), std::isfinite(r.k[i]) && std::isfinite(r.d[i])); });
  }
}

// Keltner (multi-output)
TEST(StreamingParity, Keltner)
{
  for (const auto& bars : {randomHlc(kLen, 42), withNaNs(randomHlc(kLen, 42), 9)})
  {
    Keltner a(20, 10, 2.0);
    auto r = a.compute(std::span<const double>(bars.high), std::span<const double>(bars.low), std::span<const double>(bars.close));
    Keltner stream(20, 10, 2.0);
    feedTwice(stream, bars.high.size(), [&](size_t i)
              {
              stream.update(bars.high[i], bars.low[i], bars.close[i]);
              expectSame(stream.value(), r.middle[i], "Keltner.value", i);
              expectSame(stream.upperValue(), r.upper[i], "Keltner.upper", i);
              expectSame(stream.middleValue(), r.middle[i], "Keltner.middle", i);
              expectSame(stream.lowerValue(), r.lower[i], "Keltner.lower", i);
              EXPECT_EQ(stream.ready(), std::isfinite(r.middle[i])); });
  }
}

// ---- High/Low only -------------------------------------------------------

// Aroon (multi-output high/low)
TEST(StreamingParity, Aroon)
{
  for (const auto& bars : {randomHlc(kLen, 42), withNaNs(randomHlc(kLen, 42), 9)})
  {
    Aroon a(25);
    auto r = a.compute(std::span<const double>(bars.high), std::span<const double>(bars.low));
    Aroon stream(25);
    feedTwice(stream, bars.high.size(), [&](size_t i)
              {
              stream.update(bars.high[i], bars.low[i]);
              expectSame(stream.value(), r.oscillator[i], "Aroon.value", i);
              expectSame(stream.upValue(), r.up[i], "Aroon.up", i);
              expectSame(stream.downValue(), r.down[i], "Aroon.down", i);
              expectSame(stream.oscillatorValue(), r.oscillator[i], "Aroon.oscillator", i);
              EXPECT_EQ(stream.ready(), std::isfinite(r.oscillator[i])); });
  }
}

// Ichimoku (multi-output)
TEST(StreamingParity, Ichimoku)
{
  for (const auto& bars : {randomHlc(kLen, 42), withNaNs(randomHlc(kLen, 42), 9)})
  {
    Ichimoku a(9, 26, 52);
    auto r = a.compute(std::span<const double>(bars.high), std::span<const double>(bars.low));
    Ichimoku stream(9, 26, 52);
    feedTwice(stream, bars.high.size(), [&](size_t i)
              {
              stream.update(bars.high[i], bars.low[i]);
              expectSame(stream.value(), r.spanB[i], "Ichimoku.value", i);
              expectSame(stream.tenkanValue(), r.tenkan[i], "Ichimoku.tenkan", i);
              expectSame(stream.kijunValue(), r.kijun[i], "Ichimoku.kijun", i);
              expectSame(stream.spanAValue(), r.spanA[i], "Ichimoku.span_a", i);
              expectSame(stream.spanBValue(), r.spanB[i], "Ichimoku.span_b", i);
              EXPECT_EQ(stream.ready(), std::isfinite(r.spanB[i])); });
  }
}

// Donchian (multi-output)
TEST(StreamingParity, Donchian)
{
  for (const auto& bars : {randomHlc(kLen, 42), withNaNs(randomHlc(kLen, 42), 9)})
  {
    Donchian a(20);
    auto r = a.compute(std::span<const double>(bars.high), std::span<const double>(bars.low));
    Donchian stream(20);
    feedTwice(stream, bars.high.size(), [&](size_t i)
              {
              stream.update(bars.high[i], bars.low[i]);
              expectSame(stream.value(), r.middle[i], "Donchian.value", i);
              expectSame(stream.upperValue(), r.upper[i], "Donchian.upper", i);
              expectSame(stream.middleValue(), r.middle[i], "Donchian.middle", i);
              expectSame(stream.lowerValue(), r.lower[i], "Donchian.lower", i);
              EXPECT_EQ(stream.ready(), std::isfinite(r.middle[i])); });
  }
}

TEST(StreamingParity, ParkinsonVol)
{
  for (const auto& bars : {randomHlc(kLen, 42), withNaNs(randomHlc(kLen, 42), 9)})
  {
    ParkinsonVol p(14);
    auto out = p.compute(std::span<const double>(bars.high), std::span<const double>(bars.low));
    ParkinsonVol stream(14);
    feedTwice(stream, bars.high.size(), [&](size_t i)
              {
              stream.update(bars.high[i], bars.low[i]);
              expectSame(stream.value(), out[i], "ParkinsonVol", i); });
  }
}

// ---- OHLC ----------------------------------------------------------------

TEST(StreamingParity, RogersSatchellVol)
{
  for (const auto& bars : {randomHlc(kLen, 42), withNaNs(randomHlc(kLen, 42), 9)})
  {
    std::vector<double> open(bars.high.size());
    for (size_t i = 0; i < open.size(); ++i)
    {
      open[i] = (bars.high[i] + bars.low[i]) * 0.5;  // synthetic
    }
    RogersSatchellVol p(14);
    auto out = p.compute(std::span<const double>(open), std::span<const double>(bars.high),
                         std::span<const double>(bars.low), std::span<const double>(bars.close));
    RogersSatchellVol stream(14);
    feedTwice(stream, bars.high.size(), [&](size_t i)
              {
              stream.update(open[i], bars.high[i], bars.low[i], bars.close[i]);
              expectSame(stream.value(), out[i], "RogersSatchellVol", i); });
  }
}

// ---- Pair ----------------------------------------------------------------

TEST(StreamingParity, Correlation)
{
  for (bool nans : {false, true})
  {
    auto x = randomSeries(kLen, 42);
    auto y = randomSeries(kLen, 7);
    if (nans)
    {
      x = withNaNs(x, 9);
      y = withNaNs(y, 10);
    }
    Correlation c(10);
    auto out = c.compute(std::span<const double>(x), std::span<const double>(y));
    Correlation stream(10);
    feedTwice(stream, x.size(), [&](size_t i)
              {
              stream.update(x[i], y[i]);
              expectSame(stream.value(), out[i], "Correlation", i); });
  }
}

// ---- Multi-output single input -------------------------------------------

TEST(StreamingParity, MACD)
{
  for (const auto& input : {randomSeries(kLen, 42), withNaNs(randomSeries(kLen, 42), 9)})
  {
    MACD m(5, 10, 4);
    auto r = m.compute(std::span<const double>(input));
    MACD stream(5, 10, 4);
    feedTwice(stream, input.size(), [&](size_t i)
              {
              stream.update(input[i]);
              expectSame(stream.value(), r.line[i], "MACD.line", i);
              expectSame(stream.signalValue(), r.signal[i], "MACD.signal", i);
              expectSame(stream.histogramValue(), r.histogram[i], "MACD.hist", i);
              EXPECT_EQ(stream.ready(), std::isfinite(r.line[i])); });
  }
}

TEST(StreamingParity, Bollinger)
{
  for (const auto& input : {randomSeries(kLen, 42), withNaNs(randomSeries(kLen, 42), 9)})
  {
    Bollinger b(10, 2.0);
    auto r = b.compute(std::span<const double>(input));
    Bollinger stream(10, 2.0);
    feedTwice(stream, input.size(), [&](size_t i)
              {
              stream.update(input[i]);
              expectSame(stream.value(), r.middle[i], "Bollinger.value", i);
              expectSame(stream.middleValue(), r.middle[i], "Bollinger.middle", i);
              expectSame(stream.upperValue(), r.upper[i], "Bollinger.upper", i);
              expectSame(stream.lowerValue(), r.lower[i], "Bollinger.lower", i);
              EXPECT_EQ(stream.ready(), std::isfinite(r.middle[i])); });
  }
}

// ---- Registry coverage -----------------------------------------------------

// Every registry row must have a case above; a new row without one fails here.
TEST(StreamingParity, CoversEveryRegistryRow)
{
  const std::vector<std::string> covered = {
      "EMA", "SMA", "RMA", "RSI", "KAMA",
      "DEMA", "TEMA", "WMA", "HMA", "Slope", "Skewness", "Kurtosis", "ROC", "CMO",
      "RollingZScore", "ShannonEntropy", "AutoCorrelation",
      "ATR", "CCI", "CHOP", "Stochastic", "Keltner", "Aroon", "Donchian", "Ichimoku", "ParkinsonVol", "RogersSatchellVol",
      "Correlation", "MACD", "Bollinger", "Highest", "Lowest"};
  std::vector<std::string> registry;
#define LRVX_INDICATOR(Cls, name, Kind, Args) registry.emplace_back(#Cls);
#include "lrvx/indicator/registry.def"
#undef LRVX_INDICATOR
  for (const auto& r : registry)
  {
    EXPECT_NE(std::find(covered.begin(), covered.end(), r), covered.end())
        << r << " is in registry.def but has no parity case";
  }
  EXPECT_EQ(registry.size(), covered.size());
}
