/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// A backtest run on a venue stack keeps the stack's account: fills, fees,
// funding and liquidations end up in one set of books. The numbers in this file
// are worked out by hand from the prices of the tapes.

#include "lrvx/backtest/backtest_runner.h"
#include "lrvx/backtest/latency_model.h"
#include "lrvx/backtest/venue_stack.h"
#include "lrvx/engine/symbol_registry.h"
#include "lrvx/execution/abstract_execution_listener.h"
#include "lrvx/execution/rate_limit_policy.h"
#include "lrvx/killswitch/abstract_killswitch.h"
#include "lrvx/replay/abstract_event_reader.h"
#include "lrvx/replay/binary_format_v1.h"
#include "lrvx/replay/recording_metadata.h"
#include "lrvx/replay/writers/binary_log_writer.h"
#include "lrvx/risk/abstract_risk_manager.h"
#include "lrvx/strategy/strategy.h"

#include "support/simulator_harness.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <iomanip>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

using namespace lrvx;
using test_simulator::nameOf;
using test_simulator::Trail;

namespace
{

constexpr int64_t kSec = 1'000'000'000;
constexpr int64_t kHour = 3600 * kSec;
// A midnight, so a multiple of eight hours. Every time in this file is written
// in seconds after it.
constexpr int64_t kT0 = 1'767'225'600LL * kSec;

constexpr SymbolId A = 1;
constexpr SymbolId B = 2;
constexpr SubscriberId kBotId = 1;

int64_t ns(double second) { return kT0 + std::llround(second * 1e9); }
constexpr double hours(double n) { return n * 3600.0; }

// To the sixth decimal, without trailing zeros.
std::string num(double value)
{
  std::ostringstream out;
  out << std::setprecision(15) << std::round(value * 1e6) / 1e6 + 0.0;
  return out.str();
}

std::string secondOf(UnixNanos time)
{
  return num(static_cast<double>(time.raw() - kT0) / 1e9);
}

std::string labelOf(SymbolId sym)
{
  return sym == A ? "A" : sym == B ? "B"
                                   : "#" + std::to_string(sym);
}

// ===== Market data =====

using Tape = std::vector<replay::ReplayEvent>;
using Bars = std::vector<BarEvent>;
using Levels = std::vector<std::pair<double, double>>;  // price, quantity

// The side is the aggressor: 0 for a buyer, 1 for a seller.
replay::ReplayEvent trade(double second, double price, SymbolId sym = A, double qty = 10.0,
                          uint8_t side = 0)
{
  replay::ReplayEvent ev{};
  ev.type = replay::EventType::Trade;
  ev.timestamp_ns = ns(second);
  ev.trade.exchange_ts_ns = ev.timestamp_ns;
  ev.trade.recv_ts_ns = ev.timestamp_ns;
  ev.trade.symbol_id = sym;
  ev.trade.price_raw = Price::fromDouble(price).raw();
  ev.trade.qty_raw = Quantity::fromDouble(qty).raw();
  ev.trade.side = side;
  return ev;
}

replay::ReplayEvent book(double second, const Levels& bids, const Levels& asks,
                         replay::EventType type = replay::EventType::BookSnapshot, SymbolId sym = A)
{
  const auto levels = [](const Levels& side)
  {
    std::vector<replay::BookLevel> out;
    for (const auto& [price, qty] : side)
    {
      out.push_back({Price::fromDouble(price).raw(), Quantity::fromDouble(qty).raw()});
    }
    return out;
  };
  replay::ReplayEvent ev{};
  ev.type = type;
  ev.timestamp_ns = ns(second);
  ev.book_header.exchange_ts_ns = ev.timestamp_ns;
  ev.book_header.recv_ts_ns = ev.timestamp_ns;
  ev.book_header.symbol_id = sym;
  ev.book_header.bid_count = static_cast<uint16_t>(bids.size());
  ev.book_header.ask_count = static_cast<uint16_t>(asks.size());
  ev.book_header.type = type == replay::EventType::BookSnapshot ? 0 : 1;
  ev.bids = levels(bids);
  ev.asks = levels(asks);
  return ev;
}

// One trade a second from second 1 on.
Tape trades(const std::vector<double>& prices, SymbolId sym = A)
{
  Tape tape;
  for (const double price : prices)
  {
    tape.push_back(trade(static_cast<double>(tape.size() + 1), price, sym));
  }
  return tape;
}

// Trades from 50000 on, one a second, each `step` away from the one before.
Tape walk(int count, double step)
{
  std::vector<double> prices;
  for (int i = 0; i < count; ++i)
  {
    prices.push_back(50000.0 + step * i);
  }
  return trades(prices);
}

struct Prices
{
  double open;
  double high;
  double low;
  double close;
};

Prices flat(double price) { return {price, price, price, price}; }

// The bar from second `from` to second `to`.
BarEvent bar(double from, double to, const Prices& p, SymbolId sym = A)
{
  BarEvent ev{};
  ev.symbol = sym;
  ev.barType = BarType::Time;
  ev.bar.open = Price::fromDouble(p.open);
  ev.bar.high = Price::fromDouble(p.high);
  ev.bar.low = Price::fromDouble(p.low);
  ev.bar.close = Price::fromDouble(p.close);
  ev.bar.volume = Volume::fromDouble(1000.0);
  ev.bar.startTime = TimePoint{std::chrono::nanoseconds{ns(from)}};
  ev.bar.endTime = TimePoint{std::chrono::nanoseconds{ns(to)}};
  return ev;
}

// A bar that ends at second `to` and does not say when it opened.
BarEvent unopened(double to, const Prices& p, SymbolId sym = A)
{
  BarEvent ev = bar(to, to, p, sym);
  ev.bar.startTime = TimePoint{};
  return ev;
}

// The same bars with the two symbols of every pair in either order.
std::vector<Bars> eitherOrder(const std::vector<std::pair<BarEvent, BarEvent>>& pairs)
{
  std::vector<Bars> both(2);
  for (const auto& [first, second] : pairs)
  {
    both[0].push_back(first);
    both[0].push_back(second);
    both[1].push_back(second);
    both[1].push_back(first);
  }
  return both;
}

class TapeReader : public replay::IMultiSegmentReader
{
 public:
  explicit TapeReader(const Tape& tape) : _tape(tape) {}

  uint64_t forEach(EventCallback callback) override
  {
    return forEachFrom(INT64_MIN, std::move(callback));
  }
  uint64_t forEachFrom(int64_t fromNs, EventCallback callback) override
  {
    uint64_t count = 0;
    for (const auto& ev : _tape)
    {
      if (ev.timestamp_ns < fromNs)
      {
        continue;
      }
      if (!callback(ev))
      {
        break;
      }
      ++count;
    }
    return count;
  }
  const std::vector<replay::SegmentInfo>& segments() const override { return _segments; }
  uint64_t totalEvents() const override { return _tape.size(); }

 private:
  const Tape& _tape;
  std::vector<replay::SegmentInfo> _segments;
};

// The tape in a folder of its own, removed at the end.
class TapeFolder
{
 public:
  explicit TapeFolder(const Tape& tape)
      : path(std::filesystem::temp_directory_path() /
             ("lrvx_run_account_" + std::to_string(std::random_device{}())))
  {
    std::filesystem::create_directories(path);
    replay::WriterConfig cfg;
    cfg.output_dir = path;
    cfg.create_index = false;
    replay::RecordingMetadata meta;
    meta.exchange = "test";
    replay::SymbolInfo info;
    info.symbol_id = A;
    info.name = "S1";
    meta.symbols.push_back(info);
    cfg.metadata = meta;
    replay::BinaryLogWriter writer(cfg);
    for (const auto& ev : tape)
    {
      writer.writeTrade(ev.trade);
    }
    writer.close();
  }
  ~TapeFolder()
  {
    std::error_code ignored;
    std::filesystem::remove_all(path, ignored);
  }
  TapeFolder(const TapeFolder&) = delete;
  TapeFolder& operator=(const TapeFolder&) = delete;

  const std::filesystem::path path;
};

// ===== The run =====

// Numbers its orders from 1 in every run.
class Bot : public Strategy
{
 public:
  using Strategy::position;

  Bot(const std::vector<SymbolId>& symbols, const SymbolRegistry& registry)
      : Strategy(kBotId, symbols, registry)
  {
  }

  std::function<void()> onStart;
  std::function<void()> onStop;
  std::function<void(int64_t)> onMarket;
  std::function<void(const OrderEvent&)> onFilled;
  std::function<void(const OrderEvent&)> onUpdate;

  void start() override
  {
    _sentBefore = _sent;
    onStart();
  }
  void stop() override
  {
    if (onStop)
    {
      onStop();
    }
  }

  OrderId buy(double qty, SymbolId sym = A) { return sent(emitMarketBuy(sym, quantity(qty))); }
  OrderId sell(double qty, SymbolId sym = A) { return sent(emitMarketSell(sym, quantity(qty))); }
  OrderId limitBuy(double price, double qty, SymbolId sym = A)
  {
    return sent(emitLimitBuy(sym, Price::fromDouble(price), quantity(qty)));
  }
  OrderId limitSell(double price, double qty, SymbolId sym = A)
  {
    return sent(emitLimitSell(sym, Price::fromDouble(price), quantity(qty)));
  }
  OrderId stopSell(double trigger, double qty, SymbolId sym = A)
  {
    return sent(emitStopMarket(sym, Side::SELL, Price::fromDouble(trigger), quantity(qty)));
  }
  OrderId stopBuy(double trigger, double qty, SymbolId sym = A)
  {
    return sent(emitStopMarket(sym, Side::BUY, Price::fromDouble(trigger), quantity(qty)));
  }
  OrderId takeProfitSell(double trigger, double qty, SymbolId sym = A)
  {
    return sent(emitTakeProfitMarket(sym, Side::SELL, Price::fromDouble(trigger), quantity(qty)));
  }
  void modify(OrderId id, double price, double qty)
  {
    emitModify(id, Price::fromDouble(price), quantity(qty));
  }
  // Cancels the order and sends another one under its id.
  void sendAgain(OrderId id, double price, double qty)
  {
    emitCancel(id);
    limitBuyAs(id, price, qty);
  }
  void limitBuyAs(OrderId id, double price, double qty)
  {
    emit(Signal::limitBuy(A, Price::fromDouble(price), quantity(qty), id));
  }
  // All that is held, by an order that can only reduce.
  OrderId closeAll(SymbolId sym = A) { return sent(emitClosePosition(sym)); }

