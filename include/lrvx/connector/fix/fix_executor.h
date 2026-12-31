/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * A FIX counterparty behind the router's order sink. FixRoutableExecutor
 * implements IRoutableExecutor over a FixInitiator, so OrderRouter registers
 * several FIX counterparties the way it registers any other executor and
 * switches between them on its own routing strategy.
 *
 * The router's cancel() carries only an OrderId, while FIX wants the symbol and
 * side of the order being cancelled. The executor therefore remembers the few
 * bytes of each live order it submitted and drops the entry on the terminal
 * report, so the map tracks what is actually working rather than everything the
 * session ever sent.
 */
#pragma once

#include "lrvx/connector/fix/fix_client_codec.h"
#include "lrvx/connector/fix/fix_initiator.h"
#include "lrvx/execution/order_router.h"
#include "lrvx/util/base/time.h"

#include <cstdint>
#include <functional>
#include <mutex>
#include <unordered_map>
#include <variant>

namespace lrvx::fix
{

class FixRoutableExecutor : public IRoutableExecutor
{
 public:
  // Wall-clock nanoseconds, for SendingTime (52) and the session timers. FIX
  // timestamps are UTC, so this is deliberately not the steady clock.
  using ClockFn = std::function<int64_t()>;

  explicit FixRoutableExecutor(FixInitiator& initiator, uint64_t accountId = 0)
      : initiator_(initiator), accountId_(accountId)
  {
  }

  void setClock(ClockFn fn) { clock_ = std::move(fn); }

  // Feed every inbound report through this so the live-order map stays honest.
  // Wire it as (or inside) the initiator's report handler.
  void onReport(const InboundReport& r)
  {
    const auto* e = std::get_if<ExecutionReport>(&r);
    if (e == nullptr)
    {
      return;
    }
    // OrdStatus (39) says whether the order is over: a venue may report its last
    // fill as ExecType=F, the same as every fill before it. New orders, partial
    // fills, replaces and last-look holds stay live.
    if (e->execType == ExecType::Fill || e->execType == ExecType::Canceled ||
        e->execType == ExecType::Rejected || isFinal(e->ordStatus))
    {
      forget(e->clOrdId != 0 ? e->clOrdId : e->orderId);
    }
  }

  bool submit(SymbolId symbol, Side side, Price price, Quantity quantity,
              OrderId orderId) override
  {
    NewOrderRequest o;
    o.clOrdId = orderId;
    o.symbol = symbol;
    o.side = side;
    o.type = price.raw() == 0 ? OrderType::MARKET : OrderType::LIMIT;
    o.price = price;
    o.quantity = quantity;
    o.accountId = accountId_;
    {
      std::lock_guard<std::mutex> lk(m_);
      live_[orderId] = Live{symbol, side, quantity};
    }
    if (!initiator_.submit(o, clock_()))
    {
      forget(orderId);  // never sent: do not leave a phantom working order
      return false;
    }
    return true;
  }

  bool cancel(OrderId orderId) override
  {
    std::lock_guard<std::mutex> inTurn(changes_);
    Live l{};
    {
      std::lock_guard<std::mutex> lk(m_);
      const auto it = live_.find(orderId);
      if (it == live_.end())
      {
        return false;  // nothing working under that id; a cancel would name no order
      }
      l = it->second;
    }
    CancelRequest c;
    c.origClOrdId = orderId;
    c.clOrdId = orderId;
    c.symbol = l.symbol;
    c.side = l.side;
    c.quantity = l.quantity;
    c.accountId = accountId_;
    return initiator_.cancel(c, clock_());
  }

  // Amend in place: FIX 4.4 spells it OrderCancelReplaceRequest (35=G), and it
  // is a different message from a cancel followed by a new order -- the venue
  // may keep queue position across it. False = not sent, and the order stands
  // as it was.
  bool replace(OrderId orderId, int64_t priceRaw, int64_t quantityRaw)
  {
    std::lock_guard<std::mutex> inTurn(changes_);
    Live l{};
    {
      std::lock_guard<std::mutex> lk(m_);
      const auto it = live_.find(orderId);
      if (it == live_.end())
      {
        return false;
      }
      l = it->second;
    }
    CancelReplaceRequest r;
    r.origClOrdId = orderId;
    r.clOrdId = orderId;
    r.symbol = l.symbol;
    r.side = l.side;
    r.price = Price::fromRaw(priceRaw);
    r.quantity = Quantity::fromRaw(quantityRaw);
    r.accountId = accountId_;
    if (!initiator_.replace(r, clock_()))
    {
      return false;
    }
    std::lock_guard<std::mutex> lk(m_);
    const auto it = live_.find(orderId);
    if (it != live_.end())
    {
      it->second.quantity = r.quantity;
    }
    return true;
  }

  size_t liveOrderCount()
  {
    std::lock_guard<std::mutex> lk(m_);
    return live_.size();
  }

 private:
  struct Live
  {
    SymbolId symbol{};
    Side side{Side::BUY};
    Quantity quantity{};
  };

  static bool isFinal(const std::string& ordStatus)
  {
    return ordStatus == "2" || ordStatus == "4" || ordStatus == "8" || ordStatus == "C";
  }

  void forget(OrderId id)
  {
    std::lock_guard<std::mutex> lk(m_);
    live_.erase(id);
  }

  static int64_t wallClockNs()
  {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
  }

  FixInitiator& initiator_;
  uint64_t accountId_;
  ClockFn clock_{&FixRoutableExecutor::wallClockNs};
  // Held while a cancel or a replace is sent, so the next one has the quantity
  // that this one has left. Taken before m_.
  std::mutex changes_;
  std::mutex m_;
  std::unordered_map<OrderId, Live> live_;
};

}  // namespace lrvx::fix
