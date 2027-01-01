/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/book/l3/l3_order_book.h"
#include "lrvx/book/l3/l3_snap_shot.h"
#include "lrvx/common.h"

#include <gtest/gtest.h>
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#ifdef LRVX_UNIT_TEST
namespace lrvx
{
class L3OrderBookProbe
{
 public:
  using Index = std::uint32_t;

  template <std::size_t N>
  static Index levelHead(const L3OrderBook<N>& book, Price price, Side side)
  {
    const auto& level = (side == Side::BUY) ? book.bids_ : book.asks_;
    for (Index i = 0; i < N; ++i)
    {
      if (level[i].price == price)
      {
        return level[i].head;
      }
    }
    return L3OrderBook<>::kInvalid;
  }

  template <std::size_t N>
  static OrderId slotId(const L3OrderBook<N>& book, Index idx)
  {
    return book.orders_[idx].id;
  }

  template <std::size_t N>
  static Index hashBucketIndex(const L3OrderBook<N>& book, OrderId id)
  {
    for (Index i = 0; i < 2 * N; ++i)
    {
      if (idAt(book, i) == id)
      {
        return i;
      }
    }
    return L3OrderBook<>::kInvalid;
  }

  template <std::size_t N>
  static std::optional<OrderId> idAt(const L3OrderBook<N>& book, std::size_t bucket)
  {
    const auto& entry = book.orderIndices_[bucket];
    return entry.slot != book.kInvalid ? std::optional<OrderId>{entry.id} : std::nullopt;
  }

  template <std::size_t N>
  static std::optional<Price> priceAt(const L3OrderBook<N>& book, Side side, std::size_t bucket)
  {
    const auto& entry = (side == Side::BUY ? book.bidIndices_ : book.askIndices_)[bucket];
    return entry.slot != book.kInvalid ? std::optional<Price>{entry.price} : std::nullopt;
  }

  template <std::size_t N>
  static std::size_t homeOf(const L3OrderBook<N>& book, OrderId id)
  {
    return book.hashOrder(id);
  }

  template <std::size_t N>
  static std::size_t homeOf(const L3OrderBook<N>& book, Price price)
  {
    return book.hashPrice(price);
  }

  // The places of the live levels of a side in the array of levels.
  template <std::size_t N>
  static std::vector<Index> usedLevels(const L3OrderBook<N>& book, Side side)
  {
    std::vector<Index> places;
    for (Index i = 0; i < N; ++i)
    {
      if ((side == Side::BUY ? book.bids_ : book.asks_)[i].used)
      {
        places.push_back(i);
      }
    }
    return places;
  }

  template <std::size_t N>
  static std::size_t levelCount(const L3OrderBook<N>& book, Side side)
  {
    return side == Side::BUY ? book.usedBidLevels_ : book.usedAskLevels_;
  }

  // The longest row of taken buckets in the table of ids and in the two tables
  // of prices, without going around the end.
  template <std::size_t N>
  static std::size_t longestRun(const L3OrderBook<N>& book)
  {
    std::size_t longest = 0;
    const auto scan = [&longest, &book](const auto& table)
    {
      std::size_t run = 0;
      for (const auto& entry : table)
      {
        run = entry.slot != book.kInvalid ? run + 1 : 0;
        longest = std::max(longest, run);
      }
    };
    scan(book.orderIndices_);
    scan(book.bidIndices_);
    scan(book.askIndices_);
    return longest;
  }

  template <std::size_t N>
  static Index next(const L3OrderBook<N>& book, Index idx)
  {
    return book.orders_[idx].next;
  }

  template <std::size_t N>
  static Index prev(const L3OrderBook<N>& book, Index idx)
  {
    return book.orders_[idx].prev;
  }

  template <std::size_t N>
  static Index kInvalid(const L3OrderBook<N>& book)
  {
    return book.kInvalid;
  }
};

struct CompareL3Snapshots
{
  bool operator()(const L3Snapshot& a, const L3Snapshot& b)
  {
    if (a.orders_.size() != b.orders_.size())
    {
      return false;
    }
    for (std::size_t i = 0; i < a.orders_.size(); ++i)
    {
      bool equal = a.orders_[i].id == b.orders_[i].id &&
                   a.orders_[i].price == b.orders_[i].price &&
                   a.orders_[i].quantity == b.orders_[i].quantity &&
                   a.orders_[i].side == b.orders_[i].side;
      if (!equal)
      {
        return false;
      }
    }
    return true;
  }
};

}  // namespace lrvx
#endif

using namespace lrvx;

// Lifecycle Tests
TEST(L3OrderBookTest, BookStartsEmpty)
{
  auto orderBookHolder = std::make_unique<L3OrderBook<>>();
  auto& orderBook = *orderBookHolder;
  ASSERT_EQ(orderBook.bestBid(), std::nullopt);
  ASSERT_EQ(orderBook.bestAsk(), std::nullopt);
}

TEST(L3OrderBookTest, Add)
{
  auto orderBookHolder = std::make_unique<L3OrderBook<>>();
  auto& orderBook = *orderBookHolder;
  Price price = Price::fromDouble(100.0);
  OrderStatus status = OrderStatus::NotFound;

  status = orderBook.addOrder(OrderId{12345678901231}, price, Quantity::fromDouble(1.0), Side::BUY);
  ASSERT_EQ(status, OrderStatus::Ok);

  status = orderBook.addOrder(OrderId{12345678901232}, price, Quantity::fromDouble(1.0), Side::BUY);
  ASSERT_EQ(status, OrderStatus::Ok);

  status = orderBook.addOrder(OrderId{12345678901233}, price, Quantity::fromDouble(1.0), Side::BUY);
  ASSERT_EQ(status, OrderStatus::Ok);

  ASSERT_EQ(orderBook.bidAtPrice(price), Quantity::fromDouble(3.0));

  orderBook.addOrder(OrderId{12345678901234}, price, Quantity::fromDouble(1.0), Side::BUY);
  ASSERT_EQ(orderBook.bidAtPrice(price), Quantity::fromDouble(4.0));

  orderBook.addOrder(OrderId{12345678901235}, Price::fromDouble(102.5), Quantity::fromDouble(1.0), Side::BUY);
  ASSERT_EQ(*orderBook.bestBid(), Price::fromDouble(102.5));
}

TEST(L3OrderBookTest, Remove)
{
  auto orderBookHolder = std::make_unique<L3OrderBook<>>();
  auto& orderBook = *orderBookHolder;
  OrderStatus status = OrderStatus::NotFound;

  orderBook.addOrder(OrderId{12345678901231}, Price::fromDouble(99.0), Quantity::fromDouble(1.0), Side::BUY);
  orderBook.addOrder(OrderId{12345678901232}, Price::fromDouble(100.0), Quantity::fromDouble(1.0), Side::BUY);

  status = orderBook.removeOrder(OrderId{12345678901232});

  ASSERT_EQ(status, OrderStatus::Ok);
  ASSERT_EQ(*orderBook.bestBid(), Price::fromDouble(99.0));
  ASSERT_EQ(orderBook.bidAtPrice(Price::fromDouble(100.0)), Quantity::fromDouble(0.0));

  orderBook.removeOrder(OrderId{12345678901231});
  ASSERT_EQ(orderBook.bestBid(), std::nullopt);
}

TEST(L3OrderBookTest, Modify)
{
  auto orderBookHolder = std::make_unique<L3OrderBook<>>();
  auto& orderBook = *orderBookHolder;
  Price price = Price::fromDouble(100.0);
  OrderStatus status = OrderStatus::NotFound;

  orderBook.addOrder(OrderId{12345678901231}, price, Quantity::fromDouble(1.0), Side::BUY);
  orderBook.addOrder(OrderId{12345678901232}, price, Quantity::fromDouble(1.0), Side::BUY);
  orderBook.addOrder(OrderId{12345678901233}, price, Quantity::fromDouble(1.0), Side::BUY);
  orderBook.addOrder(OrderId{12345678901234}, price, Quantity::fromDouble(1.0), Side::BUY);
  ASSERT_EQ(orderBook.bidAtPrice(price), Quantity::fromDouble(4.0));

  status = orderBook.modifyOrder(12345678901234, Quantity::fromDouble(2.0));

  ASSERT_EQ(status, OrderStatus::Ok);
  ASSERT_EQ(orderBook.bidAtPrice(price), Quantity::fromDouble(5.0));
}

