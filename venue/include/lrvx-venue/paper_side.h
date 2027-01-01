/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */
#pragma once

#include "lrvx/book/resting_order.h"

#include <cstddef>
#include <vector>

namespace lrvx::venue
{

// One side of a resting book as a sweep would leave it, with the book itself
// untouched. The matcher runs an all-or-none order over it to learn whether the
// order fills, so it answers the calls a sweep makes on a book, and in the same
// order: a filled order gives way to the next, and an iceberg shows its next
// peak from the tail of its level.
//
// Orders are copied as the sweep comes to them, so what it costs is the depth
// the order takes and not the depth of the book.
template <class Book>
class PaperSide
{
 public:
  void open(const Book& book, Side side)
  {
    book_ = &book;
    next_ = book.peekBest(side);
    queue_.clear();
    requeued_.clear();
    at_ = 0;
  }

  const RestingOrder* peekBest(Side)
  {
    while (true)
    {
      for (; at_ < queue_.size(); ++at_)
      {
        if (!queue_[at_].leaves.isZero())
        {
          return &queue_[at_];
        }
      }
      queue_.clear();
      at_ = 0;
      if (next_ != nullptr && (requeued_.empty() || next_->price == requeued_.front().price))
      {
        copyNext();
      }
      else if (!requeued_.empty())
      {
        queue_.swap(requeued_);
      }
      else
      {
        return nullptr;
      }
    }
  }

  void fillBest(Side side, Quantity by)
  {
    if (peekBest(side) != nullptr)
    {
      consume(queue_[at_], by);
    }
  }

  void bestLevel(Side side, std::vector<RestingOrder>& out)
  {
    out.clear();
    const RestingOrder* best = peekBest(side);
    if (best == nullptr)
    {
      return;
    }
    const Price price = best->price;
    while (next_ != nullptr && next_->price == price)
    {
      copyNext();
    }
    for (const auto* part : {&queue_, &requeued_})
    {
      for (const RestingOrder& o : *part)
      {
        if (!o.leaves.isZero())
        {
          out.push_back(o);
        }
      }
    }
    queue_ = out;
    requeued_.clear();
    at_ = 0;
  }

  void consumeById(OrderId id, Quantity by)
  {
    if (RestingOrder* o = find(id))
    {
      consume(*o, by);
    }
  }

  void cancel(OrderId id)
  {
    if (RestingOrder* o = find(id))
    {
      o->leaves = Quantity{};
    }
  }

 private:
  void copyNext()
  {
    queue_.push_back(*next_);
    next_ = book_->orderAfter(next_->id);
  }

  // A sweep works through a level in queue order, so the search goes on from
  // the last order found.
  RestingOrder* find(OrderId id)
  {
    for (size_t tried = 0; tried < queue_.size(); ++tried, ++found_)
    {
      found_ = found_ < queue_.size() ? found_ : 0;
      if (queue_[found_].id == id)
      {
        return &queue_[found_];
      }
    }
    return nullptr;
  }

  // An order with nothing shown is off this side.
  void consume(RestingOrder& o, Quantity by)
  {
    o.leaves -= by;
    if (o.leaves.isZero() && !o.hidden.isZero())
    {
      RestingOrder next = o;
      next.leaves = (o.peak < o.hidden) ? o.peak : o.hidden;
      next.hidden = o.hidden - next.leaves;
      requeued_.push_back(next);
    }
  }

  const Book* book_{nullptr};
  const RestingOrder* next_{nullptr};   // the first order not copied yet
  std::vector<RestingOrder> queue_;     // the best level, as far as it is copied
  std::vector<RestingOrder> requeued_;  // its icebergs that show another peak, behind all of it
  size_t at_{0};
  size_t found_{0};
};

}  // namespace lrvx::venue
