// tests/test_indicator_graph_streaming.cpp
//
// IndicatorGraph nodes added with addIndicator() keep the state of their
// indicator between step() calls. Whatever happens between two reads, such a
// node must return exactly what the indicator gives over the whole history,
// and must not look at a bar twice.

#include "lrvx/indicator/indicator_pipeline.h"

#include "support/streaming_indicator_cases.h"

#include <gtest/gtest.h>

#include <cmath>
#include <functional>
#include <span>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::indicator;
namespace cases = lrvx::test_streaming;

namespace
{

using Values = std::vector<double>;
using ExtendFn = IndicatorGraph::ExtendFn;

Bar makeBar(double close, double high, double low, double volume)
{
  Bar b;
  b.close = Price::fromDouble(close);
  b.high = Price::fromDouble(high);
  b.low = Price::fromDouble(low);
  b.volume = Volume::fromDouble(volume);
  return b;
}

Bar closeBar(double close) { return makeBar(close, close, close, 0.0); }

std::vector<Bar> closeBars(const Values& closes)
{
  std::vector<Bar> out;
  for (double c : closes)
  {
    out.push_back(closeBar(c));
  }
  return out;
}

// Every field of a bar has the same value.
std::vector<Bar> equalBars(const Values& values)
{
  std::vector<Bar> out;
  for (double v : values)
  {
    out.push_back(makeBar(v, v, v, v));
  }
  return out;
}

std::vector<Bar> randomBars(size_t n)
{
  std::vector<Bar> out;
  for (const auto& s : cases::series(n, false))
  {
    out.push_back(makeBar(s.close, s.high, s.low, 10.0 + std::abs(s.y)));
  }
  return out;
}

Values seriesOf(std::span<const Bar> bars, BarField field)
{
  Values out;
  for (const Bar& b : bars)
  {
    switch (field)
    {
      case BarField::Close:
        out.push_back(b.close.toDouble());
        break;
      case BarField::High:
        out.push_back(b.high.toDouble());
        break;
      case BarField::Low:
        out.push_back(b.low.toDouble());
        break;
      case BarField::Volume:
        out.push_back(b.volume.toDouble());
        break;
    }
  }
  return out;
}

// Bit for bit; any NaN equals any NaN.
::testing::AssertionResult same(const Values& actual, const Values& expected)
{
  if (actual.size() != expected.size())
  {
    return ::testing::AssertionFailure()
           << actual.size() << " values instead of " << expected.size();
  }
  for (size_t i = 0; i < actual.size(); ++i)
  {
    if (std::isnan(actual[i]) && std::isnan(expected[i]))
    {
      continue;
    }
    if (cases::bits(actual[i]) != cases::bits(expected[i]))
    {
      return ::testing::AssertionFailure()
             << "value " << i << " is " << actual[i] << " instead of " << expected[i];
    }
  }
  return ::testing::AssertionSuccess();
}

Values runningSum(const Values& input)
{
  Values out;
  double sum = 0.0;
  for (double v : input)
  {
    out.push_back(sum += v);
  }
  return out;
}

// A running sum depends on every value since the start, so a bar skipped or
// counted twice changes everything after it. `seen` lists the values the node
// was given, in order.
struct SumLog
{
  int starts = 0;
  Values seen;

  std::function<ExtendFn()> node()
  {
    return [this]() -> ExtendFn
    {
      ++starts;
      return [this, sum = 0.0](std::span<const double> input, std::span<double> output) mutable
      {
        EXPECT_EQ(input.size(), output.size());
        for (size_t i = 0; i < input.size(); ++i)
        {
          seen.push_back(input[i]);
          output[i] = sum += input[i];
        }
      };
    };
  }
};

// Returns its input. Counts update() calls over all of its copies.
struct CountingLast
{
  int* updates;
  double last = std::nan("");