// Proven by behavior under capacity pressure
TEST(L3OrderBookTest, ReuseFreedSlot)
{
  L3OrderBook<4> orderBook;
  Price price = Price::fromDouble(100.0);

  orderBook.addOrder(OrderId{12345678901231}, price, Quantity::fromDouble(1.0), Side::BUY);
  orderBook.addOrder(OrderId{12345678901232}, price, Quantity::fromDouble(1.0), Side::BUY);
  orderBook.addOrder(OrderId{12345678901233}, price, Quantity::fromDouble(1.0), Side::BUY);
  orderBook.addOrder(OrderId{12345678901234}, price, Quantity::fromDouble(1.0), Side::BUY);

  orderBook.removeOrder(OrderId{12345678901234});
  const auto status = orderBook.addOrder(OrderId{12345678901235}, Price::fromDouble(101.0), Quantity::fromDouble(1.0), Side::BUY);
  ASSERT_EQ(status, OrderStatus::Ok);
  ASSERT_EQ(*orderBook.bestBid(), Price::fromDouble(101.0));
}

// Corner cases
TEST(L3OrderBookTest, AddExistingOrder)
{
  auto orderBookHolder = std::make_unique<L3OrderBook<>>();
  auto& orderBook = *orderBookHolder;
  orderBook.addOrder(OrderId{12345678901234}, Price::fromDouble(100.0), Quantity::fromDouble(8.2), Side::BUY);

  const auto status = orderBook.addOrder(OrderId{12345678901234}, Price::fromDouble(100.0), Quantity::fromDouble(1.0), Side::BUY);

  ASSERT_EQ(status, OrderStatus::Extant);
  ASSERT_EQ(orderBook.bidAtPrice(Price::fromDouble(100.0)), Quantity::fromDouble(8.2));
}

TEST(L3OrderBookTest, AddToFullBook)
{
  L3OrderBook<4> orderBook;
  const auto price = Price::fromDouble(100.0);

  orderBook.addOrder(OrderId{12345678901231}, price, Quantity::fromDouble(1.0), Side::BUY);
  orderBook.addOrder(OrderId{12345678901232}, price, Quantity::fromDouble(1.0), Side::BUY);
  orderBook.addOrder(OrderId{12345678901233}, price, Quantity::fromDouble(1.0), Side::BUY);
  orderBook.addOrder(OrderId{12345678901234}, price, Quantity::fromDouble(1.0), Side::BUY);

  OrderStatus status = OrderStatus::Ok;

  status = orderBook.addOrder(OrderId{12345678901235}, Price::fromDouble(100.01), Quantity::fromDouble(1.0), Side::BUY);
  ASSERT_EQ(status, OrderStatus::NoCapacity);
  ASSERT_EQ(*orderBook.bestBid(), Price::fromDouble(100.0));
  ASSERT_EQ(orderBook.bidAtPrice(Price::fromDouble(100.01)), Quantity{});

  status = orderBook.addOrder(OrderId{12345678901235}, Price::fromDouble(100.0), Quantity::fromDouble(1.0), Side::BUY);
  ASSERT_EQ(status, OrderStatus::NoCapacity);
  ASSERT_EQ(*orderBook.bestBid(), Price::fromDouble(100.0));
  ASSERT_EQ(orderBook.bidAtPrice(Price::fromDouble(100.0)), Quantity::fromDouble(4.0));
}

TEST(L3OrderBookTest, RemoveNonExistingOrder)
{
  L3OrderBook<4> orderBook;
  const auto price = Price::fromDouble(100.0);

  orderBook.addOrder(OrderId{12345678901231}, price, Quantity::fromDouble(1.0), Side::BUY);
  orderBook.addOrder(OrderId{12345678901232}, price, Quantity::fromDouble(1.0), Side::BUY);
  orderBook.addOrder(OrderId{12345678901233}, price, Quantity::fromDouble(1.0), Side::BUY);
  orderBook.addOrder(OrderId{12345678901234}, price, Quantity::fromDouble(1.0), Side::BUY);

  OrderStatus status = OrderStatus::Ok;

  status = orderBook.removeOrder(OrderId{12345678901235});
  ASSERT_EQ(status, OrderStatus::NotFound);
  ASSERT_EQ(*orderBook.bestBid(), Price::fromDouble(100.0));
  ASSERT_EQ(orderBook.bidAtPrice(Price::fromDouble(100.01)), Quantity{});

  status = orderBook.removeOrder(OrderId{12345678901235});
  ASSERT_EQ(status, OrderStatus::NotFound);
  ASSERT_EQ(*orderBook.bestBid(), Price::fromDouble(100.0));
  ASSERT_EQ(orderBook.bidAtPrice(Price::fromDouble(100.0)), Quantity::fromDouble(4.0));
}

TEST(L3OrderBookTest, ModifyNonExistingOrder)
{
  auto bookHolder = std::make_unique<L3OrderBook<>>();
  auto& book = *bookHolder;
  const auto status = book.modifyOrder(OrderId{1000}, Quantity::fromDouble(100.0));
  ASSERT_EQ(status, OrderStatus::NotFound);
  ASSERT_EQ(book.bestBid(), std::nullopt);
  ASSERT_EQ(book.bestAsk(), std::nullopt);
}

// Invariants
TEST(L3OrderBookTest, TimePriceFIFO)
{
  Price price = Price::fromDouble(100.0);
  Quantity qty = Quantity::fromDouble(5.0);
  Side side = Side::SELL;
  OrderId id{12345678901230};
  constexpr size_t N = 8192;

  // 8192 orders of preallocated arena: heap, for the same reason as the
  // default instantiation above.
  auto bookHolder = std::make_unique<L3OrderBook<N>>();
  auto& book = *bookHolder;

  for (size_t i = 0; i < N; ++i)
  {
    book.addOrder(id, price, qty, side);
    id += 1;
  }

  auto idx = L3OrderBookProbe::levelHead(book, price, side);
  size_t assertions{0};

  while (idx != L3OrderBookProbe::kInvalid(book))
  {
    auto nxt = L3OrderBookProbe::next(book, idx);

    if (nxt != L3OrderBookProbe::kInvalid(book))
    {
      ASSERT_TRUE(L3OrderBookProbe::slotId(book, idx) + 1 == L3OrderBookProbe::slotId(book, nxt));
      assertions++;
    }
    idx = nxt;
  }
  ASSERT_EQ(assertions, N - 1);
}

TEST(L3OrderBookTest, BestBid)
{
  auto bookHolder = std::make_unique<L3OrderBook<>>();
  auto& book = *bookHolder;
  Price price = Price::fromDouble(100.0);
  Quantity qty = Quantity::fromDouble(5.0);
  Side side = Side::BUY;
  OrderId id{12345678901230};

  book.addOrder(id, price, qty, side);
  id++;
  price = Price::fromDouble(150.0);
  book.addOrder(id, price, qty, side);
  ASSERT_EQ(*book.bestBid(), Price::fromDouble(150.0));
  ASSERT_EQ(book.bidAtPrice(Price::fromDouble(150.0)), Quantity::fromDouble(5.0));

  book.removeOrder(id);
  ASSERT_EQ(*book.bestBid(), Price::fromDouble(100.0));
}

TEST(L3OrderBookTest, BestAsk)
{
  auto bookHolder = std::make_unique<L3OrderBook<>>();
  auto& book = *bookHolder;
  Price price = Price::fromDouble(100.0);
  Quantity qty = Quantity::fromDouble(5.0);
  Side side = Side::SELL;
  OrderId id{12345678901230};

  book.addOrder(id, price, qty, side);
  id++;
  price = Price::fromDouble(150.0);
  book.addOrder(id, price, qty, side);
  ASSERT_EQ(*book.bestAsk(), Price::fromDouble(100.0));
  ASSERT_EQ(book.askAtPrice(Price::fromDouble(100.0)), Quantity::fromDouble(5.0));
  id--;
  book.removeOrder(id);
  ASSERT_EQ(*book.bestAsk(), Price::fromDouble(150.0));
}

TEST(L3OrderBookTest, BidQuantityAtPrice)
{
  auto bookHolder = std::make_unique<L3OrderBook<>>();
  auto& book = *bookHolder;

  book.addOrder(OrderId{1}, Price::fromDouble(100.0), Quantity::fromDouble(10.0), Side::BUY);
  book.addOrder(OrderId{2}, Price::fromDouble(100.0), Quantity::fromDouble(5.2), Side::BUY);
  ASSERT_EQ(book.bidAtPrice(Price::fromDouble(100.0)), Quantity::fromDouble(15.2));

  book.addOrder(OrderId{3}, Price::fromDouble(150.0), Quantity::fromDouble(10.0), Side::BUY);
  book.addOrder(OrderId{4}, Price::fromDouble(150.0), Quantity::fromDouble(20.1), Side::BUY);
  ASSERT_EQ(book.bidAtPrice(Price::fromDouble(150.0)), Quantity::fromDouble(30.1));

  book.addOrder(OrderId{5}, Price::fromDouble(200.0), Quantity::fromDouble(10.0), Side::BUY);
  book.addOrder(OrderId{6}, Price::fromDouble(200.0), Quantity::fromDouble(50.0), Side::BUY);
  ASSERT_EQ(book.bidAtPrice(Price::fromDouble(200.0)), Quantity::fromDouble(60.0));

  for (std::uint64_t i = 1; i < 6; i += 2)
  {
    book.removeOrder(OrderId{i});
  }

  ASSERT_EQ(book.bidAtPrice(Price::fromDouble(100.0)), Quantity::fromDouble(5.2));
  ASSERT_EQ(book.bidAtPrice(Price::fromDouble(150.0)), Quantity::fromDouble(20.1));
  ASSERT_EQ(book.bidAtPrice(Price::fromDouble(200.0)), Quantity::fromDouble(50.0));
}

