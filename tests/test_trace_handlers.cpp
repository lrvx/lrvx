/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/execution/bus/order_execution_bus.h"
#include "lrvx/execution/events/order_event.h"
#include "lrvx/run/trace_handlers.h"
#include "lrvx/run/trace_reader.h"

#include "support/captured_log.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace
{

class CountingSignalSink : public lrvx::ISignalHandler
{
 public:
  int count = 0;
  void onSignal(const lrvx::Signal&) override { ++count; }
};

class CountingExecutionSink : public lrvx::IOrderExecutionListener
{
 public:
  using lrvx::IOrderExecutionListener::IOrderExecutionListener;
  int submits = 0;
  int fills = 0;
  void onOrderSubmitted(const lrvx::Order&) override { ++submits; }
  void onOrderFilled(const lrvx::Order&) override { ++fills; }
};

lrvx::run::TraceRecorder makeRec(const std::filesystem::path& p)
{
  std::filesystem::remove_all(p);
  lrvx::run::TraceRecorderOptions opts;
  opts.strategy_id = "trace-handlers-test";
  opts.run_started_ns = 1'700'000'000'000'000'000LL;
  return lrvx::run::TraceRecorder(p.string(), std::move(opts));
}

}  // namespace

TEST(TraceHandlers, SignalHandlerForwardsAndRecords)
{
  auto tmp = std::filesystem::temp_directory_path() / "lrvx_trace_handler_sig";
  auto rec = makeRec(tmp);
  CountingSignalSink inner;
  lrvx::run::TraceSignalHandler h(&inner, &rec);
  h.setFeedTsNs(1'700'000'000'100'000'000LL);

  auto buy = lrvx::Signal::marketBuy(1, lrvx::Quantity::fromDouble(0.5), 42);
  h.onSignal(buy);
  auto sell = lrvx::Signal::marketSell(2, lrvx::Quantity::fromDouble(0.7), 43);
  h.onSignal(sell);

  rec.close();
  EXPECT_EQ(inner.count, 2);

  lrvx::run::TraceReader reader(tmp.string());
  auto sigs = reader.readAllSignals();
  ASSERT_EQ(sigs.size(), 2u);
  EXPECT_EQ(sigs[0].signal_id, 42u);
  EXPECT_EQ(sigs[1].signal_id, 43u);
  EXPECT_EQ(sigs[0].feed_ts_ns, 1'700'000'000'100'000'000LL);
  EXPECT_NE(sigs[0].name, "");
  std::filesystem::remove_all(tmp);
}

TEST(TraceHandlers, ExecutionListenerCapturesEvents)
{
  auto tmp = std::filesystem::temp_directory_path() / "lrvx_trace_handler_exec";
  auto rec = makeRec(tmp);
  CountingExecutionSink inner(1);
  lrvx::run::TraceExecutionListener h(2, &inner, &rec);
  h.setFeedTsNs(1'700'000'000'200'000'000LL);

  lrvx::Order o;
  o.id = 7;
  o.symbol = 1;
  o.side = lrvx::Side::BUY;
  o.type = lrvx::OrderType::LIMIT;
  o.price = lrvx::Price::fromDouble(50000.0);
  o.quantity = lrvx::Quantity::fromDouble(0.1);

  h.onOrderSubmitted(o);
  h.onOrderAccepted(o);
  h.onOrderFilled(o);
  rec.close();

  EXPECT_EQ(inner.submits, 1);
  EXPECT_EQ(inner.fills, 1);

  lrvx::run::TraceReader reader(tmp.string());
  auto events = reader.readAllOrderEvents();
  auto fills = reader.readAllFills();
  ASSERT_EQ(events.size(), 2u);  // submit + ack (fill goes to fills segment)
  EXPECT_EQ(events[0].order_id, 7u);
  EXPECT_EQ(events[0].event_kind, lrvx::run::OrderEventKind::Submit);
  EXPECT_EQ(events[1].event_kind, lrvx::run::OrderEventKind::Ack);
  ASSERT_EQ(fills.size(), 1u);
  EXPECT_EQ(fills[0].order_id, 7u);
  EXPECT_NEAR(static_cast<double>(fills[0].price_raw) / 1e8, 50000.0, 1e-6);
  std::filesystem::remove_all(tmp);
}

// Every fill was written with fill_id = order id, so the partial fills of one
// order were indistinguishable, and at the order's limit price, not the
// price it filled at.
TEST(TraceHandlers, EachCapturedFillHasItsOwnIdAndItsOwnPrice)
{
  auto tmp = std::filesystem::temp_directory_path() / "lrvx_trace_handler_fill_ids";
  auto rec = makeRec(tmp);
  lrvx::run::TraceExecutionListener h(2, nullptr, &rec);

  lrvx::Order first;
  first.id = (uint64_t{3} << 32) + 7;
  first.symbol = 1;
  first.side = lrvx::Side::BUY;
  first.type = lrvx::OrderType::LIMIT;
  first.price = lrvx::Price::fromDouble(50000.0);
  first.quantity = lrvx::Quantity::fromDouble(1.0);
  lrvx::Order second = first;
  second.id = (uint64_t{3} << 32) + 8;

  h.onOrderPartiallyFilled(first, lrvx::Quantity::fromDouble(0.4),
                           lrvx::Price::fromDouble(49990.0));
  h.onOrderFilled(second, lrvx::Quantity::fromDouble(1.0), lrvx::Price::fromDouble(49995.0));
  h.onOrderFilled(first, lrvx::Quantity::fromDouble(0.6), lrvx::Price::fromDouble(49980.0));
  rec.close();

  lrvx::run::TraceReader reader(tmp.string());
  const auto fills = reader.readAllFills();
  ASSERT_EQ(fills.size(), 3u);
  EXPECT_EQ(fills[0].fill_id, 1u);
  EXPECT_EQ(fills[1].fill_id, 2u);
  EXPECT_EQ(fills[2].fill_id, 3u);
  EXPECT_EQ(fills[0].order_id, first.id);
  EXPECT_EQ(fills[1].order_id, second.id);
  EXPECT_EQ(fills[2].order_id, first.id);
  EXPECT_EQ(fills[0].price_raw, lrvx::Price::fromDouble(49990.0).raw());
  EXPECT_EQ(fills[2].price_raw, lrvx::Price::fromDouble(49980.0).raw());
  EXPECT_EQ(fills[0].qty_raw, lrvx::Quantity::fromDouble(0.4).raw());
  std::filesystem::remove_all(tmp);
}

TEST(TraceHandlers, NullRecorderDisablesCaptureWithoutBreakingForward)
{
  CountingSignalSink inner;
  lrvx::run::TraceSignalHandler h(&inner, nullptr);
  auto buy = lrvx::Signal::marketBuy(1, lrvx::Quantity::fromDouble(1.0), 99);
  h.onSignal(buy);
  EXPECT_EQ(inner.count, 1);
}

