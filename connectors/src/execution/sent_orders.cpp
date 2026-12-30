/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx-connectors/execution/sent_orders.h"

#include <lrvx/execution/order_price_rule.h>
#include <lrvx/log/log.h>
#include <lrvx/util/concurrency/thread_body.h>

#include <algorithm>
#include <condition_variable>
#include <exception>
#include <mutex>
#include <system_error>
#include <utility>

namespace lrvx
{

namespace
{

// A client order id may be used again once its order is over, so the venue can
// answer with an older order. The slack covers clocks that disagree.
constexpr int64_t kClockSlackMs = 60'000;

int64_t unixMs()
{
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

// Whether the answer is still wanted: nobody else has learned the order's fate,
// and the id has not been given to a newer order.
bool isStillLost(const OrderTracker& tracker, const SentOrder& sent)
{
  const auto state = tracker.get(sent.order.id);
  return state && !state->isTerminal() && state->exchangeOrderId.empty() &&
         state->createdAt <= sent.openedAt;
}

}  // namespace

void SentOrder::markSent()
{
  sentUnixMs = unixMs();
  sentAt = now();
}

// Co-owned by the search thread and by every answer on its way, so both can
// outlive the owner.
struct SentOrders::State
{
  OrderTracker* tracker{nullptr};
  Ask ask;
  Reject reject;

  std::mutex mutex;
  std::condition_variable cv;
  LostOrderTiming timing;
  std::vector<std::shared_ptr<SentOrder>> waiting;
  bool stopping{false};