TEST(L3OrderBookTest, AskQuantityAtPrice)
{
  auto bookHolder = std::make_unique<L3OrderBook<>>();
  auto& book = *bookHolder;

  book.addOrder(OrderId{1}, Price::fromDouble(100.0), Quantity::fromDouble(10.0), Side::SELL);
  book.addOrder(OrderId{2}, Price::fromDouble(100.0), Quantity::fromDouble(5.2), Side::SELL);
  ASSERT_EQ(book.askAtPrice(Price::fromDouble(100.0)), Quantity::fromDouble(15.2));

  book.addOrder(OrderId{3}, Price::fromDouble(150.0), Quantity::fromDouble(10.0), Side::SELL);
  book.addOrder(OrderId{4}, Price::fromDouble(150.0), Quantity::fromDouble(20.1), Side::SELL);
  ASSERT_EQ(book.askAtPrice(Price::fromDouble(150.0)), Quantity::fromDouble(30.1));

  book.addOrder(OrderId{5}, Price::fromDouble(200.0), Quantity::fromDouble(10.0), Side::SELL);
  book.addOrder(OrderId{6}, Price::fromDouble(200.0), Quantity::fromDouble(50.0), Side::SELL);
  ASSERT_EQ(book.askAtPrice(Price::fromDouble(200.0)), Quantity::fromDouble(60.0));

  for (std::uint64_t i = 1; i < 6; i += 2)
  {
    book.removeOrder(OrderId{i});
  }

  ASSERT_EQ(book.askAtPrice(Price::fromDouble(100.0)), Quantity::fromDouble(5.2));
  ASSERT_EQ(book.askAtPrice(Price::fromDouble(150.0)), Quantity::fromDouble(20.1));
  ASSERT_EQ(book.askAtPrice(Price::fromDouble(200.0)), Quantity::fromDouble(50.0));
}

TEST(L3OrderBookTest, EraseClosesTheGapInTheRun)
{
  L3OrderBook<10> book;
  const Price price = Price::fromDouble(100.0);
  const Quantity qty = Quantity::fromDouble(5.0);
  const auto bucketOf = [&book](OrderId id)
  { return L3OrderBookProbe::hashBucketIndex(book, id); };
  const auto absent = L3OrderBookProbe::kInvalid(book);

  // Three ids that hash to the last of the 20 buckets and one that hashes to
  // the bucket 1: one run over the end of the table.
  const auto nextWithHome = [&book](std::size_t home, OrderId id)
  {
    while (L3OrderBookProbe::homeOf(book, id) != home)
    {
      ++id;
    }
    return id;
  };
  const OrderId a = nextWithHome(19, 1);
  const OrderId b = nextWithHome(19, a + 1);
  const OrderId c = nextWithHome(19, b + 1);
  const OrderId d = nextWithHome(1, 1);

  for (const auto id : {a, b, c, d})
  {
    ASSERT_EQ(book.addOrder(id, price, qty, Side::SELL), OrderStatus::Ok);
  }
  ASSERT_EQ(bucketOf(a), 19u);
  ASSERT_EQ(bucketOf(b), 0u);
  ASSERT_EQ(bucketOf(c), 1u);
  ASSERT_EQ(bucketOf(d), 2u);

  ASSERT_EQ(book.removeOrder(b), OrderStatus::Ok);
  EXPECT_EQ(bucketOf(a), 19u);
  EXPECT_EQ(bucketOf(b), absent);
  EXPECT_EQ(bucketOf(c), 0u);
  EXPECT_EQ(bucketOf(d), 1u);
  EXPECT_EQ(L3OrderBookProbe::idAt(book, 2), std::nullopt);

  // d is in the bucket it hashes to, so it stays when the gap opens before it.
  ASSERT_EQ(book.removeOrder(a), OrderStatus::Ok);
  EXPECT_EQ(bucketOf(c), 19u);
  EXPECT_EQ(bucketOf(d), 1u);
  EXPECT_EQ(L3OrderBookProbe::idAt(book, 0), std::nullopt);

  EXPECT_EQ(book.modifyOrder(c, qty), OrderStatus::Ok);
  EXPECT_EQ(book.modifyOrder(d, qty), OrderStatus::Ok);
  EXPECT_EQ(book.modifyOrder(a, qty), OrderStatus::NotFound);
  EXPECT_EQ(book.modifyOrder(b, qty), OrderStatus::NotFound);
}

// An erase walks to the end of the run it is in, so orders that follow each
// other must not fill one long run. The bound is loose: the runs of these keys
// are a few dozen long, and one run would hold thousands.
TEST(L3OrderBookTest, NeighbouringIdsAndPricesDoNotFormOneRun)
{
  constexpr std::size_t N = 8192;
  const Quantity qty = Quantity::fromRaw(1);
  for (const std::int64_t tick : {1, 1'000'000})
  {
    auto book = std::make_unique<L3OrderBook<N>>();
    for (std::size_t i = 0; i < N; ++i)
    {
      const Price price = Price::fromRaw(static_cast<std::int64_t>(i / 2) * tick);
      const Side side = i % 2 == 0 ? Side::BUY : Side::SELL;
      ASSERT_EQ(book->addOrder(1'000'000 + i, price, qty, side), OrderStatus::Ok);
    }
    EXPECT_LT(L3OrderBookProbe::longestRun(*book), N / 16) << "tick " << tick;
  }
}

TEST(L3OrderBookTest, BuildFromSnapShot)
{
  Price price = Price::fromDouble(100.0);
  Quantity qty = Quantity::fromDouble(10.0);
  Side side = Side::SELL;

  L3Snapshot snap;

  for (std::uint64_t i = 0; i < 1000; ++i)
  {
    snap.orders_.push_back({OrderId{123 + i}, price, qty, side});
  }

  auto bookHolder = std::make_unique<L3OrderBook<>>();

  auto& book = *bookHolder;
  ASSERT_EQ(book.buildFromSnapshot(snap), OrderStatus::Ok);

  auto bookSnap = book.exportSnapshot();

  CompareL3Snapshots cmp;

  ASSERT_TRUE(cmp(snap, bookSnap));
}

// The best-price cache was invalidated when the cached level emptied, but the
// next add then claimed the cache for whatever price it carried -- including a
// worse one -- while better levels were still resting in the book. A read
// between the remove and the add hid it, so batched L3 event replay is where
// this surfaces.
TEST(L3OrderBookTest, BestBidSurvivesRemoveThenWorseAdd)
{
  L3OrderBook<16> book;

  book.addOrder(OrderId{1}, Price::fromDouble(100.0), Quantity::fromDouble(1.0), Side::BUY);
  book.addOrder(OrderId{2}, Price::fromDouble(99.0), Quantity::fromDouble(1.0), Side::BUY);
  ASSERT_EQ(*book.bestBid(), Price::fromDouble(100.0));

  book.removeOrder(OrderId{1});
  book.addOrder(OrderId{3}, Price::fromDouble(98.0), Quantity::fromDouble(1.0), Side::BUY);

  EXPECT_EQ(*book.bestBid(), Price::fromDouble(99.0));
  EXPECT_EQ(book.bidAtPrice(Price::fromDouble(99.0)), Quantity::fromDouble(1.0));
}

TEST(L3OrderBookTest, BestAskSurvivesRemoveThenWorseAdd)
{
  L3OrderBook<16> book;

  book.addOrder(OrderId{1}, Price::fromDouble(101.0), Quantity::fromDouble(1.0), Side::SELL);
  book.addOrder(OrderId{2}, Price::fromDouble(102.0), Quantity::fromDouble(1.0), Side::SELL);
  ASSERT_EQ(*book.bestAsk(), Price::fromDouble(101.0));

  book.removeOrder(OrderId{1});
  book.addOrder(OrderId{3}, Price::fromDouble(103.0), Quantity::fromDouble(1.0), Side::SELL);

  EXPECT_EQ(*book.bestAsk(), Price::fromDouble(102.0));
}

