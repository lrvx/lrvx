/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// Tapes that hold a snapshot and deltas: the simulator matches against the
// whole book a delta leaves, everybody else gets the record as it was written.

#include "lrvx/backtest/backtest_runner.h"
#include "lrvx/engine/abstract_market_data_subscriber.h"
#include "lrvx/engine/symbol_registry.h"
#include "lrvx/execution/abstract_execution_listener.h"
#include "lrvx/replay/abstract_event_reader.h"
#include "lrvx/replay/delta_book.h"
#include "lrvx/replay/writers/binary_log_writer.h"
#include "lrvx/strategy/abstract_strategy.h"
#include "lrvx/strategy/strategy.h"

#include "support/simulator_harness.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <random>
#include <string>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::test_simulator;

namespace
{

constexpr int64_t kMsNs = 1'000'000;
constexpr int64_t kT0 = 1'767'225'600LL * 1'000'000'000;  // a second boundary

constexpr SymbolId A = 1;
constexpr SymbolId B = 2;

using Levels = std::vector<std::pair<double, double>>;
using RawLevels = std::vector<replay::BookLevel>;
using Tape = std::vector<replay::ReplayEvent>;

int64_t msOf(int64_t ns) { return (ns - kT0) / kMsNs; }

replay::ReplayEvent bookRecord(replay::EventType type, int64_t ms, SymbolId sym, RawLevels bids,
                               RawLevels asks)
{
  replay::ReplayEvent ev{};
  ev.type = type;
  ev.timestamp_ns = kT0 + ms * kMsNs;
  ev.book_header.exchange_ts_ns = ev.timestamp_ns;
  ev.book_header.recv_ts_ns = ev.timestamp_ns;
  ev.book_header.symbol_id = sym;
  ev.book_header.bid_count = static_cast<uint16_t>(bids.size());
  ev.book_header.ask_count = static_cast<uint16_t>(asks.size());
  ev.book_header.type = type == replay::EventType::BookSnapshot ? 0
                        : type == replay::EventType::BookDelta  ? 1
                                                                : 2;
  ev.bids = std::move(bids);
  ev.asks = std::move(asks);
  return ev;
}

replay::ReplayEvent tradeRecord(int64_t ms, SymbolId sym, int64_t priceRaw, int64_t qtyRaw,
                                Side aggressor)
{
  replay::ReplayEvent ev{};
  ev.type = replay::EventType::Trade;
  ev.timestamp_ns = kT0 + ms * kMsNs;
  ev.trade.exchange_ts_ns = ev.timestamp_ns;
  ev.trade.recv_ts_ns = ev.timestamp_ns;
  ev.trade.symbol_id = sym;
  ev.trade.price_raw = priceRaw;
  ev.trade.qty_raw = qtyRaw;
  ev.trade.side = aggressor == Side::BUY ? 0 : 1;
  return ev;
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
             ("lrvx_book_deltas_" + std::to_string(std::random_device{}())))
  {
    std::filesystem::create_directories(path);
    replay::WriterConfig cfg;
    cfg.output_dir = path;
    cfg.create_index = false;
    replay::RecordingMetadata meta;
    meta.exchange = "test";
    for (const auto& [id, name] : {std::pair{A, "AAA"}, std::pair{B, "BBB"}})
    {
      replay::SymbolInfo info;
      info.symbol_id = id;
      info.name = name;
      meta.symbols.push_back(info);
    }
    cfg.metadata = meta;
    replay::BinaryLogWriter writer(cfg);
    for (const auto& ev : tape)
    {
      ev.type == replay::EventType::Trade ? writer.writeTrade(ev.trade)
                                          : writer.writeBook(ev.book_header, ev.bids, ev.asks);
    }
    writer.close();
  }
  ~TapeFolder() { std::filesystem::remove_all(path); }
  TapeFolder(const TapeFolder&) = delete;
  TapeFolder& operator=(const TapeFolder&) = delete;

  const std::filesystem::path path;
};

enum class RunKind
{
  Run,
  Tape,
  Tapes,
  BarsOnTicks,
  Interactive,
};

const char* nameOf(RunKind kind)
{
  switch (kind)
  {
    case RunKind::Run:
      return "run";
    case RunKind::Tape:
      return "runTape";
    case RunKind::Tapes:
      return "runTapes";
    case RunKind::BarsOnTicks:
      return "runTapeBarsOnTicks";
    case RunKind::Interactive:
      return "start";
  }
  return "?";
}

BacktestResult runAs(BacktestRunner& runner, RunKind kind, const Tape& tape)
{
  TapeReader reader(tape);
  switch (kind)
  {
    case RunKind::Run:
      return runner.run(reader);
    case RunKind::Tape:
      return runner.runTape(TapeFolder(tape).path);
    case RunKind::Tapes:
      return runner.runTapes({TapeFolder(tape).path});
    case RunKind::BarsOnTicks:
      return runner.runTapeBarsOnTicks(TapeFolder(tape).path, std::chrono::seconds(1));
    case RunKind::Interactive:
      // The run begins paused and is sent on from its own callback.
      runner.setPauseCallback([&runner](const BacktestState&)
                              { runner.resume(); });
      runner.start(reader);
      return runner.result();
  }
  return runner.result();
}

BacktestConfig configOf(QueueModel model)
{
  BacktestConfig config;
  config.queueModel = model;
  config.queuePositionMinChangeFraction = 0.0;
  return config;
}

// A tape written down for a buyer and played for either side: for a seller the
// prices are mirrored at 100 and the two sides of the book change places. The
// log is mirrored back, so one text describes both. Records are a millisecond
// apart and the log says at which one a thing happened: "2: FILLED 1 1@100.1
// taker", "3: AHEAD 1 2/3".
class Session : public IMarketDataSubscriber, public IOrderExecutionListener
{
 public:
  explicit Session(Side ours = Side::BUY, QueueModel model = QueueModel::NONE)
      : IOrderExecutionListener(2), side(ours), runner(configOf(model))
  {
    runner.addMarketDataSubscriber(this);
    runner.addExecutionListener(this);
  }

  SubscriberId id() const override { return 1; }

  // ----- The tape -----

  void snapshot(const Levels& ours, const Levels& theirs, SymbolId sym = A)
  {
    book(replay::EventType::BookSnapshot, ours, theirs, sym);
  }
  void delta(const Levels& ours, const Levels& theirs, SymbolId sym = A)
  {
    book(replay::EventType::BookDelta, ours, theirs, sym);
  }
  void top(const Levels& ours, const Levels& theirs, SymbolId sym = A)
  {
    book(replay::EventType::BookTop, ours, theirs, sym);
  }
  // A print whose aggressor trades with our side.
  void print(double price, double qty, SymbolId sym = A)
  {
    tape.push_back(tradeRecord(++_ms, sym, raw(price), Quantity::fromDouble(qty).raw(),
                               side == Side::BUY ? Side::SELL : Side::BUY));
  }
  void skipTo(int64_t ms) { _ms = ms - 1; }

  // What to do once the last record written has been delivered.
  void then(std::function<void()> action) { _actions[_ms] = std::move(action); }
  // What to do when a bar is delivered.
  std::function<void()> onAnyBar;

  void newTape()
  {
    tape.clear();
    _actions.clear();
    _ms = 0;
  }

