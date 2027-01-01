/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/backtest/backtest_result.h"

#include "lrvx/util/c_locale_number.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <locale>
#include <stdexcept>
#include <string>
#include <vector>

namespace lrvx
{

namespace
{
// The largest number taken, a little under what 64 bits hold: a double that
// passes this check fits whatever it was rounded to, and a number clamped to
// the end of the range on its way here is told from one that is right.
constexpr int64_t kLargest = 92'233'720'368;
constexpr int64_t kLargestRaw = kLargest * Volume::Scale;
static_assert(Price::Scale == Volume::Scale && Quantity::Scale == Volume::Scale);
// The same for a product of two raw numbers before it is divided by the scale,
// so that a fill does not pay for the division.
constexpr double kLargestProduct =
    static_cast<double>(kLargestRaw) * static_cast<double>(Volume::Scale);
constexpr const char* kPositionValue = "the value of a position";
constexpr const char* kPositionSize = "the size of a position";
constexpr const char* kPriceMove = "the price move of a position";
constexpr const char* kFillValue = "the value of a fill";
constexpr const char* kFee = "a fee";
constexpr const char* kMarkPrice = "a mark price";

// Past the bound a number would be clamped or change its sign, and the result
// of the run would be wrong with nothing to show it.
[[noreturn]] void doesNotFit(const char* what)
{
  throw std::overflow_error(std::string("backtest: ") + what +
                            " does not fit: the largest number is 92233720368. Count money or "
                            "quantity in a larger unit, such as thousands");
}

[[noreturn]] void isNoNumber(const char* what)
{
  throw std::invalid_argument(std::string("backtest: ") + what + " is not a number");
}

void requireFits(double number, const char* what)
{
  // A NaN compares false with everything, and fixed point would make it a zero.
  if (!(std::abs(number) <= static_cast<double>(kLargest)))
  {
    if (std::isnan(number))
    {
      isNoNumber(what);
    }
    doesNotFit(what);
  }
}

Volume toAmount(double amount, const char* what)
{
  requireFits(amount, what);
  return Volume::fromDouble(amount);
}

void requireFits(int64_t raw, const char* what)
{
  // Both ends in one comparison.
  if (static_cast<uint64_t>(raw) + kLargestRaw > 2 * static_cast<uint64_t>(kLargestRaw))
  {
    doesNotFit(what);
  }
}

// No smaller than either number without its sign, to one raw unit, and below
// twice the larger one. It tells an ordinary fill from one that needs the exact
// checks: they cost more than the arithmetic they guard.
uint64_t magnitudeOf(int64_t a, int64_t b = 0)
{
  return static_cast<uint64_t>((a ^ (a >> 63)) | (b ^ (b >> 63)));
}

// Of two raw numbers that fit. Their sum is below 2^64, so a sum of the other
// sign is one that wrapped.
int64_t addRaw(int64_t a, int64_t b, const char* what)
{
  const int64_t sum = static_cast<int64_t>(static_cast<uint64_t>(a) + static_cast<uint64_t>(b));
  if ((magnitudeOf(a, b) >> 61) != 0) [[unlikely]]
  {
    if (((a ^ sum) & (b ^ sum)) < 0)
    {
      doesNotFit(what);
    }
    requireFits(sum, what);
  }
  return sum;
}

Volume plus(Volume a, Volume b, const char* what)
{
  return Volume::fromRaw(addRaw(a.raw(), b.raw(), what));
}

Quantity plus(Quantity a, Quantity b, const char* what)
{
  return Quantity::fromRaw(addRaw(a.raw(), b.raw(), what));
}

Volume minus(Volume a, Volume b, const char* what)
{
  return Volume::fromRaw(addRaw(a.raw(), -b.raw(), what));
}

// In raw units of both, not divided by the scale.
double product(Price price, Quantity qty)
{
  return static_cast<double>(price.raw()) * static_cast<double>(qty.raw());
}

void requireProductFits(double number, const char* what)
{
  if (std::abs(number) > kLargestProduct)
  {
    doesNotFit(what);
  }
}

Volume times(Price price, Quantity qty, const char* what)
{
  requireProductFits(product(price, qty), what);
  return price * qty;
}

// A sum that is checked once, at its end: on the way it may pass the range and
// come back. The raw units are added modulo 2^64, so the sum is exact whenever
// it fits.
class Sum
{
 public:
  Sum& add(Volume amount)
  {
    _raw += static_cast<uint64_t>(amount.raw());
    _number += static_cast<double>(amount.raw());
    return *this;
  }

