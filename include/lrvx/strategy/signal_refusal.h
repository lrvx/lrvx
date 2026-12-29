/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/strategy/signal.h"

#include <functional>
#include <string>
#include <string_view>

namespace lrvx
{

/// A signal that went nowhere: a pre-trade gate said no, or it was a Modify of
/// an order that is not on record. The emit that produced it returned an order
/// id all the same, so this is how its caller learns.
struct SignalRefusal
{
  /// A refused Modify that was put to the gates carries the symbol and side of
  /// the order it names.
  const Signal& signal;
  /// "kill_switch", "order_validator", "risk_manager" or "unknown_order".
  std::string_view token;
  /// The whole sentence for a person to read; it ends in the token.
  const std::string& reason;
};

using SignalRefusalHandler = std::function<void(const SignalRefusal&)>;

/// The sentence for a signal a gate dropped. `gate` is its name in words,
/// `detail` the reason the gate gave (may be empty), `outcome` where the
/// signal did not get to.
inline std::string droppedSignalReason(const Signal& signal, std::string_view gate,
                                       std::string_view token, std::string_view detail,
                                       std::string_view outcome)
{
  std::string why = "emit: ";
  why += signalTypeName(signal.type);
  why += " signal for order " + std::to_string(signal.orderId) + " on symbol " +
         std::to_string(signal.symbol) + " was dropped by the ";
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