  // ----- Orders on our side -----

  void take(OrderId id, double qty, SymbolId sym = A)
  {
    Order o = market(id, side, qty);
    o.symbol = sym;
    executor().submitOrder(o);
  }
  void rest(OrderId id, double qty, double price, SymbolId sym = A)
  {
    Order o = limit(id, side, qty, 0.0);
    o.price = Price::fromRaw(raw(price));
    o.symbol = sym;
    executor().submitOrder(o);
  }
  void stopAt(OrderId id, double qty, double trigger, SymbolId sym = A)
  {
    Order o = makeOrder(id, OrderType::STOP_MARKET, side, qty);
    o.triggerPrice = Price::fromRaw(raw(trigger));
    o.symbol = sym;
    executor().submitOrder(o);
  }

  // ----- The run -----

  Trail play(RunKind kind = RunKind::Run)
  {
    _log.clear();
    runAs(runner, kind, tape);
    return _log;
  }

  Trail fills(RunKind kind = RunKind::Run)
  {
    Trail lines = play(kind);
    std::erase_if(lines, [](const std::string& line)
                  { return line.find("FILLED") == std::string::npos; });
    return lines;
  }

  // The best prices of the simulator, ours first, 0 for an empty side.
  std::pair<double, double> best(SymbolId sym = A)
  {
    const Price bid = executor().bestBidPrice(sym);
    const Price ask = executor().bestAskPrice(sym);
    const auto shown = [this](Price p)
    { return p.raw() == 0 ? 0.0 : mirrored(p).toDouble(); };
    return side == Side::BUY ? std::pair{shown(bid), shown(ask)} : std::pair{shown(ask), shown(bid)};
  }

  SimulatedExecutor& executor()
  {
    SimulatedExecutor* venue = runner.simulatedExecutorOverride();
    return venue != nullptr ? *venue : runner.executor();
  }

  void onTrade(const TradeEvent&) override { act(); }
  void onBookUpdate(const BookUpdateEvent&) override { act(); }
  void onBar(const BarEvent&) override
  {
    if (onAnyBar)
    {
      onAnyBar();
    }
  }

  void onOrderEvent(const OrderEvent& ev) override
  {
    if (ev.status == OrderEventStatus::MARKET_POSITION_CHANGED)
    {
      return;
    }
    std::ostringstream line;
    line << now() << ": ";
    if (ev.status == OrderEventStatus::QUEUE_POSITION_UPDATED)
    {
      line << "AHEAD " << ev.order.id << ' ' << ev.queueAhead.toDouble() << '/'
           << ev.queueTotal.toDouble();
    }
    else
    {
      OrderEvent seen = ev;
      seen.fillPrice = mirrored(ev.fillPrice);
      line << describe(seen);
    }
    _log.push_back(line.str());
  }

  const Side side;
  BacktestRunner runner;
  Tape tape;

 private:
  Price mirrored(Price p) const
  {
    return side == Side::BUY ? p : Price::fromRaw(2 * Price::fromDouble(100.0).raw() - p.raw());
  }
  int64_t raw(double price) const { return mirrored(Price::fromDouble(price)).raw(); }

  RawLevels rawLevels(const Levels& levels) const
  {
    RawLevels out;
    for (const auto& [price, qty] : levels)
    {
      out.push_back({raw(price), Quantity::fromDouble(qty).raw()});
    }
    return out;
  }

  void book(replay::EventType type, const Levels& ours, const Levels& theirs, SymbolId sym)
  {
    const bool buys = side == Side::BUY;
    tape.push_back(bookRecord(type, ++_ms, sym, rawLevels(buys ? ours : theirs),
                              rawLevels(buys ? theirs : ours)));
  }

  int64_t now() { return msOf(runner.clock().nowNs().raw()); }

  void act()
  {
    if (const auto it = _actions.find(now()); it != _actions.end())
    {
      it->second();
    }
  }

  std::map<int64_t, std::function<void()>> _actions;
  int64_t _ms{0};
  Trail _log;
};

void onEitherSide(const std::function<void(Session&)>& test, QueueModel model = QueueModel::NONE)
{
  for (const Side side : kBothSides)
  {
    SCOPED_TRACE(side == Side::BUY ? "buy" : "sell");
    Session session(side, model);
    test(session);
  }
}

const Levels kBids = {{99.9, 1.0}, {99.8, 5.0}};
const Levels kAsks = {{100.1, 1.0}, {100.2, 5.0}};

}  // namespace

// ===== The book a delta leaves =====

TEST(RunnerBookDeltas, ADeltaLeavesTheLevelsItDoesNotName)
{
  onEitherSide(
      [](Session& s)
      {
        s.snapshot(kBids, kAsks);
        s.delta({{99.9, 2.0}}, {});
        s.then([&]
               {
                 EXPECT_EQ(s.best(), std::pair(99.9, 100.1));
                 s.take(1, 1.0); });

        EXPECT_EQ(s.fills(), (Trail{"2: FILLED 1 1@100.1 taker"}));
      });
}

// Every level is there, not the best one alone: 1 at 100.1 and 3 at 100.2.
TEST(RunnerBookDeltas, ATakerWalksTheWholeBookADeltaLeaves)
{
  onEitherSide(
      [](Session& s)
      {
        s.snapshot(kBids, kAsks);
        s.delta({{99.9, 2.0}}, {});
        s.then([&]
               { s.take(1, 4.0); });

        EXPECT_EQ(s.fills(), (Trail{"2: FILLED 1 4@100.175 taker"}));
      });
}

TEST(RunnerBookDeltas, ADeltaChangesTheSizeOfALevel)
{
  onEitherSide(
      [](Session& s)
      {
        s.snapshot(kBids, kAsks);
        s.delta({}, {{100.1, 3.0}});
        s.then([&]
               { s.take(1, 4.0); });

        EXPECT_EQ(s.fills(), (Trail{"2: FILLED 1 4@100.125 taker"}));
      });
}

TEST(RunnerBookDeltas, ADeltaAddsALevelInsideTheSpread)
{
  onEitherSide(
      [](Session& s)
      {
        s.snapshot(kBids, kAsks);
        s.delta({}, {{100.05, 1.0}});
        s.then([&]
               {
                 EXPECT_EQ(s.best(), std::pair(99.9, 100.05));
                 s.take(1, 2.0); });

        EXPECT_EQ(s.fills(), (Trail{"2: FILLED 1 2@100.075 taker"}));
      });
}

TEST(RunnerBookDeltas, AZeroQuantityRemovesTheBestLevel)
{
  onEitherSide(
      [](Session& s)
      {
        s.snapshot(kBids, kAsks);
        s.delta({}, {{100.1, 0.0}});
        s.then([&]
               {
                 EXPECT_EQ(s.best(), std::pair(99.9, 100.2));
                 s.take(1, 1.0); });

        EXPECT_EQ(s.fills(), (Trail{"2: FILLED 1 1@100.2 taker"}));
      });
}

