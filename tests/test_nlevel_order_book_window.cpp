/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/book/events/book_update_event.h"
#include "lrvx/book/nlevel_order_book.h"
#include "lrvx/common.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory_resource>
#include <optional>
#include <stdexcept>
#include <vector>

using namespace lrvx;

namespace
{

// Standalone event builder: these cases need their own tick size and level
// count, so they cannot share the pooled fixture in test_nlevel_order_book.cpp.
class Update
{
 public:
  explicit Update(BookUpdateType type) : _res(_buf, sizeof(_buf)), _ev(&_res)
  {
    _ev.update.type = type;
  }

  Update& bid(int64_t priceRaw, double qty)
  {
    _ev.update.bids.push_back({Price::fromRaw(priceRaw), Quantity::fromDouble(qty)});
    return *this;
  }

  Update& ask(int64_t priceRaw, double qty)
  {
    _ev.update.asks.push_back({Price::fromRaw(priceRaw), Quantity::fromDouble(qty)});
    return *this;
  }

  const BookUpdateEvent& event() const { return _ev; }

 private:
  std::byte _buf[65536];
  std::pmr::monotonic_buffer_resource _res;
  BookUpdateEvent _ev;
};

constexpr int64_t kTenthRaw = 10000000;  // 0.1 at a price scale of 1e8

using Slots = std::map<int64_t, double>;  // tick -> quantity

// The levels of one side, read slot by slot over `count` ticks. getBidLevels
// starts at the best level and would not show one left behind above it.
template <size_t Levels>
Slots slotsOf(const NLevelOrderBook<Levels>& book, Side side, int64_t firstTick, int64_t count)
{
  Slots out;
  for (int64_t tick = firstTick; tick < firstTick + count; ++tick)
  {
    const Price price = Price::fromRaw(tick * book.tickSize().raw());
    const Quantity qty = side == Side::BUY ? book.bidAtPrice(price) : book.askAtPrice(price);
    if (!qty.isZero())
    {
      out[tick] = qty.toDouble();
    }
  }
  return out;
}

}  // namespace

// A delta-only feed walks the market off the end of the tick window. Bybit and
// Bitget re-send a snapshot only on connect and on a sequence gap, so nothing
// re-anchors the window in between: the book used to drop every level past the
// edge and go dark until the next reconnect.
TEST(NLevelOrderBookWindow, SurvivesDeltaOnlyDrift)
{
  constexpr size_t kLevels = 512;
  constexpr int64_t kDepth = 25;
  constexpr int64_t kBidTop = 599999;  // 59999.90 at a tick of 0.1
  constexpr int64_t kAskTop = 600001;  // 60000.10

  NLevelOrderBook<kLevels> book{Price::fromRaw(kTenthRaw)};

  {
    Update snap(BookUpdateType::SNAPSHOT);
    for (int64_t k = 0; k < kDepth; ++k)
    {
      snap.bid((kBidTop - k) * kTenthRaw, 1.0);
      snap.ask((kAskTop + k) * kTenthRaw, 1.0);
    }
    book.applyBookUpdate(snap.event());
  }

  ASSERT_TRUE(book.bestBid().has_value());
  ASSERT_EQ(book.bestBid()->raw(), kBidTop * kTenthRaw);

  // 600 ticks of upward drift is $60 on a 0.1-tick instrument. Each step lifts
  // both bands by one tick: add the new top level, drop the stale bottom one.
  constexpr int64_t kSteps = 600;
  for (int64_t s = 1; s <= kSteps; ++s)
  {
    Update d(BookUpdateType::DELTA);
    d.bid((kBidTop + s) * kTenthRaw, 1.0);
    d.bid((kBidTop + s - kDepth) * kTenthRaw, 0.0);
    d.ask((kAskTop + s + kDepth - 1) * kTenthRaw, 1.0);
    d.ask((kAskTop + s - 1) * kTenthRaw, 0.0);
    book.applyBookUpdate(d.event());

    ASSERT_TRUE(book.bestBid().has_value()) << "bid side went dark at +" << s << " ticks";
    ASSERT_TRUE(book.bestAsk().has_value()) << "ask side went dark at +" << s << " ticks";
    ASSERT_EQ(book.bestBid()->raw(), (kBidTop + s) * kTenthRaw) << "at +" << s << " ticks";
    ASSERT_EQ(book.bestAsk()->raw(), (kAskTop + s) * kTenthRaw) << "at +" << s << " ticks";
  }

  // Depth behind the touch has to survive the re-anchor, not just the top level.
  EXPECT_EQ(book.getBidLevels(kDepth).size(), static_cast<size_t>(kDepth));
  EXPECT_EQ(book.getAskLevels(kDepth).size(), static_cast<size_t>(kDepth));
  EXPECT_EQ(book.bidAtPrice(Price::fromRaw((kBidTop + kSteps - 5) * kTenthRaw)).toDouble(), 1.0);
}

TEST(NLevelOrderBookWindow, SurvivesDownwardDeltaOnlyDrift)
{
  constexpr size_t kLevels = 512;
  constexpr int64_t kBidTop = 300000;
  constexpr int64_t kAskTop = 300002;

  NLevelOrderBook<kLevels> book{Price::fromRaw(kTenthRaw)};

  {
    Update snap(BookUpdateType::SNAPSHOT);
    snap.bid(kBidTop * kTenthRaw, 1.0).ask(kAskTop * kTenthRaw, 1.0);
    book.applyBookUpdate(snap.event());
  }

  for (int64_t s = 1; s <= 900; ++s)
  {
    Update d(BookUpdateType::DELTA);
    d.bid((kBidTop - s) * kTenthRaw, 1.0);
    d.bid((kBidTop - s + 1) * kTenthRaw, 0.0);
    d.ask((kAskTop - s) * kTenthRaw, 1.0);
    d.ask((kAskTop - s + 1) * kTenthRaw, 0.0);
    book.applyBookUpdate(d.event());

    ASSERT_EQ(book.bestBid().value_or(Price{}).raw(), (kBidTop - s) * kTenthRaw)
        << "at -" << s << " ticks";
    ASSERT_EQ(book.bestAsk().value_or(Price{}).raw(), (kAskTop - s) * kTenthRaw)
        << "at -" << s << " ticks";
  }
}

