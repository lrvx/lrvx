/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/replay/delta_book.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <random>
#include <utility>
#include <vector>

using lrvx::replay::BookLevel;
using lrvx::replay::DeltaBookEncoder;
using lrvx::replay::DeltaBookReplayer;

namespace
{

BookLevel level(int64_t price, int64_t qty)
{
  BookLevel l{};
  l.price_raw = price;
  l.qty_raw = qty;
  return l;
}

std::vector<std::pair<int64_t, int64_t>> normalize(const std::vector<BookLevel>& side)
{
  std::vector<std::pair<int64_t, int64_t>> out;
  for (const auto& l : side)
  {
    out.emplace_back(l.price_raw, l.qty_raw);
  }
  std::sort(out.begin(), out.end());
  return out;
}

using Listed = std::vector<std::pair<int64_t, int64_t>>;

// The levels exactly in the order the replayer holds them.
Listed listed(const std::vector<BookLevel>& side)
{
  Listed out;
  for (const auto& l : side)
  {
    out.emplace_back(l.price_raw, l.qty_raw);
  }
  return out;
}

// One symbol as two maps, best price first.
struct ReferenceBook
{
  std::map<int64_t, int64_t, std::greater<>> bids;
  std::map<int64_t, int64_t> asks;

  static void apply(auto& side, bool snapshot, const std::vector<BookLevel>& levels)
  {
    if (snapshot)
    {
      side.clear();
    }
    for (const auto& l : levels)
    {
      if (l.qty_raw > 0)
      {
        side[l.price_raw] = l.qty_raw;
      }
      else if (!snapshot)
      {
        side.erase(l.price_raw);
      }
    }
  }
};

}  // namespace

TEST(DeltaBookReplayerTest, SnapshotThenDeltaRoundTrips)
{
  DeltaBookEncoder enc(100);
  DeltaBookReplayer rep;

  const std::vector<std::pair<std::vector<BookLevel>, std::vector<BookLevel>>> steps = {
      {{level(10000, 10), level(9999, 5)}, {level(10001, 8)}},
      {{level(10000, 12)}, {level(10001, 8), level(10002, 3)}},
      {{level(10000, 12), level(9998, 1)}, {level(10001, 7)}},
  };

  for (const auto& [bids, asks] : steps)
  {
    const auto ev = enc.encode(1, bids, asks);
    const auto snap = rep.apply(ev.is_delta ? 1 : 0, 1, ev.bids, ev.asks);
    EXPECT_TRUE(snap.anchored);
    EXPECT_EQ(normalize(snap.bids), normalize(bids));
    EXPECT_EQ(normalize(snap.asks), normalize(asks));
  }
}

// Seeking into the middle of a tape hands the replayer a delta with no anchor
// behind it. It used to merge that delta into empty state and hand back the
// result as a full book, with no way for the caller to tell the difference.
TEST(DeltaBookReplayerTest, DeltaBeforeAnyAnchorIsRefused)
{
  DeltaBookReplayer rep;

  const auto snap = rep.apply(1, 7, {level(10000, 5)}, {level(10001, 3)});

  EXPECT_FALSE(snap.anchored);
  EXPECT_TRUE(snap.bids.empty());
  EXPECT_TRUE(snap.asks.empty());

  const auto second = rep.apply(1, 7, {level(9999, 2)}, {});
  EXPECT_FALSE(second.anchored);
  EXPECT_TRUE(second.bids.empty());
}

TEST(DeltaBookReplayerTest, AnchorRecoversAfterRefusedDeltas)
{
  DeltaBookReplayer rep;

  rep.apply(1, 7, {level(10000, 5)}, {level(10001, 3)});

  const auto anchored = rep.apply(0, 7, {level(20000, 4)}, {level(20001, 6)});
  ASSERT_TRUE(anchored.anchored);
  EXPECT_EQ(normalize(anchored.bids), normalize({level(20000, 4)}));
  EXPECT_EQ(normalize(anchored.asks), normalize({level(20001, 6)}));

  const auto merged = rep.apply(1, 7, {level(19999, 1)}, {});
  EXPECT_TRUE(merged.anchored);
  EXPECT_EQ(merged.bids.size(), 2u);
}

