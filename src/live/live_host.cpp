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

}  // namespace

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
  strategy.setPositionManager(positions.get());
  _positions.emplace(strategy.id(), Positions{&strategy, std::move(positions)});
  _handlers.push_back(_signals.handler(std::move(onSignal)));
  strategy.setSignalHandler(_handlers.back().get());
  _strategies.push_back(&strategy);
}

void LiveHost::seedPosition(const IStrategy& strategy, SymbolId symbol, Quantity position,
                            Price avgEntry)
{
  const auto positions = positionsOf(strategy);
  if (!positions)
  {
    throw std::invalid_argument("the " + withId(strategy) + " is not attached here");
  }
  if (const Quantity held = positions->getPosition(symbol); held.raw() != 0)
  {
    throw std::invalid_argument(
        "the " + withId(strategy) + " already holds " + std::to_string(held.toDouble()) +
        " of symbol " + std::to_string(symbol) +
        "; a position is seeded once, before any fill is reported");
  }
  if (position.raw() > 0)
  {
    positions->openLong(symbol, avgEntry, position);
  }
  else if (position.raw() < 0)
  {
    positions->openShort(symbol, avgEntry, Quantity::fromRaw(-position.raw()));
  }
}

std::shared_ptr<MultiModePositionTracker> LiveHost::positionsOf(const IStrategy& strategy) const
{
  const auto it = _positions.find(strategy.id());
  // Another strategy may have the id of an attached one.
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
  }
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
  for (IStrategy* strategy : _strategies)
  {
    strategy->stop();
  }
  stopSubsystems();
}

// An order a strategy emits from its start() or stop() finds the executor
// running.
void LiveHost::startParts()
{
  _signals.startExecutor();
  _recorder.start();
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

void LiveHost::deliverTo(IStrategy& owner, const OrderEvent& event) const
{
  // The positions first, as in the backtest runner: what the strategy reads
  // from inside its on_fill already counts the fill.
  if (const auto positions = positionsOf(owner))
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
      strategy->onOrderEvent(event);
    }
    else if (strategy->id() == *owner)
    {
      deliverTo(*strategy, event);
      return;
    }
  }
}

}  // namespace lrvx
