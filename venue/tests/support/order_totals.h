/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */
#pragma once

// What the reports add up to, order by order.
//
// Every report about an order states a running total, and the trades say what
// that total has to be. This follows both: it adds up the trades itself, and
// holds each report to the sum. Nothing here asks the engine anything, so a
// total the engine keeps wrongly and reports faithfully is still a failure.
//
// Orders are never amended in the streams this reads: an amend gives an order a
// new size, and the size an order came with is what the reports are held to.

#include "lrvx-venue/messages.h"

#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace lrvx::venue::test
{

class OrderTotals
{
 public:
  struct Order
  {
    Quantity size{};    // what is still owed or done: the size it came with, less decrements
    Quantity traded{};  // the sum of its trades
    Quantity held{};    // sitting in open last-look holds
    uint64_t account{};
    bool finished{false};  // told its owner that nothing more is coming
    bool canceled{false};  // told its owner that the rest is gone; only holds are left of it
    bool reduceOnly{false};
    // Whether `size` is what the order has, or only the most it can have: a
    // reduce-only order is cut to the position when it enters the book, and
    // nothing says so until a report states a size or the command is over.
    bool exact{true};
  };

  // A decrement shrinks an order without a trade, so a stream that uses it can
  // only bound the size from above.
  explicit OrderTotals(bool decrements = false) : decrements_(decrements) {}

  void submitted(const NewOrder& o)
  {
    orders_[o.id] = {o.quantity, {}, {}, o.accountId, false, false, o.reduceOnly, true};
    entering(o.id);
  }

  // The maker is answering this hold (0: nobody is). The next trade between its
  // two orders is the hold's own, and a refusal that carries its number is
  // about the answer, not about an order.
  void answering(uint64_t heldId) { answering_ = heldId; }

  void on(const OutboundEvent& e)
  {
    std::visit([this](const auto& x)
               { read(x); }, e);
  }

  // Nothing more comes of the command that is being read.
  void done()
  {
    answering_ = 0;
    settleAll();
    for (const OrderId id : entering_)
    {
      Order& o = orders_[id];
      if (!o.exact)
      {
        // It neither rested nor was canceled, so what it did is all it had.
        o.size = o.traded + o.held;
        o.exact = true;
      }
    }
    entering_.clear();
  }

  const std::map<OrderId, Order>& orders() const { return orders_; }
  // The first report that did not add up; empty while they all do.
  const std::string& failure() const { return failure_; }

  void fail(OrderId id, const std::string& what)
  {
    if (failure_.empty())
    {
      failure_ = "order " + std::to_string(id) + ": " + what;
    }
  }

 private:
  struct Hold
  {
    OrderId maker{};
    OrderId taker{};
    Quantity qty{};
  };
  // A report of what is left of an order that has holds open. Quantity that
  // comes back from a refused hold is reported ahead of the refusal, so only
  // the next event says whether that hold is still to be counted.
  struct Unsettled
  {
    OrderId id{};
    Quantity leaves{};
    bool canceled{false};
  };

  template <class T>
  void read(const T&)
  {
  }

  void read(const OrderAccepted& x)
  {
    total(x.id, x.cumQty, "OrderAccepted");
    if (orders_[x.id].canceled)
    {
      fail(x.id, "OrderAccepted after OrderCanceled");
    }
    unsettled_.push_back({x.id, x.leavesQty, false});
    if (orders_[x.id].held.isZero())
    {
      settleAll();
    }
  }

  void read(const OrderTriggered& x)
  {
    settleAll();
    entering(x.id);
  }

  void read(const OrderRejected& x)
  {
    if (answering_ == 0 || x.id != answering_)
    {
      close(x.id, "OrderRejected");
    }
  }

  void read(const Trade& x)
  {
    settleAll();
    const auto hold = holds_.find(answering_);
    const bool settles = hold != holds_.end() && hold->second.maker == x.makerId &&
                         hold->second.taker == x.takerId;
    for (const OrderId id : {x.makerId, x.takerId})
    {
      Order& o = orders_[id];
      if (o.finished)
      {
        fail(id, "traded after its last report");
      }
      o.traded += x.quantity;
      if (settles)
      {
        o.held -= x.quantity;
      }
      if (o.traded > o.size)
      {
        fail(id, "traded more than its size");
      }
    }
    if (settles)
    {
      holds_.erase(hold);
      answering_ = 0;
    }
  }

  void read(const OrderExecuted& x)
  {
    total(x.id, x.cumQty, "OrderExecuted");
    remaining(x.id, x.leavesQty, Quantity{}, "OrderExecuted");
    if (x.complete != x.leavesQty.isZero())
    {
      fail(x.id, "OrderExecuted is complete with quantity left, or the other way round");
    }
    if (x.complete)
    {
      close(x.id, "OrderExecuted");
    }
  }

  void read(const OrderCanceled& x)
  {
    total(x.id, x.cumQty, "OrderCanceled");
    orders_[x.id].canceled = true;
    unsettled_.push_back({x.id, x.leavesQty, true});
    if (orders_[x.id].held.isZero())
    {
      settleAll();
    }
  }

  void read(const OrderModified& x)
  {
    // A refusal begins with one of these, for the maker it puts back, so a
    // report from before it was made with that hold still open.
    settleAll();
    const Order& o = orders_[x.id];
    total(x.id, x.cumQty, "OrderModified");
    if (o.finished || o.canceled)
    {
      fail(x.id, "OrderModified after OrderCanceled, or after its last report");
    }
    // Everything the order has in the book, its reserve included. A hold is in
    // it until the refusal, which comes after the report that puts the
    // quantity back.
    if (x.leavesQty.isZero() || x.leavesQty + o.traded > o.size)
    {
      fail(x.id, "OrderModified states a size the order cannot have");
    }
  }

  void read(const FillHeld& x)
  {
    settleAll();
    holds_[x.heldId] = {x.makerId, x.takerId, x.qty};
    orders_[x.makerId].held += x.qty;
    orders_[x.takerId].held += x.qty;
    total(x.takerId, x.cumQty, "FillHeld");
  }

  void read(const FillRejected& x)
  {
    const auto hold = holds_.find(x.heldId);
    if (hold == holds_.end())
    {
      fail(x.takerId, "FillRejected for a hold that is not open");
      return;
    }
    orders_[hold->second.maker].held -= hold->second.qty;
    orders_[hold->second.taker].held -= hold->second.qty;
    holds_.erase(hold);
    settleAll();
    total(x.takerId, x.cumQty, "FillRejected");
  }

  void entering(OrderId id)
  {
    Order& o = orders_[id];
    o.exact = !o.reduceOnly;
    entering_.push_back(id);
  }

  void settleAll()
  {
    for (const Unsettled& u : std::exchange(unsettled_, {}))
    {
      Order& o = orders_[u.id];
      remaining(u.id, u.leaves, o.held, u.canceled ? "OrderCanceled" : "OrderAccepted");
      if (u.canceled)
      {
        o.size = o.traded + o.held;  // a hold outlives the cancel of the rest of its order
        if (o.held.isZero())
        {
          close(u.id, "OrderCanceled");
        }
      }
    }
  }

  void total(OrderId id, Quantity cum, const char* report)
  {
    if (cum != orders_[id].traded)
    {
      fail(id, std::string(report) + " states " + std::to_string(cum.toDouble()) +
                   " filled, its trades add up to " +
                   std::to_string(orders_[id].traded.toDouble()));
    }
  }

  void remaining(OrderId id, Quantity leaves, Quantity held, const char* report)
  {
    Order& o = orders_[id];
    const Quantity whole = o.traded + leaves + held;
    if (decrements_ || !o.exact ? whole > o.size : whole != o.size)
    {
      fail(id, std::string(report) + " leaves " + std::to_string(leaves.toDouble()) + " of " +
                   std::to_string(o.size.toDouble()) + " after " +
                   std::to_string(o.traded.toDouble()) + " filled");
    }
    o.size = whole;
    o.exact = true;
  }

  void close(OrderId id, const char* report)
  {
    Order& o = orders_[id];
    if (o.finished)
    {
      fail(id, std::string(report) + " after its last report");
    }
    o.finished = true;
  }

  std::map<OrderId, Order> orders_;
  std::map<uint64_t, Hold> holds_;
  std::vector<Unsettled> unsettled_;
  std::vector<OrderId> entering_;
  uint64_t answering_{0};
  bool decrements_{false};
  std::string failure_;
};

}  // namespace lrvx::venue::test