TEST(DeltaBookReplayerTest, ResetDropsTheAnchor)
{
  DeltaBookReplayer rep;

  rep.apply(0, 3, {level(10000, 5)}, {level(10001, 3)});
  ASSERT_TRUE(rep.apply(1, 3, {level(9999, 1)}, {}).anchored);

  rep.reset(3);
  const auto afterReset = rep.apply(1, 3, {level(9999, 1)}, {});
  EXPECT_FALSE(afterReset.anchored);
  EXPECT_TRUE(afterReset.bids.empty());

  rep.apply(0, 3, {level(10000, 5)}, {});
  ASSERT_TRUE(rep.apply(1, 3, {level(9999, 1)}, {}).anchored);

  rep.resetAll();
  EXPECT_FALSE(rep.apply(1, 3, {level(9999, 1)}, {}).anchored);
}

TEST(DeltaBookReplayerTest, SymbolsAnchorIndependently)
{
  DeltaBookReplayer rep;

  rep.apply(0, 1, {level(10000, 5)}, {level(10001, 3)});

  EXPECT_TRUE(rep.apply(1, 1, {level(9999, 2)}, {}).anchored);
  EXPECT_FALSE(rep.apply(1, 2, {level(9999, 2)}, {}).anchored);
}

// An anchored book still swallows a removal for a price it does not hold; that
// is a no-op by design and must not disturb the rest of the side.
TEST(DeltaBookReplayerTest, RemovingAnUnknownLevelLeavesTheBookIntact)
{
  DeltaBookReplayer rep;

  rep.apply(0, 1, {level(10000, 5), level(9999, 4)}, {level(10001, 3)});
  const auto snap = rep.apply(1, 1, {level(5000, 0)}, {});

  EXPECT_TRUE(snap.anchored);
  EXPECT_EQ(snap.bids.size(), 2u);
  EXPECT_EQ(snap.asks.size(), 1u);
}

TEST(DeltaBookReplayerTest, ALevelWithoutQuantityIsNoLevel)
{
  DeltaBookReplayer rep;

  const auto snap = rep.apply(0, 1, {level(10000, 5), level(9999, 0), level(9998, -5)},
                              {level(10001, -3), level(10002, 3)});
  EXPECT_EQ(normalize(snap.bids), normalize({level(10000, 5)}));
  EXPECT_EQ(normalize(snap.asks), normalize({level(10002, 3)}));

  const auto removed = rep.apply(1, 1, {level(10000, -5)}, {level(10002, 0)});
  EXPECT_TRUE(removed.bids.empty());
  EXPECT_TRUE(removed.asks.empty());
}

TEST(DeltaBookReplayerTest, TheBestPriceComesFirstWhateverTheOrderOfTheSnapshot)
{
  using Levels = std::vector<std::pair<int64_t, int64_t>>;
  const auto asGiven = [](const std::vector<BookLevel>& side)
  {
    Levels out;
    for (const auto& l : side)
    {
      out.emplace_back(l.price_raw, l.qty_raw);
    }
    return out;
  };
  DeltaBookReplayer rep;

  const auto snap = rep.apply(0, 1, {level(9998, 1), level(10000, 3), level(9999, 2)},
                              {level(10003, 3), level(10001, 1), level(10002, 2)});
  EXPECT_EQ(asGiven(snap.bids), (Levels{{10000, 3}, {9999, 2}, {9998, 1}}));
  EXPECT_EQ(asGiven(snap.asks), (Levels{{10001, 1}, {10002, 2}, {10003, 3}}));

  const auto merged = rep.apply(1, 1, {level(10000, 0), level(9999, 7)}, {level(10000, 4)});
  EXPECT_EQ(asGiven(merged.bids), (Levels{{9999, 7}, {9998, 1}}));
  EXPECT_EQ(asGiven(merged.asks), (Levels{{10000, 4}, {10001, 1}, {10002, 2}, {10003, 3}}));
}

TEST(DeltaBookReplayerTest, TheLastOfTwoLevelsAtAPriceCounts)
{
  DeltaBookReplayer rep;

  const auto snap = rep.apply(0, 1, {level(10000, 5), level(9999, 4), level(10000, 7)},
                              {level(10001, 3), level(10001, 2)});
  EXPECT_EQ(normalize(snap.bids), normalize({level(10000, 7), level(9999, 4)}));
  EXPECT_EQ(normalize(snap.asks), normalize({level(10001, 2)}));
}