TEST(L3OrderBookTest, SpreadSurvivesBatchedRemoveThenWorseAdd)
{
  L3OrderBook<16> book;

  book.addOrder(OrderId{1}, Price::fromDouble(100.0), Quantity::fromDouble(1.0), Side::BUY);
  book.addOrder(OrderId{2}, Price::fromDouble(99.0), Quantity::fromDouble(1.0), Side::BUY);
  book.addOrder(OrderId{3}, Price::fromDouble(101.0), Quantity::fromDouble(1.0), Side::SELL);
  book.addOrder(OrderId{4}, Price::fromDouble(102.0), Quantity::fromDouble(1.0), Side::SELL);
  ASSERT_EQ(*book.bestBid(), Price::fromDouble(100.0));
  ASSERT_EQ(*book.bestAsk(), Price::fromDouble(101.0));

  book.removeOrder(OrderId{1});
  book.removeOrder(OrderId{3});
  book.addOrder(OrderId{5}, Price::fromDouble(98.0), Quantity::fromDouble(1.0), Side::BUY);
  book.addOrder(OrderId{6}, Price::fromDouble(103.0), Quantity::fromDouble(1.0), Side::SELL);

  const auto spread = book.bestAsk()->toDouble() - book.bestBid()->toDouble();
  EXPECT_NEAR(spread, 3.0, 1e-9);
}

// A chain of remove-then-worse-add left the cache stuck on the worst price for
// as long as that level stayed populated.
TEST(L3OrderBookTest, BestAskDoesNotStickAfterRepeatedWorseAdds)
{
  L3OrderBook<16> book;

  book.addOrder(OrderId{1}, Price::fromDouble(101.0), Quantity::fromDouble(1.0), Side::SELL);
  book.addOrder(OrderId{2}, Price::fromDouble(102.0), Quantity::fromDouble(1.0), Side::SELL);
  ASSERT_EQ(*book.bestAsk(), Price::fromDouble(101.0));

  book.removeOrder(OrderId{2});
  book.addOrder(OrderId{3}, Price::fromDouble(104.0), Quantity::fromDouble(1.0), Side::SELL);
  book.addOrder(OrderId{4}, Price::fromDouble(105.0), Quantity::fromDouble(1.0), Side::SELL);

  EXPECT_EQ(*book.bestAsk(), Price::fromDouble(101.0));
}

TEST(L3OrderBookTest, EmptySideReportsNoBest)
{
  L3OrderBook<16> book;

  book.addOrder(OrderId{1}, Price::fromDouble(100.0), Quantity::fromDouble(1.0), Side::BUY);
  ASSERT_TRUE(book.bestBid().has_value());

  book.removeOrder(OrderId{1});
  EXPECT_FALSE(book.bestBid().has_value());
  EXPECT_FALSE(book.bestAsk().has_value());

  book.addOrder(OrderId{2}, Price::fromDouble(97.0), Quantity::fromDouble(1.0), Side::BUY);
  EXPECT_EQ(*book.bestBid(), Price::fromDouble(97.0));
}

namespace
{

// What a book holds: the orders of every level in the order they arrived.
struct Contents
{
  using Level = std::vector<std::pair<OrderId, Quantity>>;

  std::map<Price, Level> bids;
  std::map<Price, Level> asks;

  explicit Contents(const std::vector<OrderSnapshot>& orders)
  {
    for (const auto& o : orders)
    {
      (o.side == Side::BUY ? bids : asks)[o.price].emplace_back(o.id, o.quantity);
    }
  }

  bool operator==(const Contents&) const = default;

  static Quantity total(const std::map<Price, Level>& levels, Price price)
  {
    Quantity sum{};
    if (const auto it = levels.find(price); it != levels.end())
    {
      for (const auto& order : it->second)
      {
        sum += order.second;
      }
    }
    return sum;
  }
};

// The same interface over a plain list of orders, oldest first.
class ReferenceBook
{
 public:
  explicit ReferenceBook(std::size_t capacity) : capacity_(capacity) {}

  OrderStatus add(OrderId id, Price price, Quantity quantity, Side side)
  {
    if (find(id) != orders_.end())
    {
      return OrderStatus::Extant;
    }
    if (orders_.size() == capacity_)
    {
      return OrderStatus::NoCapacity;
    }
    orders_.push_back({id, price, quantity, side});
    return OrderStatus::Ok;
  }

  OrderStatus remove(OrderId id)
  {
    const auto it = find(id);
    if (it == orders_.end())
    {
      return OrderStatus::NotFound;
    }
    orders_.erase(it);
    return OrderStatus::Ok;
  }

  OrderStatus modify(OrderId id, Quantity quantity)
  {
    const auto it = find(id);
    if (it == orders_.end())
    {
      return OrderStatus::NotFound;
    }
    it->quantity = quantity;
    return OrderStatus::Ok;
  }

  Contents contents() const { return Contents(orders_); }

 private:
  std::vector<OrderSnapshot>::iterator find(OrderId id)
  {
    return std::find_if(orders_.begin(), orders_.end(), [id](const OrderSnapshot& o)
                        { return o.id == id; });
  }

  std::size_t capacity_;
  std::vector<OrderSnapshot> orders_;
};

// Keys that hash to the last two and the first two buckets, so that runs are
// long and go over the end of the table.
template <typename Key, std::size_t N, typename MakeKey>
std::vector<Key> collidingKeys(MakeKey makeKey)
{
  constexpr std::size_t kBuckets = 2 * N;
  constexpr std::size_t kPerBucket = N / 2 + 3;
  const L3OrderBook<N> book;
  std::map<std::size_t, std::size_t> taken{{kBuckets - 2, 0}, {kBuckets - 1, 0}, {0, 0}, {1, 0}};
  std::vector<Key> keys;
  for (std::uint64_t i = 0; keys.size() < taken.size() * kPerBucket; ++i)
  {
    const Key key = makeKey(i);
    const auto bucket = taken.find(L3OrderBookProbe::homeOf(book, key));
    if (bucket != taken.end() && bucket->second < kPerBucket)
    {
      ++bucket->second;
      keys.push_back(key);
    }
  }
  return keys;
}

template <std::size_t N>
std::vector<OrderId> collidingIds()
{
  constexpr OrderId kMax = std::numeric_limits<OrderId>::max();
  auto ids = collidingKeys<OrderId, N>([](std::uint64_t i)
                                       { return OrderId{i}; });
  ids.insert(ids.end(), {kMax, kMax - 1, kMax - 2 * N});
  return ids;
}

// 0, 1, -1, 2, -2 and so on, as far as they collide, and the outermost prices.
template <std::size_t N>
std::vector<Price> collidingPrices()
{
  constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
  constexpr std::int64_t kMin = std::numeric_limits<std::int64_t>::min();
  auto prices = collidingKeys<Price, N>(
      [](std::uint64_t i)
      {
        const auto raw = static_cast<std::int64_t>((i + 1) / 2);
        return Price::fromRaw(i % 2 == 0 ? -raw : raw);
      });
  prices.insert(prices.end(), {Price::fromRaw(kMax), Price::fromRaw(-kMax), Price::fromRaw(kMin)});
  return prices;
}

// Empty when the book answers every query the way `expected` does.
template <std::size_t N>
std::string mismatch(L3OrderBook<N>& book, const Contents& expected, const std::vector<Price>& prices)
{
  const auto show = [](std::optional<Price> p)
  { return p ? std::to_string(p->raw()) : std::string("none"); };

  const auto bid = expected.bids.empty() ? std::nullopt : std::optional<Price>(expected.bids.rbegin()->first);
  const auto ask = expected.asks.empty() ? std::nullopt : std::optional<Price>(expected.asks.begin()->first);
  if (book.bestBid() != bid)
  {
    return "best bid " + show(book.bestBid()) + ", expected " + show(bid);
  }
  if (book.bestAsk() != ask)
  {
    return "best ask " + show(book.bestAsk()) + ", expected " + show(ask);
  }
  for (const Price price : prices)
  {
    if (book.bidAtPrice(price) != Contents::total(expected.bids, price))
    {
      return "bid quantity at " + show(price);
    }
    if (book.askAtPrice(price) != Contents::total(expected.asks, price))
    {
      return "ask quantity at " + show(price);
    }
  }
  return {};
}

template <std::size_t N>
void followReference(std::uint64_t seed)
{
  constexpr std::size_t kSteps = 3000;
  const auto ids = collidingIds<N>();
  const auto prices = collidingPrices<N>();

  // The remainder of the raw generator, unlike the standard distributions,
  // gives the same sequence with every standard library.
  std::mt19937_64 rng(seed);
  const auto below = [&rng](std::size_t n)
  { return static_cast<std::size_t>(rng() % n); };

  L3OrderBook<N> book;
  ReferenceBook reference(N);
  std::map<OrderStatus, std::size_t> answers;

  for (std::size_t step = 0; step < kSteps; ++step)
  {
    const bool filling = step / (16 * N) % 2 == 0;
    const std::size_t dice = below(100);
    const OrderId id = ids[below(ids.size())];
    const Price price = prices[below(prices.size())];
    const auto quantity = Quantity::fromRaw(static_cast<std::int64_t>(below(1000)));
    const Side side = below(2) == 0 ? Side::BUY : Side::SELL;

    std::string op;
    OrderStatus expected = OrderStatus::Ok;
    OrderStatus actual = OrderStatus::Ok;
    if (dice < 2)
    {
      op = "rebuild from its own snapshot";
      actual = book.buildFromSnapshot(book.exportSnapshot());
    }
    else if (dice < 15)
    {
      op = "modify";
      expected = reference.modify(id, quantity);
      actual = book.modifyOrder(id, quantity);
    }
    else if (dice < (filling ? 75u : 30u))
    {
      op = "add";
      expected = reference.add(id, price, quantity, side);
      actual = book.addOrder(id, price, quantity, side);
    }
    else
    {
      op = "remove";
      expected = reference.remove(id);
      actual = book.removeOrder(id);
    }
    ++answers[expected];

    const auto where = [&]
    {
      return "capacity " + std::to_string(N) + ", seed " + std::to_string(seed) + ", step " +
             std::to_string(step) + ": " + op + " id " + std::to_string(id) + " price " +
             std::to_string(price.raw()) + (side == Side::BUY ? " bid" : " ask");
    };
    ASSERT_EQ(actual, expected) << where();

    // Reading the best price warms its cache. A copy answers here, so that the
    // book itself also goes through changes with a cold cache.
    const Contents contents = reference.contents();
    L3OrderBook<N> copy = book;
    ASSERT_EQ(mismatch(copy, contents, prices), "") << where();
    if (below(2) == 0)
    {
      ASSERT_EQ(mismatch(book, contents, prices), "") << where();
    }
    if (step % 8 == 0)
    {
      ASSERT_TRUE(Contents(book.exportSnapshot().orders_) == contents) << where();
    }
  }

  for (const auto status : {OrderStatus::Ok, OrderStatus::NoCapacity, OrderStatus::NotFound, OrderStatus::Extant})
  {
    EXPECT_GT(answers[status], 0u) << "capacity " << N << ", seed " << seed << ": status "
                                   << static_cast<int>(status) << " never came up";
  }
}

template <typename T>
class L3OrderBookReferenceTest : public ::testing::Test
{
};

template <std::size_t... N>
using Capacities = ::testing::Types<std::integral_constant<std::size_t, N>...>;
using ReferenceCapacities = Capacities<1, 2, 3, 5, 8, 16>;
TYPED_TEST_SUITE(L3OrderBookReferenceTest, ReferenceCapacities);

}  // namespace