// 4 against 1 + 5 lots at two levels is an average; with 100.2 gone the size
// past the last level pays that level.
TEST(RunnerBookDeltas, AZeroQuantityRemovesADeeperLevel)
{
  onEitherSide(
      [](Session& s)
      {
        s.snapshot(kBids, kAsks);
        s.delta({}, {{100.2, 0.0}});
        s.then([&]
               {
                 EXPECT_EQ(s.best(), std::pair(99.9, 100.1));
                 s.take(1, 4.0); });

        EXPECT_EQ(s.fills(), (Trail{"2: FILLED 1 4@100.1 taker"}));
      });
}

TEST(RunnerBookDeltas, ARemovalOfALevelThatIsNotThereChangesNothing)
{
  onEitherSide(
      [](Session& s)
      {
        s.snapshot(kBids, kAsks);
        s.delta({{99.7, 0.0}}, {{100.05, 0.0}, {100.3, 0.0}});
        s.then([&]
               {
                 EXPECT_EQ(s.best(), std::pair(99.9, 100.1));
                 s.take(1, 4.0); });

        EXPECT_EQ(s.fills(), (Trail{"2: FILLED 1 4@100.175 taker"}));
      });
}

TEST(RunnerBookDeltas, ASideMayBeEmptiedAndFilledAgain)
{
  onEitherSide(
      [](Session& s)
      {
        s.snapshot(kBids, kAsks);
        s.delta({}, {{100.1, 0.0}, {100.2, 0.0}});
        s.then([&]
               {
                 EXPECT_EQ(s.best(), std::pair(99.9, 0.0));
                 s.take(1, 1.0); });
        s.delta({{99.9, 2.0}}, {});
        s.delta({}, {{100.4, 2.0}});

        EXPECT_EQ(s.fills(), (Trail{"4: FILLED 1 1@100.4 taker"}));
        EXPECT_EQ(s.best(), std::pair(99.9, 100.4));
      });
}

TEST(RunnerBookDeltas, DeltasAddUp)
{
  onEitherSide(
      [](Session& s)
      {
        s.snapshot(kBids, kAsks);
        s.delta({}, {{100.1, 2.0}});
        s.delta({{99.9, 0.0}}, {});
        s.delta({}, {{100.3, 4.0}, {100.2, 2.0}});
        s.delta({{99.85, 3.0}}, {});
        s.then([&]
               {
                 EXPECT_EQ(s.best(), std::pair(99.85, 100.1));
                 s.take(1, 8.0); });

        // 2 at 100.1, 2 at 100.2, 4 at 100.3
        EXPECT_EQ(s.fills(), (Trail{"5: FILLED 1 8@100.225 taker"}));
      });
}

TEST(RunnerBookDeltas, ASnapshotReplacesWhatTheDeltasLeft)
{
  onEitherSide(
      [](Session& s)
      {
        s.snapshot(kBids, kAsks);
        s.delta({{99.95, 1.0}}, {{100.05, 1.0}});
        s.snapshot({{99.0, 1.0}}, {{101.0, 1.0}, {102.0, 1.0}});
        s.delta({{99.1, 1.0}}, {});
        s.then([&]
               {
                 EXPECT_EQ(s.best(), std::pair(99.1, 101.0));
                 s.take(1, 2.0); });

        EXPECT_EQ(s.fills(), (Trail{"4: FILLED 1 2@101.5 taker"}));
      });
}

// What a taker ate is shown again by the next update of the book, a delta that
// names another level or none at all included.
TEST(RunnerBookDeltas, ADeltaShowsAgainWhatATakerAte)
{
  for (const Levels& changed : {Levels{{99.9, 2.0}}, Levels{}})
  {
    SCOPED_TRACE(changed.empty() ? "empty delta" : "other level");
    onEitherSide(
        [&](Session& s)
        {
          s.snapshot(kBids, kAsks);
          s.then([&]
                 { s.take(1, 1.0); });
          s.delta(changed, {});
          s.then([&]
                 { s.take(2, 2.0); });

          EXPECT_EQ(s.fills(),
                    (Trail{"1: FILLED 1 1@100.1 taker", "2: FILLED 2 2@100.15 taker"}));
        });
  }
}

// ===== Orders that rest =====

TEST(RunnerBookDeltas, AnOrderFindsTheVolumeOfItsLevelAfterADelta)
{
  onEitherSide(
      [](Session& s)
      {
        s.snapshot(kBids, kAsks);
        s.delta({{99.9, 2.0}}, {});
        s.then([&]
               { s.rest(1, 1.0, 99.8); });
        s.print(99.8, 5.0);
        s.print(99.8, 1.0);

        EXPECT_EQ(s.play(), (Trail{"2: SUBMITTED 1", "2: ACCEPTED 1", "3: AHEAD 1 0/0",
                                   "4: FILLED 1 1@99.8 maker"}));
      },
      QueueModel::TOB);
}

TEST(RunnerBookDeltas, ADeltaMovesTheQueueOfTheLevelItNamesAlone)
{
  onEitherSide(
      [](Session& s)
      {
        s.snapshot(kBids, kAsks);
        s.then([&]
               {
                 s.rest(1, 1.0, 99.9);
                 s.rest(2, 1.0, 99.8); });
        s.delta({{99.8, 2.0}}, {});
        s.delta({}, {{100.1, 4.0}});
        s.delta({{99.9, 0.0}}, {});

        EXPECT_EQ(s.play(), (Trail{"1: SUBMITTED 1", "1: ACCEPTED 1", "1: SUBMITTED 2",
                                   "1: ACCEPTED 2", "2: AHEAD 2 2/2", "4: AHEAD 1 0/0"}));
      },
      QueueModel::TOB);
}

TEST(RunnerBookDeltas, AnOfferThatReachesARestingOrderFillsIt)
{
  onEitherSide(
      [](Session& s)
      {
        s.snapshot(kBids, kAsks);
        s.then([&]
               { s.rest(1, 1.0, 100.0); });
        s.delta({{99.9, 2.0}}, {});
        s.delta({}, {{100.0, 1.0}});

        EXPECT_EQ(s.fills(), (Trail{"3: FILLED 1 1@100 maker"}));
      });
}

TEST(RunnerBookDeltas, AStopThatFiresAfterADeltaTakesTheWholeBook)
{
  onEitherSide(
      [](Session& s)
      {
        s.snapshot(kBids, kAsks);
        s.then([&]
               { s.stopAt(1, 4.0, 100.0); });
        s.delta({{99.9, 2.0}}, {});
        s.print(100.0, 1.0);

        EXPECT_EQ(s.play(), (Trail{"1: SUBMITTED 1", "1: ACCEPTED 1", "1: PENDING_TRIGGER 1",
                                   "3: TRIGGERED 1", "3: FILLED 1 4@100.175 taker"}));
      });
}

// ===== Before the first snapshot =====

TEST(RunnerBookDeltas, DeltasBeforeTheFirstSnapshotDoNotReachTheSimulator)
{
  onEitherSide(
      [](Session& s)
      {
        s.delta({{99.9, 1.0}}, {{100.1, 1.0}});
        s.then([&]
               {
                 EXPECT_EQ(s.best(), std::pair(0.0, 0.0));
                 s.take(1, 1.0); });
        s.delta({{99.9, 1.0}}, {{100.1, 2.0}});
        s.then([&]
               { EXPECT_EQ(s.best(), std::pair(0.0, 0.0)); });
        s.snapshot({{99.0, 1.0}}, {{101.0, 1.0}, {102.0, 1.0}});
        s.delta({{99.1, 1.0}}, {});
        s.then([&]
               { s.take(2, 2.0); });

        // Neither level of the first two records is in the book of the fourth.
        EXPECT_EQ(s.fills(),
                  (Trail{"3: FILLED 1 1@101 taker", "4: FILLED 2 2@101.5 taker"}));
      });
}

