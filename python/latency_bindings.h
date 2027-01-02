/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "handler_call.h"
#include "lrvx/backtest/latency_model.h"

namespace py = pybind11;

namespace lrvx
{

// The first error of a Python model since it was last asked for. The engine
// draws a delay inside a call of the strategy, where an error ends the handler
// and not the run, and the order stays without an answer.
class LatencyFailure
{
 public:
  virtual ~LatencyFailure() = default;

  void forget() { _error = {}; }

  void raise()
  {
    if (_error)
    {
      const py::object error = std::exchange(_error, {});
      PyErr_SetObject(reinterpret_cast<PyObject*>(Py_TYPE(error.ptr())), error.ptr());
      throw py::error_already_set();
    }
  }

 protected:
  void note(const py::error_already_set& error)
  {
    if (!_error)
    {
      _error = error.value();
    }
  }

 private:
  py::object _error;
};

// The delay a Python method returned. Any real number will do; its fraction is
// dropped, as the built-in models do with the numbers they draw.
inline int64_t latencyNs(const py::object& value, const std::string& method)
{
  const auto clearTypeError = []
  {
    if (PyErr_ExceptionMatches(PyExc_TypeError) == 0)
    {
      throw py::error_already_set();
    }
    PyErr_Clear();
  };
  const auto outOfRange = [&]
  {
    PyErr_Format(PyExc_ValueError, "%s() returned %S, which is not a delay in nanoseconds",
                 method.c_str(), value.ptr());
    return py::error_already_set();
  };

  // An integer first: a double does not hold every one of them.
  if (PyIndex_Check(value.ptr()) != 0)
  {
    if (const auto whole = py::reinterpret_steal<py::object>(PyNumber_Index(value.ptr())))
    {
      int overflow = 0;
      const int64_t ns = PyLong_AsLongLongAndOverflow(whole.ptr(), &overflow);
      if (overflow != 0)
      {
        throw outOfRange();
      }
      return std::max<int64_t>(0, ns);
    }
    clearTypeError();
  }

  const double ns = PyFloat_AsDouble(value.ptr());
  if (PyErr_Occurred() != nullptr)
  {
    clearTypeError();
    PyErr_Format(PyExc_TypeError, "%s() has to return a number of nanoseconds, not %s",
                 method.c_str(), Py_TYPE(value.ptr())->tp_name);
    throw py::error_already_set();
  }
  constexpr double kFirstTooLarge = 9223372036854775808.0;  // 2^63
  if (!(std::abs(ns) < kFirstTooLarge))
  {
    throw outOfRange();
  }
  return std::max<int64_t>(0, static_cast<int64_t>(ns));
}

// A model of the engine as Python classes derive from it. The engine's own
// classes are final.
template <typename Model>
class BuiltInLatency : public LatencyModel
{
 public:
  template <typename... Args>
  explicit BuiltInLatency(Args... args) : _model(std::move(args)...)
  {
  }

  int64_t feedDelay() override { return _model.feedDelay(); }
  int64_t orderDelay() override { return _model.orderDelay(); }
  int64_t fillDelay() override { return _model.fillDelay(); }
  void reset(uint64_t seed) override { _model.reset(seed); }
  bool isInstant() const override { return _model.isInstant(); }

 private:
  Model _model;
};

// What Model itself answers, whatever a class derived from it defines. This is
// what super().order_delay() asks for.
template <typename Model>
struct OwnDelay
{
  static int64_t feed(Model& model)
  {
    if constexpr (!std::is_abstract_v<Model>)
    {
      return model.Model::feedDelay();
    }
    throw notImplemented("feed_delay");
  }
  static int64_t order(Model& model)
  {
    if constexpr (!std::is_abstract_v<Model>)
    {
      return model.Model::orderDelay();
    }
    throw notImplemented("order_delay");
  }
  static int64_t fill(Model& model)
  {
    if constexpr (!std::is_abstract_v<Model>)
    {
      return model.Model::fillDelay();
    }
    throw notImplemented("fill_delay");
  }
  static void reset(Model& model, uint64_t seed) { model.Model::reset(seed); }

