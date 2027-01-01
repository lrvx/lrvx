#pragma once

#include <pybind11/numpy.h>
#include <pybind11/pybind11.h>

#include <pybind11/stl.h>
#include "bindings_common.h"
#include "graph_bindings.h"
#include "lrvx/error/lrvx_error.h"
#include "series_arg.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <optional>
#include <string>

#include "lrvx/indicator/adf.h"
#include "lrvx/indicator/adx.h"
#include "lrvx/indicator/aroon.h"
#include "lrvx/indicator/atr.h"
#include "lrvx/indicator/autocorrelation.h"
#include "lrvx/indicator/bollinger.h"
#include "lrvx/indicator/cci.h"
#include "lrvx/indicator/chop.h"
#include "lrvx/indicator/cmo.h"
#include "lrvx/indicator/correlation.h"
#include "lrvx/indicator/cvd.h"
#include "lrvx/indicator/dema.h"
#include "lrvx/indicator/donchian.h"
#include "lrvx/indicator/ema.h"
#include "lrvx/indicator/highest.h"
#include "lrvx/indicator/hma.h"
#include "lrvx/indicator/hurst.h"
#include "lrvx/indicator/ichimoku.h"
#include "lrvx/indicator/kama.h"
#include "lrvx/indicator/keltner.h"
#include "lrvx/indicator/kurtosis.h"
#include "lrvx/indicator/lowest.h"
#include "lrvx/indicator/macd.h"
#include "lrvx/indicator/obv.h"
#include "lrvx/indicator/params.h"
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
#include "lrvx/indicator/vwap.h"
#include "lrvx/indicator/wma.h"

namespace py = pybind11;

namespace
{
// checkSameSize lives in bindings_common.h (included above) now that
// aggregator_bindings.h, optimizer_bindings.h, profile_bindings.h,
// book_bindings.h, and composite_book_bindings.h need the same length
// check this file already had.

// VWAP is not a registry row, so its window has no entry in
// lrvx/indicator/params.h; a zero window is refused here the same way.
inline void checkPeriodPositive(size_t period, const char* name)
{
  if (period == 0)
  {
    throw lrvx::LrvxError("E_IND_001", std::string(name) + ": period must be > 0, got 0.");
  }
}

// A registry indicator built from a binding's arguments. The C++ classes
// accept any period and answer NaN for a window they cannot fill; a binding
// refuses the arguments instead (E_IND_001), with the floors of
// lrvx/indicator/params.h, so a call with period 0 fails rather than
// returning an all-NaN array.
template <typename T, typename... A>
T checkedIndicator(const char* row, A... args)
{
  lrvx::indicator::requireArgs(row, args...);
  return T(args...);
}

// py::init for a registry class, with the same check.
template <typename T, typename... A>
auto checkedInit(const char* row)
{
  return py::init(
      [row](A... args)
      {
        lrvx::indicator::requireArgs(row, args...);
        return new T(args...);
      });
}

using contiguous_double = py::array_t<double, py::array::c_style | py::array::forcecast>;
using contiguous_int8 = py::array_t<int8_t, py::array::c_style | py::array::forcecast>;
using contiguous_uint8 = py::array_t<uint8_t, py::array::c_style | py::array::forcecast>;

template <typename Indicator>
py::array_t<double> computeSingle(const Indicator& ind, contiguous_double input)
{
  auto buf = input.request();
  auto* ptr = static_cast<const double*>(buf.ptr);
  size_t n = buf.shape[0];

  py::array_t<double> result(n);
  auto out = result.mutable_data();
  {
    py::gil_scoped_release release;
    ind.compute(std::span<const double>(ptr, n), std::span<double>(out, n));
  }
  return result;
}

// Optional<float> wrapper used by streaming indicator bindings: returns
// std::nullopt when the indicator is not yet ready (`value()` is NaN).
// pybind11 maps std::optional<double> to `Optional[float]` in stubs, so
// the type checker sees the real return shape instead of `Any`.
inline std::optional<double> optFloat(double v)
{
  return std::isnan(v) ? std::nullopt : std::optional<double>{v};
}

// ── Helper templates: bind a C++ indicator class with both compute() and
// streaming methods (update/value/ready/reset) on the same Python type.
// One indicator class → one Python type → both APIs on the same instance.

template <typename T>
auto bindSingleIndicator(py::module_& m, const char* name)
{
  py::class_<T> cls(m, name);
  singleIndicatorTypes()[reinterpret_cast<const PyTypeObject*>(cls.ptr())] =
      [](lrvx::indicator::IndicatorGraph& graph, const std::string& node, py::handle indicator,
         lrvx::indicator::BarField source)
  { graph.addIndicator(node, indicator.cast<const T&>(), source); };
  return cls
      .def("compute", [](const T& self, lrvx_py::Series<double, "input"> arr)
           {
             auto buf = arr.request();
             auto* p = static_cast<const double*>(buf.ptr);
             size_t n = buf.shape[0];
             std::vector<double> result;
             {
               py::gil_scoped_release release;
               result = self.compute(std::span<const double>(p, n));
             }
             py::array_t<double> out(result.size());
             fillArray(out.mutable_data(), result.data(), result.size());
             return out; }, py::arg("input"))
      .def("update", [](T& self, double v) -> std::optional<double>
           { self.update(v); return optFloat(self.value()); }, py::arg("value"))
      .def("reset", &T::reset)
      .def_property_readonly("value", [](const T& self)
                             { return optFloat(self.value()); })
      .def_property_readonly("ready", [](const T& self)
                             { return self.ready(); })
      .def_property_readonly("count", [](const T& self)
                             { return self.count(); });
}

template <typename T>
auto bindBarIndicator(py::module_& m, const char* name)
{
  return py::class_<T>(m, name)
      .def("compute", [](const T& self, lrvx_py::Series<double, "high"> high, lrvx_py::Series<double, "low"> low, lrvx_py::Series<double, "close"> close)
           {
             size_t n = high.request().shape[0];
             checkSameSize(n, low.request().shape[0], "high and low size");
             checkSameSize(n, close.request().shape[0], "high and close size");
             auto* h = high.data();
             auto* l = low.data();
             auto* c = close.data();
             std::vector<double> result;
             {
               py::gil_scoped_release release;
               result = self.compute(std::span<const double>(h, n),
                                     std::span<const double>(l, n),
                                     std::span<const double>(c, n));
             }
             py::array_t<double> out(result.size());
             fillArray(out.mutable_data(), result.data(), result.size());
             return out; }, py::arg("high"), py::arg("low"), py::arg("close"))
      .def("update", [](T& self, double high, double low, double close) -> std::optional<double>
           { self.update(high, low, close); return optFloat(self.value()); }, py::arg("high"), py::arg("low"), py::arg("close"))
      .def("reset", &T::reset)
      .def_property_readonly("value", [](const T& self)
                             { return optFloat(self.value()); })
      .def_property_readonly("ready", [](const T& self)
                             { return self.ready(); })
      .def_property_readonly("count", [](const T& self)
                             { return self.count(); });
}

template <typename T>
auto bindHighLowIndicator(py::module_& m, const char* name)
{
  return py::class_<T>(m, name)
      .def("compute", [](const T& self, lrvx_py::Series<double, "high"> high, lrvx_py::Series<double, "low"> low)
           {
             size_t n = high.request().shape[0];
             checkSameSize(n, low.request().shape[0], "high and low size");
             auto* h = high.data();
             auto* l = low.data();
             std::vector<double> result;
             {
               py::gil_scoped_release release;
               result = self.compute(std::span<const double>(h, n),
                                     std::span<const double>(l, n));
             }
             py::array_t<double> out(result.size());
             fillArray(out.mutable_data(), result.data(), result.size());
             return out; }, py::arg("high"), py::arg("low"))
      .def("update", [](T& self, double high, double low) -> std::optional<double>
           { self.update(high, low); return optFloat(self.value()); }, py::arg("high"), py::arg("low"))
      .def("reset", &T::reset)
      .def_property_readonly("value", [](const T& self)
                             { return optFloat(self.value()); })
      .def_property_readonly("ready", [](const T& self)
                             { return self.ready(); })
      .def_property_readonly("count", [](const T& self)
                             { return self.count(); });
}

template <typename T>
auto bindOhlcIndicator(py::module_& m, const char* name)
{
  return py::class_<T>(m, name)
      .def("compute", [](const T& self, lrvx_py::Series<double, "open"> open, lrvx_py::Series<double, "high"> high, lrvx_py::Series<double, "low"> low, lrvx_py::Series<double, "close"> close)
           {
             size_t n = open.request().shape[0];
             checkSameSize(n, high.request().shape[0], "ohlc size");
             checkSameSize(n, low.request().shape[0], "ohlc size");
             checkSameSize(n, close.request().shape[0], "ohlc size");
             auto* o = open.data();
             auto* h = high.data();
             auto* l = low.data();
             auto* c = close.data();
             std::vector<double> result;
             {
               py::gil_scoped_release release;
               result = self.compute(std::span<const double>(o, n),
                                     std::span<const double>(h, n),
                                     std::span<const double>(l, n),
                                     std::span<const double>(c, n));
             }
             py::array_t<double> out(result.size());
             fillArray(out.mutable_data(), result.data(), result.size());
             return out; }, py::arg("open"), py::arg("high"), py::arg("low"), py::arg("close"))
      .def("update", [](T& self, double open, double high, double low, double close) -> std::optional<double>
           { self.update(open, high, low, close); return optFloat(self.value()); }, py::arg("open"), py::arg("high"), py::arg("low"), py::arg("close"))
      .def("reset", &T::reset)
      .def_property_readonly("value", [](const T& self)
                             { return optFloat(self.value()); })
      .def_property_readonly("ready", [](const T& self)
                             { return self.ready(); })
      .def_property_readonly("count", [](const T& self)
                             { return self.count(); });
}

template <typename T>
auto bindPairIndicator(py::module_& m, const char* name)
{
  return py::class_<T>(m, name)
      .def("compute", [](const T& self, lrvx_py::Series<double, "x"> x, lrvx_py::Series<double, "y"> y)
           {
             size_t n = x.request().shape[0];
             checkSameSize(n, y.request().shape[0], "x and y size");
             auto* xp = x.data();
             auto* yp = y.data();
             std::vector<double> result;
             {
               py::gil_scoped_release release;
               result = self.compute(std::span<const double>(xp, n),
                                     std::span<const double>(yp, n));
             }
             py::array_t<double> out(result.size());
             fillArray(out.mutable_data(), result.data(), result.size());
             return out; }, py::arg("x"), py::arg("y"))
      .def("update", [](T& self, double x, double y) -> std::optional<double>
           { self.update(x, y); return optFloat(self.value()); }, py::arg("x"), py::arg("y"))
      .def("reset", &T::reset)
      .def_property_readonly("value", [](const T& self)
                             { return optFloat(self.value()); })
      .def_property_readonly("ready", [](const T& self)
                             { return self.ready(); })
      .def_property_readonly("count", [](const T& self)
                             { return self.count(); });
}

}  // namespace

