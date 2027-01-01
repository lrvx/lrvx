/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/live/live_engine.h"

#include "lrvx/aggregator/bus/bar_bus.h"
#include "lrvx/book/bus/book_update_bus.h"
#include "lrvx/book/bus/trade_bus.h"
#include "lrvx/engine/event_dispatcher.h"
#include "lrvx/util/eventing/event_bus.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

namespace lrvx
{

// One order event a venue reported, on its way to the strategies' order-event
// consumers.
struct QueuedOrderEvent
{
  struct Listener
  {
  };

  OrderEvent event;
  // Whose order it is; nullopt when every strategy is to hear of it.
  std::optional<SubscriberId> owner;
  // The last sequence claimed on the trade, book and bar buses when the event
  // was reported: the market data a strategy is handed before this event.
  std::array<int64_t, 3> marketHead{-1, -1, -1};
  // The run those are sequences of: the next one counts from the start again.
  uint64_t run{0};
  // Not an event: the owner has refused orders to hear of.
  bool isWakeUp{false};
};

template <>
struct EventDispatcher<QueuedOrderEvent>
{
  template <typename Sub>
  static void dispatch(const QueuedOrderEvent& event, Sub& sub)
  {
    sub.onQueuedOrderEvent(event);
  }
};

namespace
{

// On a thread that is telling a strategy of its refused orders.
thread_local bool tellingRefused = false;

struct Telling
{
  Telling() { tellingRefused = true; }
  ~Telling() { tellingRefused = false; }
  Telling(const Telling&) = delete;
  Telling& operator=(const Telling&) = delete;
};

}  // namespace

struct LiveEngine::Buses
{
  using OrderEventBus = EventBus<QueuedOrderEvent>;

  // A strategy's consumer on the order-event bus: its own thread, like the
  // ones the trade, book and bar buses give it.
  struct OrderEventConsumer
  {
    const LiveEngine* engine;
    IStrategy* strategy;
    // The strategy's consumer index on every bus of this engine.
    uint32_t index;
    // Not on the bus: a callback that has more orders refused than the bus
    // holds would wait there for its own end.
    HeldEvents<QueuedOrderEvent> refused{};
    std::atomic<bool> isWoken{false};

    OrderEventConsumer(const LiveEngine* engine, IStrategy* strategy, uint32_t index)
        : engine(engine), strategy(strategy), index(index)
    {
    }

    void onQueuedOrderEvent(const QueuedOrderEvent& queued)
    {
      if (queued.owner && *queued.owner != strategy->id())
      {
        return;
      }
      if (!queued.isWakeUp)
      {
        hand(queued);
        return;
      }
      isWoken = false;
      const Telling scope;
      refused.handOver([this](const QueuedOrderEvent& held)
                       { hand(held); });
    }

    void hand(const QueuedOrderEvent& queued)
    {
      // Reported while the run before this one was ending: the market data it
      // came after went with that run.
      if (queued.run == engine->_buses->run.load())
      {
        engine->_buses->awaitMarketData(index, queued.marketHead);
      }
      if (queued.owner)
      {
        engine->deliverTo(*strategy, queued.event);
      }
      else
      {
        strategy->onOrderEvent(queued.event);
      }
    }
  };

  // Before the buses, whose threads and rings use them until the buses are
  // destroyed.
  pool::Pool<BookUpdateEvent, config::DEFAULT_CONNECTOR_POOL_CAPACITY> bookPool;
  std::vector<std::unique_ptr<OrderEventConsumer>> orderConsumers;

  TradeBus trades;
  BookUpdateBus books;
  BarBus bars;
  OrderEventBus orders;

  std::atomic<uint64_t> run{0};
  // Some strategy has refused orders to hear of and was not woken.
  std::atomic<bool> refusedWait{false};

  QueuedOrderEvent queue(const OrderEvent& event, std::optional<SubscriberId> owner) const
  {
    // The run before the sequences: when the engine is started again in
    // between, they must not pass for those of the new run.
    const uint64_t now = run.load();
    return {.event = event,
            .owner = owner,
            .marketHead = {trades.claimedThrough(), books.claimedThrough(), bars.claimedThrough()},
            .run = now};
  }

  // Never waits for room on the bus: the next event wakes the strategy then.
  void wake(OrderEventConsumer& consumer)
  {
    if (consumer.isWoken.exchange(true))
    {
      return;
    }
    QueuedOrderEvent wakeUp;
    wakeUp.owner = consumer.strategy->id();
    wakeUp.isWakeUp = true;
    if (orders.tryPublish(std::move(wakeUp), std::chrono::microseconds{0}).second < 0)
    {
      consumer.isWoken = false;
      refusedWait = true;
    }
  }

  void wakeWhoWaits()
  {
    if (!refusedWait.load() || !refusedWait.exchange(false))
    {
      return;
    }
    for (const auto& consumer : orderConsumers)
    {
      if (!consumer->refused.empty())
      {
        wake(*consumer);
      }
    }
  }

  // Holds an order event back until consumer `index` has been handed the
  // market data published before the event was reported. A consumer that failed
  // is not waited for. The buses run: stop() ends them after the order events.
  void awaitMarketData(uint32_t index, const std::array<int64_t, 3>& head) const
  {
    const auto passed = [index](const auto& bus, int64_t seq)
    {
      return bus.consumerFailed(index) || bus.consumedThrough(index) >= seq;
    };
    BusyBackoff backoff;
    while (!(passed(trades, head[0]) && passed(books, head[1]) && passed(bars, head[2])))
    {
      backoff.pause();
    }
  }