  void update(double v)
  {
    ++*updates;
    last = v;
  }
  double value() const { return last; }
  void reset() { last = std::nan(""); }
};

template <typename T>
Values wholeHistory(const T& indicator, const Values& input)
{
  if constexpr (std::is_same_v<T, MACD>)
  {
    return indicator.compute(input).line;
  }
  else if constexpr (std::is_same_v<T, Bollinger>)
  {
    return indicator.compute(input).middle;
  }
  else
  {
    return indicator.compute(input);
  }
}

// Bars arrive by setBars() and then by step(), with a varying number of steps
// between reads.
template <typename T>
void checkAgainstWholeHistory(const T& indicator, size_t seeded)
{
  const auto bars = randomBars(120);
  const std::span<const Bar> all(bars);
  constexpr BarField kSources[] = {BarField::Close, BarField::High, BarField::Low,
                                   BarField::Volume};
  IndicatorGraph g;
  for (BarField source : kSources)
  {
    g.addIndicator("node" + std::to_string(static_cast<int>(source)), indicator, source);
  }
  if (seeded > 0)
  {
    g.setBars(0, all.first(seeded));
  }

  constexpr size_t kStepsBetweenReads[] = {1, 1, 2, 5};
  size_t count = seeded;
  for (size_t read = 0; count < bars.size(); ++read)
  {
    for (size_t i = 0; i < kStepsBetweenReads[read % 4] && count < bars.size(); ++i)
    {
      g.step(0, bars[count++]);
    }
    for (BarField source : kSources)
    {
      const auto node = "node" + std::to_string(static_cast<int>(source));
      const auto expected = wholeHistory(indicator, seriesOf(all.first(count), source));
      ASSERT_TRUE(same(g.require(0, node), expected)) << node << " after " << count << " bars";
      ASSERT_TRUE(same({g.current(0, node)}, {expected.back()}));
    }
  }
}

template <typename T, typename... A>
void checkRow(std::type_identity<void(A...)> sig, const char* snake)
{
  if constexpr (requires(T t) { t.update(0.0); })
  {
    SCOPED_TRACE(snake);
    const auto indicator =
        cases::construct<T>(sig, std::index_sequence_for<A...>{}, cases::kCases.at(snake));
    checkAgainstWholeHistory(*indicator, 0);
    checkAgainstWholeHistory(*indicator, 50);
  }
}

std::string errorCode(const std::function<void()>& fn)
{
  try
  {
    fn();
  }
  catch (const LrvxError& e)
  {
    return e.code();
  }
  return "no error";
}

}  // namespace

