/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/backtest/account.h"
#include "lrvx/backtest/fee_schedule.h"
#include "lrvx/backtest/liquidation_engine.h"
#include "lrvx/util/base/scale_check.h"

#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <limits>

using namespace lrvx;

namespace
{
constexpr SymbolId BTC = 1;
constexpr SymbolId ETH = 2;
}  // namespace

// === Account basics ===

TEST(Account, DefaultsToCrossMode)
{
  Account a(42, 10'000.0);
  EXPECT_EQ(a.accountId(), 42u);
  EXPECT_DOUBLE_EQ(a.equity().toDouble(), 10'000.0);
  EXPECT_EQ(a.marginMode(), MarginMode::Cross);
}

TEST(Account, MarginModeByNameAcceptsKnownStrings)
{
  Account a;
  a.setMarginModeByName("isolated");
  EXPECT_EQ(a.marginMode(), MarginMode::Isolated);
  a.setMarginModeByName("cross");
  EXPECT_EQ(a.marginMode(), MarginMode::Cross);
  // Unknown is a no-op.
  a.setMarginModeByName("garbage");
  EXPECT_EQ(a.marginMode(), MarginMode::Cross);
}

TEST(Account, PositionBookOpenAndClose)
{
  Account a(1, 1000.0);
  a.openPosition(BTC, 5.0, 50'000.0);
  a.openPosition(ETH, -10.0, 3'000.0);
  EXPECT_EQ(a.positionCount(), 2u);
  a.closePosition(BTC);
  EXPECT_EQ(a.positionCount(), 1u);
  EXPECT_EQ(a.positions().front().symbol, ETH);
}

// Closing books the marked PnL. The three tests below pin what that means for
// the cases the aggregates already had an answer for: an unmarked leg, several
// legs on one symbol, and a multiplier.
TEST(Account, ClosePositionBooksExactlyWhatUnrealisedShowed)
{
  Account a(1, 10'000.0);
  a.openPosition(BTC, 2.0, 50'000.0);
  a.openPosition(BTC, -0.5, 52'000.0);
  a.openPosition(ETH, 10.0, 3'000.0);
  a.setMark(BTC, 51'000.0);
  a.setMark(ETH, 3'100.0);

  const double totalBefore = a.totalUnrealisedPnl().toDouble();
  const double ethUpnl = 10.0 * (3'100.0 - 3'000.0);
  const double btcUpnl = totalBefore - ethUpnl;

  a.closePosition(BTC);

  EXPECT_EQ(a.positionCount(), 1u);
  EXPECT_DOUBLE_EQ(a.equity().toDouble(), 10'000.0 + btcUpnl);
  // The ETH leg is untouched: its uPnL is still unrealised.
  EXPECT_DOUBLE_EQ(a.totalUnrealisedPnl().toDouble(), ethUpnl);
}

TEST(Account, ClosePositionWithoutAMarkRealisesNothing)
{
  Account a(1, 10'000.0);
  a.openPosition(BTC, 2.0, 50'000.0);
  // No mark: every aggregate values this leg at entry, so there is nothing to
  // realise and equity must not move.
  EXPECT_DOUBLE_EQ(a.totalUnrealisedPnl().toDouble(), 0.0);

  a.closePosition(BTC);

  EXPECT_EQ(a.positionCount(), 0u);
  EXPECT_DOUBLE_EQ(a.equity().toDouble(), 10'000.0);
}

TEST(Account, ClosePositionScalesTheRealisationByTheContractMultiplier)
{
  Account a(1, 10'000.0);
  a.openPosition(BTC, 2.0, 100.0, /*isolatedEquity=*/0.0, /*contractMultiplier=*/50.0);
  a.setMark(BTC, 110.0);

  a.closePosition(BTC);

  EXPECT_DOUBLE_EQ(a.equity().toDouble(), 10'000.0 + 2.0 * 10.0 * 50.0);
}

TEST(Account, MarksDefaultToEntryWhenUnset)
{
  Account a(1, 1000.0);
  a.openPosition(BTC, 5.0, 50'000.0);
  // No mark set → totalNotional uses entry price.
  EXPECT_DOUBLE_EQ(a.totalNotional().toDouble(), 5.0 * 50'000.0);
  EXPECT_DOUBLE_EQ(a.totalUnrealisedPnl().toDouble(), 0.0);
}

TEST(Account, MarksProduceCrossUpnl)
{
  Account a(1, 1000.0);
  a.openPosition(BTC, 5.0, 50'000.0);
  a.openPosition(ETH, -10.0, 3'000.0);
  a.setMark(BTC, 49'000.0);  // long underwater: -5000
  a.setMark(ETH, 2'800.0);   // short profitable: +2000
  EXPECT_DOUBLE_EQ(a.totalUnrealisedPnl().toDouble(), -5000.0 + 2000.0);
}

// === Cross-margin liquidation ===

TEST(Account, CrossMarginSurvivesWhenOneLegProfitable)
{
  // BTC long underwater + ETH short profitable → account safe.
  Account a(1, 10'000.0);
  a.openPosition(BTC, 1.0, 50'000.0);
  a.openPosition(ETH, -10.0, 3'000.0);

  LiquidationEngine e;
  e.addTier(0.0, 0.005);  // 0.5% MM
  e.attachAccount(&a);

  // BTC at 47k: long uPnL = -3000. ETH still at entry → 0 uPnL.
  // Account: equity 10k + (-3000) = 7000; notional = 47k + 30k = 77k;
  // mmReq = 385. Safe.
  a.setMark(ETH, 3'000.0);
  const auto out = e.onMark(BTC, 47'000.0);
  EXPECT_EQ(out.liquidationsCount, 0u);
  EXPECT_EQ(a.positionCount(), 2u);

  // Push BTC lower but ETH profitable: BTC at 40k (-10000) + ETH at
  // 2'200 (+8000) → net upnl -2000. Equity 10k - 2k = 8k. Notional
  // 40k + 22k = 62k. Cushion 8k vs req 310. Still safe.
  a.setMark(ETH, 2'200.0);
  const auto out2 = e.onMark(BTC, 40'000.0);
  EXPECT_EQ(out2.liquidationsCount, 0u);
  EXPECT_EQ(a.positionCount(), 2u);
}

TEST(Account, CrossMarginLiquidatesWorstLegWhenBothUnderwater)
{
  // BTC long underwater AND ETH long underwater → both bleed.
  // Engine should close the worst-PnL leg first.
  Account a(1, 1'000.0);
  a.openPosition(BTC, 1.0, 50'000.0);  // notional 50k
  a.openPosition(ETH, 10.0, 3'000.0);  // notional 30k

  LiquidationEngine e;
  e.addTier(0.0, 0.005);
  e.attachAccount(&a);

  // BTC mark drops 10% (-5000), ETH drops 30% (-9000).
  // Account: equity 1000 + (-14000) = -13000. notional 45k + 21k = 66k.
  // Way underwater. Engine should liquidate ETH first (most-negative).
  a.setMark(ETH, 2'100.0);
  const auto out = e.onMark(BTC, 45'000.0);
  // At least one liquidation; ETH closes first.
  EXPECT_GE(out.liquidationsCount, 1u);
  // ETH should be gone (worst-PnL closed first).
  bool ethStillOpen = false;
  for (const auto& p : a.positions())
  {
    if (p.symbol == ETH)
    {
      ethStillOpen = true;
      break;
    }
  }
  EXPECT_FALSE(ethStillOpen) << "ETH (worst leg) should liquidate first";
}

TEST(Account, IsolatedModePositionLiquidatesIndependently)
{
  // Isolated mode: each position carries its own posted-margin slice.
  // The engine walks them per-position; netting across symbols does
  // NOT happen.
  Account a(1, 0.0);  // account equity unused in isolated mode
  a.setMarginMode(MarginMode::Isolated);
  // BTC long with 1000 isolated equity at entry 50k.
  a.openPosition(BTC, 1.0, 50'000.0, /*isolated_equity=*/1'000.0);
  // ETH short with 500 isolated equity at entry 3k.
  a.openPosition(ETH, -10.0, 3'000.0, /*isolated_equity=*/500.0);

  LiquidationEngine e;
  e.addTier(0.0, 0.005);
  e.attachAccount(&a);

  // BTC drops 5% (-2500 uPnL) → 1000 + (-2500) < req → liquidate.
  // ETH untouched (separate symbol; mark not called).
  const auto out = e.onMark(BTC, 47'500.0);
  EXPECT_GE(out.liquidationsCount, 1u);
  // ETH still in book.
  EXPECT_EQ(a.positionCount(), 1u);
  EXPECT_EQ(a.positions().front().symbol, ETH);
}

TEST(Account, IsolatedModeNettingDoesNotShelter)
{
  // Same scenario as CrossMarginSurvivesWhenOneLegProfitable but
  // in isolated mode: the profitable ETH short does NOT shelter the
  // underwater BTC long.
  Account a(1, 0.0);
  a.setMarginMode(MarginMode::Isolated);
  a.openPosition(BTC, 1.0, 50'000.0, /*isolated_equity=*/100.0);
  a.openPosition(ETH, -10.0, 3'000.0, /*isolated_equity=*/10'000.0);

  LiquidationEngine e;
  e.addTier(0.0, 0.005);
  e.attachAccount(&a);

  // BTC drops 1% (-500 uPnL); 100 + (-500) underwater. ETH stays
  // healthy in its own bucket. Engine should liquidate only BTC.
  a.setMark(ETH, 3'000.0);
  const auto out = e.onMark(BTC, 49'500.0);
  EXPECT_GE(out.liquidationsCount, 1u);
  EXPECT_EQ(a.positionCount(), 1u);
  EXPECT_EQ(a.positions().front().symbol, ETH);
}

// === 30-day rolling-window eviction ===

namespace
{
constexpr int64_t k30dNs = 30LL * 24LL * 3600LL * 1'000'000'000LL;
}  // namespace

TEST(Account, RollingNotionalSingleFillNoEviction)
{
  Account a(1, 0.0);
  a.recordFill(/*tsNs=*/0, /*notional=*/100'000.0);
  EXPECT_DOUBLE_EQ(a.rollingNotional30d().toDouble(), 100'000.0);

  // Second fill within 30d → both counted.
  a.recordFill(/*tsNs=*/k30dNs / 2, /*notional=*/50'000.0);
  EXPECT_DOUBLE_EQ(a.rollingNotional30d().toDouble(), 150'000.0);
}

TEST(Account, RollingNotionalEvictsExactlyAtBoundary)
{
  Account a(1, 0.0);
  a.recordFill(/*tsNs=*/0, /*notional=*/100'000.0);
  EXPECT_DOUBLE_EQ(a.rollingNotional30d().toDouble(), 100'000.0);

  // A new fill at exactly 30d after the first triggers eviction of
  // the first (evictExpired uses `ts <= cutoff` where
  // cutoff = nowNs - 30d, so a fill at nowNs = 30d makes cutoff = 0
  // and the t=0 fill drops).
  a.recordFill(/*tsNs=*/k30dNs, /*notional=*/40'000.0);
  EXPECT_DOUBLE_EQ(a.rollingNotional30d().toDouble(), 40'000.0);
}

TEST(Account, RollingNotionalEvictsMultipleAcrossBoundary)
{
  Account a(1, 0.0);
  // Three fills sprinkled across the early window.
  a.recordFill(0, 10'000.0);
  a.recordFill(k30dNs / 4, 20'000.0);  // 7.5d
  a.recordFill(k30dNs / 2, 30'000.0);  // 15d
  EXPECT_DOUBLE_EQ(a.rollingNotional30d().toDouble(), 60'000.0);

  // Jump 31 days forward → cutoff = 1d, only t=0 fill evicted.
  // t=7.5d and t=15d stay (both > 1d before now=31d).
  const int64_t day = 24LL * 3600LL * 1'000'000'000LL;
  a.recordFill(31LL * day, 5'000.0);
  EXPECT_DOUBLE_EQ(a.rollingNotional30d().toDouble(), 20'000.0 + 30'000.0 + 5'000.0);

  // Jump further (100d total) — every prior fill is past cutoff
  // (100d - 30d = 70d; all fills below 70d are dropped).
  a.recordFill(100LL * day, 1'000.0);
  EXPECT_DOUBLE_EQ(a.rollingNotional30d().toDouble(), 1'000.0);
}

TEST(Account, RollingNotionalLargeFarFutureClearsWindow)
{
  Account a(1, 0.0);
  for (int i = 0; i < 10; ++i)
  {
    a.recordFill(static_cast<int64_t>(i) * 1'000'000'000LL, 10'000.0);
  }
  EXPECT_DOUBLE_EQ(a.rollingNotional30d().toDouble(), 100'000.0);

  // Fill 100 days later evicts everything prior.
  a.recordFill(100LL * 24LL * 3600LL * 1'000'000'000LL, 7.0);
  EXPECT_DOUBLE_EQ(a.rollingNotional30d().toDouble(), 7.0);
}

TEST(Account, RollingNotionalResetClearsCounter)
{
  Account a(1, 0.0);
  a.recordFill(0, 500'000.0);
  EXPECT_DOUBLE_EQ(a.rollingNotional30d().toDouble(), 500'000.0);
  a.resetRolling();
  EXPECT_DOUBLE_EQ(a.rollingNotional30d().toDouble(), 0.0);
}

// reset() exists so an Account can be reused across repeated
// backtest / RL-training episodes on the same tape (python's rl_env
// LrvxTradingEnv.reset() calls it via the pybind11 binding). Without
// it, a position and its equity delta from one episode survived into
// the next -- openPosition()/closePosition() only ever mutate
// `_positions`, nothing clears it between runs on its own.
TEST(Account, ResetClearsPositionsMarksRollingWindowAndRestoresEquity)
{
  Account a(1, 10'000.0);
  a.openPosition(/*symbol=*/1, /*quantity=*/2.0, /*entryPrice=*/100.0,
                 /*isolatedEquity=*/500.0);
  a.setMark(1, 110.0, /*tsNs=*/1'000);
  a.recordFill(0, 50'000.0);
  a.addEquity(-37.5);

  ASSERT_EQ(a.positionCount(), 1u);
  ASSERT_GT(a.rollingNotional30d().toDouble(), 0.0);
  ASSERT_NE(a.equity().toDouble(), 10'000.0);

  a.reset(10'000.0);

  EXPECT_EQ(a.positionCount(), 0u);
  EXPECT_DOUBLE_EQ(a.equity().toDouble(), 10'000.0);
  EXPECT_DOUBLE_EQ(a.rollingNotional30d().toDouble(), 0.0);
  EXPECT_DOUBLE_EQ(a.totalUnrealisedPnl().toDouble(), 0.0);
  // A cleared mark means an immediately re-opened position on the
  // same symbol values at entry price (zero uPnL) rather than the
  // stale mark from before reset -- this is what actually catches a
  // reset that forgets to clear `_marks`.
  a.openPosition(1, 1.0, 100.0);
  EXPECT_DOUBLE_EQ(a.totalUnrealisedPnl().toDouble(), 0.0);
}

TEST(Account, ResetLeavesMarginModeUntouched)
{
  // Margin mode is a venue property, not episode state -- reset()
  // must not silently flip it back to the default.
  Account a(1, 10'000.0);
  a.setMarginMode(MarginMode::Isolated);
  a.reset(10'000.0);
  EXPECT_EQ(a.marginMode(), MarginMode::Isolated);
}

TEST(Account, FeeScheduleRollingNotionalEvicts)
{
  // FeeSchedule has its own copy of the rolling-window logic; verify
  // eviction works there too. Same eviction policy as Account.
  FeeSchedule s = FeeSchedule::binance_um_futures();
  s.recordFill(0, 200'000.0);
  EXPECT_DOUBLE_EQ(s.rollingNotional30d(), 200'000.0);

  // Fill 31 days later evicts the earlier one.
  s.recordFill(31LL * 24LL * 3600LL * 1'000'000'000LL, 50'000.0);
  EXPECT_DOUBLE_EQ(s.rollingNotional30d(), 50'000.0);

  // After eviction we no longer qualify for VIP 1 (>=250k).
  EXPECT_EQ(s.currentTierIndex(), 0u);
}

TEST(Account, BoundAccountEvictionVisibleViaFeeSchedule)
{
  // When a FeeSchedule is bound to an Account, the schedule reads
  // the account's rolling notional. Eviction on the account-side
  // should be reflected in the schedule's tier resolution.
  Account a(1, 0.0);
  FeeSchedule s = FeeSchedule::binance_um_futures();
  s.bindAccount(&a);

  s.recordFill(0, 300'000.0);
  EXPECT_GE(s.currentTierIndex(), 1u);  // crossed VIP 1

  // 31 days later: eviction kicks the earlier fill out. Record a
  // small fill at the far end to trigger eviction (which only
  // happens on recordFill).
  s.recordFill(31LL * 24LL * 3600LL * 1'000'000'000LL, 1'000.0);
  EXPECT_DOUBLE_EQ(a.rollingNotional30d().toDouble(), 1'000.0);
  EXPECT_EQ(s.currentTierIndex(), 0u);
}

// === Cross-account ADL routing ===

TEST(Account, CrossAccountDeficitDepletesInsuranceFund)
{
  // One underwater cross-margin account, no opposite-side ADL pool
  // available. Insurance fund covers some of the deficit; the rest
  // (with ADL disabled here for isolation) goes unmet, which is
  // visible via insurance_fund_balance.
  Account a(1, 0.0);
  a.openPosition(BTC, 1.0, 50'000.0);

  LiquidationEngine e;
  e.addTier(0.0, 0.005);
  e.setInsuranceFundCapital(5'000.0);
  e.setAdlEnabled(false);
  e.attachAccount(&a);

  // BTC drops 20% (-10000). Account: equity 0 + (-10000) far below
  // mmReq. Liquidates the BTC leg, leaves a 10k deficit. Insurance
  // fund covers 5k; ADL disabled so the rest is unmet.
  const auto out = e.onMark(BTC, 40'000.0);
  EXPECT_GE(out.liquidationsCount, 1u);
  EXPECT_DOUBLE_EQ(e.insuranceFundBalance(), 0.0);
  EXPECT_GE(out.insurancePaymentsCount, 1u);
}

TEST(Account, CrossAccountDeficitTriggersAdlAcrossAccounts)
{
  // Two cross accounts: one is liquidated and leaves a deficit, the
  // other holds a profitable opposite-side position on the same
  // symbol. After insurance is depleted, ADL closes the profitable
  // position on the other account and credits its equity with the
  // realised PnL.
  Account aLong(1, 0.0);
  aLong.openPosition(BTC, 1.0, 50'000.0);  // gets liquidated

  Account aShort(2, 5'000.0);
  aShort.openPosition(BTC, -1.0, 50'000.0);  // profits on drop

  LiquidationEngine e;
  e.addTier(0.0, 0.005);
  e.setInsuranceFundCapital(0.0);  // no insurance — straight to ADL
  e.setAdlEnabled(true);
  e.attachAccount(&aLong);
  e.attachAccount(&aShort);

  // BTC drops 20% (-10000 for aLong, +10000 for aShort). aLong
  // liquidates with a 10k deficit. ADL closes aShort's profitable
  // BTC short at the bankruptcy price: it forgoes exactly the gain
  // that absorbs the deficit and keeps only the excess.
  const double aShortEquityBefore = aShort.equity().toDouble();
  const auto out = e.onMark(BTC, 40'000.0);
  EXPECT_GE(out.liquidationsCount, 1u);
  EXPECT_GE(out.adlCloseoutsCount, 1u);
  // aShort's BTC position should be gone (ADL'd).
  EXPECT_EQ(aShort.positionCount(), 0u);
  // Deficit (10k) == the winner's gain (10k), so the whole gain is
  // confiscated and equity is unchanged. Crediting the full +10k here
  // would leave the deficit unfunded, i.e. create money.
  EXPECT_DOUBLE_EQ(aShort.equity().toDouble(), aShortEquityBefore);
}

TEST(Account, IsolatedAndCrossAccountsCoexist)
{
  // One cross account, one isolated account on the same engine.
  // Engine should walk each correctly under its own rules.
  Account aCross(1, 5'000.0);
  aCross.openPosition(BTC, 1.0, 50'000.0);
  aCross.openPosition(ETH, -10.0, 3'000.0);

  Account aIsolated(2, 0.0);
  aIsolated.setMarginMode(MarginMode::Isolated);
  aIsolated.openPosition(BTC, 1.0, 50'000.0, /*isolated_equity=*/200.0);

  LiquidationEngine e;
  e.addTier(0.0, 0.005);
  e.attachAccount(&aCross);
  e.attachAccount(&aIsolated);

  // BTC down 1% (-500): cross sees net (-500 + profitable ETH);
  // 5000 equity easily covers. Isolated sees -500 vs 200 equity →
  // liquidate.
  aCross.setMark(ETH, 3'000.0);
  const auto out = e.onMark(BTC, 49'500.0);
  EXPECT_GE(out.liquidationsCount, 1u);
  EXPECT_EQ(aCross.positionCount(), 2u);     // cross survives
  EXPECT_EQ(aIsolated.positionCount(), 0u);  // isolated liquidated
}

// === Cross-account 30d notional binding for FeeSchedule ===

TEST(Account, FeeScheduleBoundReadsAccountRollingNotional)
{
  Account a(1, 10'000.0);
  FeeSchedule s = FeeSchedule::binance_um_futures();
  s.bindAccount(&a);

  // recordFill via FeeSchedule pushes into the account's counter.
  s.recordFill(0, 100'000.0);
  EXPECT_DOUBLE_EQ(a.rollingNotional30d().toDouble(), 100'000.0);
  EXPECT_DOUBLE_EQ(s.rollingNotional30d(), 100'000.0);

  // Direct account-level fills (e.g., from other symbols) also
  // count towards the same rolling sum.
  a.recordFill(0, 200'000.0);
  EXPECT_DOUBLE_EQ(s.rollingNotional30d(), 300'000.0);

  s.clearAccountBinding();
  EXPECT_EQ(s.boundAccount(), nullptr);
  // After unbind, schedule's internal counter (which was 100k from
  // the bound-mode recordFill — wait, no: bound mode skipped the
  // internal counter). So internal is 0.
  EXPECT_DOUBLE_EQ(s.rollingNotional30d(), 0.0);
}

TEST(Account, FeeScheduleCrossSymbolNotionalTriggersTier)
{
  // 30d notional accumulated across BTC + ETH trades crosses the
  // VIP 1 tier threshold (250k for binance_um_futures). Without
  // an account, per-symbol FeeSchedules would each fall below;
  // with the account binding, aggregate crosses.
  Account a(1, 100'000.0);

  FeeSchedule btcSched = FeeSchedule::binance_um_futures();
  FeeSchedule ethSched = FeeSchedule::binance_um_futures();
  btcSched.bindAccount(&a);
  ethSched.bindAccount(&a);

  btcSched.recordFill(0, 150'000.0);
  ethSched.recordFill(0, 150'000.0);

  // Aggregate is 300k → past 250k VIP 1 threshold.
  EXPECT_DOUBLE_EQ(a.rollingNotional30d().toDouble(), 300'000.0);
  EXPECT_GE(btcSched.currentTierIndex(), 1u);
  EXPECT_GE(ethSched.currentTierIndex(), 1u);
}

// === Per-symbol record_fill breakdown ===

TEST(Account, RecordFillDefaultsToZeroSymbol)
{
  Account a(1, 0.0);
  a.recordFill(0, 100'000.0);
  EXPECT_DOUBLE_EQ(a.rollingNotional30d().toDouble(), 100'000.0);
  const auto by = a.rollingNotionalBySymbol30d();
  ASSERT_EQ(by.size(), 1u);
  EXPECT_EQ(by[0].first, 0u);
  EXPECT_DOUBLE_EQ(by[0].second.toDouble(), 100'000.0);
}

TEST(Account, RecordFillTagsBySymbol)
{
  Account a(1, 0.0);
  a.recordFill(0, 100'000.0, BTC);
  a.recordFill(0, 50'000.0, ETH);
  a.recordFill(0, 25'000.0, BTC);  // second BTC fill

  EXPECT_DOUBLE_EQ(a.rollingNotional30d().toDouble(), 175'000.0);
  const auto by = a.rollingNotionalBySymbol30d();
  ASSERT_EQ(by.size(), 2u);
  EXPECT_EQ(by[0].first, BTC);
  EXPECT_DOUBLE_EQ(by[0].second.toDouble(), 125'000.0);
  EXPECT_EQ(by[1].first, ETH);
  EXPECT_DOUBLE_EQ(by[1].second.toDouble(), 50'000.0);
}

TEST(Account, PerSymbolBreakdownRespectsEviction)
{
  Account a(1, 0.0);
  const int64_t day = 24LL * 3600LL * 1'000'000'000LL;
  a.recordFill(0, 100'000.0, BTC);
  a.recordFill(15LL * day, 50'000.0, ETH);

  auto by = a.rollingNotionalBySymbol30d();
  ASSERT_EQ(by.size(), 2u);

  // 35 days later: BTC fill (t=0) past cutoff, evicted.
  a.recordFill(35LL * day, 10'000.0, ETH);
  by = a.rollingNotionalBySymbol30d();
  ASSERT_EQ(by.size(), 1u);
  EXPECT_EQ(by[0].first, ETH);
  EXPECT_DOUBLE_EQ(by[0].second.toDouble(), 50'000.0 + 10'000.0);
}

TEST(Account, FeeScheduleUnboundCounterUnaffectedByAccount)
{
  Account a(1, 100'000.0);
  FeeSchedule s;
  s.addTier(0, 2.0, 4.0);
  s.addTier(250'000, 1.6, 4.0);
  // No bindAccount; account-side fills must not leak into the schedule.
  a.recordFill(0, 500'000.0);
  s.recordFill(0, 100'000.0);
  EXPECT_DOUBLE_EQ(s.rollingNotional30d(), 100'000.0);
  EXPECT_EQ(s.currentTierIndex(), 0u);
}

// === Multi-symbol marks auto-sync + stale-mark guard ===

TEST(Account, MarkTsRecordedOnSetMark)
{
  Account a(1, 1000.0);
  a.setMark(BTC, 50'000.0, /*tsNs=*/12345);
  EXPECT_EQ(a.markTsFor(BTC), 12345);
  EXPECT_EQ(a.markTsFor(ETH), INT64_MIN);  // never marked

  // Re-marking overwrites both price and ts.
  a.setMark(BTC, 51'000.0, /*tsNs=*/67890);
  EXPECT_DOUBLE_EQ(a.markFor(BTC).toDouble(), 51'000.0);
  EXPECT_EQ(a.markTsFor(BTC), 67890);
}

TEST(Account, HasStaleMarksFlagsUnmarkedSymbols)
{
  Account a(1, 10'000.0);
  a.openPosition(BTC, 1.0, 50'000.0);
  // No marks set → BTC position counts as stale.
  EXPECT_TRUE(a.hasStaleMarks(/*nowNs=*/1'000'000'000, /*budgetNs=*/60'000'000'000));

  a.setMark(BTC, 50'000.0, /*tsNs=*/500'000'000);
  EXPECT_FALSE(
      a.hasStaleMarks(/*nowNs=*/1'000'000'000, /*budgetNs=*/60'000'000'000));
}

TEST(Account, HasStaleMarksFlagsBeyondBudget)
{
  Account a(1, 10'000.0);
  a.openPosition(BTC, 1.0, 50'000.0);
  // A real (non-zero, non-sentinel) mark timestamp -- realistic wall-clock
  // nanoseconds, not the toy ~1e9 this test used before. tsNs=0 is a
  // reserved sentinel (see HasStaleMarksTreatsUnspecifiedTsAsFresh below);
  // using it here as an ordinary timestamp masked a stale-mark bug because
  // `nowNs - 0` at toy scale never exceeded the budget in the "fresh"
  // branch either.
  constexpr int64_t kMarkTsNs = 1'700'000'000'000'000'000;
  a.setMark(BTC, 50'000.0, kMarkTsNs);
  // Budget is 1 second; now is 2 seconds after the mark → stale.
  EXPECT_TRUE(a.hasStaleMarks(/*nowNs=*/kMarkTsNs + 2'000'000'000,
                              /*budgetNs=*/1'000'000'000));
  // Fresh enough.
  EXPECT_FALSE(a.hasStaleMarks(/*nowNs=*/kMarkTsNs + 500'000'000,
                               /*budgetNs=*/1'000'000'000));
}

// The header contract for `setMark` promises that a caller who
// doesn't pass a timestamp (ts stays at its default, 0) is treated as
// "fresh" by the stale-mark guard. Before the fix, `hasStaleMarks` computed
// `nowNs - 0` unconditionally, which at any real wall-clock nowNs is on the
// order of decades -- so a mark set without a ts was reported permanently
// stale (`nowNs - 0 ~= 1.75e18 ns ~= 55.5 years`), and code gating on
// `if (hasStaleMarks(...)) skip` never ran the liquidation engine at all.
TEST(Account, HasStaleMarksTreatsUnspecifiedTsAsFresh)
{
  Account a(1, 10'000.0);
  a.openPosition(BTC, 1.0, 50'000.0);
  a.setMark(BTC, 50'000.0);  // no ts argument -> defaults to 0
  EXPECT_EQ(a.markTsFor(BTC), 0);

  // Realistic wall-clock "now", tiny budget: a buggy implementation treating
  // ts=0 as an ordinary timestamp reports this as ~55.5 years stale.
  constexpr int64_t kRealisticNowNs = 1'750'000'000'000'000'000;
  EXPECT_FALSE(a.hasStaleMarks(kRealisticNowNs, /*budgetNs=*/60'000'000'000));
}

TEST(Account, MultiSymbolOnMarksUpdatesAllAccountsAtomically)
{
  // Cross-margin survival depends on knowing BOTH BTC and ETH
  // marks. With per-symbol onMark, the ETH leg would stay stale
  // until the caller manually called set_mark for ETH. onMarks
  // batches the update so the walk sees all current marks at once.
  Account a(1, 10'000.0);
  a.openPosition(BTC, 1.0, 50'000.0);   // long BTC
  a.openPosition(ETH, -10.0, 3'000.0);  // short ETH

  LiquidationEngine e;
  e.addTier(0.0, 0.005);
  e.attachAccount(&a);

  // BTC drops 6% (-3000 uPnL); ETH drops 25% (+7500 uPnL).
  // Net account uPnL: +4500. Equity 10k + 4500 = 14.5k. Safe.
  std::vector<std::pair<SymbolId, double>> marks = {{BTC, 47'000.0}, {ETH, 2'250.0}};
  const auto out = e.onMarks(marks);
  EXPECT_EQ(out.liquidationsCount, 0u);
  EXPECT_EQ(a.positionCount(), 2u);
  EXPECT_DOUBLE_EQ(a.markFor(BTC).toDouble(), 47'000.0);
  EXPECT_DOUBLE_EQ(a.markFor(ETH).toDouble(), 2'250.0);
}

// === Contract multiplier + option premium semantics ===

namespace
{
constexpr SymbolId ES = 3;   // an index future, multiplier 50
constexpr SymbolId OPT = 4;  // an option, multiplier 100
}  // namespace

TEST(Account, MultiplierScalesNotionalAndUpnl)
{
  Account a(1, 100'000.0);
  // ES future: 2 contracts at 4000, multiplier 50.
  a.openPosition(ES, 2.0, 4'000.0, /*isolatedEquity=*/0.0, /*contractMultiplier=*/50.0);
  a.setMark(ES, 4'010.0);

  EXPECT_DOUBLE_EQ(a.totalNotional().toDouble(), 2.0 * 4'010.0 * 50.0);    // 401,000
  EXPECT_DOUBLE_EQ(a.totalUnrealisedPnl().toDouble(), 2.0 * 10.0 * 50.0);  // 1,000
  // No long options here, so margin aggregates equal the totals.
  EXPECT_DOUBLE_EQ(a.marginNotional().toDouble(), a.totalNotional().toDouble());
  EXPECT_DOUBLE_EQ(a.marginUnrealisedPnl().toDouble(), a.totalUnrealisedPnl().toDouble());
}

TEST(Account, PerpUnchangedByMultiplierDefault)
{
  Account a(1, 1'000.0);
  a.openPosition(BTC, 1.0, 50'000.0);  // default multiplier 1.0, not an option
  a.setMark(BTC, 49'000.0);
  EXPECT_DOUBLE_EQ(a.totalNotional().toDouble(), 49'000.0);
  EXPECT_DOUBLE_EQ(a.marginNotional().toDouble(), 49'000.0);
  EXPECT_DOUBLE_EQ(a.totalUnrealisedPnl().toDouble(), -1'000.0);
  EXPECT_DOUBLE_EQ(a.crossHeadroom(0.005).toDouble(), 1'000.0 - 1'000.0 - 49'000.0 * 0.005);
}

TEST(Account, LongOptionNotLiquidatedOnAdverseMark)
{
  // A long option's loss is the premium already paid; it posts no maintenance
  // margin and must never trigger a cross-margin liquidation.
  Account a(1, 1'000.0);
  a.openPosition(OPT, 1.0, 50.0, /*isolatedEquity=*/0.0, /*contractMultiplier=*/100.0,
                 /*isLongOption=*/true);
  a.setMark(OPT, 1.0);  // option collapses toward worthless

  // Carved out of the margin requirement: headroom is just the equity.
  EXPECT_DOUBLE_EQ(a.marginNotional().toDouble(), 0.0);
  EXPECT_DOUBLE_EQ(a.marginUnrealisedPnl().toDouble(), 0.0);
  EXPECT_DOUBLE_EQ(a.crossHeadroom(0.005).toDouble(), 1'000.0);

  LiquidationEngine e;
  e.addTier(0.0, 0.005);
  e.attachAccount(&a);
  const auto out = e.onMark(OPT, 1.0);
  EXPECT_EQ(out.liquidationsCount, 0u);
  EXPECT_EQ(a.positionCount(), 1u);  // survives
}

TEST(Account, ShortOptionIsMargined)
{
  // A short option carries real margin risk and IS subject to liquidation.
  Account a(1, 1'000.0);
  a.openPosition(OPT, -1.0, 50.0, /*isolatedEquity=*/0.0, /*contractMultiplier=*/100.0,
                 /*isLongOption=*/false);
  a.setMark(OPT, 120.0);  // short loses: -1 * (120 - 50) * 100 = -7000

  EXPECT_DOUBLE_EQ(a.marginNotional().toDouble(), 1.0 * 120.0 * 100.0);  // 12,000 — margined
  EXPECT_DOUBLE_EQ(a.marginUnrealisedPnl().toDouble(), -7'000.0);
  EXPECT_LT(a.crossHeadroom(0.005).toDouble(), 0.0);  // underwater

  LiquidationEngine e;
  e.addTier(0.0, 0.005);
  e.attachAccount(&a);
  const auto out = e.onMark(OPT, 120.0);
  EXPECT_GE(out.liquidationsCount, 1u);  // liquidated
}

TEST(Account, LongOptionDoesNotShieldMarginedLeg)
{
  // A perp underwater past maintenance margin still liquidates even with a long
  // option in the book — the option is skipped as a closeout victim.
  Account a(1, 1'000.0);
  a.openPosition(BTC, 1.0, 50'000.0);  // margined perp
  a.openPosition(OPT, 1.0, 50.0, /*isolatedEquity=*/0.0, /*contractMultiplier=*/100.0,
                 /*isLongOption=*/true);
  a.setMark(BTC, 44'000.0);  // -6000 on the perp
  a.setMark(OPT, 1.0);

  LiquidationEngine e;
  e.addTier(0.0, 0.005);
  e.attachAccount(&a);
  const auto out = e.onMark(BTC, 44'000.0);
  EXPECT_GE(out.liquidationsCount, 1u);
  // The long option is never the victim: it remains in the book.
  bool optStillOpen = false;
  for (const auto& p : a.positions())
  {
    if (p.symbol == OPT)
    {
      optStillOpen = true;
    }
  }
  EXPECT_TRUE(optStillOpen);
}

// === Notionals past the range of a Volume, which ends at 92233720368.54775807 ===

namespace
{
constexpr int64_t kLargest = std::numeric_limits<int64_t>::max();
constexpr int64_t kLowest = std::numeric_limits<int64_t>::min();

// For a number that was past the range on the way, which is counted in doubles.
void expectClose(Volume value, double expected)
{
  EXPECT_NEAR(value.toDouble(), expected, std::abs(expected) * 1e-12);
}
}  // namespace

TEST(Account, ANotionalPastTheRangeReadsAsTheLargestVolume)
{
  Account oneLeg(1, 0.0);
  oneLeg.openPosition(BTC, -1.8e6, 53'000.0);  // 9.54e10
  EXPECT_EQ(oneLeg.totalNotional().raw(), kLargest);
  EXPECT_EQ(oneLeg.marginNotional().raw(), kLargest);

  Account byTheSum(1, 0.0);
  byTheSum.openPosition(BTC, 1e6, 50'000.0);
  EXPECT_EQ(byTheSum.totalNotional().toDouble(), 5e10);
  EXPECT_EQ(byTheSum.marginNotional().toDouble(), 5e10);
  byTheSum.openPosition(ETH, -2e7, 2'500.0);
  EXPECT_EQ(byTheSum.totalNotional().raw(), kLargest);
  EXPECT_EQ(byTheSum.marginNotional().raw(), kLargest);
  byTheSum.openPosition(ES, 1.0, 4'000.0);
  EXPECT_EQ(byTheSum.totalNotional().raw(), kLargest);
  EXPECT_EQ(byTheSum.marginNotional().raw(), kLargest);

  Account byTheMultiplier(1, 0.0);
  byTheMultiplier.openPosition(ES, 500'000.0, 4'000.0, 0.0, 50.0);  // 2e9 x 50
  EXPECT_EQ(byTheMultiplier.totalNotional().raw(), kLargest);
  EXPECT_EQ(byTheMultiplier.marginNotional().raw(), kLargest);
}

TEST(Account, AMultiplierBelowOneBringsALegBackIntoTheRange)
{
  for (const double side : {1.0, -1.0})
  {
    SCOPED_TRACE(side > 0 ? "long" : "short");
    Account a(1, 2e10);
    a.openPosition(BTC, side * 3e6, 50'000.0, 0.0, 0.1);
    expectClose(a.totalNotional(), 1.5e10);  // 1.5e11 x 0.1
    expectClose(a.marginNotional(), 1.5e10);
    expectClose(a.crossHeadroom(0.005), 2e10 - 7.5e7);

    a.setMark(BTC, 90'000.0);
    expectClose(a.totalNotional(), 2.7e10);  // 2.7e11 x 0.1
    expectClose(a.totalUnrealisedPnl(), side * 1.2e10);
    expectClose(a.marginUnrealisedPnl(), side * 1.2e10);
    expectClose(a.crossHeadroom(0.005), 2e10 + side * 1.2e10 - 1.35e8);
  }

  Account uneven(1, 0.0);
  uneven.openPosition(BTC, 3'000'000.12345678, 50'000.12345678, 0.0, 0.12345678);
  EXPECT_NEAR(uneven.marginNotional().toDouble(), 18'518'563'486.81029197, 1e-4);
}

TEST(Account, TheRequirementOfOneLegPastTheRangeIsCountedInFull)
{
  Account a(1, 6e9);
  a.openPosition(BTC, -1.8e6, 50'000.0);
  a.setMark(BTC, 53'000.0);
  // 6e9 - 3000 x 1.8e6 - 9.54e10 x 0.005. From the largest Volume the
  // requirement would be 461168601.84 instead of 477000000.
  expectClose(a.crossHeadroom(0.005), 1.23e8);

  // A price above the quantity, and nothing that divides evenly.
  Account uneven(1, 0.0);
  uneven.openPosition(BTC, 1'234'567.12345678, 87'654.32109876);
  const double required = 1'234'567.12345678 * 87'654.32109876 * 0.0123456;
  expectClose(uneven.crossHeadroom(0.0123456), -required);

  Account dear(1, 0.0);
  dear.openPosition(BTC, 1'234.56789012, 87'654'321.09876543);
  const double requiredOfDear = 1'234.56789012 * 87'654'321.09876543 * 0.0123456;
  expectClose(dear.crossHeadroom(0.0123456), -requiredOfDear);
}

TEST(Account, TheRequirementOfLegsWhoseSumIsPastTheRangeIsCountedInFull)
{
  Account a(1, 1e9);
  a.openPosition(BTC, 8e5, 50'000.0);   // 4e10
  a.openPosition(ETH, -1e7, 3'000.0);   // 3e10
  a.openPosition(ES, 1.25e7, 4'000.0);  // 5e10
  // 1e9 - 1.2e11 x 0.005
  expectClose(a.crossHeadroom(0.005), 4e8);

  a.setMark(ETH, 3'010.0);
  // The short loses 1e8, and 1e8 more of notional requires 5e5.
  expectClose(a.crossHeadroom(0.005), 2.995e8);
}

TEST(Account, TheMultiplierIsInTheRequirementPastTheRange)
{
  Account above(1, 1e9);
  above.openPosition(ES, 500'000.0, 4'000.0, 0.0, 50.0);  // 1e11
  expectClose(above.crossHeadroom(0.005), 5e8);

  Account below(1, 1e9);
  below.openPosition(BTC, -3e7, 50'000.0, 0.0, 0.1);  // 1.5e12 x 0.1
  expectClose(below.crossHeadroom(0.005), 2.5e8);

  Account both(1, 0.0);
  both.openPosition(ES, 7'654'321.12345678, 4'321.09876543, 0.0, 12.3456789);
  both.openPosition(BTC, 76'543'210.12345678, 43'210.98765432, 0.0, 0.0345678);
  const double required = (7'654'321.12345678 * 4'321.09876543 * 12.3456789 +
                           76'543'210.12345678 * 43'210.98765432 * 0.0345678) *
                          0.0123456;
  expectClose(both.crossHeadroom(0.0123456), -required);
}

TEST(Account, ALongOptionPastTheRangeChangesNothingOfTheMargin)
{
  // 1e6 options x 100 are 2e11 at 2000. At 5000 they win 3e11, at 500 they lose
  // 1.5e11.
  for (const double optionMark : {5'000.0, 500.0})
  {
    // The perp is in the range with the first quantity and past it with the
    // second.
    for (const double perp : {-12'345.12345678, -1'800'000.0})
    {
      for (const bool optionFirst : {true, false})
      {
        SCOPED_TRACE(::testing::Message() << "option at " << optionMark << ", perp " << perp
                                          << (optionFirst ? ", option first" : ", perp first"));
        Account without(1, 1.5e10);
        without.openPosition(BTC, perp, 50'000.0);
        without.setMark(BTC, 53'210.98765432);

        Account with(1, 1.5e10);
        const auto openOption = [&]
        { with.openPosition(OPT, 1e6, 2'000.0, 0.0, 100.0, /*isLongOption=*/true); };
        if (optionFirst)
        {
          openOption();
        }
        with.openPosition(BTC, perp, 50'000.0);
        if (!optionFirst)
        {
          openOption();
        }
        with.setMark(BTC, 53'210.98765432);
        with.setMark(OPT, optionMark);

        EXPECT_EQ(with.totalUnrealisedPnl().raw(), optionMark > 2'000.0 ? kLargest : kLowest);
        EXPECT_EQ(with.marginNotional().raw(), without.marginNotional().raw());
        EXPECT_EQ(with.marginUnrealisedPnl().raw(), without.marginUnrealisedPnl().raw());
        EXPECT_EQ(with.crossHeadroom(0.005).raw(), without.crossHeadroom(0.005).raw());
      }
    }
  }

  Account alone(1, 1e9);
  alone.openPosition(OPT, 1e6, 2'000.0, 0.0, 100.0, /*isLongOption=*/true);
  EXPECT_EQ(alone.totalNotional().raw(), kLargest);
  EXPECT_EQ(alone.marginNotional().raw(), 0);
  EXPECT_EQ(alone.crossHeadroom(0.005).toDouble(), 1e9);
}

TEST(Account, TheRequirementGoesOnAcrossTheEndOfTheRange)
{
  // One coin, so the price is the notional. 0.005 of the end of the range is
  // 46116860184273879.04 raws.
  for (const int64_t notional : {kLargest - 1, kLargest})
  {
    SCOPED_TRACE(notional);
    Account a(1, 0.0);
    a.openPosition(BTC, Quantity::fromDouble(1.0), Price::fromRaw(notional));
    EXPECT_EQ(a.marginNotional().raw(), notional);
    EXPECT_EQ(a.crossHeadroom(0.005).raw(), -46'116'860'184'273'879);
  }
}

TEST(Account, InsideTheRangeTheRequirementIsRoundedOnceForAllLegs)
{
  Account a(1, 0.0);
  a.openPosition(BTC, Quantity::fromDouble(1.0), Price::fromRaw(150));
  a.openPosition(ETH, Quantity::fromDouble(-1.0), Price::fromRaw(150));
  // 300 x 0.005 is 1.5, and 150 x 0.005 is below one.
  EXPECT_EQ(a.marginNotional().raw(), 300);
  EXPECT_EQ(a.crossHeadroom(0.005).raw(), -1);
}

TEST(Account, APnlOfOneLegPastTheRangeIsTheNearestVolume)
{
  struct Case
  {
    const char* name;
    double quantity;
    double entry;
    double mark;
    double multiplier;
  };
  // 60000 x 1.8e6 is 1.08e11, and so is 60 x 3.6e7 x 50.
  const Case cases[] = {
      {"a short loses", -1.8e6, 50'000.0, 110'000.0, 1.0},
      {"a long loses", 1.8e6, 110'000.0, 50'000.0, 1.0},
      {"a short loses by its multiplier", -3.6e7, 50.0, 110.0, 50.0},
      {"a long wins", 1.8e6, 50'000.0, 110'000.0, 1.0},
      {"a short wins", -1.8e6, 110'000.0, 50'000.0, 1.0},
      {"a long wins by its multiplier", 3.6e7, 50.0, 110.0, 50.0},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.name);
    const bool wins = (c.mark > c.entry) == (c.quantity > 0);
    Account a(1, 1.5e10);
    a.openPosition(BTC, c.quantity, c.entry, 0.0, c.multiplier);
    a.setMark(BTC, c.mark);
    EXPECT_EQ(a.totalUnrealisedPnl().raw(), wins ? kLargest : kLowest);
    EXPECT_EQ(a.marginUnrealisedPnl().raw(), wins ? kLargest : kLowest);
    EXPECT_EQ(a.crossHeadroom(0.1).raw() > 0, wins);
  }
}

TEST(Account, APnlOfLegsWhoseSumIsPastTheRangeIsTheNearestVolume)
{
  for (const double side : {1.0, -1.0})
  {
    SCOPED_TRACE(side > 0 ? "longs win" : "shorts lose");
    Account a(1, 1.5e10);
    a.openPosition(BTC, side * 1e6, 50'000.0);
    a.openPosition(ETH, side * 1e7, 3'000.0);
    a.setMark(BTC, 100'000.0);
    EXPECT_EQ(a.totalUnrealisedPnl().toDouble(), side * 5e10);
    a.setMark(ETH, 8'000.0);  // 5e10 more
    EXPECT_EQ(a.totalUnrealisedPnl().raw(), side > 0 ? kLargest : kLowest);
    EXPECT_EQ(a.marginUnrealisedPnl().raw(), side > 0 ? kLargest : kLowest);
    EXPECT_EQ(a.crossHeadroom(0.1).raw() > 0, side > 0);
  }
}

TEST(Account, AHeadroomPastTheRangeIsTheNearestVolume)
{
  // The PnL of -9.18e10 fits, and the requirement of 1.818e10 goes past the end:
  // 1.5e10 - 9.18e10 - 1.818e10 is -9.498e10.
  Account under(1, 1.5e10);
  under.openPosition(BTC, -1.8e6, 50'000.0);
  under.setMark(BTC, 101'000.0);
  EXPECT_EQ(under.marginUnrealisedPnl().toDouble(), -9.18e10);
  EXPECT_EQ(under.crossHeadroom(0.1).raw(), kLowest);

  // 9e10 + 5e10, and nothing is required.
  Account above(1, 9e10);
  above.openPosition(BTC, 1e6, 50'000.0);
  above.setMark(BTC, 100'000.0);
  EXPECT_EQ(above.crossHeadroom(0.0).raw(), kLargest);
}

TEST(Account, LegsPastTheRangeThatOffsetEachOtherAreSummedInFull)
{
  // The leg at 130000 moved by 1.44e11 and the other one by 9.36e10, both past
  // the range. Their notional is 4.176e11.
  for (const double side : {1.0, -1.0})
  {
    for (const bool largerFirst : {true, false})
    {
      SCOPED_TRACE(::testing::Message() << (side > 0 ? "the long" : "the short")
                                        << " moved further, "
                                        << (largerFirst ? "first" : "second"));
      Account a(1, 2e10);
      a.openPosition(largerFirst ? BTC : ETH, largerFirst ? side * 1.8e6 : -side * 1.8e6, 50'000.0);
      a.openPosition(largerFirst ? ETH : BTC, largerFirst ? -side * 1.8e6 : side * 1.8e6, 50'000.0);
      a.setMark(BTC, 130'000.0);
      a.setMark(ETH, 102'000.0);
      expectClose(a.totalUnrealisedPnl(), side * 5.04e10);
      expectClose(a.marginUnrealisedPnl(), side * 5.04e10);
      expectClose(a.crossHeadroom(0.005), 2e10 + side * 5.04e10 - 2.088e9);
    }
  }
}

TEST(Account, ThePnlOfLegsDoesNotDependOnTheirOrder)
{
  for (const double side : {1.0, -1.0})
  {
    for (const SymbolId opposite : {BTC, ETH, ES})
    {
      SCOPED_TRACE(::testing::Message() << "side " << side << ", opposite leg " << opposite);
      Account a(1, 1e10);
      for (const SymbolId symbol : {BTC, ETH, ES})
      {
        a.openPosition(symbol, symbol == opposite ? -side * 1e6 : side * 1e6, 50'000.0);
        a.setMark(symbol, 100'000.0);
      }
      expectClose(a.totalUnrealisedPnl(), side * 5e10);
      expectClose(a.marginUnrealisedPnl(), side * 5e10);
      // The notional is 3e11.
      expectClose(a.crossHeadroom(0.005), 1e10 + side * 5e10 - 1.5e9);
    }
  }
}

TEST(Account, AHeadroomIsCountedInFullWhenOnlyItsSumIsPastTheRange)
{
  // A notional of 2e10 and a PnL of 1e10. The equity and the PnL are 1e11.
  Account above(1, 9e10);
  above.openPosition(BTC, 2e5, 50'000.0);
  above.setMark(BTC, 100'000.0);
  EXPECT_EQ(above.marginNotional().toDouble(), 2e10);
  EXPECT_EQ(above.marginUnrealisedPnl().toDouble(), 1e10);
  expectClose(above.crossHeadroom(0.5), 9e10);
  EXPECT_EQ(above.crossHeadroom(0.005).raw(), kLargest);

  Account below(1, -9e10);
  below.openPosition(BTC, 2e5, 100'000.0);
  EXPECT_EQ(below.crossHeadroom(0.5).raw(), kLowest);
  // -9e10 - 1e8 fits.
  EXPECT_EQ(below.crossHeadroom(0.005).raw(), -9'010'000'000'000'000'000);

  // Only the requirement of 5e10 x 2 is past the range.
  Account required(1, 2e10);
  required.openPosition(BTC, 1e6, 50'000.0);
  expectClose(required.crossHeadroom(2.0), -8e10);
}

TEST(Account, TheMultiplierIsInThePnlOfLegsThatOffsetEachOther)
{
  for (const double side : {1.0, -1.0})
  {
    SCOPED_TRACE(side > 0 ? "the long moved further" : "the short moved further");
    Account a(1, 1e10);
    a.openPosition(ES, side * 3.6e7, 50.0, 0.0, 50.0);
    a.openPosition(OPT, -side * 3.6e7, 50.0, 0.0, 50.0);
    a.setMark(ES, 110.0);  // 60 x 3.6e7 x 50 is 1.08e11
    a.setMark(OPT, 80.0);  // and half of it back
    expectClose(a.totalUnrealisedPnl(), side * 5.4e10);
    expectClose(a.marginUnrealisedPnl(), side * 5.4e10);
    // The notional is 3.42e11.
    expectClose(a.crossHeadroom(0.005), 1e10 + side * 5.4e10 - 1.71e9);
  }
}

TEST(Account, AMultiplierNextToOneCountsToTheRaw)
{
  // Three coins from 1 to 2 are 6 at the mark and have won 3.
  for (const int64_t more : {-1, 0, 1})
  {
    SCOPED_TRACE(more);
    Account a(1, 0.0);
    a.openPosition(BTC, Quantity::fromDouble(3.0), Price::fromDouble(1.0), Volume{},
                   Quantity::fromRaw(Quantity::Scale + more));
    a.setMark(BTC, Price::fromDouble(2.0));
    EXPECT_EQ(a.totalNotional().raw(), 600'000'000 + 6 * more);
    EXPECT_EQ(a.marginNotional().raw(), 600'000'000 + 6 * more);
    EXPECT_EQ(a.totalUnrealisedPnl().raw(), 300'000'000 + 3 * more);
    EXPECT_EQ(a.marginUnrealisedPnl().raw(), 300'000'000 + 3 * more);
  }
}

TEST(Account, APriceMovePastTheRangeStillGivesASmallPnl)
{
  // From -9e10 to 9e10: the move is past the range of a Price, its thousandth is not.
  for (const int64_t side : {1, -1})
  {
    SCOPED_TRACE(side > 0 ? "long" : "short");
    Account a(1, 1e9);
    a.openPosition(BTC, Quantity::fromRaw(side * 100'000), Price::fromDouble(-9e10));
    a.setMark(BTC, Price::fromDouble(9e10));
    const double pnl = static_cast<double>(side) * 1.8e8;
    expectClose(a.totalUnrealisedPnl(), pnl);
    expectClose(a.marginUnrealisedPnl(), pnl);
    expectClose(a.crossHeadroom(0.005), 1e9 + pnl - 4.5e5);
  }
}

TEST(Account, TheLargestPriceMoveThatFitsCountsToTheRaw)
{
  const Price mark = Price::fromDouble(9e10);
  for (const int64_t side : {1, -1})
  {
    SCOPED_TRACE(side > 0 ? "long" : "short");
    Account a(1, 0.0);
    a.openPosition(BTC, Quantity::fromRaw(side * 100'000), Price::fromRaw(mark.raw() - kLargest));
    a.setMark(BTC, mark);
    EXPECT_EQ(a.totalUnrealisedPnl().raw(), side * (kLargest / 1000));
    EXPECT_EQ(a.marginUnrealisedPnl().raw(), side * (kLargest / 1000));
    // 1e-8 of a tier on a notional of 9e7 is 0.9.
    EXPECT_EQ(a.crossHeadroom(1e-8).raw(), side * (kLargest / 1000) - 90'000'000);
  }
}

TEST(Account, TheLowestQuantityCountsWithoutItsSign)
{
  Account a(1, 0.0);
  a.openPosition(BTC, Quantity::fromRaw(std::numeric_limits<int64_t>::min()),
                 Price::fromDouble(0.5));
  a.setMark(BTC, Price::fromDouble(0.5));
  EXPECT_EQ(a.totalNotional().raw(), int64_t{1} << 62);
  EXPECT_EQ(a.marginNotional().raw(), int64_t{1} << 62);

  for (const double mark : {1.0, 1.00000001, 3.0})
  {
    SCOPED_TRACE(mark);
    a.setMark(BTC, Price::fromDouble(mark));
    EXPECT_EQ(a.totalNotional().raw(), kLargest);
    EXPECT_EQ(a.marginNotional().raw(), kLargest);
  }
}

TEST(Account, TheTierIsRoundedToTheScalePastTheRangeToo)
{
  // A notional of 1.5e11, of which 1e-8 is 1500.
  const auto headroomOf = [](double equity, double tier)
  {
    Account a(1, equity);
    a.openPosition(BTC, 3e6, 50'000.0);
    return a.crossHeadroom(tier).toDouble();
  };
  // Down to 0.005, which requires 750000000. As given it would require 600 more.
  EXPECT_NEAR(headroomOf(750'000'100.0, 0.005000004), 100.0, 1e-3);
  // Up to 0.00500001, which requires 750001500. As given it would require 450 less.
  EXPECT_NEAR(headroomOf(750'001'400.0, 0.005000007), -100.0, 1e-3);
}

#if LRVX_SCALE_CHECKS
TEST(AccountDeathTest, ClosingAtAPnlPastTheRangeTrapsWhenChecksAreOn)
{
  ::testing::FLAGS_gtest_death_test_style = "threadsafe";
  for (const double side : {1.0, -1.0})
  {
    SCOPED_TRACE(side > 0 ? "a long wins" : "a short loses");
    Account a(1, 0.0);
    a.openPosition(BTC, side * 1.8e6, 50'000.0);
    a.setMark(BTC, 110'000.0);
    EXPECT_DEATH(a.closePosition(BTC), "overflow");
  }
}
#endif