TYPED_TEST(L3OrderBookReferenceTest, AnswersLikeAPlainListOfOrders)
{
  for (std::uint64_t seed = 1; seed <= 4; ++seed)
  {
    followReference<TypeParam::value>(seed);
    if (this->HasFatalFailure())
    {
      return;
    }
  }
}

TEST(L3OrderBookTest, RefusesNewOrdersOnlyWhileMaxOrdersRest)
{
  constexpr OrderId kMaxId = std::numeric_limits<OrderId>::max();
  const Quantity qty = Quantity::fromRaw(7);
  L3OrderBook<2> book;

  ASSERT_EQ(book.addOrder(0, Price::fromRaw(0), qty, Side::BUY), OrderStatus::Ok);
  ASSERT_EQ(book.addOrder(kMaxId, Price::fromRaw(-3), qty, Side::SELL), OrderStatus::Ok);

  EXPECT_EQ(book.addOrder(1, Price::fromRaw(0), qty, Side::BUY), OrderStatus::NoCapacity);
  EXPECT_EQ(book.addOrder(1, Price::fromRaw(5), qty, Side::SELL), OrderStatus::NoCapacity);
  EXPECT_EQ(book.addOrder(0, Price::fromRaw(5), qty, Side::BUY), OrderStatus::Extant);
  EXPECT_EQ(book.addOrder(kMaxId, Price::fromRaw(5), qty, Side::BUY), OrderStatus::Extant);
  EXPECT_EQ(book.removeOrder(1), OrderStatus::NotFound);
  EXPECT_EQ(book.modifyOrder(1, qty), OrderStatus::NotFound);
  EXPECT_EQ(book.bestBid(), Price::fromRaw(0));
  EXPECT_EQ(book.bestAsk(), Price::fromRaw(-3));
  EXPECT_EQ(book.bidAtPrice(Price::fromRaw(0)), qty);
  EXPECT_EQ(book.askAtPrice(Price::fromRaw(-3)), qty);

  ASSERT_EQ(book.removeOrder(0), OrderStatus::Ok);
  EXPECT_EQ(book.removeOrder(0), OrderStatus::NotFound);
  EXPECT_EQ(book.addOrder(1, Price::fromRaw(5), qty, Side::SELL), OrderStatus::Ok);
  EXPECT_EQ(book.addOrder(0, Price::fromRaw(0), qty, Side::BUY), OrderStatus::NoCapacity);
}

// The two ids share the low 32 bits and hash to the same bucket.
TEST(L3OrderBookTest, IdsThatDifferOnlyInTheHighBitsAreDifferentOrders)
{
  const OrderId low = 5;
  const Price price = Price::fromRaw(100);
  L3OrderBook<4> book;
  OrderId high = low;
  do
  {
    high += OrderId{1} << 32;
  } while (L3OrderBookProbe::homeOf(book, high) != L3OrderBookProbe::homeOf(book, low));

  ASSERT_EQ(book.addOrder(low, price, Quantity::fromRaw(1), Side::BUY), OrderStatus::Ok);
  EXPECT_EQ(book.modifyOrder(high, Quantity::fromRaw(9)), OrderStatus::NotFound);
  EXPECT_EQ(book.removeOrder(high), OrderStatus::NotFound);
  ASSERT_EQ(book.addOrder(high, price, Quantity::fromRaw(2), Side::BUY), OrderStatus::Ok);
  EXPECT_EQ(book.bidAtPrice(price), Quantity::fromRaw(3));

  EXPECT_EQ(book.removeOrder(low), OrderStatus::Ok);
  EXPECT_EQ(book.bidAtPrice(price), Quantity::fromRaw(2));
  EXPECT_EQ(book.removeOrder(low), OrderStatus::NotFound);
  EXPECT_EQ(book.removeOrder(high), OrderStatus::Ok);
}

TEST(L3OrderBookTest, BuildFromSnapshotDropsWhatTheBookHeld)
{
  const Quantity qty = Quantity::fromRaw(7);
  L3OrderBook<4> book;
  ASSERT_EQ(book.addOrder(1, Price::fromRaw(50), qty, Side::BUY), OrderStatus::Ok);
  ASSERT_EQ(book.addOrder(2, Price::fromRaw(40), qty, Side::BUY), OrderStatus::Ok);
  ASSERT_EQ(book.addOrder(3, Price::fromRaw(60), qty, Side::SELL), OrderStatus::Ok);
  ASSERT_EQ(book.bestBid(), Price::fromRaw(50));
  ASSERT_EQ(book.bestAsk(), Price::fromRaw(60));

  // The order 2 comes back at another price and on the other side.
  L3Snapshot snap;
  snap.orders_ = {{2, Price::fromRaw(70), Quantity::fromRaw(8), Side::SELL},
                  {4, Price::fromRaw(30), Quantity::fromRaw(9), Side::BUY}};
  ASSERT_EQ(book.buildFromSnapshot(snap), OrderStatus::Ok);

  EXPECT_TRUE(Contents(book.exportSnapshot().orders_) == Contents(snap.orders_));
  EXPECT_EQ(book.bestBid(), Price::fromRaw(30));
  EXPECT_EQ(book.bestAsk(), Price::fromRaw(70));
  EXPECT_EQ(book.bidAtPrice(Price::fromRaw(50)), Quantity{});
  EXPECT_EQ(book.askAtPrice(Price::fromRaw(60)), Quantity{});
  EXPECT_EQ(book.removeOrder(1), OrderStatus::NotFound);
  EXPECT_EQ(book.removeOrder(3), OrderStatus::NotFound);

  // The places of the dropped orders are free again.
  EXPECT_EQ(book.addOrder(5, Price::fromRaw(30), qty, Side::BUY), OrderStatus::Ok);
  EXPECT_EQ(book.addOrder(6, Price::fromRaw(20), qty, Side::BUY), OrderStatus::Ok);
  EXPECT_EQ(book.addOrder(7, Price::fromRaw(20), qty, Side::BUY), OrderStatus::NoCapacity);

  ASSERT_EQ(book.buildFromSnapshot(L3Snapshot{}), OrderStatus::Ok);
  EXPECT_EQ(book.bestBid(), std::nullopt);
  EXPECT_EQ(book.bestAsk(), std::nullopt);
  EXPECT_TRUE(book.exportSnapshot().orders_.empty());
}