// A level far enough away that keeping it would cost the whole current book is
// still dropped. Re-anchoring must never trade live depth for one outlier.
TEST(NLevelOrderBookWindow, IgnoresLevelsTooFarToCoexistWithTheBook)
{
  constexpr size_t kLevels = 512;
  NLevelOrderBook<kLevels> book{Price::fromRaw(kTenthRaw)};

  {
    Update snap(BookUpdateType::SNAPSHOT);
    snap.bid(600000 * kTenthRaw, 1.0).ask(600002 * kTenthRaw, 1.0);
    book.applyBookUpdate(snap.event());
  }

  Update d(BookUpdateType::DELTA);
  d.bid(1 * kTenthRaw, 5.0);  // 0.1 while the market is at 60000
  book.applyBookUpdate(d.event());

  EXPECT_EQ(book.bestBid().value_or(Price{}).raw(), 600000 * kTenthRaw);
  EXPECT_EQ(book.bestAsk().value_or(Price{}).raw(), 600002 * kTenthRaw);
  EXPECT_EQ(book.bidAtPrice(Price::fromRaw(1 * kTenthRaw)).toDouble(), 0.0);
}

// A removal names a price the book does not hold, so it can never justify
// moving the window.
TEST(NLevelOrderBookWindow, OutOfWindowRemovalDoesNotMoveTheWindow)
{
  constexpr size_t kLevels = 512;
  NLevelOrderBook<kLevels> book{Price::fromRaw(kTenthRaw)};

  {
    Update snap(BookUpdateType::SNAPSHOT);
    snap.bid(600000 * kTenthRaw, 1.0).ask(600002 * kTenthRaw, 1.0);
    book.applyBookUpdate(snap.event());
  }

  Update d(BookUpdateType::DELTA);
  d.bid(500000 * kTenthRaw, 0.0);
  book.applyBookUpdate(d.event());

  EXPECT_EQ(book.bestBid().value_or(Price{}).raw(), 600000 * kTenthRaw);
  EXPECT_EQ(book.bestAsk().value_or(Price{}).raw(), 600002 * kTenthRaw);
}

TEST(NLevelOrderBookWindow, DeltaAnchorsAnEmptyBook)
{
  NLevelOrderBook<512> book{Price::fromRaw(kTenthRaw)};

  Update d(BookUpdateType::DELTA);
  d.bid(600000 * kTenthRaw, 2.0).ask(600002 * kTenthRaw, 3.0);
  book.applyBookUpdate(d.event());

  EXPECT_EQ(book.bestBid().value_or(Price{}).raw(), 600000 * kTenthRaw);
  EXPECT_EQ(book.bestAsk().value_or(Price{}).raw(), 600002 * kTenthRaw);
}

// Emptying a side by delta left the side's index bounds at MAX_LEVELS. The next
// consume then read one element past the end of the array, which under a
// hardened standard library is an abort and otherwise silently folds a
// neighbouring field into the filled quantity.
TEST(NLevelOrderBookWindow, ConsumeAsksAfterDeltaEmptiedTheSide)
{
  NLevelOrderBook<1024> book{Price::fromRaw(kTenthRaw)};

  {
    Update snap(BookUpdateType::SNAPSHOT);
    snap.bid(1000 * kTenthRaw, 1.0).ask(1001 * kTenthRaw, 1.0);
    book.applyBookUpdate(snap.event());
  }
  {
    Update d(BookUpdateType::DELTA);
    d.ask(1001 * kTenthRaw, 0.0);
    book.applyBookUpdate(d.event());
  }
  ASSERT_FALSE(book.bestAsk().has_value());
  {
    Update d(BookUpdateType::DELTA);
    d.ask(1003 * kTenthRaw, 2.0);
    book.applyBookUpdate(d.event());
  }
  ASSERT_EQ(book.bestAsk().value_or(Price{}).raw(), 1003 * kTenthRaw);

  const auto [filled, notional] = book.consumeAsks(Quantity::fromDouble(10.0));
  EXPECT_EQ(filled.raw(), Quantity::fromDouble(2.0).raw());
  EXPECT_EQ(notional.raw(), Volume::fromDouble(200.6).raw());
}

TEST(NLevelOrderBookWindow, ConsumeBidsAfterDeltaEmptiedTheSide)
{
  NLevelOrderBook<1024> book{Price::fromRaw(kTenthRaw)};

  {
    Update snap(BookUpdateType::SNAPSHOT);
    snap.bid(1000 * kTenthRaw, 1.0).ask(1001 * kTenthRaw, 1.0);
    book.applyBookUpdate(snap.event());
  }
  {
    Update d(BookUpdateType::DELTA);
    d.bid(1000 * kTenthRaw, 0.0);
    book.applyBookUpdate(d.event());
  }
  ASSERT_FALSE(book.bestBid().has_value());
  {
    Update d(BookUpdateType::DELTA);
    d.bid(998 * kTenthRaw, 2.0);
    book.applyBookUpdate(d.event());
  }

  const auto [filled, notional] = book.consumeBids(Quantity::fromDouble(10.0));
  EXPECT_EQ(filled.raw(), Quantity::fromDouble(2.0).raw());
  EXPECT_EQ(notional.raw(), Volume::fromDouble(199.6).raw());
}

