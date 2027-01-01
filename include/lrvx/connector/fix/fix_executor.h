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
#include "lrvx/execution/routable_executor.h"
#include "lrvx/util/base/time.h"

#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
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
    std::lock_guard<std::mutex> lk(m_);
    const std::optional<OrderId> id = orderOf(*e);
    if (!id)
    {
      return;
    }
    // OrdStatus (39) says whether the order is over: a venue may report its last
    // fill as ExecType=F, the same as every fill before it. New orders, partial
    // fills, replaces and last-look holds stay live.
    if (e->execType == ExecType::Fill || e->execType == ExecType::Canceled ||
        e->execType == ExecType::Rejected || isFinal(e->ordStatus))
    {
      drop(*id);
      return;
    }
    Live& l = live_.at(*id);
    if (e->orderId != 0)
    {
      call(venueIds_, l.venueId, e->orderId, *id);
    }
    // Only a replace that was taken renames. One that is still pending may be
    // refused, and the order then keeps the name it has.
    if (e->execType == ExecType::Replaced && e->clOrdId != 0)
    {
      call(names_, l.name, e->clOrdId, *id);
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
      drop(orderId);
      live_[orderId] = Live{symbol, side, quantity, orderId};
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
    c.origClOrdId = l.name;
    c.clOrdId = l.name;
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
    r.origClOrdId = l.name;
    r.clOrdId = l.name;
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
    uint64_t name{};     // the ClOrdID (11) it goes by, its OrderId until a replace renames it
    uint64_t venueId{};  // OrderID (37), 0 until a report tells it
  };
  using Ids = std::unordered_map<uint64_t, OrderId>;

  // The working order a report is about. 41 comes first: where it is present 11
  // may be the name of a request. 37 is for a report under a name that no
  // report has explained yet, as a fill of a replace that has not been answered.
  std::optional<OrderId> orderOf(const ExecutionReport& e) const
  {
    for (const uint64_t name : {e.origClOrdId, e.clOrdId})
    {
      if (name == 0)
      {
        continue;
      }
      if (live_.contains(name))
      {
        return name;
      }
      if (const auto it = names_.find(name); it != names_.end())
      {
        return it->second;
      }
    }
    if (const auto it = venueIds_.find(e.orderId); it != venueIds_.end())
    {
      return it->second;
    }
    // With no name at all, 37 is taken for the number the order was sent under.
    if (!e.hasName && e.clOrdId == 0 && e.origClOrdId == 0 && live_.contains(e.orderId))
    {
      return e.orderId;
    }
    return std::nullopt;
  }

  // From now on `id` is found under `next` instead of `current`.
  static void call(Ids& ids, uint64_t& current, uint64_t next, OrderId id)
  {
    if (current == next)
    {
      return;
    }
    uncall(ids, current, id);
    ids[next] = id;
    current = next;
  }

  static void uncall(Ids& ids, uint64_t name, OrderId id)
  {
    if (const auto it = ids.find(name); it != ids.end() && it->second == id)
    {
      ids.erase(it);
    }
  }

  static bool isFinal(const std::string& ordStatus)
  {
    return ordStatus == "2" || ordStatus == "4" || ordStatus == "8" || ordStatus == "C";
  }

  void forget(OrderId id)
  {
    std::lock_guard<std::mutex> lk(m_);
    drop(id);
  }

  // Under m_.
  void drop(OrderId id)
  {
    if (const auto it = live_.find(id); it != live_.end())
    {
      uncall(names_, it->second.name, id);
      uncall(venueIds_, it->second.venueId, id);
      live_.erase(it);
    }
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
  Ids names_;     // the renamed orders of live_, by the name they go by
  Ids venueIds_;  // the orders of live_ that a report has given an OrderID (37)
};

}  // namespace lrvx::fix
