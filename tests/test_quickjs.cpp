#include "js_bindings.h"
#include "js_engine.h"
#include "js_executor.h"
#include "js_strategy.h"

#include "lrvx/backtest/backtest_result.h"
#include "lrvx/backtest/backtest_runner.h"
#include "lrvx/backtest/simulated_clock.h"
#include "lrvx/backtest/simulated_executor.h"
#include "lrvx/book/events/book_update_event.h"
#include "lrvx/capi/bridge_strategy.h"
#include "lrvx/capi/lrvx_capi.h"
#include "lrvx/replay/recording_metadata.h"
#include "lrvx/testing/comma_locale.h"

#include "support/streaming_indicator_cases.h"

#include <gtest/gtest.h>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory_resource>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <sys/resource.h>
#include <csignal>
#endif

using namespace lrvx;

// A stand-in for the library's own lrvx_capi_abi_version, so a test can
// construct the header/library skew registerLrvxBindings refuses. One
// build tree has one version, and the refusal path is unreachable without
// this; the executable's definition satisfies the reference liblrvx_capi
// leaves undefined, including the one inside js_bindings.cpp.
namespace
{
uint32_t g_reportedAbiVersion = LRVX_CAPI_ABI_VERSION;

class ReportedAbiVersion
{
 public:
  explicit ReportedAbiVersion(uint32_t version) : _saved(g_reportedAbiVersion)
  {
    g_reportedAbiVersion = version;
  }
  ~ReportedAbiVersion() { g_reportedAbiVersion = _saved; }

  ReportedAbiVersion(const ReportedAbiVersion&) = delete;
  ReportedAbiVersion& operator=(const ReportedAbiVersion&) = delete;

 private:
  uint32_t _saved;
};
}  // namespace

extern "C" uint32_t lrvx_capi_abi_version(void)
{
  return g_reportedAbiVersion;
}

// ============================================================
// Unit tests — engine basics
// ============================================================

TEST(JsEngineTest, CreateAndEval)
{
  LrvxJsEngine engine;
  EXPECT_TRUE(engine.eval("var x = 1 + 2;"));
}

TEST(JsEngineTest, EvalError)
{
  LrvxJsEngine engine;
  EXPECT_FALSE(engine.eval("throw new Error('test error');"));
  auto msg = engine.getErrorMessage();
  EXPECT_TRUE(msg.find("test error") != std::string::npos);
}

TEST(JsEngineTest, GlobalProperty)
{
  LrvxJsEngine engine;
  EXPECT_TRUE(engine.eval("var testVal = 42;"));

  JSValue val = engine.getGlobalProperty("testVal");
  int32_t result = 0;
  JS_ToInt32(engine.context(), &result, val);
  EXPECT_EQ(result, 42);
  JS_FreeValue(engine.context(), val);
}

TEST(JsEngineTest, BindingsRegister)
{
  LrvxJsEngine engine;
  registerLrvxBindings(engine.context());

  JSValue fn = engine.getGlobalProperty("__lrvx_emit_market_buy");
  EXPECT_TRUE(JS_IsFunction(engine.context(), fn));
  JS_FreeValue(engine.context(), fn);

  // console.log should exist
  JSValue console = engine.getGlobalProperty("console");
  EXPECT_FALSE(JS_IsUndefined(console));
  JS_FreeValue(engine.context(), console);
}