  // "3" for the third order of the run, "close" for an order it did not send.
  std::string numberOf(OrderId id) const
  {
    return (id >> 32) == kBotId ? std::to_string((id & 0xffff'ffffULL) - _sentBefore) : "close";
  }

 protected:
  void onSymbolTrade(SymbolContext&, const TradeEvent& ev) override
  {
    onMarket(ev.trade.exchangeTsNs.raw());
  }
  void onSymbolBook(SymbolContext&, const BookUpdateEvent& ev) override
  {
    onMarket(ev.update.exchangeTsNs.raw());
  }
  void onSymbolBar(SymbolContext&, const BarEvent& ev) override
  {
    onMarket(ev.bar.endTime.time_since_epoch().count());
  }
  void onSymbolFill(SymbolContext&, const OrderEvent& ev) override { onFilled(ev); }
  void onSymbolOrderUpdate(SymbolContext&, const OrderEvent& ev) override
  {
    if (onUpdate)
    {
      onUpdate(ev);
    }
  }

 private:
  static Quantity quantity(double qty) { return Quantity::fromDouble(qty); }
  OrderId sent(OrderId id)
  {
    _sent = id & 0xffff'ffffULL;
    return id;
  }

  uint64_t _sent{0};
  uint64_t _sentBefore{0};
};

enum class Attach
{
  Tracked,       // setVenueStack(&stack)
  Untracked,     // setVenueStack(&stack, false)
  ExecutorOnly,  // setSimulatedExecutor(...)
};

struct RigSetup
{
  double equity{10000.0};
  std::optional<double> tick{0.01};
  std::vector<SymbolId> symbols{A, B};
  Attach attach{Attach::Tracked};
  // Another number than the equity of the account by default.
  double configCapital{250000.0};
  // For a stack whose fee schedule has no tiers.
  std::optional<double> makerFeeRate{};
  std::optional<double> takerFeeRate{};
};

// A runner on a venue stack with one strategy, and what happened in the last
// run. After every tracked run the books of the account are compared with the
// result.
class Rig
{
  std::unique_ptr<VenueStack> _ownStack;

 public:
  using Action = std::function<void(Bot&)>;

  explicit Rig(const RigSetup& setup = {})
      : Rig(VenueStack::binance_um_futures(7, setup.equity), setup)
  {
  }
  Rig(VenueStack&& venue, const RigSetup& setup)
      : Rig(std::make_unique<VenueStack>(std::move(venue)), nullptr, setup)
  {
  }
  // On a stack that other runners use too.
  Rig(VenueStack& venue, const RigSetup& setup) : Rig(nullptr, &venue, setup) {}

 private:
  Rig(std::unique_ptr<VenueStack> own, VenueStack* shared, const RigSetup& setup)
      : _ownStack(std::move(own)),
        stack(shared != nullptr ? *shared : *_ownStack),
        bot(registered(registry, setup), registry),
        runner(configOf(setup)),
        _setup(setup),
        _listener(*this)
  {
    bot.onStart = [this]
    { _done.clear(); };
    bot.onMarket = [this](int64_t time)
    { marketCallback(time); };
    bot.onFilled = [this](const OrderEvent& ev)
    {
      books.push_back(lineOf(ev) + " | " + num(account().equity().toDouble()) + " | " + legs());
      if (onFill)
      {
        onFill(bot, bot.numberOf(ev.order.id));
      }
    };
    runner.setStrategy(&bot);
    runner.addExecutionListener(&_listener);
    switch (setup.attach)
    {
      case Attach::Tracked:
        runner.setVenueStack(&stack);
        break;
      case Attach::Untracked:
        runner.setVenueStack(&stack, false);
        break;
      case Attach::ExecutorOnly:
        runner.setSimulatedExecutor(&stack.executor(), &stack.clock());
        break;
    }
  }

 public:
  // What the strategy does in its first market callback of a moment.
  void at(double second, Action action) { _actions[ns(second)].push_back(std::move(action)); }

  // One settlement for every symbol at each of these times.
  void funding(const std::vector<std::pair<double, double>>& rates)
  {
    std::vector<std::pair<int64_t, double>> tape;
    for (const auto& [second, rate] : rates)
    {
      tape.emplace_back(ns(second), rate);
    }
    stack.funding() = FundingSchedule::tape(std::move(tape));
  }

  const BacktestStats& run(const Tape& tape)
  {
    TapeReader reader(tape);
    return play([&](BacktestRunner& r)
                { return r.run(reader); });
  }
  const BacktestStats& runBars(const Bars& bars)
  {
    return play([&](BacktestRunner& r)
                { return r.runBars(bars); });
  }
  const BacktestStats& play(const std::function<BacktestResult(BacktestRunner&)>& how)
  {
    fills.clear();
    books.clear();
    orders.clear();
    seen.clear();
    _heard.clear();
    result.emplace(how(runner));
    stats = result->computeStats();
    if (_setup.attach == Attach::Tracked)
    {
      expectOneSetOfBooks();
    }
    return stats;
  }

  Account& account() { return stack.account(); }

  // "A 2@50000, B -1@1000", "flat" without a position.
  std::string legs()
  {
    std::map<SymbolId, std::string> held;
    for (const LeveragedPosition& p : account().positions())
    {
      held[p.symbol] += (held[p.symbol].empty() ? "" : "+") + num(p.quantity.toDouble()) + "@" +
                        num(p.entryPrice.toDouble());
    }
    return joined(held);
  }

  // "2.5: A 2@50100 x 0.001 = -100.2"
  Trail payments() const
  {
    Trail lines;
    std::vector<FundingPayment> all = result->fundingPayments();
    std::stable_sort(all.begin(), all.end(), [](const FundingPayment& a, const FundingPayment& b)
                     { return std::pair(a.timestampNs.raw(), a.symbol) <
                              std::pair(b.timestampNs.raw(), b.symbol); });
    for (const FundingPayment& p : all)
    {
      lines.push_back(secondOf(p.timestampNs) + ": " + labelOf(p.symbol) + " " +
                      num(p.positionSigned) + "@" + num(p.markPrice) + " x " + num(p.rate) + " = " +
                      num(p.amount));
    }
    return lines;
  }

  SymbolRegistry registry;
  VenueStack& stack;
  Bot bot;
  BacktestRunner runner;
  std::optional<BacktestResult> result;
  BacktestStats stats;

  std::function<void(Bot&, const std::string&)> onFill;

  Trail fills;   // "2: 1 buy 2@50000", "49: close sell 2@45200"
  Trail books;   // a fill and what the strategy read in on_fill: "... | 9960 | A 2@50000"
  Trail orders;  // fills, cancels and refusals: "49: CANCELED 2", "49: FILLED close"
  Trail seen;    // a market callback: "2: 9960 + 200 | A 2@50000", balance + unrealised PnL

 private:
  struct Listener : IOrderExecutionListener
  {
    explicit Listener(Rig& r) : IOrderExecutionListener(77), rig(r) {}
    void onOrderEvent(const OrderEvent& ev) override
    {
      switch (ev.status)
      {
        case OrderEventStatus::PARTIALLY_FILLED:
        case OrderEventStatus::FILLED:
          rig.fills.push_back(rig.lineOf(ev));
          rig._heard.push_back(rig.lineOf(ev) + " | " +
                               num(rig.account().equity().toDouble()) + " | " + rig.legs());
          break;
        case OrderEventStatus::CANCELED:
        case OrderEventStatus::EXPIRED:
        case OrderEventStatus::REJECTED:
        case OrderEventStatus::REJECTED_RATE_LIMIT:
          break;
        default:
          return;
      }
      rig.orders.push_back(secondOf(rig.runner.clock().nowNs()) + ": " + nameOf(ev.status) + " " +
                           rig.bot.numberOf(ev.order.id));
    }
    Rig& rig;
  };

  static std::vector<SymbolId> registered(SymbolRegistry& registry, const RigSetup& setup)
  {
    const SymbolId last = *std::max_element(setup.symbols.begin(), setup.symbols.end());
    for (SymbolId id = 1; id <= last; ++id)
    {
      SymbolInfo info;
      info.exchange = "test";
      info.symbol = "S" + std::to_string(id);
      if (setup.tick)
      {
        info.tickSize = Price::fromDouble(*setup.tick);
        info.tickSizeKnown = true;
      }
      EXPECT_EQ(registry.registerSymbol(info), id);
    }
    return setup.symbols;
  }

  static BacktestConfig configOf(const RigSetup& setup)
  {
    BacktestConfig config;
    config.initialCapital = setup.configCapital;
    config.makerFeeRate = setup.makerFeeRate;
    config.takerFeeRate = setup.takerFeeRate;
    return config;
  }

  static std::string joined(const std::map<SymbolId, std::string>& held)
  {
    std::string out;
    for (const auto& [sym, leg] : held)
    {
      out += (out.empty() ? "" : ", ") + labelOf(sym) + " " + leg;
    }
    return out.empty() ? "flat" : out;
  }

  std::string lineOf(const OrderEvent& ev)
  {
    return secondOf(runner.clock().nowNs()) + ": " +
           (ev.order.symbol == A ? "" : labelOf(ev.order.symbol) + " ") +
           bot.numberOf(ev.order.id) + (ev.order.side == Side::BUY ? " buy " : " sell ") +
           num(ev.fillQty.toDouble()) + "@" + num(ev.fillPrice.toDouble());
  }

  void marketCallback(int64_t time)
  {
    seen.push_back(secondOf(UnixNanos::fromRaw(time)) + ": " +
                   num(account().equity().toDouble()) + " + " +
                   num(account().totalUnrealisedPnl().toDouble()) + " | " + legs());
    if (const auto it = _actions.find(time); it != _actions.end() && _done.insert(time).second)
    {
      for (const Action& action : it->second)
      {
        action(bot);
      }
    }
  }

  void expectOneSetOfBooks()
  {
    const double balance = account().equity().toDouble();
    EXPECT_NEAR(balance, stats.finalCapital, 1e-6);
    EXPECT_NEAR(balance + account().totalUnrealisedPnl().toDouble(), stats.finalEquity, 1e-6);
    EXPECT_NEAR(stats.netPnl,
                stats.totalPnl - stats.totalFees + stats.totalFunding + stats.coveredLoss, 1e-6);
    EXPECT_NEAR(stats.finalCapital, stats.initialCapital + stats.netPnl, 1e-6);
    EXPECT_NEAR(stats.finalEquity, stats.finalCapital + stats.unrealizedPnl, 1e-6);
    EXPECT_NEAR(stats.returnPct, stats.netPnl / stats.initialCapital * 100.0, 1e-6);

    double paid = 0.0;
    for (const FundingPayment& p : result->fundingPayments())
    {
      paid += p.amount;
    }
    EXPECT_NEAR(paid, stats.totalFunding, 1e-6);

    std::map<SymbolId, std::string> open;
    for (const OpenPosition& p : result->openPositions())
    {
      open[p.symbol] = num(p.side == Side::BUY ? p.quantity.toDouble() : -p.quantity.toDouble()) +
                       "@" + num(p.entryPrice.toDouble());
      EXPECT_EQ(num(bot.position(p.symbol).toDouble()),
                num(p.side == Side::BUY ? p.quantity.toDouble() : -p.quantity.toDouble()));
    }
    EXPECT_EQ(legs(), joined(open));
    EXPECT_EQ(books, _heard) << "a listener and the strategy read different books";
    EXPECT_EQ(fills.size(), result->fills().size());
  }

  RigSetup _setup;
  Listener _listener;
  std::map<int64_t, std::vector<Action>> _actions;
  std::set<int64_t> _done;
  Trail _heard;
};

Rig::Action buys(double qty, SymbolId sym = A)
{
  return [=](Bot& b)
  { b.buy(qty, sym); };
}
Rig::Action sells(double qty, SymbolId sym = A)
{
  return [=](Bot& b)
  { b.sell(qty, sym); };
}

// A position that somebody else has on the engine of the venue.
LeveragedPosition held(uint64_t account, SymbolId sym, double qty, double entry, double equity)
{
  LeveragedPosition p;
  p.accountId = account;
  p.symbol = sym;
  p.quantity = Quantity::fromDouble(qty);
  p.entryPrice = Price::fromDouble(entry);
  p.equity = Volume::fromDouble(equity);
  return p;
}

void expectNear(double value, double expected) { EXPECT_NEAR(value, expected, 1e-6); }

std::string joinedLines(const Trail& lines)
{
  std::string out;
  for (const auto& line : lines)
  {
    out += line + "\n";
  }
  return out;
}

Trail sorted(Trail lines)
{
  std::sort(lines.begin(), lines.end());
  return lines;
}

// The call ends with this error, and the error has the word in it.
template <class Error>
testing::AssertionResult refuses(const std::function<void()>& call, const std::string& word)
{
  try
  {
    call();
  }
  catch (const Error& e)
  {
    if (std::string(e.what()).find(word) != std::string::npos)
    {
      return testing::AssertionSuccess();
    }
    return testing::AssertionFailure() << "the error is: " << e.what();
  }
  catch (const std::exception& e)
  {
    return testing::AssertionFailure() << "an error of another type: " << e.what();
  }
  return testing::AssertionFailure() << "the run was not refused";
}

}  // namespace

// ===== One set of books =====

TEST(BacktestRunAccount, HoldsWhatTheRunHoldsAfterEveryFill)
{
  Rig rig;
  rig.at(1, buys(2));
  rig.at(2, buys(2));
  rig.at(3, sells(5));  // from 4 long to 1 short in one fill
  rig.at(4, buys(0.5));

  rig.run(trades({50000, 51000, 52000, 51000, 50000}));

  EXPECT_EQ(rig.books, (Trail{"1: 1 buy 2@50000 | 9960 | A 2@50000",
                              "2: 2 buy 2@51000 | 9919.2 | A 4@50500",
                              "3: 3 sell 5@52000 | 15815.2 | A -1@52000",
                              "4: 4 buy 0.5@51000 | 16305 | A -0.5@52000"}));
  expectNear(rig.stats.totalPnl, 6500.0);
  expectNear(rig.stats.totalFees, 195.0);
  expectNear(rig.stats.finalCapital, 16305.0);
  expectNear(rig.stats.finalEquity, 17305.0);
  EXPECT_EQ(rig.stats.totalFunding, 0.0);
  EXPECT_EQ(rig.stats.coveredLoss, 0.0);
  EXPECT_EQ(rig.stats.liquidations, 0u);
}

TEST(BacktestRunAccount, FollowsAnOrderThatTradesInParts)
{
  Rig rig;
  rig.at(1, [](Bot& b)
         { b.limitBuy(49900, 2); });

  rig.stack.executor().setQueueModel(QueueModel::TOB, 1);
  // One unit waits at 49900 before the order, and sellers trade with both.
  rig.run({book(0.5, {{49900, 1}}, {{50000, 1}}), trade(1, 50000), trade(2, 49900, A, 1.5, 1),
           trade(3, 49900, A, 5, 1)});

  EXPECT_EQ(rig.books, (Trail{"2: 1 buy 0.5@49900 | 9995.01 | A 0.5@49900",
                              "3: 1 buy 1.5@49900 | 9980.04 | A 2@49900"}));
}

// Four millions of a coin for 51.34. Their average of 0.000012835 is shown as
// 0.00001283, and the 0.02 between the two are in the balance all the same.
TEST(BacktestRunAccount, TheBalanceCountsTheWholeCostOfACheapCoin)
{
  for (const bool isLong : {true, false})
  {
    SCOPED_TRACE(isLong ? "long" : "short");
    const auto opens = isLong ? buys : sells;
    const auto closes = isLong ? sells : buys;
    std::vector<int64_t> entries;
    Rig rig({.tick = 0.00000001});
    rig.onFill = [&](Bot&, const std::string&)
    {
      for (const LeveragedPosition& p : rig.account().positions())
      {
        entries.push_back(p.entryPrice.raw());
      }
    };
    rig.at(1, opens(1e6, A));
    rig.at(2, opens(3e6, A));
    rig.at(3, closes(2e6, A));
    rig.at(4, closes(1e6, A));
    rig.at(5, closes(1e6, A));

    rig.run({trade(1, 0.00001234, A, 1e7), trade(2, 0.00001300, A, 1e7),
             trade(3, 0.00001300, A, 1e7), trade(4, 0.00001310, A, 1e7),
             trade(5, 0.00001310, A, 1e7)});

    EXPECT_EQ(entries, (std::vector<int64_t>{1234, 1283, 1283, 1283}));
    std::vector<int64_t> won;
    for (const TradeRecord& closed : rig.result->trades())
    {
      won.push_back(closed.pnl.raw());
    }
    // 26.00 - 25.67, and 13.10 - 12.835 twice.
    const int64_t sign = isLong ? 1 : -1;
    EXPECT_EQ(won, (std::vector<int64_t>{sign * 33'000'000, sign * 26'500'000, sign * 26'500'000}));
    // The fees are 0.04 % of 12.34, 39, 26, 13.1 and 13.1.
    EXPECT_EQ(rig.account().equity().raw(), 1'000'000'000'000 + sign * 86'000'000 - 4'141'600);
  }
}

// The same four millions are sold by limit orders on the way up, and the second
// order leaves 100000 coins short.
TEST(BacktestRunAccount, TheWholeCostOfACheapCoinSetsTheLiquidationPriceOfABar)
{
  Rig rig({.equity = 10.0, .tick = 0.00000001});
  rig.at(1, buys(1e6));
  rig.at(2, [](Bot& b)
         {
           b.buy(3e6);
           b.limitSell(0.00001310, 2e6);
           b.limitSell(0.00001320, 2.1e6); });

  rig.runBars({bar(0, 1, flat(0.00001234)), bar(1, 2, flat(0.00001234)),
               bar(2, 3, {0.00001300, 0.0002, 0.00001300, 0.0002})});

  std::vector<std::pair<int64_t, int64_t>> closed;  // exit price, PnL
  for (const TradeRecord& t : rig.result->trades())
  {
    closed.emplace_back(t.exitPrice.raw(), t.pnl.raw());
  }
  // 26.2 - 25.67 and 26.4 - 25.67. The fees are 0.04 % of 12.34 and 39, and
  // 0.02 % of 26.2 and 27.72, which leaves a balance of 11.22868.
  // 11.22868 + 1.32 - 100000P < 100000P x 0.004 above 0.000124986853, and a
  // cent more in the balance would move that by ten ticks.
  EXPECT_EQ(closed, (std::vector<std::pair<int64_t, int64_t>>{
                        {1310, 53'000'000}, {1320, 73'000'000}, {12499, -1'117'900'000}}));
  EXPECT_EQ(rig.stats.liquidations, 1u);
  EXPECT_EQ(rig.legs(), "flat");
  // 11.22868 - 11.179 - 0.04 % of 12.499
  EXPECT_EQ(rig.account().equity().raw(), 4'468'040);
}

TEST(BacktestRunAccount, KeepsALegForEachSymbol)
{
  Rig rig;
  rig.at(1, buys(1, A));
  rig.at(2, sells(10, B));
  rig.at(3, sells(1, A));

  rig.run({trade(1, 50000, A), trade(2, 2000, B), trade(3, 50100, A), trade(4, 2010, B)});

  EXPECT_EQ(rig.books, (Trail{"1: 1 buy 1@50000 | 9980 | A 1@50000",
                              "2: B 2 sell 10@2000 | 9972 | A 1@50000, B -10@2000",
                              "3: 3 sell 1@50100 | 10051.96 | B -10@2000"}));
  expectNear(rig.stats.finalEquity, 9951.96);
}

TEST(BacktestRunAccount, IsMarkedAtThePriceTheStrategySees)
{
  Rig onTrades;
  onTrades.at(1, buys(2));
  onTrades.run(trades({50000, 50100, 49900}));
  EXPECT_EQ(onTrades.seen, (Trail{"1: 10000 + 0 | flat", "2: 9960 + 200 | A 2@50000",
                                  "3: 9960 + -200 | A 2@50000"}));

  Rig onBars;
  onBars.at(1, buys(2));
  onBars.runBars({bar(0, 1, flat(50000)), bar(1, 2, {50000, 50500, 49500, 50200})});
  EXPECT_EQ(onBars.seen, (Trail{"1: 10000 + 0 | flat", "2: 9960 + 400 | A 2@50000"}));
}

TEST(BacktestRunAccount, WorksForASymbolWithAHighId)
{
  constexpr SymbolId kFar = 300;
  const RigSetup far{.symbols = {kFar}};

  Rig onTrades(far);
  onTrades.at(1, buys(2, kFar));
  onTrades.funding({{2.5, 0.001}});
  onTrades.run(trades({50000, 50100, 45200}, kFar));
  EXPECT_EQ(onTrades.books, (Trail{"1: #300 1 buy 2@50000 | 9960 | #300 2@50000",
                                   "3: #300 close sell 2@45200 | 223.64 | flat"}));
  EXPECT_EQ(onTrades.payments(), (Trail{"2.5: #300 2@50100 x 0.001 = -100.2"}));

  Rig onBars(far);
  onBars.at(1, buys(2, kFar));
  onBars.runBars({bar(0, 1, flat(50000), kFar), bar(1, 2, {50000, 50000, 45200, 48000}, kFar)});
  EXPECT_EQ(onBars.fills,
            (Trail{"2: #300 1 buy 2@50000", "2: #300 close sell 2@45246.23"}));
  expectNear(onBars.stats.finalCapital, 416.263016);

  Rig onBooks(far);
  onBooks.at(1, buys(10, kFar));
  onBooks.run({book(1, {{99, 100}}, {{101, 100}}, replay::EventType::BookSnapshot, kFar),
               book(2, {{102, 100}}, {{104, 100}}, replay::EventType::BookSnapshot, kFar)});
  expectNear(onBooks.stats.unrealizedPnl, 20.0);
}

// ===== The capital of the run =====

TEST(BacktestRunAccount, TheCapitalOfTheRunIsTheEquityOfTheAccount)
{
  Rig rig;  // the config says 250000
  rig.at(1, buys(2));
  rig.at(2, sells(2));

  rig.run(trades({50000, 51000}));

  expectNear(rig.stats.initialCapital, 10000.0);
  expectNear(rig.stats.netPnl, 1919.2);
  expectNear(rig.stats.finalCapital, 11919.2);
  expectNear(rig.stats.returnPct, 19.192);
  ASSERT_EQ(rig.result->equityCurve().size(), 1u);
  expectNear(rig.result->equityCurve()[0].equity, 11919.2);
}

TEST(BacktestRunAccount, TheDrawdownIsCountedFromTheEquityOfTheAccount)
{
  Rig rig;
  rig.at(1, buys(2));
  rig.at(2, sells(2));

  rig.run(trades({50000, 49000}));

  expectNear(rig.stats.maxDrawdown, 2079.2);
  expectNear(rig.stats.maxDrawdownPct, 20.792);
  expectNear(rig.stats.returnPct, -20.792);
}

TEST(BacktestRunAccount, ResultCarriesTheSameBooksAsTheRun)
{
  Rig rig;
  rig.at(1, buys(2));
  rig.funding({{1.5, 0.001}});
  rig.run(trades({50000, 45200}));

  for (const auto& [name, later] :
       {std::pair{"result", rig.runner.result().computeStats()},
        std::pair{"extractResult", rig.runner.extractResult().computeStats()}})
  {
    SCOPED_TRACE(name);
    expectNear(later.initialCapital, 10000.0);
    expectNear(later.totalFunding, -100.0);
    expectNear(later.finalCapital, 223.84);
    EXPECT_EQ(later.liquidations, 1u);
  }
}

// ===== Funding and covered loss in a result =====

namespace
{

Fill fill(Side side, double price, double qty, double second)
{
  Fill f;
  f.symbol = A;
  f.side = side;
  f.price = Price::fromDouble(price);
  f.quantity = Quantity::fromDouble(qty);
  f.timestampNs = UnixNanos::fromRaw(ns(second));
  return f;
}

FundingPayment payment(double second, double amount)
{
  FundingPayment p;
  p.timestampNs = UnixNanos::fromRaw(ns(second));
  p.symbol = A;
  p.amount = amount;
  return p;
}

BacktestResult freeOfFees(double capital)
{
  BacktestConfig config;
  config.initialCapital = capital;
  config.feeRate = 0.0;
  return BacktestResult(config);
}

}  // namespace

TEST(BacktestRunAccount, FundingIsPartOfTheNextPointOfTheCurve)
{
  BacktestResult result = freeOfFees(1000.0);
  result.recordFill(fill(Side::BUY, 100, 1, 1));
  result.recordFunding(payment(2, -50.0));
  EXPECT_EQ(result.equityCurve().size(), 0u);
  result.recordFill(fill(Side::SELL, 110, 1, 3));
  ASSERT_EQ(result.equityCurve().size(), 1u);
  expectNear(result.equityCurve()[0].equity, 960.0);
  expectNear(result.equityCurve()[0].drawdownPct, 4.0);
  result.recordFunding(payment(4, 20.0));
  EXPECT_EQ(result.equityCurve().size(), 1u);

  const BacktestStats stats = result.computeStats();
  expectNear(stats.totalFunding, -30.0);
  expectNear(stats.netPnl, -20.0);
  expectNear(stats.finalCapital, 980.0);
  expectNear(stats.finalEquity, 980.0);
  expectNear(stats.returnPct, -2.0);
  // The trade itself won ten.
  expectNear(stats.totalPnl, 10.0);
  expectNear(stats.grossProfit, 10.0);
  EXPECT_EQ(stats.winningTrades, 1u);
  expectNear(result.trades()[0].pnl.toDouble(), 10.0);
  ASSERT_EQ(result.fundingPayments().size(), 2u);
  EXPECT_EQ(result.fundingPayments()[0].amount, -50.0);
  EXPECT_EQ(result.fundingPayments()[1].amount, 20.0);
}

TEST(BacktestRunAccount, FundingCountsWithoutAClosedTrade)
{
  BacktestResult result = freeOfFees(1000.0);
  result.recordFill(fill(Side::BUY, 100, 1, 1));
  result.recordFunding(payment(2, -50.0));

  const BacktestStats stats = result.computeStats();
  EXPECT_EQ(stats.totalTrades, 0u);
  expectNear(stats.totalFunding, -50.0);
  expectNear(stats.netPnl, -50.0);
  expectNear(stats.finalCapital, 950.0);
  expectNear(stats.finalEquity, 950.0);
  expectNear(stats.returnPct, -5.0);
}

TEST(BacktestRunAccount, ACoveredLossBringsTheResultBackToZero)
{
  BacktestResult result = freeOfFees(1000.0);
  result.recordFill(fill(Side::BUY, 100, 20, 1));
  result.recordFill(fill(Side::SELL, 40, 20, 2));
  result.recordCoveredLoss(Volume::fromDouble(200.0));

  const BacktestStats stats = result.computeStats();
  expectNear(stats.totalPnl, -1200.0);
  expectNear(stats.coveredLoss, 200.0);
  expectNear(stats.netPnl, -1000.0);
  expectNear(stats.finalCapital, 0.0);
  expectNear(stats.finalEquity, 0.0);
  expectNear(stats.returnPct, -100.0);
}

TEST(BacktestRunAccount, FundingOfARunIsInItsCurve)
{
  Rig rig;
  rig.at(1, buys(1));
  rig.at(3, sells(1));
  rig.funding({{2.5, 0.001}});

  rig.run(trades({50000, 50000, 50000}));

  expectNear(rig.stats.finalCapital, 9910.0);
  ASSERT_EQ(rig.result->equityCurve().size(), 1u);
  expectNear(rig.result->equityCurve()[0].equity, 9910.0);
  expectNear(rig.result->trades()[0].pnl.toDouble(), 0.0);
}

TEST(BacktestRunAccount, FundingOfARunWithoutAClosedTradeIsInItsStats)
{
  Rig rig;
  rig.at(1, buys(1));
  rig.funding({{2.5, 0.001}});

  rig.run(trades({50000, 50000, 50000}));

  EXPECT_EQ(rig.stats.totalTrades, 0u);
  expectNear(rig.stats.initialCapital, 10000.0);
  expectNear(rig.stats.netPnl, -70.0);
  expectNear(rig.stats.finalCapital, 9930.0);
  expectNear(rig.stats.returnPct, -0.7);
}

// ===== Funding on trades and books =====

TEST(BacktestRunAccount, ALongPaysAPositiveRateAtTheLastPrice)
{
  Rig rig;
  rig.at(1, buys(2));
  rig.funding({{2.5, 0.001}});

  rig.run(trades({50000, 50100, 52000}));

  EXPECT_EQ(rig.payments(), (Trail{"2.5: A 2@50100 x 0.001 = -100.2"}));
  expectNear(rig.stats.totalFunding, -100.2);
  expectNear(rig.stats.finalEquity, 13859.8);
  EXPECT_EQ(rig.seen.back(), "3: 9859.8 + 4000 | A 2@50000");
}

TEST(BacktestRunAccount, AShortIsPaidAPositiveRate)
{
  Rig rig;
  rig.at(1, sells(2));
  rig.funding({{2.5, 0.001}});

  rig.run(trades({50000, 50100, 50000}));

  EXPECT_EQ(rig.payments(), (Trail{"2.5: A -2@50100 x 0.001 = 100.2"}));
  expectNear(rig.stats.finalCapital, 10060.2);
}

TEST(BacktestRunAccount, ASettlementAtTheTimeOfARecordComesBeforeItsFills)
{
  Rig rig;
  rig.at(1, [](Bot& b)
         {
           b.buy(2);
           b.limitSell(51500, 2); });
  rig.funding({{3, 0.001}});

  rig.run(trades({50000, 50100, 52000}));

  EXPECT_EQ(rig.payments(), (Trail{"3: A 2@50100 x 0.001 = -100.2"}));
  EXPECT_EQ(rig.books, (Trail{"1: 1 buy 2@50000 | 9960 | A 2@50000",
                              "3: 2 sell 2@51500 | 12839.2 | flat"}));
}

TEST(BacktestRunAccount, EverySettlementBetweenTwoRecordsIsPaid)
{
  Rig rig;
  rig.at(1, buys(2));
  rig.funding({{2.25, 0.001}, {2.75, -0.002}});

  rig.run(trades({50000, 50100, 50000}));

  EXPECT_EQ(rig.payments(), (Trail{"2.25: A 2@50100 x 0.001 = -100.2",
                                   "2.75: A 2@50100 x -0.002 = 200.4"}));
  expectNear(rig.stats.totalFunding, 100.2);
}

TEST(BacktestRunAccount, NothingIsPaidWithoutAPosition)
{
  Rig rig;
  rig.at(2, buys(2));
  rig.at(4, sells(2));
  // Before the run, at its first record, at the record of the opening, after
  // the closing and after the last record.
  rig.funding({{0.5, 0.001}, {1, 0.001}, {2, 0.001}, {4.5, 0.001}, {9, 0.001}});

  rig.run(trades({50000, 50000, 50000, 50000, 50000, 50000}));

  EXPECT_EQ(rig.payments(), Trail{});
  EXPECT_EQ(rig.stats.totalFunding, 0.0);
  EXPECT_EQ(rig.fills.size(), 2u);
  expectNear(rig.stats.finalCapital, 9920.0);
}

TEST(BacktestRunAccount, APositionClosedAfterTheRecordOfTheSettlementPays)
{
  Rig rig;
  rig.at(1, buys(2));
  rig.at(2, sells(2));
  rig.funding({{2, 0.001}});

  rig.run(trades({50000, 50100, 50200}));

  EXPECT_EQ(rig.payments(), (Trail{"2: A 2@50000 x 0.001 = -100"}));
}

TEST(BacktestRunAccount, APartlyClosedPositionPaysForWhatIsLeft)
{
  Rig rig;
  rig.at(1, buys(2));
  rig.at(2, sells(0.5));
  rig.funding({{2.5, 0.001}});

  rig.run(trades({50000, 50100, 50000}));

  EXPECT_EQ(rig.payments(), (Trail{"2.5: A 1.5@50100 x 0.001 = -75.15"}));
}

TEST(BacktestRunAccount, AnIntervalScheduleSettlesOnItsBoundaries)
{
  Rig rig;
  rig.stack.funding() = FundingSchedule::constant(8 * kHour, 0.0001);
  rig.at(hours(7), buys(1));

  rig.run({trade(hours(7), 50000), trade(hours(23), 51000), trade(hours(25), 51000)});

  EXPECT_EQ(rig.payments(), (Trail{"28800: A 1@50000 x 0.0001 = -5",
                                   "57600: A 1@50000 x 0.0001 = -5",
                                   "86400: A 1@51000 x 0.0001 = -5.1"}));
  expectNear(rig.stats.totalFunding, -15.1);
}

TEST(BacktestRunAccount, AnIntervalScheduleOwesNothingForTheTimeBeforeThePosition)
{
  for (const double opened : {hours(8), hours(9)})
  {
    SCOPED_TRACE(num(opened));
    Rig rig;
    rig.stack.funding() = FundingSchedule::constant(8 * kHour, 0.0001);
    rig.at(opened, buys(1));

    rig.run({trade(opened, 50000), trade(hours(15), 50000), trade(hours(15.5), 50000)});

    EXPECT_EQ(rig.payments(), Trail{});
    EXPECT_EQ(rig.fills.size(), 1u);
  }
}

TEST(BacktestRunAccount, EachSymbolPaysItsOwnRateAtItsOwnPrice)
{
  Rig rig;
  rig.stack.funding() = FundingSchedule::tapeBySymbol(
      {FundingTapeEntry{UnixNanos::fromRaw(ns(4.5)), A, 0.001},
       FundingTapeEntry{UnixNanos::fromRaw(ns(4.5)), B, -0.0005}});
  rig.at(1, buys(1, A));
  rig.at(2, sells(10, B));

  rig.run({trade(1, 50000, A), trade(2, 2000, B), trade(3, 50100, A), trade(4, 2010, B),
           trade(5, 50100, A)});

  EXPECT_EQ(rig.payments(), (Trail{"4.5: A 1@50100 x 0.001 = -50.1",
                                   "4.5: B -10@2010 x -0.0005 = -10.05"}));
  expectNear(rig.stats.finalCapital, 9911.85);
}

TEST(BacktestRunAccount, FundingCanTakeTheAccountUnderWater)
{
  Rig rig;
  rig.at(1, buys(2));
  rig.funding({{2.5, 0.003}});

  rig.run(trades({50000, 45300, 45300}));

  EXPECT_EQ(rig.payments(), (Trail{"2.5: A 2@45300 x 0.003 = -271.8"}));
  EXPECT_EQ(rig.books.back(), "3: close sell 2@45300 | 251.96 | flat");
}

TEST(BacktestRunAccount, APaymentWithARateOfZeroIsNotRecorded)
{
  Rig byTape;
  byTape.at(1, buys(2));
  byTape.funding({{1.25, 0.0}, {1.5, 0.001}, {1.75, 0.0}, {2, 0.0}});
  byTape.run(trades({50000, 50000, 50000}));
  EXPECT_EQ(byTape.payments(), (Trail{"1.5: A 2@50000 x 0.001 = -100"}));
  EXPECT_EQ(byTape.seen.back(), "3: 9860 + 0 | A 2@50000");

  Rig byInterval;
  byInterval.stack.funding() = FundingSchedule::constant(kSec / 2, 0.0);
  byInterval.at(1, buys(2));
  byInterval.runBars({bar(0, 1, flat(50000)), bar(1, 2, flat(50000)), bar(2, 3, flat(50000))});
  EXPECT_EQ(byInterval.payments(), Trail{});
  EXPECT_EQ(byInterval.stats.totalFunding, 0.0);
  EXPECT_EQ(byInterval.legs(), "A 2@50000");

  // The tape has a rate for one of the two symbols.
  Rig bySymbol;
  bySymbol.stack.funding() =
      FundingSchedule::tapeBySymbol({{UnixNanos::fromRaw(ns(2.5)), A, 0.001}});
  bySymbol.at(1, buys(1, A));
  bySymbol.at(2, buys(10, B));
  bySymbol.run({trade(1, 50000, A), trade(2, 2000, B), trade(3, 50000, A)});
  EXPECT_EQ(bySymbol.payments(), (Trail{"2.5: A 1@50000 x 0.001 = -50"}));
}

// ===== The mark of a symbol that has only books =====

TEST(BacktestRunAccount, ASymbolWithOnlyBooksIsMarkedAtTheMiddle)
{
  Rig rig;
  rig.at(1, buys(10));
  rig.funding({{2.5, 0.001}});

  rig.run({book(1, {{99, 100}}, {{101, 100}}), book(2, {{103, 100}}, {{105, 100}}),
           book(3, {{102, 100}}, {{104, 100}})});

  EXPECT_EQ(rig.payments(), (Trail{"2.5: A 10@104 x 0.001 = -1.04"}));
  EXPECT_EQ(rig.seen, (Trail{"1: 10000 + 0 | flat", "2: 9999.596 + 30 | A 10@101",
                             "3: 9998.556 + 20 | A 10@101"}));
  expectNear(rig.stats.finalCapital, 9998.556);
  expectNear(rig.stats.finalEquity, 10018.556);
  expectNear(rig.result->openPositions().at(0).markPrice.toDouble(), 103.0);
}

TEST(BacktestRunAccount, ABookWithOneSideDoesNotMoveTheMark)
{
  Rig rig;
  rig.at(1, buys(10));

  rig.run({book(1, {{99, 100}}, {{101, 100}}), book(2, {{103, 100}}, {{105, 100}}),
           book(3, {{110, 100}}, {})});

  expectNear(rig.stats.unrealizedPnl, 30.0);
}

TEST(BacktestRunAccount, ADeltaIsMarkedByTheWholeBookItLeaves)
{
  Rig rig;
  rig.at(1, buys(10));

  rig.run({book(1, {{99, 100}}, {{101, 100}}),
           book(2, {{100, 100}}, {}, replay::EventType::BookDelta)});

  expectNear(rig.stats.unrealizedPnl, -5.0);
}

TEST(BacktestRunAccount, ATradePriceIsNotReplacedByALaterBook)
{
  Rig rig;
  rig.at(1, buys(10));
  rig.funding({{2.5, 0.001}});

  rig.run({trade(1, 100, A, 100), book(2, {{103, 100}}, {{105, 100}}),
           book(3, {{103, 100}}, {{105, 100}})});

  EXPECT_EQ(rig.payments(), (Trail{"2.5: A 10@100 x 0.001 = -1"}));
  expectNear(rig.stats.finalEquity, 9998.6);

  constexpr SymbolId kFar = 5000;
  Rig far({.symbols = {kFar}});
  far.at(1, buys(10, kFar));
  far.run({trade(1, 1000, kFar),
           book(2, {{899, 100}}, {{901, 100}}, replay::EventType::BookSnapshot, kFar)});
  EXPECT_EQ(far.seen.back(), "2: 9996 + 0 | #5000 10@1000");
}

TEST(BacktestRunAccount, OnlyTheBestLevelsWithAQuantityMakeTheMiddle)
{
  struct Case
  {
    const char* label;
    Levels bids;
    Levels asks;
    double unrealized;  // of a long of 1 from 50001
  };
  for (const Case& c : {Case{"deeper levels", {{49999, 5}, {49000, 5}}, {{50001, 5}, {51001, 5}}, -1.0},
                        Case{"an empty bid", {{60000, 0}, {49000, 5}}, {{49200, 5}}, -901.0},
                        Case{"an empty ask", {{49000, 5}}, {{49010, 0}, {49200, 5}}, -901.0}})
  {
    SCOPED_TRACE(c.label);
    Rig rig;
    rig.at(1, buys(1));

    rig.run({book(1, {{49999, 10}}, {{50001, 10}}), book(2, c.bids, c.asks)});

    expectNear(rig.stats.unrealizedPnl, c.unrealized);
    EXPECT_EQ(rig.stats.liquidations, 0u);
  }
}

TEST(BacktestRunAccount, ATopOfBookFrameMovesTheMark)
{
  Rig rig;
  rig.at(1, buys(2));
  rig.funding({{2.5, 0.001}});

  // The middle is 49100, then 45200.
  rig.run({book(1, {{49999, 10}}, {{50001, 10}}),
           book(2, {{49000, 10}}, {{49200, 10}}, replay::EventType::BookTop),
           book(3, {{45150, 10}}, {{45250, 10}}, replay::EventType::BookTop)});

  EXPECT_EQ(rig.payments(), (Trail{"2.5: A 2@49100 x 0.001 = -98.2"}));
  EXPECT_EQ(rig.books, (Trail{"1: 1 buy 2@50001 | 9959.9992 | A 2@50001",
                              "3: close sell 2@45150 | 123.6792 | flat"}));
}

TEST(BacktestRunAccount, TheFillOfARestingOrderSeesTheMarkOfItsOwnRecord)
{
  const auto pnlInTheFill = [](const Tape& tape)
  {
    Rig rig;
    rig.at(1, [](Bot& b)
           {
             b.buy(1);
             b.limitBuy(49000, 1); });
    double pnl = 0.0;
    rig.onFill = [&](Bot&, const std::string&)
    { pnl = rig.account().totalUnrealisedPnl().toDouble(); };
    rig.run(tape);
    EXPECT_EQ(rig.fills.size(), 2u);
    return pnl;
  };

  // Bought at 50000 and 49000, the trade is at 48000.
  expectNear(pnlInTheFill(trades({50000, 48000})), -3000.0);
  // Bought at 50001 and 49000, the middle is 48000.
  expectNear(pnlInTheFill({book(1, {{49999, 10}}, {{50001, 10}}),
                           book(2, {{47999, 10}}, {{48001, 10}})}),
             -3001.0);
}

TEST(BacktestRunAccount, ATradeWithoutAPriceMovesNoMark)
{
  Rig rig;
  rig.at(1, buys(1));

  rig.run(trades({50000, 50100, 0}));

  EXPECT_EQ(rig.seen.back(), "3: 9980 + 100 | A 1@50000");
  expectNear(rig.stats.finalEquity, 10080.0);
}

TEST(BacktestRunAccount, WithoutAMiddleAPositionIsMarkedAtItsLastFill)
{
  Rig rig;
  rig.at(1, buys(1));
  rig.at(2, buys(1));

  rig.run({book(1, {}, {{50001, 10}}), book(2, {}, {{49001, 10}}), book(3, {}, {{49001, 10}})});

  EXPECT_EQ(rig.books, (Trail{"1: 1 buy 1@50001 | 9979.9996 | A 1@50001",
                              "2: 2 buy 1@49001 | 9960.3992 | A 2@49501"}));
  EXPECT_EQ(rig.seen.back(), "3: 9960.3992 + -1000 | A 2@49501");
}

TEST(BacktestRunAccount, AMarkImpactModelDoesNotMoveTheMarkOfTheRun)
{
  Rig rig;
  rig.stack.liquidation().setMarkImpactModel(LiquidationEngine::MarkImpactModel::BookOnly);
  rig.at(1, [](Bot& b)
         {
           b.buy(1, A);
           b.buy(50, B); });

  // The closing of B is enough: 2443 are left, A has lost 2200 at 47800. The
  // middle of its book is 47900.
  rig.run({trade(0.5, 1000, B), trade(1, 50000), trade(2, 850, B),
           book(3, {{47850, 10}}, {{47950, 10}}), trade(4, 47800)});

  EXPECT_EQ(rig.books.back(), "4: B close sell 50@850 | 2443 | A 1@50000");
  EXPECT_EQ(rig.seen.back(), "4: 2443 + -2200 | A 1@50000");
}

// ===== Funding on bars =====

namespace
{

// The bar that shows the strategy 50000, the one at whose open its order
// trades, and one more.
Bars threeBars()
{
  return {bar(0, 1, flat(50000)), bar(1, 2, {50200, 50600, 50100, 50400}),
          bar(2, 3, {50400, 50500, 50300, 50350})};
}

}  // namespace

TEST(BacktestRunAccount, APositionOpenedAtTheOpenPaysForASettlementInsideTheBar)
{
  Rig rig;
  rig.at(1, buys(1));
  rig.funding({{1.5, 0.001}});

  rig.runBars(threeBars());

  EXPECT_EQ(rig.payments(), (Trail{"1.5: A 1@50200 x 0.001 = -50.2"}));
  expectNear(rig.stats.finalCapital, 9929.72);
}

TEST(BacktestRunAccount, APositionClosedAtTheOpenDoesNotPayForASettlementInsideTheBar)
{
  Rig rig;
  rig.at(1, buys(1));
  rig.at(2, sells(1));
  rig.funding({{2.5, 0.001}});

  rig.runBars(threeBars());

  EXPECT_EQ(rig.payments(), Trail{});
  EXPECT_EQ(rig.fills, (Trail{"2: 1 buy 1@50200", "3: 2 sell 1@50400"}));
}

TEST(BacktestRunAccount, ASettlementAtTheEndOfABarIsPaidAtTheCloseBeforeTheStrategySeesIt)
{
  Rig rig;
  rig.at(1, buys(1));
  rig.funding({{2, 0.001}});

  rig.runBars(threeBars());

  EXPECT_EQ(rig.payments(), (Trail{"2: A 1@50400 x 0.001 = -50.4"}));
  EXPECT_EQ(rig.seen.at(1), "2: 9929.52 + 200 | A 1@50200");
}

TEST(BacktestRunAccount, ASettlementAtTheStartOfABarComesBeforeItsOpen)
{
  Rig opened;
  opened.at(1, buys(1));
  opened.funding({{1, 0.001}});
  opened.runBars(threeBars());
  EXPECT_EQ(opened.payments(), Trail{});

  Rig closed;
  closed.at(1, buys(1));
  closed.at(2, sells(1));
  closed.funding({{2, 0.001}});
  closed.runBars(threeBars());
  EXPECT_EQ(closed.payments(), (Trail{"2: A 1@50400 x 0.001 = -50.4"}));
}

TEST(BacktestRunAccount, SettlementsBetweenTwoBarsArePaidAtTheLastClose)
{
  const Bars bars{bar(0, 1, flat(50000)), bar(1, 2, {50200, 50600, 50100, 50400}),
                  bar(4, 5, {50700, 50800, 50600, 50700})};
  for (const bool closes : {false, true})
  {
    SCOPED_TRACE(closes);
    Rig rig;
    rig.at(1, buys(1));
    if (closes)
    {
      rig.at(2, sells(1));
    }
    rig.funding({{3, 0.001}, {4, 0.001}});

    rig.runBars(bars);

    EXPECT_EQ(rig.payments(), (Trail{"3: A 1@50400 x 0.001 = -50.4",
                                     "4: A 1@50400 x 0.001 = -50.4"}));
  }
}

TEST(BacktestRunAccount, AnyTimeBeforeTheEndIsInsideABarWithoutAStart)
{
  const Bars bars{bar(0, 1, flat(50000)), bar(1, 2, {50200, 50600, 50100, 50400}),
                  unopened(5, {50450, 50500, 50300, 50350})};
  Rig held;
  held.at(1, buys(1));
  held.funding({{2.5, 0.001}, {4, 0.001}, {5, 0.001}});
  held.runBars(bars);
  EXPECT_EQ(held.payments(), (Trail{"2.5: A 1@50450 x 0.001 = -50.45",
                                    "4: A 1@50450 x 0.001 = -50.45",
                                    "5: A 1@50350 x 0.001 = -50.35"}));

  Rig closed;
  closed.at(1, buys(1));
  closed.at(2, sells(1));
  closed.funding({{2.5, 0.001}, {4, 0.001}, {5, 0.001}});
  closed.runBars(bars);
  EXPECT_EQ(closed.payments(), Trail{});
}

TEST(BacktestRunAccount, ABarThatStartsWhereItEndsHasAStart)
{
  const Prices last{49000, 49300, 49000, 49200};
  const auto paid = [&](const BarEvent& third, double second, bool sold)
  {
    Rig rig;
    rig.at(1, buys(1));
    if (sold)
    {
      rig.at(2, sells(1));
    }
    rig.funding({{second, 0.001}});
    rig.runBars({bar(0, 1, flat(50000)), bar(1, 2, flat(50000)), third});
    return rig.payments();
  };

  // Before the bar: at the last price, by what is held before its open.
  EXPECT_EQ(paid(bar(3, 3, last), 2.5, false), (Trail{"2.5: A 1@50000 x 0.001 = -50"}));
  EXPECT_EQ(paid(bar(3, 3, last), 2.5, true), (Trail{"2.5: A 1@50000 x 0.001 = -50"}));
  // At its end: at the close.
  EXPECT_EQ(paid(bar(3, 3, last), 3, false), (Trail{"3: A 1@49200 x 0.001 = -49.2"}));
  EXPECT_EQ(paid(bar(3, 3, last), 3, true), Trail{});

  // These two do not say when they opened.
  for (const BarEvent& third : {unopened(3, last), bar(4, 3, last)})
  {
    EXPECT_EQ(paid(third, 2.5, false), (Trail{"2.5: A 1@49000 x 0.001 = -49"}));
    EXPECT_EQ(paid(third, 2.5, true), Trail{});
  }
}

TEST(BacktestRunAccount, AStopInsideTheBarTradesAfterTheSettlementInsideIt)
{
  Rig rig;
  rig.at(1, buys(1));
  rig.at(2, [](Bot& b)
         { b.stopSell(50300, 1); });
  rig.funding({{2.25, 0.001}, {2.75, 0.001}, {3, 0.001}});

  rig.runBars({bar(0, 1, flat(50000)), bar(1, 2, {50200, 50600, 50100, 50400}),
               bar(2, 3, {50400, 50500, 50250, 50350})});

  EXPECT_EQ(rig.payments(), (Trail{"2.25: A 1@50400 x 0.001 = -50.4",
                                   "2.75: A 1@50400 x 0.001 = -50.4"}));
  EXPECT_EQ(rig.fills.size(), 2u);
}

TEST(BacktestRunAccount, WhatHappensAtTheOpenComesBeforeASettlementInsideTheBar)
{
  const auto runWith = [](Rig& rig, double open)
  {
    rig.funding({{2.5, 0.001}});
    rig.runBars({bar(0, 1, flat(50000)), bar(1, 2, flat(50000)), bar(2, 3, flat(open))});
  };

  Rig closed;
  closed.at(1, buys(2));
  runWith(closed, 45200);
  EXPECT_EQ(closed.fills.back(), "3: close sell 2@45200");
  EXPECT_EQ(closed.payments(), Trail{});
  expectNear(closed.stats.finalCapital, 323.84);

  // 2 would be under water after a payment of 90.6. The stop leaves 1.
  Rig stopped;
  stopped.at(1, [](Bot& b)
             {
               b.buy(2);
               b.stopSell(46000, 1); });
  runWith(stopped, 45300);
  EXPECT_EQ(stopped.payments(), (Trail{"2.5: A 1@45300 x 0.001 = -45.3"}));
  EXPECT_EQ(stopped.stats.liquidations, 0u);
  expectNear(stopped.stats.finalCapital, 5196.58);

  // The open is past the limit.
  Rig added;
  added.at(1, [](Bot& b)
           {
             b.buy(2);
             b.limitBuy(46000, 1); });
  runWith(added, 45900);
  EXPECT_EQ(added.payments(), (Trail{"2.5: A 3@45900 x 0.001 = -137.7"}));
  expectNear(added.stats.finalCapital, 9813.1);
}

TEST(BacktestRunAccount, TwoSymbolsOfOneMomentPayAtTheirOwnPrices)
{
  for (const Bars& bars :
       eitherOrder({{bar(0, 1, flat(50000), A), bar(0, 1, flat(2000), B)},
                    {bar(1, 2, {50200, 50600, 50100, 50400}, A),
                     bar(1, 2, {2010, 2030, 2005, 2020}, B)}}))
  {
    SCOPED_TRACE(labelOf(bars[0].symbol) + " first");
    Rig rig;
    rig.at(1, [](Bot& b)
           {
             b.buy(1, A);
             b.buy(10, B); });
    rig.funding({{1.5, 0.001}, {2, 0.001}});

    rig.runBars(bars);

    EXPECT_EQ(rig.payments(), (Trail{"1.5: A 1@50200 x 0.001 = -50.2",
                                     "1.5: B 10@2010 x 0.001 = -20.1",
                                     "2: A 1@50400 x 0.001 = -50.4",
                                     "2: B 10@2020 x 0.001 = -20.2"}));
  }
}

TEST(BacktestRunAccount, ALongerBarDoesNotSettleAMomentAgain)
{
  // The end of the bar of A settles second 2. The position in B is opened
  // after that, at the open of a bar that began before it, and pays for what
  // comes later.
  Rig rig;
  rig.at(1, [](Bot& b)
         {
           b.buy(1, A);
           b.buy(10, B); });
  rig.funding({{2, 0.001}, {2.5, 0.001}});

  rig.runBars({bar(0, 1, flat(50000), A), bar(0, 1, flat(2000), B), bar(1, 2, flat(50000), A),
               bar(2, 3, flat(50000), A), bar(1, 3, flat(2000), B)});

  EXPECT_EQ(rig.legs(), "A 1@50000, B 10@2000");
  EXPECT_EQ(rig.payments(), (Trail{"2: A 1@50000 x 0.001 = -50", "2.5: A 1@50000 x 0.001 = -50",
                                   "2.5: B 10@2000 x 0.001 = -20"}));
}

TEST(BacktestRunAccount, BarsOfTwoLengthsPayOnce)
{
  Rig rig;
  rig.at(1, buys(10, B));
  rig.funding({{3, 0.001}});

  rig.runBars({bar(0, 1, flat(50000), A), bar(0, 1, flat(2000), B), bar(1, 2, flat(50000), A),
               bar(1, 2, {2000, 2030, 1990, 2020}, B), bar(2, 3, flat(50000), A),
               bar(3, 4, flat(50000), A), bar(2, 4, {2020, 2050, 2010, 2040}, B)});

  EXPECT_EQ(rig.payments(), (Trail{"3: B 10@2020 x 0.001 = -20.2"}));
}

TEST(BacktestRunAccount, AnIntervalScheduleSettlesOnceInEachBarItFallsInto)
{
  // Every even second: inside the second and the third bar, at the end of the
  // last one.
  Rig rig;
  rig.stack.funding() = FundingSchedule::constant(2 * kSec, 0.001);
  rig.at(1, buys(1));

  rig.runBars({bar(0, 1, flat(50000)), bar(1, 3, {50000, 50100, 49900, 50050}),
               bar(3, 5, {50050, 50100, 49900, 50000}), bar(5, 6, {50000, 50100, 49900, 50020})});

  EXPECT_EQ(rig.payments(), (Trail{"2: A 1@50000 x 0.001 = -50", "4: A 1@50050 x 0.001 = -50.05",
                                   "6: A 1@50020 x 0.001 = -50.02"}));
}

TEST(BacktestRunAccount, AnOrderSentAtTheStartPaysInTheFirstBar)
{
  const auto runWith = [](Rig& rig, const Bars& bars)
  {
    rig.bot.onStart = [&rig]
    { rig.bot.buy(1); };
    rig.runBars(bars);
    EXPECT_EQ(rig.fills.size(), 1u);
    return rig.payments();
  };
  const Prices first{50000, 50100, 49900, 50050};

  Rig inside;
  inside.funding({{0.5, 0.001}, {1.5, 0.001}});
  EXPECT_EQ(runWith(inside, {bar(0, 1, first), bar(1, 2, flat(50100)), bar(2, 3, flat(50100))}),
            (Trail{"0.5: A 1@50000 x 0.001 = -50", "1.5: A 1@50100 x 0.001 = -50.1"}));

  for (const Bars& bars : {Bars{bar(0, 1, first), bar(1, 2, flat(50100))},
                           Bars{unopened(1, first), unopened(2, flat(50100))}})
  {
    Rig atTheEnd;
    atTheEnd.funding({{1, 0.001}, {2, 0.001}});
    EXPECT_EQ(runWith(atTheEnd, bars),
              (Trail{"1: A 1@50050 x 0.001 = -50.05", "2: A 1@50100 x 0.001 = -50.1"}));
  }

  // The settlements up to midnight were before the run.
  Rig longAgo;
  longAgo.stack.funding() = FundingSchedule::constant(8 * kHour, 0.001);
  EXPECT_EQ(runWith(longAgo, {unopened(hours(1), first), unopened(hours(9), flat(50100))}),
            (Trail{"28800: A 1@50100 x 0.001 = -50.1"}));
}

TEST(BacktestRunAccount, ASymbolWithoutABarInTheMomentPaysAtItsLastPrice)
{
  Rig rig;
  rig.at(1, [](Bot& b)
         {
           b.buy(1, A);
           b.buy(10, B); });
  rig.funding({{2.5, 0.001}});

  rig.runBars({bar(0, 1, flat(50000), A), bar(0, 1, flat(1000), B), bar(1, 2, flat(50000), A),
               bar(1, 2, flat(1000), B), bar(2, 3, flat(50100), A)});

  EXPECT_EQ(rig.payments(),
            (Trail{"2.5: A 1@50100 x 0.001 = -50.1", "2.5: B 10@1000 x 0.001 = -10"}));
  expectNear(rig.stats.finalCapital, 9915.9);
}

TEST(BacktestRunAccount, ARateOfOneSymbolComesBeforeTheRateOfAll)
{
  const FundingTapeEntry all{UnixNanos::fromRaw(ns(2.5)), FundingTapeEntry::kAnySymbol, 0.002};
  const FundingTapeEntry own{UnixNanos::fromRaw(ns(2.5)), A, 0.001};
  for (const auto& tape : {std::vector{all, own}, std::vector{own, all}})
  {
    Rig rig;
    rig.stack.funding() = FundingSchedule::tapeBySymbol(tape);
    rig.at(1, buys(1, A));
    rig.at(2, buys(10, B));

    rig.run({trade(1, 50000, A), trade(2, 2000, B), trade(3, 50000, A)});

    EXPECT_EQ(rig.payments(),
              (Trail{"2.5: A 1@50000 x 0.001 = -50", "2.5: B 10@2000 x 0.002 = -40"}));
  }
}

// ===== Liquidation on trades =====

TEST(BacktestRunAccount, ALongIsClosedAtTheFirstTradeUnderWater)
{
  Rig rig;
  rig.at(1, buys(2));

  rig.run(walk(60, -100));  // the 49th trade is at 45200

  EXPECT_EQ(rig.books, (Trail{"1: 1 buy 2@50000 | 9960 | A 2@50000",
                              "49: close sell 2@45200 | 323.84 | flat"}));
  EXPECT_EQ(rig.seen.at(47), "48: 9960 + -9400 | A 2@50000");
  EXPECT_EQ(rig.seen.at(48), "49: 323.84 + 0 | flat");
  EXPECT_EQ(rig.stats.liquidations, 1u);
  EXPECT_EQ(rig.stats.totalTrades, 1u);
  expectNear(rig.stats.totalPnl, -9600.0);
  expectNear(rig.stats.totalFees, 76.16);
  expectNear(rig.stats.netPnl, -9676.16);
  expectNear(rig.stats.finalEquity, 323.84);
  EXPECT_EQ(rig.stats.coveredLoss, 0.0);
  EXPECT_EQ(rig.stack.liquidation().liquidationsCount(), 1u);
}

TEST(BacktestRunAccount, AShortIsClosedOnTheWayUp)
{
  Rig rig;
  rig.at(1, sells(2));

  rig.run(walk(60, 100));  // the 49th trade is at 54800

  EXPECT_EQ(rig.books, (Trail{"1: 1 sell 2@50000 | 9960 | A -2@50000",
                              "49: close buy 2@54800 | 316.16 | flat"}));
  EXPECT_EQ(rig.stats.liquidations, 1u);
}

TEST(BacktestRunAccount, TheLastPriceAboveWaterClosesNothing)
{
  Rig above;
  above.at(1, buys(2));
  above.run(trades({50000, 45246.24}));
  EXPECT_EQ(above.stats.liquidations, 0u);
  expectNear(above.stats.finalEquity, 452.48);

  Rig under;
  under.at(1, buys(2));
  under.run(trades({50000, 45246.23}));
  EXPECT_EQ(under.stats.liquidations, 1u);
  expectNear(under.stats.finalEquity, 416.263016);
}

TEST(BacktestRunAccount, EveryOpenOrderIsCanceledBeforeTheClosing)
{
  Rig rig;
  rig.at(1, [](Bot& b)
         {
           b.buy(2);
           b.limitBuy(44000, 1);
           b.stopSell(45000, 2);
           b.takeProfitSell(52000, 2);
           b.limitBuy(900, 1, B); });

  rig.run({trade(0.5, 1000, B), trade(1, 50000), trade(2, 45200), trade(3, 44500), trade(4, 43900),
           trade(5, 800, B), trade(6, 52500)});

  ASSERT_EQ(rig.orders.size(), 6u) << joinedLines(rig.orders);
  EXPECT_EQ(rig.orders[0], "1: FILLED 1");
  EXPECT_EQ(sorted({rig.orders.begin() + 1, rig.orders.end() - 1}),
            (Trail{"2: CANCELED 2", "2: CANCELED 3", "2: CANCELED 4", "2: CANCELED 5"}));
  EXPECT_EQ(rig.orders[5], "2: FILLED close");
  EXPECT_EQ(rig.fills, (Trail{"1: 1 buy 2@50000", "2: close sell 2@45200"}));
}

TEST(BacktestRunAccount, AStopReachedFirstLeavesNothingToLiquidate)
{
  // On its own trade above the liquidation price, and on the same trade.
  for (const auto& [prices, balance] :
       {std::pair{std::vector<double>{50000, 46000, 45000}, 1923.2},
        std::pair{std::vector<double>{50000, 45200, 45000}, 323.84}})
  {
    SCOPED_TRACE(prices[1]);
    Rig rig;
    rig.at(1, [](Bot& b)
           {
             b.buy(2);
             b.stopSell(46000, 2); });

    rig.run(trades(prices));

    EXPECT_EQ(rig.fills, (Trail{"1: 1 buy 2@50000", "2: 2 sell 2@" + num(prices[1])}));
    EXPECT_EQ(rig.stats.liquidations, 0u);
    expectNear(rig.stats.finalCapital, balance);
  }
}

TEST(BacktestRunAccount, TheStrategyTradesOnWithWhatIsLeft)
{
  Rig rig;
  rig.at(1, buys(2));
  rig.at(3, buys(0.01));

  rig.run(trades({50000, 45200, 45100, 45200}));

  EXPECT_EQ(rig.books, (Trail{"1: 1 buy 2@50000 | 9960 | A 2@50000",
                              "2: close sell 2@45200 | 323.84 | flat",
                              "3: 2 buy 0.01@45100 | 323.6596 | A 0.01@45100"}));
  expectNear(rig.stats.finalEquity, 324.6596);
}

TEST(BacktestRunAccount, TheStrategyMayTradeFromTheFillOfTheClosing)
{
  Rig rig;
  rig.at(1, buys(2));
  rig.onFill = [](Bot& b, const std::string& order)
  {
    if (order == "close")
    {
      b.buy(0.01);
    }
  };

  rig.run(trades({50000, 45200, 45200}));

  EXPECT_EQ(rig.stats.liquidations, 1u);
  EXPECT_EQ(rig.fills, (Trail{"1: 1 buy 2@50000", "2: close sell 2@45200", "2: 2 buy 0.01@45200"}));
  expectNear(rig.stats.finalCapital, 323.6592);
}

TEST(BacktestRunAccount, WhatTheStrategySendsWhileItsOrdersAreCanceledIsAnOrdinaryOrder)
{
  const auto runWith = [](Rig& rig, const Rig::Action& answer)
  {
    rig.at(1, [](Bot& b)
           {
             b.buy(2);
             b.limitBuy(40000, 1); });
    rig.bot.onUpdate = [&rig, answer](const OrderEvent& ev)
    {
      if (ev.status == OrderEventStatus::CANCELED && rig.bot.numberOf(ev.order.id) == "2")
      {
        answer(rig.bot);
      }
    };
    rig.run(trades({50000, 45200, 43900}));
  };

  // It closes everything itself.
  Rig closes;
  runWith(closes, sells(2));
  EXPECT_EQ(closes.fills, (Trail{"1: 1 buy 2@50000", "2: 3 sell 2@45200"}));
  EXPECT_EQ(closes.stats.liquidations, 0u);
  expectNear(closes.stats.finalEquity, 323.84);

  // It closes enough: 341.92 is left against a margin of 180.8.
  Rig reduces;
  reduces.at(2, [](Bot& b)
             { b.sell(1); });
  runWith(reduces, sells(1));
  EXPECT_EQ(reduces.fills, (Trail{"1: 1 buy 2@50000", "2: 3 sell 1@45200", "2: 4 sell 1@45200"}));
  EXPECT_EQ(reduces.seen.at(1), "2: 5141.92 + -4800 | A 1@50000");
  EXPECT_EQ(reduces.stats.liquidations, 0u);

  // It buys more, and all of it is closed.
  Rig adds;
  runWith(adds, buys(1));
  EXPECT_EQ(adds.fills, (Trail{"1: 1 buy 2@50000", "2: 3 buy 1@45200", "2: close sell 3@45200"}));
  EXPECT_EQ(adds.stats.liquidations, 1u);
  expectNear(adds.stats.finalEquity, 287.68);

  // Its new limit order stays in the book after the closing.
  Rig rests;
  runWith(rests, [](Bot& b)
          { b.limitBuy(44000, 0.01); });
  EXPECT_EQ(rests.fills, (Trail{"1: 1 buy 2@50000", "2: close sell 2@45200",
                                "3: 3 buy 0.01@44000"}));
}

TEST(BacktestRunAccount, PositionsOfOthersAreClosedOutsideTheRun)
{
  // Longs of 1 with 4000 behind them, one of a stranger and one of another
  // account. Both are lost at 45900, where the run stands at 1760.
  Rig rig;
  rig.stack.liquidation().openPosition(held(99, A, 1.0, 50000.0, 4000.0));
  Account other(8, 4000.0);
  other.openPosition(A, 1.0, 50000.0);
  rig.stack.liquidation().attachAccount(&other);
  rig.at(1, buys(2));

  rig.run(trades({50000, 45900, 45900}));

  EXPECT_EQ(other.positionCount(), 0u);
  EXPECT_EQ(rig.stack.liquidation().liquidationsCount(), 2u);
  EXPECT_EQ(rig.stack.executor().fills().size(), 3u);
  EXPECT_EQ(rig.orders, (Trail{"1: FILLED 1"}));
  EXPECT_EQ(rig.books, (Trail{"1: 1 buy 2@50000 | 9960 | A 2@50000"}));
  EXPECT_EQ(rig.result->fills().size(), 1u);
  EXPECT_EQ(rig.result->trades().size(), 0u);
  EXPECT_EQ(rig.legs(), "A 2@50000");
  EXPECT_EQ(rig.stats.liquidations, 0u);
  EXPECT_EQ(rig.stats.coveredLoss, 0.0);
  expectNear(rig.stats.totalFees, 40.0);
  expectNear(rig.stats.finalEquity, 1760.0);
}

TEST(BacktestRunAccount, TheClosingOrderTakesTheLevelsOfTheBook)
{
  Rig rig;
  rig.at(1, buys(2));

  // The middle is 45200. Two lots cost 1@45190, 0.5@45180 and 0.5@45100.
  rig.run({book(1, {{49999, 10}}, {{50001, 10}}),
           book(2, {{45190, 1}, {45180, 0.5}, {45100, 5}}, {{45210, 5}})});

  EXPECT_EQ(rig.books, (Trail{"1: 1 buy 2@50001 | 9959.9992 | A 2@50001",
                              "2: close sell 2@45165 | 251.8672 | flat"}));
  EXPECT_EQ(rig.stats.liquidations, 1u);
  EXPECT_EQ(rig.stats.coveredLoss, 0.0);
}

TEST(BacktestRunAccount, AThinBookCanTakeMoreThanTheBalance)
{
  Rig rig;
  rig.at(1, buys(2));

  rig.run({book(1, {{49999, 10}}, {{50001, 10}}),
           book(2, {{45000, 1}, {44900, 0.5}, {44800, 5}}, {{45100, 5}})});

  EXPECT_EQ(rig.fills, (Trail{"1: 1 buy 2@50001", "2: close sell 2@44925"}));
  expectNear(rig.stats.coveredLoss, 227.9408);
  expectNear(rig.stats.finalCapital, 0.0);
}

TEST(BacktestRunAccount, ALossThatFundingMadeIsFoundAtTheNextRecordWhateverItIs)
{
  // Safe at 45300 until 906 are paid. The next record brings no price of A, or
  // a bid alone.
  replay::ReplayEvent quote{};
  quote.type = replay::EventType::OptionQuote;
  quote.timestamp_ns = ns(3);
  const auto kSnapshot = replay::EventType::BookSnapshot;
  for (const auto& [label, record, price, debt] :
       {std::tuple{"a quote of an option", quote, "45300", 382.24},
        std::tuple{"half a book of B", book(3, {{900, 5}}, {}, kSnapshot, B), "45300", 382.24},
        std::tuple{"half a book of A", book(3, {{45299, 5}}, {}), "45299", 384.2392}})
  {
    SCOPED_TRACE(label);
    Rig rig;
    rig.at(1, buys(2));
    rig.funding({{2.5, 0.01}});

    rig.run({trade(1, 50000), trade(2, 45300), record, trade(4, 46500)});

    EXPECT_EQ(rig.payments(), (Trail{"2.5: A 2@45300 x 0.01 = -906"}));
    EXPECT_EQ(rig.fills, (Trail{"1: 1 buy 2@50000", std::string("3: close sell 2@") + price}));
    expectNear(rig.stats.coveredLoss, debt);
  }
}

TEST(BacktestRunAccount, AnEquityThatIsExactlyTheMarginIsNotUnderWater)
{
  // 10160 - 10000 left, and 0.4 % of 40000 needed. Alone on the engine and not.
  for (const bool alone : {true, false})
  {
    SCOPED_TRACE(alone);
    Rig rig({.equity = 10180.0});
    if (!alone)
    {
      rig.stack.liquidation().openPosition(held(99, A, 0.001, 50000.0, 1000.0));
    }
    rig.at(1, buys(1));

    rig.run(trades({50000, 40000, 40000}));

    EXPECT_EQ(rig.stats.liquidations, 0u);
    expectNear(rig.stats.finalEquity, 160.0);
  }
}

// ===== Two symbols on trades =====

TEST(BacktestRunAccount, OnlyTheLegsThatHaveToGoAreClosed)
{
  Rig rig;
  rig.at(1, buys(1, A));
  rig.at(2, buys(10, B));

  rig.run({trade(1, 50000, A), trade(2, 1000, B), trade(3, 1100, B), trade(4, 39200, A)});

  EXPECT_EQ(rig.fills,
            (Trail{"1: 1 buy 1@50000", "2: B 2 buy 10@1000", "4: close sell 1@39200"}));
  EXPECT_EQ(rig.legs(), "B 10@1000");
  EXPECT_EQ(rig.stats.liquidations, 1u);
  // Below zero, but the other leg is worth more than that.
  expectNear(rig.stats.finalCapital, -839.68);
  expectNear(rig.stats.finalEquity, 160.32);
  EXPECT_EQ(rig.stats.coveredLoss, 0.0);
}

TEST(BacktestRunAccount, TheDebtIsCoveredWhenTheLastLegIsGone)
{
  Rig later;
  later.at(1, buys(1, A));
  later.at(2, buys(10, B));
  later.run({trade(1, 50000, A), trade(2, 1000, B), trade(3, 1100, B), trade(4, 39200, A),
             trade(5, 1080, B)});
  EXPECT_EQ(later.fills, (Trail{"1: 1 buy 1@50000", "2: B 2 buy 10@1000",
                                "4: close sell 1@39200", "5: B close sell 10@1080"}));
  EXPECT_EQ(later.stats.liquidations, 2u);
  expectNear(later.stats.coveredLoss, 44.0);
  expectNear(later.stats.finalEquity, 0.0);

  Rig atOnce;
  atOnce.at(1, buys(1, A));
  atOnce.at(2, buys(10, B));
  atOnce.run({trade(1, 50000, A), trade(2, 1000, B), trade(3, 39000, A)});
  EXPECT_EQ(atOnce.fills, (Trail{"1: 1 buy 1@50000", "2: B 2 buy 10@1000",
                                 "3: close sell 1@39000", "3: B close sell 10@1000"}));
  EXPECT_EQ(atOnce.stats.liquidations, 2u);
  expectNear(atOnce.stats.coveredLoss, 1043.6);
}

TEST(BacktestRunAccount, TheLegWithTheBiggestLossIsClosedFirst)
{
  // All of them lose more than the other leg can stand.
  struct Case
  {
    const char* label;
    double inB;
    double priceOfA;
    double priceOfB;
    Trail after;
  };
  const std::vector<Case> cases{
      {
          "B loses more",
          50,
          45200,
          890,
          {"close sell 50@890 | 4442.2 | A 1@50000", "close sell 1@45200 | -375.88 | flat"},
      },
      {
          "the same loss of legs of the same size",
          50,
          45000,
          900,
          {"close sell 1@45000 | 4942 | B 50@1000", "close sell 50@900 | -76 | flat"},
      },
      {
          "the same loss, and A is the bigger one",
          40,
          45200,
          880,
          {"close sell 1@45200 | 5145.92 | B 40@1000"},
      },
      {
          "the same loss, and B is the bigger one",
          60,
          45200,
          920,
          {"close sell 60@920 | 5133.92 | A 1@50000"},
      },
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.label);
    Rig rig;
    rig.at(1, [&](Bot& b)
           {
             b.buy(1, A);
             b.buy(c.inB, B); });

    rig.run({trade(0.5, 1000, B), trade(1, 50000), trade(2, c.priceOfA), trade(3, c.priceOfB, B)});

    Trail after;
    for (size_t i = 2; i < rig.books.size(); ++i)
    {
      after.push_back(rig.books[i].substr(rig.books[i].find("close")));
    }
    EXPECT_EQ(after, c.after);
  }
}

// ===== A loss beyond the balance =====

TEST(BacktestRunAccount, ALossBeyondTheBalanceIsCovered)
{
  // The fund of the venue, an empty one, and one that is too small.
  for (const auto& [fund, left] : {std::pair{900e6, 900e6 - 10072.0}, std::pair{0.0, 0.0},
                                   std::pair{1000.0, 0.0}})
  {
    SCOPED_TRACE(num(fund));
    Rig rig;
    rig.stack.liquidation().setInsuranceFundCapital(fund);
    rig.at(1, buys(2));

    rig.run(trades({50000, 40000, 39000}));

    EXPECT_EQ(rig.fills, (Trail{"1: 1 buy 2@50000", "2: close sell 2@40000"}));
    expectNear(rig.stats.totalPnl, -20000.0);
    expectNear(rig.stats.totalFees, 72.0);
    expectNear(rig.stats.coveredLoss, 10072.0);
    expectNear(rig.stats.netPnl, -10000.0);
    expectNear(rig.stats.returnPct, -100.0);
    EXPECT_EQ(rig.account().equity().raw(), 0);
    expectNear(rig.stats.finalEquity, 0.0);
    EXPECT_GE(rig.stats.finalEquity, 0.0);
    EXPECT_EQ(rig.seen.back(), "3: 0 + 0 | flat");
    expectNear(rig.stack.liquidation().insuranceFundBalance(), left);
  }
}

TEST(BacktestRunAccount, ALossOfTheStrategysOwnOrderIsCoveredAtTheNextCheck)
{
  const auto expectCovered = [](Rig& rig)
  {
    expectNear(rig.stats.totalPnl, -12000.0);
    expectNear(rig.stats.totalFees, 75.2);
    expectNear(rig.stats.coveredLoss, 2075.2);
    EXPECT_EQ(rig.stats.liquidations, 0u);
    EXPECT_EQ(rig.account().equity().raw(), 0);
    EXPECT_EQ(rig.stats.finalEquity, 0.0);
    expectNear(rig.stack.liquidation().insuranceFundBalance(), 900e6 - 2075.2);
  };
  const Rig::Action buysWithAStop = [](Bot& b)
  {
    b.buy(2);
    b.stopSell(46000, 2);
  };

  Rig onTrades;
  onTrades.at(1, buysWithAStop);
  onTrades.run(trades({50000, 44000, 44000}));
  EXPECT_EQ(onTrades.fills, (Trail{"1: 1 buy 2@50000", "2: 2 sell 2@44000"}));
  EXPECT_EQ(onTrades.seen.at(1), "2: 0 + 0 | flat");
  expectCovered(onTrades);

  const Bars bars{bar(0, 1, flat(50000)), bar(1, 2, flat(50000)),
                  bar(2, 3, {44000, 45000, 43000, 44500}), bar(3, 4, flat(44500))};
  Rig stopped;
  stopped.at(1, buysWithAStop);
  stopped.runBars(bars);
  EXPECT_EQ(stopped.fills, (Trail{"2: 1 buy 2@50000", "3: 2 sell 2@44000"}));
  EXPECT_EQ(stopped.seen.at(2), "3: 0 + 0 | flat");
  expectCovered(stopped);

  Rig sold;
  sold.at(1, buys(2));
  sold.at(2, sells(2));
  sold.runBars(bars);
  EXPECT_EQ(sold.fills, (Trail{"2: 1 buy 2@50000", "3: 2 sell 2@44000"}));
  EXPECT_EQ(sold.seen.at(2), "3: 0 + 0 | flat");
  expectCovered(sold);
}

TEST(BacktestRunAccount, ALossOfTheLastOrderIsCoveredAtTheEndOfTheRun)
{
  // 2 bought at 50001 are sold at 44322.5 on average, by the last record or by
  // the one before it.
  const auto tapeOf = [](bool more)
  {
    Tape tape{book(1, {{49999, 10}}, {{50001, 10}}),
              book(2, {{45290, 0.5}, {44000, 5}}, {{45310, 5}})};
    if (more)
    {
      tape.push_back(book(3, {{45290, 5}}, {{45310, 5}}));
    }
    return tape;
  };
  for (const double fund : {900e6, 1000.0})
  {
    for (const bool more : {false, true})
    {
      SCOPED_TRACE(num(fund) + (more ? ", a record more" : ""));
      Rig rig;
      rig.stack.liquidation().setInsuranceFundCapital(fund);
      rig.at(1, buys(2));
      rig.at(2, sells(2));

      rig.run(tapeOf(more));

      EXPECT_EQ(rig.fills, (Trail{"1: 1 buy 2@50001", "2: 2 sell 2@44322.5"}));
      if (more)
      {
        EXPECT_EQ(rig.seen.back(), "3: 0 + 0 | flat");
      }
      expectNear(rig.stats.totalPnl, -11357.0);
      expectNear(rig.stats.coveredLoss, 1432.4588);
      EXPECT_EQ(rig.stats.liquidations, 0u);
      EXPECT_EQ(rig.account().equity().raw(), 0);
      EXPECT_EQ(rig.stats.finalEquity, 0.0);
      expectNear(rig.stack.liquidation().insuranceFundBalance(),
                 std::max(0.0, fund - 1432.4588));
    }
  }
}

TEST(BacktestRunAccount, ASecondDebtIsCountedFromTheZeroTheFirstOneLeft)
{
  // 2 bought at 50000 leave -2075.2 at 44000. 1 bought at 43000 with nothing
  // leaves -1034 at 42000.
  Rig rig;
  rig.at(1, buys(2));
  rig.at(3, buys(1));

  rig.run(trades({50000, 44000, 43000, 42000, 41000}));

  EXPECT_EQ(rig.books, (Trail{"1: 1 buy 2@50000 | 9960 | A 2@50000",
                              "2: close sell 2@44000 | -2075.2 | flat",
                              "3: 2 buy 1@43000 | -17.2 | A 1@43000",
                              "4: close sell 1@42000 | -1034 | flat"}));
  expectNear(rig.stats.coveredLoss, 2075.2 + 1034.0);
  expectNear(rig.stats.maxDrawdown, 10000.0 + 2075.2);
  EXPECT_EQ(rig.stats.liquidations, 2u);
}

// ===== Others on the same engine =====

TEST(BacktestRunAccount, AWinnerOnTheOtherSidePaysWhenTheFundIsEmpty)
{
  // The run loses 12000. The fees of the short are 9.6 higher.
  for (const auto& [side, crash, owed] :
       {std::tuple{1.0, 44000.0, 2075.2}, std::tuple{-1.0, 56000.0, 2084.8}})
  {
    SCOPED_TRACE(num(crash));
    Rig rig;
    LiquidationEngine& engine = rig.stack.liquidation();
    engine.setInsuranceFundCapital(0.0);
    engine.openPosition(held(99, A, -5.0 * side, 50000.0, 100000.0));
    rig.at(1, side > 0 ? buys(2) : sells(2));

    rig.run(trades({50000, crash, crash}));

    expectNear(rig.stats.coveredLoss, owed);
    EXPECT_EQ(rig.stats.finalEquity, 0.0);
    EXPECT_EQ(engine.adlCloseoutsCount(), 1u);
    ASSERT_EQ(engine.deficitsPaidByAdl().size(), 1u);
    expectNear(engine.deficitsPaidByAdl()[0], owed);
    EXPECT_TRUE(engine.positions().empty());
  }
}

TEST(BacktestRunAccount, ADebtIsSharedByTheSymbolsThatLostIt)
{
  // The holder of A is short 5@50000, the holder of B is short 500@1000.
  struct Case
  {
    const char* label;
    std::function<void(Rig&)> orders;
    Tape tape;
    double owed;
    std::vector<double> paid;  // the smaller part first
    std::vector<uint64_t> left;
    // The holders are there from the start, or only from this second on.
    double from = 0.0;
  };
  const Rig::Action buysBoth = [](Bot& b)
  {
    b.buy(1, A);
    b.buy(60, B);
  };
  // A sold at 46000 with nothing to fear: 5937.6. B loses 9000 later.
  const auto soldLongBefore = [&](Rig& rig)
  {
    rig.at(1, buysBoth);
    rig.at(2, sells(1, A));
  };
  const Tape fallOfB{trade(0.5, 1000, B), trade(1, 50000), trade(2, 46000), trade(3, 1000, B),
                     trade(4, 850, B), trade(5, 850, B)};
  const std::vector<Case> cases{
      {"A sold by hand long before", soldLongBefore, fallOfB, 3082.8, {3082.8}, {99}},
      {"A sold by hand before the holders came", soldLongBefore, fallOfB, 3082.8, {3082.8}, {99}, 3},
      // The closing of A leaves 5045.96 and 40 of B that are 4800 down.
      {"closed, and above the margin after it",
       [](Rig& rig)
       {
         rig.at(1, [](Bot& b)
                {
                  b.buy(1, A);
                  b.buy(40, B); });
       },
       {trade(0.5, 1000, B), trade(1, 50000), trade(2, 45100), trade(3, 880, B),
        trade(4, 800, B), trade(5, 800, B)},
       2966.84,
       {2966.84},
       {99}},
      // B loses 7800 and A 4000. The 0.001 of B bought in between lose nothing.
      {"B closed twice and A once",
       [&](Rig& rig)
       {
         rig.at(1, buysBoth);
         rig.onFill = [closed = false](Bot& b, const std::string& order) mutable
         {
           if (order == "close" && !std::exchange(closed, true))
           {
             b.buy(0.001, B);
           }
         };
       },
       {trade(0.5, 1000, B), trade(1, 50000), trade(2, 46000), trade(3, 870, B),
        trade(4, 870, B), trade(5, 870, B)},
       1883.280696,
       {1883.280696 * 4000 / 11800, 1883.280696 * 7800 / 11800},
       {}},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.label);
    Rig rig;
    LiquidationEngine& engine = rig.stack.liquidation();
    engine.setInsuranceFundCapital(0.0);
    const auto holdersCome = [&engine]
    {
      engine.openPosition(held(99, A, -5.0, 50000.0, 1e6));
      engine.openPosition(held(98, B, -500.0, 1000.0, 1e6));
    };
    if (c.from == 0.0)
    {
      holdersCome();
    }
    else
    {
      rig.at(c.from, [&](Bot&)
             { holdersCome(); });
    }
    c.orders(rig);

    rig.run(c.tape);

    expectNear(rig.stats.coveredLoss, c.owed);
    std::vector<double> paid = engine.deficitsPaidByAdl();
    std::sort(paid.begin(), paid.end());
    ASSERT_EQ(paid.size(), c.paid.size());
    for (size_t i = 0; i < paid.size(); ++i)
    {
      expectNear(paid[i], c.paid[i]);
    }
    std::vector<uint64_t> left;
    for (const LeveragedPosition& p : engine.positions())
    {
      left.push_back(p.accountId);
    }
    EXPECT_EQ(left, c.left);
  }
}

TEST(BacktestRunAccount, TheLossesOfABrokenRunHaveNoPartInALaterDebt)
{
  // The first run loses in A and ends in an exception. The second one loses in
  // B, from the record after its first order on.
  Rig rig;
  LiquidationEngine& engine = rig.stack.liquidation();
  engine.setInsuranceFundCapital(0.0);
  engine.openPosition(held(99, A, -5.0, 51000.0, 1e6));
  engine.openPosition(held(98, B, -500.0, 1000.0, 1e6));
  bool broken = false;
  rig.at(1, [&](Bot& b)
         {
           if (!broken)
           {
             b.buy(1, A);
           } });
  rig.at(2, [&](Bot& b)
         { broken ? b.buy(100, B) : b.sell(1, A); });
  rig.onFill = [&](Bot&, const std::string& order)
  {
    if (!broken && order == "2")
    {
      throw std::runtime_error("the strategy stops");
    }
  };
  EXPECT_THROW(rig.run(trades({50000, 49000})), std::runtime_error);
  broken = true;

  rig.run({trade(1, 49000), trade(2, 1000, B), trade(3, 880, B), trade(4, 880, B)});

  expectNear(rig.stats.coveredLoss, 2075.2);
  EXPECT_EQ(engine.adlCloseoutsCount(), 1u);
  ASSERT_EQ(engine.positions().size(), 1u);
  EXPECT_EQ(engine.positions()[0].accountId, 99u);
}

TEST(BacktestRunAccount, OthersInEverySymbolOfTheRunAreClosedAtTheEndOfAMoment)
{
  // Longs with 4000 behind them: 100 of B lose 6000, 1 of A loses 4100.
  for (const Bars& bars :
       eitherOrder({{bar(0, 1, flat(50000), A), bar(0, 1, flat(1000), B)},
                    {bar(1, 2, flat(50000), A), bar(1, 2, flat(1000), B)},
                    {bar(2, 3, {50000, 50000, 45900, 45900}, A),
                     bar(2, 3, {1000, 1000, 940, 940}, B)}}))
  {
    SCOPED_TRACE(labelOf(bars[0].symbol) + " first");
    Rig rig;
    LiquidationEngine& engine = rig.stack.liquidation();
    engine.openPosition(held(99, B, 100.0, 1000.0, 4000.0));
    engine.openPosition(held(98, A, 1.0, 50000.0, 4000.0));
    rig.at(1, [](Bot& b)
           {
             b.buy(0.1, A);
             b.buy(1, B); });

    rig.runBars(bars);

    EXPECT_TRUE(engine.positions().empty());
    EXPECT_EQ(engine.liquidationsCount(), 2u);
    expectNear(engine.insuranceFundBalance(), 900e6 - 2100.0);
    EXPECT_EQ(rig.legs(), "A 0.1@50000, B 1@1000");
    EXPECT_EQ(rig.stats.liquidations, 0u);
  }
}

TEST(BacktestRunAccount, AnotherAccountIsClosedWhileTheRunIsAboveItsMargin)
{
  const std::vector<std::pair<const char*, std::function<void(Rig&)>>> ways{
      {"trades", [](Rig& rig)
       { rig.run(trades({50000, 45900, 45900})); }},
      {"bars", [](Rig& rig)
       { rig.runBars({bar(0, 1, flat(50000)), bar(1, 2, flat(50000)), bar(2, 3, flat(45900)),
                      bar(3, 4, flat(45900))}); }},
  };
  for (const auto& [name, how] : ways)
  {
    SCOPED_TRACE(name);
    Rig rig;
    Account other(8, 4000.0);
    other.openPosition(A, 1.0, 50000.0);
    rig.stack.liquidation().attachAccount(&other);
    rig.at(1, buys(1));

    how(rig);

    EXPECT_EQ(other.positionCount(), 0u);
    EXPECT_EQ(rig.stack.liquidation().liquidationsCount(), 1u);
    expectNear(rig.stack.liquidation().insuranceFundBalance(), 900e6 - 100.0);
    EXPECT_EQ(rig.legs(), "A 1@50000");
    expectNear(rig.stats.finalEquity, 5880.0);
    rig.stack.liquidation().detachAccount(8);
  }
}

TEST(BacktestRunAccount, AnOrderThatOnlyReducesKnowsWhatTheRunHolds)
{
  // Somebody else's 1 is closed before it, a long first and then a short.
  for (const auto& [side, equity, crash, balance] :
       {std::tuple{1.0, 4000.0, 45900.0, 5861.64}, std::tuple{-1.0, 1000.0, 51500.0, 11459.4}})
  {
    SCOPED_TRACE(num(crash));
    Rig rig;
    rig.stack.liquidation().openPosition(held(99, A, side, 50000.0, equity));
    rig.at(1, buys(1));
    rig.at(3, [](Bot& b)
           { b.closeAll(); });

    rig.run(trades({50000, crash, crash, crash}));

    EXPECT_TRUE(rig.stack.liquidation().positions().empty());
    EXPECT_EQ(rig.books, (Trail{"1: 1 buy 1@50000 | 9980 | A 1@50000",
                                "3: 2 sell 1@" + num(crash) + " | " + num(balance) + " | flat"}));
  }
}

TEST(BacktestRunAccount, AnotherAccountIsClosedAfterTheRunIsFlat)
{
  // 99 sinks at second 3, and its order gets there half a second later, when
  // the run holds nothing any more. Its owner is a position of the engine or an
  // account.
  const auto play = [](bool anAccount, const Rig::Action& order, const Tape& tape,
                       const std::function<void(Rig&)>& check)
  {
    SCOPED_TRACE(anAccount ? "an account" : "a position");
    Account other(99, 4000.0);
    Rig rig;
    rig.stack.executor().setLatencyModel(std::make_shared<ConstantLatency>(0, kSec / 2, 0));
    LiquidationEngine& engine = rig.stack.liquidation();
    if (anAccount)
    {
      other.openPosition(A, 1.0, 50000.0);
      engine.attachAccount(&other);
    }
    else
    {
      engine.openPosition(held(99, A, 1.0, 50000.0, 4000.0));
    }
    rig.at(1, order);
    rig.at(2.8, [](Bot& b)
           { b.closeAll(); });

    rig.run(tape);

    EXPECT_TRUE(engine.positions().empty());
    EXPECT_TRUE(other.positions().empty());
    EXPECT_EQ(rig.legs(), "flat");
    EXPECT_EQ(rig.stats.coveredLoss, 0.0);
    check(rig);
  };

  for (const bool anAccount : {false, true})
  {
    // The strategy closes its position itself. The tape ends with the record
    // that closes 99 at 45800.
    play(anAccount, buys(0.1),
         {trade(1, 50000), trade(2, 50000), trade(2.8, 50000), trade(3, 45900), trade(3.4, 45900),
          trade(4, 45800)},
         [](Rig& rig)
         {
           EXPECT_EQ(rig.fills, (Trail{"2: 1 buy 0.1@50000", "3.4: 2 sell 0.1@45900"}));
           EXPECT_EQ(rig.stack.liquidation().liquidationsCount(), 1u);
           EXPECT_EQ(rig.stats.liquidations, 0u);
           expectNear(rig.stack.liquidation().insuranceFundBalance(), 900e6 - 200.0);
         });
    // The run is liquidated itself at second 3.2. 99 is closed at 45150.
    play(anAccount, buys(2),
         {trade(1, 50000), trade(2, 50000), trade(3, 45900), trade(3.2, 45200), trade(3.6, 45150)},
         [](Rig& rig)
         {
           EXPECT_EQ(rig.fills, (Trail{"2: 1 buy 2@50000", "3.2: close sell 2@45200"}));
           EXPECT_EQ(rig.stack.liquidation().liquidationsCount(), 2u);
           EXPECT_EQ(rig.stats.liquidations, 1u);
           expectNear(rig.stack.liquidation().insuranceFundBalance(), 900e6 - 850.0);
         });
  }
}

// ===== What does not hold a closing order back =====

TEST(BacktestRunAccount, AClosingOrderPassesAUsedUpRateLimit)
{
  Rig rig;
  RateLimitPolicy policy;
  policy.addBucket("orders", kHour, 2);
  rig.stack.executor().setRateLimitPolicy(policy);
  rig.at(1, [](Bot& b)
         {
           b.buy(2);
           b.limitBuy(44000, 1); });

  rig.run(trades({50000, 45200, 43900}));

  EXPECT_EQ(rig.orders, (Trail{"1: FILLED 1", "2: CANCELED 2", "2: FILLED close"}));
}

TEST(BacktestRunAccount, AClosingOrderPassesABan)
{
  Rig rig;
  RateLimitPolicy policy;
  policy.addBucket("orders", kHour, 2);
  policy.setBan(1, kHour);
  rig.stack.executor().setRateLimitPolicy(policy);
  rig.at(1, [](Bot& b)
         {
           b.buy(2);
           b.limitBuy(44000, 1);
           b.limitBuy(43000, 1); });

  rig.run(trades({50000, 45200, 43900}));

  EXPECT_EQ(rig.orders, (Trail{"1: FILLED 1", "1: REJECTED_RATE_LIMIT 3", "2: CANCELED 2",
                               "2: FILLED close"}));
}

TEST(BacktestRunAccount, AClosingOrderTakesNothingFromTheRateLimit)
{
  Rig rig;
  RateLimitPolicy policy;
  policy.addBucket("orders", kHour, 3);
  rig.stack.executor().setRateLimitPolicy(policy);
  rig.at(1, [](Bot& b)
         {
           b.buy(2);
           b.limitBuy(44000, 1); });
  rig.at(3, [](Bot& b)
         {
           b.buy(0.01);
           b.buy(0.01); });

  rig.run(trades({50000, 45200, 45200}));

  EXPECT_EQ(rig.orders, (Trail{"1: FILLED 1", "2: CANCELED 2", "2: FILLED close", "3: FILLED 3",
                               "3: REJECTED_RATE_LIMIT 4"}));
}

namespace
{

// Lets one order through and keeps the ids of all it was asked about.
struct OneOrderSwitch : IKillSwitch
{
  void check(const Order& order) override { asked.push_back(order.id); }
  void trigger(const std::string&) override {}
  bool isTriggered() const override { return asked.size() > 1; }
  std::string reason() const override { return "one order"; }
  std::vector<OrderId> asked;
};

struct OneOrderRisk : IRiskManager
{
  bool allow(const Order& order) const override
  {
    asked.push_back(order.id);
    return asked.size() <= 1;
  }
  mutable std::vector<OrderId> asked;
};

}  // namespace

TEST(BacktestRunAccount, AnOrderSentFromTheFillOfTheClosingIsHeldToTheRateLimit)
{
  Rig rig;
  RateLimitPolicy policy;
  policy.addBucket("orders", kHour, 2);
  rig.stack.executor().setRateLimitPolicy(policy);
  rig.at(1, [](Bot& b)
         {
           b.buy(2);
           b.limitBuy(44000, 1); });
  rig.onFill = [](Bot& b, const std::string& order)
  {
    if (order == "close")
    {
      b.buy(0.01);
    }
  };

  rig.run(trades({50000, 45200, 45200}));

  EXPECT_EQ(rig.orders, (Trail{"1: FILLED 1", "2: CANCELED 2", "2: FILLED close",
                               "2: REJECTED_RATE_LIMIT 3"}));
}

TEST(BacktestRunAccount, AClosingOrderIsNotPutToTheGatesOfTheStrategy)
{
  OneOrderSwitch killSwitch;
  Rig stopped;
  stopped.runner.setKillSwitch(&killSwitch);
  stopped.at(1, buys(2));
  stopped.at(3, buys(1));
  stopped.run(trades({50000, 45200, 45200}));
  EXPECT_EQ(stopped.orders, (Trail{"1: FILLED 1", "2: FILLED close", "3: REJECTED 2"}));
  EXPECT_EQ(killSwitch.asked.size(), 2u);

  OneOrderRisk risk;
  Rig limited;
  limited.runner.setRiskManager(&risk);
  limited.at(1, buys(2));
  limited.at(3, buys(1));
  limited.run(trades({50000, 45200, 45200}));
  EXPECT_EQ(limited.orders, (Trail{"1: FILLED 1", "2: FILLED close", "3: REJECTED 2"}));
  EXPECT_EQ(risk.asked.size(), 2u);
}

TEST(BacktestRunAccount, AClosingOrderHasNoLatency)
{
  const std::vector<std::pair<std::string, std::function<void(SimulatedExecutor&)>>> latencies{
      {"none", [](SimulatedExecutor&) {}},
      {"of an order", [](SimulatedExecutor& executor)
       { executor.setLatencyModel(std::make_shared<ConstantLatency>(0, kSec / 2, 0)); }},
      {"of an ack", [](SimulatedExecutor& executor)
       { executor.setSubmitAckLatency(kSec / 2, 0); }},
  };
  const auto quote = [](double second, double bid, double ask)
  { return book(second, {{bid, 10}}, {{ask, 10}}); };
  struct Case
  {
    std::string label;
    Rig::Action order;
    std::function<void(Rig&)> play;
    std::string closing;
  };
  const std::vector<Case> cases{
      {"a long on trades", buys(2), [](Rig& rig)
       { rig.run(trades({50000, 50000, 50000, 45200, 45200, 45100})); },
       "4: close sell 2@45200 | 323.84 | flat"},
      {"a short on trades", sells(2), [](Rig& rig)
       { rig.run(trades({50000, 50000, 50000, 54800, 54800, 54900})); },
       "4: close buy 2@54800 | 316.16 | flat"},
      {"a long on books", buys(2), [&](Rig& rig)
       { rig.run({quote(1, 49990, 50000), quote(2, 49990, 50000), quote(3, 49990, 50000),
                  quote(4, 45190, 45210), quote(5, 45180, 45200)}); },
       "4: close sell 2@45190 | 303.848 | flat"},
      {"a short on books", sells(2), [&](Rig& rig)
       { rig.run({quote(1, 50000, 50010), quote(2, 50000, 50010), quote(3, 50000, 50010),
                  quote(4, 54790, 54810), quote(5, 54800, 54820)}); },
       "4: close buy 2@54810 | 296.152 | flat"},
      {"a long inside a bar", buys(2), [](Rig& rig)
       { rig.runBars({bar(0, 1, flat(50000)), bar(1, 2, flat(50000)), bar(2, 3, flat(50000)),
                      bar(3, 4, {50000, 50000, 30000, 30000}), bar(4, 5, flat(30000))}); },
       "4: close sell 2@45246.23 | 416.263016 | flat"},
      {"a short inside a bar", sells(2), [](Rig& rig)
       { rig.runBars({bar(0, 1, flat(50000)), bar(1, 2, flat(50000)), bar(2, 3, flat(50000)),
                      bar(3, 4, {50000, 70000, 50000, 70000}), bar(4, 5, flat(70000))}); },
       "4: close buy 2@54706.47 | 503.294824 | flat"},
  };
  for (const Case& c : cases)
  {
    for (const auto& [latency, set] : latencies)
    {
      SCOPED_TRACE(c.label + ", latency " + latency);
      Rig rig;
      set(rig.stack.executor());
      rig.at(1, c.order);

      c.play(rig);

      ASSERT_EQ(rig.books.size(), 2u) << joinedLines(rig.books);
      EXPECT_EQ(rig.books.back(), c.closing);
      EXPECT_EQ(rig.stats.liquidations, 1u);
    }
  }
}

TEST(BacktestRunAccount, TheOrdersOfTheStrategyKeepTheirLatency)
{
  // The buy sent from the fill of the closing gets there half a second later.
  Rig rig;
  rig.stack.executor().setLatencyModel(std::make_shared<ConstantLatency>(0, kSec / 2, 0));
  rig.at(1, buys(2));
  rig.onFill = [](Bot& b, const std::string& order)
  {
    if (order == "close")
    {
      b.buy(0.1);
    }
  };

  rig.run(trades({50000, 50000, 45200, 45100}));

  EXPECT_EQ(rig.fills, (Trail{"2: 1 buy 2@50000", "3: close sell 2@45200", "4: 2 buy 0.1@45100"}));
}

TEST(BacktestRunAccount, AnOrderThatIsDueBeforeTheBookOfACrashTradesBeforeIt)
{
  // Sent at second 3 and due at 3.5. The crash is at 4, and until then the bid
  // is 49990 and the ask is 50000.
  const auto quote = [](double second, double bid, double ask)
  { return book(second, {{bid, 10}}, {{ask, 10}}); };
  const Tape crash{quote(1, 49990, 50000), quote(2, 49990, 50000), quote(3, 49990, 50000),
                   quote(4, 45190, 45210), quote(5, 45180, 45200)};

  Rig getsOut;
  getsOut.stack.executor().setLatencyModel(std::make_shared<ConstantLatency>(0, kSec / 2, 0));
  getsOut.at(1, buys(2));
  getsOut.at(3, sells(2));
  getsOut.run(crash);
  EXPECT_EQ(getsOut.fills, (Trail{"2: 1 buy 2@50000", "4: 2 sell 2@49990"}));
  EXPECT_EQ(getsOut.stats.liquidations, 0u);

  Rig getsIn;
  getsIn.stack.executor().setLatencyModel(std::make_shared<ConstantLatency>(0, kSec / 2, 0));
  getsIn.at(3, buys(2));
  getsIn.run(crash);
  EXPECT_EQ(getsIn.fills, (Trail{"4: 1 buy 2@50000", "4: close sell 2@45190"}));
  EXPECT_EQ(getsIn.stats.liquidations, 1u);
}

TEST(BacktestRunAccount, AnOutageOfSubmitsDoesNotHoldAClosingOrder)
{
  Rig onTrades;
  onTrades.stack.venue().scheduleOutageEx(ns(2.5), 4 * kSec, OutageType::SubmitOnlyDown,
                                          OnOutage::HOLD);
  onTrades.at(1, buys(2));
  onTrades.at(3, buys(0.01));
  onTrades.at(5, buys(0.01));
  onTrades.run(trades({50000, 50000, 50000, 45200, 45200, 45200, 45200, 45200}));
  // The strategy's own orders are held until the outage is over.
  EXPECT_EQ(onTrades.orders,
            (Trail{"1: FILLED 1", "4: CANCELED 2", "4: FILLED close", "7: FILLED 3"}));

  Rig onBars;
  onBars.stack.venue().scheduleOutageEx(ns(2.5), 4 * kSec, OutageType::SubmitOnlyDown,
                                        OnOutage::HOLD);
  onBars.at(1, buys(2));
  onBars.runBars({bar(0, 1, flat(50000)), bar(1, 2, flat(50000)), bar(2, 3, flat(50000)),
                  bar(3, 4, {50000, 50000, 30000, 30000}), bar(4, 5, flat(30000))});
  EXPECT_EQ(onBars.books.back(), "4: close sell 2@45246.23 | 416.263016 | flat");
}

TEST(BacktestRunAccount, AnOutageOfSubmitsHoldsTheClosingOrderOfAnotherAccount)
{
  Rig rig;
  rig.stack.venue().scheduleOutageEx(ns(2.5), 4 * kSec, OutageType::SubmitOnlyDown,
                                     OnOutage::HOLD);
  LiquidationEngine& engine = rig.stack.liquidation();
  engine.openPosition(held(99, A, 1.0, 50000.0, 4000.0));
  rig.at(1, buys(0.1));
  rig.at(6, [&](Bot&)
         { EXPECT_EQ(engine.liquidationsCount(), 0u); });

  rig.run(trades({50000, 50000, 45900, 45900, 45900, 45900, 45700}));

  EXPECT_TRUE(engine.positions().empty());
  // 99 has lost 4300 of its 4000.
  expectNear(engine.insuranceFundBalance(), 900e6 - 300.0);
  EXPECT_EQ(rig.legs(), "A 0.1@50000");
}

// ===== The orders of the strategy at a closing =====

namespace
{

// The trail without the closing orders.
Trail withoutClosings(Trail lines)
{
  std::erase_if(lines, [](const std::string& line)
                { return line.find("close") != std::string::npos; });
  return lines;
}

}  // namespace

TEST(BacktestRunAccount, AnOrderThatWaitsForItsNextBarIsCanceled)
{
  // The order for A waits for a bar of A, and B sinks the account before it.
  Rig rig;
  rig.at(1, buys(100, B));
  rig.at(2, buys(1, A));

  rig.runBars({bar(0, 1, flat(1000), B), bar(1, 2, flat(1000), B), bar(2, 3, flat(850), B),
               bar(3, 4, flat(50000), A), bar(4, 5, flat(50000), A)});

  EXPECT_EQ(rig.orders, (Trail{"2: FILLED 1", "3: CANCELED 2", "3: FILLED close"}));
  expectNear(rig.stats.coveredLoss, 5074.0);
}

TEST(BacktestRunAccount, OrdersOnTheirWayAreCanceled)
{
  // Both are sent at second 3 and get there at 4.5. The crash is at 4.
  Rig rig;
  rig.stack.executor().setLatencyModel(std::make_shared<ConstantLatency>(0, 3 * kSec / 2, 0));
  rig.at(1, buys(2));
  rig.at(3, [](Bot& b)
         {
           b.limitBuy(44500, 1);
           b.buy(0.5); });

  rig.run(trades({50000, 50000, 50000, 45200, 45200, 45200, 44000, 44000}));

  EXPECT_EQ(withoutClosings(rig.orders),
            (Trail{"3: FILLED 1", "4: CANCELED 2", "4: CANCELED 3"}));
  EXPECT_EQ(rig.legs(), "flat");
}

TEST(BacktestRunAccount, AnOrderHeldUnderTheIdOfAnotherIsCanceledWithIt)
{
  // The venue takes no cancels, so the second order waits for the id of the first.
  const auto run = [](bool takesTheId)
  {
    auto rig = std::make_unique<Rig>();
    rig->stack.venue().scheduleOutageEx(ns(1.5), 100 * kSec, OutageType::CancelOnlyDown,
                                        OnOutage::HOLD);
    OrderId resting = 0;
    Trail heard;
    rig->at(1, [&](Bot& b)
            {
              b.buy(2);
              resting = b.limitBuy(40000, 0.1); });
    rig->at(2, [&](Bot& b)
            { b.sendAgain(resting, 40500, 0.2); });
    rig->bot.onUpdate = [&](const OrderEvent& ev)
    {
      if (ev.order.id != resting)
      {
        return;
      }
      heard.push_back(secondOf(rig->runner.clock().nowNs()) + ": " + nameOf(ev.status) + " " +
                      num(ev.order.price.toDouble()));
      if (takesTheId && ev.status == OrderEventStatus::CANCELED &&
          ev.order.price == Price::fromDouble(40000))
      {
        rig->bot.limitBuyAs(resting, 41000, 0.3);
      }
    };
    rig->run(trades({50000, 50000, 45200, 45200, 40900}));
    std::erase_if(heard, [](const std::string& line)
                  { return line.starts_with("1: "); });
    return std::pair{heard, rig->fills};
  };

  const auto [heard, fills] = run(false);
  EXPECT_EQ(heard, (Trail{"3: CANCELED 40000", "3: CANCELED 40500"}));
  EXPECT_EQ(fills, (Trail{"1: 1 buy 2@50000", "3: close sell 2@45200"}));

  // The callback of the first cancel gives the id to a third order. It stays,
  // and the second has no id to go out with.
  const auto [heardThen, fillsThen] = run(true);
  EXPECT_EQ(heardThen, (Trail{"3: CANCELED 40000", "3: SUBMITTED 41000", "3: ACCEPTED 41000",
                              "3: REJECTED 40500"}));
  EXPECT_EQ(fillsThen,
            (Trail{"1: 1 buy 2@50000", "3: close sell 2@45200", "5: 2 buy 0.3@41000"}));
}

TEST(BacktestRunAccount, RequestsHeldByAnOutageAreDropped)
{
  Rig submits;
  submits.stack.venue().scheduleOutageEx(ns(1.5), 3 * kSec, OutageType::SubmitOnlyDown,
                                         OnOutage::HOLD);
  submits.at(1, buys(2));
  submits.at(2, [](Bot& b)
             {
               b.limitBuy(44500, 1);
               b.buy(0.5); });
  submits.run(trades({50000, 49000, 45200, 45200, 44000, 44000}));
  EXPECT_EQ(withoutClosings(submits.orders),
            (Trail{"1: FILLED 1", "3: CANCELED 2", "3: CANCELED 3"}));

  // The venue never hears of the new price for an order that is gone.
  Rig cancels;
  cancels.stack.venue().scheduleOutageEx(ns(1.5), 3 * kSec, OutageType::CancelOnlyDown,
                                         OnOutage::HOLD);
  OrderId resting = 0;
  Trail heard;
  cancels.at(1, [&](Bot& b)
             {
               b.buy(2);
               resting = b.limitBuy(40000, 1); });
  cancels.at(2, [&](Bot& b)
             { b.modify(resting, 41000, 1); });
  cancels.bot.onUpdate = [&](const OrderEvent& ev)
  {
    if (ev.order.id == resting)
    {
      heard.push_back(secondOf(cancels.runner.clock().nowNs()) + ": " + nameOf(ev.status));
    }
  };
  cancels.run(trades({50000, 49000, 45200, 45200, 44000, 40500, 39000}));
  EXPECT_EQ(cancels.orders, (Trail{"1: FILLED 1", "3: CANCELED 2", "3: FILLED close"}));
  EXPECT_EQ(heard, (Trail{"3: CANCELED"}));
}

TEST(BacktestRunAccount, TheClosingOrderOfAnotherAccountStays)
{
  // 99 sinks at second 3 and its order gets there at 3.5. The run sinks at 3.2.
  Rig rig;
  rig.stack.executor().setLatencyModel(std::make_shared<ConstantLatency>(0, kSec / 2, 0));
  LiquidationEngine& engine = rig.stack.liquidation();
  engine.openPosition(held(99, A, 1.0, 50000.0, 4000.0));
  rig.at(1, buys(2));

  rig.run({trade(1, 50000), trade(2, 50000), trade(3, 45900), trade(3.2, 45200),
           trade(3.6, 45150), trade(4, 45100), trade(5, 45100)});

  EXPECT_TRUE(engine.positions().empty());
  EXPECT_EQ(engine.liquidationsCount(), 2u);
  // 99 has lost 4850 of its 4000.
  expectNear(engine.insuranceFundBalance(), 900e6 - 850.0);
  EXPECT_EQ(withoutClosings(rig.orders), (Trail{"2: FILLED 1"}));
  EXPECT_EQ(rig.stats.liquidations, 1u);
}

TEST(BacktestRunAccount, TheStrategyHearsNothingOfAClosingOrderWithoutItsAccount)
{
  // The account leaves the engine while its closing order is on the way.
  Rig rig;
  rig.stack.executor().setLatencyModel(std::make_shared<ConstantLatency>(0, kSec / 2, 0));
  LiquidationEngine& engine = rig.stack.liquidation();
  Account other(8, 4000.0);
  other.openPosition(A, 1.0, 50000.0);
  engine.attachAccount(&other);
  engine.openPosition(held(99, B, 1.0, 1000.0, 4000.0));
  rig.at(1, buys(0.1));
  rig.at(3.2, [&](Bot&)
         { engine.detachAccount(8); });
  size_t heard = 0;
  rig.bot.onUpdate = [&](const OrderEvent& ev)
  { heard += rig.bot.numberOf(ev.order.id) == "close" ? 1 : 0; };

  rig.run({trade(0.5, 1000, B), trade(1, 50000), trade(2, 50000), trade(3, 45900),
           trade(3.2, 45900), trade(3.4, 45800), trade(4, 45800), trade(5, 45800)});

  EXPECT_EQ(heard, 0u);
  EXPECT_EQ(rig.orders, (Trail{"2: FILLED 1"}));
  EXPECT_EQ(rig.legs(), "A 0.1@50000");
  EXPECT_EQ(rig.stats.liquidations, 0u);
}

TEST(BacktestRunAccount, AStrategyThatBuysAgainFromEveryClosingComesToAnEnd)
{
  // 2 at 45200 need 452, and the first closing leaves 323.84.
  Rig rig;
  rig.stack.executor().setRateLimitPolicy(RateLimitPolicy{});
  rig.at(1, buys(2));
  size_t closings = 0;
  rig.onFill = [&](Bot& b, const std::string& order)
  {
    if (order == "close" && ++closings < 5000)
    {
      b.buy(2);
    }
  };

  rig.run(trades({50000, 45200, 45200, 45200}));

  EXPECT_GE(closings, 3u);
  EXPECT_LT(closings, 1000u);
  EXPECT_EQ(rig.stats.liquidations, closings);
}

TEST(BacktestRunAccount, WhatIsStillUnderWaterIsClosedWithoutANewPrice)
{
  // 2 bought again from the fill of the closing stand at 287.68 and need 452.
  // After that only B trades.
  Rig rig;
  rig.at(1, buys(2));
  rig.onFill = [bought = false](Bot& b, const std::string& order) mutable
  {
    if (order == "close" && !std::exchange(bought, true))
    {
      b.buy(2);
    }
  };

  rig.run({trade(1, 50000), trade(2, 45200), trade(3, 1000, B), trade(4, 1000, B)});

  EXPECT_EQ(rig.legs(), "flat");
  EXPECT_EQ(rig.stats.liquidations, 2u);
  expectNear(rig.stats.finalEquity, 251.52);
}

// ===== A closing order that waits for a price =====

namespace
{

// 2 bought at 50001 stand at 9959.9992, and a settlement takes 9500 of it. The
// 459.9992 that are left are less than the margin of 500, and from second 2 on
// nobody bids, until second 4.
constexpr double kRateThatSinks = 0.095;

Tape withoutBidsUntil4()
{
  return {book(1, {{49999, 10}}, {{50001, 10}}), book(2, {}, {{50001, 10}}),
          book(3, {}, {{50001, 10}}), book(4, {{49990, 5}}, {{50010, 5}}),
          book(5, {{47900, 5}}, {{47950, 5}})};
}

}  // namespace

TEST(BacktestRunAccount, AClosingOrderWaitsUntilSomebodyBids)
{
  Rig rig;
  rig.at(1, buys(2));
  rig.funding({{1.5, kRateThatSinks}});

  rig.run(withoutBidsUntil4());

  EXPECT_EQ(rig.orders, (Trail{"1: FILLED 1", "4: FILLED close"}));
  EXPECT_EQ(rig.books, (Trail{"1: 1 buy 2@50001 | 9959.9992 | A 2@50001",
                              "4: close sell 2@49990 | 398.0072 | flat"}));
  EXPECT_EQ(rig.seen, (Trail{"1: 10000 + 0 | flat", "2: 459.9992 + -2 | A 2@50001",
                             "3: 459.9992 + -2 | A 2@50001", "4: 398.0072 + 0 | flat",
                             "5: 398.0072 + 0 | flat"}));
  EXPECT_EQ(rig.stats.liquidations, 1u);
  EXPECT_EQ(rig.stack.liquidation().liquidationsCount(), 1u);
}

TEST(BacktestRunAccount, AClosingOrderThatNeverTradedIsNotCounted)
{
  // The settlement takes 11000, more than there is. While the position is held
  // nobody pays for that.
  Tape tape = withoutBidsUntil4();
  tape.resize(3);
  Rig rig;
  rig.at(1, buys(2));
  rig.funding({{1.5, 0.11}});

  rig.run(tape);

  EXPECT_EQ(rig.fills, (Trail{"1: 1 buy 2@50001"}));
  EXPECT_EQ(rig.seen.back(), "3: -1040.0008 + -2 | A 2@50001");
  EXPECT_EQ(rig.stats.liquidations, 0u);
  EXPECT_EQ(rig.stack.liquidation().liquidationsCount(), 0u);
  EXPECT_EQ(rig.stats.coveredLoss, 0.0);
  expectNear(rig.stats.finalEquity, -1042.0008);
  // The order went with the run, so the position waits for none.
  ASSERT_EQ(rig.account().positionCount(), 1u);
  EXPECT_EQ(rig.account().positions()[0].liquidationOrderId, 0u);
}

TEST(BacktestRunAccount, AClosingOrderIsCanceledWhenItsPositionIsGone)
{
  // The answer to the cancel closes the position at second 4, before the order
  // of the venue has its turn. What is bought then is not under water.
  Rig rig;
  rig.at(1, [](Bot& b)
         {
           b.buy(2);
           b.limitBuy(40000, 1); });
  rig.bot.onUpdate = [&bot = rig.bot](const OrderEvent& ev)
  {
    if (ev.status == OrderEventStatus::CANCELED && bot.numberOf(ev.order.id) == "2")
    {
      bot.sell(2);
    }
  };
  rig.at(4, buys(0.01));
  rig.funding({{1.5, kRateThatSinks}});

  rig.run(withoutBidsUntil4());

  EXPECT_EQ(rig.orders, (Trail{"1: FILLED 1", "2: CANCELED 2", "4: FILLED 3", "4: CANCELED close",
                               "4: FILLED 4"}));
  EXPECT_EQ(rig.legs(), "A 0.01@50010");
  EXPECT_EQ(rig.stats.liquidations, 0u);
}

TEST(BacktestRunAccount, AWaitingClosingOrderDoesNotCloseThePositionOpenedInItsPlace)
{
  // The strategy closes the position itself and opens a small one as soon as it
  // hears of that, all before the order of the venue has its turn.
  Rig rig;
  rig.at(1, [](Bot& b)
         {
           b.buy(2);
           b.limitBuy(40000, 1); });
  rig.bot.onUpdate = [&bot = rig.bot](const OrderEvent& ev)
  {
    if (ev.status == OrderEventStatus::CANCELED && bot.numberOf(ev.order.id) == "2")
    {
      bot.sell(2);
    }
  };
  rig.onFill = [](Bot& b, const std::string& order)
  {
    if (order == "3")
    {
      b.buy(0.01);
    }
  };
  rig.funding({{1.5, kRateThatSinks}});

  rig.run(withoutBidsUntil4());

  EXPECT_EQ(rig.orders, (Trail{"1: FILLED 1", "2: CANCELED 2", "4: FILLED 3", "4: FILLED 4",
                               "4: CANCELED close"}));
  EXPECT_EQ(rig.legs(), "A 0.01@50010");
  EXPECT_EQ(rig.stats.liquidations, 0u);
}

TEST(BacktestRunAccount, OrdersAreCanceledBeforeTheClosingThatFollowsAWaitingOneToo)
{
  // As above, but what is opened in its place is under water at once, and a
  // limit order was sent with it.
  Rig rig;
  rig.at(1, [](Bot& b)
         {
           b.buy(2);
           b.limitBuy(40000, 1); });
  rig.bot.onUpdate = [&bot = rig.bot](const OrderEvent& ev)
  {
    if (ev.status == OrderEventStatus::CANCELED && bot.numberOf(ev.order.id) == "2")
    {
      bot.sell(2);
    }
  };
  rig.onFill = [](Bot& b, const std::string& order)
  {
    if (order == "3")
    {
      b.limitBuy(40000, 0.1);
      b.buy(2.5);
    }
  };
  rig.funding({{1.5, kRateThatSinks}});

  rig.run(withoutBidsUntil4());

  EXPECT_EQ(rig.orders, (Trail{"1: FILLED 1", "2: CANCELED 2", "4: FILLED 3", "4: FILLED 5",
                               "4: CANCELED close", "4: CANCELED 4", "4: FILLED close"}));
  EXPECT_EQ(rig.legs(), "flat");
  EXPECT_EQ(rig.stats.liquidations, 1u);
}

TEST(BacktestRunAccount, OrdersSentBetweenTwoClosingsAreCanceledBeforeTheSecond)
{
  const auto runWith = [](double equity)
  {
    auto rig = std::make_unique<Rig>(RigSetup{.equity = equity});
    rig->at(1, buys(1, A));
    rig->at(2, buys(10, B));
    rig->onFill = [closings = 0](Bot& b, const std::string& order) mutable
    {
      if (order == "close" && closings++ == 0)
      {
        b.limitBuy(30000, 0.1);
      }
    };
    rig->run({trade(1, 50000, A), trade(2, 1000, B), trade(3, 39000, A), trade(4, 39000, A)});
    return rig;
  };

  EXPECT_EQ(runWith(10000)->orders, (Trail{"1: FILLED 1", "2: FILLED 2", "3: FILLED close",
                                           "3: CANCELED 3", "3: FILLED close"}));
  // One closing is enough here, so the order is left alone.
  EXPECT_EQ(runWith(11200)->orders,
            (Trail{"1: FILLED 1", "2: FILLED 2", "3: FILLED close"}));
}

TEST(BacktestRunAccount, AnOrderSentAfterTheLastClosingStaysThoughTheBalanceIsBelowZero)
{
  Rig rig;
  rig.at(1, buys(1));
  rig.onFill = [](Bot& b, const std::string& order)
  {
    if (order == "close")
    {
      b.limitBuy(30000, 0.1);
    }
  };

  rig.run({trade(1, 50000), trade(2, 39000), trade(3, 39000)});

  EXPECT_EQ(rig.orders, (Trail{"1: FILLED 1", "2: FILLED close"}));
  expectNear(rig.stats.coveredLoss, 1035.6);
}

TEST(BacktestRunAccount, APositionOpenedInAnswerToACancelIsClosedInTheSameRecord)
{
  Rig rig;
  rig.at(1, [](Bot& b)
         {
           b.buy(1, A);
           b.limitBuy(30000, 0.1, A); });
  rig.bot.onUpdate = [&bot = rig.bot](const OrderEvent& ev)
  {
    if (ev.status == OrderEventStatus::CANCELED)
    {
      bot.buy(10, B);
    }
  };

  rig.run({trade(0.5, 1000, B), trade(1, 50000, A), trade(2, 39000, A), trade(3, 39000, A)});

  EXPECT_EQ(rig.orders, (Trail{"1: FILLED 1", "2: CANCELED 2", "2: FILLED 3", "2: FILLED close",
                               "2: FILLED close"}));
}

TEST(BacktestRunAccount, AClosingOrderThatARunLeftIsCanceledByTheEngineUsedByHand)
{
  Tape tape = withoutBidsUntil4();
  tape.resize(3);
  Rig rig;
  rig.at(1, buys(2));
  rig.funding({{1.5, kRateThatSinks}});
  rig.run(tape);
  EXPECT_EQ(rig.orders, (Trail{"1: FILLED 1"}));

  // The position is still under water, so the engine sends an order of its own.
  rig.stack.liquidation().onMark(A, 50000.0);

  EXPECT_EQ(rig.orders, (Trail{"1: FILLED 1", "3: CANCELED close"}));
}

TEST(BacktestRunAccount, AnOrderSentWhileTheClosingOrderWaitsStays)
{
  Rig rig;
  rig.at(1, [](Bot& b)
         {
           b.buy(2);
           b.limitBuy(40000, 0.1); });
  rig.at(2, [](Bot& b)
         { b.limitBuy(48000, 0.1); });
  rig.funding({{1.5, kRateThatSinks}});

  rig.run(withoutBidsUntil4());

  EXPECT_EQ(rig.orders,
            (Trail{"1: FILLED 1", "2: CANCELED 2", "4: FILLED close", "5: FILLED 3"}));
  EXPECT_EQ(rig.legs(), "A 0.1@48000");
  EXPECT_EQ(rig.stats.liquidations, 1u);
}

TEST(BacktestRunAccount, AClosingOrderThatWaitedTakesNoMoreThanIsHeld)
{
  // The strategy answers the cancel of its own order with an order that closes
  // the position, so that one waits for the same price and is the first.
  const auto rigWith = [](double rate, Rig::Action open, Rig::Action answer)
  {
    auto rig = std::make_unique<Rig>();
    rig->at(1, std::move(open));
    rig->funding({{1.5, rate}});
    rig->bot.onUpdate = [&bot = rig->bot, answer = std::move(answer)](const OrderEvent& ev)
    {
      if (ev.status == OrderEventStatus::CANCELED && bot.numberOf(ev.order.id) == "2")
      {
        answer(bot);
      }
    };
    return rig;
  };
  const auto longWithAnOrder = [](Bot& b)
  {
    b.buy(2);
    b.limitBuy(40000, 1);
  };

  const auto all = rigWith(kRateThatSinks, longWithAnOrder, sells(2));
  all->run(withoutBidsUntil4());
  EXPECT_EQ(all->fills, (Trail{"1: 1 buy 2@50001", "4: 3 sell 2@49990"}));
  EXPECT_EQ(all->legs(), "flat");
  EXPECT_EQ(all->stats.liquidations, 0u);
  EXPECT_EQ(all->stack.liquidation().liquidationsCount(), 0u);
  expectNear(all->stats.finalEquity, 398.0072);

  const auto part = rigWith(kRateThatSinks, longWithAnOrder, sells(0.5));
  part->run(withoutBidsUntil4());
  EXPECT_EQ(part->fills,
            (Trail{"1: 1 buy 2@50001", "4: 3 sell 0.5@49990", "4: close sell 1.5@49990"}));
  EXPECT_EQ(part->stats.liquidations, 1u);
  EXPECT_EQ(part->stack.liquidation().liquidationsCount(), 1u);
  expectNear(part->stats.finalEquity, 398.0072);

  const auto ofAShort = rigWith(
      -kRateThatSinks,
      [](Bot& b)
      {
        b.sell(2);
        b.limitSell(60000, 1);
      },
      buys(2));
  ofAShort->run({book(1, {{49999, 10}}, {{50001, 10}}), book(2, {{49999, 10}}, {}),
                 book(3, {{49999, 10}}, {}), book(4, {{49990, 5}}, {{50010, 5}}),
                 book(5, {{49990, 5}}, {{50010, 5}})});
  EXPECT_EQ(ofAShort->fills, (Trail{"1: 1 sell 2@49999", "4: 3 buy 2@50010"}));
  EXPECT_EQ(ofAShort->legs(), "flat");
  EXPECT_EQ(ofAShort->stats.liquidations, 0u);
  expectNear(ofAShort->stats.finalEquity, 397.9928);
}

// ===== A venue that is down =====

TEST(BacktestRunAccount, NothingIsLiquidatedWhileTheVenueIsDown)
{
  const auto runWith = [](Rig& rig, double after)
  {
    rig.stack.venue().scheduleOutage(ns(10), 10 * kSec, OnOutage::HOLD);
    rig.at(1, buys(2));
    rig.run({trade(1, 50000), trade(5, 49000), trade(12, 44000), trade(15, 44000),
             trade(25, after), trade(26, after)});
  };

  Rig recovered;
  runWith(recovered, 49000);
  EXPECT_EQ(recovered.stats.liquidations, 0u);
  expectNear(recovered.stats.finalEquity, 7960.0);

  Rig fallen;
  runWith(fallen, 45000);
  EXPECT_EQ(fallen.fills, (Trail{"1: 1 buy 2@50000", "25: close sell 2@45000"}));
  expectNear(fallen.stats.coveredLoss, 76.0);

  // The price after the outage is the one it fell to inside it.
  Rig unmoved;
  unmoved.stack.venue().scheduleOutage(ns(10), 10 * kSec, OnOutage::HOLD);
  unmoved.at(1, buys(2));
  unmoved.run({trade(1, 50000), trade(12, 45000), trade(25, 45000), trade(26, 45000)});
  EXPECT_EQ(unmoved.fills, (Trail{"1: 1 buy 2@50000", "25: close sell 2@45000"}));
}

TEST(BacktestRunAccount, FundingGoesOnWhileTheVenueIsDown)
{
  Rig rig;
  rig.stack.venue().scheduleOutage(ns(10), 10 * kSec, OnOutage::HOLD);
  rig.at(1, buys(2));
  rig.funding({{15, 0.001}});

  rig.run({trade(1, 50000), trade(5, 49000), trade(12, 49000), trade(25, 49000)});

  EXPECT_EQ(rig.payments(), (Trail{"15: A 2@49000 x 0.001 = -98"}));
}

TEST(BacktestRunAccount, ABarOfAnOutageSettlesAtItsOpenAsWell)
{
  Rig rig;
  rig.stack.venue().scheduleOutage(ns(2.5), kSec, OnOutage::HOLD);
  rig.at(1, buys(1));
  rig.funding({{2.2, 0.001}, {2.6, 0.001}});

  rig.runBars({bar(0, 1, flat(50000)), bar(1, 2, flat(50000)),
               bar(2, 3, {49000, 50000, 49000, 50000})});

  EXPECT_EQ(rig.payments(),
            (Trail{"2.2: A 1@49000 x 0.001 = -49", "2.6: A 1@49000 x 0.001 = -49"}));
}

TEST(BacktestRunAccount, TheMarkGoesOnWhileTheVenueIsDown)
{
  Rig onTrades;
  onTrades.stack.venue().scheduleOutage(ns(10), 10 * kSec, OnOutage::HOLD);
  onTrades.at(1, buys(2));
  onTrades.funding({{15, 0.001}});
  onTrades.run({trade(1, 50000), trade(5, 49000), trade(12, 48000), trade(16, 47000)});
  EXPECT_EQ(onTrades.payments(), (Trail{"15: A 2@48000 x 0.001 = -96"}));
  ASSERT_EQ(onTrades.result->openPositions().size(), 1u);
  EXPECT_EQ(num(onTrades.result->openPositions()[0].markPrice.toDouble()), "47000");
  expectNear(onTrades.account().markFor(A).toDouble(), 47000.0);
  expectNear(onTrades.stats.finalEquity, 3864.0);

  Rig onBars;
  onBars.stack.venue().scheduleOutage(ns(2.5), kSec, OnOutage::HOLD);
  onBars.at(1, buys(2));
  onBars.funding({{3, 0.001}});
  onBars.runBars({bar(0, 1, flat(50000)), bar(1, 2, flat(50000)),
                  bar(2, 3, {50000, 50000, 40000, 49000})});
  EXPECT_EQ(onBars.payments(), (Trail{"3: A 2@49000 x 0.001 = -98"}));
  expectNear(onBars.account().markFor(A).toDouble(), 49000.0);
  expectNear(onBars.stats.finalEquity, 7862.0);
}

TEST(BacktestRunAccount, ABarOfAnOutageLiquidatesNothing)
{
  const auto runWith = [](Rig& rig, const Prices& after)
  {
    rig.stack.venue().scheduleOutage(ns(2.5), kSec, OnOutage::HOLD);
    rig.at(1, buys(2));
    rig.runBars({bar(0, 1, flat(50000)), bar(1, 2, flat(50000)),
                 bar(2, 3, {50000, 50000, 40000, 49000}), bar(3, 4, after)});
  };

  Rig recovered;
  runWith(recovered, flat(49000));
  EXPECT_EQ(recovered.stats.liquidations, 0u);
  expectNear(recovered.stats.finalEquity, 7960.0);

  Rig fallen;
  runWith(fallen, {45000, 46000, 44900, 45500});
  EXPECT_EQ(fallen.fills, (Trail{"2: 1 buy 2@50000", "4: close sell 2@45000"}));
  expectNear(fallen.stats.coveredLoss, 76.0);
}

// ===== Liquidation on bars =====

TEST(BacktestRunAccount, ALongIsClosedAtTheFirstPriceUnderWaterOfTheBar)
{
  Rig rig;
  rig.at(1, buys(2));

  rig.runBars({bar(0, 1, flat(50000)), bar(1, 2, {50000, 50000, 45200, 48000}),
               bar(2, 3, flat(48000))});

  EXPECT_EQ(rig.books, (Trail{"2: 1 buy 2@50000 | 9960 | A 2@50000",
                              "2: close sell 2@45246.23 | 416.263016 | flat"}));
  EXPECT_EQ(rig.seen.at(1), "2: 416.263016 + 0 | flat");
  EXPECT_EQ(rig.stats.liquidations, 1u);
  expectNear(rig.stats.totalPnl, -9507.54);
  expectNear(rig.stats.totalFees, 76.196984);
}

TEST(BacktestRunAccount, ABarHasToReachThePriceUnderWater)
{
  Rig touched;
  touched.at(1, buys(2));
  touched.runBars({bar(0, 1, flat(50000)), bar(1, 2, {50000, 50000, 45246.23, 48000})});
  EXPECT_EQ(touched.stats.liquidations, 1u);
  expectNear(touched.stats.finalEquity, 416.263016);

  Rig missed;
  missed.at(1, buys(2));
  missed.runBars({bar(0, 1, flat(50000)), bar(1, 2, {50000, 50000, 45246.24, 48000})});
  EXPECT_EQ(missed.stats.liquidations, 0u);
  expectNear(missed.stats.finalEquity, 5960.0);
}

TEST(BacktestRunAccount, ALimitOrderAtTheLowOnlyWaitsInItsQueue)
{
  // With the 20 of the limit order at 46000 the account would be under water.
  Rig rig;
  rig.stack.executor().setQueueModel(QueueModel::TOB, 1);
  rig.at(1, buys(2));
  rig.at(2, [](Bot& b)
         { b.limitBuy(46000, 20); });

  rig.runBars({bar(0, 1, flat(50000)), bar(1, 2, flat(50000)),
               bar(2, 3, {50000, 50000, 46000, 46100}), bar(3, 4, flat(46100))});

  EXPECT_EQ(rig.fills, (Trail{"2: 1 buy 2@50000"}));
  EXPECT_EQ(rig.stats.liquidations, 0u);
  expectNear(rig.stats.finalEquity, 9960.0 - 7800.0);
}

TEST(BacktestRunAccount, AShortIsClosedOnTheWayToTheHigh)
{
  Rig rig;
  rig.at(1, sells(2));

  rig.runBars({bar(0, 1, flat(50000)), bar(1, 2, {50000, 55000, 50000, 52000})});

  EXPECT_EQ(rig.books.back(), "2: close buy 2@54706.47 | 503.294824 | flat");
  EXPECT_EQ(rig.stats.liquidations, 1u);
}

TEST(BacktestRunAccount, AnOpenPastTheLiquidationPriceClosesThere)
{
  Rig rig;
  rig.at(1, buys(2));

  rig.runBars({bar(0, 1, flat(50000)), bar(1, 2, flat(50000)),
               bar(2, 3, {44000, 46000, 43000, 45000})});

  EXPECT_EQ(rig.fills, (Trail{"2: 1 buy 2@50000", "3: close sell 2@44000"}));
  expectNear(rig.stats.totalPnl, -12000.0);
  expectNear(rig.stats.coveredLoss, 2075.2);
  expectNear(rig.stats.finalEquity, 0.0);
}

TEST(BacktestRunAccount, OrdersBehindTheLiquidationPriceOfABarAreCanceled)
{
  Rig rig;
  rig.at(1, [](Bot& b)
         {
           b.buy(2);
           b.stopSell(45000, 2);
           b.takeProfitSell(51000, 2);
           b.limitBuy(44950, 1); });

  rig.runBars({bar(0, 1, flat(50000)), bar(1, 2, {50000, 50000, 44900, 50500}),
               bar(2, 3, {50500, 51500, 44900, 50500})});

  ASSERT_EQ(rig.orders.size(), 5u) << joinedLines(rig.orders);
  EXPECT_EQ(rig.orders[0], "2: FILLED 1");
  EXPECT_EQ(sorted({rig.orders.begin() + 1, rig.orders.end() - 1}),
            (Trail{"2: CANCELED 2", "2: CANCELED 3", "2: CANCELED 4"}));
  EXPECT_EQ(rig.orders[4], "2: FILLED close");
  EXPECT_EQ(rig.legs(), "flat");
  expectNear(rig.stats.finalCapital, 416.263016);
}

TEST(BacktestRunAccount, AStopBeforeTheLiquidationPriceOfABarTradesFirst)
{
  // One tick before the liquidation price, wherever the stop is before it.
  for (const double trigger : {49000.0, 46000.0, 45250.0})
  {
    SCOPED_TRACE(num(trigger));
    Rig rig;
    rig.at(1, [=](Bot& b)
           {
             b.buy(2);
             b.stopSell(trigger, 2); });

    rig.runBars({bar(0, 1, flat(50000)), bar(1, 2, {50000, 50000, 45200, 48000})});

    EXPECT_EQ(rig.fills, (Trail{"2: 1 buy 2@50000", "2: 2 sell 2@45246.24"}));
    EXPECT_EQ(rig.orders, (Trail{"2: FILLED 1", "2: FILLED 2"}));
    EXPECT_EQ(rig.stats.liquidations, 0u);
    expectNear(rig.stats.finalEquity, 416.283008);
  }

  Rig up;
  up.at(1, [](Bot& b)
        {
          b.sell(2);
          b.stopBuy(54000, 2); });
  up.runBars({bar(0, 1, flat(50000)), bar(1, 2, {50000, 55000, 50000, 52000})});
  EXPECT_EQ(up.fills, (Trail{"2: 1 sell 2@50000", "2: 2 buy 2@54706.46"}));
  EXPECT_EQ(up.stats.liquidations, 0u);
  expectNear(up.stats.finalEquity, 503.314832);
}

TEST(BacktestRunAccount, WhatAStopLeavesIsCheckedOnTheRestOfTheWay)
{
  const auto runWith = [](Rig& rig, double low)
  {
    rig.at(1, [](Bot& b)
           {
             b.buy(2);
             b.stopSell(46000, 1); });
    rig.runBars({bar(0, 1, flat(50000)), bar(1, 2, {50000, 50000, low, 48000})});
  };

  Rig kept;
  runWith(kept, 45200);
  EXPECT_EQ(kept.books, (Trail{"2: 1 buy 2@50000 | 9960 | A 2@50000",
                               "2: 2 sell 1@45246.24 | 5188.141504 | A 1@50000"}));
  EXPECT_EQ(kept.stats.liquidations, 0u);
  expectNear(kept.stats.finalEquity, 3188.141504);

  // 5188.141504 + P - 50000 < P x 0.004 below 44991.8258.
  Rig closed;
  runWith(closed, 44900);
  EXPECT_EQ(closed.books, (Trail{"2: 1 buy 2@50000 | 9960 | A 2@50000",
                                 "2: 2 sell 1@45246.24 | 5188.141504 | A 1@50000",
                                 "2: close sell 1@44991.82 | 161.964776 | flat"}));
  EXPECT_EQ(closed.stats.liquidations, 1u);
}

TEST(BacktestRunAccount, AStopOnAnEarlierWayMovesTheLiquidationPrice)
{
  // A short that a stop makes larger on the way to the low, where nothing is
  // liquidated, and that is closed on the way to the high.
  Rig rig;
  rig.at(1, [](Bot& b)
         {
           b.sell(2);
           b.stopSell(49000, 1); });

  rig.runBars({bar(0, 1, flat(50000)), bar(1, 2, {50000, 55000, 48900, 52000})});

  // 9940.44 + 148900 - 3P < 3P x 0.005 above 52683.3964.
  EXPECT_EQ(rig.fills, (Trail{"2: 1 sell 2@50000", "2: 2 sell 1@48900", "2: close buy 3@52683.4"}));
  expectNear(rig.stats.finalEquity, 727.01992);
}

TEST(BacktestRunAccount, OrdersTradeAsWithoutAnAccountWhereNothingIsLiquidated)
{
  const auto runWith = [](Rig& rig)
  {
    rig.at(1, [](Bot& b)
           {
             b.buy(2);
             b.stopSell(46000, 1);
             b.limitBuy(47000, 0.5);
             b.takeProfitSell(51000, 0.5); });
    rig.at(3, [](Bot& b)
           {
             b.stopBuy(51200, 1);
             b.limitSell(52000, 1.5); });
    rig.runBars({bar(0, 1, flat(50000)), bar(1, 2, {50000, 50400, 45700, 48000}),
                 bar(2, 3, {48000, 51500, 47800, 51000}), bar(3, 4, {51000, 53000, 50500, 52500})});
  };
  Rig tracked;
  runWith(tracked);
  Rig untracked({.attach = Attach::Untracked});
  runWith(untracked);

  EXPECT_EQ(tracked.stats.liquidations, 0u);
  EXPECT_EQ(tracked.fills.size(), 6u);
  EXPECT_EQ(tracked.fills, untracked.fills);
  EXPECT_EQ(tracked.orders, untracked.orders);

  // The low of the bar is 53.77 above the liquidation price.
  Rig stopped;
  stopped.at(1, [](Bot& b)
             {
               b.buy(2);
               b.stopSell(46000, 2); });
  stopped.runBars({bar(0, 1, flat(50000)), bar(1, 2, {50000, 50000, 45300, 48000})});
  EXPECT_EQ(stopped.fills.back(), "2: 2 sell 2@45300");
  expectNear(stopped.stats.finalEquity, 523.76);
}

namespace
{

// The orders trade at 50000, the open of `next`, or wait from there on.
void onOneBar(Rig& rig, Rig::Action orders, const Prices& next)
{
  rig.at(1, std::move(orders));
  rig.runBars({bar(0, 1, flat(50000)), bar(1, 2, next)});
}

}  // namespace

TEST(BacktestRunAccount, ALimitOrderOnTheWayMovesTheLiquidationPrice)
{
  // 9950.8 + 3P - 146000 < 3P x 0.005 below 45577.6214. 2 held are safe down to
  // 45246.24, so the second low is under water only with the limit.
  for (const double low : {45200.0, 45300.0, 45577.62})
  {
    SCOPED_TRACE(num(low));
    Rig rig;
    onOneBar(
        rig, [](Bot& b)
        {
          b.buy(2);
          b.limitBuy(46000, 1); },
        {50000, 50000, low, 48000});

    EXPECT_EQ(rig.books, (Trail{"2: 1 buy 2@50000 | 9960 | A 2@50000",
                                "2: 2 buy 1@46000 | 9950.8 | A 3@48666.666667",
                                "2: close sell 3@45577.62 | 628.966856 | flat"}));
    EXPECT_EQ(rig.stats.liquidations, 1u);
    EXPECT_EQ(rig.seen.back(), "2: 628.966856 + 0 | flat");
  }

  Rig missed;
  onOneBar(
      missed, [](Bot& b)
      {
        b.buy(2);
        b.limitBuy(46000, 1); },
      {50000, 50000, 45577.63, 48000});
  EXPECT_EQ(missed.stats.liquidations, 0u);
  EXPECT_EQ(missed.legs(), "A 3@48666.666667");
}

// The fills of the way are planned before the price moves, so the order at 48000
// does not trade either.
TEST(BacktestRunAccount, ALimitOrderOnTheWayThatDoesNotFitStopsTheRun)
{
  for (const bool isLong : {true, false})
  {
    SCOPED_TRACE(isLong ? "a buy adds to a long" : "a buy turns a short");
    Rig rig;
    const auto run = [&]
    {
      onOneBar(
          rig, [&](Bot& b)
          {
            isLong ? b.buy(1) : b.sell(1);
            b.limitBuy(48000, 0.5);
            b.limitBuy(46000, 2'100'000);  // a value of 9.66e10
          },
          {50000, 50000, 45000, 48000});
    };
    EXPECT_TRUE(refuses<std::overflow_error>(run, "backtest: the value of a fill does not fit"));
    EXPECT_EQ(rig.fills, (Trail{isLong ? "2: 1 buy 1@50000" : "2: 1 sell 1@50000"}));
  }
}

// A position of 6e10 and an order of more than 5e10 would not fit together.
TEST(BacktestRunAccount, ALimitOrderOnTheWayThatClosesIsNotAddedToThePosition)
{
  for (const bool isLong : {true, false})
  {
    SCOPED_TRACE(isLong ? "a long" : "a short");
    Rig rig({.equity = 2e10});
    rig.stack.fees() = FeeSchedule{};
    rig.stack.fees().addTier(0.0, 0.0, 0.0);
    onOneBar(
        rig, [&](Bot& b)
        {
          isLong ? b.buy(1.2e6) : b.sell(1.2e6);
          isLong ? b.limitSell(54000, 1.2e6) : b.limitBuy(46000, 1.2e6); },
        isLong ? Prices{50000, 55000, 50000, 52000} : Prices{50000, 50000, 45000, 48000});

    EXPECT_EQ(rig.legs(), "flat");
    EXPECT_EQ(rig.stats.liquidations, 0u);
    // 2e10 + 4000 x 1.2e6
    EXPECT_EQ(rig.account().equity().toDouble(), 24'800'000'000.0);
  }
}

// 5e10 are held, and the order for 4.6e10 or 5.4e10 fits only without them. The
// one before it does not trade either.
TEST(BacktestRunAccount, ALimitOrderOnTheWayThatMakesThePositionTooLargeStopsTheRun)
{
  for (const bool isLong : {true, false})
  {
    SCOPED_TRACE(isLong ? "a long" : "a short");
    Rig rig({.equity = 2e10});
    const auto run = [&]
    {
      onOneBar(
          rig, [&](Bot& b)
          {
            isLong ? b.buy(1e6) : b.sell(1e6);
            isLong ? b.limitBuy(48000, 0.5) : b.limitSell(52000, 0.5);
            isLong ? b.limitBuy(46000, 1e6) : b.limitSell(54000, 1e6); },
          isLong ? Prices{50000, 50000, 45000, 48000} : Prices{50000, 55000, 50000, 52000});
    };
    EXPECT_TRUE(refuses<std::overflow_error>(run, "the value of a position does not fit"));
    EXPECT_EQ(rig.fills, (Trail{isLong ? "2: 1 buy 1000000@50000" : "2: 1 sell 1000000@50000"}));
  }
}

// 52000 x 1.8e6 = 9.36e10 is past the range, which matters only to a fee.
TEST(BacktestRunAccount, ALimitOrderOnTheWayIsCheckedAtTheMakerRate)
{
  Rig rig({.equity = 2e10, .makerFeeRate = 0.0, .takerFeeRate = 0.0005});
  rig.stack.fees() = FeeSchedule{};
  onOneBar(
      rig, [](Bot& b)
      {
        b.buy(1.8e6);
        b.limitSell(52000, 1.8e6); },
      {50000, 53000, 50000, 52500});

  EXPECT_EQ(rig.fills, (Trail{"2: 1 buy 1800000@50000", "2: 2 sell 1800000@52000"}));
  // 2e10 + 2000 x 1.8e6 - 9e10 x 0.0005
  EXPECT_EQ(rig.account().equity().toDouble(), 23'555'000'000.0);
}

// A short of 1.8e6 is worth more than the largest Volume, 92233720368.54775807,
// above 51240.96. 1.5e10 + 9e10 - 1.8e6 x P < 1.8e6 x P x 0.1 above 53030.3030.
// With the margin of the largest Volume it would be above 53209.2377. From a
// high of 100000 on the headroom there is past the range too, and from 103000 on
// the loss is.
TEST(BacktestRunAccount, AShortWorthMoreThanTheRangeIsLiquidatedByItsWholeValue)
{
  const auto runUpTo = [](Rig& rig, double high)
  {
    rig.stack.fees() = FeeSchedule{};
    onOneBar(rig, sells(1.8e6), {50000, high, 50000, 52000});
  };
  const RigSetup noFees{.equity = 1.5e10, .makerFeeRate = 0.0, .takerFeeRate = 0.0};
  for (const double high : {53030.31, 53100.0, 55000.0, 90000.0, 100000.0, 101000.0, 103000.0, 120000.0})
  {
    SCOPED_TRACE(num(high));
    Rig rig(noFees);
    runUpTo(rig, high);
    EXPECT_EQ(rig.fills, (Trail{"2: 1 sell 1800000@50000", "2: close buy 1800000@53030.31"}));
    EXPECT_EQ(rig.stats.liquidations, 1u);
    // 1.5e10 - 3030.31 x 1.8e6
    EXPECT_EQ(rig.account().equity().toDouble(), 9'545'442'000.0);
  }

  Rig missed(noFees);
  runUpTo(missed, 53030.30);
  EXPECT_EQ(missed.stats.liquidations, 0u);
  EXPECT_EQ(missed.legs(), "A -1800000@50000");
}

// The value of a long is past the range above 51240.96 and its profit above
// 101240.96, neither of which is under water.
// 1.5e10 - 9e10 + 1.8e6 x P < 1.8e6 x P x 0.1 below 46296.2963.
TEST(BacktestRunAccount, ALongThatWasWorthMoreThanTheRangeIsLiquidatedOnTheWayBack)
{
  for (const double high : {90000.0, 100000.0, 101000.0, 103000.0, 120000.0})
  {
    SCOPED_TRACE(num(high));
    Rig rig({.equity = 1.5e10, .makerFeeRate = 0.0, .takerFeeRate = 0.0});
    rig.stack.fees() = FeeSchedule{};
    rig.at(1, buys(1.8e6));

    rig.runBars({bar(0, 1, flat(50000)), bar(1, 2, {50000, high, 50000, high}),
                 bar(2, 3, {high, high, 46000, 48000})});

    EXPECT_EQ(rig.fills, (Trail{"2: 1 buy 1800000@50000", "3: close sell 1800000@46296.29"}));
    EXPECT_EQ(rig.stats.liquidations, 1u);
    // 1.5e10 - 3703.71 x 1.8e6
    EXPECT_EQ(rig.account().equity().toDouble(), 8'333'322'000.0);
  }
}

TEST(BacktestRunAccount, AShortWorthMoreThanTheRangeIsLiquidatedOnATrade)
{
  Rig rig({.equity = 1.5e10, .makerFeeRate = 0.0, .takerFeeRate = 0.0});
  rig.stack.fees() = FeeSchedule{};
  rig.at(1, sells(1.8e6));

  rig.run(trades({50000, 53030.30, 53030.31, 53000}));

  EXPECT_EQ(rig.fills, (Trail{"1: 1 sell 1800000@50000", "3: close buy 1800000@53030.31"}));
  EXPECT_EQ(rig.stats.liquidations, 1u);
  EXPECT_EQ(rig.account().equity().toDouble(), 9'545'442'000.0);
}

TEST(BacktestRunAccount, LimitOrdersBehindTheLiquidationPriceAreCanceled)
{
  // The first one moves the liquidation price to 45577.62. For 2 it is behind
  // the other two as well, for 3 it is before them.
  Rig one;
  onOneBar(
      one, [](Bot& b)
      {
        b.buy(2);
        b.limitBuy(46000, 1);
        b.limitBuy(45500, 1);
        b.limitBuy(45400, 1); },
      {50000, 50000, 45200, 50500});
  EXPECT_EQ(one.fills, (Trail{"2: 1 buy 2@50000", "2: 2 buy 1@46000", "2: close sell 3@45577.62"}));
  EXPECT_EQ(sorted({one.orders.begin() + 2, one.orders.end() - 1}),
            (Trail{"2: CANCELED 3", "2: CANCELED 4"}));
  EXPECT_EQ(one.legs(), "flat");
  expectNear(one.stats.finalCapital, 628.966856);

  // 9950.5 + 3P - 147500 < 3P x 0.005 below 46080.2345.
  Rig two;
  onOneBar(
      two, [](Bot& b)
      {
        b.buy(2);
        b.limitBuy(48000, 0.5);
        b.limitBuy(47000, 0.5);
        b.limitBuy(46000, 1);
        b.limitBuy(45000, 1); },
      {50000, 50000, 44900, 50500});
  EXPECT_EQ(two.fills, (Trail{"2: 1 buy 2@50000", "2: 2 buy 0.5@48000", "2: 3 buy 0.5@47000",
                              "2: close sell 3@46080.23"}));
  EXPECT_EQ(sorted({two.orders.begin() + 3, two.orders.end() - 1}),
            (Trail{"2: CANCELED 4", "2: CANCELED 5"}));
  EXPECT_EQ(two.stats.liquidations, 1u);
  expectNear(two.stats.finalCapital, 635.893724);
}

TEST(BacktestRunAccount, AShortIsMadeLargerByLimitOrdersOnTheWayUp)
{
  // 9949.2 + 154000 - 3P < 3P x 0.005 above 54377.8441.
  Rig rig;
  onOneBar(
      rig, [](Bot& b)
      {
        b.sell(2);
        b.limitSell(54000, 1);
        b.limitSell(54500, 1); },
      {50000, 55000, 50000, 52000});

  EXPECT_EQ(rig.books, (Trail{"2: 1 sell 2@50000 | 9960 | A -2@50000",
                              "2: 2 sell 1@54000 | 9949.2 | A -3@51333.333333",
                              "2: close buy 3@54377.85 | 750.39658 | flat"}));
  EXPECT_EQ(rig.orders.at(2), "2: CANCELED 3");
}

TEST(BacktestRunAccount, ALimitOrderCanSinkTheAccountAtItsOwnPrice)
{
  // 6 held at 46000 need a margin of 1 %, 2760, and have 1923.2.
  Rig rig;
  onOneBar(
      rig, [](Bot& b)
      {
        b.buy(2);
        b.limitBuy(46000, 4);
        b.limitBuy(46000, 1); },
      {50000, 50000, 45900, 48000});

  EXPECT_EQ(rig.books, (Trail{"2: 1 buy 2@50000 | 9960 | A 2@50000",
                              "2: 2 buy 4@46000 | 9923.2 | A 6@47333.333333",
                              "2: close sell 6@46000 | 1812.8 | flat"}));
  EXPECT_EQ(rig.orders, (Trail{"2: FILLED 1", "2: FILLED 2", "2: CANCELED 3", "2: FILLED close"}));
}

TEST(BacktestRunAccount, ALimitOrderThatReducesThePositionCanSaveIt)
{
  // On the way to the low, before the price would have closed 2 at 54706.47.
  Rig down;
  onOneBar(
      down, [](Bot& b)
      {
        b.sell(2);
        b.limitBuy(49000, 1); },
      {50000, 55000, 48900, 52000});
  EXPECT_EQ(down.books, (Trail{"2: 1 sell 2@50000 | 9960 | A -2@50000",
                               "2: 2 buy 1@49000 | 10950.2 | A -1@50000"}));
  EXPECT_EQ(down.stats.liquidations, 0u);
  expectNear(down.stats.finalEquity, 8950.2);

  // On the way to the high, before the close would have closed 2 at 45246.23.
  Rig up;
  onOneBar(
      up, [](Bot& b)
      {
        b.buy(2);
        b.limitSell(51000, 1); },
      {50000, 51500, 49900, 45200});
  EXPECT_EQ(up.fills, (Trail{"2: 1 buy 2@50000", "2: 2 sell 1@51000"}));
  EXPECT_EQ(up.stats.liquidations, 0u);
  expectNear(up.stats.finalEquity, 6149.8);
}

TEST(BacktestRunAccount, APositionOpenedOnAWayIsClosedOnIt)
{
  // 9961.6 + 4P - 192000 < 4P x 0.005 below 45738.2914.
  Rig rig;
  onOneBar(
      rig, [](Bot& b)
      { b.limitBuy(48000, 4); }, {50000, 50000, 45000, 47000});

  EXPECT_EQ(rig.books, (Trail{"2: 1 buy 4@48000 | 9961.6 | A 4@48000",
                              "2: close sell 4@45738.29 | 841.578736 | flat"}));
  EXPECT_EQ(rig.stats.liquidations, 1u);
}

TEST(BacktestRunAccount, TheLiquidationPriceComesBeforeALimitOrderAtTheSamePrice)
{
  Rig behind;
  onOneBar(
      behind, [](Bot& b)
      {
        b.buy(2);
        b.limitBuy(45246.23, 1); },
      {50000, 50000, 45200, 48000});
  EXPECT_EQ(behind.orders, (Trail{"2: FILLED 1", "2: CANCELED 2", "2: FILLED close"}));
  expectNear(behind.stats.finalCapital, 416.263016);

  // One tick before it the limit trades, and 3 are under water right there.
  Rig before;
  onOneBar(
      before, [](Bot& b)
      {
        b.buy(2);
        b.limitBuy(45246.24, 1); },
      {50000, 50000, 45200, 48000});
  EXPECT_EQ(before.fills, (Trail{"2: 1 buy 2@50000", "2: 2 buy 1@45246.24",
                                 "2: close sell 3@45246.24"}));
  expectNear(before.stats.finalCapital, 389.135264);
}

TEST(BacktestRunAccount, AStopTradesBeforeTheLiquidationPriceThatALimitOrderMoved)
{
  Rig rig;
  onOneBar(
      rig, [](Bot& b)
      {
        b.buy(2);
        b.limitBuy(46000, 1);
        b.stopSell(45800, 3); },
      {50000, 50000, 45200, 48000});

  EXPECT_EQ(rig.fills, (Trail{"2: 1 buy 2@50000", "2: 2 buy 1@46000", "2: 3 sell 3@45577.63"}));
  EXPECT_EQ(rig.stats.liquidations, 0u);
  expectNear(rig.stats.finalCapital, 628.996844);
}

TEST(BacktestRunAccount, AStopThatTurnsThePositionOverIsClosedWhereItTraded)
{
  // 8 short need a margin of 1 %, more than the 271.5 or the 378.8 there are.
  for (const auto& [low, price, left] :
       {std::tuple{45200.0, "45246.24", 126.707072}, std::tuple{45300.0, "45300", 233.84}})
  {
    SCOPED_TRACE(num(low));
    Rig rig;
    onOneBar(
        rig, [](Bot& b)
        {
          b.buy(2);
          b.stopSell(46000, 10); },
        {50000, 50000, low, 48000});

    EXPECT_EQ(rig.fills, (Trail{"2: 1 buy 2@50000", std::string("2: 2 sell 10@") + price,
                                std::string("2: close buy 8@") + price}));
    expectNear(rig.stats.finalCapital, left);
  }
}

TEST(BacktestRunAccount, LimitOrdersThatNeedNoClosingTradeAsWithoutAnAccount)
{
  for (const Attach attach : {Attach::Tracked, Attach::Untracked})
  {
    SCOPED_TRACE(attach == Attach::Tracked);
    // A way goes past a limit; a touch is not enough. Limits of one way are
    // booked in the order they were sent, and stops at the end of it.
    Rig rig({.attach = attach});
    onOneBar(
        rig, [](Bot& b)
        {
          b.buy(1);
          b.limitBuy(47000, 0.5);
          b.limitBuy(48000, 0.5);
          b.limitBuy(46500, 0.5);
          b.stopSell(47500, 1);
          b.limitBuy(50100, 0.1);
          b.limitSell(52000, 0.5); },
        {50000, 52000, 46500, 48000});

    EXPECT_EQ(rig.fills, (Trail{"2: 1 buy 1@50000", "2: 6 buy 0.1@50000", "2: 2 buy 0.5@47000",
                                "2: 3 buy 0.5@48000", "2: 5 sell 1@46500"}));
    EXPECT_EQ(rig.stats.liquidations, 0u);
    // 20 + 2 taken, 4.7 + 4.8 made, 18.6 taken.
    expectNear(rig.stats.totalFees, 50.1);
  }
}

TEST(BacktestRunAccount, TheMarginRateCanChangeOnTheWay)
{
  // More than 250000 need 1 %, less need 0.5 %. 5.2 are worth that at 48076.92:
  // 5.148P < 248104 is under water below 48194.2502, and just below 48076.92
  // the account is above water again. 5.1 are worth it at 49019.61 already:
  // 5.0745P < 243102 is under water below 47906.5918.
  struct Case
  {
    double qty;
    double low;
    const char* closed;  // nothing is closed when empty
    double left;
  };
  for (const Case& c : {Case{5.2, 48150, "48194.25", 2405.85596},
                        Case{5.2, 48050, "48194.25", 2405.85596},
                        Case{5.2, 47900, "48194.25", 2405.85596}, Case{5.1, 48150, "", 0.0},
                        Case{5.1, 48050, "", 0.0}, Case{5.1, 47900, "47906.59", 1123.879556}})
  {
    SCOPED_TRACE(num(c.qty) + " down to " + num(c.low));
    Rig rig({.equity = 12000.0});
    onOneBar(rig, buys(c.qty), {50000, 50000, c.low, 49000});

    ASSERT_EQ(rig.stats.liquidations, *c.closed == '\0' ? 0u : 1u);
    if (rig.stats.liquidations == 1)
    {
      EXPECT_EQ(rig.fills.back(), "2: close sell " + num(c.qty) + "@" + c.closed);
      expectNear(rig.stats.finalCapital, c.left);
    }
  }
}

TEST(BacktestRunAccount, APositionThatALimitOrderTurnsOverIsClosedOnTheSameWay)
{
  struct Case
  {
    const char* label;
    double first;  // the price the position is opened at
    Rig::Action open;
    Rig::Action turn;
    Prices next;
    const char* turned;
    const char* closed;
    double left;
  };
  const std::vector<Case> cases{
      // 13952.4 + 2P - 92000 < 2P x 0.005 below 39219.8995.
      {"a short with a profit", 50000, sells(1), [](Bot& b)
       { b.limitBuy(46000, 3); },
       {50000, 50000, 38000, 38000},
       "3: 2 buy 3@46000 | 13952.4 | A 2@46000",
       "3: close sell 2@39219.89 | 360.804088 | flat",
       360.804088},
      // 4056.46 + 2P - 91800 < 2P x 0.005 below 44092.2312.
      {"a short with a loss", 40000, sells(1), [](Bot& b)
       { b.limitBuy(45900, 3); },
       {46000, 46000, 43000, 43000},
       "3: 2 buy 3@45900 | 4056.46 | A 2@45900",
       "3: close sell 2@44092.23 | 405.646216 | flat",
       405.646216},
      // 13936.8 + 162000 - 3P < 3P x 0.005 above 58353.8308.
      {"a long", 50000, buys(1), [](Bot& b)
       { b.limitSell(54000, 4); },
       {50000, 59000, 50000, 59000},
       "3: 2 sell 4@54000 | 13936.8 | A -3@54000",
       "3: close buy 3@58353.84 | 805.255392 | flat",
       805.255392},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.label);
    Rig rig;
    rig.at(1, c.open);
    rig.at(2, c.turn);

    rig.runBars({bar(0, 1, flat(c.first)), bar(1, 2, flat(c.first)), bar(2, 3, c.next)});

    ASSERT_EQ(rig.books.size(), 3u) << joinedLines(rig.books);
    EXPECT_EQ(rig.books[1], c.turned);
    EXPECT_EQ(rig.books[2], c.closed);
    expectNear(rig.stats.finalCapital, c.left);
  }
}

// Four millions for 51.34 are turned over by limit orders. The price under water
// of what they open depends on the 0.02 that the average of 0.00001283 leaves
// out. 0.01 is one step of the price for a million coins.
TEST(BacktestRunAccount, TheLiquidationPriceCountsTheWholeCostOfWhatWasTurnedOver)
{
  struct Case
  {
    const char* label;
    Rig::Action first;
    Rig::Action second;
    Rig::Action turn;
    Prices next;
    std::vector<int64_t> won;  // in raws, the last of them by the closing
    int64_t closedAt;
    int64_t left;
  };
  const std::vector<Case> cases{
      // 9.979464 + 0.53 - 0.00524 + 0.73 - 0.00792 = 11.226304, and
      // 11.226304 + 13.20 - 0.01 P < 0.01 P x 0.004 above 2432.9.
      {"a long",
       buys(1e6),
       buys(3e6),
       [](Bot& b)
       {
         b.limitSell(0.00001310, 2e6);
         b.limitSell(0.00001320, 3e6);
       },
       {0.00001300, 0.00003000, 0.00001300, 0.00003000},
       {53'000'000, 73'000'000, -1'113'000'000},
       2433,
       8'657'200},
      // 9.979464 + 3.34 - 0.0144 = 13.305064, and
      // 13.305064 + 0.02 P - 24 < 0.02 P x 0.004 below 536.9.
      {"a short",
       sells(1e6),
       sells(3e6),
       [](Bot& b)
       { b.limitBuy(0.00001200, 6e6); },
       {0.00001300, 0.00001300, 0.00000400, 0.00000400},
       {334'000'000, -1'328'000'000},
       536,
       2'077'600},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.label);
    Rig rig({.equity = 10.0, .tick = 0.00000001});
    rig.at(1, c.first);
    rig.at(2, c.second);
    rig.at(3, c.turn);

    rig.runBars({bar(0, 1, flat(0.00001234)), bar(1, 2, flat(0.00001234)),
                 bar(2, 3, flat(0.00001300)), bar(3, 4, c.next)});

    std::vector<int64_t> won;
    for (const TradeRecord& trade : rig.result->trades())
    {
      won.push_back(trade.pnl.raw());
    }
    EXPECT_EQ(won, c.won) << joinedLines(rig.books);
    EXPECT_EQ(rig.stats.liquidations, 1u);
    ASSERT_FALSE(rig.result->fills().empty());
    EXPECT_EQ(rig.result->fills().back().price.raw(), c.closedAt);
    EXPECT_EQ(rig.account().equity().raw(), c.left);
  }
}

// A hundred millions sold for 1234.99 have an average of 0.0000123499, shown as
// 0.00001234. Three orders buy them back at that price, and each brings its part
// of the 0.99 between the two.
TEST(BacktestRunAccount, EachClosingOnTheWayTakesItsPartOfTheCost)
{
  Rig rig({.equity = 10.0, .tick = 0.00000001});
  rig.at(1, sells(1e6));
  rig.at(2, [](Bot& b)
         {
           b.sell(99e6);
           b.limitBuy(0.00001234, 98e6);
           b.limitBuy(0.00001234, 1e6);
           b.limitBuy(0.00001234, 21e6); });

  rig.runBars({bar(0, 1, flat(0.00001234)), bar(1, 2, flat(0.00001234)),
               bar(2, 3, {0.00001235, 0.00001235, 0.00001180, 0.00001220})});

  std::vector<std::pair<int64_t, int64_t>> closed;  // exit price, PnL
  for (const TradeRecord& t : rig.result->trades())
  {
    closed.emplace_back(t.exitPrice.raw(), t.pnl.raw());
  }
  // 0.99 x 98 %, 1 % and 1 %. The fees are 0.04 % of 1234.99 and 0.02 % of
  // 1480.8, which leaves a balance of 10.199844 and 20 millions bought for 246.8.
  // 10.199844 + 0.2 P - 246.8 < 0.2 P x 0.004 below 1187.75, P in raws.
  EXPECT_EQ(closed, (std::vector<std::pair<int64_t, int64_t>>{
                        {1234, 97'020'000}, {1234, 990'000}, {1234, 990'000}, {1187, -940'000'000}}));
  EXPECT_EQ(rig.stats.liquidations, 1u);
  // 10.199844 - 9.4 - 0.04 % of 237.4
  EXPECT_EQ(rig.account().equity().raw(), 70'488'400);
}

TEST(BacktestRunAccount, WhatIsOpenedAfterAClosingIsClosedFurtherOnTheWay)
{
  // 414.815137 are left with 0.08 bought at 45246.23: under water below
  // 40221.92.
  Rig rig;
  rig.onFill = [bought = false](Bot& b, const std::string& order) mutable
  {
    if (order == "close" && !std::exchange(bought, true))
    {
      b.buy(0.08);
    }
  };

  onOneBar(rig, buys(2), {50000, 50000, 40000, 40000});

  EXPECT_EQ(rig.books,
            (Trail{"2: 1 buy 2@50000 | 9960 | A 2@50000",
                   "2: close sell 2@45246.23 | 416.263016 | flat",
                   "2: 2 buy 0.08@45246.23 | 414.815137 | A 0.08@45246.23",
                   "2: close sell 0.08@40221.92 | 11.583235 | flat"}));
  EXPECT_EQ(rig.stats.liquidations, 2u);
}

TEST(BacktestRunAccount, AWayHoldsAsManyClosingsAsItNeeds)
{
  // After each closing the strategy opens a smaller position at that price.
  struct Case
  {
    std::string label;
    bool longs;
    bool farOrder;
  };
  for (const Case& c : {Case{"long", true, false}, Case{"long, with an order far away", true, true},
                        Case{"short", false, false},
                        Case{"short, with an order far away", false, true}})
  {
    SCOPED_TRACE(c.label);
    const auto open = [&](Bot& b, double qty)
    {
      if (c.farOrder)
      {
        c.longs ? b.limitSell(90000, 0.001) : b.limitBuy(10000, 0.001);
      }
      c.longs ? b.buy(qty) : b.sell(qty);
    };
    Rig rig;
    std::vector<double> next{0.002, 0.08};
    const Prices way = c.longs ? Prices{50000, 50000, 30000, 30000}
                               : Prices{50000, 70000, 50000, 70000};
    rig.onFill = [&](Bot& b, const std::string& order)
    {
      if (order == "close" && !next.empty())
      {
        const double qty = next.back();
        next.pop_back();
        open(b, qty);
      }
    };

    onOneBar(rig, [&](Bot& b)
             { open(b, 2); }, way);

    Trail closings;
    for (const std::string& line : rig.books)
    {
      if (line.find("close") != std::string::npos)
      {
        closings.push_back(line.substr(line.find("close")));
      }
    }
    EXPECT_EQ(closings, c.longs ? (Trail{"close sell 2@45246.23 | 416.263016 | flat",
                                         "close sell 0.08@40221.92 | 11.583235 | flat",
                                         "close sell 0.002@34584.73 | 0.24901 | flat"})
                                : (Trail{"close buy 2@54706.47 | 503.294824 | flat",
                                         "close buy 0.08@60732.85 | 17.490366 | flat",
                                         "close buy 0.002@69177.04 | 0.498058 | flat"}));
    EXPECT_EQ(rig.stats.coveredLoss, 0.0);
  }
}

TEST(BacktestRunAccount, EachOfTenClosingsOnAWayTradesAtItsOwnPrice)
{
  // After each closing the strategy buys for 150 times what is left. The price
  // that closes the new position is looked for tick by tick.
  const auto firstUnderWater = [](double balance, double qty, double entry)
  {
    int64_t cents = std::llround(entry * 100.0);
    const auto isUnder = [&]
    {
      const double notional = qty * static_cast<double>(cents) / 100.0;
      return balance + notional - qty * entry < notional * (notional < 50000.0 ? 0.004 : 0.005);
    };
    while (!isUnder())
    {
      --cents;
    }
    return num(static_cast<double>(cents) / 100.0);
  };
  Rig rig;
  Trail expected{"45246.23"};
  rig.onFill = [&](Bot& b, const std::string& order)
  {
    const double balance = rig.account().equity().toDouble();
    if (order != "close")
    {
      const LeveragedPosition& held = rig.account().positions().front();
      if (order != "1")
      {
        expected.push_back(
            firstUnderWater(balance, held.quantity.toDouble(), held.entryPrice.toDouble()));
      }
    }
    else if (expected.size() < 10)
    {
      b.buy(150.0 * balance / rig.runner.result().fills().back().price.toDouble());
    }
  };

  onOneBar(rig, buys(2), {50000, 50000, 30000, 30000});

  Trail closings;
  for (const Fill& fill : rig.result->fills())
  {
    if (fill.side == Side::SELL)
    {
      closings.push_back(num(fill.price.toDouble()));
    }
  }
  EXPECT_EQ(expected.size(), 10u);
  EXPECT_EQ(closings, expected);
}

TEST(BacktestRunAccount, WhatIsBoughtUnderWaterOnAWayIsClosedAtThatPrice)
{
  // 2 at 45246.23 need 452.46, and 380.066032 are left.
  Rig rig;
  rig.onFill = [bought = false](Bot& b, const std::string& order) mutable
  {
    if (order == "close" && !std::exchange(bought, true))
    {
      b.buy(2);
    }
  };

  onOneBar(rig, buys(2), {50000, 50000, 40000, 40000});

  EXPECT_EQ(rig.books.back().substr(rig.books.back().find("close")),
            "close sell 2@45246.23 | 343.869048 | flat");
  EXPECT_EQ(rig.stats.liquidations, 2u);
  EXPECT_EQ(rig.stats.coveredLoss, 0.0);
}

TEST(BacktestRunAccount, AStrategyThatBuysAgainAtTheSamePriceIsCutOff)
{
  // Without fees nothing changes between two closings: 2 at 45226.13 need
  // 452.2613, and 452.26 are left each time.
  Rig rig;
  rig.stack.fees() = FeeSchedule{};
  rig.stack.fees().addTier(0.0, 0.0, 0.0);
  rig.stack.executor().setRateLimitPolicy(RateLimitPolicy{});
  size_t closings = 0;
  rig.onFill = [&](Bot& b, const std::string& order)
  {
    if (order == "close" && ++closings < 5000)
    {
      b.buy(2);
    }
  };

  onOneBar(rig, buys(2), {50000, 50000, 40000, 40000});

  EXPECT_EQ(rig.fills.at(1).substr(rig.fills.at(1).find("close")), "close sell 2@45226.13");
  EXPECT_EQ(rig.fills.at(3).substr(rig.fills.at(3).find("close")), "close sell 2@45226.13");
  EXPECT_LT(closings, 1000u);
}

TEST(BacktestRunAccount, ThePathGoesOnAfterTwoClosingsAtOnePrice)
{
  // The 2 bought at 45246.23 are under water at once, the 0.1 bought after them
  // only at 41993.61.
  Rig rig;
  rig.onFill = [closings = 0](Bot& b, const std::string& order) mutable
  {
    if (order == "close" && ++closings < 3)
    {
      b.buy(closings == 1 ? 2 : 0.1);
    }
  };

  onOneBar(rig, buys(2), {50000, 50000, 40000, 40000});

  EXPECT_EQ(rig.books.back().substr(rig.books.back().find("close")),
            "close sell 0.1@41993.61 | 15.117454 | flat");
  EXPECT_EQ(rig.stats.liquidations, 3u);
}

TEST(BacktestRunAccount, EveryPriceOfABarHasTurnsOfItsOwn)
{
  // After every closing the strategy buys nine tenths of what it held, so the
  // next closing is a little lower. All 41 belong to one bar.
  Rig rig;
  rig.stack.fees() = FeeSchedule{};
  rig.stack.fees().addTier(0.0, 0.0, 0.0);
  rig.stack.executor().setRateLimitPolicy(RateLimitPolicy{});
  int64_t thousandths = 2000;
  size_t closings = 0;
  rig.onFill = [&](Bot& b, const std::string& order)
  {
    if (order == "close" && ++closings < 41)
    {
      thousandths = thousandths * 9 / 10;
      b.buy(static_cast<double>(thousandths) / 1000);
    }
  };

  onOneBar(rig, buys(2), {50000, 50000, 40000, 40000});

  EXPECT_EQ(closings, 41u);
  EXPECT_EQ(rig.books.back().substr(rig.books.back().find("close")), "close sell 0.025@44317.98 | 4.43156 | flat");
}

TEST(BacktestRunAccount, AnIcebergOnTheWayCountsWithWhatTradesOfIt)
{
  struct Case
  {
    const char* label;
    int64_t refreshNs;
    double price;
    double quantity;
    std::string closing;
  };
  // With a delay only the 0.1 it shows trades on the way: 9959.08 + 2.1P -
  // 104600 < 2.1P x 0.005 below 45293.5727. Without one all of it does.
  for (const Case& c : {
           Case{"a delay", kHour, 46000, 20, "2.1@45293.57"},
           Case{"a delay, under water one tick on", kHour, 45258.06, 20, "2.1@45258.05"},
           Case{"no delay", 0, 46000, 1, "3@45577.62"},
       })
  {
    SCOPED_TRACE(c.label);
    Rig rig;
    rig.stack.executor().setIcebergRefreshLatency(c.refreshNs);
    onOneBar(
        rig, [&](Bot& b)
        {
          b.buy(2);
          rig.stack.executor().submitOrder({.id = 7,
                                            .side = Side::BUY,
                                            .price = Price::fromDouble(c.price),
                                            .quantity = Quantity::fromDouble(c.quantity),
                                            .type = OrderType::ICEBERG,
                                            .symbol = A,
                                            .visibleQuantity = Quantity::fromDouble(0.1)}); },
        {50000, 50000, 40000, 40000});

    EXPECT_EQ(rig.fills.back(), "2: close sell " + c.closing);
    EXPECT_EQ(rig.legs(), "flat");
    EXPECT_EQ(rig.stats.liquidations, 1u);
  }
}

TEST(BacktestRunAccount, AnOrderSentFromAFillOnTheWayTradesAtThePriceOfThatFill)
{
  // The large limit sinks the account one tick below the small one.
  Rig rig;
  rig.onFill = [](Bot& b, const std::string& order)
  {
    if (order == "2")
    {
      b.buy(0.1);
    }
  };
  onOneBar(
      rig, [](Bot& b)
      {
        b.buy(2);
        b.limitBuy(46000.01, 0.1);
        b.limitBuy(46000, 20); },
      {50000, 50000, 45900, 48000});

  EXPECT_EQ(rig.fills, (Trail{"2: 1 buy 2@50000", "2: 2 buy 0.1@46000.01", "2: 4 buy 0.1@46000.01",
                              "2: 3 buy 20@46000", "2: close sell 22.2@46000"}));
}

TEST(BacktestRunAccount, AnOpenPastALimitOrderTradesItAtItsOwnPriceFirst)
{
  Rig rig;
  rig.at(1, [](Bot& b)
         {
           b.buy(2);
           b.limitBuy(46000, 1); });

  rig.runBars({bar(0, 1, flat(50000)), bar(1, 2, flat(50000)),
               bar(2, 3, {45000, 46500, 44900, 46000})});

  EXPECT_EQ(rig.fills, (Trail{"2: 1 buy 2@50000", "3: 2 buy 1@46000", "3: close sell 3@45000"}));
  // 9950.8 - 11000 - 54.
  expectNear(rig.stats.coveredLoss, 1103.2);
  expectNear(rig.stats.finalEquity, 0.0);
}

TEST(BacktestRunAccount, AShortWithAStopBehindIsClosedOnTheWayUp)
{
  Rig rig;
  rig.at(1, [](Bot& b)
         {
           b.sell(2);
           b.stopBuy(54900, 2); });

  rig.runBars({bar(0, 1, flat(50000)), bar(1, 2, {50000, 55000, 50000, 52000})});

  EXPECT_EQ(rig.orders, (Trail{"2: FILLED 1", "2: CANCELED 2", "2: FILLED close"}));
  expectNear(rig.stats.finalCapital, 503.294824);
}

TEST(BacktestRunAccount, TheClosingPriceOfABarIsInTicksOfTheSymbol)
{
  Rig wide({.tick = 0.5});
  wide.at(1, buys(2));
  wide.runBars({bar(0, 1, flat(50000)), bar(1, 2, {50000, 50000, 45200, 48000})});
  EXPECT_EQ(wide.fills.back(), "2: close sell 2@45246");
  expectNear(wide.stats.finalCapital, 415.8032);

  Rig up({.tick = 0.5});
  up.at(1, sells(2));
  up.runBars({bar(0, 1, flat(50000)), bar(1, 2, {50000, 55000, 50000, 52000})});
  EXPECT_EQ(up.fills.back(), "2: close buy 2@54706.5");

  Rig unknown({.tick = std::nullopt});
  unknown.at(1, buys(2));
  unknown.runBars({bar(0, 1, flat(50000)), bar(1, 2, {50000, 50000, 45200, 48000})});
  ASSERT_EQ(unknown.result->fills().size(), 2u);
  // 90040 / 1.99 is 45246.231155778...
  EXPECT_NEAR(unknown.result->fills()[1].price.toDouble(), 45246.23115577, 2e-8);
  expectNear(unknown.stats.finalCapital, 416.265327);
}

TEST(BacktestRunAccount, ALowBetweenTwoTicksIsTheLastPriceOfTheWay)
{
  // The first tick under water is 45246 with a tick of 1 and 45240 with a tick
  // of 10. Both are below the low.
  Rig above({.tick = 1.0});
  above.at(1, buys(2));
  above.runBars({bar(0, 1, flat(50000)), bar(1, 2, {50000, 50000, 45246.5, 48000})});
  EXPECT_EQ(above.stats.liquidations, 0u);
  expectNear(above.stats.finalEquity, 5960.0);

  Rig under({.tick = 10.0});
  under.at(1, buys(2));
  under.runBars({bar(0, 1, flat(50000)), bar(1, 2, {50000, 50000, 45246.1, 48000})});
  EXPECT_EQ(under.fills.back(), "2: close sell 2@45246.1");
  expectNear(under.stats.finalCapital, 416.00312);
}

TEST(BacktestRunAccount, FundingOfABarCanTakeTheAccountUnderWater)
{
  // Inside the bar at its open, and at its end at its close.
  for (const double second : {2.5, 3.0})
  {
    SCOPED_TRACE(num(second));
    Rig rig;
    rig.at(1, buys(2));
    rig.funding({{second, 0.003}});

    rig.runBars({bar(0, 1, flat(50000)), bar(1, 2, flat(50000)),
                 bar(2, 3, {45300, 45400, 45250, 45300})});

    EXPECT_EQ(rig.payments(), (Trail{num(second) + ": A 2@45300 x 0.003 = -271.8"}));
    EXPECT_EQ(rig.books.back(), "3: close sell 2@45300 | 251.96 | flat");
    EXPECT_EQ(rig.seen.back(), "3: 251.96 + 0 | flat");
    EXPECT_EQ(rig.stats.liquidations, 1u);
  }
}

// ===== Several symbols on bars =====

TEST(BacktestRunAccount, OneHeldSymbolAmongSeveralIsCheckedInsideItsBar)
{
  for (const Bars& bars :
       eitherOrder({{bar(0, 1, flat(50000), A), bar(0, 1, flat(2500), B)},
                    {bar(1, 2, flat(50000), A), bar(1, 2, flat(2500), B)},
                    {bar(2, 3, {50000, 50000, 45200, 48000}, A), bar(2, 3, flat(2500), B)}}))
  {
    SCOPED_TRACE(labelOf(bars[0].symbol) + " first");
    Rig rig;
    rig.at(1, buys(2, A));
    rig.runBars(bars);
    EXPECT_EQ(rig.fills, (Trail{"2: 1 buy 2@50000", "3: close sell 2@45246.23"}));
  }
}

TEST(BacktestRunAccount, AHedgeWhoseLegsFallTogetherIsNotLiquidatedInsideTheBar)
{
  for (const Bars& bars : eitherOrder({{bar(0, 1, flat(50000), A), bar(0, 1, flat(2500), B)},
                                       {bar(1, 2, flat(50000), A), bar(1, 2, flat(2500), B)},
                                       {bar(2, 3, {50000, 50000, 40000, 49000}, A),
                                        bar(2, 3, {2500, 2500, 2000, 2450}, B)}}))
  {
    SCOPED_TRACE(labelOf(bars[0].symbol) + " first");
    Rig rig;
    rig.at(1, [](Bot& b)
           {
             b.buy(2, A);
             b.sell(40, B); });

    rig.runBars(bars);

    EXPECT_EQ(rig.stats.liquidations, 0u);
    EXPECT_EQ(rig.legs(), "A 2@50000, B -40@2500");
    expectNear(rig.stats.finalEquity, 9920.0);
  }
}

TEST(BacktestRunAccount, SeveralSymbolsAreCheckedAtTheClosesOfTheMoment)
{
  for (const Bars& bars : eitherOrder({{bar(0, 1, flat(50000), A), bar(0, 1, flat(2500), B)},
                                       {bar(1, 2, flat(50000), A), bar(1, 2, flat(2500), B)},
                                       {bar(2, 3, {50000, 50000, 40000, 45000}, A),
                                        bar(2, 3, {2500, 2500, 2000, 2500}, B)}}))
  {
    SCOPED_TRACE(labelOf(bars[0].symbol) + " first");
    Rig rig;
    rig.at(1, [](Bot& b)
           {
             b.buy(2, A);
             b.sell(40, B); });

    rig.runBars(bars);

    ASSERT_EQ(rig.fills.size(), 4u) << joinedLines(rig.fills);
    EXPECT_EQ(rig.fills[2], "3: close sell 2@45000");
    EXPECT_EQ(rig.fills[3], "3: B close buy 40@2500");
    EXPECT_EQ(rig.stats.liquidations, 2u);
    expectNear(rig.stats.coveredLoss, 156.0);
    ASSERT_EQ(rig.seen.size(), 6u);
    EXPECT_EQ(rig.seen[4], "3: 0 + 0 | flat");
    EXPECT_EQ(rig.seen[5], "3: 0 + 0 | flat");
  }
}

TEST(BacktestRunAccount, ALimitOrderOfAnotherSymbolIsNotOnTheWay)
{
  // 20 of B at 46000 would sink the account, and A passes that price.
  Rig rig;
  rig.at(1, [](Bot& b)
         {
           b.buy(2, A);
           b.limitBuy(46000, 20, B); });

  rig.runBars({bar(0, 1, flat(50000), A), bar(0, 1, flat(47000), B), bar(1, 2, flat(50000), A),
               bar(1, 2, flat(47000), B), bar(2, 3, {50000, 50000, 44000, 44000}, A),
               bar(2, 3, flat(47000), B)});

  EXPECT_EQ(rig.orders, (Trail{"2: FILLED 1", "3: CANCELED 2", "3: FILLED close"}));
  EXPECT_EQ(rig.fills.back(), "3: close sell 2@45246.23");
}

TEST(BacktestRunAccount, OrdersInASymbolThatIsNotHeldTradeAsWithoutAnAccountWhileAnotherIsHeld)
{
  // 3 of A at 46000 are under water below 42898, but B is held as well. The
  // stop trades at the end of the way.
  for (const Attach attach : {Attach::Tracked, Attach::Untracked})
  {
    SCOPED_TRACE(attach == Attach::Tracked);
    Rig rig({.attach = attach});
    rig.at(1, buys(60, B));
    rig.at(2, [](Bot& b)
           {
             b.limitBuy(46000, 3);
             b.stopSell(48000, 0.1); });

    rig.runBars({bar(0, 1, flat(1000), B), bar(0, 1, flat(50000), A), bar(1, 2, flat(1000), B),
                 bar(1, 2, flat(50000), A), bar(2, 3, {50000, 50000, 42500, 47000}, A),
                 bar(2, 3, flat(1000), B)});

    EXPECT_EQ(rig.fills, (Trail{"2: B 1 buy 60@1000", "3: 2 buy 3@46000", "3: 3 sell 0.1@42500"}));
    EXPECT_EQ(rig.stats.liquidations, 0u);
  }
}

// ===== Runs start clean =====

namespace
{

// Everything a run reports, as text.
std::string reportOf(Rig& rig)
{
  std::ostringstream out;
  out << joinedLines(rig.books) << joinedLines(rig.orders) << joinedLines(rig.seen)
      << joinedLines(rig.payments());
  const BacktestStats& s = rig.stats;
  for (const double value : {s.initialCapital, s.finalCapital, s.finalEquity, s.totalPnl,
                             s.totalFees, s.totalFunding, s.coveredLoss, s.netPnl, s.returnPct,
                             s.maxDrawdown, static_cast<double>(s.liquidations),
                             rig.stack.liquidation().insuranceFundBalance()})
  {
    out << num(value) << ' ';
  }
  return out.str();
}

}  // namespace

TEST(BacktestRunAccount, ASecondRunIsTheSame)
{
  Rig rig;
  rig.stack.liquidation().setInsuranceFundCapital(20000.0);
  rig.funding({{1.5, 0.001}});
  rig.at(1, buys(2));
  const Tape tape = trades({50000, 40000, 40000});

  rig.run(tape);
  const std::string first = reportOf(rig);
  EXPECT_EQ(rig.payments(), (Trail{"1.5: A 2@50000 x 0.001 = -100"}));
  expectNear(rig.stats.coveredLoss, 10172.0);
  expectNear(rig.stack.liquidation().insuranceFundBalance(), 9828.0);

  for (int again = 0; again < 2; ++again)
  {
    rig.run(tape);
    EXPECT_EQ(reportOf(rig), first);
  }
}

TEST(BacktestRunAccount, ARunThatEndsWithAPositionCanBeRepeated)
{
  Rig rig;
  rig.stack.funding() = FundingSchedule::constant(kSec, 0.001);
  rig.at(1, buys(2));
  const Tape tape = trades({50000, 50100, 50200});

  rig.run(tape);
  const std::string first = reportOf(rig);
  EXPECT_EQ(rig.payments(), (Trail{"2: A 2@50000 x 0.001 = -100",
                                   "3: A 2@50100 x 0.001 = -100.2"}));
  EXPECT_EQ(rig.legs(), "A 2@50000");

  rig.run(tape);
  EXPECT_EQ(reportOf(rig), first);

  const Bars bars = threeBars();
  rig.runBars(bars);
  const std::string firstOnBars = reportOf(rig);
  rig.runBars(bars);
  EXPECT_EQ(reportOf(rig), firstOnBars);
}

TEST(BacktestRunAccount, WhatTheCallerChangedBetweenTwoRunsIsTheNewStart)
{
  Rig rig;
  rig.at(1, buys(2));
  const Tape tape = trades({50000, 40000});
  rig.run(tape);
  expectNear(rig.stats.coveredLoss, 10072.0);

  rig.account().setEquity(20000.0);
  rig.stack.liquidation().setInsuranceFundCapital(1500.0);
  for (int again = 0; again < 2; ++again)
  {
    rig.run(tape);
    expectNear(rig.stats.initialCapital, 20000.0);
    // 20000 - 72 - 20000 = -72, from the fund.
    expectNear(rig.stats.coveredLoss, 72.0);
    expectNear(rig.stack.liquidation().insuranceFundBalance(), 1428.0);
  }
}

TEST(BacktestRunAccount, AnotherRunnerOnTheStackStartsFromWhereTheFirstDid)
{
  // Everything is lost, a part is left, and the position is still open.
  for (const auto& [prices, left] :
       {std::pair{std::vector<double>{50000, 40000, 40000}, "flat"},
        std::pair{std::vector<double>{50000, 45200, 45200}, "flat"},
        std::pair{std::vector<double>{50000, 50100, 50200}, "A 2@50000"}})
  {
    SCOPED_TRACE(num(prices.back()));
    VenueStack stack = VenueStack::binance_um_futures(7, 10000.0);
    stack.liquidation().setInsuranceFundCapital(20000.0);
    stack.funding() = FundingSchedule::tape({{ns(1.5), 0.001}});
    const auto runOnce = [&, &path = prices](Rig& rig)
    {
      rig.at(1, buys(2));
      rig.run(trades(path));
      return reportOf(rig);
    };

    std::string first;
    {
      Rig gone(stack, {});
      first = runOnce(gone);
      EXPECT_EQ(gone.payments(), (Trail{"1.5: A 2@50000 x 0.001 = -100"}));
      EXPECT_EQ(gone.legs(), left);
    }
    Rig second(stack, {});
    Rig third(stack, {});
    EXPECT_EQ(runOnce(second), first);
    EXPECT_EQ(runOnce(third), first);
    second.run(trades(prices));
    EXPECT_EQ(reportOf(second), first);
  }
}

TEST(BacktestRunAccount, TheSameNumberWrittenAfterARunIsTheNewStart)
{
  VenueStack stack = VenueStack::binance_um_futures(7, 10000.0);
  Rig first(stack, {});
  first.at(1, buys(2));
  first.run(trades({50000, 45200}));
  expectNear(first.stats.finalEquity, 323.84);

  stack.account().setEquity(stack.account().equity());

  Rig second(stack, {});
  second.at(1, buys(0.01));
  for (int again = 0; again < 2; ++again)
  {
    second.run(trades({50000, 50100}));
    expectNear(second.stats.initialCapital, 323.84);
    EXPECT_EQ(second.seen, (Trail{"1: 323.84 + 0 | flat", "2: 323.64 + 1 | A 0.01@50000"}));
  }
}

TEST(BacktestRunAccount, WhatTheCallerDidNotWriteGoesBackToWhatItWas)
{
  Rig rig;
  LiquidationEngine& liquidation = rig.stack.liquidation();
  liquidation.setInsuranceFundCapital(20000.0);
  rig.at(1, buys(2));
  // 9960 - 12000 - 35.2 = -2075.2, from the fund.
  const Tape tape = trades({50000, 44000});
  rig.run(tape);
  expectNear(liquidation.insuranceFundBalance(), 17924.8);

  // The balance goes back, the fund goes on.
  liquidation.setInsuranceFundCapital(liquidation.insuranceFundBalance());
  for (int again = 0; again < 2; ++again)
  {
    rig.run(tape);
    expectNear(rig.stats.initialCapital, 10000.0);
    expectNear(rig.stats.coveredLoss, 2075.2);
    expectNear(liquidation.insuranceFundBalance(), 15849.6);
  }

  // The fund goes back to the 17924.8 written last.
  rig.account().setEquity(11000.0);
  for (int again = 0; again < 2; ++again)
  {
    rig.run(tape);
    expectNear(rig.stats.initialCapital, 11000.0);
    expectNear(rig.stats.coveredLoss, 1075.2);
    expectNear(liquidation.insuranceFundBalance(), 16849.6);
  }
}

TEST(BacktestRunAccount, APositionThatARunLeftIsClearedWhateverTheCallerWrote)
{
  const std::vector<std::pair<std::string, std::function<void(VenueStack&)>>> writes{
      {"10000", [](VenueStack&) {}},
      {"5000", [](VenueStack& stack)
       { stack.account().setEquity(5000.0); }},
      {"10000", [](VenueStack& stack)
       { stack.liquidation().setInsuranceFundCapital(500.0); }},
      {"5000", [](VenueStack& stack)
       {
         stack.liquidation().setInsuranceFundCapital(500.0);
         stack.account().setEquity(5000.0); }},
  };
  for (const auto& [balance, write] : writes)
  {
    SCOPED_TRACE(balance);
    VenueStack stack = VenueStack::binance_um_futures(7, 10000.0);
    Rig first(stack, {});
    first.at(1, buys(2));
    first.run(trades({50000, 50100}));
    EXPECT_EQ(first.legs(), "A 2@50000");

    write(stack);
    const double fund = stack.liquidation().insuranceFundBalance();

    Rig second(stack, {});
    second.run(trades({50000, 50100}));
    const std::string flatStart = ": " + balance + " + 0 | flat";
    EXPECT_EQ(second.seen, (Trail{"1" + flatStart, "2" + flatStart}));
    expectNear(stack.liquidation().insuranceFundBalance(), fund);
  }

  // One that the caller opened next to it is refused.
  Rig used;
  used.at(1, buys(2));
  used.run(trades({50000, 50100}));
  used.account().openPosition(B, 1.0, 1000.0);
  EXPECT_TRUE(refuses<std::invalid_argument>([&]
                                             { used.run(trades({50000, 50100})); }, ""));
}

TEST(BacktestRunAccount, WhatTheCallerDoesWithThePositionAfterARunIsTheNewStart)
{
  const std::vector<std::pair<double, std::function<void(Account&)>>> writes{
      {10160.0, [](Account& a)
       { a.closePosition(A); }},  // 9960 and 200 of the 2 held at 50100
      {7000.0, [](Account& a)
       { a.reset(7000.0); }},
  };
  for (const auto& [balance, write] : writes)
  {
    SCOPED_TRACE(num(balance));
    VenueStack stack = VenueStack::binance_um_futures(7, 10000.0);
    Rig first(stack, {});
    first.at(1, buys(2));
    first.run(trades({50000, 50100}));
    EXPECT_EQ(first.legs(), "A 2@50000");

    write(stack.account());

    Rig second(stack, {});
    second.at(1, buys(1));
    for (int again = 0; again < 2; ++again)
    {
      second.run(trades({50000, 50100}));
      expectNear(second.stats.initialCapital, balance);
      expectNear(second.stats.finalEquity, balance + 80.0);
      EXPECT_EQ(second.legs(), "A 1@50000");
    }
  }
}

TEST(BacktestRunAccount, TheVolumeTheCallerRecordedIsKeptAndTheRunAddsNone)
{
  Rig rig;
  rig.account().recordFill(ns(-86400), 2'450'000.0);
  rig.at(1, buys(2));
  rig.at(2, sells(2));

  for (int again = 0; again < 2; ++again)
  {
    rig.run(trades({50000, 50000}));

    // The first fill takes the volume past 2.5 million, where a taker pays 3.5.
    EXPECT_EQ(rig.books, (Trail{"1: 1 buy 2@50000 | 9960 | A 2@50000",
                                "2: 2 sell 2@50000 | 9925 | flat"}));
    expectNear(rig.account().rollingNotional30d().toDouble(), 2'450'000.0);
  }
}

TEST(BacktestRunAccount, AnAccountThatHoldsAPositionIsRefused)
{
  Rig rig;
  rig.account().openPosition(A, 1.0, 50000.0);
  EXPECT_TRUE(refuses<std::invalid_argument>([&]
                                             { rig.run(trades({50000, 50000})); }, ""));
  EXPECT_EQ(rig.seen, Trail{});
  EXPECT_EQ(rig.legs(), "A 1@50000");

  // Opened by the caller after a run that left nothing.
  Rig used;
  used.at(1, buys(2));
  used.run(trades({50000, 45200}));
  used.account().openPosition(B, 1.0, 1000.0);
  EXPECT_TRUE(refuses<std::invalid_argument>([&]
                                             { used.run(trades({50000, 45200})); }, ""));
}

TEST(BacktestRunAccount, AnUntrackedRunnerIsNotLiquidatedAfterATrackedRunOnTheStack)
{
  VenueStack stack = VenueStack::binance_um_futures(7, 10000.0);
  Rig tracked(stack, {});
  tracked.at(1, buys(1));
  tracked.runBars({bar(0, 1, flat(50000)), bar(1, 2, flat(50000))});
  EXPECT_EQ(tracked.legs(), "A 1@50000");

  Rig untracked(stack, {.attach = Attach::Untracked});
  untracked.at(1, buys(2));
  untracked.runBars({bar(0, 1, flat(50000)), bar(1, 2, flat(50000)),
                     bar(2, 3, {50000, 50000, 30000, 30000}), bar(3, 4, flat(30000))});

  EXPECT_EQ(untracked.fills, (Trail{"2: 1 buy 2@50000"}));
  EXPECT_EQ(untracked.stats.liquidations, 0u);
  // 250000 - 40 - 40000.
  expectNear(untracked.stats.finalEquity, 209960.0);
}

TEST(BacktestRunAccount, TheEngineUsedByHandAfterARunWorksAsIfThereHadBeenNone)
{
  const auto closeByHand = [](VenueStack& stack)
  {
    LiquidationEngine& engine = stack.liquidation();
    const uint64_t before = engine.liquidationsCount();
    engine.onMark(A, 40000.0);
    EXPECT_EQ(engine.liquidationsCount() - before, 1u);
    EXPECT_EQ(stack.account().positionCount(), 0u);
    return std::pair(num(stack.account().equity().toDouble()), num(engine.insuranceFundBalance()));
  };

  VenueStack byHand = VenueStack::binance_um_futures(7, 9960.0);
  byHand.liquidation().setInsuranceFundCapital(5000.0);
  byHand.executor().onTrade(A, Price::fromDouble(50000.0), Quantity::fromDouble(10.0), true);
  byHand.account().openPosition(A, 2.0, 50000.0);

  Rig rig;
  rig.stack.liquidation().setInsuranceFundCapital(5000.0);
  rig.at(1, buys(2));
  rig.run(trades({50000, 50000}));

  EXPECT_EQ(closeByHand(rig.stack), closeByHand(byHand));
  EXPECT_EQ(rig.runner.result().fills().size(), 1u);
}

TEST(BacktestRunAccount, TheEngineGetsItsOwnExecutorBackAfterARun)
{
  SimulatedClock clock;
  SimulatedExecutor own(clock);
  for (SimulatedExecutor* before : {static_cast<SimulatedExecutor*>(nullptr), &own})
  {
    SCOPED_TRACE(before != nullptr);
    Rig rig;
    rig.stack.liquidation().setExecutor(before);
    rig.at(1, buys(2));

    rig.run(trades({50000, 45200}));

    EXPECT_EQ(rig.stats.liquidations, 1u);
    EXPECT_EQ(rig.stack.liquidation().executor(), before);
  }
}

TEST(BacktestRunAccount, AFundWrittenDuringARunIsKeptWhenTheRunEnds)
{
  for (const bool ends : {true, false})
  {
    SCOPED_TRACE(ends);
    Rig rig;
    LiquidationEngine& liquidation = rig.stack.liquidation();
    liquidation.setInsuranceFundCapital(5000.0);
    bool first = true;
    rig.at(1, [&](Bot&)
           {
             if (first)
             {
               liquidation.setInsuranceFundCapital(777.0);
             } });
    rig.at(2, [&](Bot&)
           {
             if (first && !ends)
             {
               throw std::range_error("the strategy stops");
             } });
    const Tape tape = trades({50000, 50000});
    if (ends)
    {
      rig.run(tape);
    }
    else
    {
      EXPECT_TRUE(refuses<std::range_error>([&]
                                            { rig.run(tape); }, "stops"));
    }

    first = false;
    for (int again = 0; again < 2; ++again)
    {
      rig.run(tape);
      expectNear(liquidation.insuranceFundBalance(), ends ? 777.0 : 5000.0);
    }
  }
}

TEST(BacktestRunAccount, ClosingASymbolThatIsNotHeldIsNoWrite)
{
  Rig rig;
  rig.at(1, buys(1));
  rig.at(2, [&](Bot&)
         { rig.account().closePosition(B); });
  const Tape tape = trades({50000, 50100, 50100});
  rig.run(tape);

  rig.account().closePosition(B);

  rig.run(tape);
  expectNear(rig.stats.initialCapital, 10000.0);
  expectNear(rig.stats.finalEquity, 10080.0);
}

TEST(BacktestRunAccount, ARunKnowsNoMarkOfTheRunBefore)
{
  Rig rig;
  rig.at(1, buys(1));
  rig.run(trades({50000, 51000}));
  expectNear(rig.account().markFor(A).toDouble(), 51000.0);

  double atStart = -1.0;
  rig.bot.onStart = [&]
  { atStart = rig.account().markFor(A).toDouble(); };
  rig.run(trades({50000, 51000}));
  EXPECT_EQ(atStart, 0.0);
}

TEST(BacktestRunAccount, AnExtractedResultTakesTheFillsAlong)
{
  Rig rig;
  rig.at(1, buys(2));
  rig.run(trades({50000, 45200}));
  EXPECT_EQ(rig.stack.executor().fills().size(), 2u);

  const BacktestResult extracted = rig.runner.extractResult();

  EXPECT_EQ(extracted.fills().size(), 2u);
  EXPECT_EQ(rig.stack.executor().fills().size(), 0u);
}

// ===== Refusals =====

TEST(BacktestRunAccount, AnIsolatedAccountIsRefused)
{
  Rig rig;
  rig.account().setMarginMode(MarginMode::Isolated);
  EXPECT_TRUE(refuses<std::invalid_argument>([&]
                                             { rig.run(trades({50000, 50000})); }, "trackAccount"));
  EXPECT_TRUE(refuses<std::invalid_argument>([&]
                                             { rig.runBars(threeBars()); }, "trackAccount"));
  EXPECT_EQ(rig.seen, Trail{});
  expectNear(rig.account().equity().toDouble(), 10000.0);
}

namespace
{

using Hand = std::function<void(Account&)>;

const std::vector<std::pair<const char*, Hand>>& hands()
{
  static const std::vector<std::pair<const char*, Hand>> all{
      {"addEquity", [](Account& a)
       { a.addEquity(-40.0); }},
      {"setEquity", [](Account& a)
       { a.setEquity(5000.0); }},
      {"openPosition of another symbol", [](Account& a)
       { a.openPosition(B, 1.0, 1000.0); }},
      {"openPosition once more", [](Account& a)
       { a.openPosition(A, 2.0, 50000.0); }},
      {"closePosition", [](Account& a)
       { a.closePosition(A); }},
  };
  return all;
}

}  // namespace

TEST(BacktestRunAccount, AnAccountChangedByHandStopsTheRunAtTheNextRecord)
{
  for (const auto& [name, change] : hands())
  {
    SCOPED_TRACE(name);
    Rig onTrades;
    onTrades.at(1, buys(2));
    onTrades.at(2, [&](Bot&)
                { change(onTrades.account()); });
    EXPECT_TRUE(refuses<std::runtime_error>(
        [&]
        { onTrades.run(trades({50000, 50000, 50000, 50000})); }, "trackAccount"));
    EXPECT_EQ(onTrades.seen.size(), 2u);

    Rig onBars;
    onBars.at(1, buys(2));
    onBars.at(2, [&](Bot&)
              { change(onBars.account()); });
    EXPECT_TRUE(refuses<std::runtime_error>(
        [&]
        { onBars.runBars({bar(0, 1, flat(50000)), bar(1, 2, flat(50000)), bar(2, 3, flat(50000)),
                          bar(3, 4, flat(50000))}); }, "trackAccount"));
    EXPECT_EQ(onBars.seen.size(), 2u);
  }
}

TEST(BacktestRunAccount, AStrategyThatBooksItsOwnFillsIsRefused)
{
  Rig rig;
  rig.at(1, buys(2));
  rig.onFill = [&](Bot&, const std::string&)
  {
    rig.account().closePosition(A);
    rig.account().openPosition(A, 2.0, 50000.0);
    rig.account().addEquity(-40.0);
  };
  EXPECT_TRUE(refuses<std::runtime_error>(
      [&]
      { rig.run(trades({50000, 50000, 50000})); }, "trackAccount"));
  EXPECT_EQ(rig.seen.size(), 1u);
}

TEST(BacktestRunAccount, ABalanceWrittenInAFillStopsTheRunAtThatRecord)
{
  // The limit trades inside the second record. With 100 left the account would
  // be liquidated there.
  Rig rig;
  rig.at(1, [](Bot& b)
         { b.limitBuy(49000, 2); });
  rig.onFill = [&](Bot&, const std::string&)
  { rig.account().setEquity(100.0); };
  EXPECT_TRUE(refuses<std::runtime_error>(
      [&]
      { rig.run(trades({50000, 45200, 45200})); }, "trackAccount"));
  EXPECT_EQ(rig.fills, (Trail{"2: 1 buy 2@49000"}));
  EXPECT_EQ(rig.seen.size(), 1u);
}

TEST(BacktestRunAccount, DeleveragingAPositionOfTheRunIsRefused)
{
  // Also when there is no record after it.
  for (const std::vector<double>& prices :
       {std::vector<double>{50000, 45000, 45000, 45000}, std::vector<double>{50000, 45000}})
  {
    SCOPED_TRACE(prices.size());
    Rig rig;
    rig.stack.liquidation().setInsuranceFundCapital(0.0);
    rig.stack.liquidation().openPosition(held(99, A, 10.0, 50000.0, 100.0));
    rig.at(1, sells(0.1));
    EXPECT_TRUE(refuses<std::runtime_error>([&]
                                            { rig.run(trades(prices)); }, "auto-deleveraging"));
  }
}

TEST(BacktestRunAccount, AnAccountChangedByHandAtTheEndIsRefusedByEveryRun)
{
  const Tape tape = trades({50000, 50000, 50000, 50000});
  const TapeFolder folder(tape);
  TapeReader reader(tape);
  const Bars bars{bar(0, 1, flat(50000)), bar(1, 2, flat(50000)), bar(2, 3, flat(50000)),
                  bar(3, 4, flat(50000))};
  const std::vector<std::pair<const char*, std::function<void(BacktestRunner&)>>> ways{
      {"run", [&](BacktestRunner& r)
       { r.run(reader); }},
      {"start", [&](BacktestRunner& r)
       {
         r.setPauseCallback([&r](const BacktestState&)
                            { r.resume(); });
         r.start(reader); }},
      {"runBars", [&](BacktestRunner& r)
       { r.runBars(bars); }},
      {"runTapeBars", [&](BacktestRunner& r)
       { r.runTapeBars(folder.path, std::chrono::seconds(1)); }},
      {"runTapeBarsOnTicks", [&](BacktestRunner& r)
       { r.runTapeBarsOnTicks(folder.path, std::chrono::seconds(1)); }},
  };
  for (const auto& [name, how] : ways)
  {
    SCOPED_TRACE(name);
    Rig inStop;
    inStop.at(2, buys(1));
    inStop.bot.onStop = [&]
    { inStop.account().setEquity(5000.0); };
    EXPECT_TRUE(refuses<std::runtime_error>([&]
                                            { how(inStop.runner); }, "trackAccount"));
    EXPECT_EQ(inStop.fills.size(), 1u);
  }

  Rig atTheLastTrade;
  atTheLastTrade.at(4, [&](Bot&)
                    { atTheLastTrade.account().setEquity(5000.0); });
  EXPECT_TRUE(refuses<std::runtime_error>([&]
                                          { atTheLastTrade.run(tape); }, "trackAccount"));
  Rig atTheLastBar;
  atTheLastBar.at(4, [&](Bot&)
                  { atTheLastBar.account().setEquity(5000.0); });
  EXPECT_TRUE(refuses<std::runtime_error>([&]
                                          { atTheLastBar.runBars(bars); }, "trackAccount"));
}

// ===== After a run that ended in an exception =====

namespace
{

// A run that pays for a settlement, is liquidated and leaves a debt to the
// fund, with an order that rests and one that waits for the next open.
void planALossWithADebt(Rig& rig)
{
  rig.at(1, [](Bot& b)
         {
           b.buy(2);
           b.limitBuy(30000, 1); });
  rig.at(2, buys(0.5));
}

VenueStack withAFundAndFunding()
{
  VenueStack stack = VenueStack::binance_um_futures(7, 10000.0);
  stack.liquidation().setInsuranceFundCapital(20000.0);
  stack.funding() = FundingSchedule::tape({{ns(1.5), 0.001}, {ns(2.5), 0.002}, {ns(3.5), 0.001}});
  return stack;
}

void runALossWithADebt(Rig& rig, bool onBars)
{
  const std::vector<double> prices{50000, 50100, 40000, 40100};
  if (!onBars)
  {
    rig.run(trades(prices));
    return;
  }
  Bars bars;
  for (const double price : prices)
  {
    const auto from = static_cast<double>(bars.size());
    bars.push_back(bar(from, from + 1, flat(price)));
  }
  rig.runBars(bars);
}

std::string reportOnANewStack(bool onBars)
{
  VenueStack stack = withAFundAndFunding();
  Rig rig(stack, {});
  planALossWithADebt(rig);
  runALossWithADebt(rig, onBars);
  EXPECT_EQ(rig.stats.liquidations, 1u);
  EXPECT_GT(rig.stats.coveredLoss, 10000.0);
  EXPECT_LT(rig.stats.totalFunding, 0.0);
  return reportOf(rig);
}

}  // namespace

TEST(BacktestRunAccount, ARunThatTheStrategyEndedLeavesNothingToTheNextOne)
{
  // With a position and a payment made, with its orders canceled, at the
  // closing fill, and with the debt paid by the fund.
  for (const bool onBars : {false, true})
  {
    const std::string clean = reportOnANewStack(onBars);
    for (const std::string where : {"second 2", "a cancel", "the closing", "second 3"})
    {
      SCOPED_TRACE(where + (onBars ? " on bars" : " on trades"));
      VenueStack stack = withAFundAndFunding();
      Rig rig(stack, {});
      planALossWithADebt(rig);
      bool stops = true;
      const auto at = [&](const std::string& place)
      {
        if (stops && place == where)
        {
          throw std::range_error("the strategy stops");
        }
      };
      rig.at(2, [&](Bot&)
             { at("second 2"); });
      rig.at(3, [&](Bot&)
             { at("second 3"); });
      rig.onFill = [&](Bot&, const std::string& order)
      { at(order == "close" ? "the closing" : ""); };
      rig.bot.onUpdate = [&](const OrderEvent& ev)
      { at(ev.status == OrderEventStatus::CANCELED ? "a cancel" : ""); };
      const auto fail = [&]
      { runALossWithADebt(rig, onBars); };

      EXPECT_TRUE(refuses<std::range_error>(fail, "stops"));
      stops = false;
      runALossWithADebt(rig, onBars);
      EXPECT_EQ(reportOf(rig), clean);

      stops = true;
      EXPECT_TRUE(refuses<std::range_error>(fail, "stops"));
      Rig another(stack, {});
      planALossWithADebt(another);
      runALossWithADebt(another, onBars);
      EXPECT_EQ(reportOf(another), clean);
    }
  }
}

// Resets the executor the first time the strategy hears of the cancel before
// the closing, or of the closing itself, and sends the emptied one an order.
void resetsAt(Rig& rig, OrderEventStatus where)
{
  const auto startAgain = [&rig, isReset = std::make_shared<bool>(false)]
  {
    if (!std::exchange(*isReset, true))
    {
      rig.orders.push_back("reset");
      rig.stack.executor().reset();
      rig.bot.limitBuy(20000, 0.1);
    }
  };
  rig.bot.onUpdate = [=](const OrderEvent& ev)
  {
    if (ev.status == where)
    {
      startAgain();
    }
  };
  rig.onFill = [=](Bot&, const std::string& order)
  {
    if (where == OrderEventStatus::FILLED && order == "close")
    {
      startAgain();
    }
  };
}

TEST(BacktestRunAccount, AResetInACallbackEndsTheClosing)
{
  // The other position keeps the account under water after the first closing.
  const auto ordersWhenReset = [](OrderEventStatus where)
  {
    Rig rig;
    rig.at(1, [](Bot& b)
           {
             b.buy(1, A);
             b.buy(10, B);
             b.limitBuy(30000, 0.1, A); });
    resetsAt(rig, where);
    const Tape tape{trade(0.5, 1000, B), trade(1, 50000), trade(2, 39000), trade(3, 39000)};
    TapeReader reader(tape);
    rig.runner.run(reader);
    // The next record closes the account anew.
    std::erase_if(rig.orders, [](const std::string& line)
                  { return line.starts_with("3:"); });
    return rig.orders;
  };

  EXPECT_EQ(ordersWhenReset(OrderEventStatus::CANCELED),
            (Trail{"1: FILLED 1", "1: FILLED 2", "2: CANCELED 3", "reset"}));
  EXPECT_EQ(ordersWhenReset(OrderEventStatus::FILLED),
            (Trail{"1: FILLED 1", "1: FILLED 2", "2: CANCELED 3", "2: FILLED close", "reset"}));
}

TEST(BacktestRunAccount, AResetInACallbackEndsTheWalkOfTheBar)
{
  Rig rig;
  rig.at(1, buys(2));
  resetsAt(rig, OrderEventStatus::FILLED);

  // The bar goes on below the order that the strategy sent after the reset.
  rig.runner.runBars({bar(0, 1, flat(50000)), bar(1, 2, {50000, 50000, 19000, 44000})});

  EXPECT_EQ(rig.orders, (Trail{"2: FILLED 1", "2: FILLED close", "reset"}));
  EXPECT_EQ(rig.legs(), "flat");
}

TEST(BacktestRunAccount, AResetWhenTheEngineIsUsedByHandStaysInside)
{
  Tape tape = withoutBidsUntil4();
  tape.resize(3);
  Rig rig;
  rig.at(1, buys(2));
  rig.funding({{1.5, kRateThatSinks}});
  rig.run(tape);
  resetsAt(rig, OrderEventStatus::CANCELED);

  EXPECT_NO_THROW(rig.stack.liquidation().onMark(A, 50000.0));

  EXPECT_EQ(rig.orders, (Trail{"1: FILLED 1", "3: CANCELED close", "reset"}));
}

TEST(BacktestRunAccount, ARefusedRunLeavesNothingToTheNextOne)
{
  for (const bool onBars : {false, true})
  {
    const std::string clean = reportOnANewStack(onBars);
    for (const auto& [name, change] : hands())
    {
      SCOPED_TRACE(name + std::string(onBars ? " on bars" : " on trades"));
      VenueStack stack = withAFundAndFunding();
      Rig rig(stack, {});
      planALossWithADebt(rig);
      bool changes = true;
      rig.at(2, [&, &hand = change](Bot&)
             {
               if (changes)
               {
                 hand(stack.account());
               } });
      const auto fail = [&]
      { runALossWithADebt(rig, onBars); };

      EXPECT_TRUE(refuses<std::runtime_error>(fail, "trackAccount"));
      changes = false;
      runALossWithADebt(rig, onBars);
      EXPECT_EQ(reportOf(rig), clean);

      changes = true;
      EXPECT_TRUE(refuses<std::runtime_error>(fail, "trackAccount"));
      Rig another(stack, {});
      planALossWithADebt(another);
      runALossWithADebt(another, onBars);
      EXPECT_EQ(reportOf(another), clean);
    }
  }
}

TEST(BacktestRunAccount, AStrategyThatStopsAnyRunLeavesTheEngineToTheCaller)
{
  const Tape tape = trades({50000, 50000, 50000, 50000, 50000});
  const TapeFolder folder(tape);
  TapeReader reader(tape);
  const std::vector<std::pair<const char*, std::function<BacktestResult(BacktestRunner&)>>> ways{
      {"run", [&](BacktestRunner& r)
       { return r.run(reader); }},
      {"start", [&](BacktestRunner& r)
       {
         r.setPauseCallback([&r](const BacktestState&)
                            { r.resume(); });
         r.start(reader);
         return r.result(); }},
      {"runTapeBars", [&](BacktestRunner& r)
       { return r.runTapeBars(folder.path, std::chrono::seconds(1)); }},
      {"runTapeBarsOnTicks", [&](BacktestRunner& r)
       { return r.runTapeBarsOnTicks(folder.path, std::chrono::seconds(1)); }},
  };
  for (const auto& [name, how] : ways)
  {
    SCOPED_TRACE(name);
    Rig rig;
    bool stops = true;
    rig.at(2, buys(1));
    rig.at(4, [&](Bot&)
           {
             if (stops)
             {
               throw std::range_error("the strategy stops");
             } });
    EXPECT_TRUE(refuses<std::range_error>([&]
                                          { rig.play(how); }, "stops"));
    EXPECT_EQ(rig.legs(), "A 1@50000");
    expectNear(rig.account().equity().toDouble(), 9980.0);

    // The engine closes the position, and it is not booked into the run.
    EXPECT_EQ(rig.stack.liquidation().onMark(A, 30000.0).liquidationsCount, 1u);
    EXPECT_EQ(rig.legs(), "flat");
    const BacktestResult broken = rig.runner.result();
    EXPECT_EQ(broken.fills().size(), 1u);
    EXPECT_EQ(broken.computeStats().liquidations, 0u);

    stops = false;
    rig.account().setEquity(9000.0);
    rig.play(how);
    expectNear(rig.stats.initialCapital, 9000.0);
    expectNear(rig.stats.finalEquity, 8980.0);
  }
}

// ===== Stacks without a part =====

namespace
{

VenueStack assembled(bool liquidation, bool funding)
{
  VenueStack::AssembleArgs parts;
  parts.clock = std::make_unique<SimulatedClock>();
  parts.executor = std::make_unique<SimulatedExecutor>(*parts.clock);
  parts.account = std::make_unique<Account>(7, 10000.0);
  parts.account->setMarginMode(MarginMode::Cross);
  parts.fees = std::make_unique<FeeSchedule>(FeeSchedule::binance_um_futures());
  parts.venue = std::make_unique<VenueAvailability>();
  parts.executor->setVenueAvailability(parts.venue.get());
  parts.executor->setFeeSchedule(parts.fees.get());
  parts.fees->bindAccount(parts.account.get());
  if (liquidation)
  {
    parts.liquidation =
        std::make_unique<LiquidationEngine>(LiquidationEngine::binance_um_futures());
    parts.liquidation->attachAccount(parts.account.get());
    parts.liquidation->setExecutor(parts.executor.get());
  }
  if (funding)
  {
    parts.funding = std::make_unique<FundingSchedule>(FundingSchedule::tape({{ns(1.5), 0.001}}));
  }
  return VenueStack::assemble(std::move(parts));
}

}  // namespace

TEST(BacktestRunAccount, ADetachedLiquidationEngineIsAttachedForTheRun)
{
  // The executor taken off it before the run and inside it, and the account.
  for (const std::string how : {"no executor", "no executor from second 2 on", "no account"})
  {
    SCOPED_TRACE(how);
    Rig rig;
    LiquidationEngine& engine = rig.stack.liquidation();
    if (how == "no executor")
    {
      engine.setExecutor(nullptr);
    }
    else if (how == "no account")
    {
      engine.detachAccount(rig.account().accountId());
    }
    else
    {
      rig.at(2, [&](Bot&)
             { engine.setExecutor(nullptr); });
    }
    rig.at(1, buys(2));

    rig.run(walk(50, -100));

    EXPECT_EQ(rig.books.back(), "49: close sell 2@45200 | 323.84 | flat");
    EXPECT_EQ(rig.stats.liquidations, 1u);
  }
}

TEST(BacktestRunAccount, AStackWithoutAPartRunsWithoutIt)
{
  const Tape tape = trades({50000, 45200});

  Rig noLiquidation(assembled(false, true), {});
  noLiquidation.at(1, buys(2));
  noLiquidation.run(tape);
  EXPECT_EQ(noLiquidation.payments(), (Trail{"1.5: A 2@50000 x 0.001 = -100"}));
  EXPECT_EQ(noLiquidation.stats.liquidations, 0u);
  expectNear(noLiquidation.stats.finalEquity, 260.0);

  Rig noFunding(assembled(true, false), {});
  noFunding.at(1, buys(2));
  noFunding.run(tape);
  EXPECT_EQ(noFunding.payments(), Trail{});
  EXPECT_EQ(noFunding.stats.liquidations, 1u);
  expectNear(noFunding.stats.finalEquity, 323.84);

  Rig neither(assembled(false, false), {});
  neither.at(1, buys(2));
  neither.run(tape);
  EXPECT_EQ(neither.payments(), Trail{});
  expectNear(neither.stats.finalEquity, 360.0);

  Rig neitherOnBars(assembled(false, false), {});
  neitherOnBars.at(1, buys(2));
  neitherOnBars.runBars({bar(0, 1, flat(50000)), bar(1, 2, {50000, 50000, 40000, 45000})});
  expectNear(neitherOnBars.stats.finalEquity, -40.0);
}

TEST(BacktestRunAccount, NobodyCoversALossWithoutALiquidationEngine)
{
  Rig rig(assembled(false, false), {});
  rig.at(1, buys(2));
  rig.at(2, sells(2));

  rig.run(trades({50000, 44000, 44000}));

  EXPECT_EQ(rig.seen.back(), "3: -2075.2 + 0 | flat");
  EXPECT_EQ(rig.stats.coveredLoss, 0.0);
  EXPECT_EQ(rig.stats.liquidations, 0u);
  expectNear(rig.stats.finalEquity, -2075.2);
}

// ===== Every way to run =====

TEST(BacktestRunAccount, EveryRunOverATapeFollowsTheSameRule)
{
  // 50000 twice, then 100 less every second: 45200 at second 50. The bars of
  // the tape begin with the second 50000.
  Tape tape = trades({50000});
  for (int i = 0; i < 52; ++i)
  {
    tape.push_back(trade(2.0 + i, 50000.0 - 100.0 * i));
  }
  const TapeFolder folder(tape);
  TapeReader reader(tape);
  const auto interactively = [&](void (BacktestRunner::*goOn)())
  {
    return [&reader, goOn](BacktestRunner& r)
    {
      // The run begins paused and is sent on from its own callback.
      r.setPauseCallback([&r, goOn](const BacktestState&)
                         { (r.*goOn)(); });
      r.start(reader);
      return r.result();
    };
  };
  const std::vector<std::pair<const char*, std::function<BacktestResult(BacktestRunner&)>>> ways{
      {"run", [&](BacktestRunner& r)
       { return r.run(reader); }},
      {"runTape", [&](BacktestRunner& r)
       { return r.runTape(folder.path); }},
      {"runTapes", [&](BacktestRunner& r)
       { return r.runTapes({folder.path}); }},
      {"runTapeBarsOnTicks", [&](BacktestRunner& r)
       { return r.runTapeBarsOnTicks(folder.path, std::chrono::seconds(1)); }},
      {"start, resume", interactively(&BacktestRunner::resume)},
      {"start, step", interactively(&BacktestRunner::step)},
  };
  for (const auto& [name, how] : ways)
  {
    SCOPED_TRACE(name);
    Rig rig;
    rig.at(2, buys(2));
    rig.funding({{10.5, 0.001}});  // 49200 since second 10

    rig.play(how);

    EXPECT_EQ(rig.books, (Trail{"2: 1 buy 2@50000 | 9960 | A 2@50000",
                                "50: close sell 2@45200 | 225.44 | flat"}));
    EXPECT_EQ(rig.payments(), (Trail{"10.5: A 2@49200 x 0.001 = -98.4"}));
    EXPECT_EQ(rig.stats.liquidations, 1u);
  }
}

TEST(BacktestRunAccount, EveryRunOverBarsFollowsTheSameRule)
{
  const TapeFolder folder({trade(1, 50000), trade(2, 50000), trade(2.3, 45200), trade(2.6, 48000),
                           trade(3, 48000), trade(4, 48000)});
  const Bars bars{bar(1, 2, flat(50000)), bar(2, 3, {50000, 50000, 45200, 48000}),
                  bar(3, 4, flat(48000))};
  const std::vector<std::pair<const char*, std::function<BacktestResult(BacktestRunner&)>>> ways{
      {"runBars", [&](BacktestRunner& r)
       { return r.runBars(bars); }},
      {"runTapeBars", [&](BacktestRunner& r)
       { return r.runTapeBars(folder.path, std::chrono::seconds(1)); }},
  };
  for (const auto& [name, how] : ways)
  {
    SCOPED_TRACE(name);
    Rig rig;
    rig.at(2, buys(2));
    rig.funding({{2.5, 0.0001}});

    rig.play(how);

    // 9950 + 2(P - 50000) < 2P x 0.005 below 45251.2563.
    EXPECT_EQ(rig.payments(), (Trail{"2.5: A 2@50000 x 0.0001 = -10"}));
    EXPECT_EQ(rig.books, (Trail{"3: 1 buy 2@50000 | 9960 | A 2@50000",
                                "3: close sell 2@45251.25 | 416.299 | flat"}));
  }
}

TEST(BacktestRunAccount, TheEndOfABarMadeFromATapeIsARecord)
{
  // The payment inside the bar that ends at second 4 takes the account under
  // water. No trade comes before second 4.5.
  const TapeFolder folder({trade(1, 50000), trade(2, 50000), trade(2.5, 50000), trade(3.2, 45300),
                           trade(4.5, 46500), trade(5.5, 46500)});
  Rig rig;
  rig.at(2, buys(2));
  rig.funding({{3.5, 0.01}});

  rig.play([&](BacktestRunner& r)
           { return r.runTapeBarsOnTicks(folder.path, std::chrono::seconds(1)); });

  EXPECT_EQ(rig.payments(), (Trail{"3.5: A 2@45300 x 0.01 = -906"}));
  EXPECT_EQ(rig.books.back(), "4: close sell 2@45300 | -382.24 | flat");
  expectNear(rig.stats.coveredLoss, 382.24);
}

// ===== Cost =====

namespace
{

// Opens its positions at the first record after the symbols have a price, and
// takes the time of the records after that.
class QuietBot : public Strategy
{
 public:
  QuietBot(const std::vector<SymbolId>& symbols, const SymbolRegistry& registry, size_t held)
      : Strategy(kBotId, symbols, registry), _symbols(symbols), _held(held)
  {
  }

  std::chrono::steady_clock::duration took{};

 protected:
  void onSymbolTrade(SymbolContext&, const TradeEvent&) override
  {
    const auto now = std::chrono::steady_clock::now();
    if (++_records == _symbols.size())
    {
      for (size_t i = 0; i < _held; ++i)
      {
        emitMarketBuy(_symbols[i], Quantity::fromDouble(0.001));
      }
      _from = std::chrono::steady_clock::now();
    }
    took = now - _from;
  }

 private:
  std::vector<SymbolId> _symbols;
  size_t _held;
  size_t _records{0};
  std::chrono::steady_clock::time_point _from{};
};

// The best of three runs of 20000 trades of one symbol at one price, in
// milliseconds, while `held` symbols of `symbols` are held.
double millisecondsOf(size_t symbols, size_t held, SymbolId traded,
                      const std::vector<std::pair<int64_t, double>>& rates)
{
  constexpr int kRecords = 20000;
  SymbolRegistry registry;
  std::vector<SymbolId> ids;
  Tape tape;
  for (size_t i = 1; i <= symbols; ++i)
  {
    SymbolInfo info;
    info.exchange = "test";
    info.symbol = "S" + std::to_string(i);
    ids.push_back(registry.registerSymbol(info));
    tape.push_back(trade(static_cast<double>(i) / 1000.0, 100.0, ids.back()));
  }
  for (int i = 0; i < kRecords; ++i)
  {
    tape.push_back(trade(10.0 + i / 1000.0, 100.0, traded));
  }

  double best = 1e9;
  for (int again = 0; again < 3; ++again)
  {
    VenueStack stack = VenueStack::binance_um_futures(7, 10000.0);
    stack.funding() = FundingSchedule::tape(rates);
    stack.executor().clearRateLimitPolicy();  // the orders go out at one moment
    QuietBot bot(ids, registry, held);
    BacktestRunner runner;
    runner.setStrategy(&bot);
    runner.setVenueStack(&stack);
    TapeReader reader(tape);

    const BacktestResult result = runner.run(reader);

    // One settlement, of 0.001 at 100 with a rate of 0.001 for each symbol.
    EXPECT_EQ(result.fundingPayments().size(), held);
    expectNear(result.computeStats().totalFunding, -0.0001 * static_cast<double>(held));
    best = std::min(best, std::chrono::duration<double, std::milli>(bot.took).count());
  }
  return best;
}

}  // namespace

TEST(BacktestRunAccount, ALongTapeOfRatesIsNotScannedForEveryRecord)
{
  const std::vector<std::pair<int64_t, double>> one{{ns(15), 0.001}};
  std::vector<std::pair<int64_t, double>> many = one;
  for (int i = 1; i <= 100000; ++i)
  {
    many.emplace_back(ns(-3600.0 * i), 0.001);
    many.emplace_back(ns(100.0 + i), 0.001);
  }
  std::sort(many.begin(), many.end());

  const double few = millisecondsOf(1, 1, A, one);
  EXPECT_LT(millisecondsOf(1, 1, A, many), 5.0 * few + 100.0) << "against " << few;
}

TEST(BacktestRunAccount, ARecordThatMovesNoHeldMarkDoesNotWalkThePositions)
{
  const std::vector<std::pair<int64_t, double>> rates{{ns(15), 0.001}};
  constexpr SymbolId kNotHeld = 401;
  const double few = millisecondsOf(401, 1, kNotHeld, rates);
  EXPECT_LT(millisecondsOf(401, 400, kNotHeld, rates), 5.0 * few + 100.0) << "against " << few;
  // A held symbol that trades at the price it is marked at.
  EXPECT_LT(millisecondsOf(401, 400, A, rates), 5.0 * few + 100.0) << "against " << few;
}

// ===== What stays as it was =====

TEST(BacktestRunAccountControl, WithoutTheAccountTheStackGivesFillsAndFeesAlone)
{
  for (const Attach attach : {Attach::Untracked, Attach::ExecutorOnly})
  {
    SCOPED_TRACE(attach == Attach::Untracked ? "setVenueStack(stack, false)"
                                             : "setSimulatedExecutor");
    Rig rig({.attach = attach, .configCapital = 50000.0});
    rig.funding({{10.5, 0.001}});
    rig.at(1, buys(2));

    rig.run(walk(50, -100));  // ends at 45100

    EXPECT_EQ(rig.fills, (Trail{"1: 1 buy 2@50000"}));
    expectNear(rig.stats.initialCapital, 50000.0);
    expectNear(rig.stats.finalCapital, 49960.0);
    expectNear(rig.stats.unrealizedPnl, -9800.0);
    expectNear(rig.stats.finalEquity, 40160.0);
    EXPECT_EQ(rig.stats.totalFunding, 0.0);
    EXPECT_EQ(rig.stats.coveredLoss, 0.0);
    EXPECT_EQ(rig.stats.liquidations, 0u);
    EXPECT_EQ(rig.payments(), Trail{});
    expectNear(rig.account().equity().toDouble(), 10000.0);
    EXPECT_EQ(rig.legs(), "flat");
    EXPECT_EQ(rig.stack.liquidation().liquidationsCount(), 0u);

    rig.runBars({bar(0, 1, flat(50000)), bar(1, 2, {50000, 50000, 40000, 45000})});
    EXPECT_EQ(rig.fills, (Trail{"2: 1 buy 2@50000"}));
    expectNear(rig.stats.finalEquity, 39960.0);
    EXPECT_EQ(rig.legs(), "flat");
  }
}

TEST(BacktestRunAccountControl, WithoutTheAccountItIsTheStrategysToKeep)
{
  for (const Attach attach : {Attach::Untracked, Attach::ExecutorOnly})
  {
    Rig rig({.attach = attach, .configCapital = 10000.0});
    rig.account().setMarginMode(MarginMode::Isolated);
    rig.account().openPosition(B, 1.0, 1000.0);
    rig.at(1, buys(2));
    rig.onFill = [&](Bot&, const std::string&)
    {
      rig.account().openPosition(A, 2.0, 50000.0);
      rig.account().addEquity(-40.0);
    };

    EXPECT_NO_THROW(rig.run(trades({50000, 50100, 50200})));
    EXPECT_EQ(rig.seen.size(), 3u);
    EXPECT_EQ(rig.legs(), "A 2@50000, B 1@1000");
    expectNear(rig.account().equity().toDouble(), 9960.0);
    expectNear(rig.stats.finalEquity, 10360.0);
  }
}

TEST(BacktestRunAccountControl, ARunWithoutAStackHasNoAccount)
{
  Rig rig({.attach = Attach::ExecutorOnly});
  rig.runner.setSimulatedExecutor(nullptr, nullptr);
  rig.funding({{1.5, 0.001}});
  rig.at(1, buys(2));

  rig.run(trades({50000, 40000}));

  EXPECT_EQ(rig.fills, (Trail{"1: 1 buy 2@50000"}));
  expectNear(rig.stats.initialCapital, 250000.0);
  expectNear(rig.stats.totalFees, 10.0);  // the flat 0.01 %
  expectNear(rig.stats.finalEquity, 229990.0);
  EXPECT_EQ(rig.stats.totalFunding, 0.0);
  EXPECT_EQ(rig.stats.coveredLoss, 0.0);
  EXPECT_EQ(rig.stats.liquidations, 0u);
  EXPECT_EQ(rig.payments(), Trail{});
}

TEST(BacktestRunAccountControl, AStackCanBeTakenOffTheRunner)
{
  const std::vector<std::pair<const char*, std::function<void(Rig&)>>> ways{
      {"setVenueStack(nullptr)", [](Rig& rig)
       { rig.runner.setVenueStack(nullptr); }},
      {"releaseSimulatedExecutor", [](Rig& rig)
       { rig.runner.releaseSimulatedExecutor(); }},
      {"setSimulatedExecutor(nullptr, nullptr)", [](Rig& rig)
       { rig.runner.setSimulatedExecutor(nullptr, nullptr); }},
  };
  for (const auto& [name, takeOff] : ways)
  {
    SCOPED_TRACE(name);
    Rig rig({.attach = Attach::Untracked});
    rig.runner.setVenueStack(&rig.stack);
    EXPECT_EQ(rig.runner.simulatedExecutorOverride(), &rig.stack.executor());
    takeOff(rig);
    EXPECT_EQ(rig.runner.simulatedExecutorOverride(), nullptr);
    rig.at(1, buys(2));

    rig.run(trades({50000, 40000}));

    expectNear(rig.stats.initialCapital, 250000.0);
    expectNear(rig.stats.finalEquity, 229990.0);
    EXPECT_EQ(rig.stack.executor().fills().size(), 0u);
    expectNear(rig.account().equity().toDouble(), 10000.0);
    EXPECT_EQ(rig.legs(), "flat");
  }
}

TEST(BacktestRunAccountControl, TheResultOfARunGoesWithItsStack)
{
  Rig rig;
  rig.at(1, buys(2));
  rig.run(trades({50000, 50100}));
  EXPECT_EQ(rig.runner.result().fills().size(), 1u);

  VenueStack other = VenueStack::binance_um_futures(7, 10000.0);
  rig.runner.setSimulatedExecutor(&other.executor(), &other.clock());

  EXPECT_TRUE(rig.runner.result().fills().empty());
  expectNear(rig.runner.result().computeStats().initialCapital, 250000.0);
}

TEST(BacktestRunAccountControl, TheExecutorOfAStackSetLaterIsNotTracked)
{
  Rig rig({.attach = Attach::Untracked});
  rig.runner.setVenueStack(&rig.stack);
  rig.runner.setSimulatedExecutor(&rig.stack.executor(), &rig.stack.clock());
  rig.at(1, buys(2));

  rig.run(trades({50000, 40000}));

  EXPECT_EQ(rig.fills, (Trail{"1: 1 buy 2@50000"}));
  expectNear(rig.stats.initialCapital, 250000.0);
  expectNear(rig.account().equity().toDouble(), 10000.0);
  EXPECT_EQ(rig.legs(), "flat");
}