TEST(RunnerBookDeltas, ATapeOfDeltasAloneShowsNoBook)
{
  onEitherSide(
      [](Session& s)
      {
        s.delta({{99.9, 1.0}}, {{100.1, 1.0}});
        s.then([&]
               { s.take(1, 1.0); });
        s.delta({{99.8, 1.0}}, {{100.2, 1.0}});
        s.print(100.0, 1.0);

        // The trade is the first price the simulator hears of.
        EXPECT_EQ(s.fills(), (Trail{"3: FILLED 1 1@100 taker"}));
        EXPECT_EQ(s.runner.state().bookUpdateCount, 2u);
      });
}

TEST(RunnerBookDeltas, ATopOfBookIsNotASnapshotForDeltas)
{
  onEitherSide(
      [](Session& s)
      {
        s.top({{99.0, 1.0}}, {{101.0, 1.0}});
        s.delta({{99.9, 1.0}}, {{100.1, 1.0}});
        s.then([&]
               {
                 EXPECT_EQ(s.best(), std::pair(99.0, 101.0));
                 s.take(1, 1.0); });

        EXPECT_EQ(s.fills(), (Trail{"2: FILLED 1 1@101 taker"}));
      });
}

// ===== Top of book between deltas =====

TEST(RunnerBookDeltas, ATopOfBookMovesTheTouchAndNotTheBookOfTheDeltas)
{
  onEitherSide(
      [](Session& s)
      {
        s.snapshot(kBids, kAsks);
        s.top({{99.95, 2.0}}, {{100.05, 2.0}});
        s.then([&]
               {
                 EXPECT_EQ(s.best(), std::pair(99.95, 100.05));
                 s.take(1, 1.0); });
        s.delta({}, {{100.2, 6.0}});
        s.then([&]
               {
                 EXPECT_EQ(s.best(), std::pair(99.9, 100.1));
                 s.take(2, 4.0); });

        EXPECT_EQ(s.fills(),
                  (Trail{"2: FILLED 1 1@100.05 taker", "3: FILLED 2 4@100.175 taker"}));
      });
}

// The frame says the levels in front of it are gone; the record after it is
// the whole book again.
TEST(RunnerBookDeltas, ATopOfBookBehindTheBestLevelsDoesNotRemoveThem)
{
  onEitherSide(
      [](Session& s)
      {
        s.snapshot(kBids, kAsks);
        s.top({{99.8, 3.0}}, {{100.2, 3.0}});
        s.delta({{99.7, 1.0}}, {});
        s.then([&]
               {
                 EXPECT_EQ(s.best(), std::pair(99.9, 100.1));
                 s.take(1, 2.0); });

        EXPECT_EQ(s.fills(), (Trail{"3: FILLED 1 2@100.15 taker"}));
      });
}

// ===== Empty sides =====

TEST(RunnerBookDeltas, ATopOfBookWithoutASideEmptiesTheTouchOfThatSide)
{
  onEitherSide(
      [](Session& s)
      {
        s.snapshot(kBids, kAsks);
        s.top({{99.95, 2.0}}, {});
        s.then([&]
               { EXPECT_EQ(s.best(), std::pair(99.95, 0.0)); });
        s.top({}, {{100.05, 2.0}});
        s.then([&]
               { EXPECT_EQ(s.best(), std::pair(0.0, 100.05)); });
        s.top({}, {});
        s.then([&]
               { EXPECT_EQ(s.best(), std::pair(0.0, 0.0)); });
        s.play();
      });
}

TEST(RunnerBookDeltas, ASnapshotWithoutLevelsEmptiesTheBook)
{
  onEitherSide(
      [](Session& s)
      {
        s.snapshot(kBids, kAsks);
        s.snapshot({}, {});
        s.then([&]
               { EXPECT_EQ(s.best(), std::pair(0.0, 0.0)); });
        s.play();
      });
}

// ===== What everybody else gets =====

TEST(RunnerBookDeltas, RecordsAreHandedOnAsTheyAreOnTheTape)
{
  const auto typeOf = [](BookUpdateType type)
  {
    return type == BookUpdateType::SNAPSHOT ? "snapshot"
           : type == BookUpdateType::DELTA  ? "delta"
                                            : "top";
  };
  const auto describeSides = [](const auto& bids, const auto& asks, auto&& price, auto&& qty)
  {
    std::ostringstream out;
    for (const auto* side : {&bids, &asks})
    {
      out << " |";
      for (const auto& level : *side)
      {
        out << ' ' << price(level).toDouble() << 'x' << qty(level).toDouble();
      }
    }
    return out.str();
  };
  const auto ofUpdate = [&](const BookUpdateEvent& ev)
  {
    return std::string(typeOf(ev.update.type)) +
           describeSides(
               ev.update.bids, ev.update.asks, [](const BookLevel& l)
               { return l.price; },
               [](const BookLevel& l)
               { return l.quantity; });
  };
  const auto ofRecord = [&](const replay::ReplayEvent& ev)
  {
    const char* type = ev.type == replay::EventType::BookSnapshot ? "snapshot"
                       : ev.type == replay::EventType::BookDelta  ? "delta"
                                                                  : "top";
    return type + describeSides(
                      ev.bids, ev.asks, [](const replay::BookLevel& l)
                      { return Price::fromRaw(l.price_raw); },
                      [](const replay::BookLevel& l)
                      { return Quantity::fromRaw(l.qty_raw); });
  };

  struct Strategy : IStrategy
  {
    SubscriberId id() const override { return 7; }
    void start() override {}
    void stop() override {}
    void onBookUpdate(const BookUpdateEvent& ev) override { seen(ev); }
    std::function<void(const BookUpdateEvent&)> seen;
  };
  struct Subscriber : IMarketDataSubscriber
  {
    SubscriberId id() const override { return 8; }
    void onBookUpdate(const BookUpdateEvent& ev) override { seen(ev); }
    std::function<void(const BookUpdateEvent&)> seen;
  };

  Session s;
  s.delta({{99.0, 1.0}}, {});
  s.snapshot(kBids, kAsks);
  s.delta({{99.9, 2.0}}, {});
  s.delta({}, {{100.2, 0.0}, {100.1, 3.0}});
  s.delta({}, {});
  s.top({{99.95, 2.0}}, {{100.05, 2.0}});
  s.delta({{99.9, 0.0}}, {{100.3, 1.0}});
  const Trail written = {"delta | 99x1 |",
                         "snapshot | 99.9x1 99.8x5 | 100.1x1 100.2x5",
                         "delta | 99.9x2 |",
                         "delta | | 100.2x0 100.1x3",
                         "delta | |",
                         "top | 99.95x2 | 100.05x2",
                         "delta | 99.9x0 | 100.3x1"};

  for (const RunKind kind : {RunKind::Run, RunKind::Tape, RunKind::Tapes, RunKind::Interactive})
  {
    SCOPED_TRACE(nameOf(kind));
    Trail toStrategy;
    Trail toSubscriber;
    Trail toCallback;
    Strategy strategy;
    strategy.seen = [&](const BookUpdateEvent& ev)
    { toStrategy.push_back(ofUpdate(ev)); };
    Subscriber subscriber;
    subscriber.seen = [&](const BookUpdateEvent& ev)
    { toSubscriber.push_back(ofUpdate(ev)); };

    BacktestRunner runner;
    runner.setStrategy(&strategy);
    runner.addMarketDataSubscriber(&subscriber);
    runner.setEventCallback([&](const replay::ReplayEvent& ev, const BacktestState&)
                            { toCallback.push_back(ofRecord(ev)); });
    runAs(runner, kind, s.tape);

    EXPECT_EQ(toStrategy, written);
    EXPECT_EQ(toSubscriber, written);
    EXPECT_EQ(toCallback, written);
    EXPECT_EQ(runner.state().bookUpdateCount, 7u);
  }
}