inline void bindIndicators(py::module_& m)
{
  m.def(
      "ema", [](lrvx_py::Series<double, "input"> input, size_t period)
      { return computeSingle(checkedIndicator<lrvx::indicator::EMA>("ema", period), input); },
      py::arg("input"), py::arg("period"));

  m.def(
      "sma", [](lrvx_py::Series<double, "input"> input, size_t period)
      { return computeSingle(checkedIndicator<lrvx::indicator::SMA>("sma", period), input); },
      py::arg("input"), py::arg("period"));

  m.def(
      "highest", [](lrvx_py::Series<double, "input"> input, size_t period)
      { return computeSingle(checkedIndicator<lrvx::indicator::Highest>("highest", period), input); },
      py::arg("input"), py::arg("period"),
      "The highest of the last `period` inputs, the current one included. NaN until "
      "`period` inputs are in, and for every window a NaN input sits in.");

  m.def(
      "lowest", [](lrvx_py::Series<double, "input"> input, size_t period)
      { return computeSingle(checkedIndicator<lrvx::indicator::Lowest>("lowest", period), input); },
      py::arg("input"), py::arg("period"),
      "The lowest of the last `period` inputs, the current one included. NaN until "
      "`period` inputs are in, and for every window a NaN input sits in.");

  m.def(
      "rsi", [](lrvx_py::Series<double, "input"> input, size_t period)
      { return computeSingle(checkedIndicator<lrvx::indicator::RSI>("rsi", period), input); },
      py::arg("input"), py::arg("period"));

  m.def(
      "atr",
      [](lrvx_py::Series<double, "high"> high, lrvx_py::Series<double, "low"> low, lrvx_py::Series<double, "close"> close,
         size_t period) -> py::array_t<double>
      {
        size_t n = high.request().shape[0];
        checkSameSize(n, low.request().shape[0], "high and low must have same size");
        checkSameSize(n, close.request().shape[0], "high and close must have same size");
        auto* h = high.data();
        auto* l = low.data();
        auto* c = close.data();
        py::array_t<double> result(n);
        auto* o = result.mutable_data();
        {
          py::gil_scoped_release release;
          checkedIndicator<lrvx::indicator::ATR>("atr", period).compute(std::span<const double>(h, n), std::span<const double>(l, n), std::span<const double>(c, n), std::span<double>(o, n));
        }
        return result;
      },
      py::arg("high"), py::arg("low"), py::arg("close"), py::arg("period"));

  m.def(
      "macd",
      [](lrvx_py::Series<double, "input"> input, size_t fast, size_t slow, size_t signal) -> py::dict
      {
        size_t n = input.request().shape[0];
        auto* inp = input.data();
        py::array_t<double> line(n), sig(n), hist(n);
        auto* lp = line.mutable_data();
        auto* sp = sig.mutable_data();
        auto* hp = hist.mutable_data();
        {
          py::gil_scoped_release release;
          checkedIndicator<lrvx::indicator::MACD>("macd", fast, slow, signal)
              .compute(std::span<const double>(inp, n),
                       std::span<double>(lp, n), std::span<double>(sp, n), std::span<double>(hp, n));
        }
        py::dict d;
        d["line"] = line;
        d["signal"] = sig;
        d["histogram"] = hist;
        return d;
      },
      py::arg("input"), py::arg("fast") = 12, py::arg("slow") = 26, py::arg("signal") = 9);

  m.def(
      "slope", [](lrvx_py::Series<double, "input"> input, size_t length)
      { return computeSingle(checkedIndicator<lrvx::indicator::Slope>("slope", length), input); },
      py::arg("input"), py::arg("length") = 1);

  m.def(
      "kama", [](lrvx_py::Series<double, "input"> input, size_t period)
      { return computeSingle(checkedIndicator<lrvx::indicator::KAMA>("kama", period, size_t{2}, size_t{30}), input); },
      py::arg("input"), py::arg("period") = 10);

  m.def(
      "obv",
      [](lrvx_py::Series<double, "close"> close, lrvx_py::Series<double, "volume"> volume) -> py::array_t<double>
      {
        size_t n = close.request().shape[0];
        checkSameSize(n, volume.request().shape[0], "close and volume must have same size");
        auto* c = close.data();
        auto* v = volume.data();
        py::array_t<double> result(n);
        auto* o = result.mutable_data();
        {
          py::gil_scoped_release release;
          lrvx::indicator::OBV().compute(
              std::span<const double>(c, n), std::span<const double>(v, n), std::span<double>(o, n));
        }
        return result;
      },
      py::arg("close"), py::arg("volume"));

  m.def(
      "adx",
      [](lrvx_py::Series<double, "high"> high, lrvx_py::Series<double, "low"> low, lrvx_py::Series<double, "close"> close,
         size_t period) -> py::dict
      {
        size_t n = high.request().shape[0];
        checkSameSize(n, low.request().shape[0], "arrays must have same size");
        checkSameSize(n, close.request().shape[0], "arrays must have same size");
        auto* h = high.data();
        auto* l = low.data();
        auto* c = close.data();
        lrvx::indicator::AdxResult result;
        {
          py::gil_scoped_release release;
          result = checkedIndicator<lrvx::indicator::ADX>("adx", period).compute(std::span<const double>(h, n), std::span<const double>(l, n), std::span<const double>(c, n));
        }
        py::array_t<double> adx_out(n), pdi(n), ndi(n);
        fillArray(adx_out.mutable_data(), result.adx.data(), n);
        fillArray(pdi.mutable_data(), result.plus_di.data(), n);
        fillArray(ndi.mutable_data(), result.minus_di.data(), n);
        py::dict d;
        d["adx"] = adx_out;
        d["plus_di"] = pdi;
        d["minus_di"] = ndi;
        return d;
      },
      py::arg("high"), py::arg("low"), py::arg("close"), py::arg("period") = 14);

  m.def(
      "chop",
      [](lrvx_py::Series<double, "high"> high, lrvx_py::Series<double, "low"> low, lrvx_py::Series<double, "close"> close,
         size_t period) -> py::array_t<double>
      {
        size_t n = high.request().shape[0];
        checkSameSize(n, low.request().shape[0], "arrays must have same size");
        checkSameSize(n, close.request().shape[0], "arrays must have same size");
        auto* h = high.data();
        auto* l = low.data();
        auto* c = close.data();
        std::vector<double> result;
        {
          py::gil_scoped_release release;
          result = checkedIndicator<lrvx::indicator::CHOP>("chop", period).compute(std::span<const double>(h, n), std::span<const double>(l, n), std::span<const double>(c, n));
        }
        py::array_t<double> out(n);
        fillArray(out.mutable_data(), result.data(), n);
        return out;
      },
      py::arg("high"), py::arg("low"), py::arg("close"), py::arg("period") = 14);

  m.def(
      "bollinger",
      [](lrvx_py::Series<double, "input"> input, size_t period, double stddev) -> py::dict
      {
        size_t n = input.request().shape[0];
        auto* inp = input.data();
        lrvx::indicator::BollingerResult result;
        {
          py::gil_scoped_release release;
          result = checkedIndicator<lrvx::indicator::Bollinger>("bollinger", period, stddev)
                       .compute(std::span<const double>(inp, n));
        }
        py::array_t<double> upper(n), middle(n), lower(n);
        fillArray(upper.mutable_data(), result.upper.data(), n);
        fillArray(middle.mutable_data(), result.middle.data(), n);
        fillArray(lower.mutable_data(), result.lower.data(), n);
        py::dict d;
        d["upper"] = upper;
        d["middle"] = middle;
        d["lower"] = lower;
        return d;
      },
      py::arg("input"), py::arg("period") = 20, py::arg("stddev") = 2.0);

  m.def(
      "bar_returns",
      [](lrvx_py::Series<int8_t, "signal_long"> signal_long, lrvx_py::Series<int8_t, "signal_short"> signal_short,
         lrvx_py::Series<double, "log_returns"> log_returns) -> py::array_t<double>
      {
        size_t n = signal_long.request().shape[0];
        checkSameSize(n, signal_short.request().shape[0], "signal_long and signal_short size");
        checkSameSize(n, log_returns.request().shape[0], "signal_long and log_returns size");
        auto* sl = signal_long.data();
        auto* ss = signal_short.data();
        auto* lr = log_returns.data();
        py::array_t<double> out(n);
        if (n == 0)
        {
          return out;
        }
        auto* o = out.mutable_data();
        o[0] = 0.0;
        for (size_t i = 1; i < n; ++i)
        {
          o[i] = static_cast<double>(sl[i - 1] + ss[i - 1]) * lr[i];
        }
        return out;
      },
      py::arg("signal_long"), py::arg("signal_short"), py::arg("log_returns"));

  m.def(
      "trade_pnl",
      [](lrvx_py::Series<int8_t, "signal_long"> signal_long, lrvx_py::Series<int8_t, "signal_short"> signal_short,
         lrvx_py::Series<double, "log_returns"> log_returns) -> py::array_t<double>
      {
        size_t n = signal_long.request().shape[0];
        checkSameSize(n, signal_short.request().shape[0], "signal_long and signal_short size");
        checkSameSize(n, log_returns.request().shape[0], "signal_long and log_returns size");
        auto* sl = signal_long.data();
        auto* ss = signal_short.data();
        auto* lr = log_returns.data();
        std::vector<double> trades;
        double pnl = 0.0;
        int8_t prevPos = 0;
        bool inTrade = false;
        for (size_t i = 1; i < n; ++i)
        {
          int8_t pos = sl[i - 1] + ss[i - 1];
          double ret = static_cast<double>(pos) * lr[i];
          if (pos != prevPos)
          {
            if (inTrade)
            {
              trades.push_back(pnl);
              pnl = 0.0;
            }
            inTrade = (pos != 0);
          }
          if (pos != 0)
          {
            pnl += ret;
          }
          prevPos = pos;
        }
        if (inTrade)
        {
          trades.push_back(pnl);
        }
        py::array_t<double> out(trades.size());
        fillArray(out.mutable_data(), trades.data(), trades.size());
        return out;
      },
      py::arg("signal_long"), py::arg("signal_short"), py::arg("log_returns"));

  m.def(
      "profit_factor",
      [](lrvx_py::Series<double, "returns"> returns) -> double
      {
        size_t n = returns.request().shape[0];
        auto* r = returns.data();
        double pos = 0.0, neg = 0.0;
        for (size_t i = 0; i < n; ++i)
        {
          if (std::isnan(r[i]))
          {
            return std::numeric_limits<double>::quiet_NaN();
          }
          if (r[i] > 0)
          {
            pos += r[i];
          }
          else if (r[i] < 0)
          {
            neg -= r[i];
          }
        }
        return neg > 0 ? pos / neg : (pos > 0 ? 999.0 : 0.0);
      },
      py::arg("returns"));

  m.def(
      "win_rate",
      [](lrvx_py::Series<double, "trade_pnls"> trade_pnls) -> double
      {
        size_t n = trade_pnls.request().shape[0];
        if (n == 0)
        {
          return 0.0;
        }
        auto* p = trade_pnls.data();
        size_t wins = 0;
        for (size_t i = 0; i < n; ++i)
        {
          if (std::isnan(p[i]))
          {
            return std::numeric_limits<double>::quiet_NaN();
          }
          if (p[i] > 0)
          {
            ++wins;
          }
        }
        return static_cast<double>(wins) / n;
      },
      py::arg("trade_pnls"));

  m.def(
      "rma", [](lrvx_py::Series<double, "input"> input, size_t period)
      { return computeSingle(checkedIndicator<lrvx::indicator::RMA>("rma", period), input); },
      py::arg("input"), py::arg("period"));

  m.def(
      "dema", [](lrvx_py::Series<double, "input"> input, size_t period)
      {
        auto buf = input.request();
        size_t n = buf.shape[0];
        auto* ptr = static_cast<const double*>(buf.ptr);
        std::vector<double> result;
        { py::gil_scoped_release r; result = checkedIndicator<lrvx::indicator::DEMA>("dema", period).compute(std::span<const double>(ptr, n)); }
        py::array_t<double> out(n);
        fillArray(out.mutable_data(), result.data(), n);
        return out; },
      py::arg("input"), py::arg("period"));

  m.def(
      "tema", [](lrvx_py::Series<double, "input"> input, size_t period)
      {
        auto buf = input.request();
        size_t n = buf.shape[0];
        auto* ptr = static_cast<const double*>(buf.ptr);
        std::vector<double> result;
        { py::gil_scoped_release r; result = checkedIndicator<lrvx::indicator::TEMA>("tema", period).compute(std::span<const double>(ptr, n)); }
        py::array_t<double> out(n);
        fillArray(out.mutable_data(), result.data(), n);
        return out; },
      py::arg("input"), py::arg("period"));

  m.def(
      "wma", [](lrvx_py::Series<double, "input"> input, size_t period)
      {
        auto buf = input.request();
        size_t n = buf.shape[0];
        auto* ptr = static_cast<const double*>(buf.ptr);
        std::vector<double> result;
        { py::gil_scoped_release r; result = checkedIndicator<lrvx::indicator::WMA>("wma", period).compute(std::span<const double>(ptr, n)); }
        py::array_t<double> out(n);
        fillArray(out.mutable_data(), result.data(), n);
        return out; },
      py::arg("input"), py::arg("period"));

  m.def(
      "hma", [](lrvx_py::Series<double, "input"> input, size_t period)
      {
        auto buf = input.request();
        size_t n = buf.shape[0];
        auto* ptr = static_cast<const double*>(buf.ptr);
        std::vector<double> result;
        { py::gil_scoped_release r; result = checkedIndicator<lrvx::indicator::HMA>("hma", period).compute(std::span<const double>(ptr, n)); }
        py::array_t<double> out(n);
        fillArray(out.mutable_data(), result.data(), n);
        return out; },
      py::arg("input"), py::arg("period"));

  m.def(
      "stochastic",
      [](lrvx_py::Series<double, "high"> high, lrvx_py::Series<double, "low"> low, lrvx_py::Series<double, "close"> close,
         size_t k_period, size_t d_period) -> py::dict
      {
        size_t n = high.request().shape[0];
        checkSameSize(n, low.request().shape[0], "arrays must have same size");
        checkSameSize(n, close.request().shape[0], "arrays must have same size");
        auto* h = high.data();
        auto* l = low.data();
        auto* c = close.data();
        lrvx::indicator::StochasticResult result;
        {
          py::gil_scoped_release r;
          result = checkedIndicator<lrvx::indicator::Stochastic>("stochastic", k_period, d_period).compute(std::span<const double>(h, n), std::span<const double>(l, n), std::span<const double>(c, n));
        }
        py::array_t<double> ko(n), dout(n);
        fillArray(ko.mutable_data(), result.k.data(), n);
        fillArray(dout.mutable_data(), result.d.data(), n);
        py::dict d;
        d["k"] = ko;
        d["d"] = dout;
        return d;
      },
      py::arg("high"), py::arg("low"), py::arg("close"),
      py::arg("k_period") = 14, py::arg("d_period") = 3);

  m.def(
      "aroon",
      [](lrvx_py::Series<double, "high"> high, lrvx_py::Series<double, "low"> low, size_t period) -> py::dict
      {
        size_t n = high.request().shape[0];
        checkSameSize(n, low.request().shape[0], "arrays must have same size");
        auto* h = high.data();
        auto* l = low.data();
        lrvx::indicator::AroonResult result;
        {
          py::gil_scoped_release r;
          result = checkedIndicator<lrvx::indicator::Aroon>("aroon", period).compute(std::span<const double>(h, n), std::span<const double>(l, n));
        }
        py::array_t<double> up(n), down(n), oscillator(n);
        fillArray(up.mutable_data(), result.up.data(), n);
        fillArray(down.mutable_data(), result.down.data(), n);
        fillArray(oscillator.mutable_data(), result.oscillator.data(), n);
        py::dict d;
        d["up"] = up;
        d["down"] = down;
        d["oscillator"] = oscillator;
        return d;
      },
      py::arg("high"), py::arg("low"), py::arg("period"));

  m.def(
      "donchian",
      [](lrvx_py::Series<double, "high"> high, lrvx_py::Series<double, "low"> low, size_t period) -> py::dict
      {
        size_t n = high.request().shape[0];
        checkSameSize(n, low.request().shape[0], "arrays must have same size");
        lrvx::indicator::DonchianResult result;
        {
          py::gil_scoped_release r;
          result = checkedIndicator<lrvx::indicator::Donchian>("donchian", period).compute(std::span<const double>(high.data(), n), std::span<const double>(low.data(), n));
        }
        py::array_t<double> upper(n), middle(n), lower(n);
        fillArray(upper.mutable_data(), result.upper.data(), n);
        fillArray(middle.mutable_data(), result.middle.data(), n);
        fillArray(lower.mutable_data(), result.lower.data(), n);
        py::dict d;
        d["upper"] = upper;
        d["middle"] = middle;
        d["lower"] = lower;
        return d;
      },
      py::arg("high"), py::arg("low"),
      py::arg("period") = 20);

  m.def(
      "keltner",
      [](lrvx_py::Series<double, "high"> high, lrvx_py::Series<double, "low"> low, lrvx_py::Series<double, "close"> close, size_t period, size_t atr_period, double multiplier) -> py::dict
      {
        size_t n = high.request().shape[0];
        checkSameSize(n, low.request().shape[0], "arrays must have same size");
        checkSameSize(n, close.request().shape[0], "arrays must have same size");
        lrvx::indicator::KeltnerResult result;
        {
          py::gil_scoped_release r;
          result = checkedIndicator<lrvx::indicator::Keltner>("keltner", period, atr_period, multiplier).compute(std::span<const double>(high.data(), n), std::span<const double>(low.data(), n), std::span<const double>(close.data(), n));
        }
        py::array_t<double> upper(n), middle(n), lower(n);
        fillArray(upper.mutable_data(), result.upper.data(), n);
        fillArray(middle.mutable_data(), result.middle.data(), n);
        fillArray(lower.mutable_data(), result.lower.data(), n);
        py::dict d;
        d["upper"] = upper;
        d["middle"] = middle;
        d["lower"] = lower;
        return d;
      },
      py::arg("high"), py::arg("low"), py::arg("close"),
      py::arg("period") = 20, py::arg("atr_period") = 10, py::arg("multiplier") = 2.0);

  m.def(
      "ichimoku",
      [](lrvx_py::Series<double, "high"> high, lrvx_py::Series<double, "low"> low, size_t tenkan_period, size_t kijun_period, size_t senkou_b_period) -> py::dict
      {
        size_t n = high.request().shape[0];
        checkSameSize(n, low.request().shape[0], "arrays must have same size");
        lrvx::indicator::IchimokuResult result;
        {
          py::gil_scoped_release r;
          result = checkedIndicator<lrvx::indicator::Ichimoku>("ichimoku", tenkan_period, kijun_period, senkou_b_period).compute(std::span<const double>(high.data(), n), std::span<const double>(low.data(), n));
        }
        py::array_t<double> tenkan(n), kijun(n), spanA(n), spanB(n);
        fillArray(tenkan.mutable_data(), result.tenkan.data(), n);
        fillArray(kijun.mutable_data(), result.kijun.data(), n);
        fillArray(spanA.mutable_data(), result.spanA.data(), n);
        fillArray(spanB.mutable_data(), result.spanB.data(), n);
        py::dict d;
        d["tenkan"] = tenkan;
        d["kijun"] = kijun;
        d["span_a"] = spanA;
        d["span_b"] = spanB;
        return d;
      },
      py::arg("high"), py::arg("low"),
      py::arg("tenkan_period") = 9, py::arg("kijun_period") = 26, py::arg("senkou_b_period") = 52);

  m.def(
      "cci",
      [](lrvx_py::Series<double, "high"> high, lrvx_py::Series<double, "low"> low, lrvx_py::Series<double, "close"> close, size_t period)
      {
        size_t n = high.request().shape[0];
        checkSameSize(n, low.request().shape[0], "arrays must have same size");
        checkSameSize(n, close.request().shape[0], "arrays must have same size");
        auto* h = high.data();
        auto* l = low.data();
        auto* c = close.data();
        std::vector<double> result;
        {
          py::gil_scoped_release r;
          result = checkedIndicator<lrvx::indicator::CCI>("cci", period).compute(std::span<const double>(h, n), std::span<const double>(l, n), std::span<const double>(c, n));
        }
        py::array_t<double> out(n);
        fillArray(out.mutable_data(), result.data(), n);
        return out;
      },
      py::arg("high"), py::arg("low"), py::arg("close"), py::arg("period") = 20);

  m.def(
      "vwap",
      [](lrvx_py::Series<double, "close"> close, lrvx_py::Series<double, "volume"> volume, size_t window)
      {
        checkPeriodPositive(window, "vwap");
        size_t n = close.request().shape[0];
        checkSameSize(n, volume.request().shape[0], "arrays must have same size");
        auto* c = close.data();
        auto* v = volume.data();
        std::vector<double> result;
        {
          py::gil_scoped_release r;
          result = lrvx::indicator::VWAP(window).compute(
              std::span<const double>(c, n), std::span<const double>(v, n));
        }
        py::array_t<double> out(n);
        fillArray(out.mutable_data(), result.data(), n);
        return out;
      },
      py::arg("close"), py::arg("volume"), py::arg("window") = 96);

  m.def(
      "cvd",
      [](lrvx_py::Series<double, "open"> open, lrvx_py::Series<double, "high"> high, lrvx_py::Series<double, "low"> low,
         lrvx_py::Series<double, "close"> close, lrvx_py::Series<double, "volume"> volume)
      {
        size_t n = close.request().shape[0];
        checkSameSize(n, open.request().shape[0], "arrays must have same size");
        checkSameSize(n, high.request().shape[0], "arrays must have same size");
        checkSameSize(n, low.request().shape[0], "arrays must have same size");
        checkSameSize(n, volume.request().shape[0], "arrays must have same size");
        auto* o = open.data();
        auto* h = high.data();
        auto* l = low.data();
        auto* c = close.data();
        auto* v = volume.data();
        std::vector<double> result;
        {
          py::gil_scoped_release r;
          result = lrvx::indicator::CVD().compute(
              std::span<const double>(o, n), std::span<const double>(h, n),
              std::span<const double>(l, n), std::span<const double>(c, n),
              std::span<const double>(v, n));
        }
        py::array_t<double> out(n);
        fillArray(out.mutable_data(), result.data(), n);
        return out;
      },
      py::arg("open"), py::arg("high"), py::arg("low"), py::arg("close"), py::arg("volume"));

  m.def(
      "skewness", [](lrvx_py::Series<double, "input"> input, size_t period)
      { return computeSingle(checkedIndicator<lrvx::indicator::Skewness>("skewness", period), input); },
      py::arg("input"), py::arg("period"));

  m.def(
      "roc", [](lrvx_py::Series<double, "input"> input, size_t period)
      { return computeSingle(checkedIndicator<lrvx::indicator::ROC>("roc", period), input); },
      py::arg("input"), py::arg("period"));

  m.def(
      "cmo", [](lrvx_py::Series<double, "input"> input, size_t period)
      { return computeSingle(checkedIndicator<lrvx::indicator::CMO>("cmo", period), input); },
      py::arg("input"), py::arg("period"));

  m.def(
      "kurtosis", [](lrvx_py::Series<double, "input"> input, size_t period)
      { return computeSingle(checkedIndicator<lrvx::indicator::Kurtosis>("kurtosis", period), input); },
      py::arg("input"), py::arg("period"));

  m.def(
      "rolling_zscore", [](lrvx_py::Series<double, "input"> input, size_t period)
      { return computeSingle(checkedIndicator<lrvx::indicator::RollingZScore>("rolling_zscore", period), input); },
      py::arg("input"), py::arg("period"));

  m.def(
      "shannon_entropy", [](lrvx_py::Series<double, "input"> input, size_t period, size_t bins)
      { return computeSingle(checkedIndicator<lrvx::indicator::ShannonEntropy>("shannon_entropy", period, bins), input); },
      py::arg("input"), py::arg("period"), py::arg("bins") = 10);

  m.def(
      "parkinson_vol",
      [](lrvx_py::Series<double, "high"> high, lrvx_py::Series<double, "low"> low, size_t period) -> py::array_t<double>
      {
        size_t n = high.request().shape[0];
        checkSameSize(n, low.request().shape[0], "high and low must have same size");
        auto* h = high.data();
        auto* l = low.data();
        py::array_t<double> result(n);
        auto* o = result.mutable_data();
        {
          py::gil_scoped_release release;
          checkedIndicator<lrvx::indicator::ParkinsonVol>("parkinson_vol", period).compute(std::span<const double>(h, n), std::span<const double>(l, n), std::span<double>(o, n));
        }
        return result;
      },
      py::arg("high"), py::arg("low"), py::arg("period"));

  m.def(
      "rogers_satchell_vol",
      [](lrvx_py::Series<double, "open"> open, lrvx_py::Series<double, "high"> high, lrvx_py::Series<double, "low"> low,
         lrvx_py::Series<double, "close"> close, size_t period) -> py::array_t<double>
      {
        size_t n = open.request().shape[0];
        checkSameSize(n, high.request().shape[0], "arrays must have same size");
        checkSameSize(n, low.request().shape[0], "arrays must have same size");
        checkSameSize(n, close.request().shape[0], "arrays must have same size");
        auto* o = open.data();
        auto* h = high.data();
        auto* l = low.data();
        auto* c = close.data();
        py::array_t<double> result(n);
        auto* out = result.mutable_data();
        {
          py::gil_scoped_release release;
          checkedIndicator<lrvx::indicator::RogersSatchellVol>("rogers_satchell_vol", period).compute(std::span<const double>(o, n), std::span<const double>(h, n), std::span<const double>(l, n), std::span<const double>(c, n), std::span<double>(out, n));
        }
        return result;
      },
      py::arg("open"), py::arg("high"), py::arg("low"), py::arg("close"), py::arg("period"));

  m.def(
      "adf",
      [](lrvx_py::Series<double, "input"> input, size_t max_lag, const std::string& regression) -> py::dict
      {
        auto buf = input.request();
        size_t n = buf.shape[0];
        const auto* p = static_cast<const double*>(buf.ptr);
        lrvx::indicator::AdfResult r;
        {
          py::gil_scoped_release release;
          r = lrvx::indicator::adf(std::span<const double>(p, n), max_lag, regression);
        }
        py::dict d;
        d["test_stat"] = r.test_stat;
        d["p_value"] = r.p_value;
        d["used_lag"] = r.used_lag;
        return d;
      },
      py::arg("input"), py::arg("max_lag") = 4, py::arg("regression") = "c");

  m.def(
      "hurst_dfa",
      [](lrvx_py::Series<double, "returns"> input, py::object scales_obj) -> double
      {
        auto buf = input.request();
        size_t n = buf.shape[0];
        const auto* p = static_cast<const double*>(buf.ptr);

        // Optional scales: None → defaults, otherwise a contiguous int64 array.
        std::vector<int> scalesBuf;
        std::span<const int> scalesSpan;
        if (!scales_obj.is_none())
        {
          auto scalesArr = py::array_t<int64_t, py::array::c_style | py::array::forcecast>(scales_obj);
          auto sbuf = scalesArr.request();
          const auto* sp = static_cast<const int64_t*>(sbuf.ptr);
          scalesBuf.reserve(static_cast<std::size_t>(sbuf.shape[0]));
          for (py::ssize_t i = 0; i < sbuf.shape[0]; ++i)
          {
            scalesBuf.push_back(static_cast<int>(sp[i]));
          }
          scalesSpan = std::span<const int>{scalesBuf};
        }

        double h;
        {
          py::gil_scoped_release release;
          h = lrvx::indicator::hurst_dfa(std::span<const double>(p, n), scalesSpan);
        }
        return h;
      },
      py::arg("returns"), py::arg("scales") = py::none(),
      "Hurst exponent via Detrended Fluctuation Analysis on a series of "
      "returns (NOT prices). H ≈ 0.5 random, H > 0.5 persistent / "
      "trending, H < 0.5 anti-persistent / mean-reverting. If `scales` "
      "is None, uses a log-spaced default grid from 4 to N/4. Returns "
      "NaN if input is too short (< 32) or degenerate.");

  m.def(
      "rolling_hurst",
      [](lrvx_py::Series<double, "prices"> prices, size_t window) -> py::array_t<double>
      {
        auto buf = prices.request();
        size_t n = buf.shape[0];
        const auto* p = static_cast<const double*>(buf.ptr);
        py::array_t<double> result(static_cast<py::ssize_t>(n));
        auto* o = result.mutable_data();
        {
          py::gil_scoped_release release;
          auto out = lrvx::indicator::rolling_hurst(std::span<const double>(p, n), window);
          std::copy(out.begin(), out.end(), o);
        }
        return result;
      },
      py::arg("prices"), py::arg("window") = static_cast<size_t>(1080),
      "Rolling DFA-Hurst on price levels. For each bar i, computes Hurst "
      "of log-returns over the previous `window` returns. Output[i] = NaN "
      "for i ≤ window (insufficient history). Output length matches input.");

  m.def(
      "autocorrelation",
      [](lrvx_py::Series<double, "input"> input, size_t window, size_t lag) -> py::array_t<double>
      {
        size_t n = input.request().shape[0];
        const double* p = input.data();
        py::array_t<double> result(n);
        auto* o = result.mutable_data();
        {
          py::gil_scoped_release release;
          checkedIndicator<lrvx::indicator::AutoCorrelation>("autocorrelation", window, lag)
              .compute(std::span<const double>(p, n), std::span<double>(o, n));
        }
        return result;
      },
      py::arg("input"), py::arg("window"), py::arg("lag"));

  // Renamed from "correlation" to free that name for the single-number
  // Pearson helper in optimizer_bindings.h, which loaded after this and
  // was silently shadowing the rolling indicator. Both are now reachable.
  m.def(
      "rolling_correlation",
      [](lrvx_py::Series<double, "x"> x, lrvx_py::Series<double, "y"> y, size_t period) -> py::array_t<double>
      {
        size_t n = x.request().shape[0];
        checkSameSize(n, y.request().shape[0], "x and y must have same size");
        auto* xp = x.data();
        auto* yp = y.data();
        py::array_t<double> result(n);
        auto* o = result.mutable_data();
        {
          py::gil_scoped_release release;
          checkedIndicator<lrvx::indicator::Correlation>("correlation", period).compute(std::span<const double>(xp, n), std::span<const double>(yp, n), std::span<double>(o, n));
        }
        return result;
      },
      py::arg("x"), py::arg("y"), py::arg("period"));

  bindSingleIndicator<lrvx::indicator::SMA>(m, "SMA")
      .def(checkedInit<lrvx::indicator::SMA, size_t>("sma"),
           py::arg("period"));

  bindSingleIndicator<lrvx::indicator::EMA>(m, "EMA")
      .def(checkedInit<lrvx::indicator::EMA, size_t>("ema"), py::arg("period"));

  bindSingleIndicator<lrvx::indicator::RMA>(m, "RMA")
      .def(checkedInit<lrvx::indicator::RMA, size_t>("rma"),
           py::arg("period"));

  bindSingleIndicator<lrvx::indicator::RSI>(m, "RSI")
      .def(checkedInit<lrvx::indicator::RSI, size_t>("rsi"), py::arg("period"));

  bindBarIndicator<lrvx::indicator::ATR>(m, "ATR")
      .def(checkedInit<lrvx::indicator::ATR, size_t>("atr"), py::arg("period"));

  bindSingleIndicator<lrvx::indicator::DEMA>(m, "DEMA")
      .def(checkedInit<lrvx::indicator::DEMA, size_t>("dema"), py::arg("period"));

  bindSingleIndicator<lrvx::indicator::TEMA>(m, "TEMA")
      .def(checkedInit<lrvx::indicator::TEMA, size_t>("tema"), py::arg("period"));

  bindSingleIndicator<lrvx::indicator::WMA>(m, "WMA")
      .def(checkedInit<lrvx::indicator::WMA, size_t>("wma"), py::arg("period"));

  bindSingleIndicator<lrvx::indicator::HMA>(m, "HMA")
      .def(checkedInit<lrvx::indicator::HMA, size_t>("hma"), py::arg("period"));

  bindSingleIndicator<lrvx::indicator::KAMA>(m, "KAMA")
      .def(checkedInit<lrvx::indicator::KAMA, size_t, size_t, size_t>("kama"), py::arg("period"), py::arg("fast") = 2,
           py::arg("slow") = 30);

  bindSingleIndicator<lrvx::indicator::Slope>(m, "Slope")
      .def(checkedInit<lrvx::indicator::Slope, size_t>("slope"), py::arg("length"));

  py::class_<lrvx::indicator::MACD>(m, "MACD")
      .def(checkedInit<lrvx::indicator::MACD, size_t, size_t, size_t>("macd"), py::arg("fast") = 12, py::arg("slow") = 26,
           py::arg("signal") = 9)
      .def("compute", [](const lrvx::indicator::MACD& self, lrvx_py::Series<double, "input"> input)
           {
             auto buf = input.request();
             auto* p = static_cast<const double*>(buf.ptr);
             size_t n = buf.shape[0];
             lrvx::indicator::MacdResult r;
             {
               py::gil_scoped_release release;
               r = self.compute(std::span<const double>(p, n));
             }
             py::dict d;
             py::array_t<double> line(n), sig(n), hist(n);
             fillArray(line.mutable_data(), r.line.data(), n);
             fillArray(sig.mutable_data(), r.signal.data(), n);
             fillArray(hist.mutable_data(), r.histogram.data(), n);
             d["line"] = line;
             d["signal"] = sig;
             d["histogram"] = hist;
             return d; }, py::arg("input"))
      .def("update", [](lrvx::indicator::MACD& self, double v) -> std::optional<double>
           { self.update(v); return optFloat(self.value()); }, py::arg("value"))
      .def("reset", &lrvx::indicator::MACD::reset)
      .def_property_readonly("value", [](const lrvx::indicator::MACD& self)
                             { return optFloat(self.value()); })
      .def_property_readonly("line", [](const lrvx::indicator::MACD& self)
                             { return optFloat(self.value()); })
      .def_property_readonly("signal", [](const lrvx::indicator::MACD& self)
                             { return optFloat(self.signalValue()); })
      .def_property_readonly("histogram", [](const lrvx::indicator::MACD& self)
                             { return optFloat(self.histogramValue()); })
      .def_property_readonly("ready", &lrvx::indicator::MACD::ready)
      .def_property_readonly("count", &lrvx::indicator::MACD::count);

  py::class_<lrvx::indicator::Bollinger>(m, "Bollinger")
      .def(checkedInit<lrvx::indicator::Bollinger, size_t, double>("bollinger"),
           py::arg("period") = 20, py::arg("multiplier") = 2.0)
      .def("compute", [](const lrvx::indicator::Bollinger& self, lrvx_py::Series<double, "input"> input)
           {
             auto buf = input.request();
             auto* p = static_cast<const double*>(buf.ptr);
             size_t n = buf.shape[0];
             lrvx::indicator::BollingerResult r;
             {
               py::gil_scoped_release release;
               r = self.compute(std::span<const double>(p, n));
             }
             py::dict d;
             py::array_t<double> upper(n), middle(n), lower(n);
             fillArray(upper.mutable_data(), r.upper.data(), n);
             fillArray(middle.mutable_data(), r.middle.data(), n);
             fillArray(lower.mutable_data(), r.lower.data(), n);
             d["upper"] = upper;
             d["middle"] = middle;
             d["lower"] = lower;
             return d; }, py::arg("input"))
      .def("update", [](lrvx::indicator::Bollinger& self, double v) -> std::optional<double>
           { self.update(v); return optFloat(self.value()); }, py::arg("value"))
      .def("reset", &lrvx::indicator::Bollinger::reset)
      .def_property_readonly("value", [](const lrvx::indicator::Bollinger& self)
                             { return optFloat(self.value()); })
      .def_property_readonly("middle", [](const lrvx::indicator::Bollinger& self)
                             { return optFloat(self.middleValue()); })
      .def_property_readonly("upper", [](const lrvx::indicator::Bollinger& self)
                             { return optFloat(self.upperValue()); })
      .def_property_readonly("lower", [](const lrvx::indicator::Bollinger& self)
                             { return optFloat(self.lowerValue()); })
      .def_property_readonly("ready", &lrvx::indicator::Bollinger::ready)
      .def_property_readonly("count", &lrvx::indicator::Bollinger::count);

  py::class_<lrvx::indicator::Stochastic>(m, "Stochastic")
      .def(checkedInit<lrvx::indicator::Stochastic, size_t, size_t>("stochastic"), py::arg("k_period") = 14, py::arg("d_period") = 3)
      .def("compute", [](const lrvx::indicator::Stochastic& self, lrvx_py::Series<double, "high"> high, lrvx_py::Series<double, "low"> low, lrvx_py::Series<double, "close"> close)
           {
             size_t n = high.request().shape[0];
             checkSameSize(n, low.request().shape[0], "stochastic size");
             checkSameSize(n, close.request().shape[0], "stochastic size");
             lrvx::indicator::StochasticResult r;
             {
               py::gil_scoped_release release;
               r = self.compute(std::span<const double>(high.data(), n),
                                std::span<const double>(low.data(), n),
                                std::span<const double>(close.data(), n));
             }
             py::dict d;
             py::array_t<double> k(n), dArr(n);
             fillArray(k.mutable_data(), r.k.data(), n);
             fillArray(dArr.mutable_data(), r.d.data(), n);
             d["k"] = k;
             d["d"] = dArr;
             return d; }, py::arg("high"), py::arg("low"), py::arg("close"))
      .def("update", [](lrvx::indicator::Stochastic& self, double high, double low, double close) -> std::optional<double>
           { self.update(high, low, close); return optFloat(self.value()); }, py::arg("high"), py::arg("low"), py::arg("close"))
      .def("reset", &lrvx::indicator::Stochastic::reset)
      .def_property_readonly("value", [](const lrvx::indicator::Stochastic& self)
                             { return optFloat(self.value()); })
      .def_property_readonly("k", [](const lrvx::indicator::Stochastic& self)
                             { return optFloat(self.kValue()); })
      .def_property_readonly("d", [](const lrvx::indicator::Stochastic& self)
                             { return optFloat(self.dValue()); })
      .def_property_readonly("ready", &lrvx::indicator::Stochastic::ready)
      .def_property_readonly("count", &lrvx::indicator::Stochastic::count);

  py::class_<lrvx::indicator::Aroon>(m, "Aroon")
      .def(checkedInit<lrvx::indicator::Aroon, size_t>("aroon"), py::arg("period"))
      .def("compute", [](const lrvx::indicator::Aroon& self, lrvx_py::Series<double, "high"> high, lrvx_py::Series<double, "low"> low)
           {
             size_t n = high.request().shape[0];
             checkSameSize(n, low.request().shape[0], "aroon size");
             lrvx::indicator::AroonResult r;
             {
               py::gil_scoped_release release;
               r = self.compute(std::span<const double>(high.data(), n),
                                std::span<const double>(low.data(), n));
             }
             py::dict d;
             py::array_t<double> up(n), down(n), oscillator(n);
             fillArray(up.mutable_data(), r.up.data(), n);
             fillArray(down.mutable_data(), r.down.data(), n);
             fillArray(oscillator.mutable_data(), r.oscillator.data(), n);
             d["up"] = up;
             d["down"] = down;
             d["oscillator"] = oscillator;
             return d; }, py::arg("high"), py::arg("low"))
      .def("update", [](lrvx::indicator::Aroon& self, double high, double low) -> std::optional<double>
           { self.update(high, low); return optFloat(self.value()); }, py::arg("high"), py::arg("low"))
      .def("reset", &lrvx::indicator::Aroon::reset)
      .def_property_readonly("value", [](const lrvx::indicator::Aroon& self)
                             { return optFloat(self.value()); })
      .def_property_readonly("up", [](const lrvx::indicator::Aroon& self)
                             { return optFloat(self.upValue()); })
      .def_property_readonly("down", [](const lrvx::indicator::Aroon& self)
                             { return optFloat(self.downValue()); })
      .def_property_readonly("oscillator", [](const lrvx::indicator::Aroon& self)
                             { return optFloat(self.oscillatorValue()); })
      .def_property_readonly("ready", &lrvx::indicator::Aroon::ready)
      .def_property_readonly("count", &lrvx::indicator::Aroon::count);

  py::class_<lrvx::indicator::Donchian>(m, "Donchian")
      .def(checkedInit<lrvx::indicator::Donchian, size_t>("donchian"), py::arg("period") = 20)
      .def("compute", [](const lrvx::indicator::Donchian& self, lrvx_py::Series<double, "high"> high, lrvx_py::Series<double, "low"> low)
           {
             size_t n = high.request().shape[0];
             checkSameSize(n, low.request().shape[0], "donchian size");
             lrvx::indicator::DonchianResult r;
             {
               py::gil_scoped_release release;
               r = self.compute(std::span<const double>(high.data(), n), std::span<const double>(low.data(), n));
             }
             py::array_t<double> upper(n), middle(n), lower(n);
             fillArray(upper.mutable_data(), r.upper.data(), n);
             fillArray(middle.mutable_data(), r.middle.data(), n);
             fillArray(lower.mutable_data(), r.lower.data(), n);
             py::dict d;
             d["upper"] = upper;
             d["middle"] = middle;
             d["lower"] = lower;
             return d; }, py::arg("high"), py::arg("low"))
      .def("update", [](lrvx::indicator::Donchian& self, double high, double low) -> std::optional<double>
           { self.update(high, low); return optFloat(self.value()); }, py::arg("high"), py::arg("low"))
      .def("reset", &lrvx::indicator::Donchian::reset)
      .def_property_readonly("value", [](const lrvx::indicator::Donchian& self)
                             { return optFloat(self.value()); })
      .def_property_readonly("upper", [](const lrvx::indicator::Donchian& self)
                             { return optFloat(self.upperValue()); })
      .def_property_readonly("middle", [](const lrvx::indicator::Donchian& self)
                             { return optFloat(self.middleValue()); })
      .def_property_readonly("lower", [](const lrvx::indicator::Donchian& self)
                             { return optFloat(self.lowerValue()); })
      .def_property_readonly("ready", &lrvx::indicator::Donchian::ready)
      .def_property_readonly("count", &lrvx::indicator::Donchian::count);

  py::class_<lrvx::indicator::Keltner>(m, "Keltner")
      .def(checkedInit<lrvx::indicator::Keltner, size_t, size_t, double>("keltner"), py::arg("period") = 20, py::arg("atr_period") = 10, py::arg("multiplier") = 2.0)
      .def("compute", [](const lrvx::indicator::Keltner& self, lrvx_py::Series<double, "high"> high, lrvx_py::Series<double, "low"> low, lrvx_py::Series<double, "close"> close)
           {
             size_t n = high.request().shape[0];
             checkSameSize(n, low.request().shape[0], "keltner size");
             checkSameSize(n, close.request().shape[0], "keltner size");
             lrvx::indicator::KeltnerResult r;
             {
               py::gil_scoped_release release;
               r = self.compute(std::span<const double>(high.data(), n), std::span<const double>(low.data(), n), std::span<const double>(close.data(), n));
             }
             py::array_t<double> upper(n), middle(n), lower(n);
             fillArray(upper.mutable_data(), r.upper.data(), n);
             fillArray(middle.mutable_data(), r.middle.data(), n);
             fillArray(lower.mutable_data(), r.lower.data(), n);
             py::dict d;
             d["upper"] = upper;
             d["middle"] = middle;
             d["lower"] = lower;
             return d; }, py::arg("high"), py::arg("low"), py::arg("close"))
      .def("update", [](lrvx::indicator::Keltner& self, double high, double low, double close) -> std::optional<double>
           { self.update(high, low, close); return optFloat(self.value()); }, py::arg("high"), py::arg("low"), py::arg("close"))
      .def("reset", &lrvx::indicator::Keltner::reset)
      .def_property_readonly("value", [](const lrvx::indicator::Keltner& self)
                             { return optFloat(self.value()); })
      .def_property_readonly("upper", [](const lrvx::indicator::Keltner& self)
                             { return optFloat(self.upperValue()); })
      .def_property_readonly("middle", [](const lrvx::indicator::Keltner& self)
                             { return optFloat(self.middleValue()); })
      .def_property_readonly("lower", [](const lrvx::indicator::Keltner& self)
                             { return optFloat(self.lowerValue()); })
      .def_property_readonly("ready", &lrvx::indicator::Keltner::ready)
      .def_property_readonly("count", &lrvx::indicator::Keltner::count);

  py::class_<lrvx::indicator::Ichimoku>(m, "Ichimoku")
      .def(checkedInit<lrvx::indicator::Ichimoku, size_t, size_t, size_t>("ichimoku"), py::arg("tenkan_period") = 9, py::arg("kijun_period") = 26, py::arg("senkou_b_period") = 52)
      .def("compute", [](const lrvx::indicator::Ichimoku& self, lrvx_py::Series<double, "high"> high, lrvx_py::Series<double, "low"> low)
           {
             size_t n = high.request().shape[0];
             checkSameSize(n, low.request().shape[0], "ichimoku size");
             lrvx::indicator::IchimokuResult r;
             {
               py::gil_scoped_release release;
               r = self.compute(std::span<const double>(high.data(), n), std::span<const double>(low.data(), n));
             }
             py::array_t<double> tenkan(n), kijun(n), spanA(n), spanB(n);
             fillArray(tenkan.mutable_data(), r.tenkan.data(), n);
             fillArray(kijun.mutable_data(), r.kijun.data(), n);
             fillArray(spanA.mutable_data(), r.spanA.data(), n);
             fillArray(spanB.mutable_data(), r.spanB.data(), n);
             py::dict d;
             d["tenkan"] = tenkan;
             d["kijun"] = kijun;
             d["span_a"] = spanA;
             d["span_b"] = spanB;
             return d; }, py::arg("high"), py::arg("low"))
      .def("update", [](lrvx::indicator::Ichimoku& self, double high, double low) -> std::optional<double>
           { self.update(high, low); return optFloat(self.value()); }, py::arg("high"), py::arg("low"))
      .def("reset", &lrvx::indicator::Ichimoku::reset)
      .def_property_readonly("value", [](const lrvx::indicator::Ichimoku& self)
                             { return optFloat(self.value()); })
      .def_property_readonly("tenkan", [](const lrvx::indicator::Ichimoku& self)
                             { return optFloat(self.tenkanValue()); })
      .def_property_readonly("kijun", [](const lrvx::indicator::Ichimoku& self)
                             { return optFloat(self.kijunValue()); })
      .def_property_readonly("span_a", [](const lrvx::indicator::Ichimoku& self)
                             { return optFloat(self.spanAValue()); })
      .def_property_readonly("span_b", [](const lrvx::indicator::Ichimoku& self)
                             { return optFloat(self.spanBValue()); })
      .def_property_readonly("ready", &lrvx::indicator::Ichimoku::ready)
      .def_property_readonly("count", &lrvx::indicator::Ichimoku::count);

  bindBarIndicator<lrvx::indicator::CCI>(m, "CCI")
      .def(checkedInit<lrvx::indicator::CCI, size_t>("cci"),
           py::arg("period") = 20);

  bindBarIndicator<lrvx::indicator::CHOP>(m, "CHOP")
      .def(checkedInit<lrvx::indicator::CHOP, size_t>("chop"), py::arg("period") = 14);

  // OBV/VWAP/CVD: batch-only (top-level functions registered above);
  // streaming wrappers can be added in a follow-up if needed.

  bindSingleIndicator<lrvx::indicator::Skewness>(m, "Skewness")
      .def(checkedInit<lrvx::indicator::Skewness, size_t>("skewness"), py::arg("period"));
  bindSingleIndicator<lrvx::indicator::ROC>(m, "ROC")
      .def(checkedInit<lrvx::indicator::ROC, size_t>("roc"), py::arg("period"));
  bindSingleIndicator<lrvx::indicator::CMO>(m, "CMO")
      .def(checkedInit<lrvx::indicator::CMO, size_t>("cmo"), py::arg("period"));

  bindSingleIndicator<lrvx::indicator::Kurtosis>(m, "Kurtosis")
      .def(checkedInit<lrvx::indicator::Kurtosis, size_t>("kurtosis"), py::arg("period"));

  bindSingleIndicator<lrvx::indicator::RollingZScore>(m, "RollingZScore")
      .def(checkedInit<lrvx::indicator::RollingZScore, size_t>("rolling_zscore"), py::arg("period"));

  bindSingleIndicator<lrvx::indicator::ShannonEntropy>(m, "ShannonEntropy")
      .def(checkedInit<lrvx::indicator::ShannonEntropy, size_t, size_t>("shannon_entropy"), py::arg("period"), py::arg("bins") = 10);

  bindHighLowIndicator<lrvx::indicator::ParkinsonVol>(m, "ParkinsonVol")
      .def(checkedInit<lrvx::indicator::ParkinsonVol, size_t>("parkinson_vol"), py::arg("period"));

  bindOhlcIndicator<lrvx::indicator::RogersSatchellVol>(m, "RogersSatchellVol")
      .def(checkedInit<lrvx::indicator::RogersSatchellVol, size_t>("rogers_satchell_vol"), py::arg("period"));

  bindPairIndicator<lrvx::indicator::Correlation>(m, "Correlation")
      .def(checkedInit<lrvx::indicator::Correlation, size_t>("correlation"), py::arg("period"));

  bindSingleIndicator<lrvx::indicator::AutoCorrelation>(m, "AutoCorrelation")
      .def(checkedInit<lrvx::indicator::AutoCorrelation, size_t, size_t>("autocorrelation"), py::arg("window"), py::arg("lag"));

  bindSingleIndicator<lrvx::indicator::Highest>(m, "Highest")
      .def(checkedInit<lrvx::indicator::Highest, size_t>("highest"), py::arg("period"));

  bindSingleIndicator<lrvx::indicator::Lowest>(m, "Lowest")
      .def(checkedInit<lrvx::indicator::Lowest, size_t>("lowest"), py::arg("period"));

  // ── Discovery API ────────────────────────────────────────────────
  // Generated from include/lrvx/indicator/registry.def. Adding an indicator
  // there makes it appear in list_indicators() automatically.
  m.def(
      "list_indicators",
      []()
      {
        py::list out;
#define LRVX_INDICATOR(Cls, name, Kind, Args) out.append(#Cls);
#include "lrvx/indicator/registry.def"
#undef LRVX_INDICATOR
        return out;
      },
      "Return the list of indicator names registered in this build "
      "(both batch compute() and streaming update()/value on each).");
}
