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

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <memory_resource>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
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

  Update& level(Side side, int64_t priceRaw, double qty)
  {
    return side == Side::BUY ? bid(priceRaw, qty) : ask(priceRaw, qty);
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

using Ladder = std::vector<std::pair<int64_t, double>>;  // tick and quantity, best first

template <size_t Levels>
Ladder ladderOf(const NLevelOrderBook<Levels>& book, Side side, size_t count = 100000)
{
  Ladder out;
  for (const auto& [price, qty] : side == Side::BUY ? book.getBidLevels(count)
                                                    : book.getAskLevels(count))
  {
    out.push_back({price.raw() / book.tickSize().raw(), qty.toDouble()});
  }
  return out;
}

template <size_t Levels>
std::optional<int64_t> bestTick(const NLevelOrderBook<Levels>& book, Side side)
{
  const auto best = side == Side::BUY ? book.bestBid() : book.bestAsk();
  return best ? std::optional<int64_t>(best->raw() / book.tickSize().raw()) : std::nullopt;
}

template <size_t Levels>
double quantityAt(const NLevelOrderBook<Levels>& book, Side side, int64_t tick)
{
  const Price price = Price::fromRaw(tick * book.tickSize().raw());
  return (side == Side::BUY ? book.bidAtPrice(price) : book.askAtPrice(price)).toDouble();
}

constexpr Side kSides[] = {Side::BUY, Side::SELL};

Side otherSide(Side side)
{
  return side == Side::BUY ? Side::SELL : Side::BUY;
}

// Away from the market: down for bids, up for asks.
int64_t behind(Side side)
{
  return side == Side::BUY ? -1 : 1;
}

const char* nameOf(Side side)
{
  return side == Side::BUY ? "bid" : "ask";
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

// A level far behind the market is part of the book like any other, and leaves
// the levels at the touch where they are.
TEST(NLevelOrderBookWindow, KeepsALevelFarBehindTheMarket)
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
  EXPECT_EQ(book.bidAtPrice(Price::fromRaw(1 * kTenthRaw)).toDouble(), 5.0);
  EXPECT_EQ(ladderOf(book, Side::BUY), (Ladder{{600000, 1.0}, {1, 5.0}}));
}

// Removing a price that the book does not hold changes nothing.
TEST(NLevelOrderBookWindow, RemovingAFarPriceThatIsNotHeldChangesNothing)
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
  EXPECT_EQ(ladderOf(book, Side::BUY), (Ladder{{600000, 1.0}}));
  EXPECT_EQ(ladderOf(book, Side::SELL), (Ladder{{600002, 1.0}}));

  // With far levels right beside the price that is not held.
  for (const Side side : kSides)
  {
    SCOPED_TRACE(nameOf(side));
    const int64_t back = behind(side);
    const int64_t best = side == Side::BUY ? 600000 : 600002;
    const int64_t gone = best + back * 100000;
    Update add(BookUpdateType::DELTA);
    add.level(side, (gone - back) * kTenthRaw, 2.0).level(side, (gone + back) * kTenthRaw, 3.0);
    book.applyBookUpdate(add.event());
    Update removal(BookUpdateType::DELTA);
    removal.level(side, gone * kTenthRaw, 0.0);
    removal.level(side, (gone + 2 * back) * kTenthRaw, 0.0);
    book.applyBookUpdate(removal.event());
    EXPECT_EQ(ladderOf(book, side), (Ladder{{best, 1.0}, {gone - back, 2.0}, {gone + back, 3.0}}));
  }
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
// the Python binding reads the book's. They used to disagree by 20%.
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
// one, at both ends of a book as wide as the window and one tick past them too.
TEST(NLevelOrderBookWindow, StoresTheTicksAtBothEndsOfTheWindowAndPastThem)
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

      const Slots wider{{first - 1, 9.0}, {first, 1.0}, {last, 1.0}, {last + 1, 9.0}};
      EXPECT_EQ(slotsOf(book, Side::BUY, first - 2, kLevels + 4), wider);
      EXPECT_EQ(slotsOf(book, Side::SELL, first - 2, kLevels + 4), wider);

      Update inside(BookUpdateType::DELTA);
      inside.bid(first * tickRaw + tickRaw - 1, 2.0).bid(last * tickRaw + tickRaw - 1, 3.0);
      inside.ask((first - 1) * tickRaw + 1, 4.0).ask((last - 1) * tickRaw + 1, 5.0);
      book.applyBookUpdate(inside.event());

      EXPECT_EQ(slotsOf(book, Side::BUY, first - 2, kLevels + 4),
                (Slots{{first - 1, 9.0}, {first, 2.0}, {last, 3.0}, {last + 1, 9.0}}));
      EXPECT_EQ(slotsOf(book, Side::SELL, first - 2, kLevels + 4),
                (Slots{{first - 1, 9.0}, {first, 4.0}, {last, 5.0}, {last + 1, 9.0}}));
    }
  }
}

// A level half a window away from the other side, on either end of what one window
// around both would hold and one tick past it.
TEST(NLevelOrderBookWindow, KeepsALevelHalfAWindowAwayFromTheOtherSide)
{
  constexpr int64_t kLevels = 64;
  constexpr int64_t kTick = kTenthRaw;

  struct Case
  {
    Side side;
    int64_t offsetRaw;  // from the price of the level in the middle
    int64_t tick;       // the tick it belongs to, from the same level
  };
  const std::vector<Case> cases = {
      {Side::BUY, -32 * kTick, -32},
      {Side::BUY, -32 * kTick - 1, -33},
      {Side::BUY, 31 * kTick, 31},
      {Side::BUY, 32 * kTick - 1, 31},
      {Side::BUY, 32 * kTick, 32},
      {Side::SELL, -32 * kTick, -32},
      {Side::SELL, -33 * kTick + 1, -32},
      {Side::SELL, -33 * kTick, -33},
      {Side::SELL, 31 * kTick, 31},
      {Side::SELL, 31 * kTick + 1, 32},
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

      Update d(BookUpdateType::DELTA);
      bid ? d.bid(middle * kTick + c.offsetRaw, 2.0) : d.ask(middle * kTick + c.offsetRaw, 2.0);
      book.applyBookUpdate(d.event());

      EXPECT_EQ(slotsOf(book, c.side, middle - 70, 140), (Slots{{middle + c.tick, 2.0}}));
      EXPECT_EQ(slotsOf(book, bid ? Side::SELL : Side::BUY, middle - 70, 140),
                (Slots{{middle, 1.0}}));
      ASSERT_TRUE(book.bestBidIndex().has_value());
      ASSERT_TRUE(book.bestAskIndex().has_value());
      EXPECT_LT(*book.bestBidIndex(), size_t{kLevels});
      EXPECT_LT(*book.bestAskIndex(), size_t{kLevels});
    }
  }
}

// A snapshot and clear() forget every level, however the deltas before them have
// widened, narrowed, moved or emptied the book.
TEST(NLevelOrderBookWindow, SnapshotAndClearLeaveNothingOfTheEarlierBook)
{
  constexpr int64_t kLevels = 64;
  constexpr int64_t kMid = 1000;

  struct Step
  {
    int64_t tick;
    double qty;
  };
  const std::vector<std::vector<std::vector<Step>>> histories = {
      {{{968, 1.0}, {1031, 1.0}}},                              // widened to a whole window
      {{{968, 1.0}, {1031, 1.0}}, {{968, 0.0}, {1031, 0.0}}},   // and back
      {{{970, 1.0}, {980, 1.0}, {1020, 1.0}}, {{970, 0.0}}},    // the lowest one removed
      {{{980, 1.0}, {1020, 1.0}, {1030, 1.0}}, {{1030, 0.0}}},  // the highest one removed
      {{{1000, 0.0}}},                                          // emptied
      {{{1000, 0.0}}, {{968, 1.0}}},                            // and filled lower
      {{{1000, 0.0}}, {{1031, 1.0}}},                           // and higher
      {{{1000, 0.0}, {1010, 1.0}, {1010, 0.0}, {990, 1.0}}},    // within one update
      {{{1032, 1.0}}, {{1000, 0.0}}},                           // moved up
      {{{967, 1.0}}, {{1000, 0.0}}, {{985, 1.0}}},              // moved down
      {{{1000, 0.0}}, {{5000, 1.0}}, {{5031, 1.0}}},            // and far away
      {{{100, 1.0}, {5000, 1.0}}},                              // far levels on both ends
      {{{100, 1.0}, {5000, 1.0}}, {{1000, 0.0}}},               // and nothing between them
      {{{5000, 1.0}}, {{100, 1.0}}, {{5000, 0.0}}},             // there and back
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

      Slots left;
      if (useClear)
      {
        book.clear();
      }
      else
      {
        Update other(BookUpdateType::SNAPSHOT);
        other.bid(1500 * kTenthRaw, 7.0).ask(1500 * kTenthRaw, 7.0);
        book.applyBookUpdate(other.event());
        left[1500] = 7.0;
      }
      for (const Side side : kSides)
      {
        EXPECT_EQ(slotsOf(book, side, 0, 6000), left) << nameOf(side);
        EXPECT_EQ(ladderOf(book, side), Ladder(left.begin(), left.end())) << nameOf(side);
        EXPECT_EQ(bestTick(book, side).has_value(), !useClear) << nameOf(side);
      }
    }
  }
}

