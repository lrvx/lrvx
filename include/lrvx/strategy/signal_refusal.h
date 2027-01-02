/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/execution/abstract_executor.h"
#include "lrvx/strategy/signal.h"

#include <functional>
#include <string>
#include <string_view>

namespace lrvx
{

/// A signal that went nowhere: a pre-trade gate said no, it was a Modify of an
/// order that is not on record, or the executor does not implement the call it
/// needs. The emit that produced it returned an order id all the same, so this
/// is how its caller learns at once. The strategy is told with an order event
/// after the callback it emitted from, see refused_order.h.
struct SignalRefusal
{
  /// A refused Modify that was put to the gates carries the symbol and side of
  /// the order it names.
  const Signal& signal;
  /// "kill_switch", "order_validator", "risk_manager", "unknown_order" or
  /// "unsupported_by_executor".
  std::string_view token;
  /// The whole sentence for a person to read; it ends in the token.
  const std::string& reason;
};

using SignalRefusalHandler = std::function<void(const SignalRefusal&)>;

inline constexpr std::string_view kUnsupportedByExecutor = "unsupported_by_executor";

/// The `detail` of a signal dropped because the executor leaves `call` out.
constexpr std::string_view missingCallDetail(ExecutorCall call)
{
  switch (call)
  {
    case ExecutorCall::Cancel:
    case ExecutorCall::CancelAll:
      return "it does not implement cancel";
    case ExecutorCall::Replace:
      return "it does not implement replace";
    case ExecutorCall::SubmitOco:
      return "it does not implement submit OCO";
  }
  return {};
}

/// The sentence for a dropped signal. `gate` is what dropped it in words,
/// `detail` the reason that gave (may be empty), `outcome` where the signal did
/// not get to.
inline std::string droppedSignalReason(const Signal& signal, std::string_view gate,
                                       std::string_view token, std::string_view detail,
                                       std::string_view outcome)
{
  std::string why = "emit: ";
  why += signalTypeName(signal.type);
  why += " signal";
  // A cancel-all names no order, and a cancel no symbol.
  if (signal.orderId != 0)
  {
    why += " for order " + std::to_string(signal.orderId);
  }
  if (signal.symbol != 0)
  {
    why += " on symbol " + std::to_string(signal.symbol);
  }
  why += " was dropped by the ";
  why += gate;
  if (!detail.empty())
  {
    why += " (";
    why += detail;
    why += ")";
  }
  why += "; ";
  why += outcome;
  why += " [";
  why += token;
  why += "]";
  return why;
}

}  // namespace lrvx