// Price scale is fixed at 1e8, so a 1e-8 tick is a raw divisor of 1 and a 2e-8
// tick a divisor of 2. Every level used to collapse onto index 1.
TEST(NLevelOrderBookWindow, TinyTickSizesKeepLevelsApart)
{
  for (int64_t tickRaw : {int64_t{1}, int64_t{2}, int64_t{3}, int64_t{4}})
  {
    NLevelOrderBook<1024> book{Price::fromRaw(tickRaw)};

    const int64_t bidTick = 1000 / tickRaw;
    const int64_t askTick = bidTick + 2;

    Update snap(BookUpdateType::SNAPSHOT);
    snap.bid(bidTick * tickRaw, 1.0).ask(askTick * tickRaw, 1.0);
    book.applyBookUpdate(snap.event());

    ASSERT_TRUE(book.bestBid().has_value()) << "tickRaw=" << tickRaw;
    EXPECT_EQ(book.bestBid()->raw(), bidTick * tickRaw) << "tickRaw=" << tickRaw;
    EXPECT_EQ(book.bestAsk()->raw(), askTick * tickRaw) << "tickRaw=" << tickRaw;
    EXPECT_FALSE(book.isCrossed()) << "tickRaw=" << tickRaw;
    EXPECT_EQ(book.spread()->raw(), 2 * tickRaw) << "tickRaw=" << tickRaw;
    EXPECT_EQ(book.mid()->raw(), (bidTick + askTick) * tickRaw / 2) << "tickRaw=" << tickRaw;
  }
}

// mid() rounded each side down to a whole tick before averaging, so an odd raw
// tick lost half a tick per side: -20% at a raw tick of 5, -100% at 1.
TEST(NLevelOrderBookWindow, MidIsExactForOddRawTickSizes)
{
  {
    NLevelOrderBook<1024> book{Price::fromRaw(5)};
    Update snap(BookUpdateType::SNAPSHOT);
    snap.bid(1000, 1.0).ask(1010, 1.0);
    book.applyBookUpdate(snap.event());
    ASSERT_TRUE(book.mid().has_value());
    EXPECT_EQ(book.mid()->raw(), 1005);
  }
  {
    NLevelOrderBook<1024> book{Price::fromRaw(3)};
    Update snap(BookUpdateType::SNAPSHOT);
    snap.bid(300, 1.0).ask(600, 1.0);
    book.applyBookUpdate(snap.event());
    ASSERT_TRUE(book.mid().has_value());
    EXPECT_EQ(book.mid()->raw(), 450);
  }
}

// The book's own mid() and SymbolContext::mid() answer the same question, and
// the C and Python surfaces read the book's. They used to disagree by 20%.
TEST(NLevelOrderBookWindow, MidMatchesTheAverageOfBothSides)
{
  for (int64_t tickRaw : {int64_t{1}, int64_t{3}, int64_t{5}, int64_t{25}, int64_t{10000000}})
  {
    NLevelOrderBook<1024> book{Price::fromRaw(tickRaw)};

    Update snap(BookUpdateType::SNAPSHOT);
    snap.bid(200 * tickRaw, 1.0).ask(203 * tickRaw, 1.0);
    book.applyBookUpdate(snap.event());

    ASSERT_TRUE(book.mid().has_value()) << "tickRaw=" << tickRaw;
    const int64_t expected = (book.bestBid()->raw() + book.bestAsk()->raw()) / 2;
    EXPECT_EQ(book.mid()->raw(), expected) << "tickRaw=" << tickRaw;
  }
}

// A zero tick size divided by zero inside the reciprocal and produced a book
// that was dead for the rest of its life without a single diagnostic.
TEST(NLevelOrderBookWindow, RejectsNonPositiveTickSize)
{
  EXPECT_THROW((NLevelOrderBook<64>{Price::fromRaw(0)}), std::invalid_argument);
  EXPECT_THROW((NLevelOrderBook<64>{Price{}}), std::invalid_argument);
  EXPECT_THROW((NLevelOrderBook<64>{Price::fromRaw(-1)}), std::invalid_argument);
  EXPECT_THROW((NLevelOrderBook<64>{Price::fromDouble(-0.01)}), std::invalid_argument);
  EXPECT_NO_THROW((NLevelOrderBook<64>{Price::fromRaw(1)}));
}

// A bid between two ticks belongs to the lower tick and an ask to the higher
// one, at the ends of the window too. The book spans the whole window here, so
// it cannot move: a level inside is stored and one outside is dropped.
TEST(NLevelOrderBookWindow, DeltaStoresExactlyTheTicksOfTheWindow)
{
  constexpr int64_t kLevels = 64;
  for (const int64_t tickRaw : {int64_t{7}, int64_t{8}, kTenthRaw})
  {
    for (const int64_t first : {int64_t{600000}, int64_t{-20}, int64_t{-600000}})
    {
      SCOPED_TRACE(::testing::Message() << "raw tick " << tickRaw << ", first " << first);
      const int64_t last = first + kLevels - 1;

      NLevelOrderBook<kLevels> book{Price::fromRaw(tickRaw)};
      Update snap(BookUpdateType::SNAPSHOT);
      snap.bid(first * tickRaw, 1.0).bid(last * tickRaw, 1.0);
      snap.ask(first * tickRaw, 1.0).ask(last * tickRaw, 1.0);
      book.applyBookUpdate(snap.event());

      Update outside(BookUpdateType::DELTA);
      outside.bid(first * tickRaw - 1, 9.0).bid((last + 1) * tickRaw, 9.0);
      outside.ask((first - 1) * tickRaw, 9.0).ask(last * tickRaw + 1, 9.0);
      book.applyBookUpdate(outside.event());

      const Slots untouched{{first, 1.0}, {last, 1.0}};
      EXPECT_EQ(slotsOf(book, Side::BUY, first - 2, kLevels + 4), untouched);
      EXPECT_EQ(slotsOf(book, Side::SELL, first - 2, kLevels + 4), untouched);

      Update inside(BookUpdateType::DELTA);
      inside.bid(first * tickRaw + tickRaw - 1, 2.0).bid(last * tickRaw + tickRaw - 1, 3.0);
      inside.ask((first - 1) * tickRaw + 1, 4.0).ask((last - 1) * tickRaw + 1, 5.0);
      book.applyBookUpdate(inside.event());

      EXPECT_EQ(slotsOf(book, Side::BUY, first - 2, kLevels + 4),
                (Slots{{first, 2.0}, {last, 3.0}}));
      EXPECT_EQ(slotsOf(book, Side::SELL, first - 2, kLevels + 4),
                (Slots{{first, 4.0}, {last, 5.0}}));
    }
  }
}

