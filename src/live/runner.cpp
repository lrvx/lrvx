/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/live/runner.h"

namespace lrvx
{

void Runner::onTrade(const TradeEvent& event)
{
  callStrategies(
      [&]
      {
        for (IStrategy* strategy : strategies())
        {
          strategy->onTrade(event);
        }
      });
  if (const auto recorder = _recorder.get())
  {
    recorder->onTrade(event);
  }
}

void Runner::onBookUpdate(const BookUpdateEvent& event)
{
  callStrategies(
      [&]
      {
        for (IStrategy* strategy : strategies())
        {
          strategy->onBookUpdate(event);
        }
      });
  if (const auto recorder = _recorder.get())
  {
    recorder->onBookUpdate(event);
  }
}

void Runner::onBar(const BarEvent& event)
{
  callStrategies(
      [&]
      {
        for (IStrategy* strategy : strategies())
        {
          strategy->onBar(event);
        }
      });
}

void Runner::onOrderEvent(const OrderEvent& event)
{
  // Counted first, so that a Modify emitted from the callback is judged
  // against what is left.
  if (!event.isOfEarlierOrder)
  {
    signals().orders().countFill(event.order.id, event.fillQty);
  }
  callStrategies([&]
                 { deliver(event); });
}

}  // namespace lrvx
