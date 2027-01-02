/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include <optional>

#include "lrvx/common.h"
#include "lrvx/engine/abstract_market_data_subscriber.h"
#include "lrvx/engine/abstract_subsystem.h"

namespace lrvx
{

class ISignalHandler;
class IPositionManager;
struct OrderEvent;

class IStrategy : public ISubsystem, public IMarketDataSubscriber
{
 public:
  virtual ~IStrategy() = default;

  virtual void setSignalHandler(ISignalHandler*) {}
  virtual void setPositionManager(IPositionManager*) {}

  // Forwarded by the runner each time the executor publishes an
  // OrderEvent for an order this strategy emitted. Default no-op so
  // callers don't have to override; the concrete Strategy dispatches
  // to virtual `onSymbolFill` / `onSymbolOrderUpdate` based on
  // status.
  virtual void onOrderEvent(const OrderEvent&) {}

  // The position in the symbol has been set, not filled: seeded at the start of
  // a live host, or corrected to that of the account. `entry` is its average
  // entry price, empty when it keeps the one it had.
  virtual void onPositionSet(SymbolId /*symbol*/, std::optional<Price> /*entry*/) {}

  // The size increment of the symbol's orders, zero when it is not known. A live
  // host asks for it, from any thread, to tell what is left of a closed position
  // once the venue has taken its fee in the coin itself.
  virtual Quantity sizeStep(SymbolId /*symbol*/) const { return {}; }
};

}  // namespace lrvx
