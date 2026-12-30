/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/backtest/constant_product_curve.h"
#include "lrvx/connector/amm_dex_connector.h"
#include "lrvx/connector/reorg_safe_pool_feed.h"

#include <gtest/gtest.h>

#include <bit>
#include <cstdint>
#include <memory>
#include <vector>

using namespace lrvx;

namespace
{

u256 D(const char* s) { return u256::fromDec(s); }

AmmDexConnector makeConn(ConstantProductCurve& seed)
{
  return AmmDexConnector("amm", SymbolId{1}, seed, 0, 1, 18, 18, 1, D("1000000000000000000"));
}

const u256 R0 = D("1000000000000000000000");
const u256 R1 = D("2000000000000000000000");

// With no reorg, the live feed's working curve is exactly what a plain replay of the
// same deltas produces -- a strategy sees an identical book live and from a tape.
TEST(ReorgSafePoolFeedTest, NoReorgMatchesPlainReplay)
{
  ConstantProductCurve expected(R0, R1, 997, 1000);
  expected.applySwap(0, 1, D("5000000000000000000"));
  expected.applySwap(1, 0, D("3000000000000000000"));

  ConstantProductCurve seed(R0, R1, 997, 1000);
  AmmDexConnector conn = makeConn(seed);
  conn.setCallbacks([](const BookUpdateEvent&) {}, [](const TradeEvent&) {});
  ReorgSafePoolFeed feed(conn, std::make_unique<ConstantProductCurve>(R0, R1, 997, 1000));

  feed.onSwap(1, true, D("5000000000000000000"));
  feed.onSwap(2, false, D("3000000000000000000"));
  feed.finalize(2);

  ASSERT_NE(feed.curve(), nullptr);
  EXPECT_EQ(feed.curve()->balances()[0].toDec(), expected.balances()[0].toDec());
  EXPECT_EQ(feed.curve()->balances()[1].toDec(), expected.balances()[1].toDec());
  EXPECT_EQ(feed.pendingCount(), 0u);  // all finalised
}

// A reorg drops the optimistic swaps above the rolled-back height and rebuilds the
// working curve -- the state is as if those blocks never happened.
TEST(ReorgSafePoolFeedTest, ReorgDropsUnfinalizedSwaps)
{
  // The reference state after only the two surviving swaps (heights 1 and 2).
  ConstantProductCurve survived(R0, R1, 997, 1000);
  survived.applySwap(0, 1, D("5000000000000000000"));
  survived.applySwap(0, 1, D("1000000000000000000"));

  ConstantProductCurve seed(R0, R1, 997, 1000);
  AmmDexConnector conn = makeConn(seed);
  conn.setCallbacks([](const BookUpdateEvent&) {}, [](const TradeEvent&) {});
  ReorgSafePoolFeed feed(conn, std::make_unique<ConstantProductCurve>(R0, R1, 997, 1000));

  feed.onSwap(1, true, D("5000000000000000000"));
  feed.onSwap(2, true, D("1000000000000000000"));
  feed.onSwap(3, true, D("9000000000000000000"));  // block 3 will be reorged away
  EXPECT_EQ(feed.pendingCount(), 3u);

  feed.reorg(2);  // roll back to height 2: block 3 did not stick
  EXPECT_EQ(feed.pendingCount(), 2u);
  EXPECT_EQ(feed.curve()->balances()[0].toDec(), survived.balances()[0].toDec());
  EXPECT_EQ(feed.curve()->balances()[1].toDec(), survived.balances()[1].toDec());

  // A new block 3 then arrives with a different swap; the state follows the new fork.
  feed.onSwap(3, false, D("4000000000000000000"));
  ConstantProductCurve newFork(R0, R1, 997, 1000);
  newFork.applySwap(0, 1, D("5000000000000000000"));
  newFork.applySwap(0, 1, D("1000000000000000000"));
  newFork.applySwap(1, 0, D("4000000000000000000"));
  EXPECT_EQ(feed.curve()->balances()[0].toDec(), newFork.balances()[0].toDec());
}

// A finalised swap is irreversible: a reorg below the finalised height cannot drop it.
TEST(ReorgSafePoolFeedTest, FinalizedSwapsSurviveReorg)
{
  ConstantProductCurve seed(R0, R1, 997, 1000);
  AmmDexConnector conn = makeConn(seed);
  conn.setCallbacks([](const BookUpdateEvent&) {}, [](const TradeEvent&) {});
  ReorgSafePoolFeed feed(conn, std::make_unique<ConstantProductCurve>(R0, R1, 997, 1000));

  feed.onSwap(1, true, D("5000000000000000000"));
  feed.finalize(1);  // block 1 irreversible
  EXPECT_EQ(feed.pendingCount(), 0u);
  feed.onSwap(2, true, D("2000000000000000000"));

  feed.reorg(1);  // a reorg that would roll back to height 1 (block 2 dropped)
  EXPECT_EQ(feed.pendingCount(), 0u);

  // Only the finalised swap remains applied.
  ConstantProductCurve onlyFinal(R0, R1, 997, 1000);
  onlyFinal.applySwap(0, 1, D("5000000000000000000"));
  EXPECT_EQ(feed.curve()->balances()[0].toDec(), onlyFinal.balances()[0].toDec());
}

// What a strategy receives: the times of the trades and of the books, and the last best bid.
struct Received
{
  std::vector<int64_t> trades;
  std::vector<int64_t> books;
  double bid{0.0};