// With room to move, a level in the first or the last slot leaves the window
// where it is, and a level one tick past either end moves it and is kept.
TEST(NLevelOrderBookWindow, OnlyALevelPastTheEndMovesTheWindow)
{
  constexpr int64_t kLevels = 64;
  constexpr int64_t kTick = kTenthRaw;

  struct Case
  {
    Side side;
    int64_t offsetRaw;  // from the price of the level in the middle
    int64_t tick;       // the tick it belongs to, from the same level
    bool moves;
  };
  const std::vector<Case> cases = {
      {Side::BUY, -32 * kTick, -32, false},
      {Side::BUY, -32 * kTick - 1, -33, true},
      {Side::BUY, 31 * kTick, 31, false},
      {Side::BUY, 32 * kTick - 1, 31, false},
      {Side::BUY, 32 * kTick, 32, true},
      {Side::SELL, -32 * kTick, -32, false},
      {Side::SELL, -33 * kTick + 1, -32, false},
      {Side::SELL, -33 * kTick, -33, true},
      {Side::SELL, 31 * kTick, 31, false},
      {Side::SELL, 31 * kTick + 1, 32, true},
  };
  for (const int64_t middle : {int64_t{600000}, int64_t{-600000}})
  {
    for (const Case& c : cases)
    {
      SCOPED_TRACE(::testing::Message() << "middle " << middle << ", offset " << c.offsetRaw
                                        << (c.side == Side::BUY ? " bid" : " ask"));
      const bool bid = c.side == Side::BUY;

      // The level in the middle is on the other side, alone there.
      NLevelOrderBook<kLevels> book{Price::fromRaw(kTick)};
      Update snap(BookUpdateType::SNAPSHOT);
      bid ? snap.ask(middle * kTick, 1.0) : snap.bid(middle * kTick, 1.0);
      book.applyBookUpdate(snap.event());
      ASSERT_EQ(bid ? book.bestAskIndex() : book.bestBidIndex(), size_t{32});

      Update d(BookUpdateType::DELTA);
      bid ? d.bid(middle * kTick + c.offsetRaw, 2.0) : d.ask(middle * kTick + c.offsetRaw, 2.0);
      book.applyBookUpdate(d.event());

      EXPECT_EQ(slotsOf(book, c.side, middle - 70, 140), (Slots{{middle + c.tick, 2.0}}));
      EXPECT_EQ(slotsOf(book, bid ? Side::SELL : Side::BUY, middle - 70, 140),
                (Slots{{middle, 1.0}}));
      EXPECT_EQ((bid ? book.bestAskIndex() : book.bestBidIndex()) != size_t{32}, c.moves);
    }
  }
}

// A snapshot empties only the slots between the bounds of each side, so the
// bounds have to follow every way a delta can widen, narrow or empty them.
TEST(NLevelOrderBookWindow, SnapshotAndClearLeaveNothingOfTheEarlierBook)
{
  constexpr int64_t kLevels = 64;
  constexpr int64_t kMid = 1000;  // the window is [968, 1031]

  struct Step
  {
    int64_t tick;
    double qty;
  };
  const std::vector<std::vector<std::vector<Step>>> histories = {
      {{{968, 1.0}, {1031, 1.0}}},                              // widened to both ends
      {{{968, 1.0}, {1031, 1.0}}, {{968, 0.0}, {1031, 0.0}}},   // and back
      {{{970, 1.0}, {980, 1.0}, {1020, 1.0}}, {{970, 0.0}}},    // the lowest one removed
      {{{980, 1.0}, {1020, 1.0}, {1030, 1.0}}, {{1030, 0.0}}},  // the highest one removed
      {{{1000, 0.0}}},                                          // emptied
      {{{1000, 0.0}}, {{968, 1.0}}},                            // and filled at the first slot
      {{{1000, 0.0}}, {{1031, 1.0}}},                           // and at the last one
      {{{1000, 0.0}, {1010, 1.0}, {1010, 0.0}, {990, 1.0}}},    // within one update
      {{{1032, 1.0}}, {{1000, 0.0}}},                           // the window moved up
      {{{967, 1.0}}, {{1000, 0.0}}, {{985, 1.0}}},              // the window moved down
      {{{1000, 0.0}}, {{5000, 1.0}}, {{5031, 1.0}}},            // and far away
  };

  for (size_t h = 0; h < histories.size(); ++h)
  {
    for (const bool useClear : {false, true})
    {
      SCOPED_TRACE(::testing::Message() << "history " << h << (useClear ? ", clear()" : ""));
      NLevelOrderBook<kLevels> book{Price::fromRaw(kTenthRaw)};
      Update snap(BookUpdateType::SNAPSHOT);
      snap.bid(kMid * kTenthRaw, 1.0).ask(kMid * kTenthRaw, 1.0);
      book.applyBookUpdate(snap.event());
      for (const auto& steps : histories[h])
      {
        Update d(BookUpdateType::DELTA);
        for (const Step& s : steps)
        {
          d.bid(s.tick * kTenthRaw, s.qty).ask(s.tick * kTenthRaw, s.qty);
        }
        book.applyBookUpdate(d.event());
      }

      // A snapshot of one removed level holds nothing and centres the window.
      int64_t first = 0;
      if (useClear)
      {
        book.clear();
      }
      else
      {
        Update empty(BookUpdateType::SNAPSHOT);
        empty.bid(kMid * kTenthRaw, 0.0);
        book.applyBookUpdate(empty.event());
        first = kMid - kLevels;
      }
      EXPECT_EQ(slotsOf(book, Side::BUY, first, 2 * kLevels), Slots{});
      EXPECT_EQ(slotsOf(book, Side::SELL, first, 2 * kLevels), Slots{});
      EXPECT_FALSE(book.bestBid().has_value());
      EXPECT_FALSE(book.bestAsk().has_value());
    }
  }
}

