/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

// The overfitting checks refuse a NaN or an infinite input: a comparison with
// NaN is false, so it would switch the check off and leave a confident answer.

#include "lrvx/error/lrvx_error.h"

#include <cmath>
#include <cstddef>
#include <string>

namespace lrvx::stats
{

// Throws LrvxError E_VAL_002 when `value` is not finite.
inline void requireFinite(const char* function, const std::string& argument, double value)
{
  if (!std::isfinite(value))
  {
    throw lrvx::LrvxError("E_VAL_002", std::string(function) + ": " + argument + " is " +
                                           std::to_string(value) + ", every value must be finite");
  }
}

// Throws LrvxError E_VAL_002 naming the first value of `values` that is not
// finite. A row-major matrix gives its row length as `columns`, and the error
// names the row and the column; 0 means a plain array, named by its index.
inline void requireFinite(const char* function, const char* argument, const double* values,
                          std::size_t count, std::size_t columns = 0)
{
  if (values == nullptr)
  {
    return;
  }
  for (std::size_t i = 0; i < count; ++i)
  {
    if (!std::isfinite(values[i]))
    {
      const std::string where =
          columns == 0 ? "[" + std::to_string(i) + "]"
                       : " at row " + std::to_string(i / columns) + ", column " +
                             std::to_string(i % columns);
      requireFinite(function, argument + where, values[i]);
    }
  }
}

}  // namespace lrvx::stats