  bool isStopping()
  {
    std::lock_guard lock(mutex);
    return stopping;
  }
};

// One pass over an order's lookups.
struct SentOrders::Round
{
  std::shared_ptr<SentOrder> sent;
  TimePoint startedAt{};
  size_t next{0};
};

SentOrders::SentOrders(OrderTracker* tracker, std::chrono::milliseconds acceptWindow, Ask ask,
                       Reject reject)
    : _state(std::make_shared<State>())
{
  _state->tracker = tracker;
  _state->timing.acceptWindow = acceptWindow;
  _state->ask = std::move(ask);
  _state->reject = std::move(reject);
}

SentOrders::~SentOrders() { stop(); }

void SentOrders::setTiming(LostOrderTiming timing)
{
  std::lock_guard lock(_state->mutex);
  _state->timing = std::move(timing);
}

std::shared_ptr<SentOrder> SentOrders::open(const Order& order, std::vector<LookupRequest> lookups)
{
  if (!_state->tracker->onSubmitted(order, "", std::to_string(order.id)))
  {
    _state->reject(order, _state->tracker->exists(order.id)
                              ? std::string(kRejectDuplicateOrderId)
                              : "the order tracker is full of live orders: give it to the "
                                "connector with setOrderTracker, so that finished ones are "
                                "dropped, or create it with a larger capacity");
    return nullptr;
  }
  auto sent = std::make_shared<SentOrder>();
  sent->openedAt = now();
  sent->order = order;
  sent->lookups = std::move(lookups);
  sent->markSent();
  return sent;
}

void SentOrders::settle(const std::shared_ptr<SentOrder>& sent, const VenueAck& ack)
{
  const auto state = _state;
  const Order& order = sent->order;
  switch (ack.outcome)
  {
    case RequestOutcome::Accepted:
      state->tracker->onExchangeOrderId(order.id, ack.orderId, sent->openedAt);
      return;
    case RequestOutcome::Refused:
      if (state->tracker->onRejected(order.id, ack.reason, sent->openedAt))
      {
        state->reject(order, ack.reason);
      }
      return;
    case RequestOutcome::Unknown:
      LRVX_LOG_WARN("[SentOrders] Not known whether the venue has order "
                    << order.id << ", asking it: " << ack.reason);
      sent->reason = ack.reason;
      search(sent);
      return;
  }
}

void SentOrders::search(const std::shared_ptr<SentOrder>& sent)
{
  {
    std::lock_guard lock(_state->mutex);
    if (_state->stopping)
    {
      return;
    }
    if (!_thread.joinable())
    {
      try
      {
        _thread = makeThread("lost-order-search",
                             [state = _state]
                             {
                               run(state);
                             });
      }
      catch (const std::system_error& e)
      {
        // The next lost order tries again.
        LRVX_LOG_ERROR("[SentOrders] No thread to ask the venue about order "
                       << sent->order.id << " on: " << e.what());
      }
    }
  }
  askLater(_state, sent);
}

void SentOrders::askLater(const std::shared_ptr<State>& state,
                          const std::shared_ptr<SentOrder>& sent)
{
  std::lock_guard lock(state->mutex);
  if (state->stopping)
  {
    return;
  }
  const auto& delays = state->timing.delays;
  sent->due = std::chrono::steady_clock::now() +
              (sent->rounds < delays.size() ? delays[sent->rounds] : state->timing.repeat);
  if (sent->rounds > 0 && sent->rounds == delays.size())
  {
    LRVX_LOG_ERROR("[SentOrders] Still not known whether the venue has order "
                   << sent->order.id << ", it stays open: " << sent->reason
                   << "; last answer: " << sent->lastLookup);
  }
  state->waiting.push_back(sent);
  state->cv.notify_one();
}

void SentOrders::run(const std::shared_ptr<State>& state)
{
  for (;;)
  {
    auto round = std::make_shared<Round>();
    {
      std::unique_lock lock(state->mutex);
      for (;;)
      {
        if (state->stopping)
        {
          return;
        }
        const auto first = std::min_element(state->waiting.begin(), state->waiting.end(),
                                            [](const auto& a, const auto& b)
                                            {
                                              return a->due < b->due;
                                            });
        if (first == state->waiting.end())
        {
          state->cv.wait(lock);
          continue;
        }
        if (const auto due = (*first)->due; due > std::chrono::steady_clock::now())
        {
          state->cv.wait_until(lock, due);
          continue;
        }
        round->sent = *first;
        state->waiting.erase(first);
        break;
      }
    }
    ++round->sent->rounds;
    round->startedAt = now();
    try
    {
      ask(state, round);
    }
    catch (const std::exception& e)
    {
      LRVX_LOG_ERROR("[SentOrders] Asking about order " << round->sent->order.id
                                                        << " failed: " << e.what());
      if (!state->isStopping() && isStillLost(*state->tracker, *round->sent))
      {
        askLater(state, round->sent);
      }
    }
  }
}

void SentOrders::ask(const std::shared_ptr<State>& state, const std::shared_ptr<Round>& round)
{
  const std::shared_ptr<SentOrder> sent = round->sent;
  if (state->isStopping() || !isStillLost(*state->tracker, *sent))
  {
    return;
  }
  if (round->next < sent->lookups.size())
  {
    const LookupRequest& request = sent->lookups[round->next++];
    state->ask(*sent, request,
               [state, round](OrderLookup answer)
               {
                 onAnswer(state, round, answer);
               });
    return;
  }

  std::chrono::milliseconds acceptWindow{};
  {
    std::lock_guard lock(state->mutex);
    acceptWindow = state->timing.acceptWindow;
  }
  if (round->startedAt < sent->sentAt + acceptWindow)
  {
    sent->lastLookup = "no such order yet";
    askLater(state, sent);
    return;
  }
  const std::string reason = "the venue has no such order: " + sent->reason;
  if (state->tracker->onRejected(sent->order.id, reason, sent->openedAt))
  {
    state->reject(sent->order, reason);
  }
}

void SentOrders::onAnswer(const std::shared_ptr<State>& state, const std::shared_ptr<Round>& round,
                          const OrderLookup& answer)
{
  const std::shared_ptr<SentOrder>& sent = round->sent;
  if (state->isStopping() || !isStillLost(*state->tracker, *sent))
  {
    return;
  }
  const bool isOlder = answer.createdMs > 0 && answer.createdMs + kClockSlackMs < sent->sentUnixMs;
  if (answer.outcome == OrderLookup::Outcome::Absent ||
      (answer.outcome == OrderLookup::Outcome::Found && isOlder))
  {
    ask(state, round);
    return;
  }
  if (answer.outcome == OrderLookup::Outcome::Found && !answer.exchangeOrderId.empty())
  {
    LRVX_LOG_INFO("[SentOrders] The venue has order " << sent->order.id << " as "
                                                      << answer.exchangeOrderId);
    state->tracker->onExchangeOrderId(sent->order.id, answer.exchangeOrderId, sent->openedAt);
    return;
  }
  sent->lastLookup = answer.reason;
  askLater(state, sent);
}

void SentOrders::stop()
{
  {
    std::lock_guard lock(_state->mutex);
    _state->stopping = true;
    _state->waiting.clear();
  }
  _state->cv.notify_all();
  if (!_thread.joinable())
  {
    return;
  }
  if (_thread.get_id() == std::this_thread::get_id())
  {
    _thread.detach();
  }
  else
  {
    _thread.join();
  }
}

}  // namespace lrvx