TEST(JsEngineTest, SMA)
{
  LrvxJsEngine engine;
  EXPECT_TRUE(engine.eval(R"(
    class SMA {
      constructor(period) { this._period = period; this._count = 0; this._sum = 0; this._value = 0; this._buffer = []; this._index = 0; }
      update(v) { if (this._count < this._period) { this._buffer.push(v); this._sum += v; this._count++; } else { this._sum -= this._buffer[this._index]; this._buffer[this._index] = v; this._sum += v; this._index = (this._index + 1) % this._period; } this._value = this._sum / this._count; return this._value; }
      get value() { return this._value; }
      get ready() { return this._count >= this._period; }
    }
    var sma = new SMA(3);
    sma.update(10); sma.update(20); sma.update(30);
    var ready = sma.ready;
    var avg = sma.value;
  )"));

  JSValue avg = engine.getGlobalProperty("avg");
  double avgVal = 0;
  JS_ToFloat64(engine.context(), &avgVal, avg);
  EXPECT_DOUBLE_EQ(avgVal, 20.0);
  JS_FreeValue(engine.context(), avg);

  JSValue ready = engine.getGlobalProperty("ready");
  EXPECT_TRUE(JS_ToBool(engine.context(), ready));
  JS_FreeValue(engine.context(), ready);
}

// ============================================================
// Helper: write a temp JS file
// ============================================================

class TempJsFile
{
 public:
  TempJsFile(const std::string& content)
  {
    _path = std::filesystem::temp_directory_path() / ("lrvx_test_" + std::to_string(counter_++) + ".js");
    std::ofstream f(_path);
    f << content;
  }
  ~TempJsFile() { std::filesystem::remove(_path); }
  std::string path() const { return _path.string(); }
  std::filesystem::path _path;
  static int counter_;
};
int TempJsFile::counter_ = 0;

// ============================================================
// Integration tests — full strategy lifecycle
// ============================================================

// An argument that is left out or undefined takes the documented default.
TEST(JsIntegrationTest, StatFunctionsFillInOmittedArguments)
{
  TempJsFile script(R"(
    var a = [1, 2, 3, 4, 5], b = [2, 3, 4, 5, 9];
    var ci = (...rest) => JSON.stringify(lrvx.bootstrapCI(a, ...rest));
    var p = (...rest) => lrvx.permutationTest(a, b, ...rest);

    var checks = {
      ciOneArgument: ci() === ci(0.95, 10000),
      ciTwoArguments: ci(0.8) === ci(0.8, 10000),
      ciUndefinedInTheMiddle: ci(undefined, 5000) === ci(0.95, 5000),
      ciAllUndefined: ci(undefined, undefined) === ci(0.95, 10000),
      ciUsesItsArguments: ci(0.5, 10000) !== ci(0.95, 10000),
      pLeftOut: p() === p(10000),
      pUndefined: p(undefined) === p(10000),
      pIsAProbability: p() > 0 && p() < 1,
    };
    var failed = Object.keys(checks).filter((name) => !checks[name]).join(", ");
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);

  JSContext* ctx = jsStrat.engine().context();
  JSValue value = jsStrat.engine().getGlobalProperty("failed");
  const char* failed = JS_ToCString(ctx, value);
  EXPECT_STREQ(failed, "");
  JS_FreeCString(ctx, failed);
  JS_FreeValue(ctx, value);
}

TEST(JsIntegrationTest, TargetsBindings)
{
  TempJsFile script(R"(
    var fr = lrvx.targets.future_return([100.0, 101.0, 99.0, 105.0, 110.0], 2);
    var fr0 = fr[0];
    var fr2 = fr[2];
    var fr_tail_nan = isNaN(fr[3]) && isNaN(fr[4]);

    var constClose = [];
    for (var i = 0; i < 20; i++) constClose.push(100.0);
    var vol = lrvx.targets.future_ctc_volatility(constClose, 5);
    var vol0 = vol[0];

    var lin = [];
    for (var i = 0; i < 20; i++) lin.push(100.0 + 0.5 * i);
    var sl = lrvx.targets.future_linear_slope(lin, 4);
    var sl0 = sl[0];
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);

  auto getNum = [&](const char* name)
  {
    JSValue v = jsStrat.engine().getGlobalProperty(name);
    double d = 0;
    JS_ToFloat64(jsStrat.engine().context(), &d, v);
    JS_FreeValue(jsStrat.engine().context(), v);
    return d;
  };

  EXPECT_NEAR(getNum("fr0"), 99.0 / 100.0 - 1.0, 1e-12);
  EXPECT_NEAR(getNum("fr2"), 110.0 / 99.0 - 1.0, 1e-12);
  EXPECT_NEAR(getNum("vol0"), 0.0, 1e-12);
  EXPECT_NEAR(getNum("sl0"), 0.5, 1e-12);

  JSValue tail = jsStrat.engine().getGlobalProperty("fr_tail_nan");
  EXPECT_TRUE(JS_ToBool(jsStrat.engine().context(), tail));
  JS_FreeValue(jsStrat.engine().context(), tail);
}

TEST(JsEngineTest, AdfBindingExposed)
{
  LrvxJsEngine engine;
  registerLrvxBindings(engine.context());

  // Build a deterministic random walk and call __lrvx_indicator_adf.
  EXPECT_TRUE(engine.eval(R"(
    var n = 200;
    var seed = 42;
    function rand() { seed = (seed * 1103515245 + 12345) & 0x7fffffff; return ((seed + 1) / 0x80000000); }
    function gauss() {
      var u1 = rand();
      var u2 = rand();
      return Math.sqrt(-2 * Math.log(u1)) * Math.cos(2 * Math.PI * u2);
    }
    var walk = [0];
    for (var i = 1; i < n; ++i) walk.push(walk[i-1] + gauss());
    var r = __lrvx_indicator_adf(walk, 4, "c");
    var test_stat = r.test_stat;
    var p_value = r.p_value;
    var used_lag = r.used_lag;
  )"));

  JSValue ts = engine.getGlobalProperty("test_stat");
  double tsVal = 0;
  JS_ToFloat64(engine.context(), &tsVal, ts);
  JS_FreeValue(engine.context(), ts);
  EXPECT_TRUE(std::isfinite(tsVal));

  JSValue ul = engine.getGlobalProperty("used_lag");
  uint32_t ulVal = 0;
  JS_ToUint32(engine.context(), &ulVal, ul);
  JS_FreeValue(engine.context(), ul);
  EXPECT_LE(ulVal, 4u);
}

TEST(JsIntegrationTest, AutoCorrelationBindings)
{
  TempJsFile script(R"(
    var linear = [];
    for (var i = 0; i < 50; ++i) linear.push(5.0 + 0.7 * i);

    // Batch: AutoCorrelation.compute / __lrvx_indicator_autocorrelation.
    var ac = AutoCorrelation.compute(linear, 10, 1);
    var batch_at_10 = ac[10];
    var warmup_nan = isNaN(ac[9]);

    // Streaming class.
    var stream = new AutoCorrelation(10, 1);
    var lastStream = NaN;
    for (var j = 0; j < linear.length; ++j) {
      lastStream = stream.update(linear[j]);
    }
    var stream_eq_batch = Math.abs(lastStream - ac[ac.length - 1]) < 1e-9;
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);

  auto* ctx = jsStrat.engine().context();

  JSValue v = jsStrat.engine().getGlobalProperty("batch_at_10");
  double d = 0;
  JS_ToFloat64(ctx, &d, v);
  JS_FreeValue(ctx, v);
  EXPECT_NEAR(d, 1.0, 1e-10);

  JSValue w = jsStrat.engine().getGlobalProperty("warmup_nan");
  EXPECT_TRUE(JS_ToBool(ctx, w));
  JS_FreeValue(ctx, w);

  JSValue eq = jsStrat.engine().getGlobalProperty("stream_eq_batch");
  EXPECT_TRUE(JS_ToBool(ctx, eq));
  JS_FreeValue(ctx, eq);
}

// Integer arguments below a registry indicator's floor (lrvx/indicator/params.h)
// are refused by the constructor (the C handle is not created) and by the
// batch call (the C function writes nothing and records E_IND_001), each as
// a TypeError with the reason; at the floor both work.
TEST(JsIntegrationTest, IndicatorArgumentsBelowTheFloorThrow)
{
  TempJsFile script(R"(
    var d = []; var h = []; var l = []; var o = [];
    for (var i = 0; i < 40; ++i) { var x = 100 + Math.sin(i) * 3 + i * 0.1; d.push(x); h.push(x + 1); l.push(x - 1); o.push(x + 0.2); }
    // [label, construct below the floor, batch below the floor, batch at the floor]
    var cases = [
      ['SMA', function () { return new SMA(0); }, function () { return SMA.compute(d, 0); }, function () { return SMA.compute(d, 1); }],
      ['EMA', function () { return new EMA(0); }, function () { return EMA.compute(d, 0); }, function () { return EMA.compute(d, 1); }],
      ['RMA', function () { return new RMA(0); }, function () { return RMA.compute(d, 0); }, function () { return RMA.compute(d, 1); }],
      ['RSI', function () { return new RSI(0); }, function () { return RSI.compute(d, 0); }, function () { return RSI.compute(d, 1); }],
      ['DEMA', function () { return new DEMA(0); }, function () { return DEMA.compute(d, 0); }, function () { return DEMA.compute(d, 1); }],
      ['TEMA', function () { return new TEMA(0); }, function () { return TEMA.compute(d, 0); }, function () { return TEMA.compute(d, 1); }],
      ['Slope', function () { return new Slope(0); }, function () { return Slope.compute(d, 0); }, function () { return Slope.compute(d, 1); }],
      ['KAMA', function () { return new KAMA(10, 0, 30); }, function () { return KAMA.compute(d, 10, 2, 0); }, function () { return KAMA.compute(d, 10, 1, 1); }],
      ['Skewness', function () { return new Skewness(2); }, function () { return Skewness.compute(d, 2); }, function () { return Skewness.compute(d, 3); }],
      ['Kurtosis', function () { return new Kurtosis(3); }, function () { return Kurtosis.compute(d, 3); }, function () { return Kurtosis.compute(d, 4); }],
      ['RollingZScore', function () { return new RollingZScore(1); }, function () { return RollingZScore.compute(d, 1); }, function () { return RollingZScore.compute(d, 2); }],
      ['ShannonEntropy', function () { return new ShannonEntropy(10, 0); }, function () { return ShannonEntropy.compute(d, 1, 5); }, function () { return ShannonEntropy.compute(d, 2, 2); }],
      ['AutoCorrelation', function () { return new AutoCorrelation(10, 0); }, function () { return AutoCorrelation.compute(d, 1, 1); }, function () { return AutoCorrelation.compute(d, 2, 1); }],
      ['ATR', function () { return new ATR(0); }, function () { return ATR.compute(h, l, d, 0); }, function () { return ATR.compute(h, l, d, 1); }],
      ['CCI', function () { return new CCI(0); }, function () { return CCI.compute(h, l, d, 0); }, function () { return CCI.compute(h, l, d, 1); }],
      ['CHOP', function () { return new CHOP(1); }, function () { return CHOP.compute(h, l, d, 1); }, function () { return CHOP.compute(h, l, d, 2); }],
      ['Stochastic', function () { return new Stochastic(14, 0); }, function () { return Stochastic.compute(h, l, d, 0, 3); }, function () { return Stochastic.compute(h, l, d, 1, 1); }],
      ['ParkinsonVol', function () { return new ParkinsonVol(0); }, function () { return ParkinsonVol.compute(h, l, 0); }, function () { return ParkinsonVol.compute(h, l, 1); }],
      ['RogersSatchellVol', function () { return new RogersSatchellVol(0); }, function () { return RogersSatchellVol.compute(o, h, l, d, 0); }, function () { return RogersSatchellVol.compute(o, h, l, d, 1); }],
      ['Correlation', function () { return new Correlation(1); }, function () { return Correlation.compute(d, h, 1); }, function () { return Correlation.compute(d, h, 2); }],
      ['MACD', function () { return new MACD(12, 26, 0); }, function () { return MACD.compute(d, 0, 26, 9); }, function () { return MACD.compute(d, 1, 1, 1); }],
      ['Bollinger', function () { return new Bollinger(0, 2.0); }, function () { return Bollinger.compute(d, 0, 2.0); }, function () { return Bollinger.compute(d, 1, 2.0); }],
    ];
    var failures = [];
    var refusals = 0;
    for (var k = 0; k < cases.length; ++k) {
      var c = cases[k];
      for (var j = 1; j <= 2; ++j) {
        try { c[j](); failures.push(c[0] + (j === 1 ? ' constructor' : ' batch') + ' accepted'); }
        catch (e) {
          if (!(e instanceof TypeError) || String(e.message).indexOf('must be at least') < 0) failures.push(c[0] + ': ' + e);
          else ++refusals;
        }
      }
      try { c[3](); } catch (e) { failures.push(c[0] + ' at the floor: ' + e); }
    }
    // ADX has a batch call only.
    try { ADX.compute(h, l, d, 0); failures.push('ADX batch accepted'); }
    catch (e) {
      if (!(e instanceof TypeError) || String(e.message).indexOf('must be at least') < 0) failures.push('ADX: ' + e);
    }
    try { ADX.compute(h, l, d, 1); } catch (e) { failures.push('ADX at the floor: ' + e); }
    // [target, smallest horizon]
    var targets = [['future_return', 1], ['future_ctc_volatility', 2], ['future_linear_slope', 1]];
    for (var k = 0; k < targets.length; ++k) {
      var name = targets[k][0], floor = targets[k][1];
      try { lrvx.targets[name](d, floor - 1); failures.push(name + ' accepted'); }
      catch (e) {
        if (!(e instanceof TypeError) || String(e.message).indexOf('must be at least') < 0) failures.push(name + ': ' + e);
      }
      try { lrvx.targets[name](d, floor); } catch (e) { failures.push(name + ' at the floor: ' + e); }
    }
    var failure_text = failures.join('; ');
    var refusal_count = refusals;
    var case_count = cases.length;
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  auto* ctx = jsStrat.engine().context();

  JSValue f = jsStrat.engine().getGlobalProperty("failure_text");
  const char* text = JS_ToCString(ctx, f);
  EXPECT_STREQ(text, "");
  JS_FreeCString(ctx, text);
  JS_FreeValue(ctx, f);

  JSValue n = jsStrat.engine().getGlobalProperty("refusal_count");
  JSValue cases = jsStrat.engine().getGlobalProperty("case_count");
  int32_t refusals = 0, count = 0;
  JS_ToInt32(ctx, &refusals, n);
  JS_ToInt32(ctx, &count, cases);
  JS_FreeValue(ctx, n);
  JS_FreeValue(ctx, cases);
  EXPECT_EQ(count, 22);
  EXPECT_EQ(refusals, 2 * count);
}

TEST(JsIntegrationTest, IndicatorGraphBindings)
{
  TempJsFile script(R"(
    var ramp = [];
    for (var i = 0; i < 50; ++i) ramp.push(i);

    var g = new lrvx.IndicatorGraph();
    g.setBars(0, ramp);

    g.addNode("ema5", [], function(graph, sym) {
      return SMA.compute(graph.close(sym), 5);
    });
    g.addNode("sma5", [], function(graph, sym) {
      return SMA.compute(graph.close(sym), 5);
    });
    g.addNode("diff", ["ema5", "sma5"], function(graph, sym) {
      var a = graph.get(sym, "ema5");
      var b = graph.get(sym, "sma5");
      var out = [];
      for (var i = 0; i < a.length; ++i) out.push(a[i] - b[i]);
      return out;
    });

    var ema5 = g.require(0, "ema5");
    var diff = g.require(0, "diff");
    var ema5_len = ema5.length;
    var diff_len = diff.length;
    var sma5_cached = g.get(0, "sma5");
    var sma5_not_null = sma5_cached !== null;

    var threw = false;
    try { g.require(0, "missing"); } catch (e) { threw = true; }
    var require_throws = threw;

    g.destroy();
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);

  auto* ctx = jsStrat.engine().context();

  auto getInt = [&](const char* name)
  {
    JSValue v = jsStrat.engine().getGlobalProperty(name);
    int32_t i = 0;
    JS_ToInt32(ctx, &i, v);
    JS_FreeValue(ctx, v);
    return i;
  };
  auto getBool = [&](const char* name)
  {
    JSValue v = jsStrat.engine().getGlobalProperty(name);
    bool b = JS_ToBool(ctx, v);
    JS_FreeValue(ctx, v);
    return b;
  };

  EXPECT_EQ(getInt("ema5_len"), 50);
  EXPECT_EQ(getInt("diff_len"), 50);
  EXPECT_TRUE(getBool("sma5_not_null"));
  EXPECT_TRUE(getBool("require_throws"));
}

TEST(JsIntegrationTest, StreamingIndicatorGraph)
{
  TempJsFile script(R"(
    var sg = new lrvx.StreamingIndicatorGraph();
    sg.addNode("double_close", [], function(graph, sym) {
      var c = graph.close(sym);
      var out = [];
      for (var i = 0; i < c.length; ++i) out.push(c[i] * 2.0);
      return out;
    });

    // No bars yet: NaN for a node that exists, an error for a misspelled name.
    var before_bars_nan = isNaN(sg.current(0, "double_close"));
    var unknown_message = "";
    try { sg.current(0, "double_clos"); } catch (e) { unknown_message = e.message; }
    var unknown_throws = unknown_message.indexOf("E_GRAPH_001") >= 0;
    // A function that throws gives NaN, not an error.
    sg.addNode("broken", [], function() { throw new Error("broken"); });
    var broken_nan = isNaN(sg.current(0, "broken"));

    var closes = [10.0, 20.0, 30.0, 40.0, 50.0];
    var lastDouble = 0;
    var barCounts = [];
    for (var i = 0; i < closes.length; ++i) {
      sg.step(0, closes[i]);
      lastDouble = sg.current(0, "double_close");
      barCounts.push(sg.barCount(0));
    }

    // After 5 steps: current == last close * 2, bar counts 1..5.
    var ok_last = Math.abs(lastDouble - 100.0) < 1e-9;
    var ok_counts = barCounts[0] === 1 && barCounts[4] === 5;

    // Parity: batch on same data should match.
    var bg = new lrvx.IndicatorGraph();
    bg.setBars(0, new Float64Array(closes));
    bg.addNode("double_close", [], function(graph, sym) {
      var c = graph.close(sym);
      var out = [];
      for (var i = 0; i < c.length; ++i) out.push(c[i] * 2.0);
      return out;
    });
    var batchOut = bg.require(0, "double_close");
    var parity = Math.abs(batchOut[batchOut.length - 1] - lastDouble) < 1e-9;
    bg.destroy();

    // Reset and verify bar count resets.
    sg.reset(0);
    var after_reset_count = sg.barCount(0);
    var after_reset_nan = isNaN(sg.current(0, "double_close"));
    sg.destroy();
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  auto* ctx = jsStrat.engine().context();

  auto getBool = [&](const char* name)
  {
    JSValue v = jsStrat.engine().getGlobalProperty(name);
    bool b = JS_ToBool(ctx, v);
    JS_FreeValue(ctx, v);
    return b;
  };
  auto getInt = [&](const char* name)
  {
    JSValue v = jsStrat.engine().getGlobalProperty(name);
    int32_t i = 0;
    JS_ToInt32(ctx, &i, v);
    JS_FreeValue(ctx, v);
    return i;
  };

  EXPECT_TRUE(getBool("before_bars_nan"));
  EXPECT_TRUE(getBool("unknown_throws"));
  EXPECT_TRUE(getBool("broken_nan"));
  EXPECT_TRUE(getBool("ok_last"));
  EXPECT_TRUE(getBool("ok_counts"));
  EXPECT_TRUE(getBool("parity"));
  EXPECT_EQ(getInt("after_reset_count"), 0);
  EXPECT_TRUE(getBool("after_reset_nan"));
}

TEST(JsIntegrationTest, LoadStrategyAndResolveSymbols)
{
  TempJsFile script(R"(
    class TestStrat extends Strategy {
      constructor() {
        super({ exchange: "Binance", symbols: ["BTCUSDT", "ETHUSDT"] });
      }
    }
    lrvx.register(new TestStrat());
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);

  EXPECT_EQ(jsStrat.symbolIds().size(), 2u);
  // Symbols should have been registered in the registry
  EXPECT_EQ(registry.size(), 2u);

  auto btcId = registry.getSymbolId("Binance", "BTCUSDT");
  ASSERT_TRUE(btcId.has_value());
  EXPECT_EQ(jsStrat.symbolIds()[0], btcId.value());

  auto ethId = registry.getSymbolId("Binance", "ETHUSDT");
  ASSERT_TRUE(ethId.has_value());
  EXPECT_EQ(jsStrat.symbolIds()[1], ethId.value());
}

TEST(JsIntegrationTest, OnStartOnStopCalled)
{
  TempJsFile script(R"(
    var startCalled = false;
    var stopCalled = false;
    class TestStrat extends Strategy {
      constructor() { super({ exchange: "Test", symbols: ["SYM1"] }); }
      onStart() { startCalled = true; }
      onStop()  { stopCalled = true; }
    }
    lrvx.register(new TestStrat());
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  auto callbacks = jsStrat.getCallbacks();
  auto symIds = jsStrat.symbolIds();

  auto bridge = std::make_unique<BridgeStrategy>(
      1, std::vector<SymbolId>(symIds.begin(), symIds.end()), registry, callbacks);
  jsStrat.injectHandle(static_cast<LrvxStrategyHandle>(bridge.get()));

  bridge->start();
  bridge->stop();

  JSValue started = jsStrat.engine().getGlobalProperty("startCalled");
  EXPECT_TRUE(JS_ToBool(jsStrat.engine().context(), started));
  JS_FreeValue(jsStrat.engine().context(), started);

  JSValue stopped = jsStrat.engine().getGlobalProperty("stopCalled");
  EXPECT_TRUE(JS_ToBool(jsStrat.engine().context(), stopped));
  JS_FreeValue(jsStrat.engine().context(), stopped);
}

TEST(JsIntegrationTest, OnTradeReceivesCorrectData)
{
  TempJsFile script(R"(
    var lastSymbol = "";
    var lastPrice = 0;
    var lastSide = "";
    var tradeCount = 0;

    class TestStrat extends Strategy {
      constructor() { super({ exchange: "Test", symbols: ["BTCUSDT"] }); }
      onTrade(ctx, trade) {
        lastSymbol = trade.symbol;
        lastPrice = trade.price;
        lastSide = trade.side;
        tradeCount++;
      }
    }
    lrvx.register(new TestStrat());
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  auto callbacks = jsStrat.getCallbacks();
  auto symIds = jsStrat.symbolIds();

  auto bridge = std::make_unique<BridgeStrategy>(
      1, std::vector<SymbolId>(symIds.begin(), symIds.end()), registry, callbacks);
  jsStrat.injectHandle(static_cast<LrvxStrategyHandle>(bridge.get()));

  // Simulate a trade event through the C callback
  LrvxSymbolContext fctx{};
  fctx.symbol_id = symIds[0];

  LrvxTradeData ftrade{};
  ftrade.symbol = symIds[0];
  ftrade.price_raw = lrvx_price_from_double(50123.45);
  ftrade.quantity_raw = lrvx_quantity_from_double(1.5);
  ftrade.is_buy = 1;
  ftrade.exchange_ts_ns = 1000000000;

  callbacks.on_trade(callbacks.user_data, &fctx, &ftrade);

  auto* ctx = jsStrat.engine().context();

  JSValue count = jsStrat.engine().getGlobalProperty("tradeCount");
  int32_t countVal = 0;
  JS_ToInt32(ctx, &countVal, count);
  EXPECT_EQ(countVal, 1);
  JS_FreeValue(ctx, count);

  JSValue sym = jsStrat.engine().getGlobalProperty("lastSymbol");
  const char* symStr = JS_ToCString(ctx, sym);
  EXPECT_STREQ(symStr, "BTCUSDT");
  JS_FreeCString(ctx, symStr);
  JS_FreeValue(ctx, sym);

  JSValue price = jsStrat.engine().getGlobalProperty("lastPrice");
  double priceVal = 0;
  JS_ToFloat64(ctx, &priceVal, price);
  EXPECT_NEAR(priceVal, 50123.45, 0.01);
  JS_FreeValue(ctx, price);

  JSValue side = jsStrat.engine().getGlobalProperty("lastSide");
  const char* sideStr = JS_ToCString(ctx, side);
  EXPECT_STREQ(sideStr, "buy");
  JS_FreeCString(ctx, sideStr);
  JS_FreeValue(ctx, side);
}

TEST(JsIntegrationTest, MultipleTrades)
{
  TempJsFile script(R"(
    var tradeCount = 0;

    class TestStrat extends Strategy {
      constructor() { super({ exchange: "Test", symbols: ["SYM1"] }); }
      onTrade(ctx, trade) { tradeCount++; }
    }
    lrvx.register(new TestStrat());
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  auto callbacks = jsStrat.getCallbacks();
  auto symIds = jsStrat.symbolIds();

  auto bridge = std::make_unique<BridgeStrategy>(
      1, std::vector<SymbolId>(symIds.begin(), symIds.end()), registry, callbacks);
  jsStrat.injectHandle(static_cast<LrvxStrategyHandle>(bridge.get()));

  // Feed 100 trades
  for (int i = 0; i < 100; i++)
  {
    LrvxSymbolContext fctx{};
    fctx.symbol_id = symIds[0];
    LrvxTradeData ftrade{};
    ftrade.symbol = symIds[0];
    ftrade.price_raw = lrvx_price_from_double(100.0 + i);
    ftrade.quantity_raw = lrvx_quantity_from_double(1.0);
    ftrade.is_buy = (i % 2 == 0) ? 1 : 0;
    callbacks.on_trade(callbacks.user_data, &fctx, &ftrade);
  }

  JSValue count = jsStrat.engine().getGlobalProperty("tradeCount");
  int32_t countVal = 0;
  JS_ToInt32(jsStrat.engine().context(), &countVal, count);
  EXPECT_EQ(countVal, 100);
  JS_FreeValue(jsStrat.engine().context(), count);
}

TEST(JsIntegrationTest, QualifiedSymbolFormat)
{
  TempJsFile script(R"(
    class TestStrat extends Strategy {
      constructor() {
        super({ symbols: ["Binance:BTCUSDT", "Bybit:ETHUSDT"] });
      }
    }
    lrvx.register(new TestStrat());
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);

  EXPECT_EQ(jsStrat.symbolIds().size(), 2u);
  auto btcId = registry.getSymbolId("Binance", "BTCUSDT");
  ASSERT_TRUE(btcId.has_value());
  auto ethId = registry.getSymbolId("Bybit", "ETHUSDT");
  ASSERT_TRUE(ethId.has_value());
}

TEST(JsIntegrationTest, NoExchangeThrows)
{
  TempJsFile script(R"(
    class TestStrat extends Strategy {
      constructor() { super({ symbols: ["BTCUSDT"] }); }
    }
    lrvx.register(new TestStrat());
  )");

  SymbolRegistry registry;
  EXPECT_THROW(LrvxJsStrategy(script.path(), registry), std::runtime_error);
}

TEST(JsIntegrationTest, NoRegisterOk)
{
  // Plain scripts without lrvx.register() are valid (standalone script use case)
  TempJsFile script("var x = 1;");

  SymbolRegistry registry;
  EXPECT_NO_THROW(LrvxJsStrategy(script.path(), registry));
}

// ============================================================
// Composite-condition DSL
//
// `when(strategy, sym, barType, param).ema(50).gt(when(...).ema(200))`
// builds a tree out of indicator nodes + comparison/logical wrappers.
// Pure JS sugar over `lastNClosedBars`; no engine state.
// ============================================================

TEST(JsIntegrationTest, CompositeDslCrossover)
{
  TempJsFile script(R"(
    var crossUpReady = false;
    var crossUpValue = false;
    var rsiReady = false;
    var rsiValue = 0;

    class TestStrat extends Strategy {
      constructor() { super({ exchange: "Test", symbols: ["BTCUSDT"] }); }
      onBar(ctx, bar) {
        var TIME = 0;
        var M1 = 60 * 1000000000;
        var fast = when(this, "BTCUSDT", TIME, M1).ema(3);
        var slow = when(this, "BTCUSDT", TIME, M1).ema(6);
        var cross = fast.gt(slow);
        crossUpReady = cross.isReady();
        crossUpValue = cross.isReady() ? cross.value() : false;

        var rsi = when(this, "BTCUSDT", TIME, M1).rsi(3);
        rsiReady = rsi.isReady();
        rsiValue = rsi.isReady() ? rsi.value() : 0;
      }
    }
    lrvx.register(new TestStrat());
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  auto callbacks = jsStrat.getCallbacks();
  auto symIds = jsStrat.symbolIds();

  auto bridge = std::make_unique<BridgeStrategy>(
      1, std::vector<SymbolId>(symIds.begin(), symIds.end()), registry, callbacks);
  jsStrat.injectHandle(static_cast<LrvxStrategyHandle>(bridge.get()));

  const uint64_t M1_NS = 60ull * 1'000'000'000ull;
  // Climb from 100 → 110 over 8 bars so the fast EMA(3) ends well above
  // the slow EMA(6).
  for (int i = 0; i < 8; ++i)
  {
    BarEvent ev{};
    ev.symbol = symIds[0];
    ev.barType = BarType::Time;
    ev.barTypeParam = M1_NS;
    double price = 100.0 + i * 1.5;
    ev.bar.open = Price::fromDouble(price);
    ev.bar.close = Price::fromDouble(price + 0.5);
    ev.bar.high = Price::fromDouble(price + 1.0);
    ev.bar.low = Price::fromDouble(price - 0.5);
    ev.bar.startTime = TimePoint{std::chrono::nanoseconds{static_cast<int64_t>(M1_NS) * i}};
    ev.bar.endTime = TimePoint{std::chrono::nanoseconds{static_cast<int64_t>(M1_NS) * (i + 1)}};
    bridge->onBar(ev);
  }

  auto* ctx = jsStrat.engine().context();

  JSValue ready = jsStrat.engine().getGlobalProperty("crossUpReady");
  EXPECT_TRUE(JS_ToBool(ctx, ready));
  JS_FreeValue(ctx, ready);

  JSValue val = jsStrat.engine().getGlobalProperty("crossUpValue");
  EXPECT_TRUE(JS_ToBool(ctx, val));
  JS_FreeValue(ctx, val);

  JSValue rready = jsStrat.engine().getGlobalProperty("rsiReady");
  EXPECT_TRUE(JS_ToBool(ctx, rready));
  JS_FreeValue(ctx, rready);

  JSValue rval = jsStrat.engine().getGlobalProperty("rsiValue");
  double rsiV = 0;
  JS_ToFloat64(ctx, &rsiV, rval);
  // Climbing series → RSI well above 50, ideally near 100.
  EXPECT_GT(rsiV, 80.0);
  JS_FreeValue(ctx, rval);
}

TEST(JsIntegrationTest, CompositeDslLogicalOps)
{
  TempJsFile script(R"(
    var andReady = false;
    var andValue = false;
    var orValue = false;
    var notValue = false;

    class TestStrat extends Strategy {
      constructor() { super({ exchange: "Test", symbols: ["BTCUSDT"] }); }
      onBar(ctx, bar) {
        var M1 = 60 * 1000000000;
        var fast = when(this, "BTCUSDT", 0, M1).ema(3);
        var slow = when(this, "BTCUSDT", 0, M1).ema(6);
        var crossUp = fast.gt(slow);
        var aboveHundred = fast.gt(99);

        var both = crossUp.and(aboveHundred);
        var either = crossUp.or(aboveHundred);
        var notCross = crossUp.not();

        andReady = both.isReady();
        andValue = both.isReady() ? both.value() : false;
        orValue = either.isReady() ? either.value() : false;
        notValue = notCross.isReady() ? notCross.value() : false;
      }
    }
    lrvx.register(new TestStrat());
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  auto callbacks = jsStrat.getCallbacks();
  auto symIds = jsStrat.symbolIds();

  auto bridge = std::make_unique<BridgeStrategy>(
      1, std::vector<SymbolId>(symIds.begin(), symIds.end()), registry, callbacks);
  jsStrat.injectHandle(static_cast<LrvxStrategyHandle>(bridge.get()));

  const uint64_t M1_NS = 60ull * 1'000'000'000ull;
  for (int i = 0; i < 8; ++i)
  {
    BarEvent ev{};
    ev.symbol = symIds[0];
    ev.barType = BarType::Time;
    ev.barTypeParam = M1_NS;
    double price = 100.0 + i * 1.5;
    ev.bar.open = Price::fromDouble(price);
    ev.bar.close = Price::fromDouble(price + 0.5);
    ev.bar.high = Price::fromDouble(price + 1.0);
    ev.bar.low = Price::fromDouble(price - 0.5);
    ev.bar.startTime = TimePoint{std::chrono::nanoseconds{static_cast<int64_t>(M1_NS) * i}};
    ev.bar.endTime = TimePoint{std::chrono::nanoseconds{static_cast<int64_t>(M1_NS) * (i + 1)}};
    bridge->onBar(ev);
  }

  auto* ctx = jsStrat.engine().context();

  JSValue ar = jsStrat.engine().getGlobalProperty("andReady");
  EXPECT_TRUE(JS_ToBool(ctx, ar));
  JS_FreeValue(ctx, ar);

  JSValue av = jsStrat.engine().getGlobalProperty("andValue");
  EXPECT_TRUE(JS_ToBool(ctx, av));
  JS_FreeValue(ctx, av);

  JSValue ov = jsStrat.engine().getGlobalProperty("orValue");
  EXPECT_TRUE(JS_ToBool(ctx, ov));
  JS_FreeValue(ctx, ov);

  JSValue nv = jsStrat.engine().getGlobalProperty("notValue");
  EXPECT_FALSE(JS_ToBool(ctx, nv));
  JS_FreeValue(ctx, nv);
}

// Until every indicator in the tree has enough bars, value() of a condition is
// false. This includes ne() (NaN !== x) and not(). Same cases as in
// node/test/test_composite.js.
TEST(JsIntegrationTest, CompositeDslIsFalseBeforeTheWarmUp)
{
  TempJsFile script(R"(
    var failures = "";
    var bars = 0;

    // close > sma(2), which is true once there are two bars of the climb.
    var expected = {
      lt: false, le: false, gt: true, ge: true, eq: false, ne: true,
      not: false, notNot: true, and: true, or: true, orReversed: true,
      notAnd: false, notOr: false, andNot: false, orNot: true
    };

    class TestStrat extends Strategy {
      constructor() { super({ exchange: "Test", symbols: ["BTCUSDT"] }); }
      onBar(ctx, bar) {
        bars++;
        var M1 = 60 * 1000000000;
        var close = when(this, "BTCUSDT", 0, M1).close();
        var sma = when(this, "BTCUSDT", 0, M1).sma(2);
        var ready = close.gt(0);
        var waiting = close.gt(sma);
        var conds = {
          lt: close.lt(sma), le: close.le(sma), gt: waiting,
          ge: close.ge(sma), eq: close.eq(sma), ne: close.ne(sma),
          not: waiting.not(), notNot: waiting.not().not(),
          and: ready.and(waiting), or: ready.or(waiting),
          orReversed: waiting.or(ready),
          notAnd: ready.and(waiting).not(), notOr: ready.or(waiting).not(),
          andNot: ready.and(waiting.not()), orNot: ready.or(waiting.not())
        };
        var warm = bars >= 2;
        for (var name in conds) {
          var want = warm && expected[name];
          if (conds[name].isReady() !== warm || conds[name].value() !== want) {
            failures += name + " at bar " + bars + "; ";
          }
        }
      }
    }
    lrvx.register(new TestStrat());
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  auto callbacks = jsStrat.getCallbacks();
  auto symIds = jsStrat.symbolIds();

  auto bridge = std::make_unique<BridgeStrategy>(
      1, std::vector<SymbolId>(symIds.begin(), symIds.end()), registry, callbacks);
  jsStrat.injectHandle(static_cast<LrvxStrategyHandle>(bridge.get()));

  const uint64_t M1_NS = 60ull * 1'000'000'000ull;
  for (int i = 0; i < 3; ++i)
  {
    BarEvent ev{};
    ev.symbol = symIds[0];
    ev.barType = BarType::Time;
    ev.barTypeParam = M1_NS;
    const auto price = Price::fromDouble(100.0 + i * 2.0);
    ev.bar.open = price;
    ev.bar.high = price;
    ev.bar.low = price;
    ev.bar.close = price;
    ev.bar.startTime = TimePoint{std::chrono::nanoseconds{static_cast<int64_t>(M1_NS) * i}};
    ev.bar.endTime = TimePoint{std::chrono::nanoseconds{static_cast<int64_t>(M1_NS) * (i + 1)}};
    bridge->onBar(ev);
  }

  auto* ctx = jsStrat.engine().context();

  JSValue bars = jsStrat.engine().getGlobalProperty("bars");
  int32_t barCount = 0;
  JS_ToInt32(ctx, &barCount, bars);
  EXPECT_EQ(barCount, 3);
  JS_FreeValue(ctx, bars);

  JSValue failures = jsStrat.engine().getGlobalProperty("failures");
  const char* text = JS_ToCString(ctx, failures);
  EXPECT_STREQ(text, "");
  JS_FreeCString(ctx, text);
  JS_FreeValue(ctx, failures);
}

// ============================================================
// Multi-feed clock
// ============================================================

TEST(JsIntegrationTest, MultiFeedClockWaitForAll)
{
  TempJsFile script(R"(
    var fired1 = "";
    var fired2 = "";
    var fired3 = "";
    var staleAfter = 0;
    class TestStrat extends Strategy {
      constructor() { super({ exchange: "Test", symbols: ["BTCUSDT", "ETHUSDT"] }); }
      onStart() {
        var c = new MultiFeedClock({
          symbols: [1, 2],
          policy: FeedClockPolicy.WaitForAll,
          timeoutMs: 200,
        });
        var r1 = c.tick(1000000000, 1);
        fired1 = String(r1.fired);
        var r2 = c.tick(1100000000, 2);
        fired2 = String(r2.fired);
        var r3 = c.tick(1200000000, 1);
        fired3 = String(r3.fired);
        staleAfter = r2.stalenessNs[1];
      }
    }
    lrvx.register(new TestStrat());
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  auto callbacks = jsStrat.getCallbacks();
  auto symIds = jsStrat.symbolIds();

  auto bridge = std::make_unique<BridgeStrategy>(
      1, std::vector<SymbolId>(symIds.begin(), symIds.end()), registry, callbacks);
  jsStrat.injectHandle(static_cast<LrvxStrategyHandle>(bridge.get()));
  bridge->start();

  auto* ctx = jsStrat.engine().context();

  auto getStr = [&](const char* name)
  {
    JSValue v = jsStrat.engine().getGlobalProperty(name);
    const char* s = JS_ToCString(ctx, v);
    std::string out = s ? s : "";
    if (s)
    {
      JS_FreeCString(ctx, s);
    }
    JS_FreeValue(ctx, v);
    return out;
  };

  EXPECT_EQ(getStr("fired1"), "false");
  EXPECT_EQ(getStr("fired2"), "true");
  EXPECT_EQ(getStr("fired3"), "false");

  JSValue stale = jsStrat.engine().getGlobalProperty("staleAfter");
  int64_t staleVal = 0;
  JS_ToBigInt64(ctx, &staleVal, stale);
  EXPECT_EQ(staleVal, 100000000);
  JS_FreeValue(ctx, stale);
}

// ============================================================
// Multi-leg order group
// ============================================================

TEST(JsIntegrationTest, OrderGroupRiskGateDeniesOversizedBasket)
{
  TempJsFile script(R"(
    var deniedBig = false;
    var ruleBig = "";
    var deniedSmall = true;
    class TestStrat extends Strategy {
      constructor() { super({ exchange: "Test", symbols: ["BTCUSDT", "ETHUSDT"] }); }
      onStart() {
        var g = new OrderGroup();
        g.addMarketLeg(1, 0, 0.1);
        g.addMarketLeg(2, 1, 2.0);
        g.setRiskLimits({ maxConcentrationPct: 0.05 });
        var b = g.precheckSubmission({ equity: 100000, marketRefPrices: [50000, 3000] });
        deniedBig = b.denied;
        ruleBig = b.rule;
        var g2 = new OrderGroup();
        g2.addMarketLeg(1, 0, 0.001);
        g2.setRiskLimits({ maxConcentrationPct: 0.05 });
        deniedSmall = g2.precheckSubmission({ equity: 100000, marketRefPrices: [50000] }).denied;
      }
    }
    lrvx.register(new TestStrat());
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  auto callbacks = jsStrat.getCallbacks();
  auto symIds = jsStrat.symbolIds();
  auto bridge = std::make_unique<BridgeStrategy>(
      1, std::vector<SymbolId>(symIds.begin(), symIds.end()), registry, callbacks);
  jsStrat.injectHandle(static_cast<LrvxStrategyHandle>(bridge.get()));
  bridge->start();

  auto* ctx = jsStrat.engine().context();
  JSValue dBig = jsStrat.engine().getGlobalProperty("deniedBig");
  EXPECT_TRUE(JS_ToBool(ctx, dBig));
  JS_FreeValue(ctx, dBig);
  JSValue rule = jsStrat.engine().getGlobalProperty("ruleBig");
  const char* rs = JS_ToCString(ctx, rule);
  EXPECT_STREQ(rs, "maxConcentrationPct");
  JS_FreeCString(ctx, rs);
  JS_FreeValue(ctx, rule);
  JSValue dSmall = jsStrat.engine().getGlobalProperty("deniedSmall");
  EXPECT_FALSE(JS_ToBool(ctx, dSmall));
  JS_FreeValue(ctx, dSmall);
}

TEST(JsIntegrationTest, OrderGroupAutoDispatchFiresAndIsIdempotent)
{
  TempJsFile script(R"(
    var fired = -1;
    var fired2 = -1;
    var sells = [];
    var cancels = [];
    class TestStrat extends Strategy {
      constructor() { super({ exchange: "Test", symbols: ["BTCUSDT", "ETHUSDT"] }); }
      onStart() {
        var fakeStrat = {
          cancel: function(oid) { cancels.push(oid); },
          marketBuy: function(o) {  /* unused in this scenario */ },
          marketSell: function(o) { sells.push([o.symbol, o.qty]); },
        };
        var g = new OrderGroup({ parentSignalId: 9, policy: OrderGroupPolicy.AllOrNothing });
        g.addMarketLeg(1, 0, 0.1);
        g.addMarketLeg(2, 1, 2.0);
        g.recordSubmit(0, 100); g.recordSubmit(1, 101);
        g.recordFill(0, 0.1); g.recordFailure(1);
        fired = g.autoDispatch(fakeStrat);
        fired2 = g.autoDispatch(fakeStrat);
      }
    }
    lrvx.register(new TestStrat());
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  auto callbacks = jsStrat.getCallbacks();
  auto symIds = jsStrat.symbolIds();
  auto bridge = std::make_unique<BridgeStrategy>(
      1, std::vector<SymbolId>(symIds.begin(), symIds.end()), registry, callbacks);
  jsStrat.injectHandle(static_cast<LrvxStrategyHandle>(bridge.get()));
  bridge->start();

  auto* ctx = jsStrat.engine().context();
  auto getInt = [&](const char* name)
  {
    JSValue v = jsStrat.engine().getGlobalProperty(name);
    int32_t out = 0;
    JS_ToInt32(ctx, &out, v);
    JS_FreeValue(ctx, v);
    return out;
  };
  EXPECT_EQ(getInt("fired"), 1) << "first autoDispatch fires the revert";
  EXPECT_EQ(getInt("fired2"), 0) << "second autoDispatch is a no-op";

  JSValue sells = jsStrat.engine().getGlobalProperty("sells");
  uint32_t len = 0;
  JS_ToUint32(ctx, &len, JS_GetPropertyStr(ctx, sells, "length"));
  EXPECT_EQ(len, 1u);
  JS_FreeValue(ctx, sells);
}

TEST(JsIntegrationTest, OrderGroupQuantitiesAreRoundedNotTruncated)
{
  // 0.29 * 1e8 is 28999999.999999996 as a double.
  TempJsFile script(R"(
    var filled = 0;
    var state = "";
    var reverted = 0;
    class TestStrat extends Strategy {
      constructor() { super({ exchange: "Test", symbols: ["BTCUSDT"] }); }
      onStart() {
        var g = new OrderGroup({ policy: OrderGroupPolicy.AllOrNothing });
        g.addMarketLeg(1, 0, 0.29);
        g.addMarketLeg(2, 1, 1.0);
        g.recordSubmit(0, 100);
        g.recordFill(0, 0.29);
        g.recordFailure(1);
        filled = g.legFilled(0);
        state = g.legState(0);
        reverted = g.recommendedActions()[0].qty;
      }
    }
    lrvx.register(new TestStrat());
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  auto callbacks = jsStrat.getCallbacks();
  auto symIds = jsStrat.symbolIds();
  auto bridge = std::make_unique<BridgeStrategy>(
      1, std::vector<SymbolId>(symIds.begin(), symIds.end()), registry, callbacks);
  jsStrat.injectHandle(static_cast<LrvxStrategyHandle>(bridge.get()));
  bridge->start();

  auto* ctx = jsStrat.engine().context();
  auto getDouble = [&](const char* name)
  {
    JSValue v = jsStrat.engine().getGlobalProperty(name);
    double out = 0;
    JS_ToFloat64(ctx, &out, v);
    JS_FreeValue(ctx, v);
    return out;
  };
  EXPECT_EQ(getDouble("filled"), 0.29);
  EXPECT_EQ(getDouble("reverted"), 0.29);
  JSValue st = jsStrat.engine().getGlobalProperty("state");
  const char* stStr = JS_ToCString(ctx, st);
  EXPECT_STREQ(stStr, "Filled");
  JS_FreeCString(ctx, stStr);
  JS_FreeValue(ctx, st);
}

TEST(JsIntegrationTest, OrderGroupAllOrNothingReverts)
{
  TempJsFile script(R"(
    var groupState = "";
    var actions = [];
    class TestStrat extends Strategy {
      constructor() { super({ exchange: "Test", symbols: ["BTCUSDT", "ETHUSDT"] }); }
      onStart() {
        var g = new OrderGroup({ parentSignalId: 7, policy: OrderGroupPolicy.AllOrNothing });
        g.addMarketLeg(1, 0, 0.1);
        g.addMarketLeg(2, 1, 2.0);
        g.recordSubmit(0, 100);
        g.recordSubmit(1, 101);
        g.recordFill(0, 0.1);
        g.recordFailure(1);
        groupState = g.state();
        actions = g.recommendedActions();
      }
    }
    lrvx.register(new TestStrat());
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  auto callbacks = jsStrat.getCallbacks();
  auto symIds = jsStrat.symbolIds();

  auto bridge = std::make_unique<BridgeStrategy>(
      1, std::vector<SymbolId>(symIds.begin(), symIds.end()), registry, callbacks);
  jsStrat.injectHandle(static_cast<LrvxStrategyHandle>(bridge.get()));
  bridge->start();

  auto* ctx = jsStrat.engine().context();
  JSValue st = jsStrat.engine().getGlobalProperty("groupState");
  const char* stStr = JS_ToCString(ctx, st);
  EXPECT_STREQ(stStr, "Reverting") << "Reverting state expected (AllOrNothing + leg failure)";
  JS_FreeCString(ctx, stStr);
  JS_FreeValue(ctx, st);

  // actions = [{kind:'revert', legIndex:0, symbol:1, side:1, qty:0.1}]
  JSValue acts = jsStrat.engine().getGlobalProperty("actions");
  uint32_t len = 0;
  JS_ToUint32(ctx, &len, JS_GetPropertyStr(ctx, acts, "length"));
  EXPECT_EQ(len, 1u);
  JS_FreeValue(ctx, acts);
}

// ============================================================
// Indicator-grid sugar
//
// `grid(strategy, [BTC, ETH], [H4, M5]).ema(50)` instantiates one
// indicator per (symbol, timeframe) cell. Lookup by
// `g.get(symbol, barType, param)`.
// ============================================================

TEST(JsIntegrationTest, IndicatorGridCrossProduct)
{
  TempJsFile script(R"(
    var gridSize = 0;
    var btcReady = false;
    var btcValue = 0;
    var ethReady = false;
    var keysShape = "";

    class TestStrat extends Strategy {
      constructor() { super({ exchange: "Test", symbols: ["BTCUSDT", "ETHUSDT"] }); }
      onBar(ctx, bar) {
        var BTC = this._symbolMap["BTCUSDT"];
        var ETH = this._symbolMap["ETHUSDT"];
        var M1 = 60 * 1000000000;
        var H1 = 3600 * 1000000000;
        var g = grid(this, [BTC, ETH], [M1, H1]).ema(3);
        gridSize = g.size();

        var btcEma = g.get(BTC, 0, M1);
        btcReady = btcEma.isReady();
        if (btcReady) btcValue = btcEma.value();

        var ethEma = g.get(ETH, 0, H1);
        ethReady = ethEma.isReady();

        var ks = g.keys();
        keysShape = ks.length + "/" + ks[0].symbol + ":" + ks[0].param;
      }
    }
    lrvx.register(new TestStrat());
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  auto callbacks = jsStrat.getCallbacks();
  auto symIds = jsStrat.symbolIds();

  auto bridge = std::make_unique<BridgeStrategy>(
      1, std::vector<SymbolId>(symIds.begin(), symIds.end()), registry, callbacks);
  jsStrat.injectHandle(static_cast<LrvxStrategyHandle>(bridge.get()));

  // Drive 5 M1 bars on BTC so the M1 EMA(3) is ready; H1 cells stay cold.
  const uint64_t M1_NS = 60ull * 1'000'000'000ull;
  for (int i = 0; i < 5; ++i)
  {
    BarEvent ev{};
    ev.symbol = symIds[0];  // BTC
    ev.barType = BarType::Time;
    ev.barTypeParam = M1_NS;
    ev.bar.open = Price::fromDouble(100.0 + i);
    ev.bar.close = Price::fromDouble(101.0 + i);
    ev.bar.high = Price::fromDouble(102.0 + i);
    ev.bar.low = Price::fromDouble(99.0 + i);
    ev.bar.startTime = TimePoint{std::chrono::nanoseconds{static_cast<int64_t>(M1_NS) * i}};
    ev.bar.endTime = TimePoint{std::chrono::nanoseconds{static_cast<int64_t>(M1_NS) * (i + 1)}};
    bridge->onBar(ev);
  }

  auto* ctx = jsStrat.engine().context();

  JSValue size = jsStrat.engine().getGlobalProperty("gridSize");
  int32_t sizeVal = 0;
  JS_ToInt32(ctx, &sizeVal, size);
  EXPECT_EQ(sizeVal, 4) << "2 symbols x 2 timeframes";
  JS_FreeValue(ctx, size);

  JSValue btcReady = jsStrat.engine().getGlobalProperty("btcReady");
  EXPECT_TRUE(JS_ToBool(ctx, btcReady));
  JS_FreeValue(ctx, btcReady);

  JSValue ethReady = jsStrat.engine().getGlobalProperty("ethReady");
  EXPECT_FALSE(JS_ToBool(ctx, ethReady)) << "ETH/H1 cell stays cold";
  JS_FreeValue(ctx, ethReady);
}

// ============================================================
// Multi-TF alignment helpers
//
// Parity with the pybind11 + NAPI surface added earlier: a JS strategy
// can read its per-(symbol, type, param) bar ring via lastClosedBar and
// lastNClosedBars without bookkeeping by hand.
// ============================================================

TEST(JsIntegrationTest, MultiTfHelpersExposeBarRing)
{
  TempJsFile script(R"(
    var firstClose = -1;   // close of the M5 bar after the first onBar
    var thirdClose = -1;   // close of the latest M5 bar after the third onBar
    var thirdCount = 0;    // size of lastNClosedBars(3) after the third onBar
    var thirdAllCloses = [];
    var BAR_TYPE_TIME = 0;
    var M5_NS = 5 * 60 * 1000000000;

    class TestStrat extends Strategy {
      constructor() { super({ exchange: "Test", symbols: ["BTCUSDT"] }); }
      onBar(ctx, bar) {
        var last = this.lastClosedBar("BTCUSDT", BAR_TYPE_TIME, M5_NS);
        if (firstClose < 0) {
          firstClose = last ? last.close : -1;
        }
        thirdClose = last ? last.close : -1;
        var nbars = this.lastNClosedBars("BTCUSDT", BAR_TYPE_TIME, M5_NS, 5);
        thirdCount = nbars.length;
        thirdAllCloses = nbars.map(function(b){ return b.close; });
      }
    }
    lrvx.register(new TestStrat());
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  auto callbacks = jsStrat.getCallbacks();
  auto symIds = jsStrat.symbolIds();

  auto bridge = std::make_unique<BridgeStrategy>(
      1, std::vector<SymbolId>(symIds.begin(), symIds.end()), registry, callbacks);
  jsStrat.injectHandle(static_cast<LrvxStrategyHandle>(bridge.get()));

  const uint64_t M5_NS = 5ull * 60 * 1'000'000'000ull;
  auto pushBar = [&](double open, double close, int64_t startNs)
  {
    BarEvent ev{};
    ev.symbol = symIds[0];
    ev.barType = BarType::Time;
    ev.barTypeParam = M5_NS;
    ev.bar.open = Price::fromDouble(open);
    ev.bar.close = Price::fromDouble(close);
    ev.bar.high = Price::fromDouble(std::max(open, close));
    ev.bar.low = Price::fromDouble(std::min(open, close));
    ev.bar.startTime = TimePoint{std::chrono::nanoseconds{startNs}};
    ev.bar.endTime = TimePoint{std::chrono::nanoseconds{startNs + (int64_t)M5_NS}};
    bridge->onBar(ev);
  };

  pushBar(100.0, 101.0, 0);
  pushBar(101.0, 102.5, (int64_t)M5_NS);
  pushBar(102.5, 103.0, 2 * (int64_t)M5_NS);

  auto* ctx = jsStrat.engine().context();

  JSValue first = jsStrat.engine().getGlobalProperty("firstClose");
  double firstVal = 0;
  JS_ToFloat64(ctx, &firstVal, first);
  EXPECT_NEAR(firstVal, 101.0, 1e-9);
  JS_FreeValue(ctx, first);

  JSValue third = jsStrat.engine().getGlobalProperty("thirdClose");
  double thirdVal = 0;
  JS_ToFloat64(ctx, &thirdVal, third);
  EXPECT_NEAR(thirdVal, 103.0, 1e-9);
  JS_FreeValue(ctx, third);

  JSValue count = jsStrat.engine().getGlobalProperty("thirdCount");
  int32_t countVal = 0;
  JS_ToInt32(ctx, &countVal, count);
  EXPECT_EQ(countVal, 3);
  JS_FreeValue(ctx, count);
}

// A volume bar's barTypeParam is its threshold as a raw fixed-point value
// (1e-8 units): 0.5 is 50000000 and 0.2 is 20000000. The strategy sees both
// values and each series reads back from its own ring. Past 2^53 a raw
// value only fits a BigInt, and grid() keeps one as it is: Number() rounded
// 10000000000000001n to 10000000000000000 and read an empty ring.
TEST(JsIntegrationTest, VolumeThresholdsAreTwoRings)
{
  TempJsFile script(R"(
    var seen = [];
    var seenText = "";
    var halfCloses = "";
    var fifthCloses = "";
    var gridClose = "";

    class TestStrat extends Strategy {
      constructor() { super({ exchange: "Test", symbols: ["BTCUSDT"] }); }
      onBar(ctx, bar) {
        seen.push(bar.barTypeParam);
        halfCloses = this.lastNClosedBars("BTCUSDT", 2, 50000000, 10)
            .map(function(b){ return b.close; }).join(",");
        fifthCloses = this.lastNClosedBars("BTCUSDT", 2, 20000000, 10)
            .map(function(b){ return b.close; }).join(",");
        var sym = this._symbolMap["BTCUSDT"];
        var big = 10000000000000001n;
        var cell = grid(this, [sym], [[2, big]]).close().get(sym, 2, big);
        gridClose = String(cell && cell.isReady() ? cell.value() : -1);
        seenText = seen.join(",");
      }
    }
    lrvx.register(new TestStrat());
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  auto callbacks = jsStrat.getCallbacks();
  auto symIds = jsStrat.symbolIds();

  auto bridge = std::make_unique<BridgeStrategy>(
      1, std::vector<SymbolId>(symIds.begin(), symIds.end()), registry, callbacks);
  jsStrat.injectHandle(static_cast<LrvxStrategyHandle>(bridge.get()));

  const uint64_t params[] = {50'000'000, 20'000'000, 20'000'000, 10'000'000'000'000'001ULL};
  for (int i = 0; i < 4; ++i)
  {
    const double c = 101.0 + i;
    BarEvent ev{};
    ev.symbol = symIds[0];
    ev.barType = BarType::Volume;
    ev.barTypeParam = params[i];
    ev.bar.open = ev.bar.high = ev.bar.low = ev.bar.close = Price::fromDouble(c);
    ev.bar.startTime = TimePoint{std::chrono::nanoseconds{i * 60'000'000'000LL}};
    ev.bar.endTime = TimePoint{std::chrono::nanoseconds{(i + 1) * 60'000'000'000LL}};
    bridge->onBar(ev);
  }

  auto* ctx = jsStrat.engine().context();
  auto text = [&](const char* name)
  {
    std::string out;
    JSValue v = jsStrat.engine().getGlobalProperty(name);
    const char* chars = JS_ToCString(ctx, v);
    if (chars != nullptr)
    {
      out = chars;
      JS_FreeCString(ctx, chars);
    }
    JS_FreeValue(ctx, v);
    return out;
  };

  EXPECT_EQ(text("seenText"), "50000000,20000000,20000000,10000000000000000");
  EXPECT_EQ(text("halfCloses"), "101");
  EXPECT_EQ(text("fifthCloses"), "102,103");
  EXPECT_EQ(text("gridClose"), "104") << "grid() reads the ring with a BigInt threshold";
}

TEST(JsIntegrationTest, MultiTfHelpersReturnNullBeforeAnyBar)
{
  TempJsFile script(R"(
    var beforeAnyBar = "unset";
    class TestStrat extends Strategy {
      constructor() { super({ exchange: "Test", symbols: ["BTCUSDT"] }); }
      onStart() {
        var bar = this.lastClosedBar("BTCUSDT", 0, 5*60*1000000000);
        beforeAnyBar = bar === null ? "null" : "non-null";
      }
    }
    lrvx.register(new TestStrat());
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  auto callbacks = jsStrat.getCallbacks();
  auto symIds = jsStrat.symbolIds();

  auto bridge = std::make_unique<BridgeStrategy>(
      1, std::vector<SymbolId>(symIds.begin(), symIds.end()), registry, callbacks);
  jsStrat.injectHandle(static_cast<LrvxStrategyHandle>(bridge.get()));

  bridge->start();

  auto* ctx = jsStrat.engine().context();
  JSValue val = jsStrat.engine().getGlobalProperty("beforeAnyBar");
  const char* s = JS_ToCString(ctx, val);
  EXPECT_STREQ(s, "null");
  JS_FreeCString(ctx, s);
  JS_FreeValue(ctx, val);
}

TEST(JsIntegrationTest, MultiTfHelpersRingCapacityIsAdjustable)
{
  TempJsFile script(R"(
    var initialCap = 0;
    var afterSet = 0;
    var keptCount = 0;
    class TestStrat extends Strategy {
      constructor() { super({ exchange: "Test", symbols: ["BTCUSDT"] }); }
      onStart() {
        initialCap = this.barRingCapacity;
        this.setBarRingCapacity(3);
        afterSet = this.barRingCapacity;
      }
      onBar(ctx, bar) {
        var bars = this.lastNClosedBars("BTCUSDT", 0, 5*60*1000000000, 10);
        keptCount = bars.length;
      }
    }
    lrvx.register(new TestStrat());
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  auto callbacks = jsStrat.getCallbacks();
  auto symIds = jsStrat.symbolIds();

  auto bridge = std::make_unique<BridgeStrategy>(
      1, std::vector<SymbolId>(symIds.begin(), symIds.end()), registry, callbacks);
  jsStrat.injectHandle(static_cast<LrvxStrategyHandle>(bridge.get()));

  bridge->start();

  const uint64_t M5_NS = 5ull * 60 * 1'000'000'000ull;
  for (int i = 0; i < 7; ++i)
  {
    BarEvent ev{};
    ev.symbol = symIds[0];
    ev.barType = BarType::Time;
    ev.barTypeParam = M5_NS;
    ev.bar.open = Price::fromDouble(100.0 + i);
    ev.bar.close = Price::fromDouble(100.5 + i);
    ev.bar.high = Price::fromDouble(101.0 + i);
    ev.bar.low = Price::fromDouble(99.5 + i);
    ev.bar.startTime = TimePoint{std::chrono::nanoseconds{static_cast<int64_t>(M5_NS) * i}};
    ev.bar.endTime = TimePoint{std::chrono::nanoseconds{static_cast<int64_t>(M5_NS) * (i + 1)}};
    bridge->onBar(ev);
  }

  auto* ctx = jsStrat.engine().context();
  JSValue cap = jsStrat.engine().getGlobalProperty("afterSet");
  int32_t capVal = 0;
  JS_ToInt32(ctx, &capVal, cap);
  EXPECT_EQ(capVal, 3);
  JS_FreeValue(ctx, cap);

  JSValue kept = jsStrat.engine().getGlobalProperty("keptCount");
  int32_t keptVal = 0;
  JS_ToInt32(ctx, &keptVal, kept);
  EXPECT_EQ(keptVal, 3);
  JS_FreeValue(ctx, kept);
}

// The runtime contract quickjs/types/lrvx.d.ts declares for the ring: each
// bar has exactly open/high/low/close/volume as Numbers and startNs/endNs as
// BigInts; null and [] before the first bar; oldest first; `n` caps the
// array; `param` takes a Number or a BigInt and the symbol a name, an id or
// undefined; barRingCapacity is a Number, setBarRingCapacity returns
// undefined and bounds what the ring keeps.
TEST(JsIntegrationTest, MultiTfHelpersMatchDeclaredShape)
{
  TempJsFile script(R"(
    var M5 = 5 * 60 * 1000000000;
    var out = {};
    function shapeOf(b) {
      var s = {};
      Object.keys(b).sort().forEach(function(k) { s[k] = typeof b[k]; });
      return s;
    }
    class TestStrat extends Strategy {
      constructor() { super({ exchange: "Test", symbols: ["BTCUSDT"] }); }
      onStart() {
        out.lastBefore = this.lastClosedBar("BTCUSDT", 0, M5) === null;
        var n = this.lastNClosedBars("BTCUSDT", 0, M5, 5);
        out.nBefore = Array.isArray(n) && n.length === 0;
        out.defaultCapType = typeof this.barRingCapacity;
        out.defaultCap = this.barRingCapacity;
        out.setReturn = typeof this.setBarRingCapacity(0);
        out.capAfterZero = this.barRingCapacity;
        this.setBarRingCapacity(3);
        out.capAfterSet = this.barRingCapacity;
      }
      onBar(ctx, bar) {
        var last = this.lastClosedBar("BTCUSDT", 0, M5);
        out.shape = shapeOf(last);
        out.lastClose = last.close;
        out.lastStartNs = String(last.startNs);
        out.lastEndNs = String(last.endNs);
        out.lastVolume = last.volume;
        out.byIdBigParam = this.lastClosedBar(ctx.symbolId, 0, BigInt(M5)).close;
        out.primary = this.lastClosedBar(undefined, 0, M5).close;
        out.otherTf = this.lastClosedBar("BTCUSDT", 0, 2 * M5);
        out.all = this.lastNClosedBars("BTCUSDT", 0, M5, 10).map(function(b) { return b.close; });
        out.two = this.lastNClosedBars(ctx.symbolId, 0, BigInt(M5), 2).map(function(b) { return b.close; });
        out.zero = this.lastNClosedBars("BTCUSDT", 0, M5, 0).length;
        out.nShape = this.lastNClosedBars("BTCUSDT", 0, M5, 1).map(shapeOf)[0];
      }
    }
    lrvx.register(new TestStrat());
    function result() { return JSON.stringify(out); }
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  auto callbacks = jsStrat.getCallbacks();
  auto symIds = jsStrat.symbolIds();

  auto bridge = std::make_unique<BridgeStrategy>(
      1, std::vector<SymbolId>(symIds.begin(), symIds.end()), registry, callbacks);
  jsStrat.injectHandle(static_cast<LrvxStrategyHandle>(bridge.get()));

  bridge->start();

  const int64_t m5 = 5LL * 60 * 1'000'000'000LL;
  for (int i = 0; i < 5; ++i)
  {
    BarEvent ev{};
    ev.symbol = symIds[0];
    ev.barType = BarType::Time;
    ev.barTypeParam = static_cast<uint64_t>(m5);
    ev.bar.open = Price::fromDouble(100.0 + i);
    ev.bar.close = Price::fromDouble(100.5 + i);
    ev.bar.high = Price::fromDouble(101.0 + i);
    ev.bar.low = Price::fromDouble(99.5 + i);
    ev.bar.volume = Volume::fromDouble(2.5 + i);
    ev.bar.startTime = TimePoint{std::chrono::nanoseconds{m5 * i}};
    ev.bar.endTime = TimePoint{std::chrono::nanoseconds{m5 * (i + 1)}};
    bridge->onBar(ev);
  }

  auto* ctx = jsStrat.engine().context();
  JSValue fn = jsStrat.engine().getGlobalProperty("result");
  JSValue res = JS_Call(ctx, fn, JS_UNDEFINED, 0, nullptr);
  ASSERT_FALSE(JS_IsException(res));
  const char* s = JS_ToCString(ctx, res);
  std::string json = s ? s : "";
  JS_FreeCString(ctx, s);
  JS_FreeValue(ctx, res);
  JS_FreeValue(ctx, fn);

  const std::string shape =
      R"({"close":"number","endNs":"bigint","high":"number","low":"number",)"
      R"("open":"number","startNs":"bigint","volume":"number"})";
  const std::string expected =
      R"({"lastBefore":true,"nBefore":true,"defaultCapType":"number","defaultCap":64,)"
      R"("setReturn":"undefined","capAfterZero":1,"capAfterSet":3,)"
      R"("shape":)" +
      shape +
      R"(,"lastClose":104.5,"lastStartNs":"1200000000000","lastEndNs":"1500000000000",)"
      R"("lastVolume":6.5,"byIdBigParam":104.5,"primary":104.5,"otherTf":null,)"
      R"("all":[102.5,103.5,104.5],"two":[103.5,104.5],"zero":0,"nShape":)" +
      shape + "}";
  EXPECT_EQ(json, expected);
}

namespace
{
// A strategy kept in the global `S`, with its ring read back through the
// functions the scripts below define.
struct RingScript
{
  TempJsFile script;
  SymbolRegistry registry;
  LrvxJsStrategy jsStrat;
  std::vector<SymbolId> symIds;
  std::unique_ptr<BridgeStrategy> bridge;

  explicit RingScript(const std::string& body)
      : script(R"(
          var M5 = 5 * 60 * 1000000000;
          class RingStrat extends Strategy {
            constructor() { super({ exchange: "Test", symbols: ["BTCUSDT"] }); }
          }
          var S = new RingStrat();
          lrvx.register(S);
          function closes() {
            return S.lastNClosedBars("BTCUSDT", 0, M5, 100).map(function(b) { return b.close; });
          }
        )" + body),
        jsStrat(script.path(), registry)
  {
    auto ids = jsStrat.symbolIds();
    symIds.assign(ids.begin(), ids.end());
    bridge = std::make_unique<BridgeStrategy>(1, symIds, registry, jsStrat.getCallbacks());
    jsStrat.injectHandle(static_cast<LrvxStrategyHandle>(bridge.get()));
    bridge->start();
  }

  // Bar i closes at base + i.
  void push(int i, double base)
  {
    const int64_t m5 = 5LL * 60 * 1'000'000'000LL;
    BarEvent ev{};
    ev.symbol = symIds[0];
    ev.barType = BarType::Time;
    ev.barTypeParam = static_cast<uint64_t>(m5);
    ev.bar.open = Price::fromDouble(base + i - 0.5);
    ev.bar.close = Price::fromDouble(base + i);
    ev.bar.high = Price::fromDouble(base + i + 1.0);
    ev.bar.low = Price::fromDouble(base + i - 1.0);
    ev.bar.startTime = TimePoint{std::chrono::nanoseconds{m5 * i}};
    ev.bar.endTime = TimePoint{std::chrono::nanoseconds{m5 * (i + 1)}};
    bridge->onBar(ev);
  }

  // JSON of what the global function `name` returns.
  std::string call(const char* name)
  {
    auto* ctx = jsStrat.engine().context();
    JSValue fn = jsStrat.engine().getGlobalProperty(name);
    JSValue res = JS_Call(ctx, fn, JS_UNDEFINED, 0, nullptr);
    std::string out;
    if (JS_IsException(res))
    {
      JSValue exc = JS_GetException(ctx);
      const char* m = JS_ToCString(ctx, exc);
      out = std::string("threw: ") + (m ? m : "?");
      JS_FreeCString(ctx, m);
      JS_FreeValue(ctx, exc);
    }
    else
    {
      JSValue json = JS_JSONStringify(ctx, res, JS_UNDEFINED, JS_UNDEFINED);
      const char* s = JS_ToCString(ctx, json);
      out = s ? s : "";
      JS_FreeCString(ctx, s);
      JS_FreeValue(ctx, json);
    }
    JS_FreeValue(ctx, res);
    JS_FreeValue(ctx, fn);
    return out;
  }
};
}  // namespace

// A ring already full at the default 64 bars: once the script lowers the
// capacity to 3, reads return only the newest 3, oldest first, and the ring
// stays at 3 after the next bar.
TEST(JsIntegrationTest, MultiTfHelpersLoweringCapacityTrimsAFullRing)
{
  RingScript r(R"(
    function before() { return { cap: S.barRingCapacity, n: closes().length }; }
    function lower() {
      S.setBarRingCapacity(3);
      return { cap: S.barRingCapacity, closes: closes(),
               last: S.lastClosedBar("BTCUSDT", 0, M5).close };
    }
  )");
  for (int i = 0; i < 70; ++i)
  {
    r.push(i, 1000.25);
  }
  ASSERT_EQ(r.call("before"), R"({"cap":64,"n":64})");
  EXPECT_EQ(r.call("lower"), R"({"cap":3,"closes":[1067.25,1068.25,1069.25],"last":1069.25})");
  r.push(70, 1000.25);
  EXPECT_EQ(r.call("closes"), "[1068.25,1069.25,1070.25]");
}

// Raising the capacity keeps every bar already held and lets the ring grow.
TEST(JsIntegrationTest, MultiTfHelpersRaisingCapacityKeepsExistingBars)
{
  RingScript r(R"(
    function setThree() { S.setBarRingCapacity(3); return S.barRingCapacity; }
    function setFive() { S.setBarRingCapacity(5); return closes(); }
  )");
  ASSERT_EQ(r.call("setThree"), "3");
  for (int i = 0; i < 5; ++i)
  {
    r.push(i, 2000.5);
  }
  EXPECT_EQ(r.call("setFive"), "[2002.5,2003.5,2004.5]");
  r.push(5, 2000.5);
  r.push(6, 2000.5);
  EXPECT_EQ(r.call("closes"), "[2002.5,2003.5,2004.5,2005.5,2006.5]");
  r.push(7, 2000.5);
  EXPECT_EQ(r.call("closes"), "[2003.5,2004.5,2005.5,2006.5,2007.5]");
}

// The ring's arguments are checked as the other QuickJS globals check theirs
// (toUint32OrThrow, and Node's argUint32 for the same methods): a capacity
// that is not an integer Number from 0 to 4294967295 throws a TypeError whose
// message names "setBarRingCapacity: capacity" and leaves the capacity as it
// was; a barType that is not an integer Number from 0 to 6 (Time .. BpsRange)
// throws a TypeError naming "lastClosedBar: barType" or
// "lastNClosedBars: barType" instead of reading some other bar type's ring.
TEST(JsIntegrationTest, MultiTfHelpersRejectBadRingArguments)
{
  RingScript r(R"(
    function attempt(f, needle) {
      try { f(); return "no throw"; }
      catch (e) {
        if (!(e instanceof TypeError)) return "not a TypeError: " + e;
        return String(e.message).indexOf(needle) >= 0 ? "TypeError" : "unnamed: " + e.message;
      }
    }
    function capacity() {
      var out = {};
      [["bigint", 64n], ["string", "8"], ["fraction", 2.5], ["negative", -1],
       ["NaN", NaN], ["undefined", undefined]].forEach(function(c) {
        out[c[0]] = attempt(function() { S.setBarRingCapacity(c[1]); },
                            "setBarRingCapacity: capacity");
      });
      out.capAfter = S.barRingCapacity;
      return out;
    }
    function barType() {
      var out = {};
      [["string", "0"], ["name", "time"], ["seven", 7], ["wraps to Time", 256],
       ["negative", -1], ["fraction", 1.5]].forEach(function(c) {
        out["last " + c[0]] = attempt(function() { S.lastClosedBar("BTCUSDT", c[1], M5); },
                                      "lastClosedBar: barType");
        out["n " + c[0]] = attempt(function() { S.lastNClosedBars("BTCUSDT", c[1], M5, 5); },
                                   "lastNClosedBars: barType");
      });
      out.wellFormed = S.lastClosedBar("BTCUSDT", 6, M5) === null &&
                       S.lastClosedBar("BTCUSDT", 0, M5).close;
      return out;
    }
  )");
  r.push(0, 3000.0);
  EXPECT_EQ(r.call("capacity"),
            R"({"bigint":"TypeError","string":"TypeError","fraction":"TypeError",)"
            R"("negative":"TypeError","NaN":"TypeError","undefined":"TypeError","capAfter":64})");
  EXPECT_EQ(r.call("barType"),
            R"({"last string":"TypeError","n string":"TypeError",)"
            R"("last name":"TypeError","n name":"TypeError",)"
            R"("last seven":"TypeError","n seven":"TypeError",)"
            R"("last wraps to Time":"TypeError","n wraps to Time":"TypeError",)"
            R"("last negative":"TypeError","n negative":"TypeError",)"
            R"("last fraction":"TypeError","n fraction":"TypeError","wellFormed":3000})");
}

TEST(JsIntegrationTest, JsExceptionInOnTradeDoesNotCrash)
{
  TempJsFile script(R"(
    var tradeCount = 0;
    class TestStrat extends Strategy {
      constructor() { super({ exchange: "T", symbols: ["S1"] }); }
      onTrade(ctx, trade) {
        tradeCount++;
        if (tradeCount === 2) throw new Error("intentional");
      }
    }
    lrvx.register(new TestStrat());
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  auto callbacks = jsStrat.getCallbacks();
  auto symIds = jsStrat.symbolIds();

  auto bridge = std::make_unique<BridgeStrategy>(
      1, std::vector<SymbolId>(symIds.begin(), symIds.end()), registry, callbacks);
  jsStrat.injectHandle(static_cast<LrvxStrategyHandle>(bridge.get()));

  // Trade 1: OK, Trade 2: throws, Trade 3: should still work
  for (int i = 0; i < 3; i++)
  {
    LrvxSymbolContext fctx{};
    fctx.symbol_id = symIds[0];
    LrvxTradeData ftrade{};
    ftrade.symbol = symIds[0];
    ftrade.price_raw = lrvx_price_from_double(100.0);
    ftrade.quantity_raw = lrvx_quantity_from_double(1.0);
    ftrade.is_buy = 1;
    callbacks.on_trade(callbacks.user_data, &fctx, &ftrade);
  }

  JSValue count = jsStrat.engine().getGlobalProperty("tradeCount");
  int32_t countVal = 0;
  JS_ToInt32(jsStrat.engine().context(), &countVal, count);
  EXPECT_EQ(countVal, 3);  // All 3 trades processed
  JS_FreeValue(jsStrat.engine().context(), count);
}

// ============================================================
// One JSRuntime, one dedicated thread. The live engine subscribes a
// single strategy to three independently-threaded buses (trades, book
// updates, bars); before LrvxJsExecutor, that meant up to three threads
// entering the same non-reentrant QuickJS runtime concurrently. Reproduced
// pre-fix at 10 events; these run at 10,000+ across two producer threads.
// ============================================================

namespace
{
const char* const kCounterStrategyScript = R"(
    var tradeCount = 0;
    var bookCount = 0;
    class CounterStrat extends Strategy {
      constructor() { super({ exchange: "T", symbols: ["S1"] }); }
      onTrade(ctx, trade) { tradeCount++; }
      onBookUpdate(ctx, book) { bookCount++; }
    }
    lrvx.register(new CounterStrat());
  )";

int32_t readGlobalInt32(LrvxJsStrategy& strat, const char* name)
{
  JSValue v = strat.engine().getGlobalProperty(name);
  int32_t out = 0;
  JS_ToInt32(strat.engine().context(), &out, v);
  JS_FreeValue(strat.engine().context(), v);
  return out;
}
}  // namespace

// t13: two producer threads (one trades, one book updates) hammer a single
// LrvxJsExecutor through the callbacks lrvx_live_engine_add_strategy would
// use. Manual threads rather than the real bus, so this isolates the
// executor/queue design from the eventing subsystem's own behavior.
TEST(JsExecutorThreadingTest, ManualProducerThreadsDoNotCorruptRuntime)
{
  constexpr int kPerThread = 5000;  // 10,000 events total, matching the acceptance test
  constexpr int kRuns = 20;         // the acceptance bar: zero crashes in 20 runs
  for (int run = 0; run < kRuns; ++run)
  {
    TempJsFile script(kCounterStrategyScript);
    SymbolRegistry registry;
    LrvxJsExecutor executor(script.path(), registry);
    auto symIds = executor.symbolIds();
    ASSERT_FALSE(symIds.empty());
    auto callbacks = executor.getCallbacks();

    std::thread tradeThread(
        [&]
        {
          for (int i = 0; i < kPerThread; ++i)
          {
            LrvxSymbolContext fctx{};
            fctx.symbol_id = symIds[0];
            LrvxTradeData ftrade{};
            ftrade.symbol = symIds[0];
            ftrade.price_raw = lrvx_price_from_double(100.0 + i);
            ftrade.quantity_raw = lrvx_quantity_from_double(1.0);
            callbacks.on_trade(callbacks.user_data, &fctx, &ftrade);
          }
        });
    std::thread bookThread(
        [&]
        {
          for (int i = 0; i < kPerThread; ++i)
          {
            LrvxSymbolContext fctx{};
            fctx.symbol_id = symIds[0];
            LrvxBookData fbook{};
            fbook.symbol = symIds[0];
            callbacks.on_book(callbacks.user_data, &fctx, &fbook);
          }
        });
    tradeThread.join();
    bookThread.join();
    executor.waitIdle();

    // Read the counters back through the executor's own queue -- not by
    // touching engine() from this thread, which is exactly the kind of
    // foreign-thread access the owner-thread check exists to refuse.
    EXPECT_EQ(executor.getGlobalInt32("tradeCount"), kPerThread);
    EXPECT_EQ(executor.getGlobalInt32("bookCount"), kPerThread);
  }
}

// Same scenario, but through the actual public C ABI: lrvx_live_engine_*,
// exactly the path lrvx_live_engine_add_strategy documents. This is what
// broke in the audit's t13live reproduction (3/3 crashes, first crash at
// 10 events); the JSRuntime itself must now survive 10,000 events
// published from this thread while the live engine's three internal bus
// threads dispatch them.
//
// Driving a real lrvx_live_engine this hard exercises more than the JS
// runtime -- it also exercises lrvx::Strategy's per-symbol state, which
// every BridgeStrategy-based binding (Node, Python, Codon, QuickJS) reads
// and writes from whatever bus thread happens to deliver an event for
// that symbol. That state now has one owner: a symbol's context belongs
// to whoever holds that symbol's lock, and a dispatch keeps the lock until
// its hook returns. Before that rule existed, a trade and a book update
// for the *same* symbol arriving on two bus threads both wrote the
// context with nothing between them, and ThreadSanitizer reported it as
// races in SymbolStateMap::operator[], NLevelOrderBook::applyBookUpdate,
// Strategy::onBookUpdate and Decimal::raw().
//
// So this test runs under every configuration, ThreadSanitizer included,
// and asserts exact counts rather than bounds -- an event could be
// dropped only while the race was live.
TEST(JsExecutorThreadingTest, LiveEngineThreeBusesDoNotCorruptRuntime)
{
  constexpr int kEventsPerKind = 5000;  // 10,000 total, per the acceptance test

  TempJsFile script(kCounterStrategyScript);
  SymbolRegistry registry;
  LrvxJsExecutor executor(script.path(), registry);
  auto symIds = executor.symbolIds();
  ASSERT_FALSE(symIds.empty());

  LrvxRegistryHandle regHandle = static_cast<LrvxRegistryHandle>(&registry);
  LrvxStrategyHandle strat = lrvx_strategy_create(
      1, symIds.data(), static_cast<uint32_t>(symIds.size()), regHandle, executor.getCallbacks());
  ASSERT_NE(strat, nullptr);
  executor.injectHandle(strat);

  LrvxLiveEngineHandle engine = lrvx_live_engine_create(regHandle);
  ASSERT_NE(engine, nullptr);
  lrvx_live_engine_add_strategy(engine, strat, nullptr, nullptr);
  lrvx_live_engine_start(engine);

  for (int i = 0; i < kEventsPerKind; ++i)
  {
    lrvx_live_engine_publish_trade(engine, symIds[0], 100.0 + i, 1.0, 1, 1000000000LL + i);
    double bidP = 99.0, bidQ = 1.0, askP = 101.0, askQ = 1.0;
    lrvx_live_engine_publish_book_snapshot(engine, symIds[0], &bidP, &bidQ, 1, &askP, &askQ, 1,
                                           1000000000LL + i);
  }

  // Wait for the bus threads to finish delivering before stopping the
  // engine. The buses throw away whatever is still in the ring at stop()
  // unless drain-on-stop is switched on, so stopping first would count
  // that truncation as a lost event and there would be no way to tell it
  // apart from a real one.
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(2);
  int trades = 0;
  int books = 0;
  while (std::chrono::steady_clock::now() < deadline)
  {
    trades = executor.getGlobalInt32("tradeCount");
    books = executor.getGlobalInt32("bookCount");
    if (trades >= kEventsPerKind && books >= kEventsPerKind)
    {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }

  lrvx_live_engine_stop(engine);
  executor.waitIdle();

  // Reaching here at all -- 10,000 events on 3 live bus threads -- is the
  // point of this test: pre-fix this crashed 3/3 times, usually inside
  // the first ten events. Exact counts, not bounds: every published event
  // reaches the strategy exactly once.
  EXPECT_EQ(executor.getGlobalInt32("tradeCount"), kEventsPerKind);
  EXPECT_EQ(executor.getGlobalInt32("bookCount"), kEventsPerKind);

  lrvx_live_engine_destroy(engine);
  lrvx_strategy_destroy(strat);
}

// Control: the same 10x the event volume (400,000), single-threaded, to
// rule out "just a lot of events" as an alternative explanation for a
// pre-fix crash. Must stay clean both before and after the fix.
TEST(JsExecutorThreadingTest, SingleThreadedControlHandles400kEvents)
{
  TempJsFile script(kCounterStrategyScript);
  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  auto callbacks = jsStrat.getCallbacks();
  auto symIds = jsStrat.symbolIds();
  ASSERT_FALSE(symIds.empty());

  auto bridge = std::make_unique<BridgeStrategy>(
      1, std::vector<SymbolId>(symIds.begin(), symIds.end()), registry, callbacks);
  jsStrat.injectHandle(static_cast<LrvxStrategyHandle>(bridge.get()));

  constexpr int kTotal = 200000;
  for (int i = 0; i < kTotal; ++i)
  {
    LrvxSymbolContext fctx{};
    fctx.symbol_id = symIds[0];
    LrvxTradeData ftrade{};
    ftrade.symbol = symIds[0];
    ftrade.price_raw = lrvx_price_from_double(100.0);
    ftrade.quantity_raw = lrvx_quantity_from_double(1.0);
    callbacks.on_trade(callbacks.user_data, &fctx, &ftrade);
    LrvxBookData fbook{};
    fbook.symbol = symIds[0];
    callbacks.on_book(callbacks.user_data, &fctx, &fbook);
  }

  EXPECT_EQ(readGlobalInt32(jsStrat, "tradeCount"), kTotal);
  EXPECT_EQ(readGlobalInt32(jsStrat, "bookCount"), kTotal);
}

// ============================================================
// The microtask queue is now drained after every dispatch
// (LrvxJsStrategy::invokeMethod calls LrvxJsEngine::pumpPendingJobs()).
// Before this fix, JS_ExecutePendingJob was never called anywhere in this
// engine: an `await` inside onTrade never resumed, the order was never
// placed, and the unresolved job leaked ~1.6 KB per event until the heap
// limit killed the process a few thousand events later.
// ============================================================

TEST(JsIntegrationTest, AsyncOnTradeResumesAfterAwait)
{
  TempJsFile script(R"(
    var resumed = false;
    var orderId = -1;
    class TestStrat extends Strategy {
      constructor() { super({ exchange: "T", symbols: ["S1"] }); }
      async onTrade(ctx, trade) {
        await Promise.resolve();
        resumed = true;
        orderId = this.limitBuy({ symbol: trade.symbol, price: 100.0, qty: 1.0 });
      }
    }
    lrvx.register(new TestStrat());
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  auto callbacks = jsStrat.getCallbacks();
  auto symIds = jsStrat.symbolIds();

  auto bridge = std::make_unique<BridgeStrategy>(
      1, std::vector<SymbolId>(symIds.begin(), symIds.end()), registry, callbacks);
  jsStrat.injectHandle(static_cast<LrvxStrategyHandle>(bridge.get()));

  LrvxSymbolContext fctx{};
  fctx.symbol_id = symIds[0];
  LrvxTradeData ftrade{};
  ftrade.symbol = symIds[0];
  ftrade.price_raw = lrvx_price_from_double(100.0);
  ftrade.quantity_raw = lrvx_quantity_from_double(1.0);
  callbacks.on_trade(callbacks.user_data, &fctx, &ftrade);

  JSValue resumed = jsStrat.engine().getGlobalProperty("resumed");
  EXPECT_TRUE(JS_ToBool(jsStrat.engine().context(), resumed));
  JS_FreeValue(jsStrat.engine().context(), resumed);
  EXPECT_GT(readGlobalInt32(jsStrat, "orderId"), 0);
}

TEST(JsIntegrationTest, AsyncOnTradeManyEventsDoNotLeakQueuedJobs)
{
  // Pre-fix this grew the heap by ~1.6 KB/event and hit the 32 MB default
  // limit around event 20,400; 2,000 events stays well under that if the
  // drain is working and would already show heap-limit failures if it is
  // not (JS_NewFloat64/JS_Call would start throwing OOM inside onTrade).
  TempJsFile script(R"(
    var completed = 0;
    class TestStrat extends Strategy {
      constructor() { super({ exchange: "T", symbols: ["S1"] }); }
      async onTrade(ctx, trade) {
        await Promise.resolve();
        completed++;
      }
    }
    lrvx.register(new TestStrat());
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  auto callbacks = jsStrat.getCallbacks();
  auto symIds = jsStrat.symbolIds();

  auto bridge = std::make_unique<BridgeStrategy>(
      1, std::vector<SymbolId>(symIds.begin(), symIds.end()), registry, callbacks);
  jsStrat.injectHandle(static_cast<LrvxStrategyHandle>(bridge.get()));

  constexpr int kEvents = 2000;
  for (int i = 0; i < kEvents; ++i)
  {
    LrvxSymbolContext fctx{};
    fctx.symbol_id = symIds[0];
    LrvxTradeData ftrade{};
    ftrade.symbol = symIds[0];
    ftrade.price_raw = lrvx_price_from_double(100.0);
    ftrade.quantity_raw = lrvx_quantity_from_double(1.0);
    callbacks.on_trade(callbacks.user_data, &fctx, &ftrade);
  }

  EXPECT_EQ(readGlobalInt32(jsStrat, "completed"), kEvents);
}

// ============================================================
// NaN, +-Infinity, and a missing quantity field used to reach the
// exchange as price 0 / INT64_MAX / quantity 0 with no error at all.
// ============================================================

TEST(JsIntegrationTest, OrderPriceAndQuantityRejectNonFiniteInput)
{
  TempJsFile script(R"(
    var results = [];
    function tryOrder(opts) {
      try {
        this.limitBuy(opts);
        results.push("ok");
      } catch (e) {
        results.push("threw:" + e.message);
      }
    }
    class TestStrat extends Strategy {
      constructor() { super({ exchange: "T", symbols: ["S1"] }); }
      onTrade(ctx, trade) {
        tryOrder.call(this, { symbol: trade.symbol, price: NaN, qty: 1.0 });
        tryOrder.call(this, { symbol: trade.symbol, price: Infinity, qty: 1.0 });
        tryOrder.call(this, { symbol: trade.symbol, price: -Infinity, qty: 1.0 });
        tryOrder.call(this, { symbol: trade.symbol, price: 100.0, qty: undefined });
        tryOrder.call(this, { symbol: trade.symbol, price: 100.0, qty: 0 });
        tryOrder.call(this, { symbol: trade.symbol, price: 100.0, qty: -1.0 });
        tryOrder.call(this, { symbol: trade.symbol, price: 100.5, qty: 2.0 });
      }
    }
    lrvx.register(new TestStrat());
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  auto callbacks = jsStrat.getCallbacks();
  auto symIds = jsStrat.symbolIds();

  auto bridge = std::make_unique<BridgeStrategy>(
      1, std::vector<SymbolId>(symIds.begin(), symIds.end()), registry, callbacks);
  jsStrat.injectHandle(static_cast<LrvxStrategyHandle>(bridge.get()));

  LrvxSymbolContext fctx{};
  fctx.symbol_id = symIds[0];
  LrvxTradeData ftrade{};
  ftrade.symbol = symIds[0];
  ftrade.price_raw = lrvx_price_from_double(100.0);
  ftrade.quantity_raw = lrvx_quantity_from_double(1.0);
  callbacks.on_trade(callbacks.user_data, &fctx, &ftrade);

  auto* ctx = jsStrat.engine().context();
  JSValue results = jsStrat.engine().getGlobalProperty("results");
  for (int i = 0; i < 7; ++i)
  {
    JSValue elem = JS_GetPropertyUint32(ctx, results, i);
    const char* s = JS_ToCString(ctx, elem);
    std::string entry = s ? s : "";
    JS_FreeCString(ctx, s);
    JS_FreeValue(ctx, elem);
    if (i < 6)
    {
      EXPECT_TRUE(entry.rfind("threw:", 0) == 0) << "case " << i << " got: " << entry;
    }
    else
    {
      EXPECT_EQ(entry, "ok") << "the one healthy order must still go through";
    }
  }
  JS_FreeValue(ctx, results);
}

// Every emit clears the last error first, so lrvx.lastError() read right
// after one is '' unless that emit left a reason. It used to read back
// whatever an earlier call had left.
TEST(JsIntegrationTest, AnEmitClearsAStaleLastError)
{
  TempJsFile script(R"(
    var before = [];
    var after = [];
    function stale() {
      lrvx.recompressSegment("/no/such/lrvx-emit-stale-a.lrvx", "/no/such/b.lrvx", 1);
      before.push(lrvx.lastError());
    }
    class TestStrat extends Strategy {
      constructor() { super({ exchange: "T", symbols: ["S1"] }); }
      onTrade(ctx, trade) {
        stale();
        var id = this.limitBuy({ symbol: trade.symbol, price: 100.5, qty: 2.0 });
        after.push(lrvx.lastError());
        stale();
        this.marketBuy({ symbol: trade.symbol, qty: 1.0 });
        after.push(lrvx.lastError());
        stale();
        this.modify(id, { price: 101.0, qty: 1.0 });
        after.push(lrvx.lastError());
        stale();
        this.cancel(id);
        after.push(lrvx.lastError());
        stale();
        this.cancelAll(trade.symbol);
        after.push(lrvx.lastError());
      }
    }
    lrvx.register(new TestStrat());
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  auto callbacks = jsStrat.getCallbacks();
  auto symIds = jsStrat.symbolIds();

  auto bridge = std::make_unique<BridgeStrategy>(
      1, std::vector<SymbolId>(symIds.begin(), symIds.end()), registry, callbacks);
  jsStrat.injectHandle(static_cast<LrvxStrategyHandle>(bridge.get()));

  LrvxSymbolContext fctx{};
  fctx.symbol_id = symIds[0];
  LrvxTradeData ftrade{};
  ftrade.symbol = symIds[0];
  ftrade.price_raw = lrvx_price_from_double(100.0);
  ftrade.quantity_raw = lrvx_quantity_from_double(1.0);
  callbacks.on_trade(callbacks.user_data, &fctx, &ftrade);

  auto* ctx = jsStrat.engine().context();
  const auto strings = [&](const char* name)
  {
    std::vector<std::string> out;
    JSValue arr = jsStrat.engine().getGlobalProperty(name);
    for (uint32_t i = 0; i < 5; ++i)
    {
      JSValue elem = JS_GetPropertyUint32(ctx, arr, i);
      const char* s = JS_ToCString(ctx, elem);
      out.emplace_back(s ? s : "<missing>");
      JS_FreeCString(ctx, s);
      JS_FreeValue(ctx, elem);
    }
    JS_FreeValue(ctx, arr);
    return out;
  };
  for (const std::string& stale : strings("before"))
  {
    EXPECT_NE(stale.find("lrvx-emit-stale-a"), std::string::npos) << stale;
  }
  const char* emits[] = {"limitBuy", "marketBuy", "modify", "cancel", "cancelAll"};
  const auto after = strings("after");
  for (size_t i = 0; i < after.size(); ++i)
  {
    EXPECT_EQ(after[i], "") << emits[i] << " left the stale reason behind";
  }
  lrvx_clear_last_error();
}

// ============================================================
// A non-string (or throwing-toString) graph node name used to
// reach strlen(nullptr) and segfault. It must throw a catchable TypeError
// instead.
// ============================================================

TEST(JsIntegrationTest, GraphAddNodeWithSymbolNameThrowsInsteadOfCrashing)
{
  LrvxJsEngine engine;
  registerLrvxBindings(engine.context());
  EXPECT_TRUE(engine.eval(R"(
    var threw = false;
    var g = __lrvx_graph_create();
    try {
      __lrvx_graph_add_node(g, Symbol('ema'), [], function() { return []; }, {});
    } catch (e) {
      threw = true;
    }
    __lrvx_graph_destroy(g);
  )"));
  JSValue threw = engine.getGlobalProperty("threw");
  EXPECT_TRUE(JS_ToBool(engine.context(), threw));
  JS_FreeValue(engine.context(), threw);
}

// ============================================================
// High/low/close arrays of mismatched length used to segfault
// (empty arrays) or silently read past the shorter buffer (near-matching
// lengths). Every high/low/close indicator now validates the three
// lengths match before calling into the C ABI.
// ============================================================

TEST(JsIntegrationTest, AtrWithMismatchedArrayLengthsThrows)
{
  LrvxJsEngine engine;
  registerLrvxBindings(engine.context());
  EXPECT_TRUE(engine.eval(R"(
    var threw = false;
    try {
      __lrvx_indicator_atr([10, 11, 12, 13, 14, 15, 16, 17, 18, 19], [], [], 3);
    } catch (e) {
      threw = true;
    }
  )"));
  JSValue threw = engine.getGlobalProperty("threw");
  EXPECT_TRUE(JS_ToBool(engine.context(), threw));
  JS_FreeValue(engine.context(), threw);
}

// ============================================================
// The feed clock handle used to be a raw pointer round-tripped
// through a BigInt, so any integer a script cared to pass was dereferenced
// directly, and there was no destroy() at all on the JS facade. It is now
// a typed, finalized handle: a forged or already-destroyed handle throws
// or no-ops instead of touching arbitrary memory, and destroy() exists.
// ============================================================

TEST(JsIntegrationTest, FeedClockForgedHandleIsRejectedNotDereferenced)
{
  // destroy() on a bogus handle is a deliberate no-op (matching every
  // other handle-shaped destroy() in this file) rather than a throw --
  // the assertion here is that it does not touch the number 12345 as a
  // pointer. A read/write accessor on the same bogus handle is expected
  // to throw, since (unlike destroy) it has no sensible no-op result.
  LrvxJsEngine engine;
  registerLrvxBindings(engine.context());
  EXPECT_TRUE(engine.eval(R"(
    __lrvx_feed_clock_destroy(12345n);   // must not crash
    var threw = false;
    try {
      __lrvx_feed_clock_symbol_count(12345n);
    } catch (e) {
      threw = true;
    }
  )"));
  JSValue threw = engine.getGlobalProperty("threw");
  EXPECT_TRUE(JS_ToBool(engine.context(), threw));
  JS_FreeValue(engine.context(), threw);
}

TEST(JsIntegrationTest, FeedClockDoubleDestroyAndDestroyThenUseAreSafe)
{
  // Bare LrvxJsEngine only has the __lrvx_* globals (the class sugar in
  // quickjs/lrvx/feed_clock.js is part of loadStdlib(), which only
  // LrvxJsStrategy runs) -- exercise the same lifecycle through them.
  LrvxJsEngine engine;
  registerLrvxBindings(engine.context());
  EXPECT_TRUE(engine.eval(R"(
    var h = __lrvx_feed_clock_create([1], 1, 0, 1000, 1, 10);
    __lrvx_feed_clock_destroy(h);
    var threw = false;
    try {
      __lrvx_feed_clock_destroy(h);           // second destroy: no-op, not SIGABRT
      __lrvx_feed_clock_symbol_count(h);       // use-after-destroy: must throw
    } catch (e) {
      threw = true;
    }
  )"));
  JSValue threw = engine.getGlobalProperty("threw");
  EXPECT_TRUE(JS_ToBool(engine.context(), threw));
  JS_FreeValue(engine.context(), threw);
}

TEST(JsIntegrationTest, FeedClockCountMismatchedWithArrayIsRejected)
{
  // The other half of the unbounded-allocation bug below: `count` used
  // to size a std::vector directly with no relation to the array
  // actually passed -- the reproduction used count=4e9 against a
  // 1-element array. It must now be rejected instead of allocating.
  LrvxJsEngine engine;
  registerLrvxBindings(engine.context());
  EXPECT_TRUE(engine.eval(R"(
    var threw = false;
    try {
      __lrvx_feed_clock_create([1], 4000000000, 0, 1000, 1, 10);
    } catch (e) {
      threw = true;
    }
  )"));
  JSValue threw = engine.getGlobalProperty("threw");
  EXPECT_TRUE(JS_ToBool(engine.context(), threw));
  JS_FreeValue(engine.context(), threw);
}

// ============================================================
// A count taken straight from JS used to size a plain
// std::vector, bypassing the engine's own memory limit entirely (measured:
// 11 GB RSS from one line before this fix). lastNClosedBars has the same
// shape of bug (n straight into vector<LrvxBar>(n)) and is capped the
// same way.
// ============================================================

TEST(JsIntegrationTest, LastNClosedBarsRejectsAbsurdCount)
{
  TempJsFile script(R"(
    var threw = false;
    var returned = -1;
    class TestStrat extends Strategy {
      constructor() { super({ exchange: "T", symbols: ["S1"] }); }
      onStart() {
        try {
          returned = this.lastNClosedBars(this._symbolMap["S1"], 0, 60000000000, 4000000000).length;
        } catch (e) {
          threw = true;
        }
      }
    }
    lrvx.register(new TestStrat());
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  auto callbacks = jsStrat.getCallbacks();
  auto symIds = jsStrat.symbolIds();
  auto bridge = std::make_unique<BridgeStrategy>(
      1, std::vector<SymbolId>(symIds.begin(), symIds.end()), registry, callbacks);
  jsStrat.injectHandle(static_cast<LrvxStrategyHandle>(bridge.get()));
  callbacks.on_start(callbacks.user_data);

  JSValue threw = jsStrat.engine().getGlobalProperty("threw");
  EXPECT_TRUE(JS_ToBool(jsStrat.engine().context(), threw));
  JS_FreeValue(jsStrat.engine().context(), threw);
}

// ============================================================
// IndicatorGraph had no finalizer at all: a graph dropped without
// .destroy() leaked its C++ state (and every JS function reference each
// node held) for the life of the process. It also did not null its opaque
// pointer on destroy, so a second destroy (or a call through the raw
// global on a saved handle) was a double-free / use-after-free.
// ============================================================

TEST(JsIntegrationTest, IndicatorGraphWithoutDestroyIsReclaimedByGc)
{
  // Bare LrvxJsEngine has no `lrvx` global (that sugar comes from
  // loadStdlib(), which only LrvxJsStrategy runs) -- drive the graph
  // through the same __lrvx_graph_* globals the class wrapper itself
  // calls.
  LrvxJsEngine engine;
  registerLrvxBindings(engine.context());
  EXPECT_TRUE(engine.eval(R"(
    for (var i = 0; i < 2000; i++) {
      var g = __lrvx_graph_create();
      __lrvx_graph_set_bars(g, 1, [1, 2, 3], null, null, null);
      // g is dropped here without destroy() -- the finalizer must free it,
      // where pre-fix it leaked ~2.6 KB per graph unconditionally.
    }
    var done = true;
  )"));
  // The quantitative side of this (does memory actually come back) is
  // covered by the ASan/LSan leak check in CI, which this path now feeds
  // correctly; here the assertion is that dropping 2000 undestroyed
  // graphs does not itself misbehave.
  JSValue done = engine.getGlobalProperty("done");
  EXPECT_TRUE(JS_ToBool(engine.context(), done));
  JS_FreeValue(engine.context(), done);
}

// ============================================================
// The generic handle class every other handle-returning binding in this
// file shares (OrderGroup, Book, SimulatedExecutor, Account, ...) had the
// exact same missing-finalizer defect as IndicatorGraph above, just not
// yet caught: an AddressSanitizer leak-detection run (CI only -- leak
// detection does not run locally on this project's development platform,
// see the note on lrvxJsHandleLiveCountForTesting()) found 912 bytes
// leaked through OrderGroup specifically, but the underlying class is
// shared by every handle type built on createHandleObject, and every one
// of them leaked identically whenever a script dropped the wrapper
// without calling .destroy(). All of them (42 owned handle types across
// the file, audited individually against their C++ implementation to
// confirm each is a real allocation and not a borrowed view into
// something else's memory) now get a destroy function threaded through
// at creation and a shared finalizer that calls it.
//
// This test does not depend on a sanitizer to catch a regression here:
// lrvxJsHandleLiveCountForTesting() is a live-object counter maintained
// by createHandleObject/the finalizer/destroy() themselves, so it works
// in a plain, unsanitized build -- which is the only kind of local build
// this leak class can be checked in at all, since LeakSanitizer is not
// available locally on this platform (ASan runs, but leak detection
// inside it is Linux-only; this repo's sanitizer CI job is where that
// half actually executes). If a future handle type is added and its
// create site forgets to pass a destroy function, this test's delta
// assertion catches it without needing that CI job to run first.
// ============================================================

TEST(JsIntegrationTest, HandlesDroppedWithoutDestroyAreReclaimedNotLeaked)
{
  size_t before = lrvxJsHandleLiveCountForTesting();
  {
    LrvxJsEngine engine;
    registerLrvxBindings(engine.context());
    // A handful of distinct handle types sharing the generic class,
    // spanning different files' worth of createHandleObject call sites:
    // OrderGroup (the type the leak report actually named), a book, and
    // a simulated executor. None of these call .destroy().
    EXPECT_TRUE(engine.eval(R"(
      for (var i = 0; i < 50; i++) {
        __lrvx_order_group_create();
        __lrvx_book_create(0.01);
        __lrvx_simulated_executor_create();
      }
      var done = true;
    )"));
    JSValue done = engine.getGlobalProperty("done");
    EXPECT_TRUE(JS_ToBool(engine.context(), done));
    JS_FreeValue(engine.context(), done);
    // engine's destructor runs at the end of this scope, freeing the
    // JSContext and JSRuntime. QuickJS finalizes every object still
    // alive in a runtime as part of freeing it, so this is what stands
    // in for "the script ended and nothing was explicitly destroyed" --
    // exactly the reported scenario, not a contrived one.
  }
  size_t after = lrvxJsHandleLiveCountForTesting();
  EXPECT_EQ(after, before) << "150 handles (50 each of order group / book / "
                              "simulated executor) were dropped without "
                              "destroy() and without the engine's teardown "
                              "reclaiming them -- the finalizer path is not "
                              "running for at least one of these types";
}

TEST(JsIntegrationTest, ExplicitDestroyAlsoReclaimsAndIsIdempotent)
{
  size_t before = lrvxJsHandleLiveCountForTesting();
  LrvxJsEngine engine;
  registerLrvxBindings(engine.context());
  EXPECT_TRUE(engine.eval(R"(
    var g = __lrvx_order_group_create();
    __lrvx_order_group_destroy(g);
    __lrvx_order_group_destroy(g);  // second destroy: no-op, not a double-free
  )"));
  // Explicit destroy() must release the live-count slot immediately, not
  // wait for the runtime to be torn down.
  EXPECT_EQ(lrvxJsHandleLiveCountForTesting(), before);
}

TEST(JsIntegrationTest, IndicatorGraphDoubleDestroyAndUseAfterDestroyAreSafe)
{
  LrvxJsEngine engine;
  registerLrvxBindings(engine.context());
  EXPECT_TRUE(engine.eval(R"(
    var g = __lrvx_graph_create();
    __lrvx_graph_destroy(g);
    __lrvx_graph_destroy(g);   // second destroy: no-op, not SIGABRT
    var threw = false;
    try {
      __lrvx_graph_set_bars(g, 1, [1], null, null, null);  // use-after-destroy
    } catch (e) {
      threw = true;
    }
  )"));
  JSValue threw = engine.getGlobalProperty("threw");
  EXPECT_TRUE(JS_ToBool(engine.context(), threw));
  JS_FreeValue(engine.context(), threw);
}

// ============================================================
// Dispatching into a script that never called lrvx.register()
// used to throw a TypeError from inside every single dispatcher and
// silently accumulate a stale pending exception across events. It must
// now no-op instead.
// ============================================================

TEST(JsIntegrationTest, DispatchWithoutRegisterIsANoOpNotAnAccumulatingException)
{
  TempJsFile script("var x = 1;");
  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  auto callbacks = jsStrat.getCallbacks();
  ASSERT_TRUE(jsStrat.symbolIds().empty());

  LrvxSymbolContext fctx{};
  LrvxTradeData ftrade{};
  for (int i = 0; i < 3; ++i)
  {
    callbacks.on_trade(callbacks.user_data, &fctx, &ftrade);
  }
  callbacks.on_start(callbacks.user_data);

  // No observable way to ask "is there a pending exception" from outside
  // the engine (by design -- that is exactly the owner-thread boundary);
  // the assertion is that dispatching repeatedly into an unregistered
  // strategy does not throw, crash, or hang.
  SUCCEED();
}

// ============================================================
// No interrupt handler and no stack-size limit used to mean a strategy
// stuck in an infinite loop could only be stopped with SIGKILL. The
// interrupt handler now unwinds any single callback invocation that runs
// longer than its budget.
// ============================================================

TEST(JsIntegrationTest, InfiniteLoopInCallbackIsInterruptedNotHung)
{
  TempJsFile script(R"(
    var reached = false;
    class TestStrat extends Strategy {
      constructor() { super({ exchange: "T", symbols: ["S1"] }); }
      onTrade(ctx, trade) {
        while (true) { }
        reached = true;  // never reached
      }
    }
    lrvx.register(new TestStrat());
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  jsStrat.engine().setInterruptBudget(std::chrono::milliseconds(200));
  auto callbacks = jsStrat.getCallbacks();
  auto symIds = jsStrat.symbolIds();
  auto bridge = std::make_unique<BridgeStrategy>(
      1, std::vector<SymbolId>(symIds.begin(), symIds.end()), registry, callbacks);
  jsStrat.injectHandle(static_cast<LrvxStrategyHandle>(bridge.get()));

  auto start = std::chrono::steady_clock::now();
  LrvxSymbolContext fctx{};
  fctx.symbol_id = symIds[0];
  LrvxTradeData ftrade{};
  ftrade.symbol = symIds[0];
  callbacks.on_trade(callbacks.user_data, &fctx, &ftrade);
  auto elapsed = std::chrono::steady_clock::now() - start;

  // Interrupted well under a naive "wait forever" -- generous margin above
  // the 200ms budget to stay stable under CI scheduling noise.
  EXPECT_LT(elapsed, std::chrono::seconds(5));

  // The runtime must still be usable afterwards: the interrupt unwinds the
  // one stuck call, it does not tear down the engine.
  callbacks.on_trade(callbacks.user_data, &fctx, &ftrade);
}

// ============================================================
// String conversion at the JS boundary
//
// JS_ToCString returns nullptr for anything it cannot turn into a string
// (a Symbol, an object whose toString throws, a runtime out of memory).
// Every binding that takes a string now goes through the owning holder in
// js_cstring.h, so the nullptr becomes a thrown TypeError at the boundary
// instead of a strlen(nullptr) inside a C function. The tests below cover
// the three behaviours the holder offers rather than all of the call
// sites: a required argument, an optional one, and a site that
// substitutes a fallback.
// ============================================================

namespace
{
bool jsThrowsOn(LrvxJsEngine& engine, const std::string& expr)
{
  std::string script = "threw = false; try { " + expr + "; } catch (e) { threw = true; }";
  if (!engine.eval(script))
  {
    return false;
  }
  JSValue threw = engine.getGlobalProperty("threw");
  const bool did = JS_ToBool(engine.context(), threw) == 1;
  JS_FreeValue(engine.context(), threw);
  return did;
}
}  // namespace

TEST(JsIntegrationTest, RequiredStringArgumentsRejectUnconvertibleValues)
{
  LrvxJsEngine engine;
  registerLrvxBindings(engine.context());
  ASSERT_TRUE(engine.eval("var threw = false;"));

  // A Symbol: JS_ToCString refuses it outright.
  EXPECT_TRUE(jsThrowsOn(engine, "__lrvx_segment_validate(Symbol('x'))"));
  EXPECT_TRUE(jsThrowsOn(engine, "__lrvx_dw_create(Symbol('x'))"));
  EXPECT_TRUE(jsThrowsOn(engine, "__lrvx_dr_create(Symbol('x'))"));
  EXPECT_TRUE(jsThrowsOn(engine, "__lrvx_part_create(Symbol('x'))"));

  // An object whose toString throws: the conversion propagates that
  // exception rather than handing back a pointer.
  const std::string throwing = "{ toString: function() { throw new Error('nope'); } }";
  EXPECT_TRUE(jsThrowsOn(engine, "__lrvx_dw_create(" + throwing + ")"));
  EXPECT_TRUE(jsThrowsOn(engine, "__lrvx_dr_create(" + throwing + ")"));
  EXPECT_TRUE(jsThrowsOn(engine, "__lrvx_tape_diff('/tmp/a', " + throwing + ")"));

  // The runtime survives all of it.
  EXPECT_TRUE(engine.eval("var alive = 1 + 1;"));
}

TEST(JsIntegrationTest, OptionalStringArgumentIsEitherAbsentOrConvertible)
{
  LrvxJsEngine engine;
  registerLrvxBindings(engine.context());
  ASSERT_TRUE(engine.eval("var threw = false;"));

  // Absent: the binding falls back to its documented default.
  EXPECT_TRUE(engine.eval(R"(
    var series = [];
    for (var i = 0; i < 40; i++) { series.push(Math.sin(i / 3) * 10 + i * 0.01); }
    var withDefault = __lrvx_indicator_adf(series, 4);
    var withExplicit = __lrvx_indicator_adf(series, 4, 'c');
  )"));
  JSValue a = engine.getGlobalProperty("withDefault");
  JSValue b = engine.getGlobalProperty("withExplicit");
  EXPECT_TRUE(JS_IsObject(a));
  EXPECT_TRUE(JS_IsObject(b));
  JS_FreeValue(engine.context(), a);
  JS_FreeValue(engine.context(), b);

  // Present but unconvertible: rejected, not silently defaulted.
  EXPECT_TRUE(jsThrowsOn(engine, "__lrvx_indicator_adf(series, 4, Symbol('c'))"));
}

TEST(JsIntegrationTest, FallbackStringSitesSurviveUnconvertibleValues)
{
  LrvxJsEngine engine;
  registerLrvxBindings(engine.context());
  // console.log formats whatever it is handed; a Symbol argument must not
  // reach a C string function as a null pointer.
  EXPECT_TRUE(engine.eval("console.log(Symbol('x'), 'and text');"));
  EXPECT_TRUE(engine.eval("var alive = 1 + 1;"));
}

// ============================================================
// Nanosecond timestamps across the JS boundary
//
// An exchange timestamp is around 1.76e18 nanoseconds, far past 2^53,
// where a double stops holding every integer. At that magnitude
// neighbouring doubles sit 256 ns apart, so two trades 100 ns apart used
// to arrive in JS carrying the same number. Nothing about that shows up
// until something orders events by timestamp: a merge that resolves ties
// toward the later feed then emits the two in the wrong order. The fields
// cross as BigInt now, so the two values stay distinct and the merge keeps
// the order the engine dispatched.
// ============================================================

TEST(JsIntegrationTest, NanosecondTimestampsKeepEventOrderAcrossFeeds)
{
  TempJsFile script(R"(
    var feedA = [];
    var feedB = [];
    var tsType = "";

    class TestStrat extends Strategy {
      constructor() { super({ exchange: "Test", symbols: ["AAAUSDT", "BBBUSDT"] }); }
      onTrade(ctx, trade) {
        tsType = typeof trade.timestampNs;
        var row = { id: trade.symbol, ts: trade.timestampNs };
        if (trade.symbol === "AAAUSDT") { feedA.push(row); } else { feedB.push(row); }
      }
    }
    lrvx.register(new TestStrat());

    // The merge a tape reader performs: take whichever head is not later
    // than the other. Ties go to feed B.
    function mergeOrder() {
      var out = [];
      var i = 0;
      var j = 0;
      while (i < feedA.length || j < feedB.length) {
        if (i >= feedA.length) { out.push(feedB[j++].id); continue; }
        if (j >= feedB.length) { out.push(feedA[i++].id); continue; }
        if (feedB[j].ts <= feedA[i].ts) { out.push(feedB[j++].id); }
        else { out.push(feedA[i++].id); }
      }
      return out.join(",");
    }
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  auto callbacks = jsStrat.getCallbacks();
  auto symIds = jsStrat.symbolIds();
  ASSERT_EQ(symIds.size(), 2u);

  auto bridge = std::make_unique<BridgeStrategy>(
      1, std::vector<SymbolId>(symIds.begin(), symIds.end()), registry, callbacks);
  jsStrat.injectHandle(static_cast<LrvxStrategyHandle>(bridge.get()));

  // 100 ns apart, both inside one 256 ns double step.
  const int64_t tsA = 1757000000123456789LL;
  const int64_t tsB = tsA + 100;

  LrvxSymbolContext fctx{};
  LrvxTradeData ftrade{};
  ftrade.price_raw = lrvx_price_from_double(100.0);
  ftrade.quantity_raw = lrvx_quantity_from_double(1.0);
  ftrade.is_buy = 1;

  fctx.symbol_id = symIds[0];
  ftrade.symbol = symIds[0];
  ftrade.exchange_ts_ns = tsA;
  callbacks.on_trade(callbacks.user_data, &fctx, &ftrade);

  fctx.symbol_id = symIds[1];
  ftrade.symbol = symIds[1];
  ftrade.exchange_ts_ns = tsB;
  callbacks.on_trade(callbacks.user_data, &fctx, &ftrade);

  auto* ctx = jsStrat.engine().context();
  ASSERT_TRUE(jsStrat.engine().eval(
      "var order = mergeOrder();"
      "var tsAStr = String(feedA[0].ts);"
      "var tsBStr = String(feedB[0].ts);"));

  auto readString = [&](const char* name)
  {
    JSValue v = jsStrat.engine().getGlobalProperty(name);
    const char* s = JS_ToCString(ctx, v);
    std::string out = s != nullptr ? s : "";
    JS_FreeCString(ctx, s);
    JS_FreeValue(ctx, v);
    return out;
  };

  // The field is a BigInt, so neither value is rounded on the way in.
  EXPECT_EQ(readString("tsType"), "bigint");
  EXPECT_EQ(readString("tsAStr"), "1757000000123456789");
  EXPECT_EQ(readString("tsBStr"), "1757000000123456889");

  // AAAUSDT was dispatched first and carries the earlier timestamp, so the
  // merge has to emit it first. With both timestamps collapsed onto the
  // same double the tie rule put BBBUSDT in front.
  EXPECT_EQ(readString("order"), "AAAUSDT,BBBUSDT");
}

// An event object carries BigInt nanosecond fields, and JSON.stringify
// refuses a BigInt. The console shim falls back to the plain string
// conversion instead of printing an empty line, and never leaves the
// refusal pending as an exception for the next statement to trip on.
TEST(JsIntegrationTest, ConsoleLogHandlesBigIntFieldsAndUnprintableValues)
{
  LrvxJsEngine engine;
  registerLrvxBindings(engine.context());
  EXPECT_TRUE(engine.eval("console.log({ timestampNs: 1757000000123456789n, price: 1.5 });"));
  EXPECT_TRUE(engine.eval("console.log(Symbol('x'), 'and text');"));
  // A pending exception left behind by either line would surface here.
  EXPECT_TRUE(engine.eval("var afterLogging = 1 + 1;"));
  JSValue v = engine.getGlobalProperty("afterLogging");
  int32_t n = 0;
  JS_ToInt32(engine.context(), &n, v);
  EXPECT_EQ(n, 2);
  JS_FreeValue(engine.context(), v);
}

// ============================================================
// CompositeBook — cross-exchange composite order book
// ============================================================
//
// Node, Codon, and pybind11 could already feed a CompositeBookMatrix
// (create/destroy/query came first; applySnapshot/applyDelta followed once
// the C ABI grew the two ingestion entry points). QuickJS had the query
// side only -- a matrix built from a script stayed empty forever, since
// nothing could ever write to it. These mirror node/test/test_composite_book.js.

// Mirrors "Bid-only delta does not wipe the ask side" in
// node/test/test_composite_book.js: BOOK-12 was a composite-book delta
// zeroing the side it did not touch. This exercises the fix through the
// QuickJS ingestion path specifically, not just the shared C++ core.
TEST(JsIntegrationTest, CompositeBookDeltaOnOneSideLeavesTheOtherUntouched)
{
  TempJsFile script(R"(
    var book = new CompositeBook();
    book.applySnapshot(
      1, 7,
      [100.0], [1.0],
      [100.05], [2.0],
      0n,
    );
    book.applyDelta(
      1, 7,
      [100.01], [3.0],
      [], [],
      0n,
    );
    var bid = book.bestBid(7);
    var ask = book.bestAsk(7);
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  auto* ctx = jsStrat.engine().context();

  auto priceOf = [&](const char* name)
  {
    JSValue quote = jsStrat.engine().getGlobalProperty(name);
    JSValue priceVal = JS_GetPropertyStr(ctx, quote, "price");
    double price = 0;
    JS_ToFloat64(ctx, &price, priceVal);
    JS_FreeValue(ctx, priceVal);
    JS_FreeValue(ctx, quote);
    return price;
  };

  EXPECT_NEAR(priceOf("bid"), 100.01, 1e-9) << "bid moved to the delta price";
  EXPECT_NEAR(priceOf("ask"), 100.05, 1e-9) << "ask side untouched by a bid-only delta";
}

// Mirrors "Arbitrage across two exchanges" in node/test/test_composite_book.js.
TEST(JsIntegrationTest, CompositeBookDetectsArbitrageAcrossExchanges)
{
  TempJsFile script(R"(
    var book = new CompositeBook();
    book.applySnapshot(1, 3, [101.0], [1.0], [101.5], [1.0], 0n);
    book.applySnapshot(2, 3, [102.0], [1.0], [103.0], [1.0], 0n);
    var arb = book.hasArbitrage(3);
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  auto* ctx = jsStrat.engine().context();

  JSValue arb = jsStrat.engine().getGlobalProperty("arb");
  EXPECT_TRUE(JS_ToBool(ctx, arb)) << "a higher bid on exchange 2 than the ask on exchange 1 is arbitrage";
  JS_FreeValue(ctx, arb);
}

// ============================================================
// symbol.bestBid() / bestAsk() / midPrice() answer null, not 0
// ============================================================
//
// The three strategy-side accessors used to come back through
// lrvx_best_bid_raw and its two siblings, which spend the value 0 as their
// "no quote" answer, and the bindings turned that into the JS number 0. A
// strategy reading an empty book got a price of zero and sized against it.
// They now go through the _opt trio and return null when there is no quote,
// which has to stay distinguishable from a real quote at exactly 0.0 -- a
// price a market walking through zero reaches.
namespace
{

double readGlobalDouble(LrvxJsStrategy& strat, const char* name)
{
  JSValue v = strat.engine().getGlobalProperty(name);
  double out = 0;
  JS_ToFloat64(strat.engine().context(), &out, v);
  JS_FreeValue(strat.engine().context(), v);
  return out;
}

// One book update, applied to the strategy's own context the way the bus
// applies one, so the JS hook reads the book the engine holds.
void pushBook(BridgeStrategy& bridge, SymbolId symbol,
              const std::vector<std::pair<double, double>>& bids,
              const std::vector<std::pair<double, double>>& asks)
{
  std::byte buf[4096];
  std::pmr::monotonic_buffer_resource res(buf, sizeof(buf));
  BookUpdateEvent ev(&res);
  ev.update.type = BookUpdateType::SNAPSHOT;
  ev.update.symbol = symbol;
  for (const auto& [price, qty] : bids)
  {
    ev.update.bids.push_back({Price::fromDouble(price), Quantity::fromDouble(qty)});
  }
  for (const auto& [price, qty] : asks)
  {
    ev.update.asks.push_back({Price::fromDouble(price), Quantity::fromDouble(qty)});
  }
  bridge.onBookUpdate(ev);
}

}  // namespace

TEST(JsIntegrationTest, BestQuoteAccessorsAnswerNullForNoQuoteAndZeroForAPriceOfZero)
{
  TempJsFile script(R"(
    var phase = 0;
    var emptyBidNull = false, emptyAskNull = false, emptyMidNull = false;
    var bidZeroIsNumber = false, bidZeroValue = -1;
    var askNullOnBidOnlyBook = false, midNullOnBidOnlyBook = false;
    var askZeroIsNumber = false, askZeroValue = -1;
    var bidNullOnAskOnlyBook = false, midNullOnAskOnlyBook = false;
    var midZeroIsNumber = false, midZeroValue = -1;
    var bidBelowZero = 0, askAboveZero = 0;

    class TestStrat extends Strategy {
      constructor() { super({ exchange: "T", symbols: ["ZERO"] }); }
      onBookUpdate(ctx, book) {
        phase++;
        var bid = this.bestBid("ZERO");
        var ask = this.bestAsk("ZERO");
        var mid = this.midPrice("ZERO");
        if (phase === 1) {
          emptyBidNull = (bid === null);
          emptyAskNull = (ask === null);
          emptyMidNull = (mid === null);
        } else if (phase === 2) {
          bidZeroIsNumber = (typeof bid === 'number');
          bidZeroValue = (typeof bid === 'number') ? bid : -1;
          askNullOnBidOnlyBook = (ask === null);
          midNullOnBidOnlyBook = (mid === null);
        } else if (phase === 3) {
          askZeroIsNumber = (typeof ask === 'number');
          askZeroValue = (typeof ask === 'number') ? ask : -1;
          bidNullOnAskOnlyBook = (bid === null);
          midNullOnAskOnlyBook = (mid === null);
        } else if (phase === 4) {
          midZeroIsNumber = (typeof mid === 'number');
          midZeroValue = (typeof mid === 'number') ? mid : -1;
          bidBelowZero = bid;
          askAboveZero = ask;
        }
      }
    }
    lrvx.register(new TestStrat());
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  auto callbacks = jsStrat.getCallbacks();
  auto symIds = jsStrat.symbolIds();
  ASSERT_FALSE(symIds.empty());

  auto bridge = std::make_unique<BridgeStrategy>(
      1, std::vector<SymbolId>(symIds.begin(), symIds.end()), registry, callbacks);
  jsStrat.injectHandle(static_cast<LrvxStrategyHandle>(bridge.get()));

  const SymbolId sym = symIds[0];
  // 1: an update carrying no levels at all -- the venue saying the book is
  // gone. Nothing to quote on either side.
  pushBook(*bridge, sym, {}, {});
  // 2: a bid at exactly 0.0 and no ask.
  pushBook(*bridge, sym, {{0.0, 1.0}}, {});
  // 3: an ask at exactly 0.0 and no bid.
  pushBook(*bridge, sym, {}, {{0.0, 1.0}});
  // 4: a two-sided book straddling zero, so the mid is exactly 0.0 while
  // neither quote is. The symbol's tick size is 0.01, so both prices are on
  // an exact tick.
  pushBook(*bridge, sym, {{-0.01, 1.0}}, {{0.01, 1.0}});

  ASSERT_EQ(readGlobalInt32(jsStrat, "phase"), 4) << "the JS hook did not see every update";

  EXPECT_TRUE(readGlobalInt32(jsStrat, "emptyBidNull"))
      << "bestBid() on an empty book is not null -- a strategy reads it as a price of 0";
  EXPECT_TRUE(readGlobalInt32(jsStrat, "emptyAskNull"))
      << "bestAsk() on an empty book is not null";
  EXPECT_TRUE(readGlobalInt32(jsStrat, "emptyMidNull"))
      << "midPrice() on an empty book is not null";

  EXPECT_TRUE(readGlobalInt32(jsStrat, "bidZeroIsNumber"))
      << "a bid at exactly 0.0 comes back as null instead of the number 0";
  EXPECT_DOUBLE_EQ(readGlobalDouble(jsStrat, "bidZeroValue"), 0.0);
  EXPECT_TRUE(readGlobalInt32(jsStrat, "askNullOnBidOnlyBook"))
      << "bestAsk() on a book with no ask is not null";
  EXPECT_TRUE(readGlobalInt32(jsStrat, "midNullOnBidOnlyBook"))
      << "midPrice() on a one-sided book is not null";

  EXPECT_TRUE(readGlobalInt32(jsStrat, "askZeroIsNumber"))
      << "an ask at exactly 0.0 comes back as null instead of the number 0";
  EXPECT_DOUBLE_EQ(readGlobalDouble(jsStrat, "askZeroValue"), 0.0);
  EXPECT_TRUE(readGlobalInt32(jsStrat, "bidNullOnAskOnlyBook"))
      << "bestBid() on a book with no bid is not null";
  EXPECT_TRUE(readGlobalInt32(jsStrat, "midNullOnAskOnlyBook"))
      << "midPrice() on a one-sided book is not null";

  EXPECT_TRUE(readGlobalInt32(jsStrat, "midZeroIsNumber"))
      << "a mid of exactly 0.0 comes back as null instead of the number 0";
  EXPECT_DOUBLE_EQ(readGlobalDouble(jsStrat, "midZeroValue"), 0.0);
  EXPECT_NEAR(readGlobalDouble(jsStrat, "bidBelowZero"), -0.01, 1e-9);
  EXPECT_NEAR(readGlobalDouble(jsStrat, "askAboveZero"), 0.01, 1e-9);
}

// The symbol argument of the context queries is a name, a numeric id
// (ctx.symbolId), or nothing for the primary. Two symbols with different
// books: asked by id, each query answers what the name form answers for that
// symbol, not for the primary.
TEST(JsIntegrationTest, ContextQueriesTakeANumericSymbolIdLikeTheName)
{
  TempJsFile script(R"(
    var updates = 0, compared = 0, mismatches = 0;
    var aaaMidById = -1, bbbMidById = -1, primaryMid = -1;
    var ids = {};
    function cmp(a, b) { compared++; if (a !== b) mismatches++; }
    class TestStrat extends Strategy {
      constructor() { super({ exchange: "T", symbols: ["AAA", "BBB"] }); }
      onBookUpdate(ctx, book) {
        updates++;
        ids[ctx.symbol] = ctx.symbolId;
        var self = this;
        Object.keys(ids).forEach(function (name) {
          var id = ids[name];
          cmp(self.position(id), self.position(name));
          cmp(self.midPrice(id), self.midPrice(name));
          cmp(self.bestBid(id), self.bestBid(name));
          cmp(self.bestAsk(id), self.bestAsk(name));
          cmp(self.lastPrice(id), self.lastPrice(name));
        });
        if (ids.AAA !== undefined) aaaMidById = this.midPrice(ids.AAA);
        if (ids.BBB !== undefined) bbbMidById = this.midPrice(ids.BBB);
        primaryMid = this.midPrice();
      }
    }
    lrvx.register(new TestStrat());
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  auto callbacks = jsStrat.getCallbacks();
  auto symIds = jsStrat.symbolIds();
  ASSERT_EQ(symIds.size(), 2u);

  auto bridge = std::make_unique<BridgeStrategy>(
      1, std::vector<SymbolId>(symIds.begin(), symIds.end()), registry, callbacks);
  jsStrat.injectHandle(static_cast<LrvxStrategyHandle>(bridge.get()));

  pushBook(*bridge, symIds[0], {{99.0, 1.0}}, {{101.0, 1.0}});
  pushBook(*bridge, symIds[1], {{49.0, 1.0}}, {{51.0, 1.0}});

  ASSERT_EQ(readGlobalInt32(jsStrat, "updates"), 2);
  // 5 queries for AAA on the first update, 5 each for AAA and BBB on the second.
  EXPECT_EQ(readGlobalInt32(jsStrat, "compared"), 15);
  EXPECT_EQ(readGlobalInt32(jsStrat, "mismatches"), 0)
      << "a query asked by numeric symbol id answers differently from the name form";
  EXPECT_DOUBLE_EQ(readGlobalDouble(jsStrat, "aaaMidById"), 100.0);
  EXPECT_DOUBLE_EQ(readGlobalDouble(jsStrat, "bbbMidById"), 50.0);
  EXPECT_DOUBLE_EQ(readGlobalDouble(jsStrat, "primaryMid"), 100.0);
}

// The same four books, read through the objects a callback receives rather
// than the accessors: ctx.book on every callback and book.snapshot on
// onBookUpdate. Both used to write 0 for an empty side, the number a bid at
// exactly 0.0 also writes, so a strategy reading ctx.book.bidPrice could not
// tell the two apart. null is "no quote"; a number, 0 included, is a price.
TEST(JsIntegrationTest, ContextBookAndSnapshotAnswerNullForNoQuoteAndZeroForAPriceOfZero)
{
  TempJsFile script(R"(
    var phase = 0;
    var emptyAllNull = false;
    var bidZeroCtxIsNumber = false, bidZeroCtxValue = -1, bidZeroSnapIsNumber = false;
    var askNullBidOnly = false, midNullBidOnly = false, spreadNullBidOnly = false;
    var askZeroCtxIsNumber = false, bidNullAskOnly = false, midNullAskOnly = false;
    var midZeroIsNumber = false, midZeroValue = -1, spreadValue = -1;
    var snapAgreesWithCtx = true;

    class TestStrat extends Strategy {
      constructor() { super({ exchange: "T", symbols: ["ZERO"] }); }
      onBookUpdate(ctx, book) {
        phase++;
        var b = ctx.book, s = book.snapshot;
        snapAgreesWithCtx = snapAgreesWithCtx &&
          (b.bidPrice === s.bidPrice) && (b.askPrice === s.askPrice) &&
          (b.midPrice === s.midPrice) && (b.spread === s.spread);
        if (phase === 1) {
          emptyAllNull = (b.bidPrice === null && b.askPrice === null &&
                          b.midPrice === null && b.spread === null);
        } else if (phase === 2) {
          bidZeroCtxIsNumber = (typeof b.bidPrice === 'number');
          bidZeroCtxValue = (typeof b.bidPrice === 'number') ? b.bidPrice : -1;
          bidZeroSnapIsNumber = (typeof s.bidPrice === 'number');
          askNullBidOnly = (b.askPrice === null);
          midNullBidOnly = (b.midPrice === null);
          spreadNullBidOnly = (b.spread === null);
        } else if (phase === 3) {
          askZeroCtxIsNumber = (typeof b.askPrice === 'number');
          bidNullAskOnly = (b.bidPrice === null);
          midNullAskOnly = (b.midPrice === null);
        } else if (phase === 4) {
          midZeroIsNumber = (typeof b.midPrice === 'number');
          midZeroValue = (typeof b.midPrice === 'number') ? b.midPrice : -1;
          spreadValue = (typeof b.spread === 'number') ? b.spread : -1;
        }
      }
    }
    lrvx.register(new TestStrat());
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  auto callbacks = jsStrat.getCallbacks();
  auto symIds = jsStrat.symbolIds();
  ASSERT_FALSE(symIds.empty());

  auto bridge = std::make_unique<BridgeStrategy>(
      1, std::vector<SymbolId>(symIds.begin(), symIds.end()), registry, callbacks);
  jsStrat.injectHandle(static_cast<LrvxStrategyHandle>(bridge.get()));

  const SymbolId sym = symIds[0];
  pushBook(*bridge, sym, {}, {});
  pushBook(*bridge, sym, {{0.0, 1.0}}, {});
  pushBook(*bridge, sym, {}, {{0.0, 1.0}});
  pushBook(*bridge, sym, {{-0.01, 1.0}}, {{0.01, 1.0}});

  ASSERT_EQ(readGlobalInt32(jsStrat, "phase"), 4) << "the JS hook did not see every update";
  EXPECT_TRUE(readGlobalInt32(jsStrat, "snapAgreesWithCtx"))
      << "book.snapshot and ctx.book disagree on the same update";

  EXPECT_TRUE(readGlobalInt32(jsStrat, "emptyAllNull"))
      << "an empty book does not read as null on every field of ctx.book";

  EXPECT_TRUE(readGlobalInt32(jsStrat, "bidZeroCtxIsNumber"))
      << "a bid at exactly 0.0 reads as null on ctx.book instead of the number 0";
  EXPECT_DOUBLE_EQ(readGlobalDouble(jsStrat, "bidZeroCtxValue"), 0.0);
  EXPECT_TRUE(readGlobalInt32(jsStrat, "bidZeroSnapIsNumber"))
      << "a bid at exactly 0.0 reads as null on book.snapshot";
  EXPECT_TRUE(readGlobalInt32(jsStrat, "askNullBidOnly"));
  EXPECT_TRUE(readGlobalInt32(jsStrat, "midNullBidOnly"))
      << "ctx.book.midPrice on a one-sided book is not null";
  EXPECT_TRUE(readGlobalInt32(jsStrat, "spreadNullBidOnly"))
      << "ctx.book.spread on a one-sided book is not null";

  EXPECT_TRUE(readGlobalInt32(jsStrat, "askZeroCtxIsNumber"))
      << "an ask at exactly 0.0 reads as null on ctx.book";
  EXPECT_TRUE(readGlobalInt32(jsStrat, "bidNullAskOnly"));
  EXPECT_TRUE(readGlobalInt32(jsStrat, "midNullAskOnly"));

  EXPECT_TRUE(readGlobalInt32(jsStrat, "midZeroIsNumber"))
      << "a mid of exactly 0.0 reads as null instead of the number 0";
  EXPECT_DOUBLE_EQ(readGlobalDouble(jsStrat, "midZeroValue"), 0.0);
  EXPECT_NEAR(readGlobalDouble(jsStrat, "spreadValue"), 0.02, 1e-9);
}

// ============================================================
// Bar timestamps — one unit and one type on every path
// ============================================================
//
// A bar's `ts` used to mean two different things inside the same binding.
// `Engine.loadCsv` divided the parsed timestamp down to milliseconds and
// handed it over as a Number, while every aggregator emitted
// `start_time_ns` as a BigInt. A script that read one bar from the CSV and
// one from `lrvx.timeBars` was off by a factor of 1e6 in the best case and
// threw a TypeError the moment it subtracted one from the other -- JS
// refuses to mix BigInt and Number in arithmetic. Milliseconds also drop
// everything below the millisecond, which is the whole point of carrying a
// nanosecond timestamp.
//
// The convention these tests pin: every bar timestamp the QuickJS binding
// produces is a BigInt of nanoseconds, whatever produced the bar.

namespace
{

// A CSV file that lives for the duration of one test, mirroring TempJsFile.
class TempCsvFile
{
 public:
  explicit TempCsvFile(const std::string& content)
  {
    _path = std::filesystem::temp_directory_path() /
            ("lrvx_test_bars_" + std::to_string(counter_++) + ".csv");
    std::ofstream f(_path);
    f << content;
  }
  ~TempCsvFile() { std::filesystem::remove(_path); }
  std::string path() const { return _path.string(); }

 private:
  std::filesystem::path _path;
  static int counter_;
};
int TempCsvFile::counter_ = 0;

// Nanosecond timestamps whose sub-millisecond digits are non-zero and
// which sit far above 2^53, so neither a millisecond truncation nor a
// float64 round-trip can reproduce them.
constexpr const char* kCsvTsNs0 = "1776606960123456789";
constexpr const char* kCsvTsNs1 = "1776607020123456789";

std::string barCsvContent()
{
  return std::string("timestamp,open,high,low,close,volume\n") + kCsvTsNs0 +
         ",100.0,101.0,99.0,100.5,3.0\n" + kCsvTsNs1 + ",100.5,102.0,100.0,101.5,4.0\n";
}

// Prepends the CSV path as a global, so the script bodies below stay
// plain JS instead of C++ string concatenation.
std::string withCsvPath(const std::string& path, const std::string& body)
{
  return "var CSV_PATH = \"" + path + "\";\n" + body;
}

// Reads a global back as a string. A BigInt cannot be read through
// JS_ToFloat64 without losing exactly the digits under test.
std::string globalAsString(LrvxJsStrategy& strat, const char* name)
{
  auto* ctx = strat.engine().context();
  JSValue v = strat.engine().getGlobalProperty(name);
  const char* s = JS_ToCString(ctx, v);
  std::string out = s != nullptr ? s : "";
  JS_FreeCString(ctx, s);
  JS_FreeValue(ctx, v);
  return out;
}

}  // namespace

// Engine.loadCsv must hand the script the CSV timestamp in nanoseconds,
// exactly, as a BigInt -- not a millisecond Number.
TEST(JsBarTimestampUnits, LoadCsvBarTimestampIsBigIntNanoseconds)
{
  TempCsvFile csv(barCsvContent());
  TempJsFile script(withCsvPath(csv.path(), R"(
    var bars = lrvx.loadCsv(CSV_PATH);
    var barCount = bars.length;
    var tsType = typeof bars[0].ts;
    var tsStr = String(bars[0].ts);
    var gapStr = (tsType === "bigint") ? String(bars[1].ts - bars[0].ts) : "";
  )"));

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);

  EXPECT_EQ(globalAsString(jsStrat, "barCount"), "2");
  EXPECT_EQ(globalAsString(jsStrat, "tsType"), "bigint")
      << "a bar timestamp is a BigInt on every path";
  EXPECT_EQ(globalAsString(jsStrat, "tsStr"), kCsvTsNs0)
      << "the CSV timestamp reaches the script in nanoseconds, undivided and unrounded";
  EXPECT_EQ(globalAsString(jsStrat, "gapStr"), "60000000000")
      << "one minute between the two rows, measured in nanoseconds";
}

// Under a comma locale (a host program that called setlocale(LC_ALL, "") for
// a German or French user) std::stod read "101.75" as 101: every price and
// volume lost its fraction. The bars now carry the values in the file.
TEST(JsBarTimestampUnits, LoadCsvReadsFractionsUnderACommaLocale)
{
  TempCsvFile csv(
      "timestamp,open,high,low,close,volume\n"
      "1700000000000,100.5,101.75,99.25,100.75,1.5\n"
      "1700000060000,+100.75, 102.5,1.0025e2,101.25,0.0001\n");
  lrvx::testing::ScopedCommaLocale comma;
  LRVX_REQUIRE_COMMA_LOCALE(comma);
  TempJsFile script(withCsvPath(csv.path(), R"(
    var bars = lrvx.loadCsv(CSV_PATH);
    var row0 = [bars[0].open, bars[0].high, bars[0].low, bars[0].close, bars[0].volume].join(" ");
    var row1 = [bars[1].open, bars[1].high, bars[1].low, bars[1].close, bars[1].volume].join(" ");
  )"));

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);

  EXPECT_EQ(globalAsString(jsStrat, "row0"), "100.5 101.75 99.25 100.75 1.5");
  EXPECT_EQ(globalAsString(jsStrat, "row1"), "100.75 102.5 100.25 101.25 0.0001");
}

// Control: the aggregators already emit BigInt nanoseconds. That is the
// side of the boundary loadCsv has to meet, so it must stay this way.
TEST(JsBarTimestampUnits, AggregatorBarTimestampIsBigIntNanoseconds)
{
  TempJsFile script(R"(
    var ts  = [1000000000, 61000000000, 121000000000, 181000000000];
    var px  = [100.0, 101.0, 102.0, 103.0];
    var qty = [1.0, 1.0, 1.0, 1.0];
    var side = [0, 1, 0, 1];
    // Tick bars: the bar boundary is a trade count, so the interval
    // argument carries no unit of its own and cannot confuse the reading.
    var aggBars = lrvx.tickBars(ts, px, qty, side, 2);
    var aggCount = aggBars.length;
    var aggTsType = aggCount > 0 ? typeof aggBars[0].ts : "";
    var aggTsStr = aggCount > 0 ? String(aggBars[0].ts) : "";
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);

  ASSERT_NE(globalAsString(jsStrat, "aggCount"), "0") << "the tape closes at least one tick bar";
  EXPECT_EQ(globalAsString(jsStrat, "aggTsType"), "bigint");
  EXPECT_EQ(globalAsString(jsStrat, "aggTsStr"), "1000000000")
      << "the aggregator reports the bar start in nanoseconds";
}

// The failure a user actually hits: one bar from the CSV, one from an
// aggregator, and a subtraction between them. Today the operands are a
// Number and a BigInt and the subtraction throws.
TEST(JsBarTimestampUnits, CsvAndAggregatorBarsMixWithoutTypeError)
{
  TempCsvFile csv(barCsvContent());
  TempJsFile script(withCsvPath(csv.path(), R"(
    var csvBars = lrvx.loadCsv(CSV_PATH);
    var aggBars = lrvx.tickBars([1000000000, 61000000000, 121000000000, 181000000000],
                                [100.0, 101.0, 102.0, 103.0],
                                [1.0, 1.0, 1.0, 1.0],
                                [0, 1, 0, 1],
                                2);
    var mixError = "";
    var deltaType = "";
    var deltaStr = "";
    try {
      var delta = csvBars[0].ts - aggBars[0].ts;
      deltaType = typeof delta;
      deltaStr = String(delta);
    } catch (e) {
      mixError = String(e);
    }
  )"));

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);

  EXPECT_EQ(globalAsString(jsStrat, "mixError"), "")
      << "mixing a CSV bar with an aggregator bar must not throw";
  EXPECT_EQ(globalAsString(jsStrat, "deltaType"), "bigint");
  EXPECT_EQ(globalAsString(jsStrat, "deltaStr"), "1776606959123456789")
      << "the difference is exact nanoseconds, not a rounded double";
}

// Control: the live onBar path already delivers BigInt nanoseconds and
// keeps every digit of a timestamp far above 2^53.
TEST(JsBarTimestampUnits, OnBarBarTimestampIsBigIntNanoseconds)
{
  TempJsFile script(R"(
    var barTsType = "";
    var barTsStr = "";
    class TestStrat extends Strategy {
      constructor() { super({ exchange: "Test", symbols: ["BTCUSDT"] }); }
      onBar(ctx, bar) {
        barTsType = typeof bar.startTimeNs;
        barTsStr = String(bar.startTimeNs);
      }
    }
    lrvx.register(new TestStrat());
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  auto callbacks = jsStrat.getCallbacks();
  auto symIds = jsStrat.symbolIds();

  auto bridge = std::make_unique<BridgeStrategy>(
      1, std::vector<SymbolId>(symIds.begin(), symIds.end()), registry, callbacks);
  jsStrat.injectHandle(static_cast<LrvxStrategyHandle>(bridge.get()));

  constexpr int64_t kStartNs = 1776606960123456789LL;
  const uint64_t M1_NS = 60ull * 1'000'000'000ull;

  BarEvent ev{};
  ev.symbol = symIds[0];
  ev.barType = BarType::Time;
  ev.barTypeParam = M1_NS;
  ev.bar.open = Price::fromDouble(100.0);
  ev.bar.high = Price::fromDouble(101.0);
  ev.bar.low = Price::fromDouble(99.0);
  ev.bar.close = Price::fromDouble(100.5);
  ev.bar.startTime = TimePoint{std::chrono::nanoseconds{kStartNs}};
  ev.bar.endTime = TimePoint{std::chrono::nanoseconds{kStartNs + static_cast<int64_t>(M1_NS)}};
  bridge->onBar(ev);

  EXPECT_EQ(globalAsString(jsStrat, "barTsType"), "bigint");
  EXPECT_EQ(globalAsString(jsStrat, "barTsStr"), "1776606960123456789");
}

// Control: the signal-list Engine reads the same `ts` field, so a change of
// unit and type there has to be carried through Engine.run's merged
// timeline, its clock and SignalBuilder. The script never names a unit --
// it timestamps its signals from the bars themselves -- so this stays true
// whichever representation the bar carries, and fails if only half of the
// Engine is converted.
TEST(JsBarTimestampUnits, EngineRunAcceptsSignalsTimestampedFromBars)
{
  TempCsvFile csv(barCsvContent());
  TempJsFile script(withCsvPath(csv.path(), R"(
    var engine = new Engine(10000.0, 0.0004);
    engine.loadCsv(CSV_PATH);
    var barCount = engine.barCount;
    var bars = engine._symbols["__default__"];
    var runError = "";
    var totalTrades = -1;
    var finalCapital = 0;
    try {
      var signals = new SignalBuilder();
      signals.buy(bars[0].ts, 0.01);
      signals.sell(bars[1].ts, 0.01);
      var stats = engine.run(signals);
      totalTrades = stats.totalTrades;
      finalCapital = stats.finalCapital;
    } catch (e) {
      runError = String(e);
    }
  )"));

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);

  EXPECT_EQ(globalAsString(jsStrat, "runError"), "");
  EXPECT_EQ(globalAsString(jsStrat, "barCount"), "2");
  EXPECT_EQ(globalAsString(jsStrat, "totalTrades"), "1")
      << "buy on the first bar, sell on the second -- one closed round trip";
  EXPECT_NE(globalAsString(jsStrat, "finalCapital"), "0");
}

// `lrvx.timeBars(ts, px, qty, sides, intervalNs)` documents its interval in
// nanoseconds, but handed the argument straight to
// lrvx_aggregate_time_bars(..., double interval_seconds), so a script
// following the docs asked for 60'000'000'000 seconds -- about 1900 years --
// and got back an empty array, no error said why. lrvx.heikinBars took the
// same argument through the same C entry point and was off by the same 1e9.
// The other aggregators take a trade count, a volume or a price distance,
// so they carry no unit to slip.
TEST(JsBarAggregatorUnits, TimeBarsIntervalIsNanoseconds)
{
  // One trade every 20 seconds across two full minutes, plus one that
  // opens a third bar. Only a closed bar is reported, so a minute interval
  // leaves exactly two.
  TempJsFile script(R"(
    var ts  = [0, 20000000000, 40000000000, 60000000000, 80000000000, 100000000000, 120000000000];
    var px  = [100.0, 101.0, 102.0, 103.0, 104.0, 105.0, 106.0];
    var qty = [1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0];
    var side = [0, 0, 0, 0, 0, 0, 0];
    var MINUTE_NS = 60000000000;

    var bars = lrvx.timeBars(ts, px, qty, side, MINUTE_NS);
    var barCount = bars.length;
    var firstTs = barCount > 0 ? String(bars[0].ts) : "";
    var secondTs = barCount > 1 ? String(bars[1].ts) : "";
    var firstOpen = barCount > 0 ? bars[0].open : 0;
    var firstClose = barCount > 0 ? bars[0].close : 0;
    var secondOpen = barCount > 1 ? bars[1].open : 0;
    var secondClose = barCount > 1 ? bars[1].close : 0;
    var firstTrades = barCount > 0 ? bars[0].trades : 0;

    // The same interval spelled as a BigInt, the way a script that took it
    // off a bar or an event would have it.
    var bigIntBars = lrvx.timeBars(ts, px, qty, side, 60000000000n);
    var bigIntCount = bigIntBars.length;
    var bigIntFirstTs = bigIntCount > 0 ? String(bigIntBars[0].ts) : "";

    var haBars = lrvx.heikinBars(ts, px, qty, side, MINUTE_NS);
    var haCount = haBars.length;
    var haFirstTs = haCount > 0 ? String(haBars[0].ts) : "";
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);

  EXPECT_EQ(globalAsString(jsStrat, "barCount"), "2")
      << "two closed minute bars; an interval read as seconds closes none";
  EXPECT_EQ(globalAsString(jsStrat, "firstTs"), "0");
  EXPECT_EQ(globalAsString(jsStrat, "secondTs"), "60000000000")
      << "the second bar starts one minute -- one interval -- after the first";
  EXPECT_EQ(globalAsString(jsStrat, "firstTrades"), "3")
      << "three trades fall inside the first minute";
  EXPECT_EQ(globalAsString(jsStrat, "firstOpen"), "100");
  EXPECT_EQ(globalAsString(jsStrat, "firstClose"), "102");
  EXPECT_EQ(globalAsString(jsStrat, "secondOpen"), "103");
  EXPECT_EQ(globalAsString(jsStrat, "secondClose"), "105");

  EXPECT_EQ(globalAsString(jsStrat, "bigIntCount"), "2")
      << "a BigInt interval means the same thing as the Number";
  EXPECT_EQ(globalAsString(jsStrat, "bigIntFirstTs"), "0");

  EXPECT_EQ(globalAsString(jsStrat, "haCount"), "2")
      << "heikinBars buckets on the same nanosecond interval";
  EXPECT_EQ(globalAsString(jsStrat, "haFirstTs"), "0");
}

// ============================================================
// Engine.run — the signal timeline, at nanosecond scale
// ============================================================
//
// EngineRunAcceptsSignalsTimestampedFromBars above proves the scale change
// did not break the Engine, but not that the timeline is right: with two
// bars and two signals, Engine.run's unconditional trailing flush (the
// `while (sigIdx < sorted.length)` after the merged-bar loop) submits
// whatever the main loop failed to reach, and the round trip closes anyway.
// A merged timeline divided down to milliseconds, a clock fed
// milliseconds, or a `<` where the boundary needs `<=` all hid behind it.
//
// The fixture below makes the timeline observable. Five bars, each with a
// different close, and a market order fills at the close of the bar it is
// submitted against -- so the bar a signal lands on is readable straight
// off the PnL, and stats.startTimeNs / endTimeNs report the executor clock
// at the first and last fill, which is the bar timestamp in nanoseconds.

namespace
{

// Five one-minute bars from a nanosecond-precision timestamp far above
// 2^53. The closes rise by 10, 20, 30, 40, so a signal landing one bar
// early or one bar late gives a different PnL in either direction.
constexpr const char* kTimelineTs0 = "1776606960123456789";
constexpr const char* kTimelineTs1 = "1776607020123456789";
constexpr const char* kTimelineTs2 = "1776607080123456789";
constexpr const char* kTimelineTs3 = "1776607140123456789";
constexpr const char* kTimelineTs4 = "1776607200123456789";

std::string timelineCsvContent()
{
  return std::string("timestamp,open,high,low,close,volume\n") +
         kTimelineTs0 + ",100.0,100.0,100.0,100.0,1.0\n" +
         kTimelineTs1 + ",110.0,110.0,110.0,110.0,1.0\n" +
         kTimelineTs2 + ",130.0,130.0,130.0,130.0,1.0\n" +
         kTimelineTs3 + ",160.0,160.0,160.0,160.0,1.0\n" +
         kTimelineTs4 + ",200.0,200.0,200.0,200.0,1.0\n";
}

}  // namespace

// A signal timestamped exactly on a bar is applied on that bar -- the
// `<=` boundary -- and the executor clock it fills under is that bar's
// nanosecond timestamp.
TEST(JsBarTimestampUnits, EngineRunAppliesASignalOnTheBarItIsTimestampedOn)
{
  TempCsvFile csv(timelineCsvContent());
  TempJsFile script(withCsvPath(csv.path(), R"(
    var engine = new Engine(10000.0, 0.0);
    engine.loadCsv(CSV_PATH);
    var bars = engine._symbols["__default__"];
    var signals = new SignalBuilder();
    signals.buy(bars[1].ts, 1.0);
    signals.sell(bars[3].ts, 1.0);
    var stats = engine.run(signals);
    var totalTrades = stats.totalTrades;
    var netPnl = stats.netPnl.toFixed(4);
    var finalCapital = stats.finalCapital.toFixed(4);
    var startTimeNs = String(stats.startTimeNs);
    var endTimeNs = String(stats.endTimeNs);
  )"));

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);

  EXPECT_EQ(globalAsString(jsStrat, "totalTrades"), "1");
  // Bought at bar 1's close of 110, sold at bar 3's close of 160. One bar
  // early would be 100 -> 130 (30); one bar late, 130 -> 200 (70).
  EXPECT_EQ(globalAsString(jsStrat, "netPnl"), "50.0000")
      << "the fill prices are the closes of bars 1 and 3, not of their neighbours";
  EXPECT_EQ(globalAsString(jsStrat, "finalCapital"), "10050.0000");
  EXPECT_EQ(globalAsString(jsStrat, "startTimeNs"), kTimelineTs1)
      << "the executor clock at the first fill is bar 1's nanosecond timestamp";
  EXPECT_EQ(globalAsString(jsStrat, "endTimeNs"), kTimelineTs3)
      << "and at the last fill, bar 3's -- both in nanoseconds, undivided";
}

// The other side of the same boundary: one nanosecond past a bar is not
// that bar. The signal waits for the next one, which a millisecond-scaled
// timeline could never distinguish.
TEST(JsBarTimestampUnits, EngineRunHoldsASignalOneNanosecondPastABarUntilTheNextBar)
{
  TempCsvFile csv(timelineCsvContent());
  TempJsFile script(withCsvPath(csv.path(), R"(
    var engine = new Engine(10000.0, 0.0);
    engine.loadCsv(CSV_PATH);
    var bars = engine._symbols["__default__"];
    var signals = new SignalBuilder();
    signals.buy(bars[1].ts + 1n, 1.0);
    signals.sell(bars[3].ts, 1.0);
    var stats = engine.run(signals);
    var totalTrades = stats.totalTrades;
    var netPnl = stats.netPnl.toFixed(4);
    var startTimeNs = String(stats.startTimeNs);
    var endTimeNs = String(stats.endTimeNs);
  )"));

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);

  EXPECT_EQ(globalAsString(jsStrat, "totalTrades"), "1");
  // The buy slid to bar 2 and filled at 130; the sell still lands on bar 3
  // at 160.
  EXPECT_EQ(globalAsString(jsStrat, "netPnl"), "30.0000");
  EXPECT_EQ(globalAsString(jsStrat, "startTimeNs"), kTimelineTs2)
      << "one nanosecond after bar 1 is not bar 1";
  EXPECT_EQ(globalAsString(jsStrat, "endTimeNs"), kTimelineTs3);
}

// SignalBuilder is the one place a script hands the Engine a timestamp it
// did not get from a bar, so it is the one place a Number can still enter
// the timeline. It normalises whatever it is given to a nanosecond BigInt;
// without that, a Number and a BigInt sit side by side in the same sorted
// list and the comparisons downstream are between mixed types.
TEST(JsBarTimestampUnits, SignalBuilderNormalisesEveryTimestampToNanosecondBigInt)
{
  TempJsFile script(R"(
    var signals = new SignalBuilder();
    signals.buy(2000000000, 1.0);          // a plain Number
    signals.sell(1000000000n, 1.0);        // a BigInt
    signals.limitBuy(1500000000, 99.0, 1.0);
    var sorted = signals.sorted();
    var count = sorted.length;
    var types = sorted.map(function(s) { return typeof s.tsNs; }).join(",");
    var order = sorted.map(function(s) { return String(s.tsNs); }).join(",");
    var sides = sorted.map(function(s) { return String(s.side); }).join(",");
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);

  EXPECT_EQ(globalAsString(jsStrat, "count"), "3");
  EXPECT_EQ(globalAsString(jsStrat, "types"), "bigint,bigint,bigint")
      << "a Number handed to buy/sell/limitBuy becomes a nanosecond BigInt";
  EXPECT_EQ(globalAsString(jsStrat, "order"), "1000000000,1500000000,2000000000");
  EXPECT_EQ(globalAsString(jsStrat, "sides"), "1,0,0")
      << "the BigInt-timestamped sell sorts ahead of both Number-timestamped entries";
}

// loadCsv's column-unit detection: the same instant written in seconds,
// milliseconds, microseconds and nanoseconds must all arrive as the same
// nanosecond BigInt. Every other CSV in this file is already nanoseconds,
// which is the one branch of the ladder that multiplies by nothing.
TEST(JsBarTimestampUnits, LoadCsvScalesSecondsMillisecondsAndMicrosecondsToNanoseconds)
{
  auto csvWith = [](const char* ts)
  {
    return std::string("timestamp,open,high,low,close,volume\n") + ts +
           ",100.0,101.0,99.0,100.5,3.0\n";
  };
  TempCsvFile seconds(csvWith("1776606960"));
  TempCsvFile millis(csvWith("1776606960000"));
  TempCsvFile micros(csvWith("1776606960000000"));
  TempCsvFile nanos(csvWith("1776606960000000000"));

  std::string prologue;
  auto bind = [&prologue](const char* name, const TempCsvFile& file)
  { prologue += "var " + std::string(name) + " = \"" + file.path() + "\";\n"; };
  bind("S", seconds);
  bind("MS", millis);
  bind("US", micros);
  bind("NS", nanos);

  TempJsFile script(prologue + R"(
    function firstTs(path) { return String(lrvx.loadCsv(path)[0].ts); }
    var fromSeconds = firstTs(S);
    var fromMillis = firstTs(MS);
    var fromMicros = firstTs(US);
    var fromNanos = firstTs(NS);
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);

  const std::string expected = "1776606960000000000";
  EXPECT_EQ(globalAsString(jsStrat, "fromSeconds"), expected)
      << "a seconds column is multiplied by 1e9";
  EXPECT_EQ(globalAsString(jsStrat, "fromMillis"), expected)
      << "a milliseconds column is multiplied by 1e6";
  EXPECT_EQ(globalAsString(jsStrat, "fromMicros"), expected)
      << "a microseconds column is multiplied by 1e3";
  EXPECT_EQ(globalAsString(jsStrat, "fromNanos"), expected)
      << "a nanoseconds column is passed through";
}

// tickBars closes on a trade count, not on an interval, so nothing about
// its last argument is a nanosecond and nothing may convert it. Counting
// the bars and the trades inside them is what says the count arrived
// intact -- a converted count truncates to zero and closes a bar per
// trade.
TEST(JsBarAggregatorUnits, TickBarsCloseOnTheTradeCountTheyAreGiven)
{
  TempJsFile script(R"(
    var ts  = [1000000000, 2000000000, 3000000000, 4000000000,
               5000000000, 6000000000, 7000000000];
    var px  = [10.0, 11.0, 12.0, 13.0, 14.0, 15.0, 16.0];
    var qty = [1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0];
    var side = [0, 1, 0, 1, 0, 1, 0];
    var bars = lrvx.tickBars(ts, px, qty, side, 3);
    var count = bars.length;
    var trades = bars.map(function(b) { return String(b.trades); }).join(",");
    var starts = bars.map(function(b) { return String(b.ts); }).join(",");
    var opens = bars.map(function(b) { return String(b.open); }).join(",");
    var closes = bars.map(function(b) { return String(b.close); }).join(",");
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);

  EXPECT_EQ(globalAsString(jsStrat, "count"), "2")
      << "seven trades, three to a bar: two bars close and the seventh opens a third";
  EXPECT_EQ(globalAsString(jsStrat, "trades"), "3,3")
      << "each closed bar holds exactly the requested trade count";
  EXPECT_EQ(globalAsString(jsStrat, "starts"), "1000000000,4000000000");
  EXPECT_EQ(globalAsString(jsStrat, "opens"), "10,13");
  EXPECT_EQ(globalAsString(jsStrat, "closes"), "12,15");
}

// The nanosecond interval crosses the C ABI as a double of seconds, and
// the division does not always round back up: 1'000'000'007 ns / 1e9,
// multiplied out again and truncated, lands on 1'000'000'006. An interval
// one nanosecond short moves every bucket boundary, so trades placed on
// either side of the first boundary end up in different bars. An interval
// of a round minute, which is what every other test here uses, divides
// exactly and can never show this.
TEST(JsBarAggregatorUnits, TimeBarsIntervalSurvivesADivisionThatDoesNotRoundBack)
{
  TempJsFile script(R"(
    var I = 1000000007;
    // One trade before the first boundary, one exactly on it, one on the
    // second. With the interval one nanosecond short, the trade at I - 1
    // moves into the second bucket and the bars come back 1,2 instead of
    // 2,1.
    var ts  = [0, I - 1, I, 2 * I];
    var px  = [10.0, 11.0, 12.0, 13.0];
    var qty = [1.0, 1.0, 1.0, 1.0];
    var side = [0, 0, 0, 0];
    var bars = lrvx.timeBars(ts, px, qty, side, I);
    var count = bars.length;
    var starts = bars.map(function(b) { return String(b.ts); }).join(",");
    var trades = bars.map(function(b) { return String(b.trades); }).join(",");
    var closes = bars.map(function(b) { return String(b.close); }).join(",");
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);

  EXPECT_EQ(globalAsString(jsStrat, "count"), "2");
  EXPECT_EQ(globalAsString(jsStrat, "starts"), "0,1000000007")
      << "the second bucket opens at exactly one interval, not one nanosecond early";
  EXPECT_EQ(globalAsString(jsStrat, "trades"), "2,1")
      << "the trade at I - 1 belongs to the first bucket";
  EXPECT_EQ(globalAsString(jsStrat, "closes"), "11,12");
}

// A C function that refuses its bar size returns 0 bars and records why. The
// wrapper used to drop the reason, so a script got the same empty array that
// an empty tape gives.
TEST(JsBarAggregatorUnits, RefusedBarSizeThrowsARangeError)
{
  TempJsFile script(R"(
    var ts  = [1000000000, 2000000000, 3000000000, 4000000000];
    var px  = [100.0, 101.0, 102.0, 103.0];
    var qty = [1.0, 1.0, 1.0, 1.0];
    var side = [0, 0, 0, 0];

    function refusal(aggregate, size) {
      try {
        return "no error, " + aggregate(ts, px, qty, side, size).length + " bars";
      } catch (e) {
        return (e instanceof RangeError ? "RangeError: " : "other error: ") + e.message;
      }
    }

    var renkoZero = refusal(lrvx.renkoBars, 0);
    // Straight after a refusal: the recorded error must not leak into a valid call.
    var renkoAfter = refusal(lrvx.renkoBars, 1);
    var renkoNegative = refusal(lrvx.renkoBars, -10);
    var renkoTiny = refusal(lrvx.renkoBars, 4e-9);
    var tickZero = refusal(lrvx.tickBars, 0);
    var tickAfter = refusal(lrvx.tickBars, 2);
    var volumeZero = refusal(lrvx.volumeBars, 0);
    var rangeZero = refusal(lrvx.rangeBars, 0);
    var heikinZero = refusal(lrvx.heikinBars, 0);
    var emptyTape = lrvx.renkoBars([], [], [], [], 1).length;
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);

  auto expectRefusal = [&](const char* name, const std::string& argument, const std::string& value)
  {
    const std::string got = globalAsString(jsStrat, name);
    EXPECT_EQ(got.rfind("RangeError: ", 0), 0u) << name << ": " << got;
    EXPECT_NE(got.find(argument), std::string::npos) << name << ": " << got;
    EXPECT_NE(got.find(value), std::string::npos) << name << ": " << got;
  };
  expectRefusal("renkoZero", "brick_size", "0");
  expectRefusal("renkoNegative", "brick_size", "-10");
  expectRefusal("renkoTiny", "brick_size", "4e-09");
  expectRefusal("tickZero", "tick_count", "0");
  expectRefusal("volumeZero", "volume_threshold", "0");
  expectRefusal("rangeZero", "range_size", "0");
  expectRefusal("heikinZero", "interval", "0");

  EXPECT_EQ(globalAsString(jsStrat, "renkoAfter"), "no error, 3 bars");
  EXPECT_EQ(globalAsString(jsStrat, "tickAfter"), "no error, 1 bars")
      << "the second bar is still open when the tape ends";
  EXPECT_EQ(globalAsString(jsStrat, "emptyTape"), "0");
}

// ============================================================
// The shipped example, checked on its numbers
// ============================================================
//
// CI runs every quickjs/examples/*.js through lrvx_js_runner and looks at
// the exit code. An example that scales a bar timestamp the old way still
// exits 0 -- it just backtests against the wrong clock, silently, which is
// precisely the mistake a reader copies out of an example. This runs the
// example's own source and reads the numbers it arrived at.
TEST(JsBarTimestampUnits, BacktestSmaExampleComputesItsPublishedNumbers)
{
  const std::filesystem::path repoRoot{LRVX_REPO_ROOT};
  const std::filesystem::path examplePath = repoRoot / "quickjs" / "examples" / "backtest_sma.js";
  ASSERT_TRUE(std::filesystem::exists(examplePath)) << examplePath;

  std::ifstream in(examplePath);
  std::stringstream body;
  body << in.rdbuf();

  // The example prints its report with console.log; silence it for the
  // duration and read the globals it leaves behind instead.
  TempJsFile script("var __log = console.log; console.log = function() {};\n" + body.str() +
                    R"(
    console.log = __log;
    var exBars = String(n);
    var exSignals = String(signals.length);
    var exTrades = String(stats.totalTrades);
    var exNetPnl = stats.netPnl.toFixed(4);
    var exFinalCapital = stats.finalCapital.toFixed(2);
    var exStartTimeNs = String(stats.startTimeNs);
    var exEndTimeNs = String(stats.endTimeNs);
    var exFirstBarTs = String(bars[0].ts);
  )");

  // The example resolves its CSV relative to the repo root.
  struct CwdGuard
  {
    std::filesystem::path previous;
    explicit CwdGuard(const std::filesystem::path& next) : previous(std::filesystem::current_path())
    {
      std::filesystem::current_path(next);
    }
    ~CwdGuard() { std::filesystem::current_path(previous); }
  } cwd{repoRoot};

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);

  EXPECT_EQ(globalAsString(jsStrat, "exBars"), "3000");
  EXPECT_EQ(globalAsString(jsStrat, "exFirstBarTs"), "1776606960000000000")
      << "the example reads the CSV's millisecond column as nanoseconds";
  EXPECT_EQ(globalAsString(jsStrat, "exSignals"), "117");
  EXPECT_EQ(globalAsString(jsStrat, "exTrades"), "116")
      << "a rescaled signal timestamp submits every signal against the first bar instead";
  EXPECT_EQ(globalAsString(jsStrat, "exNetPnl"), "-95.4962");
  EXPECT_EQ(globalAsString(jsStrat, "exFinalCapital"), "9904.50");
  EXPECT_EQ(globalAsString(jsStrat, "exStartTimeNs"), "1776608700000000000")
      << "the first fill happens on the bar the first crossover names, in nanoseconds";
  EXPECT_EQ(globalAsString(jsStrat, "exEndTimeNs"), "1776786540000000000");
}

// ============================================================
// Integration tests — the executor bar path
// ============================================================

// The QuickJS projection of the bar path -- onBarOhlc, the bar-callback
// window, reset, and closeReason on an aggregated bar -- was registered and
// declared but never executed by a test: the whole surface could be rewired
// or stubbed and every QuickJS case stayed green.
//
// The control is the C++ executor driven over the same tape in this same
// process, so the numbers asserted against the script are the engine's own
// answers rather than literals copied from another file. tests/
// test_capi_executor_bar_ohlc.cpp pins that control against
// BacktestRunner::runBars.
TEST(JsIntegrationTest, SimulatedExecutorDrivesTheBarPath)
{
  constexpr int64_t kMinuteNs = 60'000'000'000LL;
  constexpr SymbolId kSym = 1;

  struct Row
  {
    double open, high, low, close;
  };
  // Bar 1 opens at 106, a price bar 0 never shows, and runs its high to 109.5
  // over the resting sell at 109.
  const std::vector<Row> tape = {
      {100.0, 110.0, 90.0, 105.0}, {106.0, 109.5, 104.0, 107.0}, {103.0, 104.0, 102.0, 103.5}};
  // Flat bar to arm the bracket, then a bar straddling both of its children.
  const std::vector<Row> bracketTape = {{100.0, 100.0, 100.0, 100.0},
                                        {100.0, 108.0, 92.0, 100.0}};

  // ── the control, in C++ ──────────────────────────────────────────────
  SimulatedClock clock;
  SimulatedExecutor control(clock);
  {
    bool sent = false;
    for (size_t i = 0; i < tape.size(); ++i)
    {
      clock.advanceTo(UnixNanos::fromRaw(static_cast<int64_t>(i + 1) * kMinuteNs));
      control.onBar(kSym, Price::fromDouble(tape[i].open), Price::fromDouble(tape[i].high),
                    Price::fromDouble(tape[i].low), Price::fromDouble(tape[i].close));
      SimulatedExecutor::BarCallbackScope window(control);
      if (!sent)
      {
        sent = true;
        Order buy{};
        buy.id = 1;
        buy.symbol = kSym;
        buy.side = Side::BUY;
        buy.type = OrderType::MARKET;
        buy.quantity = Quantity::fromDouble(1.0);
        control.submitOrder(buy);

        Order sell{};
        sell.id = 2;
        sell.symbol = kSym;
        sell.side = Side::SELL;
        sell.type = OrderType::LIMIT;
        sell.price = Price::fromDouble(109.0);
        sell.quantity = Quantity::fromDouble(1.0);
        control.submitOrder(sell);
      }
    }
  }
  ASSERT_EQ(control.fills().size(), 2u);
  const double controlBuy = control.fills()[0].price.toDouble();
  const double controlSell = control.fills()[1].price.toDouble();
  const double controlPnl = controlSell - controlBuy;

  SimulatedClock bracketClock;
  SimulatedExecutor bracketControl(bracketClock);
  {
    bool sent = false;
    for (size_t i = 0; i < bracketTape.size(); ++i)
    {
      bracketClock.advanceTo(UnixNanos::fromRaw(static_cast<int64_t>(i + 1) * kMinuteNs));
      bracketControl.onBar(kSym, Price::fromDouble(bracketTape[i].open),
                           Price::fromDouble(bracketTape[i].high),
                           Price::fromDouble(bracketTape[i].low),
                           Price::fromDouble(bracketTape[i].close));
      SimulatedExecutor::BarCallbackScope window(bracketControl);
      if (!sent)
      {
        sent = true;
        BracketOrder b{};
        b.bracketId = 7;
        b.symbol = kSym;
        b.entry.side = Side::BUY;
        b.entry.type = OrderType::MARKET;
        b.entry.quantity = Quantity::fromDouble(1.0);
        b.takeProfit.side = Side::SELL;
        b.takeProfit.type = OrderType::LIMIT;
        b.takeProfit.price = Price::fromDouble(106.0);
        b.takeProfit.quantity = Quantity::fromDouble(1.0);
        b.stop.side = Side::SELL;
        b.stop.type = OrderType::STOP_MARKET;
        b.stop.triggerPrice = Price::fromDouble(94.0);
        b.stop.quantity = Quantity::fromDouble(1.0);
        bracketControl.submitBracket(b);
      }
    }
  }
  const auto controlState = bracketControl.bracketStatus(7).state;
  ASSERT_EQ(controlState, BracketState::STOP_FILLED)
      << "the control walked the high before the low";

  // ── the same drive, in JS ────────────────────────────────────────────
  TempJsFile script(R"(
    var MIN = 60000000000;
    var TAPE = [[100,110,90,105],[106,109.5,104,107],[103,104,102,103.5]];
    var BRACKET_TAPE = [[100,100,100,100],[100,108,92,100]];

    function driveOn(ex, useWindow) {
      var sent = false;
      for (var i = 0; i < TAPE.length; i++) {
        var b = TAPE[i];
        ex.advanceClock((i + 1) * MIN);
        ex.onBarOhlc(1, b[0], b[1], b[2], b[3]);
        if (useWindow) { ex.beginBarCallbackWindow(); }
        if (!sent) {
          sent = true;
          ex.submitOrder(1, "buy", 0.0, 1.0, 0, 1);     // 0 = market
          ex.submitOrder(2, "sell", 109.0, 1.0, 1, 1);  // 1 = limit
        }
        if (useWindow) { ex.endBarCallbackWindow(); }
      }
    }

    function pnlOf(ex) {
      var r = new BacktestResult(100000.0, 0.0);
      r.ingestExecutor(ex);
      var s = r.stats();
      r.destroy();
      return s.netPnl;
    }

    var held = new SimulatedExecutor();
    driveOn(held, true);
    var heldFills = held.fillCount;
    var heldPnl = pnlOf(held);

    // The same tape with no window open: nothing is held, so the market buy
    // matches inside the bar it was submitted from, at that bar's close.
    var loose = new SimulatedExecutor();
    driveOn(loose, false);
    var loosePnl = pnlOf(loose);

    // reset() drops the run, keeps the configuration: a repeat is the run,
    // not the sum of both.
    held.reset();
    var fillsAfterReset = held.fillCount;
    driveOn(held, true);
    var repeatFills = held.fillCount;
    var repeatPnl = pnlOf(held);

    var bracketEx = new SimulatedExecutor();
    var armed = false;
    for (var i = 0; i < BRACKET_TAPE.length; i++) {
      var b = BRACKET_TAPE[i];
      bracketEx.advanceClock((i + 1) * MIN);
      bracketEx.onBarOhlc(1, b[0], b[1], b[2], b[3]);
      bracketEx.beginBarCallbackWindow();
      if (!armed) {
        armed = true;
        bracketEx.submitBracket({
          bracketId: 7, symbol: 1,
          entrySide: "buy", entryType: "market", entryPrice: 0.0, quantity: 1.0,
          tpSide: "sell", tpType: "limit", tpPrice: 106.0,
          stopSide: "sell", stopType: "stop_market", stopTriggerPrice: 94.0,
        });
      }
      bracketEx.endBarCallbackWindow();
    }
    var bracketState = bracketEx.bracketState(7);
    var bracketFills = bracketEx.fillCount;

    var bars = lrvx.timeBars([0, 30000000000, 61000000000, 91000000000, 121000000000],
                             [100, 101, 102, 103, 104], [1, 1, 1, 1, 1], [1, 1, 1, 1, 1], 60);
    var barCount = bars.length;
    var hasCloseReason = barCount > 0 && ("closeReason" in bars[0]);
    var allThreshold = hasCloseReason && bars.every(function (b) { return b.closeReason === 0; });

    held.destroy();
    loose.destroy();
    bracketEx.destroy();
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  auto* ctx = jsStrat.engine().context();

  auto num = [&](const char* name)
  {
    JSValue v = jsStrat.engine().getGlobalProperty(name);
    double d = 0;
    JS_ToFloat64(ctx, &d, v);
    JS_FreeValue(ctx, v);
    return d;
  };
  auto flag = [&](const char* name)
  {
    JSValue v = jsStrat.engine().getGlobalProperty(name);
    const bool b = JS_ToBool(ctx, v) == 1;
    JS_FreeValue(ctx, v);
    return b;
  };
  auto str = [&](const char* name)
  {
    JSValue v = jsStrat.engine().getGlobalProperty(name);
    const char* s = JS_ToCString(ctx, v);
    std::string out = s ? s : "";
    if (s)
    {
      JS_FreeCString(ctx, s);
    }
    JS_FreeValue(ctx, v);
    return out;
  };

  EXPECT_EQ(num("heldFills"), 2.0) << "the hand-driven JS run did not fill twice";
  EXPECT_NEAR(num("heldPnl"), controlPnl, 1e-9)
      << "the JS bar path realised " << num("heldPnl") << " where the C++ control, on the "
      << "same tape, realised " << controlPnl << " (buy " << controlBuy << ", sell "
      << controlSell << ")";
  EXPECT_NEAR(num("loosePnl"), controlSell - tape[0].close, 1e-9)
      << "with no window open the buy has to match at the close of the bar it was "
         "submitted from";
  EXPECT_NE(num("loosePnl"), num("heldPnl"))
      << "beginBarCallbackWindow changed nothing: the order was never held";

  EXPECT_EQ(num("fillsAfterReset"), 0.0) << "reset left the previous run's fills behind";
  EXPECT_EQ(num("repeatFills"), 2.0);
  EXPECT_NEAR(num("repeatPnl"), controlPnl, 1e-9) << "the repeat run did not repeat";

  EXPECT_EQ(str("bracketState"), "stop_filled")
      << "the walk reached the high (108) before the low (92), so the take-profit filled "
         "instead of the stop";
  EXPECT_EQ(num("bracketFills"), 2.0);

  EXPECT_GE(num("barCount"), 1.0);
  EXPECT_TRUE(flag("hasCloseReason"))
      << "an aggregated bar reaches JS with no closeReason; the Python and Node "
         "aggregator bindings both carry it";
  EXPECT_TRUE(flag("allThreshold"))
      << "an aggregated bar reports a close reason the aggregator never set";
}

// ============================================================
// C ABI version handshake
// ============================================================

// lrvx_capi.h asks every caller to "compare LRVX_CAPI_ABI_VERSION against
// lrvx_capi_abi_version() once at startup and refuse the mismatch". The
// embedded engine registers its bindings once, at registerLrvxBindings,
// which is where that comparison belongs; what a script can observe is
// the pair of numbers it compared. The refusal itself is pinned in
// tests/test_capi_abi_check.cpp, which can force a wrong number.
TEST(JsEngineTest, AbiVersionPairIsExposedAndAgrees)
{
  LrvxJsEngine engine;
  registerLrvxBindings(engine.context());

  JSValue compiled = engine.getGlobalProperty("__LRVX_CAPI_ABI_VERSION");
  EXPECT_TRUE(JS_IsNumber(compiled))
      << "the version the binding was compiled against is not exposed";
  JS_FreeValue(engine.context(), compiled);

  JSValue fn = engine.getGlobalProperty("__lrvx_capi_abi_version");
  EXPECT_TRUE(JS_IsFunction(engine.context(), fn))
      << "the version the library reports is not exposed";
  JS_FreeValue(engine.context(), fn);

  ASSERT_TRUE(engine.eval(R"(
    if (typeof __LRVX_CAPI_ABI_VERSION !== 'number') {
      throw new Error('__LRVX_CAPI_ABI_VERSION missing');
    }
    if (typeof __lrvx_capi_abi_version !== 'function') {
      throw new Error('__lrvx_capi_abi_version missing');
    }
    if (__lrvx_capi_abi_version() !== __LRVX_CAPI_ABI_VERSION) {
      throw new Error('ABI skew: compiled against ' + __LRVX_CAPI_ABI_VERSION +
                      ', library reports ' + __lrvx_capi_abi_version());
    }
  )")) << engine.getErrorMessage();
}

// An engine that loaded the wrong library gets no surface at all: the
// refusal is the registration not happening, not a flag a script could
// read past. Pinning the returned false alone would leave a binding free
// to compute the refusal and register everything anyway.
TEST(JsEngineTest, AbiMismatchRegistersNothing)
{
  ReportedAbiVersion reported(LRVX_CAPI_ABI_VERSION + 7);

  LrvxJsEngine engine;
  JSContext* ctx = engine.context();
  EXPECT_FALSE(registerLrvxBindings(ctx)) << "registration accepted a skewed library";

  for (const char* name : {"__lrvx_emit_market_buy", "__lrvx_capi_abi_version", "console"})
  {
    JSValue value = engine.getGlobalProperty(name);
    EXPECT_TRUE(JS_IsUndefined(value)) << name << " was registered despite the refusal";
    JS_FreeValue(ctx, value);
  }

  JSValue pending = JS_GetException(ctx);
  EXPECT_FALSE(JS_IsNull(pending)) << "the refusal left no exception for the host";
  const char* text = JS_ToCString(ctx, pending);
  const std::string message = text != nullptr ? text : "";
  if (text != nullptr)
  {
    JS_FreeCString(ctx, text);
  }
  JS_FreeValue(ctx, pending);

  EXPECT_NE(message.find("built against version " + std::to_string(LRVX_CAPI_ABI_VERSION)),
            std::string::npos)
      << message;
  EXPECT_NE(message.find("reports version " + std::to_string(LRVX_CAPI_ABI_VERSION + 7)),
            std::string::npos)
      << message;
}

// The matched case still has to come up, or the test above would pass on
// a binding that refuses everything.
TEST(JsEngineTest, MatchedAbiRegistersTheSurface)
{
  LrvxJsEngine engine;
  EXPECT_TRUE(registerLrvxBindings(engine.context()));

  JSValue fn = engine.getGlobalProperty("__lrvx_emit_market_buy");
  EXPECT_TRUE(JS_IsFunction(engine.context(), fn));
  JS_FreeValue(engine.context(), fn);
}

// The QuickJS executor takes a touch-only frame: the touch it carries is
// what a market order matches against, and a null side has nothing to
// match.
TEST(JsIntegrationTest, SimulatedExecutorTakesTopOfBook)
{
  TempJsFile script(R"(
    var ex = new SimulatedExecutor();
    ex.onTopOfBook(1, { price: 99.5, qty: 5.0 }, { price: 100.5, qty: 2.0 });
    ex.submitOrder(1, "buy", 0.0, 1.0, 0, 1);
    var fillsAfterTop = ex.fillCount;
    ex.onTopOfBook(1, null, { price: 100.5, qty: 2.0 });
    ex.submitOrder(2, "sell", 0.0, 1.0, 0, 1);
    var fillsAfterNullBid = ex.fillCount;
    var badSideThrew = false;
    try { ex.onTopOfBook(1, 99.5, null); } catch (e) { badSideThrew = e instanceof TypeError; }
    ex.destroy();
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  auto* ctx = jsStrat.engine().context();

  auto num = [&](const char* name)
  {
    JSValue v = jsStrat.engine().getGlobalProperty(name);
    double d = 0;
    JS_ToFloat64(ctx, &d, v);
    JS_FreeValue(ctx, v);
    return d;
  };

  EXPECT_EQ(num("fillsAfterTop"), 1.0) << "a market buy matches the fed ask touch";
  EXPECT_EQ(num("fillsAfterNullBid"), 1.0)
      << "no bid side, nothing for a market sell to match";
  EXPECT_EQ(num("badSideThrew"), 1.0)
      << "a bare number where a side object belongs must throw";
}

namespace
{
const char* const kTouchStrategyScript = R"(
    var touchCount = 0;
    var touchSymbol = "";
    var touchBid = 0;
    var touchAsk = 0;
    class TouchStrat extends Strategy {
      constructor() { super({ exchange: "Test", symbols: ["BTCUSDT"] }); }
      onTouch(ctx, book) {
        touchCount++;
        touchSymbol = book.symbol;
        touchBid = book.snapshot.bidPrice;
        touchAsk = book.snapshot.askPrice === null ? -1 : book.snapshot.askPrice;
      }
    }
    lrvx.register(new TouchStrat());
  )";

LrvxBookData touchFrame(uint32_t sym, double bid)
{
  LrvxBookData fbook{};
  fbook.symbol = sym;
  fbook.snapshot.has_bid = 1;
  fbook.snapshot.bid_price_raw = lrvx_price_from_double(bid);
  return fbook;
}
}  // namespace

TEST(JsIntegrationTest, OnTouchReceivesTheTouch)
{
  TempJsFile script(kTouchStrategyScript);
  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  auto callbacks = jsStrat.getCallbacks();
  auto symIds = jsStrat.symbolIds();
  ASSERT_NE(callbacks.on_touch, nullptr);

  LrvxSymbolContext fctx{};
  fctx.symbol_id = symIds[0];
  LrvxBookData fbook = touchFrame(symIds[0], 100.02);
  callbacks.on_touch(callbacks.user_data, &fctx, &fbook);

  auto* ctx = jsStrat.engine().context();
  EXPECT_EQ(readGlobalInt32(jsStrat, "touchCount"), 1);
  JSValue sym = jsStrat.engine().getGlobalProperty("touchSymbol");
  const char* symStr = JS_ToCString(ctx, sym);
  EXPECT_STREQ(symStr, "BTCUSDT");
  JS_FreeCString(ctx, symStr);
  JS_FreeValue(ctx, sym);
  JSValue bid = jsStrat.engine().getGlobalProperty("touchBid");
  double bidVal = 0;
  JS_ToFloat64(ctx, &bidVal, bid);
  EXPECT_NEAR(bidVal, 100.02, 1e-9);
  JS_FreeValue(ctx, bid);
  EXPECT_EQ(readGlobalInt32(jsStrat, "touchAsk"), -1) << "an empty ask side is null";
}

// updateType is the record byte (0 snapshot, 1 delta, 2 top); the prelude
// maps it to the C writer's byte, and a bad or contradicting one throws.
TEST(JsIntegrationTest, DataWriterWritesEachUpdateType)
{
  const auto dir = std::filesystem::temp_directory_path() / "lrvx_test_qjs_write_book";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  const std::string script = "var tapeDir = '" + dir.string() + "';" + R"(
    var badType = false;
    var contradiction = false;
    (function () {
      var w = new DataWriter(tapeDir, 4, 0);
      var lv = function (p) { return BigInt64Array.from([BigInt(p) * 100000000n, 100000000n]); };
      w.writeBook(1n, 1n, 0n, 7, true, lv(99), lv(101));
      w.writeBook(2n, 2n, 1n, 7, false, lv(100), lv(101), 2);
      w.writeBook(3n, 3n, 2n, 7, false, lv(98), lv(102), 1);
      try { w.writeBook(4n, 4n, 3n, 7, false, lv(98), lv(102), 3); } catch (e) { badType = e instanceof RangeError; }
      try { w.writeBook(4n, 4n, 3n, 7, true, lv(98), lv(102), 2); } catch (e) { contradiction = e instanceof RangeError; }
      w.close();
      w.destroy();
    })();
    class S extends Strategy {
      constructor() { super({ exchange: "Test", symbols: ["BTCUSDT"] }); }
    }
    lrvx.register(new S());
  )";
  TempJsFile file(script);
  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(file.path(), registry);
  EXPECT_EQ(readGlobalInt32(jsStrat, "badType"), 1);
  EXPECT_EQ(readGlobalInt32(jsStrat, "contradiction"), 1);

  LrvxDataReaderHandle r = lrvx_data_reader_create(dir.string().c_str());
  ASSERT_NE(r, nullptr);
  uint64_t total_levels = 0;
  const uint64_t n = lrvx_data_reader_count_book_updates(r, &total_levels);
  std::vector<LrvxBookUpdateHeader> headers(n);
  std::vector<LrvxLevel> levels(total_levels);
  lrvx_data_reader_read_book_updates(r, headers.data(), n, levels.data(), total_levels);
  lrvx_data_reader_destroy(r);
  std::vector<int> types;
  for (const auto& h : headers)
  {
    types.push_back(h.event_type);
  }
  EXPECT_EQ(types, (std::vector<int>{0, 2, 1}));
  std::filesystem::remove_all(dir);
}

// A trade id is an unsigned 64-bit number. A JS Number is exact up to 2^53
// only, so the readers return a bigint, which must not turn negative at 2^63.
TEST(JsIntegrationTest, TradeIdsComeBackExact)
{
  const auto dir = std::filesystem::temp_directory_path() / "lrvx_test_qjs_trade_ids";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir / "tape");
  std::filesystem::create_directories(dir / "copy");
  const std::string script = "var root = '" + dir.string() + "';" + R"(
    var IDS = [1n, 2n ** 53n + 1n, 2n ** 63n, 2n ** 64n - 1n];
    function write(name, ids) {
      var w = new DataWriter(root + '/' + name, 4, 0);
      ids.forEach(function (id, i) { w.writeTrade(BigInt(i + 1), BigInt(i + 1), 100, 1, id, 1, true); });
      w.close();
      w.destroy();
    }
    function ids(trades) { return trades.map(function (t) { return t.tradeId; }); }
    function same(got) { return got.length === 4 && got.every(function (id, i) { return id === IDS[i]; }); }
    write('tape', IDS);
    var r = new DataReader(root + '/tape');
    var read = ids(r.readTrades());
    var readOk = same(read);
    var fromOk = same(ids(r.readTradesFrom(1n)));
    r.destroy();
    write('copy', read);
    var c = new DataReader(root + '/copy');
    var copyOk = same(ids(c.readTrades()));
    c.destroy();

    var refused = 0;
    var w = new DataWriter(root + '/copy', 4, 0);
    [-1, -1n, 1.5, 2 ** 53 + 2, 2n ** 64n].forEach(function (id) {
      try { w.writeTrade(9n, 9n, 100, 1, id, 1, true); }
      catch (e) { if (e instanceof TypeError && e.message.indexOf('writeTrade: tradeId') === 0) refused++; }
    });
    var numberOk = w.writeTrade(9n, 9n, 100, 1, 7, 1, true) && w.writeTrade(10n, 10n, 100, 1, undefined, 1, true);
    w.close();
    w.destroy();

    class S extends Strategy {
      constructor() { super({ exchange: "Test", symbols: ["BTCUSDT"] }); }
    }
    lrvx.register(new S());
  )";
  TempJsFile file(script);
  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(file.path(), registry);
  EXPECT_EQ(readGlobalInt32(jsStrat, "readOk"), 1);
  EXPECT_EQ(readGlobalInt32(jsStrat, "fromOk"), 1);
  EXPECT_EQ(readGlobalInt32(jsStrat, "copyOk"), 1);
  EXPECT_EQ(readGlobalInt32(jsStrat, "refused"), 5);
  EXPECT_EQ(readGlobalInt32(jsStrat, "numberOk"), 1);
  std::filesystem::remove_all(dir);
}

TEST(JsExecutorThreadingTest, ExecutorForwardsTouch)
{
  TempJsFile script(kTouchStrategyScript);
  SymbolRegistry registry;
  LrvxJsExecutor executor(script.path(), registry);
  auto symIds = executor.symbolIds();
  ASSERT_FALSE(symIds.empty());
  auto callbacks = executor.getCallbacks();
  ASSERT_NE(callbacks.on_touch, nullptr);

  LrvxSymbolContext fctx{};
  fctx.symbol_id = symIds[0];
  for (int i = 0; i < 3; ++i)
  {
    LrvxBookData fbook = touchFrame(symIds[0], 100.0 + i);
    callbacks.on_touch(callbacks.user_data, &fctx, &fbook);
  }
  executor.waitIdle();
  EXPECT_EQ(executor.getGlobalInt32("touchCount"), 3);
}

TEST(JsIntegrationTest, NoOnTouchMeansNoTouchSlot)
{
  TempJsFile script(R"(
    class Plain extends Strategy {
      constructor() { super({ exchange: "Test", symbols: ["BTCUSDT"] }); }
      onTrade(ctx, trade) {}
    }
    lrvx.register(new Plain());
  )");
  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  EXPECT_EQ(jsStrat.getCallbacks().on_touch, nullptr)
      << "a strategy without onTouch pays nothing for a touch move";

  LrvxJsExecutor executor(script.path(), registry);
  EXPECT_EQ(executor.getCallbacks().on_touch, nullptr);
}

// ============================================================
// Streaming indicator classes (quickjs/lrvx/indicators.js)
//
// Every class named in registry.def must be defined, must equal the C++
// streaming class bit for bit at every step (a JS null standing for the
// class's NaN), must hold a C handle released by destroy() or by the
// finalizer, and must cost the same per update whatever its history.
// ============================================================

namespace
{

using lrvx::test_streaming::bits;
using lrvx::test_streaming::kCases;
using lrvx::test_streaming::kRegistry;
using lrvx::test_streaming::Step;

std::string jsNumber(double v)
{
  if (std::isnan(v))
  {
    return "NaN";
  }
  char buf[40];
  std::snprintf(buf, sizeof buf, "%.17g", v);
  return buf;
}

std::string jsArray(const std::vector<Step>& steps, double Step::*field)
{
  std::string out = "[";
  for (size_t i = 0; i < steps.size(); ++i)
  {
    out += (i ? "," : "") + jsNumber(steps[i].*field);
  }
  return out + "]";
}

// The JS side of the parity check. runCase(cls) feeds the series twice, with
// a reset in between, and returns one flat array: per step the value update()
// returned, then each output getter, then ready (1/0), then count.
std::string jsParityDriver(const std::vector<Step>& steps)
{
  std::string js = "var S = {o:" + jsArray(steps, &Step::open) +
                   ",h:" + jsArray(steps, &Step::high) + ",l:" + jsArray(steps, &Step::low) +
                   ",c:" + jsArray(steps, &Step::close) + ",x:" + jsArray(steps, &Step::x) +
                   ",y:" + jsArray(steps, &Step::y) + "};\n";
  js += "var CTORS = {};\nvar ARGS = {};\nvar KINDS = {};\n";
  for (const auto& row : kRegistry)
  {
    std::string args;
    for (double a : kCases.at(row.snake))
    {
      args += (args.empty() ? "" : ",") + jsNumber(a);
    }
    js += std::string("CTORS['") + row.cls + "'] = (typeof " + row.cls + " === 'function') ? " +
          row.cls + " : null;\n";
    js += std::string("ARGS['") + row.cls + "'] = [" + args + "];\n";
    js += std::string("KINDS['") + row.cls + "'] = '" + row.kind + "';\n";
  }
  js += R"(
    function outputsOf(cls, ind) {
      if (cls === 'MACD') return [ind.value, ind.signal, ind.histogram];
      if (cls === 'Bollinger') return [ind.value, ind.upper, ind.lower];
      if (cls === 'Stochastic') return [ind.value, ind.d];
      return [ind.value];
    }
    function stepOf(cls, ind, i) {
      switch (KINDS[cls]) {
        case 'BarInput': return ind.update(S.h[i], S.l[i], S.c[i]);
        case 'HighLowInput': return ind.update(S.h[i], S.l[i]);
        case 'OhlcInput': return ind.update(S.o[i], S.h[i], S.l[i], S.c[i]);
        case 'PairInput': return ind.update(S.x[i], S.y[i]);
        default: return ind.update(S.c[i]);
      }
    }
    function runCase(cls) {
      var ind = new CTORS[cls](...ARGS[cls]);
      var out = [];
      for (var pass = 0; pass < 2; pass++) {
        for (var i = 0; i < S.c.length; i++) {
          out.push(stepOf(cls, ind, i));
          var o = outputsOf(cls, ind);
          for (var k = 0; k < o.length; k++) out.push(o[k]);
          out.push(ind.ready ? 1 : 0);
          out.push(ind.count);
        }
        ind.reset();
      }
      if (typeof ind.destroy === 'function') ind.destroy();
      return out;
    }
  )";
  return js;
}

double jsElementAsDouble(JSContext* ctx, JSValueConst arr, uint32_t i, bool* isNull)
{
  JSValue v = JS_GetPropertyUint32(ctx, arr, i);
  *isNull = JS_IsNull(v) || JS_IsUndefined(v);
  double d = std::nan("");
  if (!*isNull)
  {
    JS_ToFloat64(ctx, &d, v);
  }
  JS_FreeValue(ctx, v);
  return d;
}

// Compares one JS value against the C++ value it stands for. The classes
// report NaN as null and every other double as itself.
bool sameJsValue(bool isNull, double js, double cpp)
{
  if (isNull)
  {
    return std::isnan(cpp);
  }
  return bits(js) == bits(cpp);
}

std::string shown(bool isNull, double v) { return isNull ? std::string("null") : jsNumber(v); }

void checkJsParity(const std::vector<Step>& steps, size_t minReadySteps)
{
  TempJsFile script(jsParityDriver(steps));
  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  JSContext* ctx = jsStrat.engine().context();

  for (const auto& row : kRegistry)
  {
    SCOPED_TRACE(row.cls);
    auto cpp = lrvx::test_streaming::makeCppSide(row.snake, kCases.at(row.snake));
    const size_t outputs = cpp.outputs().size();

    JSValue fn = jsStrat.engine().getGlobalProperty("runCase");
    JSValue arg = JS_NewString(ctx, row.cls);
    JSValue res = JS_Call(ctx, fn, JS_UNDEFINED, 1, &arg);
    JS_FreeValue(ctx, arg);
    JS_FreeValue(ctx, fn);
    if (JS_IsException(res))
    {
      JSValue exc = JS_GetException(ctx);
      const char* msg = JS_ToCString(ctx, exc);
      ADD_FAILURE() << row.cls << " threw: " << (msg ? msg : "?");
      JS_FreeCString(ctx, msg);
      JS_FreeValue(ctx, exc);
      continue;
    }

    uint32_t at = 0;
    size_t mismatches = 0;
    size_t readySteps = 0;
    for (int pass = 0; pass < 2; ++pass)
    {
      for (size_t i = 0; i < steps.size(); ++i)
      {
        bool isNull = false;
        const double upd = jsElementAsDouble(ctx, res, at++, &isNull);
        const double cppUpd = cpp.step(steps[i]);
        if (!sameJsValue(isNull, upd, cppUpd) && mismatches++ < 5)
        {
          ADD_FAILURE() << row.cls << " pass " << pass << " step " << i << ": update() returned "
                        << shown(isNull, upd) << ", C++ " << jsNumber(cppUpd);
        }
        const auto expected = cpp.outputs();
        for (size_t o = 0; o < outputs; ++o)
        {
          const double got = jsElementAsDouble(ctx, res, at++, &isNull);
          if (!sameJsValue(isNull, got, expected[o]) && mismatches++ < 5)
          {
            ADD_FAILURE() << row.cls << " pass " << pass << " step " << i << ": output " << o
                          << " " << shown(isNull, got) << ", C++ " << jsNumber(expected[o]);
          }
        }
        const bool ready = jsElementAsDouble(ctx, res, at++, &isNull) != 0.0;
        readySteps += ready ? 1 : 0;
        if (ready != cpp.ready() && mismatches++ < 5)
        {
          ADD_FAILURE() << row.cls << " pass " << pass << " step " << i << ": ready " << ready
                        << ", C++ " << cpp.ready();
        }
        const double count = jsElementAsDouble(ctx, res, at++, &isNull);
        if (count != static_cast<double>(cpp.count()) && mismatches++ < 5)
        {
          ADD_FAILURE() << row.cls << " pass " << pass << " step " << i << ": count " << count
                        << ", C++ " << cpp.count();
        }
      }
      cpp.reset();
    }
    JS_FreeValue(ctx, res);
    EXPECT_EQ(mismatches, 0u) << row.cls;
    EXPECT_GT(readySteps, 2 * minReadySteps) << row.cls << " was ready on too few steps";
  }
}

}  // namespace

TEST(JsStreamingIndicators, EveryRegistryRowHasAClass)
{
  TempJsFile script(jsParityDriver({}));
  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  JSContext* ctx = jsStrat.engine().context();
  JSValue ctors = jsStrat.engine().getGlobalProperty("CTORS");
  for (const auto& row : kRegistry)
  {
    JSValue c = JS_GetPropertyStr(ctx, ctors, row.cls);
    EXPECT_TRUE(JS_IsFunction(ctx, c))
        << "registry row " << row.cls << " has no class in quickjs/lrvx/indicators.js";
    JS_FreeValue(ctx, c);
  }
  JS_FreeValue(ctx, ctors);
}

TEST(JsStreamingIndicators, MatchCppStreamingBitForBit)
{
  checkJsParity(lrvx::test_streaming::series(400, false), 200);
}

TEST(JsStreamingIndicators, MatchCppStreamingBitForBitThroughNaNs)
{
  checkJsParity(lrvx::test_streaming::series(400, true), 10);
}

// Each streaming class holds one C handle. Dropping the object without
// destroy() leaves it to the finalizer; destroy() releases it at once and a
// second destroy() is a no-op.
TEST(JsStreamingIndicators, HandlesAreReleasedByDestroyAndByTheFinalizer)
{
  const size_t before = lrvxJsHandleLiveCountForTesting();
  {
    TempJsFile script(R"(
      var keep = [];
      for (var i = 0; i < 20; i++) {
        keep.push(new SMA(10));
        keep.push(new MACD(12, 26, 9));
        keep.push(new Stochastic(14, 3));
        keep.push(new Correlation(20));
      }
      var a = new EMA(5);
      a.update(1); a.update(2);
      if (typeof a.destroy === 'function') { a.destroy(); a.destroy(); }
      var afterDestroy = a.value;
    )");
    SymbolRegistry registry;
    LrvxJsStrategy jsStrat(script.path(), registry);
    EXPECT_EQ(lrvxJsHandleLiveCountForTesting(), before + 80)
        << "each live streaming indicator should hold exactly one C handle";
    JSValue v = jsStrat.engine().getGlobalProperty("afterDestroy");
    EXPECT_TRUE(JS_IsNull(v)) << "a destroyed indicator reads null";
    JS_FreeValue(jsStrat.engine().context(), v);
  }
  EXPECT_EQ(lrvxJsHandleLiveCountForTesting(), before)
      << "indicators dropped without destroy() were not released by the finalizer";
}

// Cost of an update must not grow with history: 20,000 updates must take
// less than 25 x the time of 2,000. A constant per-update cost gives about
// 10; one linear in history gives about 100. Each side is the minimum of a
// few runs, and a 20,000 run that passes the bound is cut short, so a
// history-bound implementation fails in seconds instead of running to
// completion.
TEST(JsStreamingIndicators, UpdateCostDoesNotGrowWithHistory)
{
  TempJsFile script(R"(
    function costRun(cls, n, deadlineMs) {
      var ind;
      switch (cls) {
        case 'SMA': ind = new SMA(240); break;
        case 'RollingZScore': ind = new RollingZScore(240); break;
        case 'ATR': ind = new ATR(14); break;
        case 'MACD': ind = new MACD(12, 26, 9); break;
      }
      var t0 = Date.now();
      var px = 100, acc = 0;
      for (var i = 0; i < n; i++) {
        px += Math.sin(i * 0.37) + 0.01 * (i % 7);
        var v = (cls === 'ATR') ? ind.update(px + 1, px - 1, px) : ind.update(px);
        if (v !== null) acc += v;
        if ((i & 255) === 255 && Date.now() - t0 > deadlineMs) {
          if (typeof ind.destroy === 'function') ind.destroy();
          return -1;
        }
      }
      if (typeof ind.destroy === 'function') ind.destroy();
      return acc;
    }
  )");
  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  JSContext* ctx = jsStrat.engine().context();

  using Clock = std::chrono::steady_clock;
  auto run = [&](const char* cls, int n, double deadlineMs, bool* cutShort)
  {
    JSValue fn = jsStrat.engine().getGlobalProperty("costRun");
    JSValue argv[3] = {JS_NewString(ctx, cls), JS_NewInt32(ctx, n),
                       JS_NewFloat64(ctx, deadlineMs)};
    const auto t0 = Clock::now();
    JSValue res = JS_Call(ctx, fn, JS_UNDEFINED, 3, argv);
    const double el = std::chrono::duration<double>(Clock::now() - t0).count();
    double r = 0;
    JS_ToFloat64(ctx, &r, res);
    *cutShort = JS_IsException(res) || r == -1;
    JS_FreeValue(ctx, res);
    for (auto& a : argv)
    {
      JS_FreeValue(ctx, a);
    }
    JS_FreeValue(ctx, fn);
    return el;
  };

  constexpr double kMaxRatio = 25.0;
  for (const char* cls : {"SMA", "RollingZScore", "ATR", "MACD"})
  {
    bool cut = false;
    double t1 = 1e300;
    for (int r = 0; r < 5; ++r)
    {
      t1 = std::min(t1, run(cls, 2000, 1e12, &cut));
    }
    ASSERT_GT(t1, 0.0) << cls;
    // Date.now() ticks in milliseconds and a fast run takes a few of them,
    // so the cut-short budget has a floor; the ratio check below is exact.
    const double budgetMs = std::max(kMaxRatio * t1 * 1000.0, 20.0);
    double t10 = 1e300;
    int cuts = 0;
    for (int r = 0; r < 3; ++r)
    {
      const double t = run(cls, 20000, budgetMs, &cut);
      if (cut)
      {
        ++cuts;
        continue;
      }
      t10 = std::min(t10, t);
    }
    if (cuts == 3)
    {
      FAIL() << cls << ": every run of 20000 updates exceeded " << kMaxRatio
             << " x the time of 2000 (" << t1
             << " s) and was cut short; per-update cost grows with history";
    }
    std::printf("QuickJS %s: t(2000)=%.6f s, t(20000)=%.6f s, ratio %.2f (limit %.0f)\n", cls,
                t1, t10, t10 / t1, kMaxRatio);
    EXPECT_LT(t10, kMaxRatio * t1) << cls << ": ratio " << t10 / t1;
  }
}

// addIndicator() of the two graph classes. JS runs the checks and lists in
// `failures` what did not hold; an indicator reads null where a node holds NaN.
namespace
{

std::string graphIndicatorPrelude()
{
  std::string js = "var ROWS = [";
  for (const auto& row : kRegistry)
  {
    std::string args;
    for (double a : kCases.at(row.snake))
    {
      args += (args.empty() ? "" : ",") + jsNumber(a);
    }
    const std::string kind = row.kind;
    js += std::string("{cls: ") + row.cls + ", name: '" + row.cls + "', args: [" + args +
          "], oneSeries: " +
          (kind == "SingleInput" || kind == "MultiOutput" ? "true" : "false") + "},\n";
  }
  js += R"(];
    var failures = [];
    function check(ok, what) { if (!ok) failures.push(what); }

    // Multiples of 0.25, which the graph's fixed-point prices hold exactly.
    var N = 120;
    var S = {close: [], high: [], low: [], volume: []};
    for (var i = 0; i < N; i++) {
      S.close.push(100 + 0.25 * ((7 * i * i + 3 * i) % 41));
      S.high.push(S.close[i] + 0.25 * (1 + i % 5));
      S.low.push(S.close[i] - 0.25 * (1 + i % 3));
      S.volume.push(10 + 0.25 * (5 * i % 23));
    }
    function setBars(g, sym) { g.setBars(sym, S.close, S.high, S.low, S.volume); }
    function step(sg, sym, i) { sg.step(sym, S.close[i], S.high[i], S.low[i], S.volume[i]); }

    function make(row) { return new row.cls(...row.args); }
    function valueOf(ind) { return ind.value === null ? NaN : ind.value; }
    function valuesOver(ind, input) {
      return input.map(function(v) { ind.update(v); return valueOf(ind); });
    }
    function checkSeries(actual, expected, what) {
      check(actual.length === expected.length, what + ': length ' + actual.length);
      for (var i = 0; i < expected.length; i++) {
        if (!Object.is(actual[i], expected[i])) {
          check(false, what + '[' + i + '] is ' + actual[i] + ' instead of ' + expected[i]);
          return;
        }
      }
    }
  )";
  return js;
}

// Runs `body` after the prelude and reports its failures. Every indicator of
// `body` must be out of scope or destroyed when it ends.
void runGraphIndicatorScript(const std::string& body)
{
  const size_t before = lrvxJsHandleLiveCountForTesting();
  TempJsFile script(graphIndicatorPrelude() + body + "\nvar report = failures.join('\\n');");
  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  JSContext* ctx = jsStrat.engine().context();
  JSValue report = jsStrat.engine().getGlobalProperty("report");
  const char* text = JS_ToCString(ctx, report);
  EXPECT_STREQ(text, "");
  JS_FreeCString(ctx, text);
  JS_FreeValue(ctx, report);
  EXPECT_EQ(lrvxJsHandleLiveCountForTesting(), before) << "a graph keeps an indicator alive";
}

}  // namespace

TEST(JsGraphIndicators, EveryRowAndSourceGivesTheValuesOfTheIndicator)
{
  runGraphIndicatorScript(R"(
    ROWS.filter(function(row) { return row.oneSeries; }).forEach(function(row) {
      var g = new lrvx.IndicatorGraph();
      var sg = new lrvx.StreamingIndicatorGraph();
      var expected = {};
      for (var source in S) {
        g.addIndicator(source, make(row), source);
        sg.addIndicator(source, make(row), source);
        expected[source] = valuesOver(make(row), S[source]);
        check(expected[source].filter(isFinite).length > 60, row.name + ': too few values');
      }
      g.addIndicator('default', make(row));
      sg.addIndicator('default', make(row));
      expected['default'] = expected.close;

      setBars(g, 0);
      var stepped = {};
      for (var node in expected) stepped[node] = [];
      for (var i = 0; i < N; i++) {
        step(sg, 0, i);
        for (var node in expected) stepped[node].push(sg.current(0, node));
      }
      for (var node in expected) {
        checkSeries(g.require(0, node), expected[node], row.name + ' of ' + node);
        checkSeries(stepped[node], expected[node], row.name + ' of ' + node + ', stepped');
      }
    });
  )");
}

TEST(JsGraphIndicators, TheNodeIsACopyInTheInitialState)
{
  runGraphIndicatorScript(R"(
    ROWS.filter(function(row) { return row.oneSeries; }).forEach(function(row) {
      var expected = valuesOver(make(row), S.close);
      var g = new lrvx.IndicatorGraph();
      var sg = new lrvx.StreamingIndicatorGraph();
      var ind = make(row);
      valuesOver(ind, S.volume);
      var value = ind.value;
      g.addIndicator('x', ind);
      sg.addIndicator('x', ind);
      var stepped = [];
      for (var i = 0; i < N; i++) {
        if (i === 40) {
          check(Object.is(ind.value, value) && ind.count === N, row.name + ' was changed');
          ind.update(1e6);
        }
        if (i === 60) ind.reset();
        if (i === 80) ind.destroy();
        step(sg, 0, i);
        stepped.push(sg.current(0, 'x'));
      }
      setBars(g, 0);
      checkSeries(g.require(0, 'x'), expected, row.name);
      checkSeries(stepped, expected, row.name + ', stepped');
    });
  )");
}

TEST(JsGraphIndicators, ARefusedCallThrowsAndLeavesTheGraphAsItWas)
{
  runGraphIndicatorScript(R"(
    (function() {
      var destroyed = new EMA(3);
      destroyed.destroy();
      var book = {_h: __lrvx_book_create(0.01)};
      var notIndicators = [undefined, null, 5, 'EMA', {}, {_h: 5}, EMA, book, destroyed,
                           new lrvx.IndicatorGraph(), new lrvx.StreamingIndicatorGraph()];
      // Arguments after the name, and what the message must say.
      var refused = notIndicators.map(function(v) { return [[v], 'indicator must be']; });
      ROWS.filter(function(row) { return !row.oneSeries; }).forEach(function(row) {
        refused.push([[make(row)], ' reads ']);
      });
      ['open', 'closeX', 'CLOSE', '', null, 1, ['high']].forEach(function(source) {
        refused.push([[new EMA(3), source], "source must be 'close', 'high', 'low' or 'volume'"]);
      });

      function thrownBy(fn) {
        try { fn(); } catch (e) { return e; }
        return null;
      }
      function checkThrows(fn, text, what) {
        var e = thrownBy(fn);
        check(e instanceof TypeError && e.message.includes(text), what + ' threw ' + e);
      }
      var kept = valuesOver(new SMA(2), S.high);
      var added = valuesOver(new EMA(3), S.close);
      var alive = new EMA(3);
      [lrvx.IndicatorGraph, lrvx.StreamingIndicatorGraph].forEach(function(Graph) {
        var g = new Graph();
        g.addIndicator('kept', new SMA(2), 'high');
        var last;
        if (g.setBars) {
          setBars(g, 0);
          last = function(name) { return g.require(0, name)[N - 1]; };
        } else {
          for (var i = 0; i < N; i++) step(g, 0, i);
          last = function(name) { return g.current(0, name); };
        }
        [undefined, null, 5, Symbol('x')].forEach(function(name) {
          checkThrows(function() { g.addIndicator(name, new EMA(3)); }, 'name must be a string',
                      'name ' + String(name));
        });
        refused.forEach(function(call, k) {
          var what = 'refused call ' + k;
          ['new', 'kept'].forEach(function(name) {
            checkThrows(function() { g.addIndicator(name, ...call[0]); }, call[1], what);
          });
          check(thrownBy(function() { last('new'); }) !== null, what + ' added a node');
          if (g.setBars) g.invalidateAll();
          check(last('kept') === kept[N - 1], what + ' changed a node');
        });
        var own = new RangeError('own');
        check(thrownBy(function() {
          g.addIndicator('new', {get _h() { throw own; }});
        }) === own, 'the error of a getter is replaced');
        var doomed = new Graph();
        checkThrows(function() {
          doomed.addIndicator('x', {get _h() { doomed.destroy(); return alive._h; }});
        }, 'already destroyed', 'a graph destroyed by a getter');
        g.addIndicator('new', new EMA(3));
        check(last('new') === added[N - 1], 'the graph after the refused calls');
        g.destroy();
        checkThrows(function() { g.addIndicator('x', new EMA(3)); }, 'destroyed', 'destroyed graph');
      });
    })();
  )");
}

TEST(JsGraphIndicators, SymbolsAreSeparateAndResetStartsOver)
{
  runGraphIndicatorScript(R"(
    var sg = new lrvx.StreamingIndicatorGraph();
    sg.addIndicator('ema', new EMA(4));
    var fed = [[], []];
    for (var i = 0; i < N; i++) {
      if (i === 60) {
        sg.reset(0);
        fed[0] = [];
        check(isNaN(sg.current(0, 'ema')), 'a value after reset');
      }
      if (i === 90) {
        sg.resetAll();
        fed = [[], []];
      }
      var sym = i % 3 === 0 ? 1 : 0;
      step(sg, sym, i);
      fed[sym].push(S.close[i]);
      for (var s = 0; s < 2; s++) {
        var expected = fed[s].length ? valuesOver(new EMA(4), fed[s]).pop() : NaN;
        check(Object.is(sg.current(s, 'ema'), expected), 'symbol ' + s + ' after bar ' + i);
      }
    }
  )");
}

TEST(JsGraphIndicators, ADependentNodeReadsItsValues)
{
  runGraphIndicatorScript(R"(
    var expected = valuesOver(new SMA(5), S.high).map(function(v, i) { return S.close[i] + v; });
    var g = new lrvx.IndicatorGraph();
    g.addIndicator('sma', new SMA(5), 'high');
    g.addNode('sum', ['sma'], function(graph, sym) {
      var sma = graph.get(sym, 'sma');
      return Array.from(graph.close(sym), function(c, i) { return c + sma[i]; });
    });
    setBars(g, 0);
    checkSeries(g.require(0, 'sum'), expected, 'sum');

    // This class has no get(): a node reads the last value of another one.
    var sg = new lrvx.StreamingIndicatorGraph();
    sg.addIndicator('sma', new SMA(5), 'high');
    sg.addNode('sum', ['sma'], function(graph, sym) {
      var sma = graph.current(sym, 'sma');
      return Array.from(graph.close(sym), function(c) { return c + sma; });
    });
    var stepped = [];
    for (var i = 0; i < N; i++) {
      step(sg, 0, i);
      stepped.push(sg.current(0, 'sum'));
    }
    checkSeries(stepped, expected, 'sum, stepped');
  )");
}

// The prelude's DataReader reaches the two segment switches and reports the
// segment counters (LrvxReaderStats, ABI version 6). The tape, in the order
// written: the even milliseconds from 2; the odd ones from 1 (it starts first
// and overlaps the first); a segment after both; one between them that
// overlaps nothing. Four segments are read out of file order, two merged.
TEST(JsIntegrationTest, DataReaderSegmentSwitchesAndCounters)
{
  const auto dir = std::filesystem::temp_directory_path() / "lrvx_test_qjs_reader_segments";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  const std::string script = "var tapeDir = '" + dir.string() + "';" + R"(
    var BASE = 1700000000000000000n;
    var MS = 1000000n;
    function seg(first, n, step) {
      var w = new DataWriter(tapeDir, 4, 0);
      for (var i = 0; i < n; i++) {
        var ts = first + BigInt(i) * step;
        w.writeTrade(ts, ts, 100.0 + i, 1.0, i, 1, true);
      }
      w.close();
      w.destroy();
    }
    function sorted(ts) {
      for (var i = 1; i < ts.length; i++) { if (ts[i] < ts[i - 1]) return 0; }
      return 1;
    }
    function stamps(trades) { return trades.map(function (t) { return t.exchangeTsNs; }); }
    seg(BASE + 2n * MS, 100, 2n * MS);
    seg(BASE + MS, 50, 2n * MS);
    seg(BASE + 1000n * MS, 50, MS);
    seg(BASE + 500n * MS, 50, MS);

    var merged = new DataReader({ dir: tapeDir });
    var m = stamps(merged.readTrades());
    var mergedCount = m.length;
    var mergedSorted = sorted(m);
    var ms = merged.stats();
    var mergedInterleaved = Number(ms.segmentsInterleaved);
    var mergedReordered = Number(ms.segmentsReordered);
    var hasLateDropped = ("lateDropped" in ms) ? 1 : 0;
    var hasUnknown = ("unknownFramesSkipped" in ms) ? 1 : 0;
    merged.destroy();

    var byName = new DataReader({ dir: tapeDir, orderSegmentsByTime: false });
    var n = stamps(byName.readTrades());
    var byNameSorted = sorted(n);
    var byNameInterleaved = Number(byName.stats().segmentsInterleaved);
    byName.destroy();

    var skip = new DataReader({ dir: tapeDir, fromNs: BASE + 500n * MS });
    var walk = new DataReader({ dir: tapeDir, fromNs: BASE + 500n * MS, skipSegmentsByTime: false });
    var sk = skip.readTrades().length;
    var wk = walk.readTrades().length;
    var skipCount = (sk === 100 && wk === 100) ? 1 : 0;
    var skipped = Number(skip.stats().segmentsSkipped);
    var walkedSkipped = Number(walk.stats().segmentsSkipped);
    skip.destroy();
    walk.destroy();

    class S extends Strategy {
      constructor() { super({ exchange: "Test", symbols: ["BTCUSDT"] }); }
    }
    lrvx.register(new S());
  )";
  TempJsFile file(script);
  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(file.path(), registry);
  EXPECT_EQ(readGlobalInt32(jsStrat, "mergedCount"), 250);
  EXPECT_EQ(readGlobalInt32(jsStrat, "mergedSorted"), 1);
  EXPECT_EQ(readGlobalInt32(jsStrat, "mergedInterleaved"), 2);
  EXPECT_EQ(readGlobalInt32(jsStrat, "mergedReordered"), 4);
  EXPECT_EQ(readGlobalInt32(jsStrat, "hasLateDropped"), 1);
  EXPECT_EQ(readGlobalInt32(jsStrat, "hasUnknown"), 1);
  EXPECT_EQ(readGlobalInt32(jsStrat, "byNameSorted"), 0);
  EXPECT_EQ(readGlobalInt32(jsStrat, "byNameInterleaved"), 0);
  EXPECT_EQ(readGlobalInt32(jsStrat, "skipCount"), 1);
  EXPECT_EQ(readGlobalInt32(jsStrat, "skipped"), 2);
  EXPECT_EQ(readGlobalInt32(jsStrat, "walkedSkipped"), 0);
  std::filesystem::remove_all(dir);
}

// A missing directory throws out of the DataReader constructor with the path in
// the message, and a segment without a valid header is counted in
// stats().segmentsUnreadable.
TEST(JsIntegrationTest, DataReaderReportsMissingDirectoryAndUnreadableSegments)
{
  const auto dir = std::filesystem::temp_directory_path() / "lrvx_test_qjs_reader_unreadable";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  std::ofstream(dir / "empty.lrvx").close();
  const std::string script = "var tapeDir = '" + dir.string() + "';" + R"(
    var refused = 0;
    try { new DataReader({ dir: tapeDir + "/no_such_tape" }); }
    catch (e) { refused = e.message.indexOf(tapeDir + "/no_such_tape") >= 0 ? 1 : 2; }

    var w = new DataWriter(tapeDir, 4, 0);
    for (var i = 0; i < 10; i++) {
      var ts = 1700000000000000000n + BigInt(i) * 1000000n;
      w.writeTrade(ts, ts, 100.0 + i, 1.0, i, 1, true);
    }
    w.close();
    w.destroy();
    var r = new DataReader({ dir: tapeDir });
    var count = r.readTrades().length;
    var unreadable = Number(r.stats().segmentsUnreadable);
    r.destroy();

    class S extends Strategy {
      constructor() { super({ exchange: "Test", symbols: ["BTCUSDT"] }); }
    }
    lrvx.register(new S());
  )";
  TempJsFile file(script);
  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(file.path(), registry);
  EXPECT_EQ(readGlobalInt32(jsStrat, "refused"), 1);
  EXPECT_EQ(readGlobalInt32(jsStrat, "count"), 10);
  EXPECT_EQ(readGlobalInt32(jsStrat, "unreadable"), 1);
  std::filesystem::remove_all(dir);
}

// stats().segmentsTruncated: an uncompressed frame given a length above the
// 10 MiB limit ends its segment, and the prelude DataReader reports it.
TEST(JsIntegrationTest, DataReaderCountsTruncatedSegments)
{
  const auto dir = std::filesystem::temp_directory_path() / "lrvx_test_qjs_reader_truncated";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  const std::string script = "var tapeDir = '" + dir.string() + "';" + R"(
    var BASE = 1700000000000000000n;
    var MS = 1000000n;
    for (var s = 0; s < 3; s++) {
      var w = new DataWriter(tapeDir, 4, 0);
      for (var i = 0; i < 100; i++) {
        var ts = BASE + BigInt(s * 1000 + i) * MS;
        w.writeTrade(ts, ts, 100.0 + i, 1.0, i, 1, true);
      }
      w.close();
      w.destroy();
    }
    var clean = new DataReader({ dir: tapeDir });
    var cleanCount = clean.readTrades().length;
    var cleanTruncated = Number(clean.stats().segmentsTruncated);
    clean.destroy();

    class S extends Strategy {
      constructor() { super({ exchange: "Test", symbols: ["BTCUSDT"] }); }
    }
    lrvx.register(new S());
  )";
  {
    TempJsFile file(script);
    SymbolRegistry registry;
    LrvxJsStrategy jsStrat(file.path(), registry);
    EXPECT_EQ(readGlobalInt32(jsStrat, "cleanCount"), 300);
    EXPECT_EQ(readGlobalInt32(jsStrat, "cleanTruncated"), 0);
  }

  std::vector<std::filesystem::path> segments;
  for (const auto& e : std::filesystem::directory_iterator(dir))
  {
    if (e.path().extension() == ".lrvx")
    {
      segments.push_back(e.path());
    }
  }
  std::sort(segments.begin(), segments.end());
  ASSERT_EQ(segments.size(), 3u);
  {
    std::FILE* f = std::fopen(segments[1].string().c_str(), "r+b");
    ASSERT_NE(f, nullptr);
    const uint32_t size = 11u * 1024u * 1024u;
    std::fseek(f, 64 + 40 * (12 + 48), SEEK_SET);
    ASSERT_EQ(std::fwrite(&size, sizeof(size), 1, f), 1u);
    std::fclose(f);
  }

  const std::string read = "var tapeDir = '" + dir.string() + "';" + R"(
    var r = new DataReader({ dir: tapeDir });
    var count = r.readTrades().length;
    var st = r.stats();
    var truncated = Number(st.segmentsTruncated);
    var crc = Number(st.crcErrors);
    r.destroy();

    class S extends Strategy {
      constructor() { super({ exchange: "Test", symbols: ["BTCUSDT"] }); }
    }
    lrvx.register(new S());
  )";
  TempJsFile file(read);
  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(file.path(), registry);
  EXPECT_EQ(readGlobalInt32(jsStrat, "count"), 240);
  EXPECT_EQ(readGlobalInt32(jsStrat, "truncated"), 1);
  EXPECT_EQ(readGlobalInt32(jsStrat, "crc"), 0);
  std::filesystem::remove_all(dir);
}

// The runner's position tracker takes a fill before the script hears of it,
// so ctx.position inside onFill is the position after that fill.
TEST(JsIntegrationTest, ContextPositionInOnFillCountsTheFill)
{
  TempJsFile script(R"(
    var bars = 0;
    var fills = 0;
    var afterEntry = -1, afterPartialExit = -1, afterClose = -1;
    var askedAfterEntry = -1;

    class TestStrat extends Strategy {
      constructor() { super({ exchange: "Test", symbols: ["BTCUSDT"] }); }
      onBar(ctx, bar) {
        bars += 1;
        if (bars === 1) {
          this.marketBuy({ symbol: "BTCUSDT", qty: 1.0 });
        } else if (bars === 3) {
          this.marketSell({ symbol: "BTCUSDT", qty: 0.4 });
        } else if (bars === 5) {
          this.closePosition("BTCUSDT");
        }
      }
      onFill(ctx, ev) {
        fills += 1;
        if (fills === 1) { afterEntry = ctx.position; askedAfterEntry = this.position("BTCUSDT"); }
        else if (fills === 2) { afterPartialExit = ctx.position; }
        else if (fills === 3) { afterClose = ctx.position; }
      }
    }
    lrvx.register(new TestStrat());
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  auto callbacks = jsStrat.getCallbacks();
  auto symIds = jsStrat.symbolIds();
  ASSERT_FALSE(symIds.empty());

  auto bridge = std::make_unique<BridgeStrategy>(
      1, std::vector<SymbolId>(symIds.begin(), symIds.end()), registry, callbacks);
  jsStrat.injectHandle(static_cast<LrvxStrategyHandle>(bridge.get()));

  constexpr int64_t kMinuteNs = 60'000'000'000LL;
  std::vector<BarEvent> bars;
  for (int i = 0; i < 8; ++i)
  {
    BarEvent ev{};
    ev.symbol = symIds[0];
    ev.barType = BarType::Time;
    ev.barTypeParam = static_cast<uint64_t>(kMinuteNs);
    ev.bar.open = Price::fromDouble(100.0);
    ev.bar.high = Price::fromDouble(100.5);
    ev.bar.low = Price::fromDouble(99.5);
    ev.bar.close = Price::fromDouble(100.0);
    ev.bar.startTime = TimePoint{std::chrono::nanoseconds{kMinuteNs * i}};
    ev.bar.endTime = TimePoint{std::chrono::nanoseconds{kMinuteNs * (i + 1)}};
    bars.push_back(ev);
  }

  BacktestRunner runner;
  runner.setSymbolRegistry(&registry);
  runner.setStrategy(bridge.get());
  runner.runBars(bars);

  ASSERT_EQ(readGlobalInt32(jsStrat, "fills"), 3);
  EXPECT_DOUBLE_EQ(readGlobalDouble(jsStrat, "askedAfterEntry"), 1.0);
  EXPECT_DOUBLE_EQ(readGlobalDouble(jsStrat, "afterEntry"), 1.0);
  EXPECT_NEAR(readGlobalDouble(jsStrat, "afterPartialExit"), 0.6, 1e-9);
  EXPECT_DOUBLE_EQ(readGlobalDouble(jsStrat, "afterClose"), 0.0);
}

// What a script is handed in each callback, field by field: the shapes
// docs/reference/quickjs/strategy.md lists. Clock readings are BigInt, order
// ids and prices are Number.
TEST(JsIntegrationTest, CallbackArgumentsHaveTheDocumentedTypes)
{
  TempJsFile script(R"(
    var bars = 0;
    var tradeShape = "", barShape = "", fillShape = "", updateShape = "", ctxShape = "";
    var fillStatus = "", updateStatuses = "", fillPosition = -1, fillOrderIdMatches = 0;
    var sentId = 0;
    function shape(o) {
      return Object.keys(o).sort().map(function(k) {
        return k + ":" + (o[k] === null ? "null" : typeof o[k]);
      }).join(",");
    }
    class TestStrat extends Strategy {
      constructor() { super({ exchange: "Test", symbols: ["BTCUSDT"] }); }
      onTrade(ctx, trade) { tradeShape = shape(trade); }
      onBar(ctx, bar) {
        bars += 1;
        barShape = shape(bar);
        if (bars === 1) { sentId = this.marketBuy({ symbol: "BTCUSDT", qty: 1.0 }); }
      }
      onFill(ctx, ev) {
        fillShape = shape(ev);
        ctxShape = shape(ctx);
        fillStatus = ev.status;
        fillPosition = ctx.position;
        fillOrderIdMatches = ev.orderId === sentId ? 1 : 0;
      }
      onOrderUpdate(ctx, ev) {
        updateShape = shape(ev);
        updateStatuses += ev.status + " ";
      }
    }
    lrvx.register(new TestStrat());
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  auto callbacks = jsStrat.getCallbacks();
  auto symIds = jsStrat.symbolIds();
  ASSERT_FALSE(symIds.empty());
  auto bridge = std::make_unique<BridgeStrategy>(
      1, std::vector<SymbolId>(symIds.begin(), symIds.end()), registry, callbacks);
  jsStrat.injectHandle(static_cast<LrvxStrategyHandle>(bridge.get()));

  TradeEvent trade{};
  trade.trade.symbol = symIds[0];
  trade.trade.price = Price::fromDouble(100.0);
  trade.trade.quantity = Quantity::fromDouble(1.0);
  trade.trade.isBuy = true;
  trade.trade.exchangeTsNs = UnixNanos(1'700'000'000'123'456'789LL);
  bridge->onTrade(trade);

  constexpr int64_t kMinuteNs = 60'000'000'000LL;
  std::vector<BarEvent> bars;
  for (int i = 0; i < 4; ++i)
  {
    BarEvent ev{};
    ev.symbol = symIds[0];
    ev.barType = BarType::Time;
    ev.barTypeParam = static_cast<uint64_t>(kMinuteNs);
    ev.bar.open = Price::fromDouble(100.0);
    ev.bar.high = Price::fromDouble(100.5);
    ev.bar.low = Price::fromDouble(99.5);
    ev.bar.close = Price::fromDouble(100.0);
    ev.bar.startTime = TimePoint{std::chrono::nanoseconds{kMinuteNs * i}};
    ev.bar.endTime = TimePoint{std::chrono::nanoseconds{kMinuteNs * (i + 1)}};
    bars.push_back(ev);
  }
  BacktestRunner runner;
  runner.setSymbolRegistry(&registry);
  runner.setStrategy(bridge.get());
  runner.runBars(bars);

  const auto str = [&](const char* name)
  {
    JSValue v = jsStrat.engine().getGlobalProperty(name);
    const char* s = JS_ToCString(jsStrat.engine().context(), v);
    std::string out = s != nullptr ? s : "";
    JS_FreeCString(jsStrat.engine().context(), s);
    JS_FreeValue(jsStrat.engine().context(), v);
    return out;
  };

  EXPECT_EQ(str("tradeShape"),
            "isBuy:boolean,price:number,qty:number,side:string,symbol:string,symbolId:number,"
            "timestampNs:bigint");
  EXPECT_EQ(str("barShape"),
            "barType:number,barTypeParam:number,buyVolume:number,close:number,closeReason:number,"
            "endTimeNs:bigint,high:number,low:number,open:number,startTimeNs:bigint,"
            "symbol:string,symbolId:number,volume:number");
  const std::string orderEvent =
      "acceptedAtNs:bigint,canceledAtNs:bigint,distanceToBestTicks:number,"
      "exchangeTsNs:bigint,expiredAtNs:bigint,fillPrice:number,fillQty:number,"
      "fillRole:string,firstFillAtNs:bigint,isMaker:boolean,lastFillAtNs:bigint,"
      "marketPosition:null,orderId:number,orderType:string,queueAhead:number,"
      "queueTotal:number,rejectReason:null,rejectedAtNs:bigint,side:string,status:string,"
      "submittedAtNs:bigint,symbolId:number,triggeredAtNs:bigint";
  EXPECT_EQ(str("fillShape"), orderEvent);
  // The same object outside a fill: fillRole is null.
  std::string update = orderEvent;
  update.replace(update.find("fillRole:string"), 15, "fillRole:null");
  EXPECT_EQ(str("updateShape"), update);
  EXPECT_EQ(str("ctxShape"),
            "avgEntryPrice:number,barsInPosition:number,book:object,entryPrice:number,"
            "lastTouchNs:bigint,lastTradePrice:number,lastUpdateNs:bigint,position:number,"
            "symbol:string,symbolId:number");

  EXPECT_EQ(str("fillStatus"), "FILLED");
  EXPECT_EQ(readGlobalInt32(jsStrat, "fillOrderIdMatches"), 1);
  EXPECT_DOUBLE_EQ(readGlobalDouble(jsStrat, "fillPosition"), 1.0);
  // A fill is delivered to onFill only; onOrderUpdate hears the rest.
  const std::string statuses = str("updateStatuses");
  EXPECT_NE(statuses.find("ACCEPTED"), std::string::npos) << statuses;
  EXPECT_EQ(statuses.find("FILLED"), std::string::npos) << statuses;
  // The names are the engine's: a submitted order read "ACCEPTED" and an
  // accepted one "PENDING_NEW".
  EXPECT_NE(statuses.find("SUBMITTED"), std::string::npos) << statuses;
  EXPECT_EQ(statuses.find("PENDING_NEW"), std::string::npos) << statuses;
}

// A script's modify() goes out as a Modify signal, which names only the order
// id. Hosted on a BacktestRunner the replacement has to stay the order the
// script placed: on its symbol and side, under the id the script holds, and
// filling at the new price.
TEST(JsIntegrationTest, ModifyOnBacktestRunnerKeepsTheOrderAndFillsAtTheNewPrice)
{
  TempJsFile script(R"(
    var bars = 0;
    var orderId = 0;
    var fills = 0;
    var fillOrderId = 0, fillSymbolId = 0, fillPrice = 0, fillQty = 0;
    var fillIsSell = false;

    class TestStrat extends Strategy {
      constructor() { super({ exchange: "Test", symbols: ["BTCUSDT"] }); }
      onBar(ctx, bar) {
        bars += 1;
        if (bars === 1) {
          orderId = this.limitSell({ symbol: "BTCUSDT", price: 110.0, qty: 1.0 });
        } else if (bars === 3) {
          this.modify(orderId, { price: 101.0, qty: 0.5 });
        }
      }
      onFill(ctx, ev) {
        fills += 1;
        fillOrderId = ev.orderId;
        fillSymbolId = ev.symbolId;
        fillIsSell = (ev.side === "sell");
        fillPrice = ev.fillPrice;
        fillQty = ev.fillQty;
      }
    }
    lrvx.register(new TestStrat());
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  auto callbacks = jsStrat.getCallbacks();
  auto symIds = jsStrat.symbolIds();
  ASSERT_FALSE(symIds.empty());

  auto bridge = std::make_unique<BridgeStrategy>(
      1, std::vector<SymbolId>(symIds.begin(), symIds.end()), registry, callbacks);
  jsStrat.injectHandle(static_cast<LrvxStrategyHandle>(bridge.get()));

  // Six bars around 100; only the fifth reaches 102, through the modified 101
  // and nowhere near the original 110.
  constexpr int64_t kMinuteNs = 60'000'000'000LL;
  std::vector<BarEvent> bars;
  for (int i = 0; i < 6; ++i)
  {
    BarEvent ev{};
    ev.symbol = symIds[0];
    ev.barType = BarType::Time;
    ev.barTypeParam = static_cast<uint64_t>(kMinuteNs);
    ev.bar.open = Price::fromDouble(100.0);
    ev.bar.high = Price::fromDouble(i == 4 ? 102.0 : 100.5);
    ev.bar.low = Price::fromDouble(99.5);
    ev.bar.close = Price::fromDouble(100.0);
    ev.bar.startTime = TimePoint{std::chrono::nanoseconds{kMinuteNs * i}};
    ev.bar.endTime = TimePoint{std::chrono::nanoseconds{kMinuteNs * (i + 1)}};
    bars.push_back(ev);
  }

  BacktestRunner runner;
  runner.setSymbolRegistry(&registry);
  runner.setStrategy(bridge.get());
  BacktestResult result = runner.runBars(bars);

  ASSERT_EQ(readGlobalInt32(jsStrat, "bars"), 6);
  const double orderId = readGlobalDouble(jsStrat, "orderId");
  ASSERT_GT(orderId, 0.0);

  ASSERT_EQ(result.fills().size(), 1u) << "the modified order never filled";
  EXPECT_EQ(static_cast<double>(result.fills()[0].orderId), orderId);
  EXPECT_EQ(result.fills()[0].symbol, symIds[0]);
  EXPECT_EQ(result.fills()[0].side, Side::SELL);

  EXPECT_EQ(readGlobalInt32(jsStrat, "fills"), 1);
  EXPECT_EQ(readGlobalDouble(jsStrat, "fillOrderId"), orderId);
  EXPECT_EQ(readGlobalInt32(jsStrat, "fillSymbolId"), static_cast<int32_t>(symIds[0]));
  EXPECT_TRUE(readGlobalInt32(jsStrat, "fillIsSell"));
  EXPECT_DOUBLE_EQ(readGlobalDouble(jsStrat, "fillPrice"), 101.0);
  EXPECT_DOUBLE_EQ(readGlobalDouble(jsStrat, "fillQty"), 0.5);
}

namespace
{
struct CountingSignals : ISignalHandler
{
  int cancels{0};
  int modifies{0};
  void onSignal(const Signal& sig) override
  {
    cancels += sig.type == SignalType::Cancel ? 1 : 0;
    modifies += sig.type == SignalType::Modify ? 1 : 0;
  }
};
}  // namespace

// cancel / modify converted whatever they were given to an integer: NaN and a
// string became 0, 1.5 became 1, -1 became 2^64 - 1, and a cancel or modify
// went out for the order that named.
TEST(JsIntegrationTest, CancelAndModifyRefuseAValueThatIsNotAnOrderId)
{
  TempJsFile script(R"(
    var refused = 0;
    var wrongKind = 0;
    var accepted = 0;
    function attempt(fn) {
      try { fn(); accepted += 1; }
      catch (e) {
        if (e instanceof TypeError && String(e.message).indexOf("orderId") >= 0) refused += 1;
        else wrongKind += 1;
      }
    }
    class TestStrat extends Strategy {
      constructor() { super({ exchange: "T", symbols: ["S1"] }); }
      onTrade(ctx, trade) {
        var id = this.limitBuy({ symbol: trade.symbol, price: 100.5, qty: 2.0 });
        var bad = [NaN, 1.5, -1, "7", undefined, null, -1n, 2n ** 64n, 2 ** 53 + 2];
        for (var i = 0; i < bad.length; i++) {
          var v = bad[i];
          attempt(() => this.cancel(v));
          attempt(() => this.modify(v, { price: 101.0, qty: 1.0 }));
        }
        accepted = 0;
        attempt(() => this.modify(id, { price: 101.0, qty: 1.0 }));
        attempt(() => this.modify(BigInt(id), { price: 101.5, qty: 1.0 }));
        attempt(() => this.cancel(BigInt(id)));
        attempt(() => this.cancel(id));
      }
    }
    lrvx.register(new TestStrat());
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  auto callbacks = jsStrat.getCallbacks();
  auto symIds = jsStrat.symbolIds();

  auto bridge = std::make_unique<BridgeStrategy>(
      1, std::vector<SymbolId>(symIds.begin(), symIds.end()), registry, callbacks);
  CountingSignals signals;
  bridge->setSignalHandler(&signals);
  jsStrat.injectHandle(static_cast<LrvxStrategyHandle>(bridge.get()));

  LrvxSymbolContext fctx{};
  fctx.symbol_id = symIds[0];
  LrvxTradeData ftrade{};
  ftrade.symbol = symIds[0];
  ftrade.price_raw = lrvx_price_from_double(100.0);
  ftrade.quantity_raw = lrvx_quantity_from_double(1.0);
  callbacks.on_trade(callbacks.user_data, &fctx, &ftrade);

  EXPECT_EQ(readGlobalInt32(jsStrat, "refused"), 18) << "nine values, cancel and modify each";
  EXPECT_EQ(readGlobalInt32(jsStrat, "wrongKind"), 0);
  EXPECT_EQ(readGlobalInt32(jsStrat, "accepted"), 4) << "a Number id and a BigInt id are taken";
  EXPECT_EQ(signals.cancels, 2) << "nothing was emitted for a refused id";
  EXPECT_EQ(signals.modifies, 2);
}

// The checks on an order id lived in the JS wrapper only: the raw globals
// below it, orderStatus, and the trace writers' ids and raw values took NaN,
// a fraction, a negative or a string for whatever integer it converted to.
TEST(JsIntegrationTest, TheNativeBoundaryRefusesAValueThatIsNotAnIdOrARawValue)
{
  const auto dir = std::filesystem::temp_directory_path() / "lrvx_quickjs_native_ids";
  std::filesystem::remove_all(dir);
  const std::string source = std::string(R"(
    var refused = 0;
    var wrongKind = 0;
    var accepted = 0;
    var named = 1;
    var messages = [];
    function attempt(fn, word) {
      try { fn(); accepted += 1; }
      catch (e) {
        if (e instanceof TypeError) {
          refused += 1;
          if (String(e.message).indexOf(word) < 0) { named = 0; messages.push(e.message); }
        } else {
          wrongKind += 1;
          messages.push(String(e));
        }
      }
    }
    var bad = [NaN, 1.5, -1, "7", -1n, 2n ** 64n, 2 ** 53 + 2, {}, Infinity];
    class TestStrat extends Strategy {
      constructor() { super({ exchange: "T", symbols: ["S1"] }); }
      onTrade(ctx, trade) {
        var id = this.limitBuy({ symbol: trade.symbol, price: 100.5, qty: 2.0 });
        for (var i = 0; i < bad.length; i++) {
          var v = bad[i];
          attempt(() => __lrvx_emit_cancel(this._handle, v), "orderId");
          attempt(() => __lrvx_emit_modify(this._handle, v, 101.0, 1.0), "orderId");
          attempt(() => __lrvx_get_order_status(this._handle, v), "orderId");
          attempt(() => this.orderStatus(v), "orderId");
        }
        globalThis.refusedAtTheBoundary = refused;
        refused = 0;
        accepted = 0;
        attempt(() => this.orderStatus(id), "orderId");
        attempt(() => this.orderStatus(BigInt(id)), "orderId");
        attempt(() => __lrvx_emit_modify(this._handle, BigInt(id), 101.0, 1.0), "orderId");
        attempt(() => __lrvx_emit_cancel(this._handle, id), "orderId");
        globalThis.acceptedIds = accepted;

        var rec = new lrvx.TraceRecorder({ path: ")") +
                             dir.string() + R"(", strategyId: "s", strategyHash: "h",
                                           runStartedNs: 1n });
        refused = 0;
        accepted = 0;
        var keys = { writeSignal: ["signalId", "strengthRaw", "runTsNs"],
                     writeOrderEvent: ["orderId", "parentSignalId", "priceRaw", "qtyRaw"],
                     writeFill: ["orderId", "fillId", "priceRaw", "qtyRaw", "feeRaw"] };
        var wrong = [NaN, 1.5, "7", {}, 2n ** 64n];
        var attempts = 0;
        for (var method in keys) {
          for (var k = 0; k < keys[method].length; k++) {
            for (var w = 0; w < wrong.length; w++) {
              var opts = { runTsNs: 2n, feedTsNs: 1n, symbolId: 1 };
              opts[keys[method][k]] = wrong[w];
              attempts += 1;
              attempt(() => rec[method](opts), keys[method][k]);
            }
          }
        }
        // A negative id, and a symbol id that is not one.
        attempt(() => rec.writeFill({ orderId: -1 }), "orderId");
        attempt(() => rec.writeOrderEvent({ orderId: 1, symbolId: -3 }), "symbolId");
        attempt(() => rec.writeOrderEvent({ orderId: 1, side: 1.5 }), "side");
        attempts += 3;
        globalThis.traceAttempts = attempts;
        globalThis.traceRefused = refused;
        accepted = 0;
        // What a trace does hold: ids as Number or BigInt, raw values of either sign.
        attempt(() => rec.writeSignal({ runTsNs: 2n, feedTsNs: 1n, signalId: 2n ** 64n - 1n,
                                        strengthRaw: -5 }), "");
        attempt(() => rec.writeOrderEvent({ runTsNs: 3n, feedTsNs: 1n, orderId: 7,
                                            parentSignalId: 2n ** 63n, priceRaw: -100n,
                                            qtyRaw: 5, symbolId: 1, side: 1 }), "");
        attempt(() => rec.writeFill({ runTsNs: 4, feedTsNs: 1, orderId: 7n, fillId: 1,
                                      priceRaw: 100, qtyRaw: 5, feeRaw: -1, symbolId: 1 }), "");
        globalThis.traceAccepted = accepted;
        rec.close();
        rec.destroy();
        var reader = new lrvx.TraceReader(")" +
                             dir.string() + R"(");
        globalThis.traceCounts = reader.readAllSignals().length + "," +
                                 reader.readAllOrderEvents().length + "," +
                                 reader.readAllFills().length;
        reader.destroy();
        globalThis.problems = messages.join(" | ");
      }
    }
    lrvx.register(new TestStrat());
  )";
  TempJsFile script(source.c_str());

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  auto callbacks = jsStrat.getCallbacks();
  auto symIds = jsStrat.symbolIds();
  auto bridge = std::make_unique<BridgeStrategy>(
      1, std::vector<SymbolId>(symIds.begin(), symIds.end()), registry, callbacks);
  CountingSignals signals;
  bridge->setSignalHandler(&signals);
  jsStrat.injectHandle(static_cast<LrvxStrategyHandle>(bridge.get()));

  LrvxSymbolContext fctx{};
  fctx.symbol_id = symIds[0];
  LrvxTradeData ftrade{};
  ftrade.symbol = symIds[0];
  ftrade.price_raw = lrvx_price_from_double(100.0);
  ftrade.quantity_raw = lrvx_quantity_from_double(1.0);
  callbacks.on_trade(callbacks.user_data, &fctx, &ftrade);

  const auto text = [&](const char* name)
  {
    JSValue v = jsStrat.engine().getGlobalProperty(name);
    const char* raw = JS_ToCString(jsStrat.engine().context(), v);
    std::string out = raw != nullptr ? raw : "";
    JS_FreeCString(jsStrat.engine().context(), raw);
    JS_FreeValue(jsStrat.engine().context(), v);
    return out;
  };
  const std::string problems = text("problems");
  EXPECT_EQ(readGlobalInt32(jsStrat, "refusedAtTheBoundary"), 36)
      << "nine values, four calls each: " << problems;
  EXPECT_EQ(readGlobalInt32(jsStrat, "wrongKind"), 0) << problems;
  EXPECT_EQ(readGlobalInt32(jsStrat, "named"), 1) << "every message names its argument: "
                                                  << problems;
  EXPECT_EQ(readGlobalInt32(jsStrat, "acceptedIds"), 4) << problems;
  EXPECT_EQ(signals.cancels, 1) << "nothing was emitted for a refused id";
  EXPECT_EQ(signals.modifies, 1);
  EXPECT_EQ(readGlobalInt32(jsStrat, "traceRefused"), readGlobalInt32(jsStrat, "traceAttempts"))
      << problems;
  EXPECT_EQ(readGlobalInt32(jsStrat, "traceAttempts"), 63);
  EXPECT_EQ(readGlobalInt32(jsStrat, "traceAccepted"), 3) << problems;
  EXPECT_EQ(text("traceCounts"), "1,1,1") << "a refused record was not written";
  std::filesystem::remove_all(dir);
}

// A name the prelude's classes do not know used to read as some default: an
// unknown outage policy as "cancel_all", anything but "buy" as a sell, an
// unknown bracket leg type as a limit, an unknown algo side as a buy.
TEST(JsIntegrationTest, AnUnknownPolicySideOrTypeNameThrows)
{
  TempJsFile script(R"(
    function attempt(name, fn) {
      try { fn(); globalThis["t_" + name] = 0; }
      catch (e) { globalThis["t_" + name] = (e instanceof TypeError) ? 1 : 2; }
    }
    var va = new VenueAvailability();
    attempt("outageUnknown", () => va.scheduleOutage(1000, 1000, "pause"));
    attempt("outageRandomUnknown", () => va.autoRandomOutages(1, 1000, "Hold"));
    attempt("outageKnown", () => va.scheduleOutage(1000, 1000, "hold"));
    attempt("outageDefault", () => va.scheduleOutage(5000, 1000));
    var pt = new PositionTracker();
    attempt("sideUnknown", () => pt.onFill(1, "byu", 100.0, 1.0));
    attempt("sideKnown", () => pt.onFill(1, "sell", 100.0, 1.0));
    var ex = new SimulatedExecutor();
    attempt("submitSideUnknown", () => ex.submitOrder(1, "SELL", 100.0, 1.0, 1, 1));
    attempt("icebergSideUnknown", () => ex.submitIceberg(2, "", 100.0, 5.0, 1.0, 1));
    attempt("bracketTypeUnknown", () => ex.submitBracket({
      bracketId: 1, symbol: 1, entrySide: "buy", entryType: "lmt", entryPrice: 100.0,
      quantity: 1.0, tpSide: "sell", tpType: "limit", tpPrice: 110.0,
      stopSide: "sell", stopType: "stop_market", stopTriggerPrice: 90.0 }));
    attempt("bracketKnown", () => ex.submitBracket({
      bracketId: 2, symbol: 1, entrySide: "buy", entryType: "limit", entryPrice: 100.0,
      quantity: 1.0, tpSide: "sell", tpType: "limit", tpPrice: 110.0,
      stopSide: "sell", stopType: "stop_market", stopTriggerPrice: 90.0 }));
    attempt("algoSideUnknown", () => new lrvx.TWAPExecutor({
      targetQty: 1.0, side: "short", symbol: 1, durationNs: 1000, sliceCount: 2, startTimeNs: 0 }));
    attempt("algoTypeUnknown", () => new lrvx.TWAPExecutor({
      targetQty: 1.0, side: "sell", type: "lmt", symbol: 1, durationNs: 1000, sliceCount: 2,
      startTimeNs: 0 }));
    attempt("algoKnown", () => new lrvx.TWAPExecutor({
      targetQty: 1.0, side: "sell", type: "limit", limitPrice: 100.0, symbol: 1,
      durationNs: 1000, sliceCount: 2, startTimeNs: 0 }));
    var soldAfter = pt.position(1);
  )");

  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  const auto thrown = [&jsStrat](const char* name)
  { return readGlobalInt32(jsStrat, (std::string("t_") + name).c_str()); };
  for (const char* name : {"outageUnknown", "outageRandomUnknown", "sideUnknown",
                           "submitSideUnknown", "icebergSideUnknown", "bracketTypeUnknown",
                           "algoSideUnknown", "algoTypeUnknown"})
  {
    EXPECT_EQ(thrown(name), 1) << name << " did not throw a TypeError";
  }
  for (const char* name :
       {"outageKnown", "outageDefault", "sideKnown", "bracketKnown", "algoKnown"})
  {
    EXPECT_EQ(thrown(name), 0) << name << " threw";
  }
  EXPECT_DOUBLE_EQ(readGlobalDouble(jsStrat, "soldAfter"), -1.0)
      << "only the fill with a known side was applied";
}

// ============================================================
// Version and the open position at the end of a backtest
// ============================================================

namespace
{

struct JsGlobals
{
  explicit JsGlobals(LrvxJsStrategy& s) : strat(s), ctx(s.engine().context()) {}

  double num(const char* name) const
  {
    JSValue v = strat.engine().getGlobalProperty(name);
    double d = 0;
    JS_ToFloat64(ctx, &d, v);
    JS_FreeValue(ctx, v);
    return d;
  }
  std::string str(const char* name) const
  {
    JSValue v = strat.engine().getGlobalProperty(name);
    const char* s = JS_ToCString(ctx, v);
    std::string out = s ? s : "";
    if (s)
    {
      JS_FreeCString(ctx, s);
    }
    JS_FreeValue(ctx, v);
    return out;
  }

  LrvxJsStrategy& strat;
  JSContext* ctx;
};

}  // namespace

// lrvx.version() is lrvx_version(): the release this tree builds, the
// `project(lrvx VERSION ...)` CMake passes in as LRVX_EXPECTED_VERSION.
TEST(JsIntegrationTest, VersionIsTheLibraryRelease)
{
  TempJsFile script(R"(
    var err = "";
    var v = "";
    try {
      v = lrvx.version();
    } catch (e) {
      err = String(e);
    }
  )");
  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  JsGlobals g(jsStrat);
  EXPECT_EQ(g.str("err"), "");
  EXPECT_EQ(g.str("v"), std::string(LRVX_EXPECTED_VERSION));
  EXPECT_FALSE(g.str("v").empty());
}

// BacktestResult.markPrice(symbol, price) marks a symbol; stats() gains
// unrealizedPnl (sum over symbols, (mark - entry) * qty long, (entry - mark)
// * qty short, no exit fee) and finalEquity (initialCapital + netPnl +
// unrealizedPnl); openPositions() returns one object per open symbol,
// ascending symbol id: { symbol, side (0 long / 1 short), quantity,
// entryPrice, markPrice, unrealizedPnl }. An unmarked symbol is valued at its
// last fill. netPnl / totalPnl / totalFees do not change.
TEST(JsIntegrationTest, BacktestResultValuesTheOpenPositionAtTheEnd)
{
  TempJsFile script(R"(
    var err = "";
    var unrealized = NaN, finalEquity = NaN, identity = NaN, totalPnl = NaN;
    var openCount = -1, sym0 = -1, sym1 = -1, side0 = -1, side1 = -1;
    var qty0 = NaN, qty1 = NaN, entry0 = NaN, entry1 = NaN;
    var mark0 = NaN, mark1 = NaN, row0 = NaN, row1 = NaN;
    var flatUnrealized = NaN, flatEquityGap = NaN, flatOpen = -1;
    var unmarked = NaN;
    try {
      var r = new BacktestResult(10000.0, 0.0004);
      r.recordFill(1, 1, "buy", 100.0, 1.0, 1000000000);
      r.recordFill(2, 1, "sell", 110.0, 1.0, 2000000000);
      r.recordFill(3, 1, "buy", 105.0, 2.0, 3000000000);
      r.recordFill(4, 2, "sell", 50.0, 3.0, 4000000000);
      r.markPrice(1, 108.5);
      r.markPrice(2, 52.0);
      var s = r.stats();
      unrealized = s.unrealizedPnl;
      finalEquity = s.finalEquity;
      identity = s.initialCapital + s.netPnl + s.unrealizedPnl;
      totalPnl = s.totalPnl;
      var open = r.openPositions();
      openCount = open.length;
      sym0 = open[0].symbol; sym1 = open[1].symbol;
      side0 = open[0].side; side1 = open[1].side;
      qty0 = open[0].quantity; qty1 = open[1].quantity;
      entry0 = open[0].entryPrice; entry1 = open[1].entryPrice;
      mark0 = open[0].markPrice; mark1 = open[1].markPrice;
      row0 = open[0].unrealizedPnl; row1 = open[1].unrealizedPnl;
      r.destroy();

      var f = new BacktestResult(10000.0, 0.0004);
      f.recordFill(1, 1, "buy", 100.0, 1.0, 1000000000);
      f.recordFill(2, 1, "sell", 110.0, 1.0, 2000000000);
      f.markPrice(1, 150.0);
      var fs = f.stats();
      flatUnrealized = fs.unrealizedPnl;
      flatEquityGap = fs.finalEquity - fs.finalCapital;
      flatOpen = f.openPositions().length;
      f.destroy();

      var u = new BacktestResult(10000.0, 0.0);
      u.recordFill(1, 1, "buy", 100.0, 2.0, 1000000000);
      u.recordFill(2, 1, "sell", 104.0, 1.0, 2000000000);
      unmarked = u.stats().unrealizedPnl;
      u.destroy();
    } catch (e) {
      err = String(e);
    }
  )");
  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  JsGlobals g(jsStrat);

  EXPECT_EQ(g.str("err"), "");
  // long 2 @ 105 marked 108.5: +7; short 3 @ 50 marked 52: -6.
  EXPECT_NEAR(g.num("unrealized"), 1.0, 1e-9);
  EXPECT_NEAR(g.num("finalEquity"), g.num("identity"), 1e-9);
  EXPECT_NEAR(g.num("totalPnl"), 10.0, 1e-9) << "totalPnl stays the closed trades'";
  EXPECT_EQ(g.num("openCount"), 2.0);
  EXPECT_EQ(g.num("sym0"), 1.0);
  EXPECT_EQ(g.num("sym1"), 2.0);
  EXPECT_EQ(g.num("side0"), 0.0);
  EXPECT_EQ(g.num("side1"), 1.0);
  EXPECT_NEAR(g.num("qty0"), 2.0, 1e-9);
  EXPECT_NEAR(g.num("qty1"), 3.0, 1e-9);
  EXPECT_NEAR(g.num("entry0"), 105.0, 1e-9);
  EXPECT_NEAR(g.num("entry1"), 50.0, 1e-9);
  EXPECT_NEAR(g.num("mark0"), 108.5, 1e-9);
  EXPECT_NEAR(g.num("mark1"), 52.0, 1e-9);
  EXPECT_NEAR(g.num("row0"), 7.0, 1e-9);
  EXPECT_NEAR(g.num("row1"), -6.0, 1e-9);
  EXPECT_EQ(g.num("flatUnrealized"), 0.0);
  EXPECT_NEAR(g.num("flatEquityGap"), 0.0, 1e-9);
  EXPECT_EQ(g.num("flatOpen"), 0.0);
  EXPECT_NEAR(g.num("unmarked"), 4.0, 1e-9);
}

// Engine.run replays every loaded symbol's bars merged in time order. A
// position still open when the signals run out is valued at the last close
// the run replayed for its symbol -- the latest bar in time, not the last
// row loaded -- in unrealizedPnl, and finalEquity = initialCapital + netPnl
// + unrealizedPnl. Mirrors the Engine.run block of
// node/test/test_backtest_open_position_at_end.js.
TEST(JsIntegrationTest, EngineRunValuesTheOpenPositionAtTheLastClose)
{
  const auto rows = [](const std::vector<std::pair<int64_t, double>>& bars)
  {
    // open, high and low differ from the close, so a mark taken from any of
    // them shows.
    std::string out = "timestamp,open,high,low,close,volume\n";
    for (const auto& [ts, close] : bars)
    {
      out += std::to_string(ts) + "," + std::to_string(close - 0.5) + "," +
             std::to_string(close + 1.0) + "," + std::to_string(close - 1.0) + "," +
             std::to_string(close) + ",10.0\n";
    }
    return out;
  };
  constexpr int64_t T0 = 1767225600;
  TempCsvFile single(rows({{T0, 100.0}, {T0 + 60, 102.0}, {T0 + 120, 104.0}, {T0 + 180, 107.0}, {T0 + 240, 110.0}}));
  // A on the minute, B on the half minute; B's last bar comes after A's.
  TempCsvFile symA(rows({{T0, 100.0}, {T0 + 60, 101.0}, {T0 + 120, 102.0}, {T0 + 180, 103.0}}));
  // A's rows out of time order: the last row (close 102) is not its latest
  // bar (close 103).
  TempCsvFile symAShuffled(
      rows({{T0, 100.0}, {T0 + 180, 103.0}, {T0 + 60, 101.0}, {T0 + 120, 102.0}}));
  TempCsvFile symB(rows({{T0 + 30, 50.0}, {T0 + 90, 51.0}, {T0 + 150, 52.0}, {T0 + 210, 53.0}, {T0 + 270, 54.0}}));

  TempJsFile script("var SINGLE = \"" + single.path() + "\";\n" +
                    "var A_PATH = \"" + symA.path() + "\";\n" +
                    "var A_SHUFFLED = \"" + symAShuffled.path() + "\";\n" +
                    "var B_PATH = \"" + symB.path() + "\";\n" + R"(
    var err = "";
    function gap(s) { return s.finalEquity - (s.initialCapital + s.netPnl + s.unrealizedPnl); }
    function runSingle(fee, first, firstQty, second, secondQty) {
      var e = new Engine(10000.0, fee);
      e.loadCsv(SINGLE);
      var b = e._symbols["__default__"];
      var sb = new SignalBuilder();
      sb[first](b[0].ts, firstQty);
      sb[second](b[2].ts, secondQty);
      return e.run(sb);
    }
    function runPair(aPath, aSig, bSig) {
      var e = new Engine(10000.0, 0.0);
      e.loadCsv(aPath, "A");
      e.loadCsv(B_PATH, "B");
      var sb = new SignalBuilder();
      sb[aSig](e._symbols["A"][0].ts, 1.0, "A");
      sb[bSig[0]](e._symbols["B"][0].ts, bSig[1], "B");
      return e.run(sb);
    }
    var longTrades = -1, longTotalPnl = NaN, longUnrealized = NaN, longGap = NaN,
        longCapitalGap = NaN;
    var shortTrades = -1, shortTotalPnl = NaN, shortUnrealized = NaN, shortGap = NaN;
    var feeUnrealized = NaN, feeFees = NaN, feeGap = NaN;
    var flatTrades = -1, flatUnrealized = NaN, flatEquityGap = NaN;
    var pairTrades = -1, pairUnrealized = NaN, pairGap = NaN;
    var shuffledUnrealized = NaN, shuffledGap = NaN;
    try {
      // Buys 2 on bar 0 (100), sells 1 on bar 2 (104), holds 1 to the last
      // close, 110.
      var l = runSingle(0.0, "buy", 2.0, "sell", 1.0);
      longTrades = l.totalTrades; longTotalPnl = l.totalPnl;
      longUnrealized = l.unrealizedPnl; longGap = gap(l);
      longCapitalGap = l.finalCapital - (l.initialCapital + l.netPnl);

      var s = runSingle(0.0, "sell", 2.0, "buy", 1.0);
      shortTrades = s.totalTrades; shortTotalPnl = s.totalPnl;
      shortUnrealized = s.unrealizedPnl; shortGap = gap(s);

      var f = runSingle(0.001, "buy", 2.0, "sell", 1.0);
      feeUnrealized = f.unrealizedPnl; feeFees = f.totalFees; feeGap = gap(f);

      var e = new Engine(10000.0, 0.0);
      e.loadCsv(SINGLE);
      var b = e._symbols["__default__"];
      var sb = new SignalBuilder();
      sb.buy(b[0].ts, 1.0);
      sb.sell(b[3].ts, 1.0);
      var fl = e.run(sb);
      flatTrades = fl.totalTrades; flatUnrealized = fl.unrealizedPnl;
      flatEquityGap = fl.finalEquity - fl.finalCapital;

      // Long 1 A @ 100, short 2 B @ 50.
      var p = runPair(A_PATH, "buy", ["sell", 2.0]);
      pairTrades = p.totalTrades; pairUnrealized = p.unrealizedPnl; pairGap = gap(p);

      // Long 1 A @ 100, long 1 B @ 50.
      var q = runPair(A_SHUFFLED, "buy", ["buy", 1.0]);
      shuffledUnrealized = q.unrealizedPnl; shuffledGap = gap(q);
    } catch (ex) {
      err = String(ex);
    }
  )");
  SymbolRegistry registry;
  LrvxJsStrategy jsStrat(script.path(), registry);
  JsGlobals g(jsStrat);

  EXPECT_EQ(g.str("err"), "");

  EXPECT_EQ(g.num("longTrades"), 1.0);
  EXPECT_NEAR(g.num("longTotalPnl"), 4.0, 1e-9) << "the closed unit, 104 - 100";
  EXPECT_NEAR(g.num("longUnrealized"), 10.0, 1e-9)
      << "the open unit marked at the last close, 110 - 100; 4 means it was valued at its "
         "last fill";
  EXPECT_NEAR(g.num("longGap"), 0.0, 1e-9);
  EXPECT_NEAR(g.num("longCapitalGap"), 0.0, 1e-9) << "finalCapital leaves the open unit out";

  EXPECT_EQ(g.num("shortTrades"), 1.0);
  EXPECT_NEAR(g.num("shortTotalPnl"), -4.0, 1e-9);
  EXPECT_NEAR(g.num("shortUnrealized"), -10.0, 1e-9) << "short 1 @ 100 marked at 110";
  EXPECT_NEAR(g.num("shortGap"), 0.0, 1e-9);

  EXPECT_NEAR(g.num("feeUnrealized"), 10.0, 1e-9) << "no exit fee taken from the open unit";
  EXPECT_GT(g.num("feeFees"), 0.0);
  EXPECT_NEAR(g.num("feeGap"), 0.0, 1e-9);

  EXPECT_EQ(g.num("flatTrades"), 1.0);
  EXPECT_EQ(g.num("flatUnrealized"), 0.0);
  EXPECT_NEAR(g.num("flatEquityGap"), 0.0, 1e-9) << "flat: finalEquity == finalCapital";

  EXPECT_EQ(g.num("pairTrades"), 0.0);
  EXPECT_NEAR(g.num("pairUnrealized"), 3.0 - 8.0, 1e-9)
      << "A at its last close 103 (+3), B at 54 (-8); marking both at the last bar "
         "replayed (54) would give A -46";
  EXPECT_NEAR(g.num("pairGap"), 0.0, 1e-9);

  EXPECT_NEAR(g.num("shuffledUnrealized"), 3.0 + 4.0, 1e-9)
      << "A at 103, its latest bar, not 102, its last row; B at 54";
  EXPECT_NEAR(g.num("shuffledGap"), 0.0, 1e-9);
}

// ============================================================
// Recording into a directory that already holds a recording, and events that
// did not reach the disk
// ============================================================

namespace
{

class JsRecorderDirectoryTest : public ::testing::Test
{
 protected:
  void SetUp() override
  {
    _dir = std::filesystem::temp_directory_path() /
           ("lrvx_test_qjs_recorder_" + std::to_string(std::random_device{}()));
    std::filesystem::create_directories(_dir);
    _script = std::make_unique<TempJsFile>("var tapeDir = '" + _dir.generic_string() + "';" + R"(
      function recorder(exchange) {
        return new BinaryLogRecorderHook(tapeDir, 4, 0, 'none', exchange || 'bybit', 'perpetual');
      }
      function start(hook) { __lrvx_recorder_on_start(hook._asRecorderHandle()); }
      function stop(hook) { __lrvx_recorder_on_stop(hook._asRecorderHandle()); }
      function trades(hook, symbolId, prices, second) {
        prices.forEach(function (price, i) {
          __lrvx_recorder_on_trade(hook._asRecorderHandle(), symbolId, price, 1, true,
                                   (second * 1000 + i) * 1000000);
        });
      }
      function said(call) {
        try { call(); } catch (e) { return e instanceof Error ? e.message : 'not an Error'; }
        return '';
      }
      function has(text, words) {
        return words.every(function (word) { return text.indexOf(word) >= 0; });
      }
      function tape() {
        var reader = new MergedTapeReader([tapeDir]);
        var names = {};
        reader.symbolTable().forEach(function (s) { names[s.globalId] = s.name; });
        var prices = {};
        reader.readTrades().forEach(function (t) {
          var name = names[t.symbolId];
          (prices[name] = prices[name] || []).push(t.price);
        });
        reader.destroy();
        return Object.keys(prices).sort().map(function (name) {
          return name + ' ' + prices[name].join(',');
        }).join('; ');
      }
    )");
    _strat = std::make_unique<LrvxJsStrategy>(_script->path(), _registry);
  }
  void TearDown() override
  {
    _strat.reset();
    std::filesystem::remove_all(_dir);
  }

  bool eval(const std::string& code)
  {
    return _strat->engine().eval(code);
  }
  std::string str(const char* name) { return JsGlobals(*_strat).str(name); }
  std::optional<replay::RecordingMetadata> metadata() const
  {
    return replay::RecordingMetadata::load(replay::RecordingMetadata::metadataPath(_dir));
  }

  std::filesystem::path _dir;
  std::unique_ptr<TempJsFile> _script;
  SymbolRegistry _registry;
  std::unique_ptr<LrvxJsStrategy> _strat;
};

#ifndef _WIN32

// No file of this process can grow past the limit, as on a full disk. A test
// log can be a file as well, so the assertions wait until the limit is gone.
class FileSizeCap
{
 public:
  explicit FileSizeCap(rlim_t bytes)
  {
    _oldHandler = std::signal(SIGXFSZ, SIG_IGN);
    getrlimit(RLIMIT_FSIZE, &_old);
    rlimit capped = _old;
    capped.rlim_cur = bytes;
    _set = setrlimit(RLIMIT_FSIZE, &capped) == 0;
  }
  ~FileSizeCap()
  {
    setrlimit(RLIMIT_FSIZE, &_old);
    std::signal(SIGXFSZ, _oldHandler);
  }
  FileSizeCap(const FileSizeCap&) = delete;
  FileSizeCap& operator=(const FileSizeCap&) = delete;
  bool set() const { return _set; }

 private:
  rlimit _old{};
  void (*_oldHandler)(int){SIG_DFL};
  bool _set{false};
};

#endif

}  // namespace

TEST_F(JsRecorderDirectoryTest, ASecondRecordingAddsToTheFirst)
{
  ASSERT_TRUE(eval(R"(
    var first = recorder();
    first.addSymbol(1, 'BTCUSDT', 'BTC', 'USDT', 2, 6);
    start(first);
    trades(first, 1, [100, 101, 102], 1);
    stop(first);
    first.destroy();
    var second = recorder();
    second.addSymbol(2, 'ETHUSDT', 'ETH', 'USDT', 2, 6);
    start(second);
    trades(second, 2, [200, 201], 2);
    stop(second);
    second.destroy();
    var got = tape();
  )"));
  EXPECT_EQ(str("got"), "BTCUSDT 100,101,102; ETHUSDT 200,201");
  const auto file = metadata();
  ASSERT_TRUE(file.has_value());
  EXPECT_EQ(file->total_trades, 5u);
  EXPECT_EQ(file->total_book_updates, 0u);
}

TEST_F(JsRecorderDirectoryTest, WhatDoesNotFitIsRefusedAndTheRecordingGoesOn)
{
  ASSERT_TRUE(eval(R"(
    var first = recorder();
    first.addSymbol(1, 'BTCUSDT', 'BTC', 'USDT', 2, 6);
    start(first);
    trades(first, 1, [100, 101, 102], 1);
    stop(first);
    first.destroy();

    var otherVenue = said(function () { recorder('binance').destroy(); });
    var second = recorder();
    var otherName = said(function () { second.addSymbol(1, 'ETHUSDT', 'ETH', 'USDT', 2, 6); });
    second.addSymbol(2, 'ETHUSDT', 'ETH', 'USDT', 2, 6);
    start(second);
    trades(second, 2, [200], 2);
    var whileRunning = said(function () { second.addSymbol(1, 'SOLUSDT', 'SOL', 'USDT', 2, 6); });
    var ownId = said(function () { second.addSymbol(2, 'XRPUSDT', 'XRP', 'USDT', 2, 6); });
    trades(second, 2, [201], 3);
    stop(second);
    second.destroy();

    var venueOk = has(otherVenue, [tapeDir, 'metadata.json', 'bybit', 'binance']);
    var nameOk = has(otherName, [tapeDir, 'metadata.json', 'BTCUSDT', 'ETHUSDT']);
    var runningOk = has(whileRunning, [tapeDir, 'metadata.json', 'BTCUSDT', 'SOLUSDT']);
    var ownOk = has(ownId, ['ETHUSDT', 'XRPUSDT']);
    var got = tape();
  )"));
  EXPECT_EQ(str("venueOk"), "true") << "the constructor said: '" << str("otherVenue") << "'";
  EXPECT_EQ(str("nameOk"), "true") << "addSymbol said: '" << str("otherName") << "'";
  EXPECT_EQ(str("runningOk"), "true") << "addSymbol said: '" << str("whileRunning") << "'";
  EXPECT_EQ(str("ownOk"), "true") << "addSymbol said: '" << str("ownId") << "'";
  EXPECT_EQ(str("got"), "BTCUSDT 100,101,102; ETHUSDT 200,201");
}

TEST_F(JsRecorderDirectoryTest, TheMetadataIsThereWhileTheRecordingRuns)
{
  ASSERT_TRUE(eval(R"(
    var hook = recorder();
    hook.addSymbol(1, 'BTCUSDT', 'BTC', 'USDT', 2, 6);
    start(hook);
    trades(hook, 1, [100, 101], 1);
  )"));
  const auto running = metadata();
  ASSERT_TRUE(eval("stop(hook); hook.destroy();"));
  const auto closed = metadata();

  ASSERT_TRUE(running.has_value()) << "no metadata.json after the first trade";
  ASSERT_EQ(running->symbols.size(), 1u);
  EXPECT_EQ(running->symbols[0].name, "BTCUSDT");
  EXPECT_EQ(running->exchange, "bybit");
  EXPECT_TRUE(running->has_trades);
  EXPECT_EQ(running->total_trades, 0u) << "not known before the end";
  EXPECT_EQ(running->recording_end, "");
  ASSERT_TRUE(closed.has_value());
  EXPECT_EQ(closed->total_trades, 2u);
  EXPECT_NE(closed->recording_end, "");
}

TEST_F(JsRecorderDirectoryTest, StopAndStartGoesOnInTheSameDirectory)
{
  ASSERT_TRUE(eval(R"(
    var hook = recorder();
    hook.addSymbol(1, 'BTCUSDT', 'BTC', 'USDT', 2, 6);
    start(hook);
    trades(hook, 1, [100, 101], 1);
    stop(hook);
    hook.addSymbol(2, 'ETHUSDT', 'ETH', 'USDT', 2, 6);
    start(hook);
    trades(hook, 2, [200, 201, 202], 2);
    stop(hook);
    var st = hook.stats();
    var stats = [st.tradesWritten, st.bookUpdatesWritten, st.segmentsCreated, st.errors].join(' ');
    var kind = typeof st.errors;
    hook.destroy();
    var got = tape();
  )"));
  EXPECT_EQ(str("got"), "BTCUSDT 100,101; ETHUSDT 200,201,202");
  EXPECT_EQ(str("stats"), "5 0 2 0") << "trades, book updates, segments and errors of both runs";
  EXPECT_EQ(str("kind"), "number");
  const auto file = metadata();
  ASSERT_TRUE(file.has_value());
  EXPECT_EQ(file->total_trades, 5u);
}

#ifndef _WIN32

TEST_F(JsRecorderDirectoryTest, TheWriterThrowsWhenTradesAreLost)
{
  ASSERT_TRUE(eval(R"(
    var writer = new DataWriter(tapeDir, 4, 0);
    function write() {
      for (var i = 0; i < 100; i++) writer.writeTrade(i + 1, i + 1, 100 + i, 1, i + 1, 1, true);
    }
    function lose() {
      write();
      return ['flush', 'flush', 'close', 'close'].map(function (name) {
        return said(function () { writer[name](); });
      });
    }
  )"));
  bool capped = false;
  bool ran = false;
  {
    FileSizeCap cap(1000);
    capped = cap.set();
    ran = eval("var messages = lose();");
  }
  if (!capped)
  {
    GTEST_SKIP() << "no limit on the size of a file here";
  }
  ASSERT_TRUE(ran);
  ASSERT_TRUE(eval(R"(
    var allSay = messages.every(function (m) { return has(m, [tapeDir, '.lrvx']); });
    var all = JSON.stringify(messages);
    var segments = writer.stats().segmentsCreated;
    var destroyed = said(function () { writer.destroy(); });
  )"));
  EXPECT_EQ(str("allSay"), "true") << "flush, flush, close, close said: " << str("all");
  EXPECT_EQ(str("segments"), "1");
  EXPECT_EQ(str("destroyed"), "");
}

TEST_F(JsRecorderDirectoryTest, TheRecorderCountsWhatItLost)
{
  ASSERT_TRUE(eval(R"(
    var hook = recorder();
    hook.addSymbol(1, 'BTCUSDT', 'BTC', 'USDT', 2, 6);
    var prices = [];
    for (var i = 0; i < 100; i++) prices.push(100 + i);
  )"));
  bool capped = false;
  bool ran = false;
  {
    FileSizeCap cap(1000);
    capped = cap.set();
    ran = eval("start(hook); trades(hook, 1, prices, 1); stop(hook);");
  }
  if (!capped)
  {
    GTEST_SKIP() << "no limit on the size of a file here";
  }
  EXPECT_TRUE(ran) << "stopping a recorder that lost trades does not throw";
  ASSERT_TRUE(eval(R"(
    var errors = hook.stats().errors;
    var counted = typeof errors === 'number' && errors >= 1;
    hook.destroy();
  )"));
  EXPECT_EQ(str("counted"), "true") << "errors: " << str("errors");
}

#endif