TEST(L3OrderBookTest, BuildFromSnapshotTakesTheFirstOrderOfARepeatedId)
{
  L3Snapshot snap;
  snap.orders_ = {{1, Price::fromRaw(50), Quantity::fromRaw(7), Side::BUY},
                  {1, Price::fromRaw(60), Quantity::fromRaw(8), Side::SELL},
                  {2, Price::fromRaw(70), Quantity::fromRaw(9), Side::SELL}};
  L3OrderBook<4> book;
  ASSERT_EQ(book.buildFromSnapshot(snap), OrderStatus::Ok);

  EXPECT_TRUE(Contents(book.exportSnapshot().orders_) == Contents({snap.orders_[0], snap.orders_[2]}));
}

namespace
{

using Orders = std::vector<OrderSnapshot>;

L3Snapshot snapshotOf(Orders orders)
{
  L3Snapshot snap;
  snap.orders_ = std::move(orders);
  return snap;
}

// `count` bids, each a tick above the one before, with the ids from 1000 on.
Orders risingBids(std::size_t count)
{
  Orders orders;
  for (std::size_t i = 0; i < count; ++i)
  {
    orders.push_back({OrderId{1000 + i}, Price::fromRaw(static_cast<std::int64_t>(10 + i)), Quantity::fromRaw(2), Side::BUY});
  }
  return orders;
}

// Empty when the two books hold the same orders in the same order and answer
// every query the same way. The arguments are copies: a query warms a cache.
template <std::size_t N>
std::string difference(L3OrderBook<N> actual, L3OrderBook<N> expected)
{
  if (!CompareL3Snapshots{}(actual.exportSnapshot(), expected.exportSnapshot()))
  {
    return "the exported snapshots differ";
  }
  if (actual.bestBid() != expected.bestBid())
  {
    return "the best bids differ";
  }
  if (actual.bestAsk() != expected.bestAsk())
  {
    return "the best asks differ";
  }
  for (std::int64_t raw = 0; raw < 100; ++raw)
  {
    const Price price = Price::fromRaw(raw);
    if (actual.bidAtPrice(price) != expected.bidAtPrice(price) ||
        actual.askAtPrice(price) != expected.askAtPrice(price))
    {
      return "the quantities at " + std::to_string(raw) + " differ";
    }
  }
  return {};
}

}  // namespace

static_assert(std::is_same_v<decltype(std::declval<L3OrderBook<4>&>().buildFromSnapshot(std::declval<const L3Snapshot&>())),
                             OrderStatus>);
static_assert(noexcept(std::declval<L3OrderBook<4>&>().buildFromSnapshot(std::declval<const L3Snapshot&>())));

TEST(L3OrderBookTest, ASnapshotOfExactlyMaxOrdersFits)
{
  const Quantity qty = Quantity::fromRaw(7);
  L3OrderBook<4> book;
  ASSERT_EQ(book.buildFromSnapshot(snapshotOf(risingBids(4))), OrderStatus::Ok);
  EXPECT_TRUE(CompareL3Snapshots{}(book.exportSnapshot(), snapshotOf(risingBids(4))));
  EXPECT_EQ(book.bestBid(), Price::fromRaw(13));
  EXPECT_EQ(book.addOrder(1, Price::fromRaw(10), qty, Side::BUY), OrderStatus::NoCapacity);

  // A full book takes another full snapshot.
  const Orders other{{1, Price::fromRaw(50), qty, Side::BUY},
                     {2, Price::fromRaw(60), qty, Side::SELL},
                     {3, Price::fromRaw(50), qty, Side::BUY},
                     {1003, Price::fromRaw(61), qty, Side::SELL}};
  ASSERT_EQ(book.buildFromSnapshot(snapshotOf(other)), OrderStatus::Ok);
  EXPECT_TRUE(Contents(book.exportSnapshot().orders_) == Contents(other));
  EXPECT_EQ(book.addOrder(4, Price::fromRaw(50), qty, Side::BUY), OrderStatus::NoCapacity);

  L3OrderBook<1> tiny;
  EXPECT_EQ(tiny.buildFromSnapshot(snapshotOf(risingBids(1))), OrderStatus::Ok);
  EXPECT_EQ(tiny.exportSnapshot().orders_.size(), 1u);
}

TEST(L3OrderBookTest, ASnapshotOverMaxOrdersIsRefusedAndTheBookStays)
{
  L3OrderBook<4> book;
  ASSERT_EQ(book.addOrder(1, Price::fromRaw(50), Quantity::fromRaw(3), Side::BUY), OrderStatus::Ok);
  ASSERT_EQ(book.addOrder(2, Price::fromRaw(60), Quantity::fromRaw(4), Side::SELL), OrderStatus::Ok);
  ASSERT_EQ(book.addOrder(3, Price::fromRaw(50), Quantity::fromRaw(5), Side::BUY), OrderStatus::Ok);

  EXPECT_EQ(book.buildFromSnapshot(snapshotOf(risingBids(5))), OrderStatus::NoCapacity);

  const Orders held{{1, Price::fromRaw(50), Quantity::fromRaw(3), Side::BUY},
                    {3, Price::fromRaw(50), Quantity::fromRaw(5), Side::BUY},
                    {2, Price::fromRaw(60), Quantity::fromRaw(4), Side::SELL}};
  EXPECT_TRUE(CompareL3Snapshots{}(book.exportSnapshot(), snapshotOf(held)));
  EXPECT_EQ(book.bestBid(), Price::fromRaw(50));
  EXPECT_EQ(book.bestAsk(), Price::fromRaw(60));
  EXPECT_EQ(book.bidAtPrice(Price::fromRaw(50)), Quantity::fromRaw(8));
  EXPECT_EQ(book.bidAtPrice(Price::fromRaw(10)), Quantity{});

  // The one free place is still free, and a place that is freed is taken again.
  EXPECT_EQ(book.modifyOrder(3, Quantity::fromRaw(6)), OrderStatus::Ok);
  EXPECT_EQ(book.bidAtPrice(Price::fromRaw(50)), Quantity::fromRaw(9));
  EXPECT_EQ(book.addOrder(1000, Price::fromRaw(51), Quantity::fromRaw(1), Side::BUY), OrderStatus::Ok);
  EXPECT_EQ(book.addOrder(1001, Price::fromRaw(51), Quantity::fromRaw(1), Side::BUY), OrderStatus::NoCapacity);
  EXPECT_EQ(book.removeOrder(1), OrderStatus::Ok);
  EXPECT_EQ(book.addOrder(1001, Price::fromRaw(51), Quantity::fromRaw(1), Side::BUY), OrderStatus::Ok);
  EXPECT_EQ(book.bestBid(), Price::fromRaw(51));

  L3OrderBook<1> tiny;
  ASSERT_EQ(tiny.addOrder(1, Price::fromRaw(50), Quantity::fromRaw(3), Side::BUY), OrderStatus::Ok);
  EXPECT_EQ(tiny.buildFromSnapshot(snapshotOf(risingBids(2))), OrderStatus::NoCapacity);
  EXPECT_EQ(tiny.bestBid(), Price::fromRaw(50));
}

// The first entry of a repeated id is held, also when the list ends with the
// repeat.
TEST(L3OrderBookTest, ASnapshotThatEndsWithARepeatedIdIsTaken)
{
  const Orders orders{{1, Price::fromRaw(50), Quantity::fromRaw(3), Side::BUY},
                      {2, Price::fromRaw(60), Quantity::fromRaw(4), Side::SELL},
                      {1, Price::fromRaw(51), Quantity::fromRaw(5), Side::BUY}};
  L3OrderBook<4> book;
  EXPECT_EQ(book.buildFromSnapshot(snapshotOf(orders)), OrderStatus::Ok);

  const Orders held{orders[0], orders[1]};
  EXPECT_TRUE(CompareL3Snapshots{}(book.exportSnapshot(), snapshotOf(held)));
  EXPECT_EQ(book.bestBid(), Price::fromRaw(50));
}