// A window next to one end of the price range reaches past that end. A price
// at the other end is far outside it, however the difference of the two wraps,
// and an empty book has to follow it.
TEST(NLevelOrderBookWindow, EmptyBookFollowsAPriceFromTheOtherEndOfTheRange)
{
  constexpr int64_t kLevels = 512;
  constexpr int64_t kMax = std::numeric_limits<int64_t>::max();

  for (const int64_t tickRaw : {int64_t{8}, kTenthRaw, int64_t{1} << 53, kMax / kLevels})
  {
    const int64_t end = kMax / tickRaw * tickRaw;
    for (const int64_t from : {end, -end})
    {
      for (const Side side : {Side::BUY, Side::SELL})
      {
        SCOPED_TRACE(::testing::Message() << "raw tick " << tickRaw << ", from " << from
                                          << (side == Side::BUY ? " bid" : " ask"));
        NLevelOrderBook<kLevels> book{Price::fromRaw(tickRaw)};
        Update empty(BookUpdateType::SNAPSHOT);
        empty.bid(from, 0.0);
        book.applyBookUpdate(empty.event());

        Update d(BookUpdateType::DELTA);
        side == Side::BUY ? d.bid(-from, 1.0) : d.ask(-from, 1.0);
        book.applyBookUpdate(d.event());

        const auto best = side == Side::BUY ? book.bestBid() : book.bestAsk();
        ASSERT_TRUE(best.has_value());
        EXPECT_EQ(best->raw(), -from);
      }
    }
  }
}

// Only a quantity of exactly zero removes a level. One below zero is kept as it
// came, so past the end of the window it moves the window like any other.
TEST(NLevelOrderBookWindow, AQuantityBelowZeroMovesTheWindowLikeAnyOther)
{
  constexpr int64_t kLevels = 64;
  constexpr int64_t kMid = 1000;  // the window is [968, 1031]
  for (const int64_t tick : {int64_t{967}, int64_t{1032}})
  {
    for (const Side side : {Side::BUY, Side::SELL})
    {
      SCOPED_TRACE(::testing::Message() << "tick " << tick << (side == Side::BUY ? " bid" : " ask"));
      NLevelOrderBook<kLevels> book{Price::fromRaw(kTenthRaw)};
      Update snap(BookUpdateType::SNAPSHOT);
      snap.bid(kMid * kTenthRaw, 1.0).ask(kMid * kTenthRaw, 1.0);
      book.applyBookUpdate(snap.event());

      Update d(BookUpdateType::DELTA);
      side == Side::BUY ? d.bid(tick * kTenthRaw, -2.0) : d.ask(tick * kTenthRaw, -2.0);
      book.applyBookUpdate(d.event());

      EXPECT_EQ(slotsOf(book, side, kMid - 70, 140), (Slots{{tick, -2.0}, {kMid, 1.0}}));
    }
  }
}

// The window moves to where all the new levels of a delta fit beside what stays.
// A new level that has a slot already counts like one that has none.
TEST(NLevelOrderBookWindow, MovesToWhereEveryNewLevelOfADeltaFits)
{
  constexpr int64_t kLevels = 64;
  constexpr int64_t kMid = 1000;  // the window is [968, 1031]
  struct Case
  {
    Side held;
    int64_t bid;
    int64_t ask;
  };
  // One new level inside the window and one outside, 64 ticks from end to end.
  for (const Case& c : {Case{Side::SELL, 970, 1033}, Case{Side::BUY, 967, 1030},
                        Case{Side::BUY, 970, 1033}, Case{Side::SELL, 967, 1030}})
  {
    SCOPED_TRACE(::testing::Message() << (c.held == Side::BUY ? "held bid" : "held ask")
                                      << ", new bid " << c.bid << ", new ask " << c.ask);
    NLevelOrderBook<kLevels> book{Price::fromRaw(kTenthRaw)};
    Update snap(BookUpdateType::SNAPSHOT);
    Slots bids{{c.bid, 2.0}};
    Slots asks{{c.ask, 3.0}};
    if (c.held == Side::BUY)
    {
      snap.bid(kMid * kTenthRaw, 1.0);
      bids[kMid] = 1.0;
    }
    else
    {
      snap.ask(kMid * kTenthRaw, 1.0);
      asks[kMid] = 1.0;
    }
    book.applyBookUpdate(snap.event());

    Update d(BookUpdateType::DELTA);
    d.bid(c.bid * kTenthRaw, 2.0).ask(c.ask * kTenthRaw, 3.0);
    book.applyBookUpdate(d.event());

    EXPECT_EQ(slotsOf(book, Side::BUY, kMid - 100, 200), bids);
    EXPECT_EQ(slotsOf(book, Side::SELL, kMid - 100, 200), asks);
  }
}

