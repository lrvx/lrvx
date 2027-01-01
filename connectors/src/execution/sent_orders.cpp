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
#include <atomic>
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

std::shared_ptr<SentOrder> makeSent(const Order& order, std::string clientOrderId,
                                    std::vector<LookupRequest> lookups)
{
  auto sent = std::make_shared<SentOrder>();
  sent->openedAt = now();
  sent->order = order;
  sent->clientOrderId = std::move(clientOrderId);
  sent->lookups = std::move(lookups);
  sent->markSent();
  return sent;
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
  OnReplace onReplace;
  std::atomic<bool> hasWarnedOfTracker{false};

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

  void accept(const SentOrder& sent, const std::string& exchangeOrderId)
  {
    if (!sent.isReplace)
    {
      tracker->onExchangeOrderId(sent.order.id, exchangeOrderId, sent.openedAt);
    }
    else if (const auto answer = tracker->onReplaceAccepted(sent.clientOrderId, exchangeOrderId))
    {
      onReplace(*answer, nullptr);
    }
  }

  void refuse(const SentOrder& sent, const std::string& reason)
  {
    if (!sent.isReplace)
    {
      if (tracker->onRejected(sent.order.id, reason, sent.openedAt))
      {
        reject(sent.order, reason);
      }
    }
    else if (const auto answer = tracker->onReplaceRefused(sent.clientOrderId))
    {
      onReplace(*answer, &reason);
    }
  }

  // Whether there is something left to ask: not when somebody else has learned
  // the order's fate, or when the id has been given to a newer order. A replace
  // that a report of the venue has told of ends here.
  bool isStillLost(const SentOrder& sent)
  {
    if (isStopping())
    {
      return false;
    }
    if (!sent.isReplace)
    {
      const auto state = tracker->get(sent.order.id);
      return state && !state->isTerminal() && state->exchangeOrderId.empty() &&
             state->createdAt <= sent.openedAt;
    }
    if (tracker->isReplacePending(sent.clientOrderId))
    {
      return true;
    }
    accept(sent, "");
    return false;
  }

  // Without the private stream nothing tells the tracker that an order is over.
  void warnOfDeafTracker()
  {
    const size_t half = tracker->capacity() / 2;
    if (hasWarnedOfTracker || tracker->hearsTheVenue() || tracker->totalOrderCount() < half ||
        tracker->activeOrderCount() < half || hasWarnedOfTracker.exchange(true))
    {
      return;
    }
    LRVX_LOG_WARN("[SentOrders] Half of the order tracker is live orders ("
                  << tracker->activeOrderCount() << " of " << tracker->capacity()
                  << "), and no private stream reports to it: give it to the connector with "
                     "setOrderTracker, or new orders will be refused once it is full");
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
                       Reject reject, OnReplace onReplace)
    : _state(std::make_shared<State>())
{
  _state->tracker = tracker;
  _state->timing.acceptWindow = acceptWindow;
  _state->ask = std::move(ask);
  _state->reject = std::move(reject);
  _state->onReplace = std::move(onReplace);
}

SentOrders::~SentOrders() { stop(); }

void SentOrders::setTiming(LostOrderTiming timing)
{
  std::lock_guard lock(_state->mutex);
  _state->timing = std::move(timing);
}

std::shared_ptr<SentOrder> SentOrders::open(const Order& order, std::vector<LookupRequest> lookups)
{
  std::string clientOrderId = std::to_string(order.id);
  if (!_state->tracker->onSubmitted(order, "", clientOrderId))
  {
    _state->reject(order, _state->tracker->exists(order.id)
                              ? std::string(kRejectDuplicateOrderId)
                              : "the order tracker is full of live orders: give it to the "
                                "connector with setOrderTracker, so that finished ones are "
                                "dropped, or create it with a larger capacity");
    return nullptr;
  }
  _state->warnOfDeafTracker();
  return makeSent(order, std::move(clientOrderId), std::move(lookups));
}

std::shared_ptr<SentOrder> SentOrders::openReplace(OrderId oldId, const Order& newOrder,
                                                   std::string clientOrderId,
                                                   std::vector<LookupRequest> lookups)
{
  if (!_state->tracker->onPendingReplace(oldId, newOrder, clientOrderId))
  {
    return nullptr;
  }
  auto sent = makeSent(newOrder, std::move(clientOrderId), std::move(lookups));
  sent->isReplace = true;
  return sent;
}

void SentOrders::settle(const std::shared_ptr<SentOrder>& sent, const VenueAck& ack)
{
  const auto state = _state;
  switch (ack.outcome)
  {
    case RequestOutcome::Accepted:
      state->accept(*sent, ack.orderId);
      return;
    case RequestOutcome::Refused:
      state->refuse(*sent, ack.reason);
      return;
    case RequestOutcome::Unknown:
      if (sent->isReplace && !state->isStillLost(*sent))
      {
        return;
      }
      LRVX_LOG_WARN("[SentOrders] Not known whether the venue has order "
                    << sent->clientOrderId << ", asking it: " << ack.reason);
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
                       << sent->clientOrderId << " on: " << e.what());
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
                   << sent->clientOrderId << ", it stays open: " << sent->reason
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
      LRVX_LOG_ERROR("[SentOrders] Asking about order " << round->sent->clientOrderId
                                                        << " failed: " << e.what());
      if (state->isStillLost(*round->sent))
      {
        askLater(state, round->sent);
      }
    }
  }
}

void SentOrders::ask(const std::shared_ptr<State>& state, const std::shared_ptr<Round>& round)
{
  const std::shared_ptr<SentOrder> sent = round->sent;
  if (!state->isStillLost(*sent))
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
  state->refuse(*sent, "the venue has no such order: " + sent->reason);
}

void SentOrders::onAnswer(const std::shared_ptr<State>& state, const std::shared_ptr<Round>& round,
                          const OrderLookup& answer)
{
  const std::shared_ptr<SentOrder>& sent = round->sent;
  if (!state->isStillLost(*sent))
  {
    return;
  }
  const bool isOlder = answer.createdMs > 0 && answer.createdMs + kClockSlackMs < sent->sentUnixMs;
  if (sent->isReplace && answer.outcome == OrderLookup::Outcome::Found && isOlder)
  {
    // The venue may count the age of the order from the one it replaced.
    sent->lastLookup = "the order with this client order id is older than the request";
    askLater(state, sent);
    return;
  }
  if (answer.outcome == OrderLookup::Outcome::Absent ||
      (answer.outcome == OrderLookup::Outcome::Found && isOlder))
  {
    ask(state, round);
    return;
  }
  if (answer.outcome == OrderLookup::Outcome::Found && !answer.exchangeOrderId.empty())
  {
    LRVX_LOG_INFO("[SentOrders] The venue has order " << sent->clientOrderId << " as "
                                                      << answer.exchangeOrderId);
    state->accept(*sent, answer.exchangeOrderId);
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