// The book after a refusal goes on exactly like a copy taken before it.
TEST(L3OrderBookTest, ARefusedSnapshotLeavesNoTraceInAnyBook)
{
  const Quantity qty = Quantity::fromRaw(7);
  const auto filled = [&qty](std::initializer_list<OrderId> removed)
  {
    L3OrderBook<4> book;
    EXPECT_EQ(book.addOrder(1, Price::fromRaw(50), qty, Side::BUY), OrderStatus::Ok);
    EXPECT_EQ(book.addOrder(2, Price::fromRaw(49), qty, Side::BUY), OrderStatus::Ok);
    EXPECT_EQ(book.addOrder(3, Price::fromRaw(60), qty, Side::SELL), OrderStatus::Ok);
    EXPECT_EQ(book.addOrder(4, Price::fromRaw(50), qty, Side::BUY), OrderStatus::Ok);
    for (const OrderId id : removed)
    {
      EXPECT_EQ(book.removeOrder(id), OrderStatus::Ok);
    }
    return book;
  };
  const std::vector<std::pair<std::string, L3OrderBook<4>>> books{
      {"never used", L3OrderBook<4>{}},
      {"full", filled({})},
      {"without the first order", filled({1})},
      {"without its best bids", filled({4, 1})},
      {"without its asks", filled({3})},
      {"emptied", filled({2, 1, 4, 3})},
  };

  const OrderSnapshot same{77, Price::fromRaw(20), qty, Side::BUY};
  const std::vector<std::pair<std::string, Orders>> tooLong{
      {"one too many", risingBids(5)},
      {"many times the capacity", risingBids(50)},
      {"one id repeated", {same, same, same, same, same}},
      {"one repeated id among others",
       {{1, Price::fromRaw(50), qty, Side::BUY},
        {2, Price::fromRaw(49), qty, Side::BUY},
        {3, Price::fromRaw(60), qty, Side::SELL},
        {4, Price::fromRaw(50), qty, Side::BUY},
        {4, Price::fromRaw(50), qty, Side::BUY}}},
  };

  for (const auto& [bookName, before] : books)
  {
    for (const auto& [listName, orders] : tooLong)
    {
      SCOPED_TRACE("book: " + bookName + ", snapshot: " + listName);
      L3OrderBook<4> expected = before;
      L3OrderBook<4> actual = before;
      ASSERT_EQ(actual.buildFromSnapshot(snapshotOf(orders)), OrderStatus::NoCapacity);
      ASSERT_EQ(difference(actual, expected), "");

      const auto step = [&](const std::string& name, const auto& change)
      {
        EXPECT_EQ(change(actual), change(expected)) << name;
        EXPECT_EQ(difference(actual, expected), "") << name;
      };
      for (const OrderId id : {1, 2, 3, 4, 77, 1000})
      {
        step("modify " + std::to_string(id), [id](auto& book)
             { return book.modifyOrder(id, Quantity::fromRaw(static_cast<std::int64_t>(id) + 1)); });
      }
      for (const OrderId id : {1000, 77, 5, 6, 7})
      {
        step("add " + std::to_string(id), [&](auto& book)
             { return book.addOrder(id, Price::fromRaw(48), qty, id % 2 == 0 ? Side::BUY : Side::SELL); });
      }
      for (const OrderId id : {3, 1000, 2, 77, 1, 4, 5, 6})
      {
        step("remove " + std::to_string(id), [id](auto& book)
             { return book.removeOrder(id); });
        step("add after the remove of " + std::to_string(id), [&](auto& book)
             { return book.addOrder(id + 5000, Price::fromRaw(47), qty, Side::SELL); });
      }

      // The next snapshot that fits is taken as usual.
      ASSERT_EQ(actual.buildFromSnapshot(snapshotOf(risingBids(4))), OrderStatus::Ok);
      EXPECT_TRUE(CompareL3Snapshots{}(actual.exportSnapshot(), snapshotOf(risingBids(4))));
    }
  }
}

TEST(L3OrderBookTest, ARepeatedIdInAFullSnapshotFitsAndLeavesAPlace)
{
  const Quantity qty = Quantity::fromRaw(7);
  Orders orders = risingBids(4);
  orders[2].id = orders[0].id;
  L3OrderBook<4> book;
  ASSERT_EQ(book.buildFromSnapshot(snapshotOf(orders)), OrderStatus::Ok);

  EXPECT_TRUE(Contents(book.exportSnapshot().orders_) == Contents({orders[0], orders[1], orders[3]}));
  EXPECT_EQ(book.addOrder(1, Price::fromRaw(5), qty, Side::BUY), OrderStatus::Ok);
  EXPECT_EQ(book.addOrder(2, Price::fromRaw(5), qty, Side::BUY), OrderStatus::NoCapacity);
}