// The market jumps by more than the window, and one delta says it all: the old
// levels go, the new ones come.
TEST(NLevelOrderBookWindow, FollowsAJumpThatReplacesTheWholeBookInOneDelta)
{
  constexpr int64_t kLevels = 64;
  constexpr int64_t kMid = 1000;
  for (const int64_t jump : {int64_t{100}, int64_t{-100}, int64_t{-2000}, int64_t{1000000}})
  {
    SCOPED_TRACE(::testing::Message() << "jump " << jump);
    NLevelOrderBook<kLevels> book{Price::fromRaw(kTenthRaw)};
    Update snap(BookUpdateType::SNAPSHOT);
    snap.bid(kMid * kTenthRaw, 1.0).ask((kMid + 1) * kTenthRaw, 1.0);
    book.applyBookUpdate(snap.event());

    const int64_t bid = kMid + jump;
    const int64_t ask = bid + 1;
    Update d(BookUpdateType::DELTA);
    d.bid(kMid * kTenthRaw, 0.0).ask((kMid + 1) * kTenthRaw, 0.0);
    d.bid(bid * kTenthRaw, 2.0).ask(ask * kTenthRaw, 3.0);
    book.applyBookUpdate(d.event());

    EXPECT_EQ(slotsOf(book, Side::BUY, bid - 70, 140), (Slots{{bid, 2.0}}));
    EXPECT_EQ(slotsOf(book, Side::SELL, ask - 70, 140), (Slots{{ask, 3.0}}));
    ASSERT_TRUE(book.bestBid().has_value());
    ASSERT_TRUE(book.bestAsk().has_value());
    EXPECT_EQ(book.bestBid()->raw(), bid * kTenthRaw);
    EXPECT_EQ(book.bestAsk()->raw(), ask * kTenthRaw);
  }
}

// Only what the delta removes lets go of the window. The other side, and the
// rest of the same side, still have to fit beside the new level.
TEST(NLevelOrderBookWindow, WhatADeltaLeavesInTheBookHoldsTheWindow)
{
  constexpr int64_t kLevels = 64;
  struct Case
  {
    const char* name;
    Slots goneBids;
    Slots goneAsks;
    Side side;  // of the new level
    int64_t tick;
    bool fits;
  };
  const Case cases[] = {
      {"no asks left, 64 ticks", {}, {{1029, 0}, {1031, 0}}, Side::BUY, 907, true},
      {"no asks left, 65 ticks", {}, {{1029, 0}, {1031, 0}}, Side::BUY, 906, false},
      {"no bids left, 64 ticks", {{968, 0}, {970, 0}}, {}, Side::SELL, 1092, true},
      {"no bids left, 65 ticks", {{968, 0}, {970, 0}}, {}, Side::SELL, 1093, false},
      {"far ask gone, 64 ticks", {}, {{1031, 0}}, Side::BUY, 966, true},
      {"far ask gone, 65 ticks", {}, {{1031, 0}}, Side::BUY, 965, false},
      {"far bid gone, 64 ticks", {{968, 0}}, {}, Side::SELL, 1033, true},
      {"far bid gone, 65 ticks", {{968, 0}}, {}, Side::SELL, 1034, false},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.name);
    NLevelOrderBook<kLevels> book{Price::fromRaw(kTenthRaw)};
    Slots bids{{968, 1.0}, {970, 1.0}};
    Slots asks{{1029, 1.0}, {1031, 1.0}};
    Update snap(BookUpdateType::SNAPSHOT);  // the window is [968, 1031]
    snap.bid(968 * kTenthRaw, 1.0).bid(970 * kTenthRaw, 1.0);
    snap.ask(1029 * kTenthRaw, 1.0).ask(1031 * kTenthRaw, 1.0);
    book.applyBookUpdate(snap.event());

    Update d(BookUpdateType::DELTA);
    c.side == Side::BUY ? d.bid(c.tick * kTenthRaw, 2.0) : d.ask(c.tick * kTenthRaw, 2.0);
    for (const auto& [tick, qty] : c.goneBids)
    {
      d.bid(tick * kTenthRaw, qty);
      bids.erase(tick);
    }
    for (const auto& [tick, qty] : c.goneAsks)
    {
      d.ask(tick * kTenthRaw, qty);
      asks.erase(tick);
    }
    if (c.fits)
    {
      (c.side == Side::BUY ? bids : asks)[c.tick] = 2.0;
    }
    book.applyBookUpdate(d.event());

    EXPECT_EQ(slotsOf(book, Side::BUY, 850, 300), bids);
    EXPECT_EQ(slotsOf(book, Side::SELL, 850, 300), asks);
    EXPECT_EQ(book.bestBid().has_value(), !bids.empty());
    EXPECT_EQ(book.bestAsk().has_value(), !asks.empty());
  }
}

