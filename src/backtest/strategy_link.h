/*
 * lrvx
 * https://github.com/lrvx/lrvx
 *
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/backtest/backtest_config.h"
#include "lrvx/backtest/backtest_runner.h"
#include "lrvx/backtest/latency_model.h"
#include "lrvx/book/events/book_update_event.h"
#include "lrvx/book/events/trade_event.h"
#include "lrvx/execution/abstract_executor.h"
#include "lrvx/execution/events/order_event.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

namespace lrvx
{

// How long the records of one exchange took, in buckets of up to 1/64 of
// their own size.
class DelayHistogram
{
 public:
  void add(int64_t delayNs);
  // The delay that `share` of the records did not exceed.
  int64_t quantile(double share) const;

 private:
  std::vector<uint64_t> _buckets;
  uint64_t _count{0};
  int64_t _least{std::numeric_limits<int64_t>::max()};
  int64_t _most{0};
};

// What is between the strategy and the exchanges of a backtest with
// BacktestConfig::strategyTime Receive. The simulator behind it lives by the
// time of the tape. Records and reports wait here until they get to the
// strategy, and requests until they get to the exchange.
//
// The strategy is answered at once for what its own side knows: that a request
// was sent, and that it names no order the strategy has at work.
class StrategyLink final : public IOrderExecutor
{
 public:
  explicit StrategyLink(BacktestRunner& runner) : _runner(runner) {}

  // For a new run. `tapeExchanges` are the exchanges of the symbols that the
  // tape names itself. Throws std::invalid_argument when one that is known
  // already has no latency model.
  void reset(std::unordered_map<SymbolId, std::string> tapeExchanges);

  // What happens before `untilNs`, each thing at its own time.
  void passTime(int64_t untilNs);
  // The simulator has just done all that was due by now.
  void noteSettled();
  void sendTrade(const TradeEvent& ev, int64_t recvNs);
  // Leaves the event without its levels.
  void sendBook(BookUpdateEvent& ev, int64_t recvNs);
  // The tape is over: what is on its way to the strategy gets there, and the
  // exchange takes what arrives before the last of it. Nothing is sent after.
  void finish();

  void submitOrder(const Order& order) override;
  void cancelOrder(OrderId id) override;
  void cancelAllOrders(SymbolId symbol) override;
  void replaceOrder(OrderId id, const Order& newOrder) override;
  void submitOCO(const OCOParams& params) override;

  // An event of the simulator.
  void report(const OrderEvent& ev);

  // The order as the strategy has asked for it, by what it has heard.
  std::optional<Order> orderAsRequested(OrderId id) const;

  std::vector<ReceiveStats> stats() const;

 private:
  static constexpr int64_t kNever = std::numeric_limits<int64_t>::max();
  static constexpr int64_t kLongAgo = std::numeric_limits<int64_t>::min();

  struct Exchange
  {
    std::string name;
    std::shared_ptr<LatencyModel> model;
    const RecordedLatency* recorded{nullptr};
    bool instant{false};
    // When the last record and the last report get to the strategy.
    int64_t lastDataNs{kLongAgo};
    int64_t lastReportNs{kLongAgo};
    int64_t lastReportDelayNs{0};
    int64_t lastEstimateNs{kLongAgo};
    std::optional<int64_t> lastBookDelayNs{};

    uint64_t records{0};
    uint64_t early{0};
    uint64_t atExchangeTime{0};
    int64_t smallestDelayNs{kNever};
    uint64_t fillsDuringCancel{0};
    DelayHistogram delays{};
  };

  struct Symbol
  {
    Exchange* exchange;
    int64_t lastBookNs{kLongAgo};
    int64_t lastRequestNs{kLongAgo};
    // A cancel-all gets there; what was sent after it does not overtake it.
    int64_t lastCancelAllNs{kLongAgo};
  };

  // A request the strategy has had no answer to.
  struct Waiting
  {
    bool isCancel;
    uint64_t seq;
    Order newOrder{};
    Quantity knownFills{};
  };

  struct OwnOrder
  {
    // As the strategy knows it.
    Order order;
    OrderTimestamps timestamps{};
    std::vector<Waiting> waiting{};
    Quantity knownFills{};
    bool isKnown{true};
    bool isOver{false};

    // As it is.
    Quantity fills{};
    bool isTaken{false};
    // Its last event, once it is over there.
    std::optional<OrderEvent> end{};

    // False for one that the strategy did not send.
    bool isSent{true};
    int64_t sentNs{0};
    int64_t lastRequestNs{kLongAgo};
    size_t requestsOnWay{0};
    // An id can be used again after its order is over.
    uint64_t use{0};
  };

  struct Request
  {
    enum class Kind : uint8_t
    {
      Submit,
      Cancel,
      CancelAll,
      Replace,
      Oco
    };
    Kind kind;
    OrderId id{};
    SymbolId symbol{};
    Order order{};
    Order second{};
    Quantity knownFills{};
    uint64_t use{0};
    uint64_t seq{0};
  };

  struct Report
  {
    OrderEvent event;
    uint64_t use{0};
    // The request it answers, 0 when it can not tell.
    uint64_t request{0};
    bool isEnd{false};
  };

  // A BookUpdateEvent can not be moved; this is what the runner fills in of it.
  struct Book
  {
    BookUpdate update;
    int64_t seq;
  };

  using Item = std::variant<TradeEvent, Book, std::unique_ptr<Report>, std::unique_ptr<Request>>;

  // What is on its way, the next to arrive first. Of two that arrive at the
  // same time, a request goes before what the strategy gets, and then the one
  // that was sent first.
  class OnWay
  {
   public:
    void clear();
    void add(int64_t atNs, Item&& item);
    bool empty() const noexcept { return _due.empty(); }
    int64_t nextNs() const noexcept { return _due.empty() ? kNever : _due.front().atNs; }
    bool nextIsRequest() const noexcept { return !_due.empty() && !_due.front().toStrategy; }
    int64_t lastToStrategyNs() const noexcept;
    Item take();
    void shift(int64_t byNs);

   private:
    struct Due
    {
      int64_t atNs;
      uint64_t seq;
      size_t slot;
      bool toStrategy;
    };
    static bool later(const Due& a, const Due& b) noexcept;

    std::vector<Due> _due;
    std::vector<Item> _items;
    std::vector<size_t> _free;
    uint64_t _nextSeq{0};
  };

  int64_t nowNs() const;
  [[noreturn]] void fail(const std::string& why) const;
  std::string nameOf(SymbolId symbol) const;
  Exchange& exchangeNamed(const std::string& name, SymbolId symbol);
  Symbol& symbolOf(SymbolId symbol);

  // What was done in on_start was done when the tape begins.
  void begin(int64_t ns);
  void moveTo(int64_t ns);
  void settleVenue(int64_t ns);
  void takeNext();
  void arrive(const Request& request);
  // A cancel or a replace, which may come after the end of its order. False if
  // the exchange is down and there is nobody to say so.
  bool arriveLate(const Request& request);
  bool isVenueDeaf() const;
  void noteArrived(OrderId id);
  void deliver(const Report& report);

  // When a record gets to the strategy, and a note of it in the statistics.
  int64_t arrivalOf(Symbol& symbol, bool isBook, int64_t exchangeNs, int64_t recvNs);
  void checkClock(const Exchange& exchange, bool atEnd) const;

  // When the request, sent now, gets to the exchange.
  int64_t send(Request&& request, int64_t notBeforeNs);
  void sendAbout(OwnOrder& own, Request&& request);
  void sendReport(const OrderEvent& ev, const OwnOrder* own, bool isEnd);

  // The order if the strategy has it at work.
  OwnOrder* atWork(OrderId id);
  OwnOrder& addOwn(const Order& order);
  void dropIfDone(OrderId id);
  // Whether the order works no longer after this.
  static bool endsOrder(const OrderEvent& ev, const OwnOrder& own);
  // Takes note of what the strategy is about to hear.
  static void hearOf(OwnOrder& own, const Report& report);
  static void dropAnswered(OwnOrder& own, const Report& report);

  // The answers of the strategy's own side.
  OrderEvent ownEvent(OrderEventStatus status, const Order& order) const;
  void refuseDuplicate(const Order& order);
  void sayCancelSent(const OwnOrder& own);
  // True when the simulator takes it itself, because the exchange is instant.
  bool goesStraight(OrderId id, SymbolId hint);

  BacktestRunner& _runner;
  std::unordered_map<SymbolId, std::string> _tapeExchanges;
  std::map<std::string, Exchange> _exchanges;
  std::unordered_map<SymbolId, Symbol> _symbols;
  std::unordered_map<OrderId, OwnOrder> _orders;
  OnWay _onWay;
  // False when every model is instant: then nothing is ever on its way.
  bool _hasWay{false};
  bool _began{false};
  bool _closed{false};
  // The simulator has done what was due by then.
  int64_t _settledNs{kLongAgo};
  uint64_t _requests{0};
  uint64_t _uses{0};
  // The one that the exchange is taking.
  const Request* _arriving{nullptr};
  // About orders that are over, come while the exchange was down.
  std::vector<Request> _unanswered;
};

}  // namespace lrvx