TEST(L3OrderBookTest, TheDefaultBookTakesAFullSnapshotAndRefusesOneMore)
{
  constexpr std::size_t kMaxOrders = 8192;
  auto book = std::make_unique<L3OrderBook<>>();
  ASSERT_EQ(book->buildFromSnapshot(snapshotOf(risingBids(kMaxOrders))), OrderStatus::Ok);
  EXPECT_EQ(book->exportSnapshot().orders_.size(), kMaxOrders);
  EXPECT_EQ(book->bestBid(), Price::fromRaw(static_cast<std::int64_t>(10 + kMaxOrders - 1)));

  ASSERT_EQ(book->removeOrder(1000), OrderStatus::Ok);
  const L3Snapshot held = book->exportSnapshot();
  for (const std::size_t count : {kMaxOrders + 1, std::size_t{10'000}})
  {
    EXPECT_EQ(book->buildFromSnapshot(snapshotOf(risingBids(count))), OrderStatus::NoCapacity) << count;
    EXPECT_TRUE(CompareL3Snapshots{}(book->exportSnapshot(), held)) << count;
  }
}

// bestBid and bestAsk with a cold cache read levels from the front until they
// have seen as many live ones as are counted: a count that is too high or a
// level far from the front makes them read the whole array.
TEST(L3OrderBookTest, LevelsAreCountedAndTakeTheFirstFreePlace)
{
  using Places = std::vector<L3OrderBookProbe::Index>;
  const Quantity qty = Quantity::fromRaw(7);

  for (const Side side : {Side::BUY, Side::SELL})
  {
    L3OrderBook<8> book;
    const auto places = [&]
    { return L3OrderBookProbe::usedLevels(book, side); };
    const auto count = [&]
    { return L3OrderBookProbe::levelCount(book, side); };

    for (const OrderId id : {1, 2, 3})
    {
      ASSERT_EQ(book.addOrder(id, Price::fromRaw(static_cast<std::int64_t>(id)), qty, side), OrderStatus::Ok);
    }
    EXPECT_EQ(places(), (Places{0, 1, 2}));
    EXPECT_EQ(count(), 3u);

    ASSERT_EQ(book.removeOrder(2), OrderStatus::Ok);
    EXPECT_EQ(places(), (Places{0, 2}));
    EXPECT_EQ(count(), 2u);

    ASSERT_EQ(book.addOrder(4, Price::fromRaw(4), qty, side), OrderStatus::Ok);
    EXPECT_EQ(places(), (Places{0, 1, 2}));
    EXPECT_EQ(count(), 3u);

    ASSERT_EQ(book.buildFromSnapshot(book.exportSnapshot()), OrderStatus::Ok);
    EXPECT_EQ(places(), (Places{0, 1, 2}));
    EXPECT_EQ(count(), 3u);
  }
}

namespace
{

// Two bids and two asks rest all along while a bid and an ask at a time come
// and go, `kTurns` tables' worth of them.
template <std::size_t N, typename IdOf, typename PriceOf>
void churnAroundRestingOrders(IdOf idOf, PriceOf priceOf)
{
  constexpr std::size_t kTurns = 10;
  const Quantity qty = Quantity::fromRaw(3);
  const std::array<OrderSnapshot, 4> resting{{
      {0, Price::fromRaw(-1), Quantity::fromRaw(11), Side::BUY},
      {2 * N, Price::fromRaw(-1 - static_cast<std::int64_t>(2 * N)), Quantity::fromRaw(12), Side::BUY},
      {2 * N - 1, Price::fromRaw(1), Quantity::fromRaw(13), Side::SELL},
      {4 * N - 1, Price::fromRaw(1 + static_cast<std::int64_t>(2 * N)), Quantity::fromRaw(14), Side::SELL},
  }};

  auto holder = std::make_unique<L3OrderBook<N>>();
  auto& book = *holder;
  for (const auto& o : resting)
  {
    ASSERT_EQ(book.addOrder(o.id, o.price, o.quantity, o.side), OrderStatus::Ok);
  }

  for (std::uint64_t step = 0; step < kTurns * 2 * N; ++step)
  {
    const Price price = priceOf(step);
    ASSERT_EQ(book.addOrder(idOf(2 * step), price, qty, Side::BUY), OrderStatus::Ok) << "step " << step;
    ASSERT_EQ(book.addOrder(idOf(2 * step + 1), price, qty, Side::SELL), OrderStatus::Ok) << "step " << step;
    ASSERT_EQ(book.bidAtPrice(price), qty) << "step " << step;
    ASSERT_EQ(book.askAtPrice(price), qty) << "step " << step;
    ASSERT_EQ(book.removeOrder(idOf(2 * step)), OrderStatus::Ok) << "step " << step;
    ASSERT_EQ(book.removeOrder(idOf(2 * step + 1)), OrderStatus::Ok) << "step " << step;

    for (const auto& o : resting)
    {
      ASSERT_EQ(book.modifyOrder(o.id, o.quantity), OrderStatus::Ok) << "step " << step << ", id " << o.id;
      const auto atPrice = o.side == Side::BUY ? book.bidAtPrice(o.price) : book.askAtPrice(o.price);
      ASSERT_EQ(atPrice, o.quantity) << "step " << step << ", id " << o.id;
    }
  }

  EXPECT_EQ(book.bestBid(), resting[0].price);
  EXPECT_EQ(book.bestAsk(), resting[2].price);
  EXPECT_TRUE(Contents(book.exportSnapshot().orders_) == Contents({resting.begin(), resting.end()}));
}

template <std::size_t N>
void churnFreshIds()
{
  churnAroundRestingOrders<N>([](std::uint64_t i)
                              { return OrderId{4 * N + i}; },
                              [](std::uint64_t)
                              { return Price::fromRaw(1000); });
}

template <std::size_t N>
void churnFreshPrices()
{
  churnAroundRestingOrders<N>([](std::uint64_t i)
                              { return OrderId{4 * N + i % 2}; },
                              [](std::uint64_t i)
                              { return Price::fromRaw(static_cast<std::int64_t>(4 * N + i)); });
}

}  // namespace

TEST(L3OrderBookTest, AnyNumberOfDistinctIdsPassThroughTheBook)
{
  churnFreshIds<6>();
  churnFreshIds<8192>();
}

TEST(L3OrderBookTest, AnyNumberOfDistinctPricesPassThroughTheBook)
{
  churnFreshPrices<6>();
  churnFreshPrices<8192>();
}

namespace
{

// N + 1 orders, each alone at its price. The id and the price of an order hash
// to the same bucket, `homes[k]` for the order k.
template <std::size_t N>
struct OrdersWithHomes
{
  static constexpr std::size_t kCount = N + 1;
  static constexpr std::size_t kBuckets = 2 * N;
  using Homes = std::array<std::size_t, kCount>;

  Homes homes{};
  std::array<OrderId, kCount> ids{};
  std::array<Price, kCount> prices{};

  explicit OrdersWithHomes(const Homes& wanted) : homes(wanted)
  {
    const L3OrderBook<N> book;
    OrderId id = 0;
    std::int64_t raw = 0;
    for (std::size_t k = 0; k < kCount; ++k)
    {
      // Each number is taken once: the search goes on from the last one.
      while (L3OrderBookProbe::homeOf(book, id) != homes[k])
      {
        ++id;
      }
      ids[k] = id++;
      while (L3OrderBookProbe::homeOf(book, Price::fromRaw(raw)) != homes[k])
      {
        raw = raw > 0 ? -raw : 1 - raw;
      }
      prices[k] = Price::fromRaw(raw);
      raw = raw > 0 ? -raw : 1 - raw;
    }
  }

  static Quantity quantity(std::size_t k) { return Quantity::fromRaw(static_cast<std::int64_t>(k) + 1); }

  // One character per bucket, the number of the order or a dot: first the table
  // of ids, then the table of prices.
  std::string layout(const L3OrderBook<N>& book, Side side) const
  {
    std::string text;
    for (std::size_t b = 0; b < kBuckets; ++b)
    {
      text += name(ids, L3OrderBookProbe::idAt(book, b));
    }
    for (std::size_t b = 0; b < kBuckets; ++b)
    {
      text += name(prices, L3OrderBookProbe::priceAt(book, side, b));
    }
    return text;
  }

  // Each resting order is in either table once, and no bucket between the one
  // it hashes to and the one it is in is empty.
  bool isSound(const std::string& layout, const std::array<bool, kCount>& rests) const
  {
    for (const std::string& table : {layout.substr(0, kBuckets), layout.substr(kBuckets)})
    {
      for (std::size_t k = 0; k < kCount; ++k)
      {
        const char order = static_cast<char>('0' + k);
        if (std::count(table.begin(), table.end(), order) != (rests[k] ? 1 : 0))
        {
          return false;
        }
        for (std::size_t b = homes[k]; rests[k] && table[b] != order; b = (b + 1) % kBuckets)
        {
          if (table[b] == '.')
          {
            return false;
          }
        }
      }
    }
    return true;
  }

 private:
  template <typename Key>
  static char name(const std::array<Key, kCount>& keys, const std::optional<Key>& key)
  {
    if (!key)
    {
      return '.';
    }
    const auto it = std::find(keys.begin(), keys.end(), *key);
    return it == keys.end() ? '?' : static_cast<char>('0' + (it - keys.begin()));
  }
};

// Goes through every layout that adds and removes in any order can bring the
// tables to, and tries every add and every remove from each.
template <std::size_t N>
void visitEveryLayout(const OrdersWithHomes<N>& orders, Side side)
{
  constexpr std::size_t kCount = OrdersWithHomes<N>::kCount;
  struct State
  {
    L3OrderBook<N> book;
    std::array<bool, kCount> rests{};
  };

  std::vector<State> pending(1);
  std::set<std::string> visited{orders.layout(pending.front().book, side)};
  while (!pending.empty())
  {
    const State before = pending.back();
    pending.pop_back();
    const auto resting = std::count(before.rests.begin(), before.rests.end(), true);

    for (std::size_t k = 0; k < kCount; ++k)
    {
      State after = before;
      OrderStatus expected = OrderStatus::Ok;
      OrderStatus actual = OrderStatus::Ok;
      if (before.rests[k])
      {
        actual = after.book.removeOrder(orders.ids[k]);
        after.rests[k] = false;
      }
      else
      {
        actual = after.book.addOrder(orders.ids[k], orders.prices[k], orders.quantity(k), side);
        after.rests[k] = resting < static_cast<std::ptrdiff_t>(N);
        expected = after.rests[k] ? OrderStatus::Ok : OrderStatus::NoCapacity;
      }

      const std::string layout = orders.layout(after.book, side);
      const auto where = [&]
      {
        return "capacity " + std::to_string(N) + ", homes " + ::testing::PrintToString(orders.homes) +
               (side == Side::BUY ? ", bids, " : ", asks, ") + (before.rests[k] ? "remove " : "add ") +
               std::to_string(k) + ": " + orders.layout(before.book, side) + " -> " + layout;
      };
      ASSERT_EQ(actual, expected) << where();
      ASSERT_TRUE(orders.isSound(layout, after.rests)) << where();
      for (std::size_t other = 0; other < kCount; ++other)
      {
        const bool rests = after.rests[other];
        const Price price = orders.prices[other];
        ASSERT_EQ(after.book.modifyOrder(orders.ids[other], orders.quantity(other)),
                  rests ? OrderStatus::Ok : OrderStatus::NotFound)
            << where() << ", order " << other;
        ASSERT_EQ(side == Side::BUY ? after.book.bidAtPrice(price) : after.book.askAtPrice(price),
                  rests ? orders.quantity(other) : Quantity{})
            << where() << ", order " << other;
      }

      if (visited.insert(layout).second)
      {
        pending.push_back(after);
      }
    }
  }
}

template <std::size_t N>
void visitEveryLayoutOfEveryHomes()
{
  typename OrdersWithHomes<N>::Homes homes{};
  for (;;)
  {
    const OrdersWithHomes<N> orders(homes);
    for (const Side side : {Side::BUY, Side::SELL})
    {
      visitEveryLayout<N>(orders, side);
      if (::testing::Test::HasFatalFailure())
      {
        return;
      }
    }

    // The next combination in which the homes do not decrease; any other one is
    // the same with the orders renumbered.
    std::size_t k = homes.size();
    while (k > 0 && homes[k - 1] + 1 == OrdersWithHomes<N>::kBuckets)
    {
      --k;
    }
    if (k == 0)
    {
      return;
    }
    std::fill(homes.begin() + static_cast<std::ptrdiff_t>(k) - 1, homes.end(), homes[k - 1] + 1);
  }
}

}  // namespace

TEST(L3OrderBookTest, EveryLayoutOfATinyTableKeepsEveryOrderReachable)
{
  visitEveryLayoutOfEveryHomes<1>();
  visitEveryLayoutOfEveryHomes<2>();
  visitEveryLayoutOfEveryHomes<3>();
}