// One delta can name a price twice. The last quantity counts, also when the same
// delta moves the window.
TEST(NLevelOrderBookWindow, TheLastQuantityOfAPriceCountsWhenTheWindowMoves)
{
  constexpr int64_t kLevels = 64;
  constexpr int64_t kMid = 1000;  // the window is [968, 1031]
  for (const int64_t far : {int64_t{950}, int64_t{1050}})
  {
    for (const Side side : {Side::BUY, Side::SELL})
    {
      for (const bool removedLast : {false, true})
      {
        SCOPED_TRACE(::testing::Message()
                     << (side == Side::BUY ? "bid" : "ask") << ", new level at " << far
                     << (removedLast ? ", quantity then removal" : ", removal then quantity"));
        NLevelOrderBook<kLevels> book{Price::fromRaw(kTenthRaw)};
        Update snap(BookUpdateType::SNAPSHOT);
        snap.bid(kMid * kTenthRaw, 1.0).ask(kMid * kTenthRaw, 1.0);
        book.applyBookUpdate(snap.event());

        Update d(BookUpdateType::DELTA);
        for (const double qty : {removedLast ? 5.0 : 0.0, removedLast ? 0.0 : 5.0})
        {
          side == Side::BUY ? d.bid(kMid * kTenthRaw, qty) : d.ask(kMid * kTenthRaw, qty);
        }
        side == Side::BUY ? d.bid(far * kTenthRaw, 2.0) : d.ask(far * kTenthRaw, 2.0);
        book.applyBookUpdate(d.event());

        const Side other = side == Side::BUY ? Side::SELL : Side::BUY;
        const Slots want = removedLast ? Slots{{far, 2.0}} : Slots{{far, 2.0}, {kMid, 5.0}};
        EXPECT_EQ(slotsOf(book, side, kMid - 100, 200), want);
        EXPECT_EQ(slotsOf(book, other, kMid - 100, 200), (Slots{{kMid, 1.0}}));
      }
    }
  }
}

// The new levels do not fit beside what stays: the window keeps its place, and
// the part of the delta that lands in it applies as always, removals included.
TEST(NLevelOrderBookWindow, StaysWhenTheNewLevelsDoNotFitBesideWhatStays)
{
  constexpr int64_t kLevels = 64;
  constexpr int64_t kFirst = 968;  // the window is [968, 1031]
  for (const int64_t far : {int64_t{900}, int64_t{1100}, int64_t{-1000000}, int64_t{1000000}})
  {
    for (const Side side : {Side::BUY, Side::SELL})
    {
      SCOPED_TRACE(::testing::Message() << (side == Side::BUY ? "bid" : "ask") << " at " << far);
      NLevelOrderBook<kLevels> book{Price::fromRaw(kTenthRaw)};
      Update snap(BookUpdateType::SNAPSHOT);
      snap.bid(998 * kTenthRaw, 1.0).bid(999 * kTenthRaw, 1.0).bid(1000 * kTenthRaw, 1.0);
      snap.ask(1001 * kTenthRaw, 1.0).ask(1002 * kTenthRaw, 1.0).ask(1003 * kTenthRaw, 1.0);
      book.applyBookUpdate(snap.event());

      Update d(BookUpdateType::DELTA);
      side == Side::BUY ? d.bid(far * kTenthRaw, 9.0) : d.ask(far * kTenthRaw, 9.0);
      d.bid(1000 * kTenthRaw, 0.0).bid(998 * kTenthRaw, 0.0).bid(kFirst * kTenthRaw, 2.0);
      d.ask(1001 * kTenthRaw, 0.0).ask(1003 * kTenthRaw, 0.0).ask(1031 * kTenthRaw, 3.0);
      book.applyBookUpdate(d.event());

      EXPECT_EQ(slotsOf(book, Side::BUY, 890, 220), (Slots{{kFirst, 2.0}, {999, 1.0}}));
      EXPECT_EQ(slotsOf(book, Side::SELL, 890, 220), (Slots{{1002, 1.0}, {1031, 3.0}}));
      EXPECT_TRUE(slotsOf(book, side, far, 1).empty());
      ASSERT_TRUE(book.bestBidIndex().has_value());
      ASSERT_TRUE(book.bestAskIndex().has_value());
      EXPECT_EQ(*book.bestBidIndex(), static_cast<size_t>(999 - kFirst));
      EXPECT_EQ(*book.bestAskIndex(), static_cast<size_t>(1002 - kFirst));
    }
  }
}

// A level that a delta adds and removes again is not in the book after it, so it
// must not keep the window from moving to the levels that are.
TEST(NLevelOrderBookWindow, ALevelAddedAndRemovedInOneDeltaDoesNotHoldTheWindow)
{
  NLevelOrderBook<64> book{Price::fromRaw(kTenthRaw)};  // the window is [0, 63]
  Update d(BookUpdateType::DELTA);
  d.bid(500 * kTenthRaw, 1.0).bid(500 * kTenthRaw, 0.0).bid(100 * kTenthRaw, 2.0);
  book.applyBookUpdate(d.event());
  EXPECT_EQ(slotsOf(book, Side::BUY, 0, 600), (Slots{{100, 2.0}}));
}

// A delta that empties the book and brings one far-off quote does not say where
// the market is. The window waits for the next levels, which are near the old
// ones, instead of moving to a quote that they do not fit beside.
TEST(NLevelOrderBookWindow, ALoneQuoteThatReplacesBothSidesDoesNotMoveTheWindow)
{
  constexpr int64_t kLevels = 64;
  constexpr int64_t kMid = 1000;  // the window is [968, 1031]
  for (const int64_t far : {int64_t{500}, int64_t{1500}})
  {
    for (const Side side : {Side::BUY, Side::SELL})
    {
      SCOPED_TRACE(::testing::Message() << (side == Side::BUY ? "bid" : "ask") << " at " << far);
      NLevelOrderBook<kLevels> book{Price::fromRaw(kTenthRaw)};
      Update snap(BookUpdateType::SNAPSHOT);
      snap.bid((kMid - 1) * kTenthRaw, 1.0).ask((kMid + 1) * kTenthRaw, 1.0);
      book.applyBookUpdate(snap.event());

      Update lone(BookUpdateType::DELTA);
      lone.bid((kMid - 1) * kTenthRaw, 0.0).ask((kMid + 1) * kTenthRaw, 0.0);
      side == Side::BUY ? lone.bid(far * kTenthRaw, 9.0) : lone.ask(far * kTenthRaw, 9.0);
      book.applyBookUpdate(lone.event());
      EXPECT_FALSE(book.bestBid().has_value());
      EXPECT_FALSE(book.bestAsk().has_value());

      Update market(BookUpdateType::DELTA);
      market.bid((kMid - 2) * kTenthRaw, 2.0).ask((kMid + 2) * kTenthRaw, 3.0);
      book.applyBookUpdate(market.event());
      EXPECT_EQ(slotsOf(book, Side::BUY, 400, 1200), (Slots{{kMid - 2, 2.0}}));
      EXPECT_EQ(slotsOf(book, Side::SELL, 400, 1200), (Slots{{kMid + 2, 3.0}}));
    }
  }
}

