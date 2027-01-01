/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for
 * full license information.
 */

#pragma once

#include "lrvx/common.h"

namespace lrvx
{

// The router's own narrow order sink. Deliberately NOT
// lrvx::IOrderExecutor from execution/abstract_executor.h: that one is
// the full executor interface (submitOrder(const Order&), cancelOrder,
// replaceOrder, submitOCO, capabilities) and is what SimulatedExecutor
// implements. Two classes with the same fully-qualified name in one
// program is an ODR violation, so this one carries a distinct name.
class IRoutableExecutor
{
 public:
  virtual ~IRoutableExecutor() = default;

  // Price and Quantity, not two int64_t raws: this is the one call where a
  // swapped pair cannot be recovered afterwards, and the Decimal tags exist
  // precisely to make that swap a compile error.
  //
  // False = the order did not leave and never will, so the router may give it to
  // another exchange. An executor that cannot tell returns true.
  virtual bool submit(SymbolId symbol,
                      Side side,
                      Price price,
                      Quantity quantity,
                      OrderId orderId) = 0;

  // False = no cancel left, and the order may still be working.
  virtual bool cancel(OrderId orderId) = 0;
};

}  // namespace lrvx