  Sum& subtract(Volume amount)
  {
    _raw -= static_cast<uint64_t>(amount.raw());
    _number -= static_cast<double>(amount.raw());
    return *this;
  }

  Volume total(const char* what) const
  {
    // Past the first check the raw sum did not wrap, and it is the exact one.
    requireFits(_number / static_cast<double>(Volume::Scale), what);
    const int64_t raw = static_cast<int64_t>(_raw);
    requireFits(raw, what);
    return Volume::fromRaw(raw);
  }

 private:
  uint64_t _raw{0};
  double _number{0.0};
};
}  // namespace

BacktestResult::BacktestResult(const BacktestConfig& config, size_t expectedFills) : _config(config)
{
  if (expectedFills > 0)
  {
    _fills.reserve(expectedFills);
    _trades.reserve(expectedFills / 2);
    _equityCurve.reserve(expectedFills / 2);
  }
  _currentEquity = toAmount(_config.initialCapital, "the initial capital");
  _peakEquity = _currentEquity;
}

void BacktestResult::recordFill(const Fill& fill)
{
  Position& pos = getPosition(fill.symbol);
  // With both prices and both sizes below 2^61 and their product below 2^88,
  // no sum, difference or product of them leaves the range.
  const uint64_t prices = magnitudeOf(fill.price.raw(), pos.average.price.raw());
  const uint64_t sizes = magnitudeOf(fill.quantity.raw(), pos.quantity.raw());
  if (((prices | sizes) >> 61) != 0 ||
      static_cast<double>(prices) * static_cast<double>(sizes) >= 0x1p88) [[unlikely]]
  {
    requireFillFits(pos, fill);
  }
  _fills.push_back(fill);

  const Volume fee = computeFee(fill.price, fill.quantity, fill.isMaker, fill.timestampNs);
  _totalFees = plus(_totalFees, fee, "the total of the fees");

  pos.lastFillPrice = fill.price;

  // Pro-rate this fill's fee between a close portion and a new-open portion
  // by quantity, so a flipping fill (close + open) attributes fees correctly
  // to the closed trade and the new position.
  //
  // The product runs at full width. Written out in int64 it passes the ceiling
  // once the per-side fee in quote currency times the quantity passes about
  // 922, which a 7 BTC round trip at four basis points already does, and the
  // wrap handed back a NEGATIVE per-trade fee. Equity after a flat round trip
  // then sat above where it started, while the totals in the same object
  // stayed correct, so no summary line showed the split.
  auto feeFractionRaw = [&](const Quantity& part) -> int64_t
  {
    if (part == fill.quantity)
    {
      return part.isZero() ? 0 : fee.raw();
    }
    return mulDivI64(fee.raw(), part.raw(), fill.quantity.raw());
  };

  if (fill.side == Side::BUY)
  {
    if (pos.quantity.raw() < 0)
    {
      const Quantity closeQty =
          Quantity::fromRaw(std::min(-pos.quantity.raw(), fill.quantity.raw()));
      const Volume pnl = pos.average.close(Quantity::fromRaw(-pos.quantity.raw()), closeQty,
                                           fill.price, /*isLong=*/false);
      const int64_t entryFeePortionRaw =
          closeQty.raw() == -pos.quantity.raw()
              ? pos.entryFeeAcc.raw()
              : mulDivI64(pos.entryFeeAcc.raw(), closeQty.raw(), -pos.quantity.raw());
      const int64_t exitFeeRaw = feeFractionRaw(closeQty);
      recordTrade(fill.symbol, Side::SELL, pos.average.price, fill.price, closeQty,
                  pos.entryTimeNs, fill.timestampNs, pnl, Volume::fromRaw(entryFeePortionRaw),
                  Volume::fromRaw(exitFeeRaw));
      pos.entryFeeAcc = Volume::fromRaw(pos.entryFeeAcc.raw() - entryFeePortionRaw);
      const Quantity openQty =
          Quantity::fromRaw(fill.quantity.raw() - closeQty.raw());
      if (openQty.raw() > 0)
      {
        // What the closed part left of the fee, so the two pay all of it.
        pos.entryFeeAcc = Volume::fromRaw(pos.entryFeeAcc.raw() + fee.raw() - exitFeeRaw);
      }
    }
    else
    {
      pos.entryFeeAcc = plus(pos.entryFeeAcc, fee, "the fees of a position");
    }
    updatePosition(pos, fill.side, fill.quantity, fill.price, fill.timestampNs);
  }
  else
  {
    if (pos.quantity.raw() > 0)
    {
      const Quantity closeQty =
          Quantity::fromRaw(std::min(pos.quantity.raw(), fill.quantity.raw()));
      const Volume pnl = pos.average.close(Quantity::fromRaw(pos.quantity.raw()), closeQty,
                                           fill.price, /*isLong=*/true);
      const int64_t entryFeePortionRaw =
          closeQty.raw() == pos.quantity.raw()
              ? pos.entryFeeAcc.raw()
              : mulDivI64(pos.entryFeeAcc.raw(), closeQty.raw(), pos.quantity.raw());
      const int64_t exitFeeRaw = feeFractionRaw(closeQty);
      recordTrade(fill.symbol, Side::BUY, pos.average.price, fill.price, closeQty,
                  pos.entryTimeNs, fill.timestampNs, pnl, Volume::fromRaw(entryFeePortionRaw),
                  Volume::fromRaw(exitFeeRaw));
      pos.entryFeeAcc = Volume::fromRaw(pos.entryFeeAcc.raw() - entryFeePortionRaw);
      const Quantity openQty =
          Quantity::fromRaw(fill.quantity.raw() - closeQty.raw());
      if (openQty.raw() > 0)
      {
        // What the closed part left of the fee, so the two pay all of it.
        pos.entryFeeAcc = Volume::fromRaw(pos.entryFeeAcc.raw() + fee.raw() - exitFeeRaw);
      }
    }
    else
    {
      pos.entryFeeAcc = plus(pos.entryFeeAcc, fee, "the fees of a position");
    }
    updatePosition(pos, fill.side, fill.quantity, fill.price, fill.timestampNs);
  }

  // When the position closes fully, reset the residual entry-fee accumulator.
  if (pos.quantity.raw() == 0)
  {
    pos.entryFeeAcc = Volume::fromRaw(0);
  }
}

void BacktestResult::recordFunding(const FundingPayment& payment)
{
  const Volume amount = toAmount(payment.amount, "a funding payment");
  _fundingPayments.push_back(payment);
  _totalFunding = plus(_totalFunding, amount, "the total of the funding");
  _currentEquity = plus(_currentEquity, amount, "the equity");
}

void BacktestResult::recordCoveredLoss(Volume amount)
{
  _coveredLoss = plus(_coveredLoss, amount, "the covered loss");
  _currentEquity = plus(_currentEquity, amount, "the equity");
}

Volume BacktestResult::balance() const
{
  return Sum{}
      .add(Volume::fromDouble(_config.initialCapital))
      .add(_totalPnl)
      .subtract(_totalFees)
      .add(_totalFunding)
      .add(_coveredLoss)
      .total("the balance");
}

BacktestStats BacktestResult::computeStats() const
{
  BacktestStats stats;
  stats.totalTrades = _trades.size();
  stats.initialCapital = _config.initialCapital;
  const Volume unrealized = unrealizedPnl();
  const Volume left = balance();
  const Volume net = minus(left, Volume::fromDouble(_config.initialCapital), "the net PnL");
  const Volume equity = plus(left, unrealized, "the final equity");
  stats.unrealizedPnl = unrealized.toDouble();
  stats.totalPnl = _totalPnl.toDouble();
  stats.totalFees = _totalFees.toDouble();
  stats.netPnl = stats.totalPnl - stats.totalFees;
  stats.finalCapital = _config.initialCapital + stats.netPnl;
  stats.finalEquity = stats.finalCapital + stats.unrealizedPnl;
  stats.totalFunding = _totalFunding.toDouble();
  stats.coveredLoss = _coveredLoss.toDouble();
  stats.liquidations = _liquidations;
  if (_totalFunding.raw() != 0 || _coveredLoss.raw() != 0)
  {
    // Summed as the account holds it, so an account emptied to the last unit
    // reads zero.
    stats.netPnl = net.toDouble();
    stats.finalCapital = left.toDouble();
    stats.finalEquity = equity.toDouble();
  }
  if (_config.initialCapital > 0.0)
  {
    stats.returnPct = (stats.netPnl / _config.initialCapital) * 100.0;
  }

  if (stats.totalTrades == 0)
  {
    return stats;
  }

  Volume grossProfit{};
  Volume grossLoss{};
  size_t winStreak = 0;
  size_t lossStreak = 0;
  std::vector<double> durations;
  durations.reserve(_trades.size());

  for (const auto& trade : _trades)
  {
    if (trade.pnl.raw() > 0)
    {
      stats.winningTrades++;
      grossProfit = plus(grossProfit, trade.pnl, "the gross profit");
      ++winStreak;
      lossStreak = 0;
      if (winStreak > stats.maxConsecutiveWins)
      {
        stats.maxConsecutiveWins = winStreak;
      }
    }
    else if (trade.pnl.raw() < 0)
    {
      stats.losingTrades++;
      grossLoss = minus(grossLoss, trade.pnl, "the gross loss");
      ++lossStreak;
      winStreak = 0;
      if (lossStreak > stats.maxConsecutiveLosses)
      {
        stats.maxConsecutiveLosses = lossStreak;
      }
    }
    else
    {
      winStreak = 0;
      lossStreak = 0;
    }

    if (trade.exitTimeNs >= trade.entryTimeNs)
    {
      durations.push_back(
          static_cast<double>((trade.exitTimeNs - trade.entryTimeNs).count()));
    }
  }

  stats.grossProfit = grossProfit.toDouble();
  stats.grossLoss = grossLoss.toDouble();

  stats.winRate =
      static_cast<double>(stats.winningTrades) / static_cast<double>(stats.totalTrades);

  if (stats.winningTrades > 0)
  {
    stats.avgWin = stats.grossProfit / static_cast<double>(stats.winningTrades);
  }

  if (stats.losingTrades > 0)
  {
    stats.avgLoss = stats.grossLoss / static_cast<double>(stats.losingTrades);
  }

  if (stats.avgLoss > 0.0)
  {
    stats.avgWinLossRatio = stats.avgWin / stats.avgLoss;
  }

  if (grossLoss.raw() > 0)
  {
    stats.profitFactor =
        static_cast<double>(grossProfit.raw()) / static_cast<double>(grossLoss.raw());
  }

  stats.maxDrawdown = _maxDrawdown.toDouble();
  // Against the peak that stood at the time, the same number the equity curve
  // reports point by point. The two used to be computed differently and the
  // backtest report printed both on one page.
  stats.maxDrawdownPct = _maxDrawdownPct;

  if (!durations.empty())
  {
    double sum = 0.0;
    double maxDur = 0.0;
    for (double d : durations)
    {
      sum += d;
      if (d > maxDur)
      {
        maxDur = d;
      }
    }
    stats.avgTradeDurationNs = sum / static_cast<double>(durations.size());
    stats.maxTradeDurationNs = maxDur;
    std::vector<double> sorted = durations;
    std::sort(sorted.begin(), sorted.end());
    const size_t mid = sorted.size() / 2;
    stats.medianTradeDurationNs = (sorted.size() % 2 == 0)
                                      ? 0.5 * (sorted[mid - 1] + sorted[mid])
                                      : sorted[mid];
  }

  stats.sharpeRatio = computeSharpeRatio();
  stats.sortinoRatio = computeSortinoRatio();
  stats.timeWeightedReturn = computeTimeWeightedReturn();
  stats.calmarRatio = computeCalmarRatio(stats.timeWeightedReturn);

  if (!_fills.empty())
  {
    stats.startTimeNs = _fills.front().timestampNs;
    stats.endTimeNs = _fills.back().timestampNs;
  }

  return stats;
}

double BacktestResult::totalPnl() const
{
  return _totalPnl.toDouble();
}

void BacktestResult::markPrice(SymbolId symbol, Price price)
{
  requireFits(price.raw(), kMarkPrice);
  Position& pos = getPosition(symbol);
  pos.mark = price;
  pos.marked = true;
}

void BacktestResult::markPrice(SymbolId symbol, double price)
{
  requireFits(price, kMarkPrice);
  markPrice(symbol, Price::fromDouble(price));
}

OpenPosition BacktestResult::valueOpen(SymbolId symbol, const Position& pos)
{
  const bool isLong = pos.quantity.raw() > 0;
  const Quantity absQty = Quantity::fromRaw(isLong ? pos.quantity.raw() : -pos.quantity.raw());
  OpenPosition out;
  out.symbol = symbol;
  out.side = isLong ? Side::BUY : Side::SELL;
  out.quantity = absQty;
  out.entryPrice = pos.average.price;
  out.markPrice = pos.marked ? pos.mark : pos.lastFillPrice;
  out.unrealizedPnl = closedPnl(pos, absQty, out.markPrice);
  return out;
}

std::vector<OpenPosition> BacktestResult::openPositions() const
{
  std::vector<OpenPosition> out;
  for (size_t sym = 0; sym < kMaxSymbols; ++sym)
  {
    if (_positionsFlat[sym].quantity.raw() != 0)
    {
      out.push_back(valueOpen(static_cast<SymbolId>(sym), _positionsFlat[sym]));
    }
  }
  const size_t flatCount = out.size();
  for (const auto& [id, pos] : _positionsOverflow)
  {
    if (pos.quantity.raw() != 0)
    {
      out.push_back(valueOpen(id, pos));
    }
  }
  std::sort(out.begin() + static_cast<std::ptrdiff_t>(flatCount), out.end(),
            [](const OpenPosition& a, const OpenPosition& b)
            { return a.symbol < b.symbol; });
  return out;
}

Volume BacktestResult::unrealizedPnl() const
{
  Sum sum;
  for (const auto& p : openPositions())
  {
    sum.add(p.unrealizedPnl);
  }
  return sum.total("the unrealized PnL");
}

bool BacktestResult::writeEquityCurveCsv(const std::string& path) const
{
  std::ofstream out(path);
  if (!out)
  {
    return false;
  }
  out.imbue(std::locale::classic());
  out << "timestamp_ns,equity,drawdown_pct\n";
  for (const auto& p : _equityCurve)
  {
    out << p.timestampNs.raw() << ',' << util::formatDouble(p.equity) << ','
        << util::formatDouble(p.drawdownPct) << '\n';
  }
  return static_cast<bool>(out.flush());
}

BacktestResult::Position& BacktestResult::getPosition(SymbolId symbol)
{
  if (symbol < kMaxSymbols) [[likely]]
  {
    return _positionsFlat[symbol];
  }

  for (auto& [id, pos] : _positionsOverflow)
  {
    if (id == symbol)
    {
      return pos;
    }
  }
  _positionsOverflow.emplace_back(symbol, Position{});
  return _positionsOverflow.back().second;
}

void BacktestResult::requireFillFits(const Position& pos, const Fill& fill) const
{
  requireFits(fill.price.raw(), "the price of a fill");
  requireFits(fill.quantity.raw(), "the size of a fill");
  // The value of a fill that only closes, and pays no share of it, may be past
  // the range while its PnL is not.
  if (_config.usePercentageFee && (hasFeeLadder() || flatFeeRate(fill.isMaker) != 0.0))
  {
    requireProductFits(product(fill.price, fill.quantity), kFillValue);
  }

  const int64_t before = pos.quantity.raw();
  const Quantity held = Quantity::fromRaw(before < 0 ? -before : before);
  if (!held.isZero() && (before > 0) != (fill.side == Side::BUY))
  {
    closedPnl(pos, std::min(held, fill.quantity), fill.price);
    return;
  }
  plus(times(pos.average.price, held, kPositionValue),
       times(fill.price, fill.quantity, kPositionValue), kPositionValue);
  plus(held, fill.quantity, kPositionSize);
  if (!held.isZero())
  {
    addRaw(fill.price.raw(), -pos.average.price.raw(), kPriceMove);
  }
}

Volume BacktestResult::closedPnl(const Position& pos, Quantity qty, Price exitPrice)
{
  // Of a price below zero and one above it, both of which fit.
  const int64_t move = addRaw(exitPrice.raw(), -pos.average.price.raw(), kPriceMove);
  requireProductFits(product(Price::fromRaw(move), qty), "the PnL of a position");
  const bool isLong = pos.quantity.raw() > 0;
  const Quantity held = Quantity::fromRaw(isLong ? pos.quantity.raw() : -pos.quantity.raw());
  return pos.average.pnl(held, qty, exitPrice, isLong);
}

void BacktestResult::updatePosition(Position& pos, Side side, Quantity qty, Price price,
                                    UnixNanos timestampNs)
{
  const bool buys = side == Side::BUY;
  const int64_t before = pos.quantity.raw();
  const Quantity held = Quantity::fromRaw(before < 0 ? -before : before);
  if (held.isZero() || (before > 0) == buys)
  {
    pos.average.add(held, qty, price);
    if (held.isZero())
    {
      pos.entryTimeNs = timestampNs;
    }
  }
  else if (qty >= held)
  {
    // Closed in full. What the fill has left opens the other side.
    pos.average = {.price = price};
    pos.entryTimeNs = qty == held ? UnixNanos{} : timestampNs;
  }
  pos.quantity = Quantity::fromRaw(before + (buys ? qty.raw() : -qty.raw()));
}

void BacktestResult::requireTradeFits(Volume pnl, Volume entryFee, Volume exitFee) const
{
  const Volume fee = plus(entryFee, exitFee, "the fee of a trade");
  plus(_totalPnl, pnl, "the total PnL");
  const Volume equity = Sum{}.add(_currentEquity).add(pnl).subtract(fee).total("the equity");
  minus(std::max(_peakEquity, equity), equity, "the drawdown");
}

void BacktestResult::recordTrade(SymbolId symbol, Side side, Price entryPrice, Price exitPrice,
                                 Quantity quantity, UnixNanos entryTimeNs, UnixNanos exitTimeNs,
                                 Volume pnl, Volume entryFee, Volume exitFee)
{
  // Below 2^60 each, and no sum here is made of more than five of them.
  const uint64_t amounts = magnitudeOf(pnl.raw(), _totalPnl.raw()) |
                           magnitudeOf(entryFee.raw(), exitFee.raw()) |
                           magnitudeOf(_currentEquity.raw(), _peakEquity.raw());
  if ((amounts >> 60) != 0) [[unlikely]]
  {
    requireTradeFits(pnl, entryFee, exitFee);
  }
  const Volume fee = Volume::fromRaw(entryFee.raw() + exitFee.raw());

  TradeRecord trade;
  trade.symbol = symbol;
  trade.side = side;
  trade.entryPrice = entryPrice;
  trade.exitPrice = exitPrice;
  trade.quantity = quantity;
  trade.entryTimeNs = entryTimeNs;
  trade.exitTimeNs = exitTimeNs;
  trade.pnl = pnl;
  trade.fee = fee;
  _trades.push_back(trade);

  _totalPnl = Volume::fromRaw(_totalPnl.raw() + pnl.raw());
  // On the way the sum may pass the range and come back.
  _currentEquity = Volume::fromRaw(static_cast<int64_t>(static_cast<uint64_t>(_currentEquity.raw()) +
                                                        static_cast<uint64_t>(pnl.raw()) -
                                                        static_cast<uint64_t>(fee.raw())));

  if (_currentEquity.raw() > _peakEquity.raw())
  {
    _peakEquity = _currentEquity;
  }

  const Volume drawdown = Volume::fromRaw(_peakEquity.raw() - _currentEquity.raw());
  if (drawdown > _maxDrawdown)
  {
    _maxDrawdown = drawdown;
  }

  EquityPoint pt;
  pt.timestampNs = exitTimeNs;
  pt.equity = _currentEquity.toDouble();
  const double peak = _peakEquity.toDouble();
  pt.drawdownPct = (peak > 0.0) ? (drawdown.raw() / static_cast<double>(_peakEquity.raw())) * 100.0 : 0.0;
  if (pt.drawdownPct > _maxDrawdownPct)
  {
    _maxDrawdownPct = pt.drawdownPct;
  }
  _equityCurve.push_back(pt);
}

void BacktestResult::setFeeSchedule(const FeeSchedule& schedule)
{
  _fees = schedule;
  // A schedule bound to an account reads its 30-day notional from that
  // account and writes fills back into it. Unbind the copy and carry the
  // number over by value, so replaying the run neither depends on nor
  // disturbs the venue's live counter. An unbound schedule already owns its
  // rolling window, which the copy brought with it -- there is nothing to
  // carry over in that case.
  _feeBaseNotional30d =
      (schedule.boundAccount() != nullptr) ? schedule.rollingNotional30d() : 0.0;
  _feeBaseApplied = false;
  _fees->clearAccountBinding();
}

bool BacktestResult::hasFeeLadder() const
{
  return _config.usePercentageFee && _fees.has_value() && _fees->tierCount() > 0;
}

double BacktestResult::flatFeeRate(bool isMaker) const
{
  // An untouched config leaves both sides empty and keeps charging feeRate,
  // so results do not move. A rate that is set is used as given, sign and
  // all: a negative one is a rebate the venue pays.
  return (isMaker ? _config.makerFeeRate : _config.takerFeeRate).value_or(_config.feeRate);
}

Volume BacktestResult::computeFee(Price price, Quantity qty, bool isMaker, UnixNanos tsNs)
{
  const bool ladder = hasFeeLadder();
  if (ladder && !_feeBaseApplied)
  {
    // First fill of the replay: now there is a timestamp to stamp the
    // pre-run volume with, so it sits inside the 30-day window rather than
    // at the epoch, where the first eviction would drop it.
    _feeBaseApplied = true;
    if (_feeBaseNotional30d > 0.0)
    {
      _fees->recordFill(tsNs.raw(), _feeBaseNotional30d);
    }
  }
  const Volume fee = feeOf(price, qty, isMaker, tsNs);
  if (ladder)
  {
    _fees->recordFill(tsNs.raw(), (price * qty).toDouble());
  }
  return fee;
}

Volume BacktestResult::feeOf(Price price, Quantity qty, bool isMaker, UnixNanos tsNs)
{
  if (!_config.usePercentageFee)
  {
    return toAmount(_config.fixedFeePerTrade, kFee);
  }

  if (hasFeeLadder())
  {
    const double notional = (price * qty).toDouble();
    return toAmount(_fees->feeFor(tsNs.raw(), notional, isMaker), kFee);
  }

  const double rate = flatFeeRate(isMaker);
  if (rate == 0.0)
  {
    return Volume{};
  }
  const double fee = (price * qty).toDouble() * rate;
  requireFits(fee, kFee);
  return Volume::fromRaw(static_cast<int64_t>(fee * static_cast<double>(Volume::Scale)));
}

namespace
{
// Builds the per-period return series from the equity curve. Each return is
// relative to the previous equity point (or to initialCapital for the first
// point). Risk-free rate is subtracted so returns are already "excess".
std::vector<double> buildReturnSeries(const std::vector<EquityPoint>& curve,
                                      double initialCapital, double riskFreeRate)
{
  std::vector<double> r;
  if (curve.empty() || initialCapital <= 0.0)
  {
    return r;
  }
  r.reserve(curve.size());
  double prev = initialCapital;
  for (const auto& pt : curve)
  {
    if (prev <= 0.0)
    {
      break;
    }
    r.push_back((pt.equity - prev) / prev - riskFreeRate);
    prev = pt.equity;
  }
  return r;
}
}  // namespace

double BacktestResult::computeSharpeRatio() const
{
  const auto returns = buildReturnSeries(_equityCurve, _config.initialCapital,
                                         _config.riskFreeRate);
  if (returns.size() < 2)
  {
    return 0.0;
  }

  double sum = 0.0;
  double sumSq = 0.0;
  for (double r : returns)
  {
    sum += r;
    sumSq += r * r;
  }
  const double n = static_cast<double>(returns.size());
  const double mean = sum / n;
  const double variance = (sumSq / n) - mean * mean;
  if (variance <= 0.0)
  {
    return 0.0;
  }
  const double stddev = std::sqrt(variance);
  const double annualization = std::sqrt(_config.metricsAnnualizationFactor);
  return (mean / stddev) * annualization;
}

double BacktestResult::computeSortinoRatio() const
{
  const auto returns = buildReturnSeries(_equityCurve, _config.initialCapital,
                                         _config.riskFreeRate);
  if (returns.size() < 2)
  {
    return 0.0;
  }

  double sum = 0.0;
  double downsideSumSq = 0.0;
  for (double r : returns)
  {
    sum += r;
    if (r < 0.0)
    {
      downsideSumSq += r * r;
    }
  }
  const double n = static_cast<double>(returns.size());
  const double mean = sum / n;
  const double downsideStddev = std::sqrt(downsideSumSq / n);
  if (downsideStddev <= 0.0)
  {
    return 0.0;
  }
  const double annualization = std::sqrt(_config.metricsAnnualizationFactor);
  return (mean / downsideStddev) * annualization;
}

double BacktestResult::computeCalmarRatio(double twr) const
{
  if (_trades.empty() || _maxDrawdown.raw() <= 0 || _config.initialCapital <= 0.0)
  {
    return 0.0;
  }

  const double maxDDPct = _maxDrawdownPct / 100.0;
  if (maxDDPct <= 0.0)
  {
    return 0.0;
  }

  // Annualize the cumulative TWR using the trade-based sampling rate.
  // periods per year = metricsAnnualizationFactor (e.g. 252 for daily sampling).
  // If we observed n periods, annualized return = (1 + twr)^(periodsPerYear/n) - 1.
  //
  // With very few sampled periods this exponent explodes: two points against
  // a 252-periods-per-year factor raises (1 + twr) to the 126th power, which
  // produced Calmar values on the order of 1e124 on short equity curves.
  // Refuse to annualize below a minimum sample count instead of extrapolating
  // a two-point curve into a bogus "per year" figure.
  static constexpr double kMinCalmarPeriods = 5.0;
  const double periods = static_cast<double>(_equityCurve.size());
  if (periods < kMinCalmarPeriods)
  {
    return 0.0;
  }
  const double ratio = _config.metricsAnnualizationFactor / periods;
  const double annualizedReturn = std::pow(1.0 + twr, ratio) - 1.0;
  return annualizedReturn / maxDDPct;
}

double BacktestResult::computeTimeWeightedReturn() const
{
  // TWR chains per-period returns computed from consecutive equity points.
  // Returns the cumulative product minus 1 (i.e. total period return).
  if (_equityCurve.empty() || _config.initialCapital <= 0.0)
  {
    return 0.0;
  }

  double prev = _config.initialCapital;
  double product = 1.0;
  for (const auto& pt : _equityCurve)
  {
    if (prev <= 0.0)
    {
      break;
    }
    const double r = (pt.equity - prev) / prev;
    product *= (1.0 + r);
    prev = pt.equity;
  }
  return product - 1.0;
}

}  // namespace lrvx