 private:
  static py::type_error notImplemented(const char* name)
  {
    return py::type_error(std::string("LatencyModel subclass must implement ") + name + "()");
  }
};

// The C++ side of a Python class derived from Model: the engine gets the delays
// that class defines, and those of Model for the rest.
template <typename Model>
class PyLatency : public Model, public LatencyFailure
{
 public:
  using Model::Model;

  int64_t feedDelay() override { return delay("feed_delay", OwnDelay<Model>::feed); }
  int64_t orderDelay() override { return delay("order_delay", OwnDelay<Model>::order); }
  int64_t fillDelay() override { return delay("fill_delay", OwnDelay<Model>::fill); }
  bool isInstant() const override { return false; }

  void reset(uint64_t seed) override
  {
    py::gil_scoped_acquire gil;
    const py::object self = object();
    const py::object method = self.attr("reset");
    if (isOfBaseClass(method, self.ptr()))
    {
      Model::reset(seed);
      return;
    }
    method(seed);
  }

 private:
  py::object object()
  {
    return py::cast(static_cast<Model*>(this), py::return_value_policy::reference);
  }

  int64_t delay(const char* name, int64_t (*own)(Model&))
  {
    py::gil_scoped_acquire gil;
    const py::object self = object();
    const py::object method = self.attr(name);
    if (isOfBaseClass(method, self.ptr()))
    {
      return own(*this);
    }
    try
    {
      return latencyNs(method(), std::string(Py_TYPE(self.ptr())->tp_name) + "." + name);
    }
    catch (const py::error_already_set& error)
    {
      note(error);
      throw;
    }
  }
};

// Refuses a Python model that cannot answer one of the three delays, before a
// run starts with it.
inline void requirePythonLatencyOverrides(const py::object& model)
{
  const bool nothingToInherit =
      dynamic_cast<PyLatency<LatencyModel>*>(model.cast<LatencyModel*>()) != nullptr;
  std::string missing;
  for (const char* name : {"feed_delay", "order_delay", "fill_delay"})
  {
    const py::object method = model.attr(name);
    if (PyCallable_Check(method.ptr()) != 0 &&
        !(nothingToInherit && isOfBaseClass(method, model.ptr())))
    {
      continue;
    }
    if (!missing.empty())
    {
      missing += ", ";
    }
    missing += name;
  }

  if (!missing.empty())
  {
    throw py::type_error("BacktestRunner: Python LatencyModel subclass must implement " + missing);
  }
}

template <typename Model, typename... Options>
void defineDelays(py::class_<Model, Options...>& cls)
{
  cls.def("feed_delay", OwnDelay<Model>::feed)
      .def("order_delay", OwnDelay<Model>::order)
      .def("fill_delay", OwnDelay<Model>::fill)
      .def("reset", OwnDelay<Model>::reset, py::arg("seed") = 0,
           "Re-seed the underlying RNG. No-op for deterministic models.");
}

inline void bindLatencyModels(py::module_& m)
{
  py::class_<lrvx::LatencySample>(m, "LatencySample",
                                  "One draw from a LatencyModel covering feed, order, and fill in "
                                  "non-negative nanoseconds.")
      .def(py::init<>())
      .def(py::init([](int64_t feed_ns, int64_t order_ns, int64_t fill_ns)
                    {
                      lrvx::LatencySample s;
                      s.feed_ns = feed_ns;
                      s.order_ns = order_ns;
                      s.fill_ns = fill_ns;
                      return s; }),
           py::arg("feed_ns") = 0,
           py::arg("order_ns") = 0,
           py::arg("fill_ns") = 0)
      .def_readwrite("feed_ns", &lrvx::LatencySample::feed_ns)
      .def_readwrite("order_ns", &lrvx::LatencySample::order_ns)
      .def_readwrite("fill_ns", &lrvx::LatencySample::fill_ns)
      .def("to_dict", [](const lrvx::LatencySample& s)
           {
             py::dict d;
             d["feed_ns"] = s.feed_ns;
             d["order_ns"] = s.order_ns;
             d["fill_ns"] = s.fill_ns;
             return d; });

  py::class_<LatencyModel, PyLatency<LatencyModel>, std::shared_ptr<LatencyModel>> model(
      m, "LatencyModel",
      "Abstract sampler. Subclasses implement feed_delay / order_delay "
      "/ fill_delay returning non-negative nanoseconds.");
  model.def(py::init<>())
      .def("sample", &LatencyModel::sample,
           "Composite draw. Returns a LatencySample.");
  defineDelays(model);

  using Constant = BuiltInLatency<ConstantLatency>;
  py::class_<Constant, LatencyModel, PyLatency<Constant>, std::shared_ptr<Constant>>
      constant(m, "ConstantLatency",
               "Returns the same nanoseconds every call. Useful as a baseline.");
  constant.def(py::init<int64_t, int64_t, int64_t>(),
               py::arg("feed_ns") = 0,
               py::arg("order_ns") = 0,
               py::arg("fill_ns") = 0);
  defineDelays(constant);

  using Gaussian = BuiltInLatency<GaussianLatency>;
  py::class_<Gaussian, LatencyModel, PyLatency<Gaussian>, std::shared_ptr<Gaussian>>
      gaussian(m, "GaussianLatency",
               "Independent normal samples per component, clamped to "
               "non-negative. Stddev <= 0 collapses the component to a "
               "deterministic mean.");
  gaussian.def(py::init<double, double, double, double, double, double, uint64_t>(),
               py::arg("feed_mean_ns") = 0.0,
               py::arg("feed_stddev_ns") = 0.0,
               py::arg("order_mean_ns") = 0.0,
               py::arg("order_stddev_ns") = 0.0,
               py::arg("fill_mean_ns") = 0.0,
               py::arg("fill_stddev_ns") = 0.0,
               py::arg("seed") = 0);
  defineDelays(gaussian);

  using Exponential = BuiltInLatency<ExponentialLatency>;
  py::class_<Exponential, LatencyModel, PyLatency<Exponential>, std::shared_ptr<Exponential>>
      exponential(m, "ExponentialLatency",
                  "Exponential per component, parameterised by mean. Heavy right "
                  "tail by default.");
  exponential.def(py::init<double, double, double, uint64_t>(),
                  py::arg("feed_mean_ns") = 0.0,
                  py::arg("order_mean_ns") = 0.0,
                  py::arg("fill_mean_ns") = 0.0,
                  py::arg("seed") = 0);
  defineDelays(exponential);

  using Empirical = BuiltInLatency<EmpiricalLatency>;
  py::class_<Empirical, LatencyModel, PyLatency<Empirical>, std::shared_ptr<Empirical>>
      empirical(m, "EmpiricalLatency",
                "Resample with replacement from observed values. Pass three "
                "lists of measured latencies (one per component).");
  empirical.def(py::init<std::vector<int64_t>, std::vector<int64_t>,
                         std::vector<int64_t>, uint64_t>(),
                py::arg("feed_samples") = std::vector<int64_t>{},
                py::arg("order_samples") = std::vector<int64_t>{},
                py::arg("fill_samples") = std::vector<int64_t>{},
                py::arg("seed") = 0);
  defineDelays(empirical);

  py::class_<RecordedLatency, LatencyModel, std::shared_ptr<RecordedLatency>> ofTape(
      m, "RecordedLatency", py::is_final(),
      "The delays of a tape recorded live, for BacktestRunner(strategy_time='receive'). "
      "A record reaches the strategy at its own recv_ts_ns, and the answers of an exchange "
      "take as long as its last book did. Only the way of a request is not on the tape: that "
      "is order_ns. clock_offset_ns is added to the times of receipt, for a recorder whose "
      "clock was behind the exchange's. The delay is of each record, so feed_delay() and "
      "fill_delay() raise.");
  ofTape.def(py::init<int64_t, int64_t>(), py::arg("order_ns"), py::arg("clock_offset_ns") = 0)
      .def_property_readonly("clock_offset_ns", &RecordedLatency::clockOffset);
  defineDelays(ofTape);
}

}  // namespace lrvx