  void listen(AmmDexConnector& conn)
  {
    conn.setCallbacks(
        [this](const BookUpdateEvent& e)
        {
          books.push_back(std::bit_cast<int64_t>(e.update.exchangeTsNs));
          bid = e.update.bids.at(0).price.toDouble();
        },
        [this](const TradeEvent& e)
        { trades.push_back(std::bit_cast<int64_t>(e.trade.exchangeTsNs)); });
  }

  void clear()
  {
    trades.clear();
    books.clear();
  }
};

using Times = std::vector<int64_t>;

class ReorgEventsTest : public ::testing::Test
{
 protected:
  static std::unique_ptr<ConstantProductCurve> pool()
  {
    return std::make_unique<ConstantProductCurve>(R0, R1, 997, 1000);
  }

  // The best bid of a pool that got these swaps and no reorg.
  static double bidAfter(const std::vector<u256>& baseIn)
  {
    ConstantProductCurve curve(R0, R1, 997, 1000);
    for (const u256& amount : baseIn)
    {
      curve.applySwap(0, 1, amount);
    }
    AmmDexConnector conn = makeConn(curve);
    Received received;
    received.listen(conn);
    conn.republish(0);
    return received.bid;
  }

  void SetUp() override
  {
    _received.listen(_conn);
    _feed.onSwap(100, true, TEN, 1000);
    _feed.onSwap(101, true, TEN, 2000);
    _feed.onSwap(102, true, TEN, 3000);
    ASSERT_EQ(_received.trades, (Times{1000, 2000, 3000}));
    _received.clear();
  }

  const u256 TEN = D("10000000000000000000");
  ConstantProductCurve _seed{R0, R1, 997, 1000};
  AmmDexConnector _conn = makeConn(_seed);
  Received _received;
  ReorgSafePoolFeed _feed{_conn, pool()};
};

TEST_F(ReorgEventsTest, SomeSwapsRemain)
{
  _feed.reorg(101);
  EXPECT_EQ(_received.trades, Times{});
  EXPECT_EQ(_received.books, Times{3000});  // the last swap the feed has seen
  EXPECT_DOUBLE_EQ(_received.bid, bidAfter({TEN, TEN}));
}

TEST_F(ReorgEventsTest, NoSwapRemains)
{
  _feed.reorg(99, 3500);
  EXPECT_EQ(_received.trades, Times{});
  EXPECT_EQ(_received.books, Times{3500});
  EXPECT_DOUBLE_EQ(_received.bid, bidAfter({}));
}

TEST_F(ReorgEventsTest, OnlyFinalizedSwapsRemain)
{
  _feed.finalize(100);
  _received.clear();
  _feed.reorg(100);
  EXPECT_EQ(_received.trades, Times{});
  EXPECT_EQ(_received.books, Times{3000});
  EXPECT_DOUBLE_EQ(_received.bid, bidAfter({TEN}));
}

TEST_F(ReorgEventsTest, NothingToRemove)
{
  _feed.reorg(102, 3500);
  EXPECT_EQ(_received.trades, Times{});
  EXPECT_EQ(_received.books, Times{});
  EXPECT_EQ(_feed.pendingCount(), 3u);

  _feed.reorg(99);
  _received.clear();
  _feed.reorg(99);  // the same reorg again
  EXPECT_EQ(_received.books, Times{});
}

TEST_F(ReorgEventsTest, SwapAfterReorg)
{
  _feed.reorg(101, 3500);
  _received.clear();
  _feed.onSwap(102, true, TEN + TEN, 4000);
  EXPECT_EQ(_received.trades, Times{4000});
  EXPECT_EQ(_received.books, Times{4000});
  EXPECT_DOUBLE_EQ(_received.bid, bidAfter({TEN, TEN, TEN + TEN}));

  _feed.reorg(101);
  EXPECT_EQ(_received.trades, Times{4000});
  EXPECT_EQ(_received.books, (Times{4000, 4000}));
  EXPECT_DOUBLE_EQ(_received.bid, bidAfter({TEN, TEN}));
}

}  // namespace