  void stop()
  {
    // Order events first, while the market-data consumers they may be waiting
    // for still run.
    orders.stop();
    trades.stop();
    books.stop();
    bars.stop();
  }
};

LiveEngine::LiveEngine() : _buses(std::make_unique<Buses>())
{
  // A fill reported just before stop() still reaches its strategy.
  _buses->orders.enableDrainOnStop();
}

LiveEngine::~LiveEngine()
{
  _buses->stop();
  stopSubsystems();
}

void LiveEngine::addStrategy(IStrategy& strategy, SignalPath::Observer onSignal)
{
  const auto index = static_cast<uint32_t>(strategies().size());
  if (index == config::DEFAULT_EVENTBUS_MAX_CONSUMERS)
  {
    throw std::logic_error("a live engine takes at most " + std::to_string(index) +
                           " strategies");
  }

  attach(strategy, std::move(onSignal));
  _buses->trades.subscribe(&strategy);
  _buses->books.subscribe(&strategy);
  _buses->bars.subscribe(&strategy);
  _buses->orderConsumers.push_back(std::make_unique<Buses::OrderEventConsumer>(
      this, &strategy, index));
  // Parked: order events are rare next to market data, and a fourth spinning
  // consumer per strategy would cost more than their wake-up.
  _buses->orders.subscribeStatic(_buses->orderConsumers.back().get(), true,
                                 Buses::OrderEventBus::WaitMode::PARKED);
}

void LiveEngine::startFeed()
{
  ++_buses->run;
  _buses->trades.start();
  _buses->books.start();
  _buses->bars.start();
  _buses->orders.start();
}

// Once the consumer threads are gone, order events run on the threads that
// report them.
void LiveEngine::stopFeed()
{
  _buses->stop();
  _buses->refusedWait = false;
  for (const auto& consumer : _buses->orderConsumers)
  {
    consumer->isWoken = false;
    consumer->refused.handOver([this](const QueuedOrderEvent& held)
                               { holdRefused(held.event); });
  }
}

void LiveEngine::publishTrade(const TradeEvent& event)
{
  _buses->trades.publish(event);
  _buses->wakeWhoWaits();
  if (const auto recorder = _recorder.get())
  {
    recorder->onTrade(event);
  }
}

void LiveEngine::publishBar(const BarEvent& event)
{
  _buses->bars.publish(event);
  _buses->wakeWhoWaits();
}

std::optional<pool::Handle<BookUpdateEvent>> LiveEngine::acquireBook()
{
  auto event = _buses->bookPool.acquire();
  if (event)
  {
    BookUpdateEvent& book = **event;
    book.clear();
    BookUpdate& update = book.update;
    update.symbol = {};
    update.instrument = InstrumentType::Spot;
    update.type = BookUpdateType::SNAPSHOT;
    update.exchangeTsNs = UnixNanos{0};
    update.systemTsNs = UnixNanos{0};
    update.strike.reset();
    update.expiry.reset();
    update.optionType.reset();
    book.seq = 0;
    book.prevSeq = 0;
    book.recvNs = MonoNanos{0};
    book.publishTsNs = MonoNanos{0};
    book.tickSequence = 0;
    book.sourceExchange = InvalidExchangeId;
  }
  return event;
}

void LiveEngine::publishBook(pool::Handle<BookUpdateEvent> event)
{
  // The recorder first: once published the event belongs to the bus.
  if (const auto recorder = _recorder.get())
  {
    recorder->onBookUpdate(*event);
  }
  _buses->books.publish(std::move(event));
  _buses->wakeWhoWaits();
}

void LiveEngine::reportOrderEvent(const OrderEvent& event)
{
  // On the calling thread, so that a Modify emitted from now on is judged
  // against what is left.
  if (!event.isOfEarlierOrder)
  {
    signals().orders().countFill(event.order.id, event.fillQty);
  }

  // Not running: there is no consumer thread to hand it to.
  if (_buses->orders.publish(_buses->queue(event, ownerOf(event.order.id))) < 0)
  {
    deliver(event);
    return;
  }
  _buses->wakeWhoWaits();
}

void LiveEngine::report(const OrderEvent& event)
{
  const std::optional<SubscriberId> owner = ownerOf(event.order.id);
  const auto consumer =
      std::find_if(_buses->orderConsumers.begin(), _buses->orderConsumers.end(),
                   [&owner](const auto& each)
                   { return each->strategy->id() == owner; });
  if (!_buses->orders.running() || consumer == _buses->orderConsumers.end())
  {
    reportOrderEvent(event);
    return;
  }
  (*consumer)->refused.add(_buses->queue(event, owner));
  // What it was refused in answer to a refusal waits for the next event, as on
  // the runner: a strategy that sends every refused order again would keep the
  // thread busy for good.
  if (tellingRefused)
  {
    _buses->refusedWait = true;
  }
  else
  {
    _buses->wake(**consumer);
  }
}

void LiveEngine::drain() const
{
  const Buses& buses = *_buses;
  const auto heads = [&]
  {
    return std::array<int64_t, 4>{buses.trades.claimedThrough(), buses.books.claimedThrough(),
                                  buses.bars.claimedThrough(), buses.orders.claimedThrough()};
  };
  const auto consumed = [](const auto& bus, int64_t seq)
  {
    const uint32_t n = bus.consumerCount();
    for (uint32_t i = 0; i < n; ++i)
    {
      if (!bus.consumerFailed(i) && bus.consumedThrough(i) < seq)
      {
        return false;
      }
    }
    return true;
  };
  BusyBackoff backoff;
  while (buses.orders.running())
  {
    const auto before = heads();
    if (consumed(buses.trades, before[0]) && consumed(buses.books, before[1]) &&
        consumed(buses.bars, before[2]) && consumed(buses.orders, before[3]) &&
        heads() == before)
    {
      return;
    }
    backoff.pause();
  }
}

}  // namespace lrvx