namespace
{

// The fixed part of the first signal record in the trace, as it is on disk.
std::vector<uint8_t> firstSignalRecordBytes(const std::filesystem::path& trace)
{
  std::ifstream in(trace / "signals-000000.bin", std::ios::binary);
  std::vector<uint8_t> all((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  constexpr size_t kSegmentHeader = 64;
  constexpr size_t kFrameHeader = 12;
  constexpr size_t kRecord = 48;
  if (all.size() < kSegmentHeader + kFrameHeader + kRecord)
  {
    return {};
  }
  const auto start = all.begin() + kSegmentHeader + kFrameHeader;
  return std::vector<uint8_t>(start, start + kRecord);
}

uint32_t u32At(const std::vector<uint8_t>& bytes, size_t offset)
{
  uint32_t v = 0;
  std::memcpy(&v, bytes.data() + offset, sizeof v);
  return v;
}

}  // namespace

// A strategy's order ids are (subscriber id << 32) + n. Capture kept the low
// 32 bits of the id and nothing else, so every strategy's first order was
// signal 1. The low half stays at offset 16, where a reader that predates the
// change looks; the high half is in the first four of the bytes that were
// reserved.
TEST(TraceHandlers, ACapturedSignalKeepsItsWholeOrderId)
{
  auto tmp = std::filesystem::temp_directory_path() / "lrvx_trace_handler_wide_id";
  auto rec = makeRec(tmp);
  lrvx::run::TraceSignalHandler h(nullptr, &rec);
  const lrvx::OrderId wide = (lrvx::OrderId{7} << 32) + 5;
  h.onSignal(lrvx::Signal::marketBuy(1, lrvx::Quantity::fromDouble(0.5), wide));
  rec.close();

  const auto bytes = firstSignalRecordBytes(tmp);
  ASSERT_EQ(bytes.size(), 48u);
  EXPECT_EQ(u32At(bytes, 16), 5u) << "signal_id: the low half, where it always was";
  EXPECT_EQ(u32At(bytes, 40), 7u) << "signal_id_hi: the high half, in the reserved bytes";
  EXPECT_EQ(u32At(bytes, 44), 0u) << "what is left of the reserved bytes";

  lrvx::run::TraceReader reader(tmp.string());
  auto sigs = reader.readAllSignals();
  ASSERT_EQ(sigs.size(), 1u);
  EXPECT_EQ(sigs[0].signal_id, 5u) << "the 32-bit field reads as before";
  std::filesystem::remove_all(tmp);
}

// With an id below 2^32 the record is what it was: the bytes that used to be
// reserved are still zero.
TEST(TraceHandlers, ASignalIdBelowTwoToThe32LeavesTheReservedBytesZero)
{
  auto tmp = std::filesystem::temp_directory_path() / "lrvx_trace_handler_narrow_id";
  auto rec = makeRec(tmp);
  lrvx::run::TraceSignalHandler h(nullptr, &rec);
  h.onSignal(lrvx::Signal::marketBuy(1, lrvx::Quantity::fromDouble(0.5), 0xFFFF'FFFFULL));
  rec.close();

  const auto bytes = firstSignalRecordBytes(tmp);
  ASSERT_EQ(bytes.size(), 48u);
  EXPECT_EQ(u32At(bytes, 16), 0xFFFF'FFFFu);
  for (size_t i = 40; i < 48; ++i)
  {
    EXPECT_EQ(bytes[i], 0u) << "byte " << i;
  }
  std::filesystem::remove_all(tmp);
}

// Captured order events carried parent_signal_id 0, so nothing joined them to
// the signal that asked for the order.
TEST(TraceHandlers, CapturedOrderEventsNameTheirSignal)
{
  auto tmp = std::filesystem::temp_directory_path() / "lrvx_trace_handler_parent";
  auto rec = makeRec(tmp);
  lrvx::run::TraceSignalHandler signals(nullptr, &rec);
  lrvx::run::TraceExecutionListener listener(2, nullptr, &rec);

  const lrvx::OrderId first = (lrvx::OrderId{7} << 32) + 1;
  const lrvx::OrderId second = (lrvx::OrderId{7} << 32) + 2;
  signals.onSignal(lrvx::Signal::marketBuy(1, lrvx::Quantity::fromDouble(0.5), first));
  signals.onSignal(lrvx::Signal::marketSell(1, lrvx::Quantity::fromDouble(0.5), second));

  lrvx::Order a;
  a.id = first;
  a.symbol = 1;
  a.quantity = lrvx::Quantity::fromDouble(0.5);
  lrvx::Order b = a;
  b.id = second;
  b.side = lrvx::Side::SELL;
  listener.onOrderSubmitted(a);
  listener.onOrderAccepted(a);
  listener.onOrderSubmitted(b);
  listener.onOrderRejected(b, "no");
  listener.onOrderCanceled(a);
  rec.close();

  lrvx::run::TraceReader reader(tmp.string());
  const auto events = reader.readAllOrderEvents();
  ASSERT_EQ(events.size(), 5u);
  for (const auto& ev : events)
  {
    EXPECT_EQ(ev.parent_signal_id, ev.order_id);
  }
  EXPECT_EQ(events[0].parent_signal_id, first);
  EXPECT_EQ(events[2].parent_signal_id, second);
  EXPECT_EQ(events[3].parent_signal_id, second);
  EXPECT_EQ(events[4].parent_signal_id, first);
  std::filesystem::remove_all(tmp);
}

// The trigger of a conditional order goes into its captured signal's
// payload, with the keys a reproducibility bundle writes: an order event
// has one price field, the limit price, and none for a trigger.
TEST(TraceHandlers, ConditionalSignalsCarryTheirTrigger)
{
  using lrvx::Price;
  using lrvx::Quantity;
  using lrvx::Side;
  using lrvx::Signal;
  auto tmp = std::filesystem::temp_directory_path() / "lrvx_trace_handler_trigger";
  auto rec = makeRec(tmp);
  lrvx::run::TraceSignalHandler h(nullptr, &rec);
  const auto q = Quantity::fromDouble(1.0);
  h.onSignal(Signal::stopMarket(1, Side::SELL, Price::fromDouble(95.0), q, 1));
  h.onSignal(
      Signal::stopLimit(1, Side::SELL, Price::fromDouble(94.0), Price::fromDouble(93.5), q, 2));
  h.onSignal(Signal::trailingStopPercent(1, Side::SELL, 150, q, 3));
  h.onSignal(Signal::marketBuy(1, q, 4));
  rec.close();

  lrvx::run::TraceReader reader(tmp.string());
  auto sigs = reader.readAllSignals();
  ASSERT_EQ(sigs.size(), 4u);
  const auto text = [&](size_t i)
  { return std::string(sigs[i].payload.begin(), sigs[i].payload.end()); };
  EXPECT_EQ(text(0), "{\"trigger_price_raw\":9500000000}");
  EXPECT_EQ(text(1), "{\"trigger_price_raw\":9400000000}");
  EXPECT_EQ(text(2), "{\"trailing_bps\":150,\"trailing_offset_raw\":0}");
  EXPECT_EQ(text(3), "");
  std::filesystem::remove_all(tmp);
}

// A reader tells entries from exits by the flag and one kind of signal from
// another by the name. Every type goes out with a symbol and a feed time of its
// own, so a record cannot pass with its neighbour's.
TEST(TraceHandlers, EverySignalTypeIsCapturedUnderItsNameWithItsFlagSymbolAndFeedTime)
{
  using lrvx::SignalType;
  namespace flags = lrvx::run::SignalFlags;
  struct Expected
  {
    SignalType type;
    std::string name;
    uint32_t flags;
  };
  const std::vector<Expected> all = {
      {SignalType::Market, "market", flags::Enter},
      {SignalType::Limit, "limit", flags::Enter},
      {SignalType::Cancel, "cancel", flags::Exit},
      {SignalType::CancelAll, "cancel_all", flags::Exit},
      {SignalType::Modify, "modify", 0},
      {SignalType::StopMarket, "stop_market", flags::Enter},
      {SignalType::StopLimit, "stop_limit", flags::Enter},
      {SignalType::TakeProfitMarket, "take_profit_market", flags::Enter},
      {SignalType::TakeProfitLimit, "take_profit_limit", flags::Enter},
      {SignalType::TrailingStop, "trailing_stop", flags::Enter},
      {SignalType::OCO, "oco", flags::Enter},
      {SignalType::ProvideLiquidity, "provide_liquidity", 0},
      {SignalType::WithdrawLiquidity, "withdraw_liquidity", 0},
  };
  constexpr int64_t kFirstFeedTs = 1'700'000'000'300'000'000LL;

  auto tmp = std::filesystem::temp_directory_path() / "lrvx_trace_handler_all_types";
  auto rec = makeRec(tmp);
  for (size_t i = 0; i < all.size(); ++i)
  {
    lrvx::Signal signal;
    signal.type = all[i].type;
    signal.symbol = static_cast<lrvx::SymbolId>(100 + i);
    signal.orderId = 200 + i;
    lrvx::run::writeSignal(rec, signal, kFirstFeedTs + static_cast<int64_t>(i));
  }
  rec.close();

  lrvx::run::TraceReader reader(tmp.string());
  const auto sigs = reader.readAllSignals();
  ASSERT_EQ(sigs.size(), all.size());
  for (size_t i = 0; i < all.size(); ++i)
  {
    SCOPED_TRACE(all[i].name);
    EXPECT_EQ(sigs[i].name, all[i].name);
    EXPECT_EQ(sigs[i].flags, all[i].flags);
    EXPECT_EQ(sigs[i].symbol_ids, std::vector<uint32_t>{static_cast<uint32_t>(100 + i)});
    EXPECT_EQ(sigs[i].signal_id, 200u + i);
    EXPECT_EQ(sigs[i].feed_ts_ns, kFirstFeedTs + static_cast<int64_t>(i));
    EXPECT_EQ(lrvx::signalTypeName(all[i].type), all[i].name);
  }
  std::filesystem::remove_all(tmp);
}

namespace
{

// Notes every callback it gets, with its arguments. Of the two forms of the
// fill callbacks it has the old one, without a price.
class CallLog : public lrvx::IOrderExecutionListener
{
 public:
  CallLog() : lrvx::IOrderExecutionListener(1) {}

  std::vector<std::string> calls;

  void onOrderSubmitted(const lrvx::Order& o) override { note("onOrderSubmitted", o); }
  void onOrderAccepted(const lrvx::Order& o) override { note("onOrderAccepted", o); }
  void onOrderPartiallyFilled(const lrvx::Order& o, lrvx::Quantity q) override
  {
    note("onOrderPartiallyFilled", o, q);
  }
  void onOrderFilled(const lrvx::Order& o) override { note("onOrderFilled", o); }
  void onOrderPendingCancel(const lrvx::Order& o) override { note("onOrderPendingCancel", o); }
  void onOrderCanceled(const lrvx::Order& o) override { note("onOrderCanceled", o); }
  void onOrderExpired(const lrvx::Order& o) override { note("onOrderExpired", o); }
  void onOrderRejected(const lrvx::Order& o, const std::string& reason) override
  {
    note("onOrderRejected", o, reason);
  }
  void onOrderReplaced(const lrvx::Order& old, const lrvx::Order& next) override
  {
    note("onOrderReplaced", old, next);
  }
  void onOrderPendingTrigger(const lrvx::Order& o) override { note("onOrderPendingTrigger", o); }
  void onOrderTriggered(const lrvx::Order& o) override { note("onOrderTriggered", o); }
  void onTrailingStopUpdated(const lrvx::Order& o, lrvx::Price trigger) override
  {
    note("onTrailingStopUpdated", o, trigger);
  }
  void onOrderQueuePositionChange(const lrvx::Order& o, lrvx::Quantity ahead,
                                  lrvx::Quantity total) override
  {
    note("onOrderQueuePositionChange", o, ahead, total);
  }
  void onOrderMarketPositionChange(const lrvx::Order& o, uint8_t position,
                                   int32_t distance) override
  {
    note("onOrderMarketPositionChange", o, position, distance);
  }
  void onOrderReplaceSubmitted(const lrvx::Order& old, const lrvx::Order& next) override
  {
    note("onOrderReplaceSubmitted", old, next);
  }
  void onOrderReplaceAccepted(const lrvx::Order& old, const lrvx::Order& next) override
  {
    note("onOrderReplaceAccepted", old, next);
  }
  void onOrderReplaceRejected(const lrvx::Order& old, const lrvx::Order& next,
                              const std::string& reason) override
  {
    note("onOrderReplaceRejected", old, next, reason);
  }
  void onOrderPendingOnchain(const lrvx::Order& o, const std::string& txHash) override
  {
    note("onOrderPendingOnchain", o, txHash);
  }
  void onOrderReverted(const lrvx::Order& o, const std::string& reason) override
  {
    note("onOrderReverted", o, reason);
  }
  void onOrderGasReplaced(const lrvx::Order& old, const lrvx::Order& next) override
  {
    note("onOrderGasReplaced", old, next);
  }
  void onOrderEvent(const lrvx::OrderEvent& ev) override
  {
    note("onOrderEvent", static_cast<int64_t>(ev.status), ev.order, ev.newOrder, ev.fillQty,
         ev.fillPrice, ev.rejectReason, ev.txHash);
  }

 protected:
  template <typename... Args>
  void note(const std::string& callback, const Args&... args)
  {
    std::string call = callback;
    ((call += " | " + text(args)), ...);
    calls.push_back(std::move(call));
  }

 private:
  static std::string text(const lrvx::Order& o)
  {
    return "order " + std::to_string(o.id) + " symbol " + std::to_string(o.symbol) + " type " +
           std::to_string(static_cast<int>(o.type)) + " price " + text(o.price) + " trigger " +
           text(o.triggerPrice) + " quantity " + text(o.quantity);
  }
  static std::string text(lrvx::Price p) { return std::to_string(p.raw()); }
  static std::string text(lrvx::Quantity q) { return std::to_string(q.raw()); }
  static std::string text(const std::string& s) { return s; }
  static std::string text(int64_t v) { return std::to_string(v); }
};

// Has both forms of the fill callbacks.
class CallLogWithFillPrices : public CallLog
{
 public:
  void onOrderPartiallyFilled(const lrvx::Order& o, lrvx::Quantity q, lrvx::Price p) override
  {
    note("onOrderPartiallyFilled", o, q, p);
  }
  void onOrderFilled(const lrvx::Order& o, lrvx::Quantity q, lrvx::Price p) override
  {
    note("onOrderFilled", o, q, p);
  }
};

// An order and the one that replaces it: no field that is recorded is the same
// in both.
lrvx::Order orderBefore()
{
  lrvx::Order o;
  o.id = (lrvx::OrderId{7} << 32) + 1;
  o.symbol = 3;
  o.side = lrvx::Side::BUY;
  o.type = lrvx::OrderType::STOP_LIMIT;
  o.price = lrvx::Price::fromDouble(93.5);
  o.triggerPrice = lrvx::Price::fromDouble(94.0);
  o.quantity = lrvx::Quantity::fromDouble(2.0);
  return o;
}

lrvx::Order orderAfter()
{
  lrvx::Order o;
  o.id = (lrvx::OrderId{7} << 32) + 2;
  o.symbol = 4;
  o.side = lrvx::Side::SELL;
  o.type = lrvx::OrderType::LIMIT;
  o.price = lrvx::Price::fromDouble(92.5);
  o.triggerPrice = lrvx::Price::fromDouble(93.0);
  o.quantity = lrvx::Quantity::fromDouble(1.5);
  return o;
}

lrvx::OrderEvent eventWith(lrvx::OrderEventStatus status)
{
  lrvx::OrderEvent ev;
  ev.status = status;
  ev.order = orderBefore();
  ev.newOrder = orderAfter();
  ev.fillQty = lrvx::Quantity::fromDouble(0.5);
  ev.fillPrice = lrvx::Price::fromDouble(93.75);
  ev.newTrailingPrice = lrvx::Price::fromDouble(94.25);
  ev.rejectReason = "no margin";
  ev.txHash = "0xabc";
  ev.queueAhead = lrvx::Quantity::fromDouble(5.0);
  ev.queueTotal = lrvx::Quantity::fromDouble(9.0);
  ev.marketPosition = lrvx::MarketPosition::BehindBest;
  ev.distanceToBestTicks = -3;
  return ev;
}

struct ListenerCall
{
  std::string name;
  std::function<void(lrvx::IOrderExecutionListener&)> make;
};

// One call of each callback of the interface, both forms of a fill included.
std::vector<ListenerCall> everyListenerCallback()
{
  using Listener = lrvx::IOrderExecutionListener;
  const lrvx::Order a = orderBefore();
  const lrvx::Order b = orderAfter();
  const auto qty = lrvx::Quantity::fromDouble(0.5);
  const auto total = lrvx::Quantity::fromDouble(9.0);
  const auto price = lrvx::Price::fromDouble(93.75);
  const std::string words = "no margin";
  const lrvx::OrderEvent ev = eventWith(lrvx::OrderEventStatus::ACCEPTED);
  std::vector<ListenerCall> all;
  const auto add = [&](const char* name, std::function<void(Listener&)> make)
  { all.push_back({name, std::move(make)}); };
  add("onOrderSubmitted", [=](Listener& l)
      { l.onOrderSubmitted(a); });
  add("onOrderAccepted", [=](Listener& l)
      { l.onOrderAccepted(a); });
  add("onOrderPartiallyFilled", [=](Listener& l)
      { l.onOrderPartiallyFilled(a, qty); });
  add("onOrderFilled", [=](Listener& l)
      { l.onOrderFilled(a); });
  add("onOrderPartiallyFilled", [=](Listener& l)
      { l.onOrderPartiallyFilled(a, qty, price); });
  add("onOrderFilled", [=](Listener& l)
      { l.onOrderFilled(a, qty, price); });
  add("onOrderPendingCancel", [=](Listener& l)
      { l.onOrderPendingCancel(a); });
  add("onOrderCanceled", [=](Listener& l)
      { l.onOrderCanceled(a); });
  add("onOrderExpired", [=](Listener& l)
      { l.onOrderExpired(a); });
  add("onOrderRejected", [=](Listener& l)
      { l.onOrderRejected(a, words); });
  add("onOrderReplaced", [=](Listener& l)
      { l.onOrderReplaced(a, b); });
  add("onOrderPendingTrigger", [=](Listener& l)
      { l.onOrderPendingTrigger(a); });
  add("onOrderTriggered", [=](Listener& l)
      { l.onOrderTriggered(a); });
  add("onTrailingStopUpdated", [=](Listener& l)
      { l.onTrailingStopUpdated(a, price); });
  add("onOrderQueuePositionChange", [=](Listener& l)
      { l.onOrderQueuePositionChange(a, qty, total); });
  add("onOrderMarketPositionChange", [=](Listener& l)
      { l.onOrderMarketPositionChange(a, 2, -3); });
  add("onOrderReplaceSubmitted", [=](Listener& l)
      { l.onOrderReplaceSubmitted(a, b); });
  add("onOrderReplaceAccepted", [=](Listener& l)
      { l.onOrderReplaceAccepted(a, b); });
  add("onOrderReplaceRejected", [=](Listener& l)
      { l.onOrderReplaceRejected(a, b, words); });
  add("onOrderPendingOnchain", [=](Listener& l)
      { l.onOrderPendingOnchain(a, words); });
  add("onOrderReverted", [=](Listener& l)
      { l.onOrderReverted(a, words); });
  add("onOrderGasReplaced", [=](Listener& l)
      { l.onOrderGasReplaced(a, b); });
  add("onOrderEvent", [=](Listener& l)
      { l.onOrderEvent(ev); });
  return all;
}

// The typed callback a status is dispatched to, "" when it has none, nullptr
// for a number past the last status. There is no default, so a status added to
// the enum does not compile here until it is given its callback.
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic error "-Wswitch"
#endif
const char* typedCallbackOf(lrvx::OrderEventStatus status)
{
  using Status = lrvx::OrderEventStatus;
  switch (status)
  {
    case Status::NEW:
      return "";
    case Status::SUBMITTED:
      return "onOrderSubmitted";
    case Status::ACCEPTED:
      return "onOrderAccepted";
    case Status::PARTIALLY_FILLED:
      return "onOrderPartiallyFilled";
    case Status::FILLED:
      return "onOrderFilled";
    case Status::PENDING_CANCEL:
      return "onOrderPendingCancel";
    case Status::CANCELED:
      return "onOrderCanceled";
    case Status::EXPIRED:
      return "onOrderExpired";
    case Status::REJECTED:
    case Status::REJECTED_RATE_LIMIT:
      return "onOrderRejected";
    case Status::REPLACED:
      return "onOrderReplaced";
    case Status::PENDING_TRIGGER:
      return "onOrderPendingTrigger";
    case Status::TRIGGERED:
      return "onOrderTriggered";
    case Status::TRAILING_UPDATED:
      return "onTrailingStopUpdated";
    case Status::QUEUE_POSITION_UPDATED:
      return "onOrderQueuePositionChange";
    case Status::MARKET_POSITION_CHANGED:
      return "onOrderMarketPositionChange";
    case Status::REPLACE_SUBMITTED:
      return "onOrderReplaceSubmitted";
    case Status::REPLACE_ACCEPTED:
      return "onOrderReplaceAccepted";
    case Status::REPLACE_REJECTED:
      return "onOrderReplaceRejected";
    case Status::PENDING_ONCHAIN:
      return "onOrderPendingOnchain";
    case Status::REVERTED:
      return "onOrderReverted";
    case Status::REPLACED_GAS:
      return "onOrderGasReplaced";
  }
  return nullptr;
}
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

// Dispatches every status to an Inner and to an Inner behind the trace
// listener, and compares what the two were called with.
template <typename Inner>
void expectWrappedAndDirectToHearTheSame(const std::string& trace)
{
  const auto tmp = std::filesystem::temp_directory_path() / trace;
  auto rec = makeRec(tmp);
  int code = 0;
  for (; typedCallbackOf(static_cast<lrvx::OrderEventStatus>(code)) != nullptr; ++code)
  {
    const auto status = static_cast<lrvx::OrderEventStatus>(code);
    const std::string callback = typedCallbackOf(status);
    SCOPED_TRACE("status " + std::to_string(code) + " " + callback);
    const lrvx::OrderEvent ev = eventWith(status);

    Inner direct;
    ev.dispatchTo(direct);
    ASSERT_EQ(direct.calls.size(), callback.empty() ? 1u : 2u);
    if (!callback.empty())
    {
      ASSERT_TRUE(direct.calls.front().starts_with(callback + " | ")) << direct.calls.front();
    }
    ASSERT_TRUE(direct.calls.back().starts_with("onOrderEvent | ")) << direct.calls.back();

    Inner inner;
    lrvx::run::TraceExecutionListener traced(2, &inner, &rec);
    ev.dispatchTo(traced);
    EXPECT_EQ(inner.calls, direct.calls);
  }
  EXPECT_GT(code, static_cast<int>(lrvx::OrderEventStatus::REPLACED_GAS));
  rec.close();
  std::filesystem::remove_all(tmp);
}

// One order event of every kind that is about one order: all but Modify.
constexpr size_t kOneOrderKinds = 5;
void sendEveryOneOrderKind(lrvx::IOrderExecutionListener& listener, const lrvx::Order& o)
{
  listener.onOrderSubmitted(o);
  listener.onOrderAccepted(o);
  listener.onOrderCanceled(o);
  listener.onOrderExpired(o);
  listener.onOrderRejected(o, "no margin");
}

struct FlagCase
{
  std::string name;
  lrvx::TimeInForce timeInForce;
  lrvx::ExecutionFlags flags;
  uint32_t recorded;
};

std::vector<FlagCase> flagCases()
{
  using Tif = lrvx::TimeInForce;
  return {
      {"gtc", Tif::GTC, {}, 0x00},
      {"fok", Tif::FOK, {}, 0x00},
      {"gtd", Tif::GTD, {}, 0x00},
      {"post-only by flag", Tif::GTC, {.postOnly = 1}, 0x01},
      {"post-only by time in force", Tif::POST_ONLY, {}, 0x01},
      {"post-only by both", Tif::POST_ONLY, {.postOnly = 1}, 0x01},
      {"reduce-only", Tif::GTC, {.reduceOnly = 1}, 0x02},
      {"close-position", Tif::GTC, {.closePosition = 1}, 0x02},
      {"ioc", Tif::IOC, {}, 0x04},
      {"reduce-only, post-only by flag", Tif::GTC, {.reduceOnly = 1, .postOnly = 1}, 0x03},
      {"close-position, post-only by time in force", Tif::POST_ONLY, {.closePosition = 1}, 0x03},
      {"ioc, reduce-only", Tif::IOC, {.reduceOnly = 1}, 0x06},
      {"fok, reduce-only", Tif::FOK, {.reduceOnly = 1}, 0x02},
      {"ioc, reduce-only, post-only", Tif::IOC, {.reduceOnly = 1, .postOnly = 1}, 0x07},
  };
}

struct TypeCase
{
  std::string name;
  lrvx::OrderType type;
  int recorded;
  // What a replacement of the order moves: its trigger, or its limit price.
  bool movesTrigger;
};

std::vector<TypeCase> typeCases()
{
  using Type = lrvx::OrderType;
  return {
      {"market", Type::MARKET, 0, false},
      {"limit", Type::LIMIT, 1, false},
      {"stop market", Type::STOP_MARKET, 2, true},
      {"stop limit", Type::STOP_LIMIT, 3, false},
      {"take-profit market", Type::TAKE_PROFIT_MARKET, 4, true},
      {"take-profit limit", Type::TAKE_PROFIT_LIMIT, 5, false},
      {"trailing stop", Type::TRAILING_STOP, 6, true},
      {"iceberg", Type::ICEBERG, 7, false},
  };
}

}  // namespace

// Of the callbacks of the interface the wrapper passed on ten. A pending
// cancel, a replacement, a trigger, a queue position or an on-chain status
// ended in the wrapper, and a listener behind it never heard of them.
TEST(TraceHandlers, EveryCallbackReachesTheInnerListenerOnceWithItsArguments)
{
  const auto tmp = std::filesystem::temp_directory_path() / "lrvx_trace_handler_forwards";
  auto rec = makeRec(tmp);
  for (const ListenerCall& call : everyListenerCallback())
  {
    CallLogWithFillPrices direct;
    call.make(direct);
    ASSERT_EQ(direct.calls.size(), 1u) << call.name;
    ASSERT_TRUE(direct.calls[0].starts_with(call.name + " | ")) << direct.calls[0];
    for (const bool recording : {true, false})
    {
      SCOPED_TRACE(call.name + (recording ? ", recording" : ", no recorder"));
      CallLogWithFillPrices inner;
      lrvx::run::TraceExecutionListener traced(2, &inner, recording ? &rec : nullptr);
      call.make(traced);
      EXPECT_EQ(inner.calls, direct.calls);
    }
  }
  rec.close();
  std::filesystem::remove_all(tmp);
}

// A listener moved behind the wrapper got only the raw event for half of the
// statuses a bus dispatches.
TEST(TraceHandlers, EveryStatusIsHeardBehindTheWrapperAsItIsDirectly)
{
  expectWrappedAndDirectToHearTheSame<CallLogWithFillPrices>("lrvx_trace_handler_statuses");
}

// The same for a listener that has the fill callbacks without a price only:
// the wrapper hands it the priced form, and the interface turns that into the
// form it has, once.
TEST(TraceHandlers, AListenerWithoutFillPricesHearsEveryStatusAsItDoesDirectly)
{
  expectWrappedAndDirectToHearTheSame<CallLog>("lrvx_trace_handler_statuses_old");
}

// Every order event was written with flags 0, so a post-only, a reduce-only
// and an ioc order read as plain ones.
TEST(TraceHandlers, OrderEventsCarryTheFlagsOfTheirOrder)
{
  const auto tmp = std::filesystem::temp_directory_path() / "lrvx_trace_handler_flags";
  auto rec = makeRec(tmp);
  lrvx::run::TraceExecutionListener listener(2, nullptr, &rec);
  const auto cases = flagCases();
  for (const FlagCase& c : cases)
  {
    lrvx::Order o = orderBefore();
    o.timeInForce = c.timeInForce;
    o.flags = c.flags;
    sendEveryOneOrderKind(listener, o);
  }
  rec.close();

  lrvx::run::TraceReader reader(tmp.string());
  const auto events = reader.readAllOrderEvents();
  ASSERT_EQ(events.size(), cases.size() * kOneOrderKinds);
  for (size_t i = 0; i < events.size(); ++i)
  {
    const FlagCase& c = cases[i / kOneOrderKinds];
    EXPECT_EQ(events[i].flags, c.recorded)
        << c.name << ", event kind " << static_cast<int>(events[i].event_kind);
  }
  std::filesystem::remove_all(tmp);
}

// The type was written as the number of the C++ enum, where a limit order is 0
// and a market order 1. The format has them the other way round.
TEST(TraceHandlers, OrderEventsCarryTheTypeCodeOfTheFormat)
{
  const auto tmp = std::filesystem::temp_directory_path() / "lrvx_trace_handler_types";
  auto rec = makeRec(tmp);
  lrvx::run::TraceExecutionListener listener(2, nullptr, &rec);
  const auto cases = typeCases();
  for (const TypeCase& c : cases)
  {
    lrvx::Order o = orderBefore();
    o.type = c.type;
    sendEveryOneOrderKind(listener, o);
  }
  rec.close();

  lrvx::run::TraceReader reader(tmp.string());
  const auto events = reader.readAllOrderEvents();
  ASSERT_EQ(events.size(), cases.size() * kOneOrderKinds);
  for (size_t i = 0; i < events.size(); ++i)
  {
    const TypeCase& c = cases[i / kOneOrderKinds];
    EXPECT_EQ(static_cast<int>(events[i].order_type), c.recorded)
        << c.name << ", event kind " << static_cast<int>(events[i].event_kind);
  }
  std::filesystem::remove_all(tmp);
}

// A replaced order left no record, although the format has a kind for it. The
// record is of the new order and names the signal of the old one; its price is
// the one a modify of that type moves.
TEST(TraceHandlers, AReplacedOrderIsRecordedAsAModify)
{
  const auto tmp = std::filesystem::temp_directory_path() / "lrvx_trace_handler_modify";
  auto rec = makeRec(tmp);
  lrvx::run::TraceExecutionListener listener(2, nullptr, &rec);
  const lrvx::Order old = orderBefore();
  const auto cases = typeCases();
  for (const TypeCase& c : cases)
  {
    lrvx::Order next = orderAfter();
    next.type = c.type;
    listener.onOrderReplaced(old, next);
  }
  rec.close();

  lrvx::run::TraceReader reader(tmp.string());
  const auto events = reader.readAllOrderEvents();
  ASSERT_EQ(events.size(), cases.size());
  for (size_t i = 0; i < events.size(); ++i)
  {
    SCOPED_TRACE(cases[i].name);
    const lrvx::Order next = orderAfter();
    EXPECT_EQ(events[i].event_kind, lrvx::run::OrderEventKind::Modify);
    EXPECT_EQ(events[i].order_id, next.id);
    EXPECT_EQ(events[i].parent_signal_id, old.id);
    EXPECT_EQ(events[i].symbol_id, next.symbol);
    EXPECT_EQ(static_cast<int>(events[i].side), 1);
    EXPECT_EQ(static_cast<int>(events[i].order_type), cases[i].recorded);
    EXPECT_EQ(events[i].qty_raw, next.quantity.raw());
    EXPECT_EQ(events[i].price_raw,
              cases[i].movesTrigger ? next.triggerPrice.raw() : next.price.raw());
  }
  std::filesystem::remove_all(tmp);
}

// The flags of a modify are those of the order that now works, whatever the
// one it took the place of had.
TEST(TraceHandlers, AModifyCarriesTheFlagsOfTheNewOrder)
{
  const auto tmp = std::filesystem::temp_directory_path() / "lrvx_trace_handler_modify_flags";
  auto rec = makeRec(tmp);
  lrvx::run::TraceExecutionListener listener(2, nullptr, &rec);
  lrvx::Order old = orderBefore();
  old.timeInForce = lrvx::TimeInForce::IOC;
  old.flags = {.reduceOnly = 1, .closePosition = 1, .postOnly = 1};
  const auto cases = flagCases();
  for (const FlagCase& c : cases)
  {
    lrvx::Order next = orderAfter();
    next.timeInForce = c.timeInForce;
    next.flags = c.flags;
    listener.onOrderReplaced(old, next);
  }
  rec.close();

  lrvx::run::TraceReader reader(tmp.string());
  const auto events = reader.readAllOrderEvents();
  ASSERT_EQ(events.size(), cases.size());
  for (size_t i = 0; i < events.size(); ++i)
  {
    EXPECT_EQ(events[i].flags, cases[i].recorded) << cases[i].name;
  }
  std::filesystem::remove_all(tmp);
}

// A replacement is asked for, taken and done, which is three events of one
// order and one change of it. The trace has the change; a replacement that was
// refused changed nothing, and one of the gas price is not of the order.
TEST(TraceHandlers, OneReplacementIsOneModify)
{
  using Status = lrvx::OrderEventStatus;
  const auto tmp = std::filesystem::temp_directory_path() / "lrvx_trace_handler_one_modify";
  auto rec = makeRec(tmp);
  lrvx::run::TraceExecutionListener listener(2, nullptr, &rec);
  for (const Status status : {Status::REPLACE_SUBMITTED, Status::REPLACE_ACCEPTED, Status::REPLACED,
                              Status::REPLACE_SUBMITTED, Status::REPLACE_REJECTED,
                              Status::REPLACED_GAS})
  {
    eventWith(status).dispatchTo(listener);
  }
  rec.close();

  lrvx::run::TraceReader reader(tmp.string());
  const auto events = reader.readAllOrderEvents();
  ASSERT_EQ(events.size(), 1u);
  EXPECT_EQ(events[0].event_kind, lrvx::run::OrderEventKind::Modify);
  EXPECT_TRUE(reader.readAllFills().empty());
  std::filesystem::remove_all(tmp);
}

// With nobody behind the wrapper the trace is all there is. It has a record of
// each callback the format has a kind for, a replacement among them, and none
// of the others.
TEST(TraceHandlers, WithoutAnInnerListenerTheTraceHasWhatTheFormatHasAKindFor)
{
  using Kind = lrvx::run::OrderEventKind;
  const auto tmp = std::filesystem::temp_directory_path() / "lrvx_trace_handler_no_inner";
  auto rec = makeRec(tmp);
  lrvx::run::TraceExecutionListener listener(2, nullptr, &rec);
  lrvx::run::TraceExecutionListener idle(3, nullptr, nullptr);
  for (const ListenerCall& call : everyListenerCallback())
  {
    call.make(listener);
    call.make(idle);
  }
  rec.close();

  lrvx::run::TraceReader reader(tmp.string());
  std::vector<Kind> kinds;
  for (const auto& ev : reader.readAllOrderEvents())
  {
    kinds.push_back(ev.event_kind);
  }
  EXPECT_EQ(kinds, (std::vector<Kind>{Kind::Submit, Kind::Ack, Kind::Cancel, Kind::Expire,
                                      Kind::Reject, Kind::Modify}));
  EXPECT_EQ(reader.readAllFills().size(), 4u) << "each form of a fill and of a partial fill";
  std::filesystem::remove_all(tmp);
}

// What an order event and a fill say besides the type and the flags. The price
// of an order event is the limit price: a trigger is not in it.
TEST(TraceHandlers, OrderEventsAndFillsKeepTheirKindsPricesAndIds)
{
  using Kind = lrvx::run::OrderEventKind;
  using Status = lrvx::OrderEventStatus;
  struct Expected
  {
    Status status;
    Kind kind;
    std::string reason;
  };
  const std::vector<Expected> all = {
      {Status::SUBMITTED, Kind::Submit, ""},
      {Status::ACCEPTED, Kind::Ack, ""},
      {Status::CANCELED, Kind::Cancel, ""},
      {Status::EXPIRED, Kind::Expire, ""},
      {Status::REJECTED, Kind::Reject, "no margin"},
      {Status::REJECTED_RATE_LIMIT, Kind::Reject, "no margin"},
  };
  constexpr int64_t kFeedTs = 1'700'000'000'400'000'000LL;

  const auto tmp = std::filesystem::temp_directory_path() / "lrvx_trace_handler_as_before";
  auto rec = makeRec(tmp);
  lrvx::run::TraceExecutionListener listener(2, nullptr, &rec);
  listener.setFeedTsNs(kFeedTs);
  for (const Expected& e : all)
  {
    eventWith(e.status).dispatchTo(listener);
  }
  lrvx::Order atMarket = orderAfter();
  atMarket.type = lrvx::OrderType::STOP_MARKET;
  atMarket.price = lrvx::Price{};
  listener.onOrderSubmitted(atMarket);
  const lrvx::OrderEvent fill = eventWith(Status::FILLED);
  eventWith(Status::PARTIALLY_FILLED).dispatchTo(listener);
  fill.dispatchTo(listener);
  // Without a price of its own a fill is at the price of the order.
  listener.onOrderPartiallyFilled(fill.order, fill.fillQty);
  listener.onOrderFilled(fill.order);
  rec.close();

  lrvx::run::TraceReader reader(tmp.string());
  const auto events = reader.readAllOrderEvents();
  const lrvx::Order order = orderBefore();
  ASSERT_EQ(events.size(), all.size() + 1);
  for (size_t i = 0; i < all.size(); ++i)
  {
    SCOPED_TRACE("status " + std::to_string(static_cast<int>(all[i].status)));
    EXPECT_EQ(events[i].event_kind, all[i].kind);
    EXPECT_EQ(events[i].reason, all[i].reason);
    EXPECT_EQ(events[i].order_id, order.id);
    EXPECT_EQ(events[i].parent_signal_id, order.id);
    EXPECT_EQ(events[i].symbol_id, order.symbol);
    EXPECT_EQ(static_cast<int>(events[i].side), 0);
    EXPECT_EQ(events[i].price_raw, order.price.raw());
    EXPECT_EQ(events[i].qty_raw, order.quantity.raw());
    EXPECT_EQ(events[i].feed_ts_ns, kFeedTs);
  }
  EXPECT_EQ(events.back().price_raw, 0) << "a stop at market has no limit price";
  EXPECT_EQ(static_cast<int>(events.back().side), 1);

  const auto fills = reader.readAllFills();
  ASSERT_EQ(fills.size(), 4u);
  for (size_t i = 0; i < fills.size(); ++i)
  {
    SCOPED_TRACE("fill " + std::to_string(i));
    const lrvx::Price price = i < 2 ? fill.fillPrice : order.price;
    const lrvx::Quantity quantity = i < 3 ? fill.fillQty : order.quantity;
    EXPECT_EQ(fills[i].fill_id, i + 1);
    EXPECT_EQ(fills[i].order_id, order.id);
    EXPECT_EQ(fills[i].symbol_id, order.symbol);
    EXPECT_EQ(fills[i].price_raw, price.raw());
    EXPECT_EQ(fills[i].qty_raw, quantity.raw());
    EXPECT_EQ(fills[i].feed_ts_ns, kFeedTs);
  }
  std::filesystem::remove_all(tmp);
}

// A write that threw left the wrapper before the inner listener was called, so a
// full disk took the event from it, and a bus stopped the consumer for good.
TEST(TraceHandlers, ARecordThatCannotBeWrittenCostsTheRecordAndNotTheEvent)
{
  const auto tmp = std::filesystem::temp_directory_path() / "lrvx_trace_handler_lost_event";
  auto rec = makeRec(tmp);
  rec.close();
  for (const ListenerCall& call : everyListenerCallback())
  {
    SCOPED_TRACE(call.name);
    CallLogWithFillPrices direct;
    call.make(direct);
    CallLogWithFillPrices inner;
    lrvx::run::TraceExecutionListener traced(2, &inner, &rec);
    EXPECT_NO_THROW(call.make(traced));
    EXPECT_EQ(inner.calls, direct.calls);
  }
  std::filesystem::remove_all(tmp);
}

TEST(TraceHandlers, ABusKeepsItsConsumerWhenTheTraceCannotBeWritten)
{
  class Heard : public lrvx::IOrderExecutionListener
  {
   public:
    Heard() : lrvx::IOrderExecutionListener(1) {}
    std::atomic<int> submits{0};
    void onOrderSubmitted(const lrvx::Order&) override { ++submits; }
  };
  const auto tmp = std::filesystem::temp_directory_path() / "lrvx_trace_handler_lost_on_bus";
  auto rec = makeRec(tmp);
  rec.close();
  Heard inner;
  lrvx::run::TraceExecutionListener traced(2, &inner, &rec);
  const auto bus = std::make_unique<lrvx::OrderExecutionBus>();
  bus->subscribe(&traced);
  bus->start();
  constexpr int kEvents = 20;
  for (int i = 0; i < kEvents; ++i)
  {
    bus->publish(eventWith(lrvx::OrderEventStatus::SUBMITTED));
  }
  // Not flush(): it waits for good for a consumer that is out of service.
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (inner.submits < kEvents && std::chrono::steady_clock::now() < deadline)
  {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  bus->stop();
  EXPECT_EQ(inner.submits, kEvents);
  std::filesystem::remove_all(tmp);
}

TEST(TraceHandlers, ARecordThatCannotBeWrittenCostsTheRecordAndNotTheSignal)
{
  class Batches : public CountingSignalSink
  {
   public:
    std::vector<size_t> batches;
    void onSignalBatch(std::span<const lrvx::Signal> signals) override
    {
      batches.push_back(signals.size());
    }
  };
  const auto tmp = std::filesystem::temp_directory_path() / "lrvx_trace_handler_lost_signal";
  auto rec = makeRec(tmp);
  rec.close();
  Batches inner;
  lrvx::run::TraceSignalHandler traced(&inner, &rec);
  const auto buy = lrvx::Signal::marketBuy(1, lrvx::Quantity::fromDouble(0.5), 42);
  const std::vector<lrvx::Signal> three{buy, buy, buy};

  EXPECT_NO_THROW(traced.onSignal(buy));
  EXPECT_NO_THROW(traced.onSignalBatch(three));

  EXPECT_EQ(inner.count, 1);
  EXPECT_EQ(inner.batches, std::vector<size_t>{3});
  std::filesystem::remove_all(tmp);
}

TEST(TraceHandlers, ATraceThatCannotBeWrittenIsReportedOnce)
{
  const auto tmp = std::filesystem::temp_directory_path() / "lrvx_trace_handler_reported";
  std::filesystem::remove_all(tmp);
  std::filesystem::create_directories(tmp);
  auto first = makeRec(tmp / "first");
  auto second = makeRec(tmp / "second");
  first.close();
  second.close();
  const lrvx::Order order = orderBefore();
  const auto buy = lrvx::Signal::marketBuy(1, lrvx::Quantity::fromDouble(0.5), 42);
  lrvx::run::TraceExecutionListener listener(2, nullptr, &first);
  lrvx::run::TraceSignalHandler signals(nullptr, &first);

  const std::vector<std::pair<std::string, std::function<void(lrvx::run::TraceRecorder*)>>> wrappers{
      {"events and fills",
       [&](lrvx::run::TraceRecorder* attached)
       {
         listener.setRecorder(attached);
         sendEveryOneOrderKind(listener, order);
         listener.onOrderReplaced(order, orderAfter());
         listener.onOrderPartiallyFilled(order, order.quantity);
         listener.onOrderFilled(order);
       }},
      {"signals",
       [&](lrvx::run::TraceRecorder* attached)
       {
         signals.setRecorder(attached);
         signals.onSignal(buy);
         signals.onSignalBatch(std::vector<lrvx::Signal>{buy, buy});
       }},
  };
  for (const auto& [name, loseSeveral] : wrappers)
  {
    SCOPED_TRACE(name);
    lrvx::test_support::CapturedLog log;
    loseSeveral(&first);
    ASSERT_EQ(log.errors().size(), 1u);
    EXPECT_EQ(lrvx::test_support::CapturedLog::mentioning(log.errors(), "after close"), 1u)
        << log.errors()[0];
    loseSeveral(&second);
    EXPECT_EQ(log.errors().size(), 2u) << "another recorder is another trace";
    loseSeveral(&second);
    EXPECT_EQ(log.errors().size(), 3u) << "attached again";
  }
  std::filesystem::remove_all(tmp);
}

// The recorder that failed is no reason to lose the trace of the next one.
TEST(TraceHandlers, TheNextRecorderIsWrittenAfterOneThatFailed)
{
  const auto tmp = std::filesystem::temp_directory_path() / "lrvx_trace_handler_next";
  std::filesystem::remove_all(tmp);
  std::filesystem::create_directories(tmp);
  auto failed = makeRec(tmp / "failed");
  failed.close();
  auto next = makeRec(tmp / "next");
  lrvx::run::TraceExecutionListener listener(2, nullptr, &failed);
  lrvx::run::TraceSignalHandler signals(nullptr, &failed);
  for (lrvx::run::TraceRecorder* recorder : {&failed, &next})
  {
    listener.setRecorder(recorder);
    signals.setRecorder(recorder);
    listener.onOrderSubmitted(orderBefore());
    listener.onOrderFilled(orderBefore());
    signals.onSignal(lrvx::Signal::marketBuy(1, lrvx::Quantity::fromDouble(0.5), 42));
  }
  next.close();

  lrvx::run::TraceReader reader((tmp / "next").string());
  EXPECT_EQ(reader.readAllOrderEvents().size(), 1u);
  EXPECT_EQ(reader.readAllSignals().size(), 1u);
  const auto fills = reader.readAllFills();
  ASSERT_EQ(fills.size(), 1u);
  EXPECT_EQ(fills[0].fill_id, 2u) << "the number of the fill in the run, the lost one counted";
  std::filesystem::remove_all(tmp);
}
