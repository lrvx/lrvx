// tests/support/simulator_harness.h
//
// Shared by the tests of what SimulatedExecutor does with requests, their
// acknowledgements and venue outages (test_simulator_request_order,
// test_simulator_outages, test_iceberg_orders), of how it fills resting
// orders (test_limit_order_fills, test_queue_level) and of whose order an id
// names (test_duplicate_order_id, test_order_id_links, test_order_id_exceptions):
// one executor with its clock and venue, a readable trail of the order events,
// and builders for orders and market events.

#pragma once

#include "lrvx/backtest/bracket_order.h"
#include "lrvx/backtest/simulated_clock.h"
#include "lrvx/backtest/simulated_executor.h"
#include "lrvx/backtest/venue_availability.h"
#include "lrvx/util/base/time.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <memory_resource>
#include <span>
#include <sstream>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace lrvx::test_simulator
{

constexpr SymbolId SYM = 1;

using Trail = std::vector<std::string>;

inline const char* nameOf(OrderEventStatus status)
{
  switch (status)
  {
    case OrderEventStatus::SUBMITTED:
      return "SUBMITTED";
    case OrderEventStatus::ACCEPTED:
      return "ACCEPTED";
    case OrderEventStatus::PARTIALLY_FILLED:
      return "PARTIALLY_FILLED";
    case OrderEventStatus::FILLED:
      return "FILLED";
    case OrderEventStatus::PENDING_CANCEL:
      return "PENDING_CANCEL";
    case OrderEventStatus::CANCELED:
      return "CANCELED";
    case OrderEventStatus::EXPIRED:
      return "EXPIRED";
    case OrderEventStatus::REJECTED:
      return "REJECTED";
    case OrderEventStatus::REPLACED:
      return "REPLACED";
    case OrderEventStatus::PENDING_TRIGGER:
      return "PENDING_TRIGGER";
    case OrderEventStatus::TRIGGERED:
      return "TRIGGERED";
    case OrderEventStatus::TRAILING_UPDATED:
      return "TRAILING_UPDATED";
    case OrderEventStatus::REPLACE_SUBMITTED:
      return "REPLACE_SUBMITTED";
    case OrderEventStatus::REPLACE_ACCEPTED:
      return "REPLACE_ACCEPTED";
    case OrderEventStatus::REPLACE_REJECTED:
      return "REPLACE_REJECTED";
    case OrderEventStatus::REJECTED_RATE_LIMIT:
      return "REJECTED_RATE_LIMIT";
    default:
      return "OTHER";
  }
}

// One event as a line: "FILLED 1 2@100 maker", "REPLACED 1->2",
// "REJECTED 1 reduce_only", "TRAILING_UPDATED 1 @95", "CANCELED 1".
inline std::string describe(const OrderEvent& ev)
{
  std::ostringstream out;
  out << nameOf(ev.status) << ' ' << ev.order.id;
  switch (ev.status)
  {
    case OrderEventStatus::PARTIALLY_FILLED:
    case OrderEventStatus::FILLED:
      out << ' ' << ev.fillQty.toDouble() << '@' << ev.fillPrice.toDouble()
          << (ev.isMaker ? " maker" : " taker");
      break;
    case OrderEventStatus::REPLACE_SUBMITTED:
    case OrderEventStatus::REPLACE_ACCEPTED:
    case OrderEventStatus::REPLACED:
      out << "->" << ev.newOrder.id;
      break;
    case OrderEventStatus::REJECTED:
    case OrderEventStatus::REPLACE_REJECTED:
      out << ' ' << ev.rejectReason;
      break;
    case OrderEventStatus::TRAILING_UPDATED:
      out << " @" << ev.newTrailingPrice.toDouble();
      break;
    default:
      break;
  }
  return out.str();
}

// An answer about a request, not the end of the order it names, is not one:
// a cancel that came too late, a cancel or a replacement over the rate limit.
// The latter looks like a refused submit, so the caller of this has to know
// which of the two it sent.
inline bool isTerminal(const OrderEvent& ev)
{
  switch (ev.status)
  {
    case OrderEventStatus::FILLED:
    case OrderEventStatus::CANCELED:
    case OrderEventStatus::EXPIRED:
    case OrderEventStatus::REJECTED_RATE_LIMIT:
      return true;
    case OrderEventStatus::REJECTED:
      return ev.rejectReason != "late_cancel_after_fill";
    default:
      return false;
  }
}

inline bool isRefusedDuplicate(const OrderEvent& ev)
{
  return ev.status == OrderEventStatus::REJECTED && ev.rejectReason == "duplicate_order_id";
}

inline Order makeOrder(OrderId id, OrderType type, Side side, double qty)
{
  Order o;
  o.id = id;
  o.symbol = SYM;
  o.type = type;
  o.side = side;
  o.quantity = Quantity::fromDouble(qty);
  return o;
}

inline Order limit(OrderId id, Side side, double qty, double price,
                   TimeInForce tif = TimeInForce::GTC)
{
  Order o = makeOrder(id, OrderType::LIMIT, side, qty);
  o.price = Price::fromDouble(price);
  o.timeInForce = tif;
  return o;
}

inline Order market(OrderId id, Side side, double qty)
{
  return makeOrder(id, OrderType::MARKET, side, qty);
}

inline Order iceberg(OrderId id, Side side, double qty, double visible, double price)
{
  Order o = makeOrder(id, OrderType::ICEBERG, side, qty);
  o.price = Price::fromDouble(price);
  o.visibleQuantity = Quantity::fromDouble(visible);
  return o;
}

// STOP_MARKET and TAKE_PROFIT_MARKET; with a limit price also STOP_LIMIT and
// TAKE_PROFIT_LIMIT.
inline Order conditional(OrderId id, OrderType type, Side side, double qty, double trigger,
                         double limitPrice = 0.0)
{
  Order o = makeOrder(id, type, side, qty);
  o.triggerPrice = Price::fromDouble(trigger);
  o.price = Price::fromDouble(limitPrice);
  return o;
}

inline Order trailing(OrderId id, Side side, double qty, double offset)
{
  Order o = makeOrder(id, OrderType::TRAILING_STOP, side, qty);
  o.trailingOffset = Price::fromDouble(offset);
  return o;
}

inline Order goodTill(Order o, int64_t deadlineNs)
{
  o.timeInForce = TimeInForce::GTD;
  o.expiresAfter = TimePoint(std::chrono::nanoseconds(deadlineNs));
  return o;
}

// Two orders that rest on either side of a market of 100 to 101.
inline OCOParams restingPair()
{
  return {.order1 = limit(1, Side::BUY, 1.0, 95.0), .order2 = limit(2, Side::SELL, 1.0, 105.0)};
}

// Buys at `entry`. The orders of bracket 1 have the ids 3, 4 and 5.
inline BracketOrder bracket(uint64_t id, double entry, double takeProfit, double stop,
                            double qty = 1.0)
{
  BracketOrder b;
  b.bracketId = id;
  b.symbol = SYM;
  const Quantity size = Quantity::fromDouble(qty);
  b.entry = {Side::BUY, OrderType::LIMIT, Price::fromDouble(entry), Price{}, size};
  b.takeProfit = {Side::SELL, OrderType::LIMIT, Price::fromDouble(takeProfit), Price{}, size};
  b.stop = {Side::SELL, OrderType::STOP_MARKET, Price{}, Price::fromDouble(stop), size};
  return b;
}

// One order of every kind a venue holds, none of which trades or triggers
// while the market is between 96 and 109. The iceberg shows two of ten lots.
struct OrderKind
{
  const char* name;
  bool isConditional;
  std::function<Order(OrderId)> make;
};

inline const std::vector<OrderKind>& workingOrderKinds()
{
  static const std::vector<OrderKind> kinds{
      {"limit", false, [](OrderId id)
       { return limit(id, Side::BUY, 1.0, 95.0); }},
      {"iceberg", false, [](OrderId id)
       { return iceberg(id, Side::BUY, 10.0, 2.0, 94.0); }},
      {"stop market", true, [](OrderId id)
       { return conditional(id, OrderType::STOP_MARKET, Side::SELL, 1.0, 90.0); }},
      {"stop limit", true, [](OrderId id)
       { return conditional(id, OrderType::STOP_LIMIT, Side::SELL, 1.0, 90.0, 89.0); }},
      {"take profit market", true, [](OrderId id)
       { return conditional(id, OrderType::TAKE_PROFIT_MARKET, Side::SELL, 1.0, 110.0); }},
      {"take profit limit", true, [](OrderId id)
       { return conditional(id, OrderType::TAKE_PROFIT_LIMIT, Side::SELL, 1.0, 110.0, 109.0); }},
      {"trailing stop", true, [](OrderId id)
       { return trailing(id, Side::SELL, 1.0, 20.0); }},
  };
  return kinds;
}

// The four events of the market.
enum class Feed
{
  Book,
  TopOfBook,
  Trade,
  Bar,
};

constexpr Feed kFeeds[] = {Feed::Book, Feed::TopOfBook, Feed::Trade, Feed::Bar};

inline const char* nameOf(Feed kind)
{
  switch (kind)
  {
    case Feed::Book:
      return "book";
    case Feed::TopOfBook:
      return "top of book";
    case Feed::Trade:
      return "trade";
    case Feed::Bar:
      return "bar";
  }
  return "?";
}

struct Simulator
{
  SimulatedClock clock;
  VenueAvailability venue;
  SimulatedExecutor exec{clock};

  // Everything since the last take(), without the queue and market position
  // updates.
  std::vector<OrderEvent> events;
  // The queue and the market position updates of the whole run.
  std::vector<OrderEvent> queueUpdates;
  std::vector<OrderEvent> marketPositions;
  // Runs inside the callback, after the event was recorded.
  std::function<void(const OrderEvent&)> strategy;
  // Whether it hears of the queue and the market position too.
  bool hearsPositions{false};

  Simulator()
  {
    exec.setOrderEventCallback(
        [this](const OrderEvent& ev)
        {
          const bool isQueue = ev.status == OrderEventStatus::QUEUE_POSITION_UPDATED;
          const bool isPosition = isQueue || ev.status == OrderEventStatus::MARKET_POSITION_CHANGED;
          (isQueue ? queueUpdates : isPosition ? marketPositions
                                               : events)
              .push_back(ev);
          if (strategy && (hearsPositions || !isPosition))
          {
            strategy(ev);
          }
        });
  }
  Simulator(const Simulator&) = delete;
  Simulator& operator=(const Simulator&) = delete;

  Simulator& at(int64_t ns)
  {
    clock.advanceTo(UnixNanos::fromRaw(ns));
    return *this;
  }

  // Runs `action` once, inside the callback of the first event that reads as
  // `line`. Not to be called from a callback.
  void on(std::string line, std::function<void()> action)
  {
    strategy = [line = std::move(line), action = std::move(action), before = std::move(strategy),
                done = false](const OrderEvent& ev) mutable
    {
      if (before)
      {
        before(ev);
      }
      if (!done && describe(ev) == line)
      {
        done = true;
        action();
      }
    };
  }

  using Levels = std::vector<std::pair<double, double>>;

  void depth(const Levels& bids, const Levels& asks)
  {
    exec.onBookUpdate(SYM, toBook(bids), toBook(asks));
  }

  // One level a side, five lots each unless the test says otherwise.
  void book(double bid, double ask, double bidQty = 5.0, double askQty = 5.0)
  {
    depth({{bid, bidQty}}, {{ask, askQty}});
  }

  void topOfBook(double bid, double ask, double bidQty = 5.0, double askQty = 5.0)
  {
    exec.onTopOfBook(SYM, toBook({{bid, bidQty}}), toBook({{ask, askQty}}));
  }

  void trade(double price, double qty, Side aggressor)
  {
    exec.onTrade(SYM, Price::fromDouble(price), Quantity::fromDouble(qty),
                 aggressor == Side::BUY);
  }

  void bar(double close) { exec.onBar(SYM, Price::fromDouble(close)); }

  // A bar that opens and stays at `price`. Unlike bar() it has an open, where
  // the orders sent from inBarCallback() go out.
  void flatBar(double price)
  {
    const Price p = Price::fromDouble(price);
    exec.onBar(SYM, p, p, p, p);
  }

  void inBarCallback(const std::function<void()>& send)
  {
    const SimulatedExecutor::BarCallbackScope window(exec);
    send();
  }

  // An event of the given kind that puts the market at `price`: the bid of a
  // book one wide, the print of a sell, the close of a bar.
  void feed(Feed kind, double price)
  {
    switch (kind)
    {
      case Feed::Book:
        book(price, price + 1.0);
        break;
      case Feed::TopOfBook:
        topOfBook(price, price + 1.0);
        break;
      case Feed::Trade:
        trade(price, 1.0, Side::SELL);
        break;
      case Feed::Bar:
        bar(price);
        break;
    }
  }

  Trail trail() const
  {
    Trail lines;
    for (const auto& ev : events)
    {
      lines.push_back(describe(ev));
    }
    return lines;
  }

  Trail take()
  {
    Trail lines = trail();
    events.clear();
    return lines;
  }

  Trail trailOf(OrderId id) const
  {
    Trail lines;
    for (const auto& ev : events)
    {
      if (ev.order.id == id)
      {
        lines.push_back(describe(ev));
      }
    }
    return lines;
  }

  bool listed(OrderId id) const
  {
    const auto& conditionals = exec.conditionalOrders();
    return exec.findOrder(id) != nullptr || exec.orderAsRequested(id).has_value() ||
           exec.icebergHiddenRemainingRaw(id) != 0 ||
           std::any_of(conditionals.begin(), conditionals.end(),
                       [id](const Order& o)
                       { return o.id == id; });
  }

  // What the order can still trade, 0 when it is not live.
  double left(OrderId id) const
  {
    const Order* o = exec.findOrder(id);
    return o ? (o->quantity - o->filledQuantity).toDouble() : 0.0;
  }

  double filled(OrderId id) const
  {
    double total = 0.0;
    for (const auto& f : exec.fills())
    {
      total += f.orderId == id ? f.quantity.toDouble() : 0.0;
    }
    return total;
  }

 private:
  static std::pmr::vector<BookLevel> toBook(const Levels& levels)
  {
    std::pmr::vector<BookLevel> side;
    for (const auto& [price, qty] : levels)
    {
      side.emplace_back(Price::fromDouble(price), Quantity::fromDouble(qty));
    }
    return side;
  }
};

// The venue takes cancels and sends its market data from 10 to 20, and no
// submits.
inline void refuseSubmits(Simulator& sim)
{
  sim.exec.setVenueAvailability(&sim.venue);
  sim.venue.scheduleOutageEx(10, 10, OutageType::SubmitOnlyDown);
}

// Runs every test with an order event callback and without one, on a market of
// 100 to 101.
class WithAndWithoutCallback : public testing::TestWithParam<bool>
{
 protected:
  WithAndWithoutCallback()
  {
    if (!GetParam())
    {
      sim.exec.setOrderEventCallback({});
    }
    sim.at(1).book(100.0, 101.0);
  }

  // The events since the last call, where there is a callback to hear them.
  void expectEvents(const Trail& expected)
  {
    EXPECT_EQ(sim.take(), GetParam() ? expected : Trail{});
  }

  void expectFills(const std::vector<std::tuple<OrderId, double, double>>& expected) const
  {
    std::vector<std::tuple<OrderId, double, double>> fills;
    for (const auto& f : sim.exec.fills())
    {
      fills.emplace_back(f.orderId, f.quantity.toDouble(), f.price.toDouble());
    }
    EXPECT_EQ(fills, expected);
  }

  // The id is free: an order under it is taken and works.
  void expectFree(OrderId id)
  {
    sim.take();
    sim.exec.submitOrder(limit(id, Side::BUY, 0.25, 90.0));
    const std::string name = std::to_string(id);
    expectEvents({"SUBMITTED " + name, "ACCEPTED " + name});
    EXPECT_DOUBLE_EQ(sim.left(id), 0.25);
  }

  // The id is taken: an order that would trade at once does not.
  void expectTaken(OrderId id)
  {
    sim.take();
    const size_t fills = sim.exec.fills().size();
    sim.exec.submitOrder(market(id, Side::BUY, 0.25));
    expectEvents({"REJECTED " + std::to_string(id) + " duplicate_order_id"});
    EXPECT_EQ(sim.exec.fills().size(), fills);
  }

  Simulator sim;
};

constexpr Side kBothSides[] = {Side::BUY, Side::SELL};

constexpr QueueModel kEveryModel[] = {
    QueueModel::NONE,
    QueueModel::TOB,
    QueueModel::FULL,
    QueueModel::PRO_RATA,
    QueueModel::PRO_RATA_WITH_FIFO,
    QueueModel::TOP_PRO_LMM,
    QueueModel::PRO_RATA_WITH_PRIORITY,
};
constexpr std::span<const QueueModel> kModelsWithAQueue = std::span(kEveryModel).subspan(1);

inline const char* modelName(QueueModel model)
{
  switch (model)
  {
    case QueueModel::NONE:
      return "none";
    case QueueModel::TOB:
      return "tob";
    case QueueModel::FULL:
      return "full";
    case QueueModel::PRO_RATA:
      return "pro_rata";
    case QueueModel::PRO_RATA_WITH_FIFO:
      return "pro_rata_with_fifo";
    case QueueModel::TOP_PRO_LMM:
      return "top_pro_lmm";
    case QueueModel::PRO_RATA_WITH_PRIORITY:
      return "pro_rata_with_priority";
  }
  return "?";
}

// A market written down for a buyer and played for either side. For a seller
// every price is mirrored at 100 and the two sides of the book change places;
// the trail is mirrored back, so one text describes both.
struct SidedSimulator : Simulator
{
  const Side side;
  const QueueModel model;
  const SymbolId symbol;

  SidedSimulator(Side ours, QueueModel queueModel, SymbolId sym = SYM)
      : side(ours), model(queueModel), symbol(sym)
  {
    exec.setQueueModel(model, 8);
  }

  SidedSimulator& at(int64_t ns)
  {
    Simulator::at(ns);
    return *this;
  }

  Price mirrored(Price p) const
  {
    return side == Side::BUY ? p : Price::fromRaw(2 * Price::fromDouble(100.0).raw() - p.raw());
  }
  Price price(double p) const { return mirrored(Price::fromDouble(p)); }

  Order order(OrderId id, double qty, double limitPrice, TimeInForce tif = TimeInForce::GTC) const
  {
    Order o = limit(id, side, qty, 0.0, tif);
    o.price = price(limitPrice);
    o.symbol = symbol;
    return o;
  }

  Order sliced(OrderId id, double qty, double visible, double limitPrice) const
  {
    Order o = iceberg(id, side, qty, visible, 0.0);
    o.price = price(limitPrice);
    o.symbol = symbol;
    return o;
  }

  // Submits an order that has to rest.
  void rest(const Order& o)
  {
    exec.submitOrder(o);
    const std::string id = std::to_string(o.id);
    EXPECT_EQ(take(), (Trail{"SUBMITTED " + id, "ACCEPTED " + id}));
  }

  void levels(const Levels& ours, const Levels& theirs)
  {
    const auto own = sideOfBook(ours);
    const auto other = sideOfBook(theirs);
    side == Side::BUY ? exec.onBookUpdate(symbol, own, other)
                      : exec.onBookUpdate(symbol, other, own);
  }

  void top(const Levels& ours, const Levels& theirs)
  {
    const auto own = sideOfBook(ours);
    const auto other = sideOfBook(theirs);
    side == Side::BUY ? exec.onTopOfBook(symbol, own, other)
                      : exec.onTopOfBook(symbol, other, own);
  }

  // A print whose aggressor trades with our side, and one whose aggressor is
  // on it.
  void print(double tradePrice, Quantity qty)
  {
    exec.onTrade(symbol, price(tradePrice), qty, /*isBuy=*/side == Side::SELL);
  }
  void print(double tradePrice, double qty) { print(tradePrice, Quantity::fromDouble(qty)); }
  void lift(double tradePrice, double qty)
  {
    exec.onTrade(symbol, price(tradePrice), Quantity::fromDouble(qty), /*isBuy=*/side == Side::BUY);
  }

  void step(double close) { exec.onBar(symbol, price(close)); }

  Trail take()
  {
    Trail lines;
    for (OrderEvent ev : events)
    {
      ev.fillPrice = mirrored(ev.fillPrice);
      lines.push_back(describe(ev));
    }
    events.clear();
    return lines;
  }

  int64_t filledRaw(OrderId id) const
  {
    int64_t total = 0;
    for (const auto& f : exec.fills())
    {
      total += f.orderId == id ? f.quantity.raw() : 0;
    }
    return total;
  }

 private:
  std::pmr::vector<BookLevel> sideOfBook(const Levels& levels) const
  {
    std::pmr::vector<BookLevel> book;
    for (const auto& [levelPrice, qty] : levels)
    {
      book.emplace_back(price(levelPrice), Quantity::fromDouble(qty));
    }
    return book;
  }
};

// Runs the test for either side and each of the models, every time on a
// simulator of its own.
inline void onEitherSide(std::span<const QueueModel> models,
                         const std::function<void(SidedSimulator&)>& test, SymbolId symbol = SYM)
{
  for (const QueueModel model : models)
  {
    for (const Side side : kBothSides)
    {
      SCOPED_TRACE(std::string(modelName(model)) + (side == Side::BUY ? ", buy" : ", sell"));
      SidedSimulator sim(side, model, symbol);
      test(sim);
    }
  }
}

inline RateLimitPolicy budget(uint32_t capacity, int64_t windowNs = 1'000'000)
{
  RateLimitPolicy policy;
  policy.addBucket("orders", windowNs, capacity);
  return policy;
}

inline uint32_t spent(Simulator& sim)
{
  return sim.exec.rateLimitPolicy().bucketStates(sim.clock.nowNs().raw())[0].used;
}

// How far the process clock is from the wall clock: not anchored, as in a
// process that never asked, and years apart either way.
constexpr int64_t kTimebaseOffsets[] = {0, -1'700'000'000'000'000'000, 1'700'000'000'000'000'000};

class TimebaseOffset
{
 public:
  explicit TimebaseOffset(int64_t offset) : _saved(unix_to_lrvx_offset_ns().exchange(offset)) {}
  ~TimebaseOffset() { unix_to_lrvx_offset_ns().store(_saved); }
  TimebaseOffset(const TimebaseOffset&) = delete;
  TimebaseOffset& operator=(const TimebaseOffset&) = delete;

 private:
  int64_t _saved;
};

// Every line of `trail` but the ones that start with one of `statuses`.
inline Trail without(Trail trail, const std::vector<std::string>& statuses)
{
  std::erase_if(trail,
                [&](const std::string& line)
                {
                  const std::string status = line.substr(0, line.find(' '));
                  return std::find(statuses.begin(), statuses.end(), status) != statuses.end();
                });
  return trail;
}

inline Trail concat(std::initializer_list<Trail> parts)
{
  Trail all;
  for (const auto& part : parts)
  {
    all.insert(all.end(), part.begin(), part.end());
  }
  return all;
}

}  // namespace lrvx::test_simulator
