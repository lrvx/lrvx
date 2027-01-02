// tests/support/live_host_parts.h
//
// Shared by the tests of the live hosts (test_signal_path, test_live_runner,
// test_live_engine): a journal of calls, a call that can be held open while
// another thread acts, and the parts a host is put together from.

#pragma once

#include "lrvx/aggregator/events/bar_event.h"
#include "lrvx/book/events/book_update_event.h"
#include "lrvx/book/events/trade_event.h"
#include "lrvx/execution/abstract_executor.h"
#include "lrvx/execution/events/order_event.h"
#include "lrvx/live/market_data_recorder.h"
#include "lrvx/position/abstract_position_manager.h"
#include "lrvx/strategy/abstract_signal_handler.h"
#include "lrvx/strategy/abstract_strategy.h"
#include "lrvx/strategy/signal.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <future>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace lrvx::test_support
{

using Lines = std::vector<std::string>;

// What was called, in order. Any thread may write.
class Journal
{
 public:
  void add(std::string line)
  {
    const std::lock_guard lock(_mutex);
    _lines.push_back(std::move(line));
  }
  Lines lines() const
  {
    const std::lock_guard lock(_mutex);
    return _lines;
  }
  size_t count(const std::string& line) const
  {
    const Lines all = lines();
    return static_cast<size_t>(std::count(all.begin(), all.end(), line));
  }

 private:
  mutable std::mutex _mutex;
  Lines _lines;
};

// Holds one call open: the callee stays in hold() until the test lets it go.
class HeldCall
{
 public:
  void hold()
  {
    _entered.set_value();
    _released.get_future().wait();
  }
  void waitUntilEntered() { _entered.get_future().wait(); }
  void release() { _released.set_value(); }

 private:
  std::promise<void> _entered;
  std::promise<void> _released;
};

// The n-th order id of a strategy.
constexpr OrderId orderIdOf(SubscriberId strategy, uint64_t n)
{
  return (static_cast<OrderId>(strategy) << 32) + n;
}

// A strategy that does what a test puts in its hooks. They are set before it
// is attached.
class HookedStrategy : public IStrategy
{
 public:
  explicit HookedStrategy(SubscriberId id) : _id(id) {}

  std::function<void()> whenStarted;
  std::function<void()> whenStopped;
  std::function<void(const TradeEvent&)> whenTrade;
  std::function<void(const BookUpdateEvent&)> whenBook;
  std::function<void(const BarEvent&)> whenBar;
  std::function<void(const OrderEvent&)> whenOrder;
  std::function<void(SymbolId, std::optional<Price>)> whenPositionSet;

  void emit(const Signal& signal) { _signals->onSignal(signal); }
  Quantity position(SymbolId symbol) const { return _positions->getPosition(symbol); }

  SubscriberId id() const override { return _id; }
  void setSignalHandler(ISignalHandler* handler) override { _signals = handler; }
  void setPositionManager(IPositionManager* positions) override { _positions = positions; }

  void start() override { call(whenStarted); }
  void stop() override { call(whenStopped); }
  void onTrade(const TradeEvent& event) override { call(whenTrade, event); }
  void onBookUpdate(const BookUpdateEvent& event) override { call(whenBook, event); }
  void onBar(const BarEvent& event) override { call(whenBar, event); }
  void onOrderEvent(const OrderEvent& event) override { call(whenOrder, event); }
  void onPositionSet(SymbolId symbol, std::optional<Price> entry) override
  {
    call(whenPositionSet, symbol, entry);
  }

 private:
  template <typename Hook, typename... Args>
  static void call(const Hook& hook, const Args&... args)
  {
    if (hook)
    {
      hook(args...);
    }
  }

  SubscriberId _id;
  ISignalHandler* _signals{nullptr};
  IPositionManager* _positions{nullptr};
};

// Writes down its start, its stop and every order, and of an order whether the
// executor was running when it came.
class JournalExecutor : public IOrderExecutor
{
 public:
  explicit JournalExecutor(Journal& journal) : _journal(journal) {}

  std::function<void()> whenStarted;

  void start() override
  {
    _running.store(true);
    _journal.add("executor start");
    if (whenStarted)
    {
      whenStarted();
    }
  }
  void stop() override
  {
    _running.store(false);
    _journal.add("executor stop");
  }
  void submitOrder(const Order& order) override
  {
    _journal.add("order " + std::to_string(order.id) +
                 (_running.load() ? "" : " while the executor is not running"));
  }

 private:
  Journal& _journal;
  std::atomic<bool> _running{false};
};

class JournalRecorder : public IMarketDataRecorder
{
 public:
  explicit JournalRecorder(Journal& journal) : _journal(journal) {}

  void start() override { _journal.add("recorder start"); }
  void stop() override { _journal.add("recorder stop"); }

 private:
  Journal& _journal;
};

// Keeps the receive time of everything it is shown.
class ReceiptRecorder : public IMarketDataRecorder
{
 public:
  void onTrade(const TradeEvent&, UnixNanos received) override { add(received); }
  void onBookUpdate(const BookUpdateEvent&, UnixNanos received) override { add(received); }

  std::vector<UnixNanos> received() const
  {
    std::lock_guard lock(_mutex);
    return _received;
  }

 private:
  void add(UnixNanos received)
  {
    std::lock_guard lock(_mutex);
    _received.push_back(received);
  }

  mutable std::mutex _mutex;
  std::vector<UnixNanos> _received;
};

inline TradeEvent tradeAt(SymbolId symbol, double price)
{
  TradeEvent event;
  event.trade.symbol = symbol;
  event.trade.price = Price::fromDouble(price);
  event.trade.quantity = Quantity::fromDouble(1.0);
  return event;
}

inline OrderEvent fillOf(OrderId id, SymbolId symbol, Side side, double quantity, double price)
{
  OrderEvent event;
  event.status = OrderEventStatus::FILLED;
  event.order.id = id;
  event.order.symbol = symbol;
  event.order.side = side;
  event.order.type = OrderType::LIMIT;
  event.order.price = Price::fromDouble(price);
  event.order.quantity = Quantity::fromDouble(quantity);
  event.fillQty = Quantity::fromDouble(quantity);
  event.fillPrice = Price::fromDouble(price);
  return event;
}

}  // namespace lrvx::test_support