// The same delta with a quote near the market: it fits the window beside the levels
// it replaces, so it is the market, also when one side is not quoted again.
TEST(NLevelOrderBookWindow, ANearQuoteThatReplacesTheBookIsKept)
{
  constexpr int64_t kLevels = 64;
  // Levels before the delta, the one it brings, and whether that one stays. The
  // window starts 32 slots below the middle of the first two.
  struct Case
  {
    std::optional<int64_t> bid, ask;
    Side side;
    int64_t tick;
    bool kept;
  };
  const Case cases[] = {
      {1000, 1001, Side::SELL, 1040, true},
      {1000, 1001, Side::SELL, 1063, true},   // 1000..1063 is the whole window
      {1000, 1001, Side::SELL, 1064, false},  // one more
      {1000, 1001, Side::BUY, 960, true},
      {1000, 1001, Side::BUY, 938, true},
      {1000, 1001, Side::BUY, 937, false},
      {1000, std::nullopt, Side::SELL, 1063, true},
      {1000, std::nullopt, Side::SELL, 1064, false},
      {std::nullopt, 1000, Side::BUY, 937, true},
      {std::nullopt, 1000, Side::BUY, 936, false},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(::testing::Message() << (c.bid ? "bid " : "") << (c.ask ? "ask " : "") << "then "
                                      << (c.side == Side::BUY ? "bid " : "ask ") << c.tick);
    NLevelOrderBook<kLevels> book{Price::fromRaw(kTenthRaw)};
    Update snap(BookUpdateType::SNAPSHOT);
    Update d(BookUpdateType::DELTA);
    if (c.bid)
    {
      snap.bid(*c.bid * kTenthRaw, 1.0);
      d.bid(*c.bid * kTenthRaw, 0.0);
    }
    if (c.ask)
    {
      snap.ask(*c.ask * kTenthRaw, 1.0);
      d.ask(*c.ask * kTenthRaw, 0.0);
    }
    c.side == Side::BUY ? d.bid(c.tick * kTenthRaw, 2.0) : d.ask(c.tick * kTenthRaw, 2.0);
    book.applyBookUpdate(snap.event());
    book.applyBookUpdate(d.event());

    const Side other = c.side == Side::BUY ? Side::SELL : Side::BUY;
    EXPECT_EQ(slotsOf(book, c.side, 800, 400), (c.kept ? Slots{{c.tick, 2.0}} : Slots{}));
    EXPECT_EQ(slotsOf(book, other, 800, 400), Slots{});
  }
}

// A book of one side that jumps in one delta is quoted again on all it had.
TEST(NLevelOrderBookWindow, AOneSidedBookFollowsAJumpInOneDelta)
{
  constexpr int64_t kLevels = 64;
  for (const Side side : {Side::BUY, Side::SELL})
  {
    SCOPED_TRACE(side == Side::BUY ? "bid" : "ask");
    NLevelOrderBook<kLevels> book{Price::fromRaw(kTenthRaw)};
    Update snap(BookUpdateType::SNAPSHOT);
    side == Side::BUY ? snap.bid(1000 * kTenthRaw, 1.0) : snap.ask(1000 * kTenthRaw, 1.0);
    book.applyBookUpdate(snap.event());

    Update d(BookUpdateType::DELTA);
    side == Side::BUY ? d.bid(1000 * kTenthRaw, 0.0).bid(1500 * kTenthRaw, 2.0)
                      : d.ask(1000 * kTenthRaw, 0.0).ask(1500 * kTenthRaw, 2.0);
    book.applyBookUpdate(d.event());
    EXPECT_EQ(slotsOf(book, side, 900, 700), (Slots{{1500, 2.0}}));
  }
}

// Tick numbers past 2^62, where the sum of two of them leaves int64: the middle
// of the window has to be right there too, for a snapshot and for a delta.
TEST(NLevelOrderBookWindow, FollowsPricesOfMoreThanHalfTheRangeInTicks)
{
  constexpr int64_t kStart = std::numeric_limits<int64_t>::max() - 100000;
  NLevelOrderBook<64> book{Price::fromRaw(1)};
  Update snap(BookUpdateType::SNAPSHOT);
  snap.bid(kStart, 1.0).ask(kStart + 2, 1.0);
  book.applyBookUpdate(snap.event());
  ASSERT_TRUE(book.bestBid().has_value());
  ASSERT_TRUE(book.bestAsk().has_value());
  EXPECT_EQ(book.bestBid()->raw(), kStart);
  EXPECT_EQ(book.bestAsk()->raw(), kStart + 2);

  for (int64_t step = 1; step <= 50; ++step)
  {
    SCOPED_TRACE(step);
    const int64_t bid = kStart + step * 20;
    Update d(BookUpdateType::DELTA);
    d.bid(bid - 20, 0.0).ask(bid - 18, 0.0).bid(bid, 1.0).ask(bid + 2, 1.0);
    book.applyBookUpdate(d.event());
    ASSERT_TRUE(book.bestBid().has_value());
    ASSERT_TRUE(book.bestAsk().has_value());
    EXPECT_EQ(book.bestBid()->raw(), bid);
    EXPECT_EQ(book.bestAsk()->raw(), bid + 2);
  }
}
