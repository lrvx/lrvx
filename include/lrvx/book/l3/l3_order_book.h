/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * WHEN TO USE: order-level (L3) market-data book -- tracks individual resting
 * orders from an exchange L3 feed: add/cancel/modify by id, FIFO queue per
 * price level, fixed capacity. No matching. For aggregate L2 depth use
 * lrvx/book/nlevel_order_book.h; for the venue matcher's resting book use
 * lrvx/book/ladder_book.h.
 */

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "lrvx/book/l3/l3_snap_shot.h"
#include "lrvx/common.h"

namespace lrvx
{
#ifdef LRVX_UNIT_TEST
class L3OrderBookProbe;
#endif

enum class OrderStatus : uint8_t
{
  Ok,
  NoCapacity,
  NotFound,
  Extant
};

// Heap, not stack. At the default MaxOrders this object is about 1.7 MB of
// preallocated arena, 2.4 MB in a build with assertions -- the point of the
// class -- which is a fifth of a thread's stack on Linux and more than a whole
// thread's stack on Windows, where the default is one megabyte. A `L3OrderBook<> book;` local builds
// cleanly everywhere and crashes on Windows at the first touch.
template <std::size_t MaxOrders = 8192>
class L3OrderBook
/*
 * Purpose:
 * - Record orders resting on the book: at what price, on which side, and at what quantity
 * Invariants:
 * - Compile time fixed capacity
 * - Zero runtime allocations
 * - No exceptions
 * - Time Price FIFO ordering at bid/ask price levels
*/
{
  using Index = std::uint32_t;

 public:
  L3OrderBook()
  {
    static_assert(MaxOrders < UINT32_MAX, "[L3OrderBook] Invalid book capacity");
    reset();
  }

  OrderStatus addOrder(OrderId id, Price price, Quantity quantity, Side side) noexcept
  {
    if (findOrderSlot(id) != kInvalid)
    {
      return OrderStatus::Extant;
    }

    const auto slotIdx = allocateOrderSlot();
    if (slotIdx == kInvalid)
    {
      return OrderStatus::NoCapacity;
    }

    insertOrderMapping(slotIdx, id);

    auto& slot = orders_[slotIdx];
    slot.id = id;
    slot.price = price;
    slot.quantity = quantity;
    slot.side = side;

    const auto levelIdx = findOrCreateLevel(side, price);

    if (levelIdx == kInvalid)
    {
      deallocateOrderSlot(slotIdx);
      eraseOrderMapping(id);
      return OrderStatus::NoCapacity;
    }

    linkToLevel(slotIdx, side, levelIdx);

    // A cold cache means the previous best level emptied, not that the book is
    // empty. Claiming it for whatever price just arrived hid every better level
    // still resting behind it -- best bid 98.00 with 99.00 sitting in the book,
    // the quoted spread 67% too wide -- and the cache stayed wrong until that
    // level emptied in turn. Claim it only when this is the sole level on the
    // side; otherwise leave it cold and let the next read rebuild it.
    if (side == Side::BUY)
    {
      if (cachedBestBidLevel_ == kInvalid)
      {
        if (usedBidLevels_ == 1)
        {
          cachedBestBidLevel_ = levelIdx;
        }
      }
      else if (price > bids_[cachedBestBidLevel_].price)
      {
        cachedBestBidLevel_ = levelIdx;
      }
    }
    else
    {
      if (cachedBestAskLevel_ == kInvalid)
      {
        if (usedAskLevels_ == 1)
        {
          cachedBestAskLevel_ = levelIdx;
        }
      }
      else if (price < asks_[cachedBestAskLevel_].price)
      {
        cachedBestAskLevel_ = levelIdx;
      }
    }
    return OrderStatus::Ok;
  }

  OrderStatus removeOrder(OrderId id) noexcept
  {
    const auto slotIdx = findOrderSlot(id);
    if (slotIdx == kInvalid)
    {
      return OrderStatus::NotFound;
    }
    eraseOrderMapping(id);

    const auto& slot = orders_[slotIdx];
    const auto levelIdx = slot.level;
    const auto side = slot.side;

    unlinkFromLevel(slotIdx);
    if (side == Side::BUY && cachedBestBidLevel_ == levelIdx)
    {
      if (bids_[levelIdx].head == kInvalid)
      {
        cachedBestBidLevel_ = kInvalid;
      }
    }
    if (side == Side::SELL && levelIdx == cachedBestAskLevel_)
    {
      if (asks_[levelIdx].head == kInvalid)
      {
        cachedBestAskLevel_ = kInvalid;
      }
    }

    deallocateOrderSlot(slotIdx);

    return OrderStatus::Ok;
  }

  OrderStatus modifyOrder(OrderId id, Quantity newQty) noexcept
  {
    const auto slotIdx = findOrderSlot(id);
    if (slotIdx == kInvalid)
    {
      return OrderStatus::NotFound;
    }
    auto& slot = orders_[slotIdx];
    auto& level = levelAt(slot.side, slot.level);

    const auto delta = newQty - slot.quantity;
    slot.quantity = newQty;
    level.totalQuantity += delta;

    return OrderStatus::Ok;
  }

  std::optional<Price> bestBid() noexcept
  {
    if (cachedBestBidLevel_ != kInvalid)
    {
      return bids_[cachedBestBidLevel_].price;
    }
    if (usedBidLevels_ == 0)
    {
      return std::nullopt;
    }

    Price maxPrice{};
    // Levels are allocated into the lowest free slot, so the live ones sit near
    // the front; stopping once all of them have been seen keeps the rebuild
    // proportional to the book rather than to its capacity.
    for (Index i = 0, seen = 0; i < MaxOrders && seen < usedBidLevels_; ++i)
    {
      if (bids_[i].used)
      {
        ++seen;
        if (cachedBestBidLevel_ == kInvalid || maxPrice < bids_[i].price)
        {
          maxPrice = bids_[i].price;
          cachedBestBidLevel_ = i;
        }
      }
    }
    return (cachedBestBidLevel_ != kInvalid) ? std::optional<Price>{maxPrice} : std::nullopt;
  }

  std::optional<Price> bestAsk() noexcept
  {
    if (cachedBestAskLevel_ != kInvalid)
    {
      return asks_[cachedBestAskLevel_].price;
    }
    if (usedAskLevels_ == 0)
    {
      return std::nullopt;
    }

    Price minPrice{};
    for (Index i = 0, seen = 0; i < MaxOrders && seen < usedAskLevels_; ++i)
    {
      if (asks_[i].used)
      {
        ++seen;
        if (cachedBestAskLevel_ == kInvalid || asks_[i].price < minPrice)
        {
          minPrice = asks_[i].price;
          cachedBestAskLevel_ = i;
        }
      }
    }
    return (cachedBestAskLevel_ != kInvalid) ? std::optional<Price>{minPrice} : std::nullopt;
  }

  Quantity bidAtPrice(Price price) const noexcept
  {
    auto idx = findPriceSlot(Side::BUY, price);

    return (idx != kInvalid && bids_[idx].used) ? bids_[idx].totalQuantity : Quantity{};
  }

  Quantity askAtPrice(Price price) const noexcept
  {
    auto idx = findPriceSlot(Side::SELL, price);
    return (idx != kInvalid && asks_[idx].used) ? asks_[idx].totalQuantity : Quantity{};
  }

  // A snapshot with more than MaxOrders entries is refused with NoCapacity and
  // leaves the book as it is. Of a repeated id the first entry counts.
  [[nodiscard]] OrderStatus buildFromSnapshot(const L3Snapshot& snap) noexcept
  {
    if (snap.orders_.size() > MaxOrders)
    {
      return OrderStatus::NoCapacity;
    }
    reset();
    for (const auto& order : snap.orders_)
    {
      addOrder(order.id, order.price, order.quantity, order.side);
    }
    return OrderStatus::Ok;
  }

  // Not noexcept: the snapshot is built by growing a vector, which allocates.
  // Claiming noexcept over an allocation does not remove the failure, it
  // converts it from an exception into std::terminate.
  L3Snapshot exportSnapshot() const
  {
    L3Snapshot snap;
    for (Index i = 0; i < MaxOrders; ++i)
    {
      if (bids_[i].used)
      {
        // walk the level
        auto idx = bids_[i].head;
        while (idx != kInvalid)
        {
          const auto& slot = orders_[idx];
          snap.orders_.push_back({slot.id, slot.price, slot.quantity, slot.side});
          idx = slot.next;
        }
      }
      if (asks_[i].used)
      {
        // walk the level
        auto idx = asks_[i].head;
        while (idx != kInvalid)
        {
          const auto& slot = orders_[idx];
          snap.orders_.push_back({slot.id, slot.price, slot.quantity, slot.side});
          idx = slot.next;
        }
      }
    }
    return snap;
  }

 private:
  static constexpr std::uint32_t kInvalid = UINT32_MAX;
  Index freeHead_;

  struct OrderSlot
  {
    OrderId id{};
    Price price{};
    Quantity quantity{};
    Side side{};

    Index prev{kInvalid};
    Index next{kInvalid};
    Index level{kInvalid};

    Index nextFree{kInvalid};
  };

  alignas(64) std::array<OrderSlot, MaxOrders> orders_;

  Index allocateOrderSlot() noexcept
  {
    if (freeHead_ == kInvalid)
    {
      return kInvalid;
    }

    Index idx = freeHead_;
    freeHead_ = orders_[idx].nextFree;

    return idx;
  }

  void deallocateOrderSlot(Index idx) noexcept
  {
    if (idx >= MaxOrders)
    {
      return;
    }
    orders_[idx] = OrderSlot{};
    orders_[idx].nextFree = freeHead_;
    freeHead_ = idx;
  }

  // The three hash tables below are open addressing with linear probing, never
  // more than half full. An erase closes the gap it leaves, so there are no
  // "deleted" marks to walk over, and the cost of a lookup does not depend on
  // how many orders have come and gone.
  static constexpr std::size_t kHashIndexCapacity = MaxOrders * 2;

  // A bucket is empty when its slot is kInvalid.
  struct OrderIndex
  {
    Index slot{kInvalid};
    OrderId id{};
  };

  static constexpr Index nextBucket(Index idx) noexcept
  {
    return idx + 1 == kHashIndexCapacity ? 0 : idx + 1;
  }

  // Buckets from `from` forward to `to`, around the end of the table.
  static constexpr std::size_t bucketDistance(std::size_t from, std::size_t to) noexcept
  {
    return to >= from ? to - from : to + kHashIndexCapacity - from;
  }

  // Empties the bucket `gap`. A later entry of the same run moves back into the
  // gap unless that would put it before the bucket its key hashes to.
  template <typename Table, typename HomeOf>
  static void eraseBucket(Table& table, Index gap, HomeOf homeOf) noexcept
  {
    for (Index idx = nextBucket(gap); table[idx].slot != kInvalid; idx = nextBucket(idx))
    {
      if (bucketDistance(homeOf(table[idx]), idx) >= bucketDistance(gap, idx))
      {
        table[gap] = table[idx];
        gap = idx;
      }
    }
    table[gap] = {};
  }

  // Mixed first: the ids of a feed often follow each other and the prices are
  // a tick apart, and as plain remainders they would fill one long run, which
  // an erase walks to its end.
  static constexpr std::size_t homeBucket(std::uint64_t key) noexcept
  {
    key ^= key >> 33;
    key *= 0xff51afd7ed558ccdULL;
    key ^= key >> 33;
    return static_cast<std::size_t>(key % kHashIndexCapacity);
  }

  std::size_t hashOrder(OrderId id) const noexcept { return homeBucket(id); }

  alignas(64) std::array<OrderIndex, kHashIndexCapacity> orderIndices_;

  // The bucket that holds `id`, or the empty one where it would go.
  Index orderBucket(OrderId id) const noexcept
  {
    Index idx = static_cast<Index>(hashOrder(id));
    while (orderIndices_[idx].slot != kInvalid && orderIndices_[idx].id != id)
    {
      idx = nextBucket(idx);
    }
    return idx;
  }

  void insertOrderMapping(Index slotIdx, OrderId id) noexcept
  {
    orderIndices_[orderBucket(id)] = {slotIdx, id};
  }

  void eraseOrderMapping(OrderId id) noexcept
  {
    const Index idx = orderBucket(id);
    if (orderIndices_[idx].slot != kInvalid)
    {
      eraseBucket(orderIndices_, idx, [this](const OrderIndex& e)
                  { return hashOrder(e.id); });
    }
  }

  Index findOrderSlot(OrderId id) const noexcept
  {
    return orderIndices_[orderBucket(id)].slot;
  }

  struct PriceLevel
  {
    Price price{};
    Quantity totalQuantity{};
    Index head{kInvalid};
    Index tail{kInvalid};
    bool used{false};
  };

  alignas(64) std::array<PriceLevel, MaxOrders> bids_;
  alignas(64) std::array<PriceLevel, MaxOrders> asks_;

  struct PriceIndex
  {
    Index slot{kInvalid};
    Price price{};
  };

  alignas(64) std::array<PriceIndex, kHashIndexCapacity> bidIndices_;
  alignas(64) std::array<PriceIndex, kHashIndexCapacity> askIndices_;

  Index cachedBestBidLevel_{kInvalid};
  Index cachedBestAskLevel_{kInvalid};

  // Live price levels per side. Tells addOrder whether a cold cache can be
  // claimed outright and bounds the rebuild scan in bestBid / bestAsk.
  Index usedBidLevels_{0};
  Index usedAskLevels_{0};

  std::size_t hashPrice(Price p) const noexcept
  {
    return homeBucket(static_cast<std::uint64_t>(p.raw()));
  }

  // The bucket that holds `price`, or the empty one where it would go.
  Index priceBucket(Side side, Price price) const noexcept
  {
    const auto& indices = (side == Side::BUY) ? bidIndices_ : askIndices_;
    Index idx = static_cast<Index>(hashPrice(price));
    while (indices[idx].slot != kInvalid && indices[idx].price != price)
    {
      idx = nextBucket(idx);
    }
    return idx;
  }

  void insertPriceMapping(Side side, Index levelIdx, Price price) noexcept
  {
    auto& indices = (side == Side::BUY) ? bidIndices_ : askIndices_;
    indices[priceBucket(side, price)] = {levelIdx, price};
  }

  void erasePriceMapping(Side side, Price price) noexcept
  {
    auto& indices = (side == Side::BUY) ? bidIndices_ : askIndices_;
    const Index idx = priceBucket(side, price);
    if (indices[idx].slot != kInvalid)
    {
      eraseBucket(indices, idx, [this](const PriceIndex& e)
                  { return hashPrice(e.price); });
    }
  }

  Index findPriceSlot(Side side, Price price) const noexcept
  {
    const auto& indices = (side == Side::BUY) ? bidIndices_ : askIndices_;
    return indices[priceBucket(side, price)].slot;
  }

  Index findOrCreateLevel(Side side, Price price) noexcept
  {
    Index idx = findPriceSlot(side, price);
    if (idx != kInvalid)
    {
      return idx;
    }
    // Fallback O(n) scan for price level:
    // - can be optimized if required
    auto& levels = (side == Side::BUY) ? bids_ : asks_;
    for (Index i = 0; i < MaxOrders; ++i)
    {
      if (!levels[i].used)
      {
        levels[i] = {price, Quantity{}, kInvalid, kInvalid, true};
        insertPriceMapping(side, i, price);
        ++((side == Side::BUY) ? usedBidLevels_ : usedAskLevels_);
        return i;
      }
    }
    return kInvalid;
  }

  PriceLevel& levelAt(Side side, Index levelIdx) noexcept
  {
    return (side == Side::BUY) ? bids_[levelIdx] : asks_[levelIdx];
  }

  void linkToLevel(Index slotIdx, Side side, Index levelIdx) noexcept
  {
    auto& level = levelAt(side, levelIdx);
    auto& slot = orders_[slotIdx];

    slot.level = levelIdx;
    slot.prev = kInvalid;
    slot.next = kInvalid;

    if (level.head == kInvalid)
    {
      // empty level
      level.head = level.tail = slotIdx;
    }
    else
    {
      // append to tail
      auto oldTail = level.tail;
      orders_[oldTail].next = slotIdx;
      slot.prev = oldTail;
      level.tail = slotIdx;
    }

    level.totalQuantity += slot.quantity;
  }

  void unlinkFromLevel(Index slotIdx) noexcept
  {
    auto& slot = orders_[slotIdx];
    auto& level = levelAt(slot.side, slot.level);

    const auto currPrev = slot.prev;
    const auto currNext = slot.next;

    if (currPrev != kInvalid)
    {
      orders_[currPrev].next = currNext;
    }
    else
    {
      level.head = currNext;
    }
    if (currNext != kInvalid)
    {
      orders_[currNext].prev = currPrev;
    }
    else
    {
      level.tail = currPrev;
    }
    level.totalQuantity -= slot.quantity;

    if (level.head == kInvalid)
    {
      level.used = false;
      erasePriceMapping(slot.side, slot.price);
      --((slot.side == Side::BUY) ? usedBidLevels_ : usedAskLevels_);
    }

    slot.prev = kInvalid;
    slot.next = kInvalid;
    slot.level = kInvalid;
  }

  void reset() noexcept
  {
    for (Index i = 0; i < MaxOrders; ++i)
    {
      orders_[i] = {};
      orders_[i].nextFree = i + 1;

      bids_[i] = {};
      asks_[i] = {};
    }

    freeHead_ = 0;
    orders_[MaxOrders - 1].nextFree = kInvalid;

    for (Index i = 0; i < kHashIndexCapacity; ++i)
    {
      orderIndices_[i] = {};
      bidIndices_[i] = {};
      askIndices_[i] = {};
    }

    cachedBestBidLevel_ = kInvalid;
    cachedBestAskLevel_ = kInvalid;
    usedBidLevels_ = 0;
    usedAskLevels_ = 0;
  }

#ifdef LRVX_UNIT_TEST
  friend class L3OrderBookProbe;
#endif
};
}  // namespace lrvx
