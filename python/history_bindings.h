/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

// lrvx.History and lrvx.crossed_above / lrvx.crossed_below.

#include <pybind11/pybind11.h>

#include "lrvx/strategy/history.h"

#include <cmath>
#include <optional>
#include <stdexcept>
#include <string>

namespace py = pybind11;

namespace lrvx
{

class PyHistory
{
 public:
  explicit PyHistory(int64_t capacity) : _history(checkedCapacity(capacity)) {}

  void push(double value) { _history.push(value); }

  double get(int64_t index) const
  {
    if (index < 0 || index >= static_cast<int64_t>(_history.size()))
    {
      throw py::index_error("History index " + std::to_string(index) + " out of range (size " +
                            std::to_string(_history.size()) + ")");
    }
    return _history[static_cast<size_t>(index)];
  }

  size_t size() const { return _history.size(); }
  size_t capacity() const { return _history.capacity(); }
  bool full() const { return _history.full(); }

 private:
  static size_t checkedCapacity(int64_t capacity)
  {
    if (capacity < 1 || capacity > static_cast<int64_t>(UINT32_MAX))
    {
      throw py::value_error("History capacity must be >= 1 (and fit 32 bits); got " +
                            std::to_string(capacity));
    }
    return static_cast<size_t>(capacity);
  }

  History _history;
};

// None reads as no value, so no cross.
inline bool pyCrossed(bool above, std::optional<double> aPrev, std::optional<double> a,
                      std::optional<double> bPrev, std::optional<double> b)
{
  if (!aPrev || !a || !bPrev || !b)
  {
    return false;
  }
  return above ? crossedAbove(*aPrev, *a, *bPrev, *b) : crossedBelow(*aPrev, *a, *bPrev, *b);
}

inline void bindHistory(py::module_& m)
{
  py::class_<PyHistory>(m, "History",
                        "The last `capacity` values of a series, newest first: h[0] is the "
                        "value pushed last, h[1] the one before. Once full, a push drops the "
                        "oldest. NaN is stored as given.")
      .def(py::init<int64_t>(), py::arg("capacity"),
           "Raises ValueError for a capacity below 1.")
      .def("push", &PyHistory::push, py::arg("value"))
      .def("get", &PyHistory::get, py::arg("index"),
           "0 is the newest value. Raises IndexError outside 0 .. len - 1.")
      .def("__getitem__", &PyHistory::get, py::arg("index"))
      .def("__len__", &PyHistory::size)
      .def_property_readonly("capacity", &PyHistory::capacity)
      .def_property_readonly("full", &PyHistory::full);

  m.def(
      "crossed_above",
      [](std::optional<double> a_prev, std::optional<double> a, std::optional<double> b_prev,
         std::optional<double> b)
      { return pyCrossed(true, a_prev, a, b_prev, b); },
      py::arg("a_prev"), py::arg("a"), py::arg("b_prev"), py::arg("b"),
      "True when a was at or below b on the previous step and is strictly above it now. "
      "For a level, pass it as both b_prev and b. None or NaN anywhere is no cross.");
  m.def(
      "crossed_below",
      [](std::optional<double> a_prev, std::optional<double> a, std::optional<double> b_prev,
         std::optional<double> b)
      { return pyCrossed(false, a_prev, a, b_prev, b); },
      py::arg("a_prev"), py::arg("a"), py::arg("b_prev"), py::arg("b"),
      "True when a was at or above b on the previous step and is strictly below it now. "
      "None or NaN anywhere is no cross.");
}

}  // namespace lrvx