// ===== Two symbols, two runs, every way to run a tape =====

TEST(RunnerBookDeltas, EverySymbolHasABookOfItsOwn)
{
  onEitherSide(
      [](Session& s)
      {
        s.snapshot(kBids, kAsks, A);
        s.delta({{99.9, 1.0}}, {{100.1, 1.0}}, B);
        s.then([&]
               { EXPECT_EQ(s.best(B), std::pair(0.0, 0.0)); });
        s.snapshot({{99.5, 1.0}}, {{100.5, 1.0}, {100.8, 1.0}}, B);
        s.delta({}, {{100.1, 0.0}}, A);
        s.delta({}, {{100.5, 2.0}}, B);
        s.then([&]
               {
                 EXPECT_EQ(s.best(A), std::pair(99.9, 100.2));
                 EXPECT_EQ(s.best(B), std::pair(99.5, 100.5));
                 s.take(1, 1.0, A);
                 s.take(2, 3.0, B); });

        EXPECT_EQ(s.fills(),
                  (Trail{"5: FILLED 1 1@100.2 taker", "5: FILLED 2 3@100.6 taker"}));
      });
}

TEST(RunnerBookDeltas, ASecondRunStartsFromNothing)
{
  onEitherSide(
      [](Session& s)
      {
        s.snapshot(kBids, kAsks);
        s.delta({{99.9, 2.0}}, {});
        s.then([&]
               { s.take(1, 1.0); });
        const Trail first = s.fills();
        EXPECT_EQ(first, (Trail{"2: FILLED 1 1@100.1 taker"}));
        EXPECT_EQ(s.fills(), first);

        s.newTape();
        s.delta({{99.9, 3.0}}, {});
        s.then([&]
               {
                 EXPECT_EQ(s.best(), std::pair(0.0, 0.0));
                 s.take(1, 1.0); });
        s.snapshot({{99.0, 1.0}}, {{101.0, 1.0}, {102.0, 1.0}});
        s.then([&]
               { s.take(2, 1.0); });

        EXPECT_EQ(s.fills(), (Trail{"2: FILLED 1 1@101 taker", "2: FILLED 2 1@102 taker"}));
      });
}

TEST(RunnerBookDeltas, EveryRunOfATapeKeepsTheBook)
{
  for (const RunKind kind : {RunKind::Run, RunKind::Tape, RunKind::Tapes, RunKind::Interactive})
  {
    SCOPED_TRACE(nameOf(kind));
    onEitherSide(
        [&](Session& s)
        {
          s.snapshot(kBids, kAsks);
          s.delta({{99.9, 2.0}}, {});
          s.then([&]
                 {
                   EXPECT_EQ(s.best(), std::pair(99.9, 100.1));
                   s.take(1, 4.0); });

          EXPECT_EQ(s.fills(kind), (Trail{"2: FILLED 1 4@100.175 taker"}));
        });
  }
}

// The order of a bar callback goes out with the trade that closed the bar.
TEST(RunnerBookDeltas, BarsOnTicksMatchAgainstTheWholeBook)
{
  onEitherSide(
      [](Session& s)
      {
        s.snapshot(kBids, kAsks);
        s.print(99.9, 0.5);
        s.delta({{99.9, 2.0}}, {});
        s.skipTo(1500);
        s.print(99.9, 0.5);
        s.onAnyBar = [&]
        {
          EXPECT_EQ(s.best(), std::pair(99.9, 100.1));
          s.take(1, 4.0); };

        EXPECT_EQ(s.fills(RunKind::BarsOnTicks), (Trail{"1500: FILLED 1 4@100.175 taker"}));
      });
}

TEST(RunnerBookDeltas, AnExecutorOfTheCallerGetsTheWholeBookToo)
{
  onEitherSide(
      [](Session& s)
      {
        SimulatedClock clock;
        SimulatedExecutor venue(clock);
        s.runner.setSimulatedExecutor(&venue, &clock);
        s.delta({{99.0, 1.0}}, {{101.0, 1.0}});
        s.then([&]
               { EXPECT_EQ(s.best(), std::pair(0.0, 0.0)); });
        s.snapshot(kBids, kAsks);
        s.delta({{99.9, 2.0}}, {});
        s.then([&]
               {
                 EXPECT_EQ(s.best(), std::pair(99.9, 100.1));
                 s.take(1, 4.0); });

        EXPECT_EQ(s.fills(), (Trail{"3: FILLED 1 4@100.175 taker"}));
      });
}

// ===== While the venue is silent =====

// The simulator does not hear a delta of an outage, but the first one after it
// leaves the book the venue has by then.
TEST(RunnerBookDeltas, ADeltaOfAnOutageIsInTheBookAfterIt)
{
  for (const OutageType type : {OutageType::StaleBook, OutageType::Total})
  {
    SCOPED_TRACE(type == OutageType::Total ? "venue down" : "book feed down");
    onEitherSide(
        [&](Session& s)
        {
          VenueAvailability venue;
          venue.scheduleOutageEx(kT0 + 2 * kMsNs, kMsNs, type, OnOutage::HOLD);
          s.runner.executor().setVenueAvailability(&venue);
          s.snapshot(kBids, kAsks);
          s.delta({}, {{100.1, 0.0}, {100.2, 1.0}, {100.3, 1.0}});
          s.delta({{99.9, 2.0}}, {});
          s.then([&]
                 {
                   EXPECT_EQ(s.best(), std::pair(99.9, 100.2));
                   s.take(1, 2.0); });

          EXPECT_EQ(s.fills(), (Trail{"3: FILLED 1 2@100.25 taker"}));
        });
  }
}

TEST(RunnerBookDeltas, ASnapshotOfAnOutageIsTheBaseOfTheDeltasAfterIt)
{
  onEitherSide(
      [](Session& s)
      {
        VenueAvailability venue;
        venue.scheduleOutage(kT0, 2 * kMsNs, OnOutage::HOLD);
        s.runner.executor().setVenueAvailability(&venue);
        s.snapshot(kBids, kAsks);
        s.delta({{99.9, 2.0}}, {});
        s.then([&]
               { s.take(1, 4.0); });

        EXPECT_EQ(s.fills(), (Trail{"2: FILLED 1 4@100.175 taker"}));
      });
}

