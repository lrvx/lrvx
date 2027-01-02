/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/live/live_host.h"

#include <stdexcept>
#include <string>
#include <utility>

namespace lrvx
{

namespace
{

// A position tracker counts the events of orders under a subscriber id of its
// own, which no strategy may share.
constexpr SubscriberId kPositionTrackerId = 0xFEFEFEFEu;

std::string withId(const IStrategy& strategy)
{
  return "strategy with subscriber id " + std::to_string(strategy.id());
}

// A position, and what it has become.
bool isSameSide(Quantity held, Quantity now)
{
  return (held.raw() > 0) == (now.raw() > 0) && !held.isZero();
}

}  // namespace

LiveHost::LiveHost()
{
  _signals.setAnswerHandler([this](OrderEvent event)
                            { answerRefused(std::move(event)); });
}

void LiveHost::attach(IStrategy& strategy, SignalPath::Observer onSignal)
{
  if (_state != RunState::STOPPED)
  {
    throw std::logic_error("a strategy is added before start() or after stop()");
  }
  if (strategy.id() == kRunnerOrderIdSubscriber)
  {
    throw std::invalid_argument(
        "subscriber id " + std::to_string(strategy.id()) +
        " is the block the runner takes its own order ids from; give the strategy another id");
  }
  if (_positions.contains(strategy.id()))
  {
    throw std::invalid_argument(
        "a " + withId(strategy) +
        " is already attached; order ids are (subscriber id << 32) + n, so the two would "
        "issue the same ids. Give each strategy its own id");
  }

  auto positions = std::make_shared<MultiModePositionTracker>(kPositionTrackerId);
  positions->setSizeSteps([&strategy](SymbolId symbol)
                          { return strategy.sizeStep(symbol); });
  strategy.setPositionManager(positions.get());
  _positions.emplace(strategy.id(), Positions{&strategy, std::move(positions)});
  _handlers.push_back(_signals.handler(std::move(onSignal)));
  strategy.setSignalHandler(_handlers.back().get());
  _strategies.push_back(&strategy);
}

void LiveHost::seedPosition(const IStrategy& strategy, SymbolId symbol, Quantity position,
                            Price avgEntry)
{
  const Positions& host = attached(strategy);
  if (const Quantity held = host.tracker->getPosition(symbol); held.raw() != 0)
  {
    throw std::invalid_argument(
        "the " + withId(strategy) + " already holds " + std::to_string(held.toDouble()) +
        " of symbol " + std::to_string(symbol) +
        "; a position is seeded once, before any fill is reported");
  }
  host.tracker->setPosition(symbol, position, avgEntry);
  host.strategy->onPositionSet(symbol, avgEntry);
}

void LiveHost::correctPosition(const IStrategy& strategy, SymbolId symbol, Quantity position,
                               Price avgEntry)
{
  const auto& [owner, positions] = attached(strategy);
  const Quantity held = positions->getPosition(symbol);
  const Price entry = positions->getAverageEntryPrice(symbol).value_or(Price{});
  const bool keepsEntry = avgEntry.isZero() && isSameSide(held, position);
  positions->setPosition(symbol, position, keepsEntry ? entry : avgEntry);
  owner->onPositionSet(symbol, keepsEntry ? std::nullopt : std::optional(avgEntry));
}

const LiveHost::Positions& LiveHost::attached(const IStrategy& strategy) const
{
  const auto it = _positions.find(strategy.id());
  // Another strategy may have the id of an attached one.
  if (it == _positions.end() || it->second.strategy != &strategy)
  {
    throw std::invalid_argument("the " + withId(strategy) + " is not attached here");
  }
  return it->second;
}

std::shared_ptr<MultiModePositionTracker> LiveHost::positionsOf(const IStrategy& strategy) const
{
  const auto it = _positions.find(strategy.id());
  return it == _positions.end() || it->second.strategy != &strategy ? nullptr : it->second.tracker;
}

void LiveHost::start()
{
  RunState state = RunState::STOPPED;
  if (!_state.compare_exchange_strong(state, RunState::STARTING))
  {
    if (state == RunState::STARTING || state == RunState::RUNNING)
    {
      return;
    }
    throw std::logic_error("start() is called once stop() has returned, not while it is in progress");
  }
  try
  {
    startFeed();
    startParts();
  }
  catch (...)
  {
    started();
    throw;
  }
  started();
}

void LiveHost::stop()
{
  RunState state = _state.load();
  do
  {
    if (state != RunState::STARTING && state != RunState::RUNNING)
    {
      return;
    }
  } while (!_state.compare_exchange_weak(state, state == RunState::RUNNING
                                                    ? RunState::STOPPING
                                                    : RunState::STARTING_TO_STOP));
  if (state == RunState::RUNNING)
  {
    endRun();
  }
}

void LiveHost::started()
{
  RunState state = RunState::STARTING;
  if (!_state.compare_exchange_strong(state, RunState::RUNNING))
  {
    endRun();
    return;
  }
  tellRefused();
}

void LiveHost::endRun()
{
  // Also when a strategy throws: the host can be started again.
  struct Stopped
  {
    std::atomic<RunState>& state;
    ~Stopped() { state = RunState::STOPPED; }
  } const stopped{_state};

  stopFeed();
  callStrategies(
      [this]
      {
        for (IStrategy* strategy : _strategies)
        {
          strategy->stop();
        }
      });
  stopSubsystems();
}

// An order a strategy emits from its start() or stop() finds the executor
// running.
void LiveHost::startParts()
{
  _signals.startExecutor();
  _recorder.start();
  const InCallbacks scope{_callbacks};
  for (IStrategy* strategy : _strategies)
  {
    strategy->start();
  }
}

void LiveHost::stopSubsystems()
{
  _recorder.stop();
  _signals.stopExecutor();
}

std::optional<SubscriberId> LiveHost::ownerOf(OrderId id) const
{
  const SubscriberId owner = _signals.orders().issuerOf(id);
  return _positions.contains(owner) ? std::optional<SubscriberId>{owner} : std::nullopt;
}

void LiveHost::answerRefused(OrderEvent event)
{
  // Added first: a start() that is about to end either finds it there or is
  // over below.
  _refused.add(std::move(event));
  if (reportsOnItsThreads() && _state.load() == RunState::RUNNING)
  {
    _refused.handOver([this](const OrderEvent& held)
                      { report(held); });
  }
}

void LiveHost::tellRefused()
{
  if (_callbacks.load() != 0)
  {
    return;
  }
  // What a strategy is told here may make it send the order again, and an
  // executor may answer that one from inside the call.
  const InCallbacks scope{_callbacks};
  _refused.handOver([this](const OrderEvent& event)
                    { report(event); });
}

void LiveHost::deliverTo(IStrategy& owner, const OrderEvent& event) const
{
  const auto positions = positionsOf(owner);
  if (event.isFeeAlone())
  {
    std::optional<Price> entry;
    if (positions)
    {
      const SymbolId symbol = event.order.symbol;
      const Quantity held = positions->getPosition(symbol);
      event.dispatchTo(*positions);
      if (!isSameSide(held, positions->getPosition(symbol)))
      {
        entry = positions->getAverageEntryPrice(symbol);
      }
    }
    owner.onPositionSet(event.order.symbol, entry);
    return;
  }
  // The positions first, as in the backtest runner: what the strategy reads
  // from inside its on_fill already counts the fill.
  if (positions)
  {
    event.dispatchTo(*positions);
  }
  owner.onOrderEvent(event);
}

void LiveHost::deliver(const OrderEvent& event) const
{
  const std::optional<SubscriberId> owner = ownerOf(event.order.id);
  for (IStrategy* strategy : _strategies)
  {
    if (!owner)
    {
      // Nothing has traded, and no position here counts the fee.
      if (!event.isFeeAlone())
      {
        strategy->onOrderEvent(event);
      }
    }
    else if (strategy->id() == *owner)
    {
      deliverTo(*strategy, event);
      return;
    }
  }
}

}  // namespace lrvx