// The difference between prices at the two ends of the range does not fit an
// int64_t, and a book that was at one end has to show a price at the other.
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
// came, near the market and far from it.
TEST(NLevelOrderBookWindow, AQuantityBelowZeroIsALevelLikeAnyOther)
{
  constexpr int64_t kLevels = 64;
  constexpr int64_t kMid = 1000;
  for (const int64_t tick : {int64_t{967}, int64_t{1032}, int64_t{10}, int64_t{5000}})
  {
    for (const Side side : kSides)
    {
      SCOPED_TRACE(::testing::Message() << "tick " << tick << " " << nameOf(side));
      NLevelOrderBook<kLevels> book{Price::fromRaw(kTenthRaw)};
      Update snap(BookUpdateType::SNAPSHOT);
      snap.bid(kMid * kTenthRaw, 1.0).ask(kMid * kTenthRaw, 1.0);
      book.applyBookUpdate(snap.event());

      Update d(BookUpdateType::DELTA);
      d.level(side, tick * kTenthRaw, -2.0);
      book.applyBookUpdate(d.event());

      EXPECT_EQ(slotsOf(book, side, 0, 6000), (Slots{{tick, -2.0}, {kMid, 1.0}}));
      const bool best = (tick - kMid) * behind(side) < 0;
      EXPECT_EQ(ladderOf(book, side),
                best ? (Ladder{{tick, -2.0}, {kMid, 1.0}}) : (Ladder{{kMid, 1.0}, {tick, -2.0}}));
    }
  }
}

// One delta brings a level on each side of what the book holds, and all of them
// are as wide as the window from end to end.
TEST(NLevelOrderBookWindow, KeepsNewLevelsOnBothEndsOfTheBook)
{
  constexpr int64_t kLevels = 64;
  constexpr int64_t kMid = 1000;
  struct Case
  {
    Side held;
    int64_t bid;
    int64_t ask;
  };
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

// A new level stays beside what the delta leaves in the book, whether or not all
// of it is within one window.
TEST(NLevelOrderBookWindow, KeepsANewLevelBesideWhatADeltaLeavesInTheBook)
{
  constexpr int64_t kLevels = 64;
  struct Case
  {
    const char* name;
    Slots goneBids;
    Slots goneAsks;
    Side side;  // of the new level
    int64_t tick;
  };
  const Case cases[] = {
      {"no asks left, 64 ticks", {}, {{1029, 0}, {1031, 0}}, Side::BUY, 907},
      {"no asks left, 65 ticks", {}, {{1029, 0}, {1031, 0}}, Side::BUY, 906},
      {"no bids left, 64 ticks", {{968, 0}, {970, 0}}, {}, Side::SELL, 1092},
      {"no bids left, 65 ticks", {{968, 0}, {970, 0}}, {}, Side::SELL, 1093},
      {"far ask gone, 64 ticks", {}, {{1031, 0}}, Side::BUY, 966},
      {"far ask gone, 65 ticks", {}, {{1031, 0}}, Side::BUY, 965},
      {"far bid gone, 64 ticks", {{968, 0}}, {}, Side::SELL, 1033},
      {"far bid gone, 65 ticks", {{968, 0}}, {}, Side::SELL, 1034},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.name);
    NLevelOrderBook<kLevels> book{Price::fromRaw(kTenthRaw)};
    Slots bids{{968, 1.0}, {970, 1.0}};
    Slots asks{{1029, 1.0}, {1031, 1.0}};
    Update snap(BookUpdateType::SNAPSHOT);
    snap.bid(968 * kTenthRaw, 1.0).bid(970 * kTenthRaw, 1.0);
    snap.ask(1029 * kTenthRaw, 1.0).ask(1031 * kTenthRaw, 1.0);
    book.applyBookUpdate(snap.event());

    Update d(BookUpdateType::DELTA);
    d.level(c.side, c.tick * kTenthRaw, 2.0);
    (c.side == Side::BUY ? bids : asks)[c.tick] = 2.0;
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
  constexpr int64_t kMid = 1000;
  for (const int64_t far : {int64_t{950}, int64_t{1050}, int64_t{100}, int64_t{5000}})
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
        EXPECT_EQ(slotsOf(book, side, 0, 6000), want);
        EXPECT_EQ(slotsOf(book, other, 0, 6000), (Slots{{kMid, 1.0}}));
      }
    }
  }
}

// A delta brings one level far from the others: it is held like them, and the rest
// of the delta applies as always, removals included.
TEST(NLevelOrderBookWindow, KeepsAFarLevelAndAppliesTheRestOfItsDelta)
{
  constexpr int64_t kLevels = 64;
  constexpr int64_t kFirst = 968;
  for (const int64_t far : {int64_t{900}, int64_t{1100}, int64_t{-1000000}, int64_t{1000000}})
  {
    for (const Side side : kSides)
    {
      SCOPED_TRACE(::testing::Message() << nameOf(side) << " at " << far);
      NLevelOrderBook<kLevels> book{Price::fromRaw(kTenthRaw)};
      Update snap(BookUpdateType::SNAPSHOT);
      snap.bid(998 * kTenthRaw, 1.0).bid(999 * kTenthRaw, 1.0).bid(1000 * kTenthRaw, 1.0);
      snap.ask(1001 * kTenthRaw, 1.0).ask(1002 * kTenthRaw, 1.0).ask(1003 * kTenthRaw, 1.0);
      book.applyBookUpdate(snap.event());

      Update d(BookUpdateType::DELTA);
      d.level(side, far * kTenthRaw, 9.0);
      d.bid(1000 * kTenthRaw, 0.0).bid(998 * kTenthRaw, 0.0).bid(kFirst * kTenthRaw, 2.0);
      d.ask(1001 * kTenthRaw, 0.0).ask(1003 * kTenthRaw, 0.0).ask(1031 * kTenthRaw, 3.0);
      book.applyBookUpdate(d.event());

      Ladder bids{{999, 1.0}, {kFirst, 2.0}};
      Ladder asks{{1002, 1.0}, {1031, 3.0}};
      Ladder& changed = side == Side::BUY ? bids : asks;
      const bool best = (far - 1000) * behind(side) < 0;
      changed.insert(best ? changed.begin() : changed.end(), {far, 9.0});
      EXPECT_EQ(ladderOf(book, Side::BUY), bids);
      EXPECT_EQ(ladderOf(book, Side::SELL), asks);
      EXPECT_EQ(quantityAt(book, side, far), 9.0);
      EXPECT_EQ(bestTick(book, Side::BUY), bids[0].first);
      EXPECT_EQ(bestTick(book, Side::SELL), asks[0].first);
      ASSERT_TRUE(book.bestBidIndex().has_value());
      ASSERT_TRUE(book.bestAskIndex().has_value());
      EXPECT_LT(*book.bestBidIndex(), size_t{kLevels});
      EXPECT_LT(*book.bestAskIndex(), size_t{kLevels});
    }
  }
}

// A level that a delta adds and removes again is not in the book after it, and
// does not stand in the way of the levels that are.
TEST(NLevelOrderBookWindow, ALevelAddedAndRemovedInOneDeltaLeavesNoTrace)
{
  NLevelOrderBook<64> book{Price::fromRaw(kTenthRaw)};
  Update d(BookUpdateType::DELTA);
  d.bid(500 * kTenthRaw, 1.0).bid(500 * kTenthRaw, 0.0).bid(100 * kTenthRaw, 2.0);
  book.applyBookUpdate(d.event());
  EXPECT_EQ(slotsOf(book, Side::BUY, 0, 600), (Slots{{100, 2.0}}));
  EXPECT_EQ(ladderOf(book, Side::BUY), (Ladder{{100, 2.0}}));
}

