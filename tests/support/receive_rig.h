/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

// A tape written by hand, a strategy that writes down what reached it and when,
// and a BacktestRunner between them, for the tests of strategyTime Receive.

#include "lrvx/backtest/backtest_runner.h"
#include "lrvx/backtest/latency_model.h"
#include "lrvx/engine/symbol_registry.h"
#include "lrvx/execution/order_status_names.h"
#include "lrvx/strategy/strategy.h"

#include <cmath>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace lrvx::test_receive
{

inline constexpr int64_t kMs = 1'000'000;
inline constexpr int64_t kSec = 1'000 * kMs;
inline constexpr int64_t kStart = 1'700'000'000 * kSec;

constexpr int64_t at(int64_t ms) { return kStart + ms * kMs; }

struct Tape : replay::IMultiSegmentReader
{
  std::vector<replay::ReplayEvent> events;
  std::vector<replay::SegmentInfo> none;

  uint64_t forEach(EventCallback callback) override
  {
    uint64_t n = 0;
    for (const auto& event : events)
    {
      if (!callback(event))
      {
        break;
      }
      ++n;
    }
    return n;
  }
  uint64_t forEachFrom(int64_t, EventCallback callback) override { return forEach(callback); }
  const std::vector<replay::SegmentInfo>& segments() const override { return none; }
  uint64_t totalEvents() const override { return events.size(); }

  // A time of receipt of 0 is none.
  Tape& trade(SymbolId symbol, int64_t ns, double price, int64_t recvNs = 0, double qty = 1.0,
              bool isBuy = true)
  {
    auto& ev = events.emplace_back();
    ev.type = replay::EventType::Trade;
    ev.timestamp_ns = ns;
    ev.trade.exchange_ts_ns = ns;
    ev.trade.recv_ts_ns = recvNs;
    ev.trade.price_raw = Price::fromDouble(price).raw();
    ev.trade.qty_raw = Quantity::fromDouble(qty).raw();
    ev.trade.symbol_id = symbol;
    ev.trade.side = isBuy ? 0 : 1;
    return *this;
  }

  Tape& book(SymbolId symbol, int64_t ns, double bid, double ask, int64_t recvNs = 0,
             replay::EventType type = replay::EventType::BookSnapshot, double qty = 5.0)
  {
    auto& ev = events.emplace_back();
    ev.type = type;
    ev.timestamp_ns = ns;
    ev.book_header.exchange_ts_ns = ns;
    ev.book_header.recv_ts_ns = recvNs;
    ev.book_header.symbol_id = symbol;
    ev.book_header.seq = static_cast<int64_t>(events.size());
    ev.bids = {{Price::fromDouble(bid).raw(), Quantity::fromDouble(qty).raw()}};
    ev.asks = {{Price::fromDouble(ask).raw(), Quantity::fromDouble(qty).raw()}};
    return *this;
  }

  Tape& optionQuote(SymbolId symbol, int64_t ns)
  {
    auto& ev = events.emplace_back();
    ev.type = replay::EventType::OptionQuote;
    ev.timestamp_ns = ns;
    ev.option_quote.exchange_ts_ns = ns;
    ev.option_quote.symbol_id = symbol;
    return *this;
  }
};

// Feed delays in the order given, the last one from then on.
struct Delays : LatencyModel
{
  std::deque<int64_t> feed;
  int64_t order{0};
  int64_t fill{0};
  int asked{0};
  int sent{0};

  explicit Delays(std::deque<int64_t> f, int64_t o = 0, int64_t back = 0)
      : feed(std::move(f)), order(o), fill(back)
  {
  }
  int64_t feedDelay() override
  {
    ++asked;
    const int64_t next = feed.front();
    if (feed.size() > 1)
    {
      feed.pop_front();
    }
    return next;
  }
  int64_t orderDelay() override
  {
    ++sent;
    return order;
  }
  int64_t fillDelay() override
  {
    ++asked;
    return fill;
  }
};

// Milliseconds there, to the exchange and back.
inline std::shared_ptr<LatencyModel> ways(int64_t feed, int64_t order, int64_t fill)
{
  return std::make_shared<ConstantLatency>(feed * kMs, order * kMs, fill * kMs);
}

inline std::shared_ptr<LatencyModel> recorded(int64_t order = 0, int64_t offset = 0)
{
  return std::make_shared<RecordedLatency>(order * kMs, offset * kMs);
}

using Symbols = std::vector<std::pair<std::string, std::string>>;

inline void fillRegistry(SymbolRegistry& registry,
                         const std::vector<std::pair<std::string, std::string>>& symbols)
{
  for (const auto& [exchange, name] : symbols)
  {
    SymbolInfo info;
    info.exchange = exchange;
    info.symbol = name;
    info.tickSize = Price::fromDouble(0.01);
    registry.registerSymbol(info);
  }
}

// Writes down what reached it and when, and does what the test says.
class Watcher : public Strategy
{
 public:
  using Strategy::ctx;
  using Strategy::emit;
  using Strategy::emitCancel;
  using Strategy::emitCancelAll;
  using Strategy::emitClosePosition;
  using Strategy::emitLimitBuy;
  using Strategy::emitLimitSell;
  using Strategy::emitMarketBuy;
  using Strategy::emitMarketSell;
  using Strategy::emitModify;
  using Strategy::emitStopMarket;
  using Strategy::getOrder;
  using Strategy::getOrderStatus;
  using Strategy::position;

  Watcher(const SymbolRegistry& registry, std::vector<SymbolId> symbols)
      : Strategy(1, std::move(symbols), registry)
  {
  }

  void start() override
  {
    Strategy::start();
    log.push_back("start");
    call(onStart);
  }
  void stop() override
  {
    line() << "stop";
    flush();
    call(onStop);
    Strategy::stop();
  }

  int64_t ms() const
  {
    return runner == nullptr ? 0 : (runner->clock().nowNs().raw() - kStart) / kMs;
  }

  BacktestRunner* runner{nullptr};
  std::function<void()> onStart;
  std::function<void()> onStop;
  std::function<void(SymbolId, double)> onPrice;
  std::function<void(const OrderEvent&)> onOrder;
  std::vector<std::string> log;
  std::vector<std::pair<int64_t, double>> fills;
  // What the simulator works out of the book for it, apart from the log.
  std::vector<std::string> estimates;

 protected:
  void onSymbolTrade(SymbolContext&, const TradeEvent& ev) override
  {
    line() << "trade " << ev.trade.symbol << " " << ev.trade.price.toDouble();
    flush();
    act(ev.trade.symbol, ev.trade.price.toDouble());
  }
  void onSymbolBook(SymbolContext&, const BookUpdateEvent& ev) override { book("book", ev); }
  // A depth record that moves the touch comes here too, after onSymbolBook.
  void onSymbolTouch(SymbolContext&, const BookUpdateEvent& ev) override
  {
    if (ev.update.type == BookUpdateType::TOP_OF_BOOK)
    {
      book("top", ev);
    }
  }
  void onSymbolFill(SymbolContext&, const OrderEvent& ev) override
  {
    fills.emplace_back(ms(), ev.fillPrice.toDouble());
    order(ev) << " " << ev.fillPrice.toDouble() << "x" << ev.fillQty.toDouble();
    flush();
    call(onOrder, ev);
  }
  void onSymbolOrderUpdate(SymbolContext&, const OrderEvent& ev) override
  {
    order(ev);
    if (!ev.rejectReason.empty())
    {
      _line << " " << ev.rejectReason;
    }
    flush();
    call(onOrder, ev);
  }
  void onSymbolQueuePositionChange(SymbolContext&, const OrderEvent& ev) override { estimate(ev); }
  void onSymbolMarketPositionChange(SymbolContext&, const OrderEvent& ev) override { estimate(ev); }

 private:
  void estimate(const OrderEvent& ev)
  {
    order(ev);
    estimates.push_back(_line.str());
  }
  template <typename Hook, typename... Args>
  static void call(const Hook& hook, const Args&... args)
  {
    if (hook)
    {
      hook(args...);
    }
  }
  std::ostringstream& line()
  {
    _line.str({});
    _line << ms() << " ";
    return _line;
  }
  std::ostringstream& order(const OrderEvent& ev)
  {
    line() << (ev.order.id & 0xffffffff) << " "
           << orderEventStatusName(static_cast<uint8_t>(ev.status));
    return _line;
  }
  void flush() { log.push_back(_line.str()); }
  void book(const char* kind, const BookUpdateEvent& ev)
  {
    line() << kind << " " << ev.update.symbol;
    for (const auto* side : {&ev.update.bids, &ev.update.asks})
    {
      _line << " |";
      for (const BookLevel& level : *side)
      {
        _line << " " << level.price.toDouble() << "x" << level.quantity.toDouble();
      }
    }
    _line << " seq " << ev.seq << " at " << (ev.update.exchangeTsNs.raw() - kStart) / kMs;
    flush();
    if (!ev.update.asks.empty())
    {
      act(ev.update.symbol, ev.update.asks.front().price.toDouble());
    }
  }
  void act(SymbolId symbol, double price) { call(onPrice, symbol, price); }

  std::ostringstream _line;
};

// Symbols 1 and 2 are of the exchange a, 3 and 4 of b.
inline const Symbols kFour{{"a", "BTC"}, {"a", "ETH"}, {"b", "BTC"}, {"b", "ETH"}};

using Log = std::vector<std::string>;
using Models = std::map<std::string, std::shared_ptr<LatencyModel>>;

struct Rig
{
  SymbolRegistry registry;
  Watcher strategy;
  BacktestRunner runner;

  explicit Rig(const BacktestConfig& config, const Symbols& symbols = kFour)
      : strategy((fillRegistry(registry, symbols), registry), ids(symbols.size())), runner(config)
  {
    strategy.runner = &runner;
    runner.setSymbolRegistry(&registry);
    runner.setStrategy(&strategy);
  }
  explicit Rig(std::shared_ptr<LatencyModel> model, const Symbols& symbols = kFour)
      : Rig(receive(std::move(model)), symbols)
  {
  }
  explicit Rig(Models models, const Symbols& symbols = kFour)
      : Rig(receive(std::move(models)), symbols)
  {
  }

  static std::vector<SymbolId> ids(size_t n)
  {
    std::vector<SymbolId> all(n);
    for (size_t i = 0; i < n; ++i)
    {
      all[i] = static_cast<SymbolId>(i + 1);
    }
    return all;
  }
  static BacktestConfig receive(std::shared_ptr<LatencyModel> model)
  {
    BacktestConfig config;
    config.strategyTime = StrategyTime::Receive;
    config.latency = std::move(model);
    return config;
  }
  static BacktestConfig receive(Models models)
  {
    BacktestConfig config;
    config.strategyTime = StrategyTime::Receive;
    config.latencyByExchange = std::move(models);
    return config;
  }

  // What the log says without the records of the market.
  Log orders() const
  {
    Log all;
    for (const std::string& line : strategy.log)
    {
      const std::string what = line.substr(std::min(line.find(' '), line.size() - 1) + 1);
      if (!what.starts_with("trade") && !what.starts_with("book") && !what.starts_with("top") &&
          line != "start" && what != "stop")
      {
        all.push_back(line);
      }
    }
    return all;
  }

  ReceiveStats stats(const std::string& exchange) const
  {
    for (const ReceiveStats& one : runner.receiveStats())
    {
      if (one.exchange == exchange)
      {
        return one;
      }
    }
    return {};
  }

  std::string refusal(Tape& tape)
  {
    try
    {
      runner.run(tape);
    }
    catch (const std::invalid_argument& e)
    {
      return e.what();
    }
    return {};
  }
};

inline Quantity qty(double quantity) { return Quantity::fromDouble(quantity); }
inline Price px(double price) { return Price::fromDouble(price); }

inline bool has(const std::string& text, const std::string& part)
{
  return text.find(part) != std::string::npos;
}

}  // namespace lrvx::test_receive