// ===== The same market written both ways =====

namespace
{

// A made-up market, every update of the book written as a delta and as a full
// snapshot, and what a trader does after some of its records.
struct TwoTapes
{
  Tape deltas;
  Tape snapshots;
  std::map<int64_t, std::function<void(SimulatedExecutor&)>> actions;  // by ms
};

struct MarketOptions
{
  uint64_t seed{1};
  size_t records{4000};
  std::vector<SymbolId> symbols{A};
  bool tops{false};
};

class MadeUpMarket
{
 public:
  explicit MadeUpMarket(const MarketOptions& options) : _options(options), _rng(options.seed) {}

  TwoTapes make()
  {
    for (const SymbolId sym : _options.symbols)
    {
      Book& book = _books[sym];
      for (int64_t i = 0; i < 12; ++i)
      {
        book.bids[9'999 - i] = lots();
        book.asks[10'001 + i] = lots();
      }
      writeBook(sym);
    }
    while (_tapes.deltas.size() < _options.records)
    {
      const SymbolId sym = _options.symbols[roll(_options.symbols.size())];
      const uint64_t what = roll(100);
      if (what < 35)
      {
        writeTrade(sym);
      }
      else if (what < 45 && _options.tops)
      {
        writeTop(sym);
      }
      else
      {
        change(_books[sym], what);
        writeBook(sym);
      }
      trade(sym);
    }
    return std::move(_tapes);
  }

 private:
  struct Book
  {
    std::map<int64_t, int64_t> bids;  // cents -> raw quantity
    std::map<int64_t, int64_t> asks;
    int64_t bestBid() const { return bids.rbegin()->first; }
    int64_t bestAsk() const { return asks.begin()->first; }
  };

  static constexpr int64_t kTickRaw = 1'000'000;  // 0.01
  static constexpr int64_t kLotRaw = 10'000'000;  // 0.1

  uint64_t roll(uint64_t n) { return _rng() % n; }
  int64_t lots() { return static_cast<int64_t>(1 + roll(40)) * kLotRaw; }

  void change(Book& book, uint64_t what)
  {
    if (what < 50)
    {
      return;  // reported again as it is
    }
    if (what < 60)
    {
      // The market moves by a few ticks and takes the levels in its way.
      const int64_t by = static_cast<int64_t>(1 + roll(3));
      if (roll(2) == 0)
      {
        const int64_t bid = book.bestAsk() + by - 1;
        book.asks.erase(book.asks.begin(), book.asks.upper_bound(bid));
        book.bids[bid] = lots();
      }
      else
      {
        const int64_t ask = book.bestBid() - by + 1;
        book.bids.erase(book.bids.lower_bound(ask), book.bids.end());
        book.asks[ask] = lots();
      }
    }
    else
    {
      for (uint64_t n = 1 + roll(4); n > 0; --n)
      {
        const bool bid = roll(2) == 0;
        const auto away = static_cast<int64_t>(roll(12));
        if (bid)
        {
          set(book.bids, std::min(book.bestBid() + 1, book.bestAsk() - 1) - away);
        }
        else
        {
          set(book.asks, std::max(book.bestAsk() - 1, book.bestBid() + 1) + away);
        }
      }
    }
    // Neither side runs dry, and none grows without end.
    while (book.bids.size() < 6)
    {
      book.bids[(book.bids.empty() ? book.bestAsk() - 1 : book.bids.begin()->first) - 1] = lots();
    }
    while (book.asks.size() < 6)
    {
      book.asks[(book.asks.empty() ? book.bestBid() + 1 : book.asks.rbegin()->first) + 1] = lots();
    }
    while (book.bids.size() > 20)
    {
      book.bids.erase(book.bids.begin());
    }
    while (book.asks.size() > 20)
    {
      book.asks.erase(std::prev(book.asks.end()));
    }
  }

  void set(std::map<int64_t, int64_t>& side, int64_t cents)
  {
    if (roll(3) == 0 && side.size() > 6)
    {
      side.erase(cents);
      return;
    }
    side[cents] = lots();
  }

  void writeBook(SymbolId sym)
  {
    const Book& book = _books[sym];
    RawLevels bids;
    RawLevels asks;
    for (auto it = book.bids.rbegin(); it != book.bids.rend(); ++it)
    {
      bids.push_back({it->first * kTickRaw, it->second});
    }
    for (const auto& [cents, qty] : book.asks)
    {
      asks.push_back({cents * kTickRaw, qty});
    }
    auto written = _encoder.encode(sym, bids, asks);
    shuffle(written.bids, written.is_delta);
    shuffle(written.asks, written.is_delta);
    ++_ms;
    _tapes.deltas.push_back(bookRecord(
        written.is_delta ? replay::EventType::BookDelta : replay::EventType::BookSnapshot, _ms,
        sym, written.bids, written.asks));
    _tapes.snapshots.push_back(
        bookRecord(replay::EventType::BookSnapshot, _ms, sym, bids, asks));
  }

  // The levels of a delta come in no order.
  void shuffle(RawLevels& levels, bool isDelta)
  {
    for (size_t i = levels.size(); isDelta && i > 1; --i)
    {
      std::swap(levels[i - 1], levels[roll(i)]);
    }
  }

  void writeBoth(const replay::ReplayEvent& ev)
  {
    _tapes.deltas.push_back(ev);
    _tapes.snapshots.push_back(ev);
  }

  void writeTrade(SymbolId sym)
  {
    const Book& book = _books[sym];
    const bool sells = roll(2) == 0;
    const auto through = static_cast<int64_t>(roll(8) == 0);
    const int64_t cents = sells ? book.bestBid() - through : book.bestAsk() + through;
    writeBoth(tradeRecord(++_ms, sym, cents * kTickRaw, lots(), sells ? Side::SELL : Side::BUY));
  }

  void writeTop(SymbolId sym)
  {
    const Book& book = _books[sym];
    // Another quantity than the depth has, sometimes one level further in.
    const int64_t bid = book.bestBid() - static_cast<int64_t>(roll(2));
    const int64_t ask = book.bestAsk() + static_cast<int64_t>(roll(2));
    writeBoth(bookRecord(replay::EventType::BookTop, ++_ms, sym, {{bid * kTickRaw, lots()}},
                         {{ask * kTickRaw, lots()}}));
  }

  // Sends a request after about one record of six.
  void trade(SymbolId sym)
  {
    if (roll(6) != 0)
    {
      return;
    }
    const Book& book = _books[sym];
    const Side side = roll(2) == 0 ? Side::BUY : Side::SELL;
    const auto away = static_cast<int64_t>(roll(5));
    const int64_t behind = side == Side::BUY ? book.bestBid() - away : book.bestAsk() + away;
    const int64_t beyond = side == Side::BUY ? book.bestAsk() + away : book.bestBid() - away;
    const uint64_t what = roll(10);

    Order o = makeOrder(_sent + 1, OrderType::LIMIT, side, 0.0);
    o.symbol = sym;
    o.quantity = Quantity::fromRaw(lots());
    o.price = Price::fromRaw(behind * kTickRaw);
    if (what < 2 && _sent > 0)
    {
      const OrderId old = recent();
      _tapes.actions[_ms] = [old](SimulatedExecutor& exec)
      { exec.cancelOrder(old); };
      return;
    }
    ++_sent;
    if (what == 2 && _sent > 1)
    {
      const OrderId old = recent();
      _tapes.actions[_ms] = [old, o](SimulatedExecutor& exec)
      { exec.replaceOrder(old, o); };
      return;
    }
    if (what == 3)
    {
      o.type = OrderType::MARKET;
      o.price = Price{};
      o.quantity = Quantity::fromRaw(3 * o.quantity.raw());
    }
    else if (what == 4)
    {
      o.type = OrderType::STOP_MARKET;
      o.price = Price{};
      o.triggerPrice = Price::fromRaw(beyond * kTickRaw);
    }
    else if (what == 5)
    {
      o.type = OrderType::ICEBERG;
      o.visibleQuantity = Quantity::fromRaw(3 * kLotRaw);
      o.quantity = Quantity::fromRaw(o.quantity.raw() + 3 * kLotRaw);
    }
    else if (what == 6)
    {
      o.timeInForce = TimeInForce::IOC;
      o.price = Price::fromRaw(beyond * kTickRaw);
    }
    _tapes.actions[_ms] = [o](SimulatedExecutor& exec)
    { exec.submitOrder(o); };
  }

  OrderId recent() { return _sent - roll(std::min<uint64_t>(_sent, 8)); }

  MarketOptions _options;
  std::mt19937_64 _rng;
  std::map<SymbolId, Book> _books;
  replay::DeltaBookEncoder _encoder{UINT32_MAX};
  TwoTapes _tapes;
  int64_t _ms{0};
  OrderId _sent{0};
};

struct Outcome
{
  Trail events;
  double equity{0.0};
  size_t makerFills{0};
  size_t takerFills{0};
  size_t queueMoves{0};
};

// Everything the executor reports, to the raw unit.
class Trader : public IMarketDataSubscriber, public IOrderExecutionListener
{
 public:
  Trader(BacktestRunner& runner, const TwoTapes& tapes)
      : IOrderExecutionListener(2), _runner(runner), _tapes(tapes)
  {
  }

  SubscriberId id() const override { return 1; }
  void onTrade(const TradeEvent&) override { act(); }
  void onBookUpdate(const BookUpdateEvent&) override { act(); }

  void onOrderEvent(const OrderEvent& ev) override
  {
    outcome.makerFills += ev.fillQty.raw() > 0 && ev.isMaker;
    outcome.takerFills += ev.fillQty.raw() > 0 && !ev.isMaker;
    outcome.queueMoves += ev.status == OrderEventStatus::QUEUE_POSITION_UPDATED;
    std::ostringstream line;
    line << now() << ": status " << static_cast<int>(ev.status) << ' ' << describe(ev) << " fill "
         << ev.fillQty.raw() << '@' << ev.fillPrice.raw() << " done "
         << ev.order.filledQuantity.raw() << " ahead " << ev.queueAhead.raw() << '/'
         << ev.queueTotal.raw() << " place " << static_cast<int>(ev.marketPosition) << ' '
         << ev.distanceToBestTicks;
    outcome.events.push_back(line.str());
  }

  Outcome outcome;

 private:
  int64_t now() { return msOf(_runner.clock().nowNs().raw()); }
  void act()
  {
    if (const auto it = _tapes.actions.find(now()); it != _tapes.actions.end())
    {
      it->second(_runner.executor());
    }
  }

  BacktestRunner& _runner;
  const TwoTapes& _tapes;
};

Outcome playedOn(const Tape& tape, const TwoTapes& tapes, QueueModel model,
                 VenueAvailability venue = {})
{
  BacktestRunner runner(configOf(model));
  runner.executor().setVenueAvailability(&venue);
  Trader trader(runner, tapes);
  runner.addMarketDataSubscriber(&trader);
  runner.addExecutionListener(&trader);
  TapeReader reader(tape);
  trader.outcome.equity = runner.run(reader).computeStats().finalEquity;
  return trader.outcome;
}

// The first line where the two differ, nothing when they are the same.
std::string firstDifference(const Trail& got, const Trail& want)
{
  for (size_t i = 0; i < std::max(got.size(), want.size()); ++i)
  {
    const std::string a = i < got.size() ? got[i] : "(end)";
    const std::string b = i < want.size() ? want[i] : "(end)";
    if (a != b)
    {
      return "line " + std::to_string(i) + "\n  deltas:    " + a + "\n  snapshots: " + b;
    }
  }
  return "";
}

void expectSameOutcome(const MarketOptions& options, const VenueAvailability& venue = {})
{
  const TwoTapes tapes = MadeUpMarket(options).make();
  for (const QueueModel model : kEveryModel)
  {
    SCOPED_TRACE(std::string(modelName(model)) + ", seed " + std::to_string(options.seed));
    const Outcome want = playedOn(tapes.snapshots, tapes, model, venue);
    const Outcome got = playedOn(tapes.deltas, tapes, model, venue);

    // The market gives the trader enough to do.
    EXPECT_GT(want.makerFills, 100u);
    EXPECT_GT(want.takerFills, 100u);
    if (model != QueueModel::NONE)
    {
      EXPECT_GT(want.queueMoves, 100u);
    }

    EXPECT_EQ(firstDifference(got.events, want.events), "");
    EXPECT_EQ(got.equity, want.equity);
  }
}

}  // namespace

TEST(RunnerBookDeltas, ATapeOfDeltasPlaysLikeTheTapeOfFullSnapshots)
{
  for (const uint64_t seed : {1, 2, 3})
  {
    expectSameOutcome({.seed = seed});
  }
}

TEST(RunnerBookDeltas, WithTopOfBookRecordsBetweenTheDeltasTooItPlaysTheSame)
{
  for (const uint64_t seed : {4, 5})
  {
    expectSameOutcome({.seed = seed, .tops = true});
  }
}

TEST(RunnerBookDeltas, WithTwoSymbolsItPlaysTheSame)
{
  expectSameOutcome({.seed = 6, .records = 6000, .symbols = {A, B}});
}

TEST(RunnerBookDeltas, WithOutagesItPlaysTheSame)
{
  VenueAvailability venue;
  venue.scheduleOutageEx(kT0 + 500 * kMsNs, 300 * kMsNs, OutageType::StaleBook, OnOutage::HOLD);
  venue.scheduleOutage(kT0 + 1500 * kMsNs, 200 * kMsNs, OnOutage::HOLD);
  venue.scheduleOutage(kT0 + 2500 * kMsNs, 100 * kMsNs, OnOutage::CANCEL_ALL);
  expectSameOutcome({.seed = 7}, venue);
}

// ===== DeltaBookReplayer =====

TEST(RunnerBookDeltas, TheReplayerRebuildsEveryBookBestLevelFirst)
{
  const TwoTapes tapes =
      MadeUpMarket({.seed = 8, .records = 6000, .symbols = {A, B}}).make();
  const auto pairs = [](const RawLevels& levels)
  {
    std::vector<std::pair<int64_t, int64_t>> out;
    for (const auto& level : levels)
    {
      out.emplace_back(level.price_raw, level.qty_raw);
    }
    return out;
  };

  replay::DeltaBookReplayer replayer;
  size_t deltas = 0;
  for (size_t i = 0; i < tapes.deltas.size(); ++i)
  {
    const auto& ev = tapes.deltas[i];
    if (ev.type == replay::EventType::Trade)
    {
      continue;
    }
    deltas += ev.type == replay::EventType::BookDelta;
    const auto book =
        replayer.apply(ev.book_header.type, ev.book_header.symbol_id, ev.bids, ev.asks);
    ASSERT_TRUE(book.anchored);
    ASSERT_EQ(pairs(book.bids), pairs(tapes.snapshots[i].bids)) << "record " << i;
    ASSERT_EQ(pairs(book.asks), pairs(tapes.snapshots[i].asks)) << "record " << i;
  }
  EXPECT_GT(deltas, 3000u);
}

TEST(RunnerBookDeltas, TheReplayerTakesTheLastWordOnALevelNamedTwice)
{
  replay::DeltaBookReplayer replayer;
  replayer.apply(0, A, {{100, 1}, {99, 2}}, {{101, 1}});
  const auto book = replayer.apply(1, A, {{99, 0}, {98, 5}, {99, 7}, {100, 3}, {100, 0}},
                                   {{102, 4}, {102, 6}});

  ASSERT_EQ(book.bids.size(), 2u);
  EXPECT_EQ(book.bids[0].price_raw, 99);
  EXPECT_EQ(book.bids[0].qty_raw, 7);
  EXPECT_EQ(book.bids[1].price_raw, 98);
  EXPECT_EQ(book.bids[1].qty_raw, 5);
  ASSERT_EQ(book.asks.size(), 2u);
  EXPECT_EQ(book.asks[0].price_raw, 101);
  EXPECT_EQ(book.asks[1].price_raw, 102);
  EXPECT_EQ(book.asks[1].qty_raw, 6);
}

// ===== The book of a strategy =====

namespace
{

// The touch of the context's book, its depth, and the quantity of the level that
// has been in the book the longest.
struct ContextBook
{
  int64_t bidRaw{0};
  int64_t askRaw{0};
  size_t bids{0};
  size_t asks{0};
  int64_t oldestQtyRaw{0};

