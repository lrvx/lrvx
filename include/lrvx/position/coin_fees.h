/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2027 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/common.h"
#include "lrvx/execution/events/order_event.h"

#include <cstdint>
#include <cstdlib>
#include <functional>

namespace lrvx
{

// The size increment of a symbol's orders at its venue; zero when not known.
using SizeStepOf = std::function<Quantity(SymbolId)>;

namespace detail
{

// What a venue has kept of one position in the coin itself (OrderEvent::baseFee).
// Of 1 bought 0.999 is held, and the sale that closes it can only be of 0.99
// where 0.01 is the step: what is left then is no position.
//
// The venue may fill the order that closes it in parts. What a part has left is
// remembered until a fill of another order, and the next part goes on from it: the
// position after an order does not depend on how the order was split.
class CoinFees
{
 public:
  // The trackers tell of these two with every fill, also before the first fee.
  void onOpenedFromFlat() { _isReduced = false; }
  void onReduced(OrderId orderId)
  {
    _isReduced = true;
    _reducedBy = orderId;
  }

  // The fill of `ev` has made the position `held`, in raws. Returns what is held
  // after its fee.
  int64_t settle(const OrderEvent& ev, int64_t held, const SizeStepOf& stepOf)
  {
    const int64_t fee = ev.baseFee.raw();
    if (_orderId == 0 && ev.fillQty.isZero())
    {
      _orderId = _reducedBy;  // filled before the first fee
    }
    const bool isSameOrder = ev.order.id != 0 && ev.order.id == _orderId;
    if (!isSameOrder && !ev.fillQty.isZero())
    {
      if (_isClosed)
      {
        _total = _dropped = 0;
        _isClosed = false;
      }
      _orderId = ev.order.id;
      _orderFees = 0;
    }

    const int64_t traded = held + _dropped;
    const int64_t left = traded - fee;
    _total += fee;
    _isReduced = _isReduced || _isClosed;
    // Closed when the fills make it 0, with the fees or without them, and when
    // what is left of it cannot be traded.
    _isClosed = left == 0 || traded + _orderFees == 0 ||
                (_total != 0 && (left + _total == 0 ||
                                 (_isReduced && isBelowStep(ev.order.symbol, left, stepOf))));
    if (isSameOrder || !ev.fillQty.isZero())
    {
      _orderFees += fee;
    }
    _dropped = _isClosed ? left : 0;
    return _isClosed ? 0 : left;
  }

 private:
  static bool isBelowStep(SymbolId symbol, int64_t left, const SizeStepOf& stepOf)
  {
    return stepOf && std::abs(left) < stepOf(symbol).raw();
  }

  int64_t _total{0};
  // Of the order that was filled last.
  OrderId _orderId{0};
  int64_t _orderFees{0};
  OrderId _reducedBy{0};
  int64_t _dropped{0};
  bool _isClosed{false};
  bool _isReduced{false};
};

}  // namespace detail
}  // namespace lrvx
