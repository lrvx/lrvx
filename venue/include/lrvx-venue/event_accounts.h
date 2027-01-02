/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */
#pragma once

#include "lrvx-venue/messages.h"

#include <cstdint>
#include <variant>

namespace lrvx::venue
{

// The accounts an outbound event belongs to, written into `out` (n is 0, 1 or
// 2; `Trade`, `FillHeld` and `FillRejected` name both sides). Account 0 means
// unrouteable. The one place that says whose an event is: delivery
// (SessionRegistry) and the replay of a window (journal_window.h) both ask here.
inline void accountsOf(const OutboundEvent& e, uint64_t out[2], int& n)
{
  // TradingStatusChanged, DerivativesUpdated: nobody's in particular.
  static_assert(std::variant_size_v<OutboundEvent> == 17,
                "a new event: say here whose it is, or its owner never hears of it");
  n = 0;
  if (const auto* a = std::get_if<OrderAccepted>(&e))
  {
    out[n++] = a->account;
  }
  else if (const auto* r = std::get_if<OrderRejected>(&e))
  {
    out[n++] = r->account;
  }
  else if (const auto* r = std::get_if<CancelRejected>(&e))
  {
    out[n++] = r->account;
  }
  else if (const auto* t = std::get_if<Trade>(&e))
  {
    out[n++] = t->makerAccount;
    out[n++] = t->takerAccount;
  }
  else if (const auto* x = std::get_if<OrderExecuted>(&e))
  {
    out[n++] = x->account;
  }
  else if (const auto* c = std::get_if<OrderCanceled>(&e))
  {
    out[n++] = c->account;
  }
  else if (const auto* m = std::get_if<OrderModified>(&e))
  {
    out[n++] = m->account;
  }
  else if (const auto* g = std::get_if<OrderTriggered>(&e))
  {
    out[n++] = g->account;
  }
  else if (const auto* fh = std::get_if<FillHeld>(&e))
  {
    out[n++] = fh->makerAccount;
    out[n++] = fh->takerAccount;
  }
  else if (const auto* fr = std::get_if<FillRejected>(&e))
  {
    out[n++] = fr->takerAccount;
    out[n++] = fr->makerAccount;
  }
  else if (const auto* mp = std::get_if<MmpTriggered>(&e))
  {
    out[n++] = mp->accountId;
  }
  else if (const auto* f = std::get_if<FeeCharged>(&e))
  {
    out[n++] = f->account;
  }
  else if (const auto* l = std::get_if<Liquidation>(&e))
  {
    out[n++] = l->account;
  }
  else if (const auto* b = std::get_if<BalanceUpdate>(&e))
  {
    out[n++] = b->account;
  }
  else if (const auto* p = std::get_if<PositionAdjusted>(&e))
  {
    out[n++] = p->account;
  }
}

}  // namespace lrvx::venue