// Every pattern of quantity, zero and below zero over five levels: the first,
// the last, several in a row, all of them. The bids take the pattern as it is
// and the asks take it reversed, over a book that was longer, shorter or empty.
TEST(DeltaBookReplayerTest, ASnapshotKeepsExactlyTheLevelsWithAQuantity)
{
  constexpr int kLevels = 5;
  constexpr int kPatterns = 3 * 3 * 3 * 3 * 3;
  for (const int64_t before : {0, 2, 5, 9})
  {
    for (int pattern = 0; pattern < kPatterns; ++pattern)
    {
      SCOPED_TRACE(::testing::Message() << "pattern " << pattern << ", " << before << " before");
      std::vector<BookLevel> oldBids;
      std::vector<BookLevel> oldAsks;
      for (int64_t i = 0; i < before; ++i)
      {
        oldBids.push_back(level(9990 - i, 70 + i));
        oldAsks.push_back(level(10010 + i, 80 + i));
      }

      std::vector<int64_t> quantities;
      for (int rest = pattern, i = 0; i < kLevels; ++i, rest /= 3)
      {
        quantities.push_back(rest % 3 == 0 ? i + 1 : (rest % 3 == 1 ? 0 : -i - 1));
      }
      std::vector<BookLevel> bids;
      std::vector<BookLevel> asks;
      Listed wantBids;
      Listed wantAsks;
      for (int i = 0; i < kLevels; ++i)
      {
        const int64_t bidQty = quantities[static_cast<size_t>(i)];
        const int64_t askQty = quantities[static_cast<size_t>(kLevels - 1 - i)];
        bids.push_back(level(10000 - i, bidQty));
        asks.push_back(level(10001 + i, askQty));
        if (bidQty > 0)
        {
          wantBids.emplace_back(10000 - i, bidQty);
        }
        if (askQty > 0)
        {
          wantAsks.emplace_back(10001 + i, askQty);
        }
      }

      DeltaBookReplayer rep;
      rep.update(0, 1, oldBids, oldAsks);
      const auto& snap = rep.update(0, 1, bids, asks);
      EXPECT_TRUE(snap.anchored);
      ASSERT_EQ(listed(snap.bids), wantBids);
      ASSERT_EQ(listed(snap.asks), wantAsks);
    }
  }
}

// A level without a quantity is skipped before its price is looked at, so it
// neither breaks the order nor hides that the order is broken.
TEST(DeltaBookReplayerTest, TheOrderOfASnapshotIsThatOfTheLevelsWithAQuantity)
{
  DeltaBookReplayer rep;

  const auto inOrder = rep.apply(
      0, 1, {level(9000, 0), level(10000, 1), level(10005, 0), level(9999, 2), level(9999, -1)},
      {level(10001, 1), level(9000, 0), level(10002, 2), level(10002, 0)});
  EXPECT_EQ(listed(inOrder.bids), (Listed{{10000, 1}, {9999, 2}}));
  EXPECT_EQ(listed(inOrder.asks), (Listed{{10001, 1}, {10002, 2}}));

  const auto broken = rep.apply(0, 1, {level(9998, 1), level(9000, 0), level(10000, 2)},
                                {level(10003, 1), level(20000, -1), level(10001, 2)});
  EXPECT_EQ(listed(broken.bids), (Listed{{10000, 2}, {9998, 1}}));
  EXPECT_EQ(listed(broken.asks), (Listed{{10001, 2}, {10003, 1}}));

  // Listed twice, next to each other and apart, with a level without a
  // quantity between the two: the last quantity counts, and a zero is none.
  const auto twice = rep.apply(
      0, 1, {level(10000, 5), level(10000, 0), level(10000, 6), level(9999, 1), level(9999, 0)},
      {level(10002, 1), level(10001, 2), level(10002, 3), level(10001, -4), level(10002, 4)});
  EXPECT_EQ(listed(twice.bids), (Listed{{10000, 6}, {9999, 1}}));
  EXPECT_EQ(listed(twice.asks), (Listed{{10001, 2}, {10002, 4}}));
}

TEST(DeltaBookReplayerTest, AnEmptySnapshotLeavesAnAnchoredEmptyBook)
{
  DeltaBookReplayer rep;
  rep.apply(0, 1, {level(10000, 5), level(9999, 4)}, {level(10001, 3), level(10002, 2)});

  const auto oneSide = rep.apply(0, 1, {}, {level(10003, 1)});
  EXPECT_TRUE(oneSide.anchored);
  EXPECT_EQ(listed(oneSide.bids), Listed{});
  EXPECT_EQ(listed(oneSide.asks), (Listed{{10003, 1}}));

  const auto empty = rep.apply(0, 1, {}, {});
  EXPECT_TRUE(empty.anchored);
  EXPECT_EQ(listed(empty.bids), Listed{});
  EXPECT_EQ(listed(empty.asks), Listed{});

  const auto merged = rep.apply(1, 1, {level(9998, 6)}, {level(10004, 7)});
  EXPECT_EQ(listed(merged.bids), (Listed{{9998, 6}}));
  EXPECT_EQ(listed(merged.asks), (Listed{{10004, 7}}));
}

