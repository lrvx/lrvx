/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/replay/pool_state_tape.h"

#include "lrvx/connector/reorg_safe_pool_feed.h"

#include "lrvx/backtest/concentrated_liquidity_curve.h"
#include "lrvx/backtest/constant_product_curve.h"
#include "lrvx/backtest/cryptoswap_curve.h"
#include "lrvx/backtest/meteora_dlmm_curve.h"
#include "lrvx/backtest/stableswap_curve.h"
#include "lrvx/backtest/weighted_curve.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

using namespace lrvx;

namespace
{

u256 D(const char* s) { return u256::fromDec(s); }

AmmDexConnector makeConnector(INTokenCurve& seed)
{
  return AmmDexConnector("amm", SymbolId{1}, seed, 0, 1, 18, 18, 1, D("1000000000000000000"));
}

// Write a descriptor + checkpoint + swaps + a matching checkpoint, then replay:
// the deltas reconstruct the exact state through the curve, the connector emits the
// trades, and the drift check passes because the final checkpoint matches.
TEST(PoolStateTapeTest, RoundTripReconstructsState)
{
  const u256 r0 = D("1000000000000000000000");
  const u256 r1 = D("2000000000000000000000");
  const u256 a1 = D("5000000000000000000");  // base -> quote
  const u256 a2 = D("3000000000000000000");  // quote -> base

  // Independently apply the swaps to get the expected final reserves.
  ConstantProductCurve expected(r0, r1, 997, 1000);
  expected.applySwap(0, 1, a1);
  expected.applySwap(1, 0, a2);
  const u256 f0 = expected.balances()[0];
  const u256 f1 = expected.balances()[1];

  std::vector<uint8_t> tape;
  PoolStateWriter w(tape);
  w.descriptorConstantProduct(997, 1000, 18, 18);
  w.checkpoint(100, r0, r1);
  w.swap(200, true, a1);
  w.swap(300, false, a2);
  w.checkpoint(400, f0, f1);  // matches the replayed state -> no drift

  ConstantProductCurve seed(r0, r1, 997, 1000);
  AmmDexConnector conn = makeConnector(seed);
  int trades = 0, books = 0;
  conn.setCallbacks([&](const BookUpdateEvent&)
                    { ++books; },
                    [&](const TradeEvent&)
                    { ++trades; });

  PoolStateReplay replay(conn);
  replay.run(tape);

  EXPECT_EQ(replay.driftCount(), 0u);
  EXPECT_EQ(trades, 2);  // the two swaps
  EXPECT_GT(books, 0);   // checkpoints + swaps republish the book
  ASSERT_NE(replay.curve(), nullptr);
  EXPECT_EQ(replay.curve()->balances()[0].toDec(), f0.toDec());
  EXPECT_EQ(replay.curve()->balances()[1].toDec(), f1.toDec());
}

// The same delta-log replay works for a concentrated-liquidity venue: the
// checkpoint carries the sqrt price, liquidity, and tick array; a swap that crosses
// an initialized tick is reconstructed through the exact v3 curve; and the closing
// checkpoint matches the replayed sqrt-price / liquidity state, so no drift. This is
// the venue-shaped checkpoint and the generic balances() drift check.
TEST(PoolStateTapeTest, ClmmRoundTripCrossesTick)
{
  const u256 q96 = D("79228162514264337593543950336");
  const u256 sqrt0 = q96;                      // price 1.0
  const u256 L0 = D("1000000000000000000");    // 1e18
  const u256 amtIn = D("300000000000000000");  // token0 in, crosses the tick below
  std::vector<ClTick> ticks{{D("71305346262837903834189555302"), i256(D("500000000000000000"))}};

  // Independently apply the swap to get the expected post-state.
  ConcentratedLiquidityCurve expected(sqrt0, L0, 3000, ticks);
  const u256 outExpected = expected.amountOut(0, 1, amtIn);
  expected.applySwap(0, 1, amtIn);
  const u256 sqrt1 = expected.sqrtPrice();
  const u256 L1 = expected.liquidity();

  std::vector<uint8_t> tape;
  PoolStateWriter w(tape);
  w.descriptorClmm(PoolVenue::UniswapV3, 3000, 18, 18);
  w.checkpointClmm(100, sqrt0, L0, ticks);
  w.swap(200, true, amtIn);                 // token0 (base) in
  w.checkpointClmm(300, sqrt1, L1, ticks);  // matches replayed state -> no drift

  ConcentratedLiquidityCurve seed(sqrt0, L0, 3000, ticks);
  AmmDexConnector conn = makeConnector(seed);
  int trades = 0;
  conn.setCallbacks([](const BookUpdateEvent&) {}, [&](const TradeEvent&)
                    { ++trades; });

  PoolStateReplay replay(conn);
  replay.run(tape);

  EXPECT_EQ(replay.driftCount(), 0u);
  EXPECT_EQ(trades, 1);
  ASSERT_NE(replay.curve(), nullptr);
  const auto* cl = dynamic_cast<const ConcentratedLiquidityCurve*>(replay.curve());
  ASSERT_NE(cl, nullptr);
  EXPECT_EQ(cl->sqrtPrice().toDec(), sqrt1.toDec());
  EXPECT_EQ(cl->liquidity().toDec(), L1.toDec());
  // The cross-tick swap output is non-trivial (matches the curve's own quote).
  EXPECT_EQ(outExpected.toDec(), "213772620630911997");
}

// A checkpoint that disagrees with the replayed state is caught as drift, not
// silently carried -- the correctness guarantee for an unobserved mutation.
TEST(PoolStateTapeTest, MismatchedCheckpointIsDrift)
{
  const u256 r0 = D("1000000000000000000000");
  const u256 r1 = D("2000000000000000000000");

  std::vector<uint8_t> tape;
  PoolStateWriter w(tape);
  w.descriptorConstantProduct(997, 1000, 18, 18);
  w.checkpoint(100, r0, r1);
  w.swap(200, true, D("5000000000000000000"));
  // A checkpoint that does NOT match the post-swap state (a mutation we did not see).
  w.checkpoint(300, r0, r1);

  ConstantProductCurve seed(r0, r1, 997, 1000);
  AmmDexConnector conn = makeConnector(seed);
  conn.setCallbacks([](const BookUpdateEvent&) {}, [](const TradeEvent&) {});

  PoolStateReplay replay(conn);
  replay.run(tape);
  EXPECT_EQ(replay.driftCount(), 1u);  // caught and re-anchored
}

// A balances-shaped venue round-trips: the descriptor carries the StableSwap
// parameters, a checkpoint carries the full 3-coin balance vector, and an n-token
// SwapDelta names its (i, j) pair. The (0,1) swap is the connector's pair and
// prints a trade; the (1,2) swap is off-pair -- the shared state still moves and
// the book republishes, but no trade prints on this symbol. The closing checkpoint
// matches the replayed balances across all three coins, so no drift.
TEST(PoolStateTapeTest, StableSwapRoundTripOffPairSwapMovesState)
{
  const std::vector<u256> rates{u256::pow10(18), u256::pow10(30), u256::pow10(30)};
  const u256 fee = D("1500000");
  const std::vector<u256> bal{D("50000000000000000000000000"),  // 50M DAI
                              D("50000000000000"),              // 50M USDC
                              D("50000000000000")};             // 50M USDT
  const u256 dxPair = D("1000000000000000000000000");           // 1M DAI -> USDC
  const u256 dxOff = D("2000000000000");                        // 2M USDC -> USDT

  const u256 adminRate = u256::pow10(10);  // 100% admin fee (3pool)
  StableSwapCurve expected(bal, rates, 4000, fee, adminRate);
  expected.applySwap(0, 1, dxPair);
  expected.applySwap(1, 2, dxOff);

  std::vector<uint8_t> tape;
  PoolStateWriter w(tape);
  w.descriptorStableSwap(rates, 4000, fee, adminRate, 18, 6);
  w.checkpointBalances(100, bal);
  w.swapN(200, 0, 1, dxPair);
  w.swapN(300, 1, 2, dxOff);
  w.checkpointBalances(400, expected.balances());

  StableSwapCurve seed(bal, rates, 4000, fee, adminRate);
  AmmDexConnector conn("amm", SymbolId{1}, seed, 0, 1, 18, 6, 1, D("1000000000000000000"));
  int trades = 0;
  conn.setCallbacks([](const BookUpdateEvent&) {}, [&](const TradeEvent&)
                    { ++trades; });

  PoolStateReplay replay(conn);
  replay.run(tape);

  EXPECT_EQ(replay.driftCount(), 0u);
  EXPECT_EQ(trades, 1);  // the off-pair swap moves state without a trade print
  ASSERT_NE(replay.curve(), nullptr);
  for (std::size_t k = 0; k < 3; ++k)
  {
    EXPECT_EQ(replay.curve()->balances()[k].toDec(), expected.balances()[k].toDec());
  }
}

// A weighted venue replays through the directional SwapDelta: the 80/20 pool's
// exact Balancer math reconstructs the post-state, and the balances-shaped
// checkpoint anchors it.
TEST(PoolStateTapeTest, WeightedRoundTripDirectionalSwap)
{
  const std::vector<u256> sf{u256::pow10(18), u256::pow10(18)};
  const std::vector<u256> weights{D("800000000000000000"), D("200000000000000000")};
  const u256 fee = D("10000000000000000");
  const std::vector<u256> bal{D("1000000000000000000000000"), D("1000000000000000000000")};
  const u256 dx = D("10000000000000000000000");  // BAL -> WETH

  WeightedCurve expected(bal, sf, weights, fee);
  expected.applySwap(0, 1, dx);

  std::vector<uint8_t> tape;
  PoolStateWriter w(tape);
  w.descriptorWeighted(sf, weights, fee, 18, 18);
  w.checkpointBalances(100, bal);
  w.swap(200, true, dx);
  w.checkpointBalances(300, expected.balances());

  WeightedCurve seed(bal, sf, weights, fee);
  AmmDexConnector conn = makeConnector(seed);
  int trades = 0;
  conn.setCallbacks([](const BookUpdateEvent&) {}, [&](const TradeEvent&)
                    { ++trades; });

  PoolStateReplay replay(conn);
  replay.run(tape);

  EXPECT_EQ(replay.driftCount(), 0u);
  EXPECT_EQ(trades, 1);
  ASSERT_NE(replay.curve(), nullptr);
  EXPECT_EQ(replay.curve()->balances()[0].toDec(), expected.balances()[0].toDec());
  EXPECT_EQ(replay.curve()->balances()[1].toDec(), expected.balances()[1].toDec());
}

// A cryptoswap venue carries its price scale in the checkpoint -- it is state the
// chain repegs, not a static parameter -- and the replayed curve quotes with the
// re-anchored scale. Tricrypto snapshot parameters, USDT/WBTC as the pair.
TEST(PoolStateTapeTest, CryptoswapRoundTripReanchorsPriceScale)
{
  const std::vector<u256> bal{D("3142759669571"), D("5014135703"),
                              D("1929303558813993742375")};
  const std::vector<u256> prec{u256::pow10(12), u256::pow10(10), u256(1)};
  const std::vector<u256> scale{D("61120002629999063359445"), D("1581037626232863066025")};
  const u256 gamma = D("11809167828997");
  const u256 midFee = D("3000000"), outFee = D("30000000"), feeGamma = D("500000000000000");
  const u256 dx = D("10000000000");  // 10,000 USDT -> WBTC

  CryptoswapCurve expected(bal, prec, scale, 1707629, gamma, midFee, outFee, feeGamma);
  expected.applySwap(0, 1, dx);

  std::vector<uint8_t> tape;
  PoolStateWriter w(tape);
  w.descriptorCryptoswap(prec, 1707629, gamma, midFee, outFee, feeGamma, 6, 8);
  w.checkpointCryptoswap(100, bal, scale);
  w.swapN(200, 0, 1, dx);
  w.checkpointCryptoswap(300, expected.balances(), scale);

  CryptoswapCurve seed(bal, prec, scale, 1707629, gamma, midFee, outFee, feeGamma);
  AmmDexConnector conn("amm", SymbolId{1}, seed, 0, 1, 6, 8, 1, D("1000000"));
  int trades = 0;
  conn.setCallbacks([](const BookUpdateEvent&) {}, [&](const TradeEvent&)
                    { ++trades; });

  PoolStateReplay replay(conn);
  replay.run(tape);

  EXPECT_EQ(replay.driftCount(), 0u);
  EXPECT_EQ(trades, 1);
  ASSERT_NE(replay.curve(), nullptr);
  const auto* cs = dynamic_cast<const CryptoswapCurve*>(replay.curve());
  ASSERT_NE(cs, nullptr);
  EXPECT_EQ(cs->priceScale()[0].toDec(), scale[0].toDec());
  for (std::size_t k = 0; k < 3; ++k)
  {
    EXPECT_EQ(cs->balances()[k].toDec(), expected.balances()[k].toDec());
  }
}

// A Meteora DLMM venue: the checkpoint carries the bin book and volatility state,
// a swap walks bins through the exact Liquidity Book math (moving the active bin
// and the bin reserves), and the closing checkpoint -- captured off the expected
// post-state -- matches, so no drift.
TEST(PoolStateTapeTest, DlmmRoundTripWalksBins)
{
  DlmmFeeParams params;
  params.baseFactor = 10000;
  params.baseFeePowerFactor = 0;
  params.variableFeeControl = 40000;
  params.filterPeriod = 30;
  params.decayPeriod = 600;
  params.reductionFactor = 5000;
  params.maxVolatilityAccumulator = 350000;
  std::vector<DlmmBin> bins;
  for (int32_t i = -3; i <= 3; ++i)
  {
    bins.push_back({i, D("1000000000"), D("1000000000")});
  }
  const u256 amtIn = D("2500000000");  // X in, crosses several bins downward

  MeteoraDlmmCurve expected(0, 10, bins, params, DlmmVolatility{}, 1000000);
  const u256 outExpected = expected.amountOut(0, 1, amtIn);
  expected.applySwap(0, 1, amtIn);
  EXPECT_LT(expected.activeId(), 0);  // the X-in walk moved the active bin down

  std::vector<uint8_t> tape;
  PoolStateWriter w(tape);
  w.descriptorDlmm(10, params, 9, 9);
  w.checkpointDlmm(100, 0, 1000000, DlmmVolatility{}, bins);
  w.swap(200, true, amtIn);
  w.checkpointDlmm(300, expected.activeId(), expected.timestamp(), expected.volatility(),
                   expected.bins());

  MeteoraDlmmCurve seed(0, 10, bins, params, DlmmVolatility{}, 1000000);
  AmmDexConnector conn("amm", SymbolId{1}, seed, 0, 1, 9, 9, 1, D("1000000000"));
  int trades = 0;
  conn.setCallbacks([](const BookUpdateEvent&) {}, [&](const TradeEvent&)
                    { ++trades; });

  PoolStateReplay replay(conn);
  replay.run(tape);

  EXPECT_EQ(replay.driftCount(), 0u);
  EXPECT_EQ(trades, 1);
  ASSERT_NE(replay.curve(), nullptr);
  const auto* dlmm = dynamic_cast<const MeteoraDlmmCurve*>(replay.curve());
  ASSERT_NE(dlmm, nullptr);
  EXPECT_EQ(dlmm->activeId(), expected.activeId());
  EXPECT_EQ(dlmm->balances()[0].toDec(), expected.balances()[0].toDec());
  EXPECT_EQ(dlmm->balances()[1].toDec(), expected.balances()[1].toDec());
  EXPECT_EQ(outExpected.toDec(), "2495496549");  // the program-reference output
}

// A balances-shaped checkpoint that disagrees with the replayed state is drift,
// the same guarantee the two-reserve venues have.
TEST(PoolStateTapeTest, StableSwapMismatchedCheckpointIsDrift)
{
  const std::vector<u256> rates{u256::pow10(18), u256::pow10(30), u256::pow10(30)};
  const u256 fee = D("1500000");
  const std::vector<u256> bal{D("50000000000000000000000000"), D("50000000000000"),
                              D("50000000000000")};

  std::vector<uint8_t> tape;
  PoolStateWriter w(tape);
  w.descriptorStableSwap(rates, 4000, fee, u256(0), 18, 6);
  w.checkpointBalances(100, bal);
  w.swapN(200, 0, 1, D("1000000000000000000000000"));
  w.checkpointBalances(300, bal);  // does NOT match the post-swap state

  StableSwapCurve seed(bal, rates, 4000, fee, u256(0));
  AmmDexConnector conn("amm", SymbolId{1}, seed, 0, 1, 18, 6, 1, D("1000000000000000000"));
  conn.setCallbacks([](const BookUpdateEvent&) {}, [](const TradeEvent&) {});

  PoolStateReplay replay(conn);
  replay.run(tape);
  EXPECT_EQ(replay.driftCount(), 1u);
}

// An unknown record type is skipped via its length frame (forward compatibility).
TEST(PoolStateTapeTest, UnknownRecordSkipped)
{
  const u256 r0 = D("1000000000000000000000");
  const u256 r1 = D("2000000000000000000000");
  std::vector<uint8_t> tape;
  PoolStateWriter w(tape);
  w.descriptorConstantProduct(997, 1000, 18, 18);
  w.checkpoint(100, r0, r1);
  // Hand-write an unknown record type 99 with a 5-byte payload.
  tape.push_back(99);
  for (int i = 7; i >= 0; --i)
  {
    tape.push_back(static_cast<uint8_t>(static_cast<uint64_t>(5) >> (i * 8)));
  }
  for (int i = 0; i < 5; ++i)
  {
    tape.push_back(0xAB);
  }
  w.swap(200, true, D("5000000000000000000"));

  ConstantProductCurve seed(r0, r1, 997, 1000);
  AmmDexConnector conn = makeConnector(seed);
  int trades = 0;
  conn.setCallbacks([](const BookUpdateEvent&) {}, [&](const TradeEvent&)
                    { ++trades; });
  PoolStateReplay replay(conn);
  replay.run(tape);  // must not throw or desync on the unknown record
  EXPECT_EQ(trades, 1);
}

TEST(PoolStateTapeTest, RejectsTrailingCheckpointBytes)
{
  std::vector<uint8_t> tape;
  PoolStateWriter w(tape);
  w.descriptorConstantProduct(997, 1000, 18, 6);
  w.checkpointClmm(1, D("79228162514264337593543950336"), u256::pow10(22), {});
  ConstantProductCurve seed(u256(1), u256(1), 1, 1);
  auto conn = makeConnector(seed);
  PoolStateReplay replay(conn);
  EXPECT_THROW(replay.run(tape), std::runtime_error);
  EXPECT_EQ(replay.curve(), nullptr);
}

// Several venues share the same wire format. Exercise each descriptor against
// every checkpoint shape, including records that have a valid but shorter prefix.
TEST(PoolStateTapeTest, CheckpointShapesAndRecordLengths)
{
  using Record = std::vector<uint8_t>;
  Record cp, ray, uni, orca, clmm, stable, weighted, crypto, meteora;
  const auto unit = u256::pow10(18);
  PoolStateWriter(cp).descriptorConstantProduct(997, 1000, 18, 18);
  PoolStateWriter(ray).descriptorRaydiumCp(2500, 0, true, 18, 18);
  PoolStateWriter(uni).descriptorClmm(PoolVenue::UniswapV3, 3000, 18, 18);
  PoolStateWriter(orca).descriptorClmm(PoolVenue::OrcaWhirlpool, 3000, 18, 18);
  PoolStateWriter(clmm).descriptorClmm(PoolVenue::RaydiumClmm, 3000, 18, 18);
  PoolStateWriter(stable).descriptorStableSwap({unit, unit}, 4000, u256(1500000), u256(0), 18, 18);
  PoolStateWriter(weighted).descriptorWeighted({unit, unit}, {unit / u256(2), unit / u256(2)},
                                               u256::pow10(16), 18, 18);
  PoolStateWriter(crypto).descriptorCryptoswap({u256::pow10(12), u256::pow10(10), u256(1)},
                                               1707629, D("11809167828997"), u256(3000000),
                                               u256(30000000), D("500000000000000"), 6, 8);
  PoolStateWriter(meteora).descriptorDlmm(10, DlmmFeeParams{}, 9, 9);

  Record reserves, ticks, balances, scale, bins;
  PoolStateWriter(reserves).checkpoint(1, unit, unit);
  PoolStateWriter(ticks).checkpointClmm(1, D("79228162514264337593543950336"), unit,
                                        {{D("71305346262837903834189555302"), i256(1)}});
  PoolStateWriter(balances).checkpointBalances(1, {unit, unit});
  PoolStateWriter(scale).checkpointCryptoswap(1, {D("3142759669571"), D("5014135703"), D("1929303558813993742375")},
                                              {D("61120002629999063359445"), D("1581037626232863066025")});
  PoolStateWriter(bins).checkpointDlmm(1, 0, 1, DlmmVolatility{}, {{0, unit, unit}});

  constexpr std::size_t header = 1 + 8;
  auto checkPrefixes = [](PoolStateReplay& replay, const Record& full,
                          std::size_t allowedLegacySize = 0)
  {
    for (std::size_t size = header; size < full.size(); ++size)
    {
      if (allowedLegacySize != 0 && size == allowedLegacySize)
      {
        continue;
      }
      SCOPED_TRACE(size);
      Record partial{full.front()};
      pool_tape_detail::putU64(partial, size - header);
      partial.insert(partial.end(), full.begin() + header, full.begin() + size);
      EXPECT_THROW(replay.run(partial), std::runtime_error);
    }
  };

  struct Venue
  {
    const Record& descriptor;
    const Record& checkpoint;
    std::size_t legacyDescriptorSize{0};
  };
  const Venue venues[] = {
      {cp, reserves},
      {ray, reserves},
      {uni, ticks},
      {orca, ticks},
      {clmm, ticks},
      {stable, balances, stable.size() - 32},
      {weighted, balances},
      {crypto, scale},
      {meteora, bins},
  };
  for (const auto& venue : venues)
  {
    SCOPED_TRACE(static_cast<int>(venue.descriptor[header]));
    ConstantProductCurve seed(unit, unit, 1, 1);
    AmmDexConnector conn("amm", SymbolId{1}, seed, 0, 1, 18, 18, 0, u256(1));
    PoolStateReplay replay(conn);
    checkPrefixes(replay, venue.descriptor, venue.legacyDescriptorSize);
    replay.run(venue.descriptor);
    checkPrefixes(replay, venue.checkpoint);
    for (std::size_t cut = 1; cut < venue.checkpoint.size(); ++cut)
    {
      SCOPED_TRACE(cut);
      Record truncated(venue.checkpoint.begin(), venue.checkpoint.begin() + cut);
      EXPECT_THROW(replay.run(truncated), std::runtime_error);
    }
    for (const auto* record : {&reserves, &ticks, &balances, &scale, &bins})
    {
      if (record != &venue.checkpoint)
      {
        EXPECT_THROW(replay.run(*record), std::runtime_error);
      }
    }
    EXPECT_EQ(replay.curve(), nullptr);
    EXPECT_NO_THROW(replay.run(venue.checkpoint));
    EXPECT_NE(replay.curve(), nullptr);
  }
}

TEST(PoolStateTapeTest, DescriptorExtensionsAndUnknownVenues)
{
  std::vector<uint8_t> tape;
  PoolStateWriter w(tape);
  w.descriptorConstantProduct(997, 1000, 18, 18);
  ++tape[8];  // Extend this short descriptor by one byte.
  tape.push_back(1);
  w.checkpoint(1, u256::pow10(18), u256::pow10(18));
  ConstantProductCurve seed(u256(1), u256(1), 1, 1);
  auto conn = makeConnector(seed);
  PoolStateReplay replay(conn);
  EXPECT_NO_THROW(replay.run(tape));
  tape[9] = 99;
  EXPECT_THROW(replay.run(tape), std::runtime_error);
}

TEST(PoolStateTapeTest, RejectsInconsistentBalanceCount)
{
  std::vector<uint8_t> tape;
  PoolStateWriter w(tape);
  const auto unit = u256::pow10(18);
  w.descriptorStableSwap({unit, unit, unit}, 4000, u256(1500000), u256(0), 18, 18);
  w.checkpointBalances(1, {unit, unit});
  ConstantProductCurve seed(unit, unit, 1, 1);
  auto conn = makeConnector(seed);
  PoolStateReplay replay(conn);
  EXPECT_THROW(replay.run(tape), std::runtime_error);
  EXPECT_EQ(replay.curve(), nullptr);
}

// Legacy StableSwap descriptors written without the trailing adminRate field
// still open and default adminRate to 0.
TEST(PoolStateTapeTest, StableSwapLegacyDescriptorDefaultsAdminRateToZero)
{
  const std::vector<u256> rates{u256::pow10(18), u256::pow10(30), u256::pow10(30)};
  const u256 fee = D("1500000");
  const std::vector<u256> bal{D("50000000000000000000000000"), D("50000000000000"),
                              D("50000000000000")};
  const u256 dx = D("1000000000000000000000000");
  StableSwapCurve expected(bal, rates, 4000, fee, u256(0));
  expected.applySwap(0, 1, dx);

  std::vector<uint8_t> legacy;
  {
    using namespace pool_tape_detail;
    std::vector<uint8_t> p;
    putU8(p, static_cast<uint8_t>(PoolVenue::StableSwap));
    putU8(p, 18);
    putU8(p, 6);
    putU64(p, rates.size());
    putU256Vec(p, rates);
    putU64(p, 4000);
    putU256(p, fee);
    putU8(legacy, static_cast<uint8_t>(PoolRecord::Descriptor));
    putU64(legacy, p.size());
    legacy.insert(legacy.end(), p.begin(), p.end());
  }
  PoolStateWriter w(legacy);
  w.checkpointBalances(100, bal);
  w.swapN(200, 0, 1, dx);
  w.checkpointBalances(300, expected.balances());

  StableSwapCurve seed(bal, rates, 4000, fee, u256::pow10(10));
  AmmDexConnector conn("amm", SymbolId{1}, seed, 0, 1, 18, 6, 1, D("1000000000000000000"));
  conn.setCallbacks([](const BookUpdateEvent&) {}, [](const TradeEvent&) {});
  PoolStateReplay replay(conn);
  replay.run(legacy);
  EXPECT_EQ(replay.driftCount(), 0u);
  ASSERT_NE(replay.curve(), nullptr);
  EXPECT_EQ(replay.curve()->balances()[1].toDec(), expected.balances()[1].toDec());
}

TEST(PoolStateTapeTest, CountsEarlySwapsAndRejectsBadPairs)
{
  std::vector<uint8_t> tape;
  PoolStateWriter w(tape);
  const auto unit = u256::pow10(18);
  w.descriptorConstantProduct(997, 1000, 18, 18);
  w.swap(1, true, u256(1));
  w.checkpoint(2, unit, unit);
  ConstantProductCurve seed(unit, unit, 1, 1);
  AmmDexConnector bad("amm", SymbolId{1}, seed, 0, 2, 18, 18, 1, unit);
  EXPECT_THROW(PoolStateReplay(bad).run(tape), std::invalid_argument);
  auto conn = makeConnector(seed);
  PoolStateReplay replay(conn);
  replay.run(tape);
  EXPECT_EQ(replay.skippedCount(), 1u);
  tape.clear();
  w.swapN(3, 1, 1, u256(1));
  EXPECT_THROW(replay.run(tape), std::invalid_argument);
  tape.clear();
  w.swapN(4, 2, 0, u256(1));
  EXPECT_THROW(replay.run(tape), std::invalid_argument);
  tape.clear();
  w.swap(5, true, u256(1));
  --tape[8];
  tape.pop_back();
  EXPECT_THROW(replay.run(tape), std::runtime_error);
  EXPECT_EQ(replay.curve()->balances(), (std::vector<u256>{unit, unit}));
}

// Issue #1086: a DLMM checkpoint with high volatility followed by a swap an hour
// later must decay volatility using the swap's timestamp (trade price 0.9975, not
// the stale 0.9875).
TEST(PoolStateTapeTest, DlmmTapeDecaysVolatilityAfterOneHour)
{
  DlmmFeeParams params;
  params.baseFactor = 10000;
  params.baseFeePowerFactor = 0;
  params.variableFeeControl = 40000;
  params.filterPeriod = 30;
  params.decayPeriod = 600;
  params.reductionFactor = 5000;
  params.maxVolatilityAccumulator = 350000;

  std::vector<DlmmBin> bins;
  for (int32_t id = -10; id <= 10; ++id)
  {
    bins.push_back({id, D("1000000000"), D("1000000000")});
  }

  const uint64_t checkpointTs = 1798611600;
  DlmmVolatility vol;
  vol.indexReference = 20;
  vol.volatilityAccumulator = 200000;
  vol.lastUpdateTimestamp = checkpointTs;

  std::vector<uint8_t> tape;
  PoolStateWriter w(tape);
  w.descriptorDlmm(25, params, 9, 9);
  w.checkpointDlmm(static_cast<int64_t>(checkpointTs) * 1000000000LL, 0, checkpointTs, vol, bins);
  w.swap(static_cast<int64_t>(checkpointTs + 3600) * 1000000000LL, true, D("500000000"));

  MeteoraDlmmCurve seed(0, 25, bins, params, DlmmVolatility{}, 0);
  AmmDexConnector conn("amm", SymbolId{1}, seed, 0, 1, 9, 9, 1, D("1000000000"));
  double tradePrice = 0.0;
  int trades = 0;
  conn.setCallbacks([](const BookUpdateEvent&) {},
                    [&](const TradeEvent& t)
                    {
                      tradePrice = t.trade.price.toDouble();
                      ++trades;
                    });

  PoolStateReplay replay(conn);
  replay.run(tape);

  EXPECT_EQ(trades, 1);
  EXPECT_NEAR(tradePrice, 0.9975, 1e-9);
  const auto* dlmm = dynamic_cast<const MeteoraDlmmCurve*>(replay.curve());
  ASSERT_NE(dlmm, nullptr);
  EXPECT_EQ(dlmm->timestamp(), checkpointTs + 3600);
  EXPECT_EQ(dlmm->volatility().volatilityAccumulator, 0u);
  EXPECT_EQ(dlmm->volatility().volatilityReference, 0u);
}

// The same timestamped DLMM swap sequence produces the exact same pool state
// through AmmDexConnector, PoolStateReplay, and ReorgSafePoolFeed (both after
// finalize and after a reorg that drops a tentative swap).
TEST(PoolStateTapeTest, DlmmSwapTimeParityAcrossConnectorTapeAndReorgFeed)
{
  DlmmFeeParams params;
  params.baseFactor = 10000;
  params.baseFeePowerFactor = 0;
  params.variableFeeControl = 40000;
  params.filterPeriod = 30;
  params.decayPeriod = 600;
  params.reductionFactor = 5000;
  params.maxVolatilityAccumulator = 350000;

  std::vector<DlmmBin> bins;
  for (int32_t id = -40; id <= 40; ++id)
  {
    bins.push_back({id, D("1000000000"), D("1000000000")});
  }

  const uint64_t t0 = 1798611600;
  DlmmVolatility initVol;
  initVol.lastUpdateTimestamp = t0 - 100;

  struct Step
  {
    uint64_t height;
    uint64_t tsSec;
    bool baseForQuote;
    const char* amountIn;
  };
  const Step steps[] = {
      {10, t0, true, "5000000000"},
      {11, t0, true, "5000000000"},
      {12, t0 + 120, false, "200000000"},
      {13, t0 + 180, true, "3000000000"},
      {14, t0 + 900, false, "1500000000"},
  };

  auto noopCallbacks = [](AmmDexConnector& c)
  { c.setCallbacks([](const BookUpdateEvent&) {}, [](const TradeEvent&) {}); };

  // 1. Direct AmmDexConnector
  MeteoraDlmmCurve directCurve(0, 25, bins, params, initVol, t0);
  AmmDexConnector directConn("amm", SymbolId{1}, directCurve, 0, 1, 9, 9, 1, D("1000000000"));
  noopCallbacks(directConn);
  for (const auto& s : steps)
  {
    directConn.onSwap(D(s.amountIn), s.baseForQuote, static_cast<int64_t>(s.tsSec) * 1000000000LL);
  }
  // Non-positive tsNs must not change the curve's clock.
  directConn.onSwap(u256(0), true, 0);
  directConn.onSwap(u256(0), true, -5000000000LL);
  EXPECT_EQ(directCurve.timestamp(), t0 + 900);

  // 2. PoolStateReplay (tape)
  std::vector<uint8_t> tape;
  PoolStateWriter w(tape);
  w.descriptorDlmm(25, params, 9, 9);
  w.checkpointDlmm(static_cast<int64_t>(t0) * 1000000000LL, 0, t0, initVol, bins);
  for (const auto& s : steps)
  {
    w.swap(static_cast<int64_t>(s.tsSec) * 1000000000LL, s.baseForQuote, D(s.amountIn));
  }
  MeteoraDlmmCurve tapeSeed(0, 25, bins, params, DlmmVolatility{}, 0);
  AmmDexConnector tapeConn("amm", SymbolId{1}, tapeSeed, 0, 1, 9, 9, 1, D("1000000000"));
  noopCallbacks(tapeConn);
  PoolStateReplay replay(tapeConn);
  replay.run(tape);
  const auto* tapeCurve = dynamic_cast<const MeteoraDlmmCurve*>(replay.curve());
  ASSERT_NE(tapeCurve, nullptr);

  // 3. ReorgSafePoolFeed after finalize() (verified by rebuilding working from finalized)
  MeteoraDlmmCurve finSeed(0, 25, bins, params, initVol, t0);
  AmmDexConnector finConn("amm", SymbolId{1}, finSeed, 0, 1, 9, 9, 1, D("1000000000"));
  noopCallbacks(finConn);
  ReorgSafePoolFeed finFeed(finConn, finSeed.clone());
  for (const auto& s : steps)
  {
    finFeed.onSwap(s.height, s.baseForQuote, D(s.amountIn),
                   static_cast<int64_t>(s.tsSec) * 1000000000LL);
  }
  finFeed.finalize(12);
  finFeed.finalize(14);
  finFeed.onSwap(15, true, D("4000000000"), static_cast<int64_t>(t0 + 1000) * 1000000000LL);
  finFeed.reorg(14);  // clones _finalized directly into _working
  const auto* finSnap = dynamic_cast<const MeteoraDlmmCurve*>(finFeed.curve());
  ASSERT_NE(finSnap, nullptr);

  // 4. ReorgSafePoolFeed after reorg() replays surviving pending swaps with timestamps
  MeteoraDlmmCurve reorgSeed(0, 25, bins, params, initVol, t0);
  AmmDexConnector reorgConn("amm", SymbolId{1}, reorgSeed, 0, 1, 9, 9, 1, D("1000000000"));
  noopCallbacks(reorgConn);
  ReorgSafePoolFeed reorgFeed(reorgConn, reorgSeed.clone());
  for (const auto& s : steps)
  {
    reorgFeed.onSwap(s.height, s.baseForQuote, D(s.amountIn),
                     static_cast<int64_t>(s.tsSec) * 1000000000LL);
  }
  reorgFeed.finalize(11);
  reorgFeed.onSwap(15, true, D("4000000000"), static_cast<int64_t>(t0 + 1000) * 1000000000LL);
  reorgFeed.reorg(14);
  const auto* reorgSnap = dynamic_cast<const MeteoraDlmmCurve*>(reorgFeed.curve());
  ASSERT_NE(reorgSnap, nullptr);

  auto expectSamePool = [&](const MeteoraDlmmCurve& other)
  {
    EXPECT_EQ(other.activeId(), directCurve.activeId());
    EXPECT_EQ(other.timestamp(), directCurve.timestamp());
    EXPECT_EQ(other.balances(), directCurve.balances());
    EXPECT_EQ(other.volatility().volatilityAccumulator,
              directCurve.volatility().volatilityAccumulator);
    EXPECT_EQ(other.volatility().volatilityReference,
              directCurve.volatility().volatilityReference);
    EXPECT_EQ(other.volatility().indexReference, directCurve.volatility().indexReference);
    EXPECT_EQ(other.volatility().lastUpdateTimestamp,
              directCurve.volatility().lastUpdateTimestamp);
  };

  expectSamePool(*tapeCurve);
  expectSamePool(*finSnap);
  expectSamePool(*reorgSnap);
}

}  // namespace
