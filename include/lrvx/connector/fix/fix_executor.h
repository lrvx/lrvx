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
 *
 * Every cancel and replace goes out under a ClOrdID (11) of its own, as FIX 4.4
 * has it, and an order that was replaced goes by the one of the replace. The
 * executor keeps track of them: onReport() answers with the OrderId. A cancel
 * that was refused along with the replace it was sent behind goes out again.
 */
#pragma once

#include "lrvx/connector/fix/fix_client_codec.h"
#include "lrvx/connector/fix/fix_initiator.h"
#include "lrvx/execution/routable_executor.h"
#include "lrvx/util/base/time.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <variant>
#include <vector>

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
  // Wire it as (or inside) the initiator's report handler. The answer is the
  // order the report is about, by the OrderId it was submitted under, whatever
  // the report calls it. Nothing = not an order of this executor, or one that
  // ended long ago.
  //
  // A cancel may be sent from here: the one that was refused because the venue
  // refused the replace before it. Hold no lock that the initiator's SendFn or
  // SeqObserver takes.
  std::optional<OrderId> onReport(const InboundReport& r)
  {
    std::optional<OrderId> id;
    bool sendHere = false;
    {
      std::lock_guard<std::mutex> lk(m_);
      if (const auto* no = std::get_if<CancelReject>(&r))
      {
        id = onRefused(*no);
      }
      else if (const auto* declined = std::get_if<BusinessReject>(&r))
      {
        id = onRefused(*declined);
      }
      else if (const auto* e = std::get_if<ExecutionReport>(&r))
      {
        id = onExecution(*e);
      }
      // A report can come inside a send of ours, which has the initiator locked.
      // That send takes care of the cancels when it is done.
      sendHere = !owed_.empty() && sending_ == 0;
    }
    if (sendHere)
    {
      sendOwed();
    }
    return id;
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
      live_[orderId] = Live{.symbol = symbol, .side = side, .quantity = quantity, .name = orderId};
    }
    const bool sent = send([&]
                           { return initiator_.submit(o, clock_()); });
    if (!sent)
    {
      std::lock_guard<std::mutex> lk(m_);
      drop(orderId);  // never sent: do not leave a phantom working order
    }
    sendOwed();
    return sent;
  }

  bool cancel(OrderId orderId) override
  {
    const bool sent = [&]
    {
      std::lock_guard<std::mutex> inTurn(changes_);
      return sendCancel(orderId, /*again*/ false);
    }();
    sendOwed();
    return sent;
  }

  // Amend in place: FIX 4.4 spells it OrderCancelReplaceRequest (35=G), and it
  // is a different message from a cancel followed by a new order -- the venue
  // may keep queue position across it. False = not sent, and the order stands
  // as it was.
  bool replace(OrderId orderId, int64_t priceRaw, int64_t quantityRaw)
  {
    const bool sent = [&]
    {
      std::lock_guard<std::mutex> inTurn(changes_);
      return sendReplace(orderId, priceRaw, quantityRaw);
    }();
    sendOwed();
    return sent;
  }

  size_t liveOrderCount()
  {
    std::lock_guard<std::mutex> lk(m_);
    return live_.size();
  }

 private:
  // A cancel or a replace that was sent and not answered.
  struct Request
  {
    uint64_t name{};  // 11
    uint64_t of{};    // 41, the order as the request calls it
    bool replaces{false};
    Quantity quantity{};   // of a replace
    bool doubted{false};   // a replace: a request that named the order by it was refused
    bool stranded{false};  // a cancel: the replace it names the order by was refused
  };
  using Requests = std::vector<Request>;
  struct Live
  {
    SymbolId symbol{};
    Side side{Side::BUY};
    Quantity quantity{};  // as the venue has it: of the order, then of the last replace it took
    uint64_t name{};      // the ClOrdID (11) it goes by, its OrderId until a replace renames it
    uint64_t venueId{};   // OrderID (37), 0 until a report tells it
    Requests requests{};  // oldest first
    // The name in the last cancel that was refused, for when the refusal of that
    // replace comes after it.
    uint64_t refusedAs{};
    bool owed{false};  // a cancel is to be sent again
  };
  using Ids = std::unordered_map<uint64_t, OrderId>;

  // Calls the initiator, with reports that come meanwhile told of it.
  template <class Fn>
  bool send(Fn&& fn)
  {
    struct Sending
    {
      FixRoutableExecutor& self;
      explicit Sending(FixRoutableExecutor& e) : self(e) { count(1); }
      ~Sending() { count(-1); }
      Sending(const Sending&) = delete;
      Sending& operator=(const Sending&) = delete;
      void count(int by)
      {
        std::lock_guard<std::mutex> lk(self.m_);
        self.sending_ += by;
      }
    } sending(*this);
    return fn();
  }

  // Sends the cancels that were refused along with the replace before them. No
  // lock of the executor is held here.
  void sendOwed()
  {
    while (const std::optional<OrderId> id = nextOwed())
    {
      std::lock_guard<std::mutex> inTurn(changes_);
      sendCancel(*id, /*again*/ true);
    }
  }

  std::optional<OrderId> nextOwed()
  {
    std::lock_guard<std::mutex> lk(m_);
    if (owed_.empty())
    {
      return std::nullopt;
    }
    const OrderId id = owed_.front();
    owed_.pop_front();
    return id;
  }

  // Under changes_.
  bool sendCancel(OrderId orderId, bool again)
  {
    const int64_t now = clock_();
    CancelRequest c;
    c.accountId = accountId_;
    {
      std::lock_guard<std::mutex> lk(m_);
      const auto it = live_.find(orderId);
      if (it == live_.end())
      {
        return false;  // nothing working under that id; a cancel would name no order
      }
      Live& l = it->second;
      if (again && !l.owed)
      {
        return false;  // another cancel went out since, or the id is a new order's
      }
      c.origClOrdId = nameForRequest(l);
      c.clOrdId = initiator_.newClOrdId(now);
      c.symbol = l.symbol;
      c.side = l.side;
      // A replace still on its way reaches the venue before this cancel does.
      const auto last = lastReplace(l);
      c.quantity = last == l.requests.rend() ? l.quantity : last->quantity;
      l.refusedAs = 0;
      l.owed = false;
      expect(l, {.name = c.clOrdId, .of = c.origClOrdId}, orderId);
    }
    if (send([&]
             { return initiator_.cancel(c, now); }))
    {
      return true;
    }
    unsent(orderId, c.clOrdId);
    return false;
  }

  // Under changes_.
  bool sendReplace(OrderId orderId, int64_t priceRaw, int64_t quantityRaw)
  {
    const int64_t now = clock_();
    bool givesUpCancel = false;
    CancelReplaceRequest r;
    r.price = Price::fromRaw(priceRaw);
    r.quantity = Quantity::fromRaw(quantityRaw);
    r.accountId = accountId_;
    {
      std::lock_guard<std::mutex> lk(m_);
      const auto it = live_.find(orderId);
      if (it == live_.end())
      {
        return false;
      }
      Live& l = it->second;
      r.origClOrdId = nameForRequest(l);
      r.clOrdId = initiator_.newClOrdId(now);
      r.symbol = l.symbol;
      r.side = l.side;
      givesUpCancel = l.refusedAs != 0 || l.owed;
      expect(l, {.name = r.clOrdId, .of = r.origClOrdId, .replaces = true, .quantity = r.quantity}, orderId);
    }
    if (send([&]
             { return initiator_.replace(r, now); }))
    {
      if (givesUpCancel)
      {
        forgetRefusedCancel(orderId);
      }
      return true;
    }
    unsent(orderId, r.clOrdId);
    return false;
  }

  // The caller knew of the refusal of a cancel, and has replaced the order since.
  void forgetRefusedCancel(OrderId id)
  {
    std::lock_guard<std::mutex> lk(m_);
    if (const auto it = live_.find(id); it != live_.end())
    {
      it->second.refusedAs = 0;
      it->second.owed = false;
    }
  }

  void unsent(OrderId id, uint64_t request)
  {
    std::lock_guard<std::mutex> lk(m_);
    // The order may have ended meanwhile, or the request been answered.
    const auto live = live_.find(id);
    if (live == live_.end())
    {
      return;
    }
    const auto it = requestOf(live->second, request);
    if (it != live->second.requests.end())
    {
      settle(live->second, it);
    }
  }

  // Everything below is under m_.

  std::optional<OrderId> onExecution(const ExecutionReport& e)
  {
    const std::optional<OrderId> id = orderOf(e.origClOrdId, e.clOrdId, e.orderId, e.hasName);
    if (!id)
    {
      return endedOrderOf(e.origClOrdId, e.clOrdId);
    }
    // OrdStatus (39) says whether the order is over: a venue may report its last
    // fill as ExecType=F, the same as every fill before it. New orders, partial
    // fills, replaces and last-look holds stay live.
    if (e.execType == ExecType::Fill || e.execType == ExecType::Canceled ||
        e.execType == ExecType::Rejected || isFinal(e.ordStatus))
    {
      end(*id);
      return id;
    }
    Live& l = live_.at(*id);
    if (e.orderId != 0)
    {
      call(venueIds_, l.venueId, e.orderId, *id);
    }
    // Only a replace that was taken renames. One that is still pending may be
    // refused, and the order then keeps the name it has.
    if (e.execType == ExecType::Replaced)
    {
      uint64_t name = e.clOrdId;
      if (const auto it = replaceOf(l, name); it != l.requests.end())
      {
        name = it->name;
        l.quantity = it->quantity;
        // Requests are answered in turn: no answer is coming for the ones before.
        settleReplaces(l, name, *id);
      }
      if (name != 0)
      {
        call(names_, l.name, name, *id);
      }
    }
    return id;
  }

  // A refused replace leaves the order with the name and the quantity it had.
  std::optional<OrderId> onRefused(const CancelReject& no)
  {
    constexpr int kReplace = 2;  // CxlRejResponseTo (434)
    constexpr int kPending = 3;  // CxlRejReason (102): an earlier request is being worked on
    auto id = orderOf(no.origClOrdId, no.clOrdId, no.orderId, /*hasName*/ true);
    if (!id && no.origClOrdId != 0)
    {
      id = orderAskedAs(no.origClOrdId);
    }
    if (!id)
    {
      return endedOrderOf(no.origClOrdId, no.clOrdId);
    }
    Live& l = live_.at(*id);
    auto it = requestOf(l, no.clOrdId);
    uint64_t of = it != l.requests.end() ? it->of : no.origClOrdId;
    if (it == l.requests.end() && no.clOrdId == 0)
    {
      it = no.responseTo == kReplace ? replaceOf(l, 0) : cancelOf(l);
      if (it != l.requests.end() && of == 0)
      {
        of = it->of;
      }
    }
    if (no.reason != kPending)
    {
      doubt(l, of);
    }
    if (it != l.requests.end())
    {
      settleRefused(l, it, *id);
    }
    return id;
  }

  std::optional<OrderId> onRefused(const BusinessReject& no)
  {
    const auto id = orderOf(0, no.refId, 0, /*hasName*/ true);
    if (!id)
    {
      return endedOrderOf(0, no.refId);
    }
    Live& l = live_.at(*id);
    const auto it = requestOf(l, no.refId);
    if (no.refMsgType == "D" && no.refId == *id)
    {
      end(*id);  // the order itself: the venue never took it
    }
    else if (it != l.requests.end())
    {
      doubt(l, it->of);
      settleRefused(l, it, *id);
    }
    return id;
  }

  // The working order a report is about. 41 comes first: where it is present 11
  // may be the name of a request. 37 is for a report under a name that no
  // report has explained yet, as a fill of a replace that has not been answered.
  std::optional<OrderId> orderOf(uint64_t origClOrdId, uint64_t clOrdId, uint64_t orderId,
                                 bool hasName) const
  {
    for (const uint64_t name : {origClOrdId, clOrdId})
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
    if (const auto it = venueIds_.find(orderId); it != venueIds_.end())
    {
      return it->second;
    }
    // With no name at all, 37 is taken for the number the order was sent under.
    if (!hasName && clOrdId == 0 && origClOrdId == 0 && live_.contains(orderId))
    {
      return orderId;
    }
    return std::nullopt;
  }

  // The order that a request on its way calls `name`, the name of a replace that
  // the venue has refused since.
  std::optional<OrderId> orderAskedAs(uint64_t name) const
  {
    const auto it = std::ranges::find_if(
        live_, [&](const auto& order)
        { return std::ranges::any_of(order.second.requests, [&](const Request& r)
                                     { return r.of == name; }); });
    return it == live_.end() ? std::nullopt : std::optional(it->first);
  }

  // The order of a report that came after the last one: a cancel that was too
  // late, a fill taken back.
  std::optional<OrderId> endedOrderOf(uint64_t origClOrdId, uint64_t clOrdId) const
  {
    for (const uint64_t name : {origClOrdId, clOrdId})
    {
      if (const auto it = ended_.find(name); name != 0 && it != ended_.end())
      {
        return it->second;
      }
    }
    return std::nullopt;
  }

  static Requests::iterator requestOf(Live& l, uint64_t name)
  {
    return std::find_if(l.requests.begin(), l.requests.end(),
                        [&](const Request& r)
                        { return r.name == name; });
  }

  // The replace an answer is about. Without a name it is the oldest one.
  static Requests::iterator replaceOf(Live& l, uint64_t name)
  {
    return std::find_if(l.requests.begin(), l.requests.end(),
                        [&](const Request& r)
                        { return r.replaces && (name == 0 || r.name == name); });
  }

  // The oldest cancel, for an answer without a name.
  static Requests::iterator cancelOf(Live& l)
  {
    return std::find_if(l.requests.begin(), l.requests.end(),
                        [](const Request& r)
                        { return !r.replaces; });
  }

  // The replace the next request counts on.
  static Requests::const_reverse_iterator lastReplace(const Live& l)
  {
    return std::find_if(l.requests.rbegin(), l.requests.rend(),
                        [](const Request& r)
                        { return r.replaces && !r.doubted; });
  }

  // A request that called the order `name` was refused. Where that is a replace
  // without an answer, the venue may not have taken it, and the next request
  // goes by the name before. The reason (102) does not decide: venues differ in
  // it. When the name the venue did confirm is refused too, the replaces are
  // tried again, so an order is never left under a name that only gets refusals.
  // A replace sent under a name that is passed over is no better than the name.
  static void doubt(Live& l, uint64_t name)
  {
    std::vector<uint64_t> refused{name};
    for (Request& r : l.requests)
    {
      if (name == l.name)
      {
        r.doubted = false;
      }
      else if (r.replaces && (r.name == name || std::ranges::find(refused, r.of) != refused.end()))
      {
        r.doubted = true;
        refused.push_back(r.name);
      }
    }
  }

  // 41 of the next request. FIX 4.4 has the client count on the replaces that
  // are on their way: the last one not refused names the order.
  static uint64_t nameForRequest(const Live& l)
  {
    const auto last = lastReplace(l);
    return last == l.requests.rend() ? l.name : last->name;
  }

  // Before the send: the answer may come while the message is being written.
  void expect(Live& l, const Request& r, OrderId id)
  {
    l.requests.push_back(r);
    names_[r.name] = id;
  }

  Requests::iterator settle(Live& l, Requests::iterator it)
  {
    names_.erase(it->name);
    return l.requests.erase(it);
  }

  // A cancel is refused when the replace it was sent behind is: the venue knows
  // no order of that name. The order works on, so the cancel goes out again, as
  // soon as both refusals are here and unless a later one is on its way. It ends:
  // each time takes a replace that the venue refused.
  void settleRefused(Live& l, Requests::iterator it, OrderId id)
  {
    const Request no = *it;
    const auto next = settle(l, it);
    if (no.replaces)
    {
      notTaken(l, no.name, id);
      return;
    }
    const bool another = std::any_of(next, l.requests.end(),
                                     [](const Request& r)
                                     { return !r.replaces; });
    if (another)
    {
      return;
    }
    if (no.stranded)
    {
      owe(l, id);
      return;
    }
    l.refusedAs = no.of;
  }

  // The venue refused the replace called `name`, and refuses what names it.
  void notTaken(Live& l, uint64_t name, OrderId id)
  {
    for (Request& r : l.requests)
    {
      r.stranded = r.stranded || (!r.replaces && r.of == name);
    }
    doubt(l, name);
    if (l.refusedAs == name)
    {
      owe(l, id);
    }
  }

  void owe(Live& l, OrderId id)
  {
    l.owed = true;
    owed_.push_back(id);
  }

  // The replace called `name` was taken. Of those before it, which get no answer
  // any more, so were the ones it was sent behind, and no other.
  void settleReplaces(Live& l, uint64_t name, OrderId id)
  {
    uint64_t taken = name;
    for (auto it = requestOf(l, name); it != l.requests.end();)
    {
      const Request r = *it;
      if (r.replaces)
      {
        it = settle(l, it);
        if (r.name == taken)
        {
          taken = r.of;
        }
        else
        {
          notTaken(l, r.name, id);
        }
      }
      if (it == l.requests.begin())
      {
        return;
      }
      --it;
    }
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

  void drop(OrderId id)
  {
    if (const auto it = live_.find(id); it != live_.end())
    {
      uncall(names_, it->second.name, id);
      uncall(venueIds_, it->second.venueId, id);
      for (const Request& r : it->second.requests)
      {
        names_.erase(r.name);
      }
      live_.erase(it);
    }
  }

  // The order is over. Its names are kept for the reports that may follow.
  void end(OrderId id)
  {
    const Live& l = live_.at(id);
    remember(id, id);
    remember(l.name, id);
    for (const Request& r : l.requests)
    {
      remember(r.name, id);
    }
    drop(id);
  }

  void remember(uint64_t name, OrderId id)
  {
    constexpr size_t kNames = 4096;
    if (!ended_.insert_or_assign(name, id).second)
    {
      return;
    }
    endedInTurn_.push_back(name);
    if (endedInTurn_.size() > kNames)
    {
      ended_.erase(endedInTurn_.front());
      endedInTurn_.pop_front();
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
  Ids names_;     // the orders of live_, by the name a replace gave them and by their requests
  Ids venueIds_;  // the orders of live_ that a report has given an OrderID (37)
  Ids ended_;     // the last orders that ended, by every name they had then
  std::deque<uint64_t> endedInTurn_;
  std::deque<OrderId> owed_;  // the orders with a cancel to send again
  int sending_{0};            // calls of the initiator that have not returned
};

}  // namespace lrvx::fix