// Snapshots of any size, in and out of order, with repeated prices and levels
// without a quantity, mixed with deltas over two symbols.
TEST(DeltaBookReplayerTest, MatchesAReferenceOverRandomSnapshotsAndDeltas)
{
  std::mt19937_64 rng(0xDE17AB00ull);
  const auto below = [&rng](int64_t n)
  { return static_cast<int64_t>(rng() % static_cast<uint64_t>(n)); };

  DeltaBookReplayer rep;
  std::map<uint32_t, ReferenceBook> reference;
  for (uint32_t symbol : {1u, 2u})
  {
    rep.update(0, symbol, {}, {});
  }

  for (int step = 0; step < 20000; ++step)
  {
    const auto symbol = static_cast<uint32_t>(below(2) + 1);
    const bool snapshot = below(3) != 0;
    const bool sorted = below(2) == 0;
    const int64_t noQuantity = below(4) * 30;  // percent of the levels
    const auto make = [&](bool bids)
    {
      std::vector<BookLevel> out;
      const int64_t count = below(4) == 0 ? below(3) : below(snapshot ? 24 : 6);
      for (int64_t i = 0; i < count; ++i)
      {
        const int64_t price = (sorted ? (bids ? -i : i) : below(20)) + 10000;
        out.push_back(level(price, below(100) < noQuantity ? -below(3) : below(50) + 1));
      }
      return out;
    };
    const auto bids = make(true);
    const auto asks = make(false);

    const auto& got = rep.update(snapshot ? 0 : 1, symbol, bids, asks);
    ReferenceBook& want = reference[symbol];
    ReferenceBook::apply(want.bids, snapshot, bids);
    ReferenceBook::apply(want.asks, snapshot, asks);
    ASSERT_TRUE(got.anchored) << "step " << step;
    ASSERT_EQ(listed(got.bids), Listed(want.bids.begin(), want.bids.end())) << "step " << step;
    ASSERT_EQ(listed(got.asks), Listed(want.asks.begin(), want.asks.end())) << "step " << step;
  }
}

// A spread or a power price can be below zero, and a side can cross it. The
// last book is as wide as a price can be: the difference of two does not fit.
TEST(DeltaBookReplayerTest, ASnapshotIsOrderedBelowZeroToo)
{
  constexpr int64_t kFar = int64_t{6'000'000'000'000'000'000};
  for (const auto& prices : {std::vector<int64_t>{2, 1, 0, -1, -2}, std::vector<int64_t>{-7, -8, -9},
                             std::vector<int64_t>{kFar, 5, -5, -kFar}})
  {
    for (const bool reversed : {false, true})
    {
      SCOPED_TRACE(::testing::Message() << ::testing::PrintToString(prices) << reversed);
      std::vector<BookLevel> down;
      for (const int64_t price : prices)
      {
        down.push_back(level(price, 10 + static_cast<int64_t>(down.size())));
      }
      std::vector<BookLevel> up(down.rbegin(), down.rend());

      DeltaBookReplayer rep;
      const auto& snap = rep.update(0, 1, reversed ? up : down, reversed ? down : up);
      EXPECT_EQ(listed(snap.bids), listed(down));
      EXPECT_EQ(listed(snap.asks), listed(up));
    }
  }
}

// A sort that does not keep the order of equal prices is only seen in a long
// book: a short one is sorted by insertion, which keeps it.
TEST(DeltaBookReplayerTest, TheLastQuantityOfAPriceCountsInALongBookToo)
{
  std::mt19937_64 rng(0x57AB1Eull);
  for (int round = 0; round < 50; ++round)
  {
    std::vector<BookLevel> levels;
    for (int64_t i = 0; i < 400; ++i)
    {
      levels.push_back(level(10000 + static_cast<int64_t>(rng() % 40), i + 1));
    }
    ReferenceBook want;
    ReferenceBook::apply(want.bids, true, levels);
    ReferenceBook::apply(want.asks, true, levels);

    DeltaBookReplayer rep;
    const auto& got = rep.update(0, 1, levels, levels);
    ASSERT_EQ(listed(got.bids), Listed(want.bids.begin(), want.bids.end())) << "round " << round;
    ASSERT_EQ(listed(got.asks), Listed(want.asks.begin(), want.asks.end())) << "round " << round;
  }
}