TEST(IndicatorGraphStreaming, EveryIndicatorGivesTheValuesOfItsWholeHistory){
#define LRVX_INDICATOR(Cls, snake, Kind, Args) \
  checkRow<Cls>(std::type_identity<void Args>{}, #snake);
#include "lrvx/indicator/registry.def"
#undef LRVX_INDICATOR
}

TEST(IndicatorGraphStreaming, FieldsAndSourcesFollowTheirOwnSeries)
{
  const auto bars = randomBars(12);
  const std::span<const Bar> all(bars);
  int updates = 0;
  IndicatorGraph g;
  g.addIndicator("default", CountingLast{&updates});
  g.addIndicator("close", CountingLast{&updates}, BarField::Close);
  g.addIndicator("high", CountingLast{&updates}, BarField::High);
  g.addIndicator("low", CountingLast{&updates}, BarField::Low);
  g.addIndicator("volume", CountingLast{&updates}, BarField::Volume);

  const auto check = [&](std::span<const Bar> expected)
  {
    SCOPED_TRACE(expected.size());
    const auto close = seriesOf(expected, BarField::Close);
    const auto high = seriesOf(expected, BarField::High);
    const auto low = seriesOf(expected, BarField::Low);
    const auto volume = seriesOf(expected, BarField::Volume);
    EXPECT_TRUE(same(g.field(0, BarField::Close), close));
    EXPECT_TRUE(same(g.field(0, BarField::High), high));
    EXPECT_TRUE(same(g.field(0, BarField::Low), low));
    EXPECT_TRUE(same(g.field(0, BarField::Volume), volume));
    EXPECT_TRUE(same(g.close(0), close));
    EXPECT_TRUE(same(g.high(0), high));
    EXPECT_TRUE(same(g.low(0), low));
    EXPECT_TRUE(same(g.volume(0), volume));
    EXPECT_TRUE(same(g.require(0, "default"), close));
    EXPECT_TRUE(same(g.require(0, "close"), close));
    EXPECT_TRUE(same(g.require(0, "high"), high));
    EXPECT_TRUE(same(g.require(0, "low"), low));
    EXPECT_TRUE(same(g.require(0, "volume"), volume));
  };

  check({});
  g.setBars(0, all.first(5));
  check(all.first(5));
  g.step(0, bars[5]);
  check(all.first(6));
  g.step(0, bars[6]);
  g.step(0, bars[7]);
  check(all.first(8));
}

TEST(IndicatorGraphStreaming, SeriesAreExtendedByStepAndNotBuiltAgain)
{
  const auto bars = randomBars(4);
  IndicatorGraph g;
  for (BarField field : {BarField::Close, BarField::High, BarField::Low, BarField::Volume})
  {
    g.setBars(0, std::span<const Bar>(bars).first(3));
    // A mark left in the series is gone if step() makes the graph build it anew.
    const_cast<double&>(g.field(0, field)[0]) = -1.0;
    g.step(0, bars[3]);
    auto expected = seriesOf(bars, field);
    expected[0] = -1.0;
    EXPECT_TRUE(same(g.field(0, field), expected));
  }
}

TEST(IndicatorGraphStreaming, EachBarIsComputedOnceHoweverTheNodeIsRead)
{
  int updates = 0;
  SumLog log;
  IndicatorGraph g;
  g.addIndicator("last", CountingLast{&updates});
  g.addIndicator("sum", log.node());
  g.addNode("double_sum", {"sum"},
            [](IndicatorGraph& graph, SymbolId sym)
            {
              Values out = *graph.get(sym, "sum");
              for (double& v : out)
              {
                v *= 2.0;
              }
              return out;
            });

  Values closes(1000, 1.0);
  g.setBars(0, closeBars(closes));
  g.require(0, "last");
  g.require(0, "sum");
  EXPECT_EQ(updates, 1000);
  EXPECT_TRUE(same(log.seen, closes));

  updates = 0;
  log.seen.clear();
  Values stepped;
  for (int i = 0; i < 20; ++i)
  {
    const double close = 2.0 + i;
    g.step(0, closeBar(close));
    stepped.push_back(close);
    if (i % 4 == 3)
    {
      // Several steps since the last read, then several reads.
      g.current(0, "last");
      g.require(0, "last");
      g.require(0, "double_sum");
      g.current(0, "sum");
      g.require(0, "sum");
      EXPECT_EQ(updates, i + 1);
      EXPECT_TRUE(same(log.seen, stepped));
    }
  }
  EXPECT_EQ(log.starts, 1);
}

TEST(IndicatorGraphStreaming, NodesStartAgainWhenTheHistoryIsReplacedOrDropped)
{
  const Values before = {1, 2, 3, 4, 5, 6};
  const Values other = {10, 20, 30};

  struct Case
  {
    const char* name;
    std::function<void(IndicatorGraph&)> act;
    Values after;
    bool everySymbol;
    Values otherAfter;
  };
  const auto setBars = [](Values closes)
  { return [closes](IndicatorGraph& g)
    { g.setBars(0, closeBars(closes)); }; };
  const Case kCases[] = {
      {"setBars, fewer bars", setBars({7, 8}), {7, 8}, false, other},
      {"setBars, as many bars", setBars({7, 8, 9, 7, 8, 9}), {7, 8, 9, 7, 8, 9}, false, other},
      {"setBars, more bars", setBars({9, 8, 7, 6, 5, 4, 3, 2}), {9, 8, 7, 6, 5, 4, 3, 2}, false, other},
      {"invalidate", [](IndicatorGraph& g)
       { g.invalidate(0); },
       before, false, other},
      {"invalidateAll", [](IndicatorGraph& g)
       { g.invalidateAll(); },
       before, true, other},
      {"reset", [](IndicatorGraph& g)
       { g.reset(0); },
       {},
       false,
       other},
      {"resetAll", [](IndicatorGraph& g)
       { g.resetAll(); },
       {},
       true,
       {}},
  };

  for (const Case& c : kCases)
  {
    SCOPED_TRACE(c.name);
    SumLog log;
    IndicatorGraph g;
    g.addIndicator("sum", log.node());
    g.setBars(0, closeBars(before));
    g.setBars(1, closeBars(other));
    g.require(0, "sum");
    g.require(1, "sum");
    EXPECT_EQ(log.starts, 2);

    c.act(g);
    EXPECT_EQ(g.get(0, "sum"), nullptr);
    EXPECT_EQ(g.get(1, "sum") == nullptr, c.everySymbol);

    // Bring the symbol back to the number of bars it had, so nothing can be
    // told from the count alone.
    Values closes = c.after;
    while (closes.size() < before.size())
    {
      closes.push_back(100.0 + static_cast<double>(closes.size()));
      g.step(0, closeBar(closes.back()));
    }
    EXPECT_EQ(g.get(0, "sum"), nullptr);
    log.seen.clear();
    EXPECT_TRUE(same(g.require(0, "sum"), runningSum(closes)));
    EXPECT_TRUE(same(g.close(0), closes));
    EXPECT_TRUE(same(log.seen, closes));
    EXPECT_EQ(log.starts, 3);

    Values otherCloses = c.otherAfter;
    otherCloses.push_back(40.0);
    g.step(1, closeBar(40.0));
    log.seen.clear();
    EXPECT_TRUE(same(g.require(1, "sum"), runningSum(otherCloses)));
    EXPECT_TRUE(same(log.seen, c.everySymbol ? otherCloses : Values{40.0}));
    EXPECT_EQ(log.starts, c.everySymbol ? 4 : 3);
  }
}

TEST(IndicatorGraphStreaming, SymbolsAdvanceIndependently)
{
  const auto bars = randomBars(60);
  IndicatorGraph g;
  g.addIndicator("ema", EMA(4));
  std::vector<Bar> fed[2];
  for (size_t i = 0; i < bars.size(); ++i)
  {
    const SymbolId sym = i % 3 == 0 ? 1 : 0;
    const SymbolId idle = 1 - sym;
    g.require(idle, "ema");
    g.step(sym, bars[i]);
    fed[sym].push_back(bars[i]);
    EXPECT_NE(g.get(idle, "ema"), nullptr);
    for (SymbolId s : {sym, idle})
    {
      ASSERT_TRUE(same(g.require(s, "ema"), EMA(4).compute(seriesOf(fed[s], BarField::Close))))
          << "symbol " << s << " after bar " << i;
    }
  }
}

TEST(IndicatorGraphStreaming, StateOfThePassedIndicatorIsIgnored)
{
  const auto bars = randomBars(10);
  EMA warm(3);
  for (int i = 0; i < 20; ++i)
  {
    warm.update(1e6);
  }
  IndicatorGraph g;
  g.addIndicator("ema", warm);
  warm.update(2e6);

  const auto expected = EMA(3).compute(seriesOf(bars, BarField::Close));
  g.setBars(0, bars);
  EXPECT_TRUE(same(g.require(0, "ema"), expected));
  for (const Bar& b : bars)
  {
    g.step(1, b);
    g.require(1, "ema");
  }
  EXPECT_TRUE(same(g.require(1, "ema"), expected));
}

TEST(IndicatorGraphStreaming, GetReturnsOnlyAResultForTheLatestBar)
{
  SumLog log;
  IndicatorGraph g;
  g.addIndicator("sum", log.node());
  g.addNode("closes", {}, [](IndicatorGraph& graph, SymbolId sym)
            { return graph.close(sym); });
  g.setBars(0, closeBars({1, 2, 3}));

  for (const char* node : {"sum", "closes"})
  {
    SCOPED_TRACE(node);
    EXPECT_EQ(g.get(0, node), nullptr);
    const auto& result = g.require(0, node);
    EXPECT_EQ(g.get(0, node), &result);
    g.step(0, closeBar(4));
    EXPECT_EQ(g.get(0, node), nullptr);
    g.require(0, node);
    ASSERT_NE(g.get(0, node), nullptr);
    EXPECT_EQ(g.get(0, node)->size(), g.barCount(0));
  }
  EXPECT_EQ(g.get(0, "missing"), nullptr);
}

TEST(IndicatorGraphStreaming, RedefinedNodeTakesEffectAtTheNextComputation)
{
  const auto bars = randomBars(40);
  const std::span<const Bar> all(bars);
  using Define = std::function<void(IndicatorGraph&)>;
  using Expected = std::function<Values(std::span<const Bar>)>;
  struct Definition
  {
    const char* name;
    Define define;
    Expected expected;
  };
  const Definition kDefinitions[] = {
      {"SMA(3) of close", [](IndicatorGraph& g)
       { g.addIndicator("x", SMA(3)); },
       [](std::span<const Bar> b)
       { return SMA(3).compute(seriesOf(b, BarField::Close)); }},
      {"SMA(5) of close", [](IndicatorGraph& g)
       { g.addIndicator("x", SMA(5)); },
       [](std::span<const Bar> b)
       { return SMA(5).compute(seriesOf(b, BarField::Close)); }},
      {"SMA(3) of high", [](IndicatorGraph& g)
       { g.addIndicator("x", SMA(3), BarField::High); },
       [](std::span<const Bar> b)
       { return SMA(3).compute(seriesOf(b, BarField::High)); }},
      {"function", [](IndicatorGraph& g)
       { g.addNode("x", {"volume"}, [](IndicatorGraph& graph, SymbolId sym)
                   { return *graph.get(sym, "volume"); }); },
       [](std::span<const Bar> b)
       { return seriesOf(b, BarField::Volume); }},
  };

  for (const auto& first : kDefinitions)
  {
    for (const auto& second : kDefinitions)
    {
      SCOPED_TRACE(std::string(first.name) + ", then " + second.name);
      IndicatorGraph g;
      g.addNode("volume", {}, [](IndicatorGraph& graph, SymbolId sym)
                { return graph.volume(sym); });
      first.define(g);
      g.setBars(0, all.first(30));
      g.setBars(1, all.first(30));
      g.require(0, "x");

      second.define(g);
      EXPECT_EQ(g.get(0, "x"), nullptr);
      EXPECT_TRUE(same(g.require(0, "x"), second.expected(all.first(30))));
      EXPECT_TRUE(same(g.require(1, "x"), second.expected(all.first(30))));

      for (size_t count = 31; count <= 33; ++count)
      {
        g.step(0, bars[count - 1]);
        EXPECT_EQ(g.get(0, "x"), nullptr);
        EXPECT_TRUE(same(g.require(0, "x"), second.expected(all.first(count))));
      }
    }
  }
}

TEST(IndicatorGraphStreaming, NodeStartsAgainAfterAnException)
{
  int starts = 0;
  double refused = 0.0;
  IndicatorGraph g;
  g.addIndicator("sum",
                 [&]() -> ExtendFn
                 {
                   ++starts;
                   return [&, sum = 0.0](std::span<const double> input,
                                         std::span<double> output) mutable
                   {
                     for (size_t i = 0; i < input.size(); ++i)
                     {
                       if (input[i] == refused)
                       {
                         throw std::runtime_error("refused");
                       }
                       output[i] = sum += input[i];
                     }
                   };
                 });

  Values closes = {1, 2, 3};
  g.setBars(0, closeBars(closes));
  g.require(0, "sum");

  // Throws in the middle of the new bars, after the state has moved past 4.
  refused = 5.0;
  for (double close : {4.0, 5.0, 6.0})
  {
    closes.push_back(close);
    g.step(0, closeBar(close));
  }
  EXPECT_THROW(g.require(0, "sum"), std::runtime_error);
  EXPECT_EQ(g.get(0, "sum"), nullptr);
  EXPECT_TRUE(std::isnan(g.current(0, "sum")));

  refused = 0.0;
  const int startsBefore = starts;
  EXPECT_TRUE(same(g.require(0, "sum"), runningSum(closes)));
  EXPECT_EQ(starts, startsBefore + 1);

  closes.push_back(7.0);
  g.step(0, closeBar(7.0));
  EXPECT_EQ(g.current(0, "sum"), 28.0);
  EXPECT_TRUE(same(g.require(0, "sum"), runningSum(closes)));
  EXPECT_EQ(starts, startsBefore + 1);
}

TEST(IndicatorGraphStreaming, FunctionNodesComputeWholeOverIndicatorNodes)
{
  const auto bars = randomBars(30);
  const std::span<const Bar> all(bars);
  std::vector<size_t> lengths;
  IndicatorGraph g;
  g.addIndicator("ema", EMA(3));
  g.addIndicator("highest", Highest(5), BarField::High);
  g.addNode("slope", {"ema"},
            [&lengths](IndicatorGraph& graph, SymbolId sym)
            {
              const Values& ema = *graph.get(sym, "ema");
              lengths.push_back(ema.size());
              return Slope(1).compute(ema);
            });
  g.addNode("gap", {},
            [](IndicatorGraph& graph, SymbolId sym)
            {
              const Values& ema = graph.require(sym, "ema");
              const Values& highest = graph.require(sym, "highest");
              Values out(ema.size());
              for (size_t i = 0; i < out.size(); ++i)
              {
                out[i] = highest[i] - ema[i];
              }
              return out;
            });

  std::vector<size_t> expectedLengths;
  for (size_t count = 1; count <= bars.size(); ++count)
  {
    g.step(0, bars[count - 1]);
    if (count % 3 == 0)
    {
      g.require(0, "ema");
    }
    const auto ema = EMA(3).compute(seriesOf(all.first(count), BarField::Close));
    const auto highest = Highest(5).compute(seriesOf(all.first(count), BarField::High));
    Values gap(count);
    for (size_t i = 0; i < count; ++i)
    {
      gap[i] = highest[i] - ema[i];
    }
    ASSERT_TRUE(same(g.require(0, "gap"), gap)) << count << " bars";
    ASSERT_TRUE(same(g.require(0, "slope"), Slope(1).compute(ema))) << count << " bars";
    g.require(0, "slope");
    expectedLengths.push_back(count);
  }
  EXPECT_EQ(lengths, expectedLengths);
}

TEST(IndicatorGraphStreaming, ResultsStayInPlaceWhileOtherNodesAreComputed)
{
  const auto bars = randomBars(20);
  IndicatorGraph g;
  g.setBars(0, bars);
  g.addIndicator("ema", EMA(3));
  const Values* ema = &g.require(0, "ema");
  const Values* close = &g.close(0);
  for (size_t i = 1; i <= 100; ++i)
  {
    const auto name = "sma" + std::to_string(i);
    g.addIndicator(name, SMA(i), BarField::Low);
    g.require(0, name);
    g.step(static_cast<SymbolId>(i), bars[0]);
    g.high(static_cast<SymbolId>(i));
  }
  EXPECT_EQ(g.get(0, "ema"), ema);
  EXPECT_EQ(&g.close(0), close);
}

TEST(IndicatorGraphStreaming, ErrorsAndMissingBarsLeaveTheGraphUsable)
{
  SumLog log;
  IndicatorGraph g;
  g.addIndicator("sum", log.node());
  const auto first = [](IndicatorGraph& graph, SymbolId sym)
  { return *graph.get(sym, "sum"); };
  g.addNode("a", {"sum", "b"}, first);
  g.addNode("b", {"a"}, first);
  g.addNode("orphan", {"sum", "missing"}, first);

  EXPECT_TRUE(g.require(0, "sum").empty());
  EXPECT_TRUE(std::isnan(g.current(0, "sum")));

  Values closes;
  for (double close : {1.0, 2.0, 3.0})
  {
    closes.push_back(close);
    g.step(0, closeBar(close));
    EXPECT_EQ(errorCode([&]
                        { g.require(0, "missing"); }),
              "E_GRAPH_001");
    EXPECT_EQ(errorCode([&]
                        { g.require(0, "orphan"); }),
              "E_GRAPH_001");
    EXPECT_EQ(errorCode([&]
                        { g.require(0, "a"); }),
              "E_GRAPH_002");
    EXPECT_EQ(errorCode([&]
                        { g.current(0, "missing"); }),
              "E_GRAPH_001");
    EXPECT_EQ(errorCode([&]
                        { g.current(0, "a"); }),
              "E_GRAPH_002");
    EXPECT_TRUE(same(g.require(0, "sum"), runningSum(closes)));
  }

  // An indicator node has no dependencies, whatever its name had before.
  g.addIndicator("b", log.node());
  g.addIndicator("orphan", log.node());
  EXPECT_TRUE(same(g.require(0, "a"), runningSum(closes)));
  EXPECT_TRUE(same(g.require(0, "orphan"), runningSum(closes)));
}

TEST(IndicatorGraphStreaming, CopiedGraphContinuesOnItsOwn)
{
  const auto bars = randomBars(12);
  const std::span<const Bar> all(bars);
  IndicatorGraph g;
  g.addIndicator("ema", EMA(3));
  g.setBars(0, all.first(10));
  g.require(0, "ema");

  IndicatorGraph copy = g;
  g.step(0, bars[10]);
  g.require(0, "ema");
  copy.step(0, bars[11]);

  auto expected = std::vector<Bar>(bars.begin(), bars.begin() + 10);
  expected.push_back(bars[11]);
  EXPECT_TRUE(same(copy.require(0, "ema"), EMA(3).compute(seriesOf(expected, BarField::Close))));
  EXPECT_TRUE(same(g.require(0, "ema"), EMA(3).compute(seriesOf(all.first(11), BarField::Close))));
}

TEST(IndicatorGraphStreaming, NodeMayLoadTheBarsItself)
{
  IndicatorGraph g;
  g.addNode("load", {}, [](IndicatorGraph& graph, SymbolId sym)
            {
              graph.setBars(sym, closeBars({1, 2, 3}));
              return graph.close(sym); });
  g.addNode("twice", {"load"}, [](IndicatorGraph& graph, SymbolId sym)
            {
              const Values* load = graph.get(sym, "load");
              return load == nullptr ? Values{} : Values{load->back() * 2}; });
  EXPECT_EQ(g.require(0, "twice"), Values{6});
  ASSERT_NE(g.get(0, "load"), nullptr);
  EXPECT_EQ(*g.get(0, "load"), (Values{1, 2, 3}));
}

TEST(IndicatorGraphStreaming, NewBarsDropEveryResultOfTheSymbolAndNothingOfAnother)
{
  constexpr BarField kFields[] = {BarField::Close, BarField::High, BarField::Low, BarField::Volume};
  IndicatorGraph g;
  for (int i = 0; i < 4; ++i)
  {
    g.addIndicator("n" + std::to_string(i), Highest(1), kFields[i]);
  }
  g.addNode("f", {}, [](IndicatorGraph& graph, SymbolId sym)
            { return graph.close(sym); });
  const char* kNodes[] = {"n0", "n1", "n2", "n3", "f"};
  g.setBars(1, equalBars({1, 2, 3}));
  g.setBars(257, equalBars({4, 5, 6}));
  for (SymbolId sym : {1u, 257u})
  {
    for (const char* node : kNodes)
    {
      g.require(sym, node);
    }
  }
  for (BarField f : kFields)
  {
    const_cast<double&>(g.field(1, f)[0]) = -1.0;  // lost if the series is built again
  }

  g.setBars(257, equalBars({7, 8, 9}));
  for (const char* node : kNodes)
  {
    EXPECT_EQ(g.get(257, node), nullptr) << node;
    EXPECT_NE(g.get(1, node), nullptr) << node;
    EXPECT_EQ(g.require(257, node), (Values{7, 8, 9})) << node;
  }
  for (BarField f : kFields)
  {
    EXPECT_EQ(g.field(257, f), (Values{7, 8, 9}));
    EXPECT_EQ(g.field(1, f), (Values{-1, 2, 3}));
  }
}

TEST(IndicatorGraphStreaming, FunctionResultOfAnyLengthIsKeptUntilTheNextBar)
{
  int calls = 0;
  IndicatorGraph g;
  g.addNode("last", {}, [&](IndicatorGraph& graph, SymbolId sym)
            { ++calls; return Values{graph.close(sym).back()}; });
  g.setBars(0, closeBars({1, 2, 3}));
  g.require(0, "last");
  g.require(0, "last");
  EXPECT_EQ(calls, 1);
  ASSERT_NE(g.get(0, "last"), nullptr);
  EXPECT_EQ(*g.get(0, "last"), Values{3});
  g.step(0, closeBar(4));
  EXPECT_EQ(g.require(0, "last"), Values{4});
}

TEST(IndicatorGraphStreaming, FailureWithoutBarsLeavesNoResult)
{
  IndicatorGraph g;
  g.addNode("function", {}, [](IndicatorGraph&, SymbolId) -> Values
            { throw std::runtime_error("no bars"); });
  g.addIndicator("start", []() -> ExtendFn
                 { throw std::runtime_error("no parameters"); });
  for (const char* node : {"function", "start"})
  {
    EXPECT_THROW(g.require(0, node), std::runtime_error) << node;
    EXPECT_EQ(g.get(0, node), nullptr) << node;
    EXPECT_THROW(g.require(0, node), std::runtime_error) << node;
  }
}

TEST(IndicatorGraphStreaming, NodeStartsAgainAfterAnyThrow)
{
  bool fail = true;
  IndicatorGraph g;
  g.addIndicator("sum", [&]() -> ExtendFn
                 { return [&, sum = 0.0](std::span<const double> in, std::span<double> out) mutable
                   {
                     for (size_t i = 0; i < in.size(); ++i)
                     {
                       out[i] = sum += in[i];
                       if (fail)
                       {
                         throw 1;
                       }
                     } }; });
  g.setBars(0, closeBars({1, 2, 3}));
  EXPECT_THROW(g.require(0, "sum"), int);
  fail = false;
  EXPECT_EQ(g.require(0, "sum"), (Values{1, 3, 6}));
}

TEST(IndicatorGraphStreaming, CurrentIsNanWhenAFunctionFailsOnALaterBar)
{
  bool fail = false;
  IndicatorGraph g;
  g.addNode("f", {}, [&](IndicatorGraph& graph, SymbolId sym)
            { if (fail) { throw std::runtime_error("x"); } return graph.close(sym); });
  g.step(0, closeBar(1));
  EXPECT_EQ(g.current(0, "f"), 1.0);
  g.step(0, closeBar(2));
  fail = true;
  EXPECT_TRUE(std::isnan(g.current(0, "f")));
  EXPECT_EQ(g.get(0, "f"), nullptr);
}

TEST(IndicatorGraphStreaming, NodeRedefinedMoreThanOnce)
{
  const Values closes = {5, 1, 4, 2, 8, 3, 9, 7};
  IndicatorGraph g;
  g.setBars(0, closeBars(closes));
  g.addIndicator("x", Highest(1));
  g.require(0, "x");
  for (size_t period : {2, 3, 4})
  {
    g.addNode("x", {}, [](IndicatorGraph& graph, SymbolId sym)
              { return graph.close(sym); });
    g.addIndicator("x", SMA(period));
    g.step(0, closeBar(6));
    const auto expected = SMA(period).compute(g.close(0));
    EXPECT_EQ(g.require(0, "x").back(), expected.back()) << period;
    EXPECT_EQ(g.require(0, "x")[period - 1], expected[period - 1]) << period;
  }
  for (size_t period : {5, 6})
  {
    g.addIndicator("x", SMA(period));
    g.step(0, closeBar(6));
    EXPECT_EQ(g.require(0, "x")[period - 1], SMA(period).compute(g.close(0))[period - 1]) << period;
  }
}

TEST(IndicatorGraphStreaming, HistoryIsCutToItsLastBars)
{
  Values closes(5000);
  for (size_t i = 0; i < closes.size(); ++i)
  {
    closes[i] = static_cast<double>(i + 1);
  }
  IndicatorGraph g;
  g.addIndicator("x", Highest(2));
  g.setBars(0, closeBars(closes));
  g.require(0, "x");
  g.setBars(0, g.bars(0).last(3000));
  EXPECT_EQ(g.close(0), Values(closes.begin() + 2000, closes.end()));

  EXPECT_EQ(g.require(0, "x").size(), 3000u);
  EXPECT_EQ(g.require(0, "x")[1], 2002.0);
}

TEST(IndicatorGraphStreaming, SettingNoBarsClearsTheHistory)
{
  IndicatorGraph g;
  g.addIndicator("x", Highest(1));
  g.setBars(0, closeBars({1, 2}));
  g.require(0, "x");
  g.setBars(0, {});
  EXPECT_EQ(g.barCount(0), 0u);
  EXPECT_TRUE(g.require(0, "x").empty());
  EXPECT_TRUE(g.close(0).empty());
}

TEST(IndicatorGraphStreaming, NodeMayReadItselfForAnotherSymbol)
{
  IndicatorGraph g;
  g.addNode("relative", {}, [](IndicatorGraph& graph, SymbolId sym)
            {
              Values out = graph.close(sym);
              if (sym != 0)
              {
                const Values& base = graph.require(0, "relative");
                for (size_t i = 0; i < out.size(); ++i) { out[i] /= base[i]; }
              }
              return out; });
  g.step(0, closeBar(2));
  g.step(1, closeBar(8));
  EXPECT_EQ(g.require(1, "relative"), Values{4});
}

TEST(IndicatorGraphStreaming, IndicatorThatReadsItselfIsACycle)
{
  IndicatorGraph g;
  g.addIndicator("x", [&g]() -> ExtendFn
                 { return [&g](std::span<const double>, std::span<double>)
                   { g.require(0, "x"); }; });
  g.step(0, closeBar(1));
  EXPECT_EQ(errorCode([&]
                      { g.require(0, "x"); }),
            "E_GRAPH_002");
  EXPECT_EQ(g.get(0, "x"), nullptr);
}

TEST(IndicatorGraphStreaming, AStepDoesNotCopyTheHistory)
{
  const double* given = nullptr;
  IndicatorGraph g;
  g.addIndicator("x", [&]() -> ExtendFn
                 { return [&](std::span<const double> in, std::span<double>)
                   { given = in.data(); }; });
  g.setBars(0, closeBars(Values(1000, 1.0)));
  g.require(0, "x");
  const void* at[3] = {};
  int moves[3] = {};
  for (int i = 0; i < 1000; ++i)
  {
    g.step(0, closeBar(2));
    const Values& x = g.require(0, "x");
    ASSERT_EQ(given, &g.close(0).back());  // the graph's own series, not a copy of it
    const void* now[3] = {g.bars(0).data(), g.close(0).data(), x.data()};
    for (int k = 0; k < 3; ++k)
    {
      moves[k] += now[k] != at[k];
      at[k] = now[k];
    }
  }
  for (int m : moves)
  {
    EXPECT_LE(m, 10);  // the storage grows by doubling
  }
}