  bool operator==(const ContextBook&) const = default;
};

void PrintTo(const ContextBook& book, std::ostream* os)
{
  *os << "bid " << book.bidRaw << ", ask " << book.askRaw << ", " << book.bids << " bids, "
      << book.asks << " asks, oldest " << book.oldestQtyRaw;
}

class ContextBookLog : public Strategy
{
 public:
  ContextBookLog(SymbolId symbol, const SymbolRegistry& registry, Price oldest)
      : Strategy(1, symbol, registry), _oldest(oldest)
  {
  }

  std::vector<ContextBook> seen;

 protected:
  void onSymbolBook(SymbolContext& ctx, const BookUpdateEvent&) override
  {
    seen.push_back({ctx.book.bestBid().value_or(Price{}).raw(),
                    ctx.book.bestAsk().value_or(Price{}).raw(), ctx.book.getBidLevels(100000).size(),
                    ctx.book.getAskLevels(100000).size(), ctx.book.bidAtPrice(_oldest).raw()});
  }

 private:
  Price _oldest;
};

}  // namespace

// 60 levels of a side, 20 ticks apart, are more than twice as wide as the window of
// a context's book. The market walks away from them, jumps, comes back, and is sent
// anew, and the strategy reads the book that the tape describes at every record.
TEST(RunnerBookDeltas, TheBookOfAContextShowsTheTouchOfADeepTape)
{
  constexpr int64_t kTickRaw = 1000000;  // 0.01
  constexpr int64_t kStart = 1000000;    // 10000.00
  constexpr int64_t kStep = 20;
  constexpr int64_t kLevels = 60;
  constexpr int64_t kOldest = kStart - kStep * (kLevels - 1);

  SymbolRegistry registry;
  SymbolInfo info;
  info.exchange = "test";
  info.symbol = "DEEP";
  info.type = InstrumentType::Spot;
  info.tickSize = Price::fromRaw(kTickRaw);
  const SymbolId symbol = registry.registerSymbol(info);

  Tape tape;
  std::map<int64_t, int64_t> bids;
  std::map<int64_t, int64_t> asks;
  std::vector<ContextBook> want;
  // Each side of a record as ticks and quantities.
  using Side = std::vector<std::pair<int64_t, int64_t>>;
  const auto record = [&](replay::EventType type, const Side& bidLevels, const Side& askLevels)
  {
    if (type == replay::EventType::BookSnapshot)
    {
      bids.clear();
      asks.clear();
    }
    const auto put = [&](std::map<int64_t, int64_t>& side, const Side& levels)
    {
      RawLevels raw;
      for (const auto& [tick, qty] : levels)
      {
        raw.push_back({tick * kTickRaw, qty});
        if (qty == 0)
        {
          side.erase(tick);
        }
        else
        {
          side[tick] = qty;
        }
      }
      return raw;
    };
    RawLevels rawBids = put(bids, bidLevels);
    RawLevels rawAsks = put(asks, askLevels);
    tape.push_back(bookRecord(type, static_cast<int64_t>(tape.size()), symbol, std::move(rawBids),
                              std::move(rawAsks)));
    const auto oldest = bids.find(kOldest);
    want.push_back({bids.rbegin()->first * kTickRaw, asks.begin()->first * kTickRaw, bids.size(),
                    asks.size(), oldest == bids.end() ? 0 : oldest->second});
  };
  const auto snapshotAt = [&](int64_t bid)
  {
    Side bidLevels;
    Side askLevels;
    for (int64_t i = 0; i < kLevels; ++i)
    {
      bidLevels.push_back({bid - i * kStep, 100 + i});
      askLevels.push_back({bid + 1 + i * kStep, 200 + i});
    }
    record(replay::EventType::BookSnapshot, bidLevels, askLevels);
  };
  // The asks that the market passes go, and it leaves its bids behind.
  const auto moveTo = [&](int64_t bid)
  {
    Side bidLevels{{bid, 300}};
    Side askLevels{{bid + 1, 400}};
    for (const auto& [tick, qty] : bids)
    {
      if (tick > bid)
      {
        bidLevels.push_back({tick, 0});
      }
    }
    for (const auto& [tick, qty] : asks)
    {
      if (tick <= bid)
      {
        askLevels.push_back({tick, 0});
      }
    }
    record(replay::EventType::BookDelta, bidLevels, askLevels);
  };

  snapshotAt(kStart);
  for (int64_t i = 1; i <= 100; ++i)
  {
    moveTo(kStart + 30 * i);
  }
  moveTo(kStart + 50000);
  moveTo(kStart + 7);
  snapshotAt(kStart + 90000);
  for (int64_t i = 1; i <= 100; ++i)
  {
    moveTo(kStart + 90000 - 30 * i);
  }

  ContextBookLog strategy(symbol, registry, Price::fromRaw(kOldest * kTickRaw));
  BacktestRunner runner;
  runner.setStrategy(&strategy);
  TapeReader reader(tape);
  runner.run(reader);

  ASSERT_EQ(strategy.seen.size(), want.size());
  for (size_t i = 0; i < want.size(); ++i)
  {
    ASSERT_EQ(strategy.seen[i], want[i]) << "record " << i;
  }
}