// A delta that empties the book and brings one far-off quote leaves that quote as
// the best of its side. The levels that come next are held beside it.
TEST(NLevelOrderBookWindow, ALoneQuoteThatReplacesBothSidesIsTheBestOfItsSide)
{
  constexpr int64_t kLevels = 64;
  constexpr int64_t kMid = 1000;
  for (const int64_t far : {int64_t{500}, int64_t{1500}})
  {
    for (const Side side : kSides)
    {
      SCOPED_TRACE(::testing::Message() << nameOf(side) << " at " << far);
      NLevelOrderBook<kLevels> book{Price::fromRaw(kTenthRaw)};
      Update snap(BookUpdateType::SNAPSHOT);
      snap.bid((kMid - 1) * kTenthRaw, 1.0).ask((kMid + 1) * kTenthRaw, 1.0);
      book.applyBookUpdate(snap.event());

      Update lone(BookUpdateType::DELTA);
      lone.bid((kMid - 1) * kTenthRaw, 0.0).ask((kMid + 1) * kTenthRaw, 0.0);
      lone.level(side, far * kTenthRaw, 9.0);
      book.applyBookUpdate(lone.event());
      EXPECT_EQ(ladderOf(book, side), (Ladder{{far, 9.0}}));
      EXPECT_EQ(bestTick(book, side), far);
      EXPECT_EQ(ladderOf(book, otherSide(side)), Ladder{});
      EXPECT_EQ(bestTick(book, otherSide(side)), std::nullopt);

      Update market(BookUpdateType::DELTA);
      market.bid((kMid - 2) * kTenthRaw, 2.0).ask((kMid + 2) * kTenthRaw, 3.0);
      book.applyBookUpdate(market.event());
      Slots bids{{kMid - 2, 2.0}};
      Slots asks{{kMid + 2, 3.0}};
      (side == Side::BUY ? bids : asks)[far] = 9.0;
      EXPECT_EQ(slotsOf(book, Side::BUY, 400, 1200), bids);
      EXPECT_EQ(slotsOf(book, Side::SELL, 400, 1200), asks);
      EXPECT_EQ(bestTick(book, Side::BUY), bids.rbegin()->first);
      EXPECT_EQ(bestTick(book, Side::SELL), asks.begin()->first);
    }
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

// Tick numbers past 2^62, where the sum of two of them leaves int64: the window
// has to follow the market there too, after a snapshot and after a delta.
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

// ---------------------------------------------------------------------------
// Books wider than the window
// ---------------------------------------------------------------------------

// The touch is what a reader needs first, whatever the order of the levels in
// the snapshot and whichever sides it has.
TEST(NLevelOrderBookWindow, ASnapshotWiderThanTheWindowShowsTheTouch)
{
  constexpr int64_t kStep = 10;
  constexpr int64_t kCount = 40;  // 400 ticks a side
  for (const bool bestFirst : {true, false})
  {
    for (const auto& [withBids, withAsks] :
         {std::pair{true, true}, std::pair{true, false}, std::pair{false, true}})
    {
      SCOPED_TRACE(::testing::Message() << (bestFirst ? "best first" : "best last")
                                        << (withBids ? ", bids" : "") << (withAsks ? ", asks" : ""));
      NLevelOrderBook<64> book{Price::fromRaw(kTenthRaw)};
      Ladder want[2];
      Update snap(BookUpdateType::SNAPSHOT);
      for (const Side side : kSides)
      {
        if (!(side == Side::BUY ? withBids : withAsks))
        {
          continue;
        }
        const int64_t touch = side == Side::BUY ? 5000 : 5001;
        Ladder& ladder = want[side == Side::SELL];
        for (int64_t i = 0; i < kCount; ++i)
        {
          ladder.push_back({touch + behind(side) * kStep * i, 1.0 + static_cast<double>(i)});
        }
        Ladder sent = ladder;
        if (!bestFirst)
        {
          std::reverse(sent.begin(), sent.end());
        }
        for (const auto& [tick, qty] : sent)
        {
          snap.level(side, tick * kTenthRaw, qty);
        }
      }
      book.applyBookUpdate(snap.event());

      EXPECT_EQ(bestTick(book, Side::BUY), withBids ? std::optional<int64_t>(5000) : std::nullopt);
      EXPECT_EQ(bestTick(book, Side::SELL), withAsks ? std::optional<int64_t>(5001) : std::nullopt);
      EXPECT_EQ(ladderOf(book, Side::BUY), want[0]);
      EXPECT_EQ(ladderOf(book, Side::SELL), want[1]);
    }
  }
}

// A feed three windows deep walks four windows away and comes back, tick by tick.
// Nobody removes the levels behind the market, so they are all still there.
TEST(NLevelOrderBookWindow, FollowsASlowWalkAndKeepsTheDepthItLeavesBehind)
{
  constexpr int64_t kLevels = 64;
  constexpr int64_t kDepth = 3 * kLevels;
  constexpr int64_t kStart = 10000;
  const auto qty = [](int64_t tick)
  { return 1.0 + static_cast<double>(tick % 7); };

  // `side` is the one the market walks away from its own depth on.
  for (const Side side : kSides)
  {
    SCOPED_TRACE(nameOf(side));
    const Side other = otherSide(side);
    const int64_t back = behind(side);
    NLevelOrderBook<kLevels> book{Price::fromRaw(kTenthRaw)};
    Update snap(BookUpdateType::SNAPSHOT);
    for (int64_t i = 0; i < kDepth; ++i)
    {
      snap.level(side, (kStart + back * i) * kTenthRaw, qty(kStart + back * i));
      snap.level(other, (kStart - back * (1 + i)) * kTenthRaw, qty(kStart - back * (1 + i)));
    }
    book.applyBookUpdate(snap.event());

    const auto check = [&](int64_t walked)
    {
      SCOPED_TRACE(::testing::Message() << walked << " ticks away");
      const int64_t touch = kStart - back * walked;
      ASSERT_EQ(bestTick(book, side), touch);
      ASSERT_EQ(bestTick(book, other), touch - back);
      for (const int64_t distance : {kLevels / 2, kLevels - 1, kLevels, kLevels + 1, kDepth - 1})
      {
        ASSERT_EQ(quantityAt(book, side, touch + back * distance), qty(touch + back * distance));
      }
      ASSERT_EQ(quantityAt(book, side, kStart + back * (kDepth - 1)),
                qty(kStart + back * (kDepth - 1)));
      ASSERT_EQ(quantityAt(book, side, kStart + back * kDepth), 0.0);
      ASSERT_EQ(ladderOf(book, side).size(), static_cast<size_t>(kDepth + walked));
    };

    constexpr int64_t kWalk = 4 * kLevels;
    for (int64_t walked = 1; walked <= kWalk; ++walked)
    {
      const int64_t touch = kStart - back * walked;
      Update d(BookUpdateType::DELTA);
      d.level(other, touch * kTenthRaw, 0.0).level(side, touch * kTenthRaw, qty(touch));
      d.level(other, (touch - back * kDepth) * kTenthRaw, qty(touch - back * kDepth));
      book.applyBookUpdate(d.event());
      ASSERT_NO_FATAL_FAILURE(check(walked));
    }
    for (int64_t walked = kWalk - 1; walked >= 0; --walked)
    {
      const int64_t touch = kStart - back * walked;
      Update d(BookUpdateType::DELTA);
      d.level(side, (touch - back) * kTenthRaw, 0.0);
      d.level(other, (touch - back) * kTenthRaw, qty(touch - back));
      book.applyBookUpdate(d.event());
      ASSERT_NO_FATAL_FAILURE(check(walked));
    }
  }
}

// The market jumps past the window, trades there, and comes back to the levels
// that nobody has removed.
TEST(NLevelOrderBookWindow, FollowsAJumpAndTheWayBack)
{
  for (const Side side : kSides)
  {
    for (const int64_t jump : {int64_t{65}, int64_t{500}, int64_t{1000000}})
    {
      SCOPED_TRACE(::testing::Message() << nameOf(side) << "s stay, jump " << jump);
      const Side other = otherSide(side);
      const int64_t back = behind(side);
      NLevelOrderBook<64> book{Price::fromRaw(kTenthRaw)};
      Update snap(BookUpdateType::SNAPSHOT);
      snap.level(side, 1000 * kTenthRaw, 1.0).level(side, (1000 + back) * kTenthRaw, 2.0);
      snap.level(other, (1000 - back) * kTenthRaw, 3.0);
      book.applyBookUpdate(snap.event());

      const int64_t there = 1000 - back * jump;
      Update away(BookUpdateType::DELTA);
      away.level(other, (1000 - back) * kTenthRaw, 0.0);
      away.level(side, there * kTenthRaw, 4.0).level(other, (there - back) * kTenthRaw, 5.0);
      book.applyBookUpdate(away.event());
      EXPECT_EQ(ladderOf(book, side), (Ladder{{there, 4.0}, {1000, 1.0}, {1000 + back, 2.0}}));
      EXPECT_EQ(ladderOf(book, other), (Ladder{{there - back, 5.0}}));

      Update home(BookUpdateType::DELTA);
      home.level(side, there * kTenthRaw, 0.0).level(side, 1000 * kTenthRaw, 6.0);
      home.level(other, (1000 - back) * kTenthRaw, 7.0);
      book.applyBookUpdate(home.event());
      EXPECT_EQ(ladderOf(book, side), (Ladder{{1000, 6.0}, {1000 + back, 2.0}}));
      EXPECT_EQ(ladderOf(book, other), (Ladder{{1000 - back, 7.0}, {there - back, 5.0}}));
      EXPECT_EQ(bestTick(book, side), 1000);
      EXPECT_EQ(bestTick(book, other), 1000 - back);
    }
  }
}

// A quote far better than the rest of its side is the touch as long as it stands.
// The levels behind it can change meanwhile, and are the book again after it.
TEST(NLevelOrderBookWindow, AFarBetterQuoteIsTheTouchUntilItIsRemoved)
{
  for (const Side side : kSides)
  {
    for (const int64_t distance : {int64_t{40}, int64_t{63}, int64_t{64}, int64_t{65}, int64_t{128},
                                   int64_t{1000000}})
    {
      SCOPED_TRACE(::testing::Message() << nameOf(side) << ", better by " << distance);
      const int64_t back = behind(side);
      const auto level = [&](int64_t i)
      { return 1000 + back * i; };
      NLevelOrderBook<64> book{Price::fromRaw(kTenthRaw)};
      Update snap(BookUpdateType::SNAPSHOT);
      for (int64_t i = 0; i < 4; ++i)
      {
        snap.level(side, level(i) * kTenthRaw, 1.0 + static_cast<double>(i));
      }
      book.applyBookUpdate(snap.event());

      const int64_t far = 1000 - back * distance;
      Update better(BookUpdateType::DELTA);
      better.level(side, far * kTenthRaw, 9.0);
      book.applyBookUpdate(better.event());
      EXPECT_EQ(bestTick(book, side), far);
      EXPECT_EQ(ladderOf(book, side),
                (Ladder{{far, 9.0}, {level(0), 1.0}, {level(1), 2.0}, {level(2), 3.0}, {level(3), 4.0}}));

      Update meanwhile(BookUpdateType::DELTA);
      meanwhile.level(side, level(0) * kTenthRaw, 0.0).level(side, level(2) * kTenthRaw, 5.0);
      book.applyBookUpdate(meanwhile.event());
      EXPECT_EQ(bestTick(book, side), far);

      Update gone(BookUpdateType::DELTA);
      gone.level(side, far * kTenthRaw, 0.0);
      book.applyBookUpdate(gone.event());
      EXPECT_EQ(bestTick(book, side), level(1));
      EXPECT_EQ(ladderOf(book, side), (Ladder{{level(1), 2.0}, {level(2), 5.0}, {level(3), 4.0}}));
      EXPECT_EQ(quantityAt(book, side, far), 0.0);
    }
  }
}

// The spread can be wider than the window, and a crossed book as deep.
TEST(NLevelOrderBookWindow, ASpreadWiderThanTheWindow)
{
  for (const int64_t gap : {int64_t{63}, int64_t{64}, int64_t{65}, int64_t{1001}, int64_t{1000000},
                            int64_t{-63}, int64_t{-64}, int64_t{-65}, int64_t{-1001}})
  {
    for (const bool snapshot : {true, false})
    {
      SCOPED_TRACE(::testing::Message() << "gap " << gap << (snapshot ? ", snapshot" : ", deltas"));
      NLevelOrderBook<64> book{Price::fromRaw(kTenthRaw)};
      const auto type = snapshot ? BookUpdateType::SNAPSHOT : BookUpdateType::DELTA;
      const int64_t bid = 5000;
      const int64_t ask = bid + gap;
      Update levels(type);
      levels.bid(bid * kTenthRaw, 1.0).bid((bid - 1) * kTenthRaw, 2.0);
      levels.ask(ask * kTenthRaw, 3.0).ask((ask + 1) * kTenthRaw, 4.0);
      book.applyBookUpdate(levels.event());

      EXPECT_EQ(ladderOf(book, Side::BUY), (Ladder{{bid, 1.0}, {bid - 1, 2.0}}));
      EXPECT_EQ(ladderOf(book, Side::SELL), (Ladder{{ask, 3.0}, {ask + 1, 4.0}}));
      EXPECT_EQ(book.isCrossed(), gap < 0);
      EXPECT_EQ(book.spread().value_or(Price{}).raw(), gap * kTenthRaw);
      EXPECT_EQ(book.mid().value_or(Price{}).raw(), (bid + ask) * kTenthRaw / 2);
    }
  }
}

// 100 levels three ticks apart, of which a window of 64 ticks holds a fifth.
TEST(NLevelOrderBookWindow, ReadsAndConsumesPastTheWindow)
{
  constexpr int64_t kCount = 100;
  for (const Side side : kSides)
  {
    SCOPED_TRACE(nameOf(side));
    const auto tick = [&](int64_t i)
    { return 5000 + behind(side) * 3 * i; };
    NLevelOrderBook<64> book{Price::fromRaw(kTenthRaw)};
    Ladder all;
    Update snap(BookUpdateType::SNAPSHOT);
    for (int64_t i = 0; i < kCount; ++i)
    {
      all.push_back({tick(i), static_cast<double>(i + 1)});
      snap.level(side, tick(i) * kTenthRaw, static_cast<double>(i + 1));
    }
    book.applyBookUpdate(snap.event());

    EXPECT_EQ(slotsOf(book, side, 4600, 800), Slots(all.begin(), all.end()));
    for (const size_t count : {size_t{0}, size_t{1}, size_t{21}, size_t{22}, size_t{23}, size_t{63},
                               size_t{64}, size_t{65}, size_t{99}, size_t{100}, size_t{101}})
    {
      const auto end = all.begin() + static_cast<std::ptrdiff_t>(std::min(count, all.size()));
      EXPECT_EQ(ladderOf(book, side, count), Ladder(all.begin(), end)) << count << " levels";
    }

    // All of the first `whole` levels and half a unit of the next one.
    int64_t filled = 0;
    int64_t notional = 0;  // in ticks
    for (int64_t whole = 0; whole <= kCount; ++whole)
    {
      const bool more = whole < kCount;
      const Quantity need = Quantity::fromDouble(static_cast<double>(filled) + 0.5);
      const auto [gotFilled, gotNotional] =
          side == Side::BUY ? book.consumeBids(need) : book.consumeAsks(need);
      EXPECT_EQ(gotFilled.raw(), more ? need.raw() : Quantity::fromDouble(static_cast<double>(filled)).raw())
          << whole << " whole levels";
      EXPECT_EQ(gotNotional.raw(),
                notional * kTenthRaw + (more ? tick(whole) * kTenthRaw / 2 : 0))
          << whole << " whole levels";
      if (more)
      {
        filled += whole + 1;
        notional += (whole + 1) * tick(whole);
      }
    }
  }
}

// The levels of a side one window and more apart: when the best one goes, the
// next is not near it.
TEST(NLevelOrderBookWindow, FindsTheNextBestLevelWhenAllOthersAreFar)
{
  for (const Side side : kSides)
  {
    SCOPED_TRACE(nameOf(side));
    const int64_t back = behind(side);
    Ladder left = {{1000, 1.0},
                   {1000 + back * 64, 2.0},
                   {1000 + back * 65, 3.0},
                   {1000 + back * 700, 4.0},
                   {1000 + back * 900000, 5.0},
                   {1000 + back * 900063, 6.0}};
    NLevelOrderBook<64> book{Price::fromRaw(kTenthRaw)};
    Update snap(BookUpdateType::SNAPSHOT);
    for (const auto& [tick, qty] : left)
    {
      snap.level(side, tick * kTenthRaw, qty);
    }
    book.applyBookUpdate(snap.event());

    while (!left.empty())
    {
      EXPECT_EQ(bestTick(book, side), left[0].first);
      EXPECT_EQ(ladderOf(book, side), left);
      const auto slot = side == Side::BUY ? book.bestBidIndex() : book.bestAskIndex();
      ASSERT_TRUE(slot.has_value());
      EXPECT_LT(*slot, size_t{64});

      Update d(BookUpdateType::DELTA);
      d.level(side, left[0].first * kTenthRaw, 0.0);
      book.applyBookUpdate(d.event());
      left.erase(left.begin());
    }
    EXPECT_EQ(bestTick(book, side), std::nullopt);
    EXPECT_EQ(side == Side::BUY ? book.bestBidIndex() : book.bestAskIndex(), std::nullopt);
  }
}

// While the touch goes away and comes back, a level that it passes the window
// over stays one level: updating or removing it leaves no second one behind.
TEST(NLevelOrderBookWindow, ALevelAtTheBorderOfTheWindowIsHeldOnce)
{
  constexpr int64_t kLevels = 16;
  for (const Side side : kSides)
  {
    const int64_t back = behind(side);
    for (int64_t distance = 1; distance <= 3 * kLevels; ++distance)
    {
      for (const int64_t excursion : {int64_t{1}, kLevels / 2, kLevels, kLevels + 1, 5 * kLevels})
      {
        SCOPED_TRACE(::testing::Message() << nameOf(side) << ", " << distance << " behind the touch, "
                                          << excursion << " there and back");
        const int64_t level = 1000 + back * distance;
        const int64_t away = 1000 - back * excursion;
        NLevelOrderBook<kLevels> book{Price::fromRaw(kTenthRaw)};
        Update snap(BookUpdateType::SNAPSHOT);
        snap.level(side, 1000 * kTenthRaw, 1.0).level(side, level * kTenthRaw, 2.0);
        book.applyBookUpdate(snap.event());

        const auto send = [&](int64_t tick, double qty)
        {
          Update d(BookUpdateType::DELTA);
          d.level(side, tick * kTenthRaw, qty);
          book.applyBookUpdate(d.event());
        };
        send(away, 3.0);
        send(level, 4.0);
        ASSERT_EQ(ladderOf(book, side), (Ladder{{away, 3.0}, {1000, 1.0}, {level, 4.0}}));
        send(away, 0.0);
        ASSERT_EQ(ladderOf(book, side), (Ladder{{1000, 1.0}, {level, 4.0}}));
        send(level, 5.0);
        send(away, 3.0);
        ASSERT_EQ(quantityAt(book, side, level), 5.0);
        send(level, 0.0);
        ASSERT_EQ(quantityAt(book, side, level), 0.0);
        send(away, 0.0);
        ASSERT_EQ(quantityAt(book, side, level), 0.0);
        ASSERT_EQ(ladderOf(book, side), (Ladder{{1000, 1.0}}));
      }
    }
  }
}

// One side with a level at each end of the price range and one at zero.
TEST(NLevelOrderBookWindow, ASideCanReachFromOneEndOfThePriceRangeToTheOther)
{
  constexpr int64_t kMax = std::numeric_limits<int64_t>::max();
  for (const int64_t tickRaw : {int64_t{1}, int64_t{3}, kTenthRaw, int64_t{1} << 53, kMax / 2, kMax})
  {
    const int64_t end = kMax / tickRaw;
    for (const Side side : kSides)
    {
      SCOPED_TRACE(::testing::Message() << nameOf(side) << ", raw tick " << tickRaw);
      const int64_t back = behind(side);
      Ladder want = {{-back * end, 1.0}, {0, 2.0}, {back * end, 3.0}};
      for (const bool worstFirst : {false, true})
      {
        NLevelOrderBook<64> book{Price::fromRaw(tickRaw)};
        for (size_t i = 0; i < want.size(); ++i)
        {
          const auto& [tick, qty] = want[worstFirst ? want.size() - 1 - i : i];
          Update d(BookUpdateType::DELTA);
          d.level(side, tick * tickRaw, qty);
          book.applyBookUpdate(d.event());
        }
        EXPECT_EQ(ladderOf(book, side), want);
        EXPECT_EQ(bestTick(book, side), -back * end);
        for (const auto& [tick, qty] : want)
        {
          EXPECT_EQ(quantityAt(book, side, tick), qty) << "tick " << tick;
        }
        Update d(BookUpdateType::DELTA);
        d.level(side, -back * end * tickRaw, 0.0);
        book.applyBookUpdate(d.event());
        EXPECT_EQ(ladderOf(book, side), (Ladder{{0, 2.0}, {back * end, 3.0}}));
        EXPECT_EQ(quantityAt(book, side, -back * end), 0.0);
      }
    }
  }
}

// The window moves down by a step in every update that leaves its best level low in
// it. Next to the worst price there is, only what is left of a step.
TEST(NLevelOrderBookWindow, AWindowStepsDownToTheLastPriceOfTheRange)
{
  for (const Side side : kSides)
  {
    const int64_t back = behind(side);
    const int64_t end = side == Side::BUY ? std::numeric_limits<int64_t>::min()
                                          : std::numeric_limits<int64_t>::max();
    // The ticks below a window that ends at the best level.
    for (const int64_t left : {1, 10, 31, 32, 33, 64})
    {
      SCOPED_TRACE(::testing::Message() << nameOf(side) << ", " << left << " ticks are left");
      const int64_t best = end - back * (511 + left);
      const int64_t next = end - back * (left + 90);
      NLevelOrderBook<512> book{Price::fromRaw(1)};
      const auto send = [&](int64_t tick, double qty)
      {
        book.applyBookUpdate(Update(BookUpdateType::DELTA).level(side, tick, qty).event());
      };
      send(best, 1.0);
      send(next, 2.0);
      send(end, 3.0);
      ASSERT_EQ(ladderOf(book, side), (Ladder{{best, 1.0}, {next, 2.0}, {end, 3.0}}));
      send(best, 0.0);
      for (int step = 0; step < 5; ++step)
      {
        SCOPED_TRACE(step);
        ASSERT_EQ(bestTick(book, side), next);
        ASSERT_EQ(ladderOf(book, side), (Ladder{{next, 2.0}, {end, 3.0}}));
        ASSERT_EQ(quantityAt(book, side, end), 3.0);
        send(next, 2.0);
      }
      // A window that went past the end would not follow the price back.
      send(best, 4.0);
      ASSERT_EQ(bestTick(book, side), best);
      ASSERT_EQ(ladderOf(book, side), (Ladder{{best, 4.0}, {next, 2.0}, {end, 3.0}}));
    }
  }
}

// A book that was emptied at the best price there is gets levels of all depths, more
// than it has memory for. The wider window still ends at the best price.
TEST(NLevelOrderBookWindow, AnEmptiedBookAtTheBestPriceOfTheRangeGetsAWiderWindow)
{
  for (const Side side : kSides)
  {
    SCOPED_TRACE(nameOf(side));
    const int64_t back = behind(side);
    const int64_t bestEnd = side == Side::BUY ? std::numeric_limits<int64_t>::max()
                                              : std::numeric_limits<int64_t>::min();
    const int64_t worstEnd = side == Side::BUY ? std::numeric_limits<int64_t>::min()
                                               : std::numeric_limits<int64_t>::max();
    NLevelOrderBook<64> book{Price::fromRaw(1)};
    for (const double qty : {1.0, 0.0})
    {
      book.applyBookUpdate(Update(BookUpdateType::DELTA)
                               .level(side, bestEnd, qty)
                               .level(side, bestEnd + back * 1000, qty)
                               .event());
    }
    ASSERT_TRUE(ladderOf(book, side).empty());

    Ladder want;
    Update up(BookUpdateType::DELTA);
    for (int64_t i = 0; i < 40; ++i)
    {
      want.push_back({bestEnd + back * (100000 + 100 * i), 1.0 + static_cast<double>(i)});
    }
    want.push_back({worstEnd - back * 5, 50.0});
    want.push_back({worstEnd, 60.0});
    for (const auto& [tick, qty] : want)
    {
      up.level(side, tick, qty);
    }
    book.applyBookUpdate(up.event());
    ASSERT_EQ(bestTick(book, side), want.front().first);
    ASSERT_EQ(ladderOf(book, side), want);
    for (const auto& [tick, qty] : want)
    {
      ASSERT_EQ(quantityAt(book, side, tick), qty) << tick;
    }
  }
}

// One update takes the best price from one end of the price range to the other and
// back, in a book with a wide window and thousands of levels beside it.
TEST(NLevelOrderBookWindow, ABestPriceThatCrossesTheWholeRangeInADeepBook)
{
  constexpr int64_t kCount = 5000;
  constexpr int64_t kStep = 40;
  for (const int64_t tickRaw : {int64_t{1}, int64_t{3}, int64_t{1000000}})
  {
    for (const Side side : kSides)
    {
      SCOPED_TRACE(::testing::Message() << nameOf(side) << ", raw tick " << tickRaw);
      const int64_t back = behind(side);
      const int64_t lowest = std::numeric_limits<int64_t>::min() / tickRaw;
      const int64_t highest = std::numeric_limits<int64_t>::max() / tickRaw;
      const int64_t bestEnd = side == Side::BUY ? highest : lowest;
      const int64_t worstEnd = side == Side::BUY ? lowest : highest;

      // The deep levels are at the worst end, then at the best one.
      for (const auto& [touch, first] : {std::pair{worstEnd - back * (kCount * kStep + 7), BookUpdateType::SNAPSHOT},
                                         std::pair{worstEnd - back * (kCount * kStep + 7), BookUpdateType::DELTA},
                                         std::pair{bestEnd, BookUpdateType::SNAPSHOT},
                                         std::pair{bestEnd, BookUpdateType::DELTA}})
      {
        SCOPED_TRACE(::testing::Message() << (first == BookUpdateType::DELTA ? "added" : "snapshot of")
                                          << " deep levels from " << touch);
        Ladder deep;
        for (int64_t i = 0; i < kCount; ++i)
        {
          deep.push_back({touch + back * kStep * i, 1.0 + static_cast<double>(i % 9)});
        }
        const int64_t quote = touch == bestEnd ? worstEnd : bestEnd;
        Ladder withQuote = deep;
        withQuote.insert(quote == bestEnd ? withQuote.begin() : withQuote.end(), {quote, 20.0});

        NLevelOrderBook<64> book{Price::fromRaw(tickRaw)};
        const auto send = [&](BookUpdateType type, const Ladder& levels, bool removed = false)
        {
          Update up(type);
          for (const auto& [tick, qty] : levels)
          {
            up.level(side, tick * tickRaw, removed ? 0.0 : qty);
          }
          book.applyBookUpdate(up.event());
        };
        const auto expect = [&](const Ladder& want, const char* when)
        {
          SCOPED_TRACE(when);
          ASSERT_EQ(bestTick(book, side), want.front().first);
          ASSERT_EQ(ladderOf(book, side), want);
          ASSERT_EQ(quantityAt(book, side, quote), want.size() == deep.size() ? 0.0 : 20.0);
          ASSERT_EQ(quantityAt(book, side, deep.back().first),
                    want.size() == 1 ? 0.0 : deep.back().second);
        };
        send(first, deep);
        ASSERT_NO_FATAL_FAILURE(expect(deep, "the first update"));
        // Its best level is in a place that the book itself does not have.
        const auto slot = side == Side::BUY ? book.bestBidIndex() : book.bestAskIndex();
        ASSERT_TRUE(slot.has_value());
        EXPECT_GE(*slot, size_t{64});

        send(BookUpdateType::DELTA, {{quote, 20.0}});
        ASSERT_NO_FATAL_FAILURE(expect(withQuote, "a quote at the other end"));
        send(BookUpdateType::DELTA, {{quote, 0.0}});
        ASSERT_NO_FATAL_FAILURE(expect(deep, "without it again"));
        send(BookUpdateType::DELTA, {{quote, 20.0}, {touch, 3.0}, {quote, 0.0}, {touch, 1.0}});
        ASSERT_NO_FATAL_FAILURE(expect(deep, "there and back in one update"));

        Ladder swap = deep;
        for (auto& level : swap)
        {
          level.second = 0.0;
        }
        swap.push_back({quote, 20.0});
        send(BookUpdateType::DELTA, swap);
        ASSERT_NO_FATAL_FAILURE(expect({{quote, 20.0}}, "the quote alone"));
        swap = deep;
        swap.insert(swap.begin(), {quote, 0.0});
        send(BookUpdateType::DELTA, swap);
        ASSERT_NO_FATAL_FAILURE(expect(deep, "the deep levels in its place"));
      }
    }
  }
}

// The best level sinks tick by tick to the last price there is, with a few levels
// between it and the end that the window has not reached yet. Then it goes back up.
TEST(NLevelOrderBookWindow, ASideCanSinkToTheEndOfThePriceRange)
{
  constexpr int64_t kEnd = std::numeric_limits<int64_t>::max();
  constexpr int64_t kStart = 100;
  for (const Side side : kSides)
  {
    const int64_t back = behind(side);
    for (int64_t gap = 0; gap < 8; ++gap)
    {
      SCOPED_TRACE(::testing::Message() << nameOf(side) << ", " << gap << " ticks from the end");
      const auto tick = [&](int64_t fromEnd)
      { return back * (kEnd - fromEnd); };
      NLevelOrderBook<64> book{Price::fromRaw(1)};
      Update snap(BookUpdateType::SNAPSHOT);
      snap.level(side, tick(kStart), 1.0).level(side, tick(gap), 2.0).level(side, tick(0), 3.0);
      book.applyBookUpdate(snap.event());
      for (int64_t fromEnd = kStart - 1; fromEnd > gap; --fromEnd)
      {
        Update d(BookUpdateType::DELTA);
        d.level(side, tick(fromEnd), 1.0).level(side, tick(fromEnd + 1), 0.0);
        book.applyBookUpdate(d.event());
        Ladder want{{tick(fromEnd), 1.0}};
        if (gap > 0)
        {
          want.push_back({tick(gap), 2.0});
        }
        want.push_back({tick(0), 3.0});
        ASSERT_EQ(ladderOf(book, side), want);
        ASSERT_EQ(quantityAt(book, side, tick(0)), 3.0);
      }

      Update up(BookUpdateType::DELTA);
      up.level(side, tick(1000), 4.0);
      book.applyBookUpdate(up.event());
      EXPECT_EQ(bestTick(book, side), tick(1000));
      EXPECT_EQ(ladderOf(book, side).size(), gap > 0 ? 4u : 3u);
    }
  }
}

// The levels come in no order, so the window has to widen while it is still empty,
// closer to the last price there is than its new width. Then the price goes up.
TEST(NLevelOrderBookWindow, AnUnsortedSnapshotNearTheEndOfThePriceRangeKeepsItsLevels)
{
  constexpr int64_t kEnd = std::numeric_limits<int64_t>::max();
  for (const Side side : kSides)
  {
    SCOPED_TRACE(nameOf(side));
    const auto tick = [&](int64_t fromEnd)
    { return -behind(side) * (kEnd - fromEnd); };
    constexpr int64_t kBest = 25000;
    NLevelOrderBook<16> book{Price::fromRaw(1)};
    Update snap(BookUpdateType::SNAPSHOT);
    Ladder want{{tick(kBest), 1.0}};
    for (int64_t i = 0; i < 20; ++i)
    {
      if (i == 16)
      {
        // Near the best level, so that a binary search takes the rest for near too.
        for (int64_t k = 0; k < 8; ++k)
        {
          snap.level(side, tick(kBest + 5), 0.0);
        }
      }
      snap.level(side, tick(kBest + 1000 + 100 * i), 2.0);
      want.push_back({tick(kBest + 1000 + 100 * i), 2.0});
    }
    snap.level(side, tick(kBest), 1.0);
    book.applyBookUpdate(snap.event());
    ASSERT_EQ(ladderOf(book, side), want);

    for (const int64_t fromEnd : {100, 99, 98})
    {
      Update d(BookUpdateType::DELTA);
      d.level(side, tick(fromEnd), 3.0);
      book.applyBookUpdate(d.event());
      want.insert(want.begin(), {tick(fromEnd), 3.0});
      EXPECT_EQ(ladderOf(book, side), want);
      for (const auto& [price, quantity] : want)
      {
        EXPECT_EQ(quantityAt(book, side, price), quantity);
      }
    }
  }
}

// A copy holds the far levels too, and what happens to one of the two books
// afterwards does not show in the other.
TEST(NLevelOrderBookWindow, ACopyIsABookOfItsOwn)
{
  using Book = NLevelOrderBook<64>;
  for (const Side side : kSides)
  {
    SCOPED_TRACE(nameOf(side));
    const int64_t back = behind(side);
    const int64_t far = 1000 + back * 300;
    const Ladder before{{1000, 1.0}, {far, 2.0}, {far + back, 3.0}};
    Book book{Price::fromRaw(kTenthRaw)};
    Update snap(BookUpdateType::SNAPSHOT);
    for (const auto& [tick, qty] : before)
    {
      snap.level(side, tick * kTenthRaw, qty);
    }
    book.applyBookUpdate(snap.event());

    Book constructed{book};
    // A book that already holds other levels, near and far.
    Book assigned{Price::fromRaw(kTenthRaw)};
    Update earlier(BookUpdateType::SNAPSHOT);
    earlier.bid(7000 * kTenthRaw, 8.0).bid(2000 * kTenthRaw, 8.0);
    earlier.ask(2000 * kTenthRaw, 8.0).ask(7000 * kTenthRaw, 8.0);
    assigned.applyBookUpdate(earlier.event());
    assigned = book;
    EXPECT_EQ(ladderOf(constructed, side), before);
    EXPECT_EQ(ladderOf(assigned, side), before);
    EXPECT_EQ(ladderOf(assigned, otherSide(side)), Ladder{});

    Update d(BookUpdateType::DELTA);
    d.level(side, 1000 * kTenthRaw, 0.0).level(side, far * kTenthRaw, 5.0);
    d.level(side, (far + 100 * back) * kTenthRaw, 6.0);
    book.applyBookUpdate(d.event());
    const Ladder after{{far, 5.0}, {far + back, 3.0}, {far + 100 * back, 6.0}};
    EXPECT_EQ(ladderOf(book, side), after);
    EXPECT_EQ(ladderOf(constructed, side), before);
    EXPECT_EQ(ladderOf(assigned, side), before);

    assigned.clear();
    constructed.applyBookUpdate(earlier.event());
    EXPECT_EQ(ladderOf(assigned, side), Ladder{});
    EXPECT_EQ(ladderOf(book, side), after);
  }
}

// A book that was given away takes the next snapshot like any other.
TEST(NLevelOrderBookWindow, ABookCanBeUsedAfterItWasMovedFrom)
{
  using Book = NLevelOrderBook<16>;
  for (const Side side : kSides)
  {
    SCOPED_TRACE(nameOf(side));
    const auto tick = [&](int64_t i)
    { return 5000 + behind(side) * 3 * i; };
    Ladder deep;
    Update snap(BookUpdateType::SNAPSHOT);
    for (int64_t i = 0; i < 100; ++i)
    {
      deep.push_back({tick(i), 1.0});
      snap.level(side, tick(i) * kTenthRaw, 1.0);
    }
    Book book{Price::fromRaw(kTenthRaw)};
    book.applyBookUpdate(snap.event());
    Book constructed{std::move(book)};
    EXPECT_EQ(ladderOf(constructed, side), deep);
    Book assigned{Price::fromRaw(kTenthRaw)};
    assigned = std::move(constructed);
    EXPECT_EQ(ladderOf(assigned, side), deep);

    for (Book* const left : {&book, &constructed})
    {
      left->applyBookUpdate(snap.event());
      EXPECT_EQ(ladderOf(*left, side), deep);
    }
    EXPECT_EQ(ladderOf(assigned, side), deep);
  }
}

TEST(NLevelOrderBookWindow, DumpShowsLevelsNearAndFar)
{
  NLevelOrderBook<64> book{Price::fromRaw(kTenthRaw)};
  Update snap(BookUpdateType::SNAPSHOT);
  snap.bid(10000 * kTenthRaw, 1.0).bid(9000 * kTenthRaw, 2.0);
  snap.ask(10001 * kTenthRaw, 3.0).ask(10002 * kTenthRaw, 4.0).ask(20000 * kTenthRaw, 5.0);
  book.applyBookUpdate(snap.event());

  std::ostringstream out;
  book.dump(out, 10, 1, 0);
  std::istringstream in(out.str());
  std::string line;
  std::getline(in, line);  // the tick, the spread and the middle
  EXPECT_NE(line.find("spread=0.1"), std::string::npos) << line;
  std::getline(in, line);  // the heads of the columns
  const std::vector<std::vector<std::string>> want = {{"3", "1000.1", "1000.0", "1"},
                                                      {"4", "1000.2", "900.0", "2"},
                                                      {"5", "2000.0", "-", "-"}};
  std::vector<std::vector<std::string>> rows;
  while (std::getline(in, line))
  {
    std::istringstream words(line);
    std::string askQty, askPrice, bar, bidPrice, bidQty;
    words >> askQty >> askPrice >> bar >> bidPrice >> bidQty;
    rows.push_back({askQty, askPrice, bidPrice, bidQty});
  }
  EXPECT_EQ(rows, want);
}

// The base of a side is the lowest tick of its window, which has the best level. It
// may be past the last price there is, so it is a number of ticks and not a price.
TEST(NLevelOrderBookWindow, DumpWorksAtBothEndsOfThePriceRange)
{
  constexpr int64_t kLevels = 64;
  for (const int64_t tickRaw : {int64_t{1}, int64_t{1000000}})
  {
    const int64_t lowest = std::numeric_limits<int64_t>::min() / tickRaw;
    const int64_t highest = std::numeric_limits<int64_t>::max() / tickRaw;
    for (const int64_t tick : {lowest, lowest + 40, int64_t{0}, highest - 40, highest})
    {
      SCOPED_TRACE(::testing::Message() << "raw tick " << tickRaw << ", tick " << tick);
      NLevelOrderBook<kLevels> book{Price::fromRaw(tickRaw)};
      Update snap(BookUpdateType::SNAPSHOT);
      snap.bid(tick * tickRaw, 1.0).ask(tick * tickRaw, 2.0);
      book.applyBookUpdate(snap.event());

      std::ostringstream out;
      book.dump(out, 5, 2, 0);
      std::istringstream in(out.str());
      std::string word;
      in >> word >> word;
      const std::string name = "baseIndex=";
      ASSERT_EQ(word.substr(0, name.size()), name) << out.str();
      const size_t bar = word.find('/');
      ASSERT_NE(bar, std::string::npos) << out.str();
      for (const size_t start : {name.size(), bar + 1})
      {
        const auto base = static_cast<uint64_t>(std::stoll(word.substr(start)));
        EXPECT_LT(static_cast<uint64_t>(tick) - base, uint64_t{kLevels}) << out.str();
      }

      std::string line;
      std::getline(in, line);
      std::getline(in, line);  // the heads of the columns
      double askQty = 0.0, askPrice = 0.0, bidPrice = 0.0, bidQty = 0.0;
      std::string middle;
      in >> askQty >> askPrice >> middle >> bidPrice >> bidQty;
      const double price = Price::fromRaw(tick * tickRaw).toDouble();
      EXPECT_NEAR(askPrice, price, 0.01) << out.str();
      EXPECT_NEAR(bidPrice, price, 0.01) << out.str();
      EXPECT_EQ(askQty, 2.0) << out.str();
      EXPECT_EQ(bidQty, 1.0) << out.str();
    }
  }
}

// A reader may run beside another one, so none of them writes to the book, not
// even where the levels it looks for are far.
TEST(NLevelOrderBookWindow, ReadersDoNotWriteToTheBook)
{
  using Book = NLevelOrderBook<16>;
  Book book{Price::fromRaw(kTenthRaw)};
  Update snap(BookUpdateType::SNAPSHOT);
  for (int64_t i = 0; i < 50; ++i)
  {
    snap.bid((5000 - 5 * i) * kTenthRaw, 1.0).ask((5001 + 5 * i) * kTenthRaw, 1.0);
  }
  book.applyBookUpdate(snap.event());

  const auto bytes = [&]
  {
    std::vector<unsigned char> out(sizeof(Book));
    std::memcpy(out.data(), static_cast<const void*>(&book), sizeof(Book));
    return out;
  };
  const auto before = bytes();
  const Book& read = book;
  for (const Side side : kSides)
  {
    EXPECT_EQ(ladderOf(read, side).size(), size_t{50});
    EXPECT_EQ(slotsOf(read, side, 4700, 600).size(), size_t{50});
    EXPECT_TRUE(bestTick(read, side).has_value());
  }
  EXPECT_EQ(read.consumeBids(Quantity::fromDouble(1000.0)).first.toDouble(), 50.0);
  EXPECT_EQ(read.consumeAsks(Quantity::fromDouble(1000.0)).first.toDouble(), 50.0);
  EXPECT_TRUE(read.bestBidIndex().has_value());
  EXPECT_TRUE(read.bestAskIndex().has_value());
  EXPECT_TRUE(read.spread().has_value());
  EXPECT_TRUE(read.mid().has_value());
  EXPECT_FALSE(read.isCrossed());
  std::ostringstream out;
  read.dump(out, 50);
  EXPECT_EQ(bytes(), before);
}

// A frame with the touch alone says nothing about the levels behind it, far ones
// included.
TEST(NLevelOrderBookWindow, ATopOfBookFrameChangesNothing)
{
  NLevelOrderBook<64> book{Price::fromRaw(kTenthRaw)};
  Update snap(BookUpdateType::SNAPSHOT);
  snap.bid(1000 * kTenthRaw, 1.0).bid(100 * kTenthRaw, 2.0);
  snap.ask(1001 * kTenthRaw, 3.0).ask(9000 * kTenthRaw, 4.0);
  book.applyBookUpdate(snap.event());

  Update top(BookUpdateType::TOP_OF_BOOK);
  top.bid(1000 * kTenthRaw, 0.0).bid(5000 * kTenthRaw, 9.0).bid(100 * kTenthRaw, 0.0);
  top.ask(1001 * kTenthRaw, 0.0).ask(200 * kTenthRaw, 9.0).ask(9000 * kTenthRaw, 0.0);
  book.applyBookUpdate(top.event());
  EXPECT_EQ(ladderOf(book, Side::BUY), (Ladder{{1000, 1.0}, {100, 2.0}}));
  EXPECT_EQ(ladderOf(book, Side::SELL), (Ladder{{1001, 3.0}, {9000, 4.0}}));
}

#if !LRVX_SCALE_CHECKS
// The notional of the near level fits an int64_t. With the far one it does not,
// and stops at the end of the range instead of wrapping into the other sign.
TEST(NLevelOrderBookWindow, ConsumingFarLevelsSaturatesTheNotional)
{
  constexpr int64_t kMax = std::numeric_limits<int64_t>::max();
  for (const Side side : kSides)
  {
    for (const int64_t sign : {int64_t{1}, int64_t{-1}})
    {
      SCOPED_TRACE(::testing::Message() << nameOf(side) << (sign > 0 ? "" : ", prices below zero"));
      const int64_t near = sign * 1000000;  // a price of 100000
      const int64_t far = near + behind(side) * 1000;
      NLevelOrderBook<64> book{Price::fromRaw(kTenthRaw)};
      Update snap(BookUpdateType::SNAPSHOT);
      snap.level(side, near * kTenthRaw, 500000.0).level(side, far * kTenthRaw, 500000.0);
      book.applyBookUpdate(snap.event());

      const auto consume = [&](double qty)
      {
        const Quantity need = Quantity::fromDouble(qty);
        return side == Side::BUY ? book.consumeBids(need) : book.consumeAsks(need);
      };
      EXPECT_EQ(consume(500000.0).second.toDouble(), static_cast<double>(sign) * 5e10);
      const auto [filled, notional] = consume(1000000.0);
      EXPECT_EQ(filled.toDouble(), 1000000.0);
      EXPECT_EQ(notional.raw(), sign > 0 ? kMax : std::numeric_limits<int64_t>::min());
    }
  }
}
#endif

// More levels in a snapshot than the first window holds, from the best price of the
// range down: in a row, or with the last one as far away as a price can be.
TEST(NLevelOrderBookWindow, ADeepSnapshotCanSpreadOverTheWholePriceRange)
{
  constexpr uint64_t kCount = 256;
  constexpr uint64_t kHalf = uint64_t{1} << 63;
  for (const uint64_t spread : {kCount - 1, uint64_t{1} << 40, kHalf / 2, kHalf - 1, kHalf, kHalf + 1, ~uint64_t{0}})
  {
    for (const Side side : kSides)
    {
      for (const bool worstFirst : {false, true})
      {
        SCOPED_TRACE(::testing::Message() << nameOf(side) << "s over " << spread << " ticks, the "
                                          << (worstFirst ? "worst" : "best") << " first");
        Ladder want;
        for (uint64_t i = 0; i < kCount; ++i)
        {
          const uint64_t distance = i + 1 < kCount ? spread / (kCount - 1) * i : spread;
          const auto fromLowest = static_cast<int64_t>(kHalf + distance);
          want.push_back({side == Side::BUY ? ~fromLowest : fromLowest, 1.0 + static_cast<double>(i % 9)});
        }
        NLevelOrderBook<64> book{Price::fromRaw(1)};
        const auto send = [&](BookUpdateType type)
        {
          Update up(type);
          for (size_t i = 0; i < want.size(); ++i)
          {
            const auto& [tick, qty] = want[worstFirst ? want.size() - 1 - i : i];
            up.level(side, tick, qty);
          }
          book.applyBookUpdate(up.event());
        };
        send(BookUpdateType::SNAPSHOT);
        ASSERT_EQ(ladderOf(book, side), want);
        send(BookUpdateType::SNAPSHOT);
        ASSERT_EQ(ladderOf(book, side), want) << "the same snapshot again";

        for (auto& level : want)
        {
          level.second += 10.0;
        }
        send(BookUpdateType::DELTA);
        ASSERT_EQ(ladderOf(book, side), want) << "other quantities";
        Update removal(BookUpdateType::DELTA);
        removal.level(side, want.front().first, 0.0).level(side, want.back().first, 0.0);
        book.applyBookUpdate(removal.event());
        want.pop_back();
        want.erase(want.begin());
        ASSERT_EQ(ladderOf(book, side), want) << "without its ends";
        ASSERT_EQ(bestTick(book, side), want.front().first);
      }
    }
  }
}

// The price leaves a row of levels behind when the table for far levels is full, or
// has room for some of the row only.
TEST(NLevelOrderBookWindow, APriceThatRunsAwayFindsTheTableForFarLevelsAlmostFull)
{
  constexpr int64_t kTable = 8192;
  constexpr int64_t kRow = 64;
  constexpr int64_t kBest = 1000000;
  for (const Side side : kSides)
  {
    const int64_t back = behind(side);
    for (int64_t room = 0; room <= 5; ++room)
    {
      SCOPED_TRACE(::testing::Message() << nameOf(side) << ", room for " << room);
      Ladder want;
      for (int64_t i = 0; i < kRow; ++i)
      {
        want.push_back({kBest + back * i, 1.0});
      }
      for (int64_t i = 1; i <= kTable - room; ++i)
      {
        want.push_back({kBest + back * i * 40000, 2.0});
      }
      NLevelOrderBook<64> book{Price::fromRaw(kTenthRaw)};
      for (const auto& [tick, qty] : want)
      {
        Update d(BookUpdateType::DELTA);
        d.level(side, tick * kTenthRaw, qty);
        book.applyBookUpdate(d.event());
      }
      want.insert(want.begin(), {kBest - back * 40000, 3.0});
      Update away(BookUpdateType::DELTA);
      away.level(side, want.front().first * kTenthRaw, 3.0);
      book.applyBookUpdate(away.event());
      ASSERT_EQ(bestTick(book, side), want.front().first);
      ASSERT_EQ(ladderOf(book, side), want);
    }
  }
}

// A snapshot that is deeper than the one before gets a window for its own depth, not
// a table beside the window of the first: that would make every update slower.
TEST(NLevelOrderBookWindow, ADeeperSnapshotWidensTheWindowAgain)
{
  constexpr int64_t kBest = 10000;  // its slot too in a window that is wide enough
  for (const Side side : kSides)
  {
    SCOPED_TRACE(nameOf(side));
    NLevelOrderBook<64> book{Price::fromRaw(1)};
    for (const int64_t depth : {200, 5000, 200, 5000})
    {
      Ladder want;
      Update snap(BookUpdateType::SNAPSHOT);
      for (int64_t i = 0; i < depth; ++i)
      {
        want.push_back({side == Side::BUY ? kBest - i : ~(kBest - i), 1.0});
        snap.level(side, want.back().first, 1.0);
      }
      book.applyBookUpdate(snap.event());
      ASSERT_EQ(ladderOf(book, side), want);
      const auto slot = side == Side::BUY ? book.bestBidIndex() : book.bestAskIndex();
      ASSERT_TRUE(slot.has_value());
      if (depth > 200)
      {
        EXPECT_EQ(*slot, static_cast<size_t>(kBest));
      }
    }
  }
}

// The window of a book of few levels starts with few marks and grows by few when
// a price below the touch is repeated. With many prices it gets its full width.
template <size_t Levels>
void replaceSnapshotsOfASmallWindow()
{
  const auto check = [](Side side, int64_t gap, int repeats, int64_t depth)
  {
    SCOPED_TRACE(std::string(nameOf(side)) + ", " + std::to_string(Levels) + " levels, gap " +
                 std::to_string(gap) + ", " + std::to_string(repeats) + " times, " +
                 std::to_string(depth) + " deep");
    NLevelOrderBook<Levels> book{Price::fromRaw(1)};
    for (const int64_t best : {10000, 10001, 10100, 10000})
    {
      const auto tick = [&](int64_t down)
      { return side == Side::BUY ? best - down : ~(best - down); };
      Ladder want{{tick(0), 5.0}};
      Update snap(BookUpdateType::SNAPSHOT);
      snap.level(side, tick(0), 5.0);
      for (int64_t level = 1; level <= depth; ++level)
      {
        for (int i = 1; i <= repeats; ++i)
        {
          snap.level(side, tick(level * gap), i);
        }
        want.push_back({tick(level * gap), static_cast<double>(repeats)});
      }
      book.applyBookUpdate(snap.event());
      ASSERT_EQ(ladderOf(book, side), want);
    }
  };
  for (const Side side : kSides)
  {
    for (int64_t gap = 1; gap <= 12; ++gap)
    {
      ASSERT_NO_FATAL_FAILURE(check(side, gap, 1, 0));
      for (const int repeats : {1, 15, 16, 17, 18, 40, 70})
      {
        ASSERT_NO_FATAL_FAILURE(check(side, gap, repeats, 1));
      }
      for (const int64_t depth : {2, 5, 20, 300})
      {
        ASSERT_NO_FATAL_FAILURE(check(side, gap, 1, depth));
      }
    }
  }
}

TEST(NLevelOrderBookWindow, ASnapshotReplacesTheEarlierOneInASmallWindow)
{
  replaceSnapshotsOfASmallWindow<1>();
  replaceSnapshotsOfASmallWindow<2>();
  replaceSnapshotsOfASmallWindow<3>();
  replaceSnapshotsOfASmallWindow<4>();
  replaceSnapshotsOfASmallWindow<8>();
  replaceSnapshotsOfASmallWindow<16>();
}

TEST(NLevelOrderBookWindow, AFillOfLessThanNothingTakesNothing)
{
  NLevelOrderBook<512> book{Price::fromRaw(kTenthRaw)};
  Update snap(BookUpdateType::SNAPSHOT);
  snap.bid(1000 * kTenthRaw, 1.0).ask(1001 * kTenthRaw, 1.0);
  book.applyBookUpdate(snap.event());
  for (const auto& [filled, notional] : {book.consumeBids(Quantity::fromRaw(-1)), book.consumeAsks(Quantity::fromRaw(-1))})
  {
    EXPECT_EQ(filled.raw(), 0);
    EXPECT_EQ(notional.raw(), 0);
  }
}
