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

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "lrvx/backtest/account.h"
#include "lrvx/backtest/fee_schedule.h"
#include "lrvx/backtest/liquidation_engine.h"
#include "lrvx/backtest/simulated_executor.h"
#include "lrvx/error/lrvx_error.h"

namespace py = pybind11;

namespace lrvx
{

// What the exchange of a run with strategy_time='receive' is made of: its
// executor and the parts of its venue stack. They know of fills that the
// strategy has yet to hear of, so for the run they are refused to Python. The
// GIL guards the list.
class AheadOfStrategy
{
 public:
  explicit AheadOfStrategy(std::vector<const void*> parts) : _parts(std::move(parts))
  {
    all().insert(all().end(), _parts.begin(), _parts.end());
  }
  // Another run may have added its own since, the same stack among them.
  ~AheadOfStrategy()
  {
    for (const void* part : _parts)
    {
      all().erase(std::ranges::find(all(), part));
    }
  }
  AheadOfStrategy(const AheadOfStrategy&) = delete;
  AheadOfStrategy& operator=(const AheadOfStrategy&) = delete;

  static void refuse(const void* part, const std::string& what)
  {
    if (std::ranges::contains(all(), part))
    {
      throw LrvxError("E_RUN_005",
                      what +
                          ": during a run with strategy_time='receive' the exchange is ahead "
                          "of the strategy, which has yet to hear of its last fills. Use the "
                          "position, the orders and the callbacks of the strategy, and read "
                          "this before or after the run.");
    }
  }

 private:
  static std::vector<const void*>& all()
  {
    static std::vector<const void*> parts;
    return parts;
  }

  std::vector<const void*> _parts;
};

// Every call from Python takes its object through the caster, also one of a
// method that was looked up before the run.
template <typename T>
class AheadCaster : public py::detail::type_caster_base<T>
{
 public:
  bool load(py::handle src, bool convert)
  {
    if (!py::detail::type_caster_base<T>::load(src, convert))
    {
      return false;
    }
    AheadOfStrategy::refuse(this->value, Py_TYPE(src.ptr())->tp_name);
    return true;
  }
};

}  // namespace lrvx

namespace pybind11::detail
{
template <>
class type_caster<lrvx::SimulatedExecutor> : public lrvx::AheadCaster<lrvx::SimulatedExecutor>
{
};
template <>
class type_caster<lrvx::Account> : public lrvx::AheadCaster<lrvx::Account>
{
};
template <>
class type_caster<lrvx::LiquidationEngine> : public lrvx::AheadCaster<lrvx::LiquidationEngine>
{
};
template <>
class type_caster<lrvx::FeeSchedule> : public lrvx::AheadCaster<lrvx::FeeSchedule>
{
};
}  // namespace pybind11::detail
