/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx-connectors/hyperliquid/hyperliquid_user_stream.h"

#include "lrvx-connectors/hyperliquid/hl_info_requests_account.h"
#include "lrvx-connectors/hyperliquid/hl_ws_subscriptions.h"

#include <lrvx/execution/events/order_event.h>
#include <lrvx/util/base/time.h>
#include <lrvx/util/concurrency/thread_body.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <iterator>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace lrvx
{

namespace
{

// userFillsByTime answers at most this many fills per request.
constexpr size_t kPageSize = 2000;

// Acknowledged by the executor as PENDING_TRIGGER, never ACCEPTED.
bool isTriggerType(OrderType t)
{
  return t == OrderType::STOP_MARKET || t == OrderType::STOP_LIMIT ||
         t == OrderType::TAKE_PROFIT_MARKET || t == OrderType::TAKE_PROFIT_LIMIT ||
         t == OrderType::TRAILING_STOP;
}

bool isCancelStatus(std::string_view s)
{
  return s == "canceled" || s.ends_with("Canceled") || s == "scheduledCancel" ||
         s == "internalCancel";
}

bool isRejectStatus(std::string_view s) { return s == "rejected" || s.ends_with("Rejected"); }

int64_t wallClockMs()
{
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

void sortByTime(std::vector<hl::UserFill>& fills)
{
  std::stable_sort(fills.begin(), fills.end(),
                   [](const hl::UserFill& a, const hl::UserFill& b)
                   {
                     return a.time < b.time;
                   });
}

bool contains(const std::vector<uint64_t>& tids, uint64_t tid)
{
  return std::find(tids.begin(), tids.end(), tid) != tids.end();
}

}  // namespace

struct HyperliquidUserStream::Impl : std::enable_shared_from_this<Impl>
{
  // Messages dropped since the queue was found full for too long; handled
  // once everything queued before has run.
  struct Overflow
  {
    bool pending{false};
    size_t dropped{0};
    bool fills{false};
  };

  Impl(std::shared_ptr<hl::WsClient> ws_, std::shared_ptr<hl::InfoClient> info_,
       std::shared_ptr<HyperliquidOrderLedger> ledger_, OrderTracker* tracker_,
       OrderExecutionBus* bus_, std::shared_ptr<ILogger> logger_,
       HyperliquidUserStreamConfig config_, HyperliquidUserStreamHandlers handlers_)
      : ws(std::move(ws_)),
        info(std::move(info_)),
        ledger(std::move(ledger_)),
        tracker(tracker_),
        bus(bus_),
        logger(std::move(logger_)),
        config(std::move(config_)),
        handlers(std::move(handlers_))
  {
    if (config.resumeFrom)
    {
      haveWatermark = true;
      wm.timeMs = config.resumeFrom->timeMs;
      for (uint64_t tid : config.resumeFrom->tidsAtTime)
      {
        if (!contains(wm.tidsAtTime, tid))
        {
          wm.tidsAtTime.push_back(tid);
        }
      }
    }
    viewWatermark = wm;
  }

  // Strand: every input becomes a task; the thread that finds the strand idle
  // runs the queue until it is empty, so handlers never overlap and a
  // callback arriving on the running thread (an info request failing before
  // send() returns) is queued instead of re-entering.
  //
  // Every input carries the session it belongs to (stop() ends a session),
  // so an input of a stopped session is never queued, and a task that was
  // running when its session ended stops at its next output.

  enum class Input : uint8_t
  {
    kOther,
    // A userFills message, an answer of userFillsByTime or the end of a wait
    // for a fill's order: dropping one leaves fills to fetch again.
    kFills,
  };

  using Clock = std::chrono::steady_clock;

  struct Unpassed
  {
    hl::UserFill fill;
    Clock::time_point came;
  };

  void post(uint64_t inputSession, Input kind, std::function<void()> task)
  {
    {
      std::unique_lock<std::mutex> lock(queueMutex);
      if (!acceptsLocked(inputSession))
      {
        return;
      }
      // The running thread cannot wait for itself to make room. Nor can a
      // delivery while the websocket client is stopping: stop() waits for the
      // delivery, and the stream's thread may be the one calling it.
      const bool self = draining && drainer == std::this_thread::get_id();
      if (!self && !overflow.pending && queue.size() >= maxQueued && !ws->stopping())
      {
        ++waitingForRoom;
        const bool room = roomFreed.wait_for(lock, config.queueFullWait,
                                             [&]
                                             {
                                               return !acceptsLocked(inputSession) ||
                                                      overflow.pending ||
                                                      queue.size() < maxQueued || ws->stopping();
                                             });
        --waitingForRoom;
        if (!acceptsLocked(inputSession))
        {
          return;
        }
        if (!room)
        {
          overflow.pending = true;
          roomFreed.notify_all();
        }
      }
      if (overflow.pending)
      {
        ++overflow.dropped;
        overflow.fills = overflow.fills || kind == Input::kFills;
        return;
      }
      queue.push_back(std::move(task));
      if (draining)
      {
        return;
      }
      draining = true;
      drainer = std::this_thread::get_id();
    }
    // A handler may destroy the stream, and with it the owner's reference.
    const std::shared_ptr<Impl> keep = shared_from_this();
    drain();
  }

  bool acceptsLocked(uint64_t inputSession) const
  {
    return !stopped && inputSession == session.load(std::memory_order_relaxed);
  }

  void drain()
  {
    for (;;)
    {
      std::function<void()> task;
      Overflow overflowed;
      {
        std::lock_guard<std::mutex> lock(queueMutex);
        if (stopped || (queue.empty() && !overflow.pending))
        {
          if (stopped)
          {
            queue.clear();
            overflow = {};
            resetSession();
          }
          draining = false;
          drainer = {};
          idle.notify_all();
          return;
        }
        if (!queue.empty())
        {
          task = std::move(queue.front());
          queue.pop_front();
          if (waitingForRoom > 0)
          {
            roomFreed.notify_one();
          }
        }
        else
        {
          // Everything queued before the overflow has run.
          overflowed = overflow;
          overflow = {};
        }
        runningSession = session.load(std::memory_order_relaxed);
      }
      if (task)
      {
        task();
      }
      else
      {
        onOverflow(overflowed);
      }
      if (halted())
      {
        // Stopped from inside the task, and possibly started again: the new
        // session begins with none of the old one's state.
        resetSession();
      }
    }
  }

  // Strand state only, so the caller is the running thread or no thread
  // runs the strand.
  void resetSession()
  {
    ++gap.generation;
    gap.active = false;
    gap.initial = false;
    gap.awaitingConnection = false;
    gap.refetch = false;
    gap.held.clear();
    unpassed.clear();
    gap.snapshotOldest.reset();
    gap.snapshotMark.reset();
    lossFrom.reset();
    setCatchingUp(false);
  }

  bool halted() const noexcept { return session.load(std::memory_order_acquire) != runningSession; }

  // Called by the websocket client's stop(), before it waits for a delivery
  // that may be waiting here for room. Taking the lock first means a waiter
  // is either already asleep, and woken, or still to test ws->stopping().
  void onClientStopping()
  {
    {
      std::lock_guard<std::mutex> lock(queueMutex);
    }
    roomFreed.notify_all();
  }

  bool start()
  {
    uint64_t s = 0;
    {
      std::lock_guard<std::mutex> lock(queueMutex);
      if (started)
      {
        return true;
      }
      started = true;
      stopped = false;
      s = session.load(std::memory_order_relaxed);
    }

    // Queued before any subscription, so it runs before anything the new
    // subscriptions deliver: live fills are held back from the start. A
    // subscription another holder keeps alive brings no snapshot, so the
    // session cannot wait for one.
    post(s, Input::kFills,
         [this]
         {
           if (haveWatermark)
           {
             openGap(std::nullopt);
           }
           else
           {
             openInitial();
           }
         });

    std::vector<hl::SubscriptionId> ids;
    ids.push_back(subscribe(s, hl::sub::OrderUpdates{config.user}, &Impl::onOrderUpdates));
    ids.push_back(subscribe(s, hl::sub::UserFills{config.user, false}, &Impl::onUserFills));
    ids.push_back(subscribe(s, hl::sub::UserEvents{config.user}, &Impl::onUserEvent));
    if (config.clearinghouseState)
    {
      std::optional<std::string> dex;
      if (!config.dex.empty())
      {
        dex = config.dex;
      }
      ids.push_back(
          subscribe(s, hl::sub::ClearinghouseState{config.user, dex}, &Impl::onClearinghouseState));
    }
    if (config.spotState)
    {
      ids.push_back(
          subscribe(s, hl::sub::SpotState{config.user, std::nullopt}, &Impl::onSpotState));
    }
    if (config.ledgerUpdates)
    {
      ids.push_back(
          subscribe(s, hl::sub::UserNonFundingLedgerUpdates{config.user}, &Impl::onLedgerUpdates));
    }
    if (config.twap)
    {
      ids.push_back(
          subscribe(s, hl::sub::UserTwapSliceFills{config.user}, &Impl::onTwapSliceFills));
      ids.push_back(subscribe(s, hl::sub::UserTwapHistory{config.user}, &Impl::onTwapHistory));
    }

    const bool refused = std::find(ids.begin(), ids.end(), hl::SubscriptionId{0}) != ids.end();
    bool stoppedMeanwhile = false;
    {
      std::lock_guard<std::mutex> lock(queueMutex);
      stoppedMeanwhile = !acceptsLocked(s);
      if (!stoppedMeanwhile && !refused)
      {
        subscriptions.insert(subscriptions.end(), ids.begin(), ids.end());
      }
    }
    if (stoppedMeanwhile || refused)
    {
      for (hl::SubscriptionId id : ids)
      {
        if (id != 0)
        {
          ws->unsubscribe(id);
        }
      }
    }
    if (refused && !stoppedMeanwhile)
    {
      logError("hyperliquid user stream: not started for " + config.user +
               ": the websocket client refused a subscription (one user stream per connection)");
      stop();
      return false;
    }
    return true;
  }

  void stop()
  {
    std::vector<hl::SubscriptionId> ids;
    bool inside = false;
    {
      std::lock_guard<std::mutex> lock(queueMutex);
      session.fetch_add(1, std::memory_order_release);
      stopped = true;
      started = false;
      ids.swap(subscriptions);
      queue.clear();
      overflow = {};
      inside = draining && drainer == std::this_thread::get_id();
    }
    roomFreed.notify_all();
    for (hl::SubscriptionId id : ids)
    {
      if (id != 0)
      {
        ws->unsubscribe(id);
      }
    }
    if (inside)
    {
      return;
    }
    std::unique_lock<std::mutex> lock(queueMutex);
    idle.wait(lock,
              [this]
              {
                return !draining;
              });
    resetSession();
  }

  template <typename S>
  hl::SubscriptionId subscribe(uint64_t s, const S& subscription,
                               void (Impl::*handle)(const typename S::Data&))
  {
    using Data = typename S::Data;
    constexpr Input kind = std::is_same_v<S, hl::sub::UserFills> ? Input::kFills : Input::kOther;
    std::weak_ptr<Impl> weak = weak_from_this();
    const std::string feed{subscription.json()};
    const hl::SubscriptionId id = ws->subscribe(
        subscription,
        [weak, handle, s](const Data& data)
        {
          const std::shared_ptr<Impl> self = weak.lock();
          if (!self)
          {
            return;
          }
          Impl* raw = self.get();
          self->post(s, kind,
                     [raw, handle, data]
                     {
                       (raw->*handle)(data);
                     });
        },
        [weak, feed, s](std::string_view error, std::string_view data)
        {
          const std::shared_ptr<Impl> self = weak.lock();
          if (!self)
          {
            return;
          }
          // The venue's refusal of the subscription carries the subscription
          // itself; anything else is a message that did not decode.
          if constexpr (std::is_same_v<S, hl::sub::UserFills>)
          {
            if (data != feed)
            {
              Impl* raw = self.get();
              self->post(s, Input::kFills,
                         [raw, reason = std::string{error}]
                         {
                           raw->onUndecodableFills(reason);
                         });
              return;
            }
          }
          self->logWarn("hyperliquid user stream: " + feed + ": " + std::string{error});
        });
    if (id == 0)
    {
      logError("hyperliquid user stream: the websocket client refused the subscription " + feed);
    }
    return id;
  }

  void onUserFills(const hl::WsUserFills& data)
  {
    std::vector<hl::UserFill> fills = data.fills;
    sortByTime(fills);
    if (data.isSnapshot.value_or(false))
    {
      onSnapshot(std::move(fills));
    }
    else
    {
      onLiveFills(std::move(fills));
    }
  }

  // The newest fill of a time-ordered list, with every trade id at its time;
  // time 0 when the list is empty.
  static HyperliquidFillWatermark newestOf(const std::vector<hl::UserFill>& fills)
  {
    HyperliquidFillWatermark mark;
    if (fills.empty())
    {
      return mark;
    }
    mark.timeMs = fills.back().time;
    for (const auto& f : fills)
    {
      if (f.time == mark.timeMs && !contains(mark.tidsAtTime, f.tid))
      {
        mark.tidsAtTime.push_back(f.tid);
      }
    }
    return mark;
  }

  void anchor(HyperliquidFillWatermark mark)
  {
    haveWatermark = true;
    wm = std::move(mark);
    publishWatermark();
  }

  void onSnapshot(std::vector<hl::UserFill> fills)
  {
    if (gap.active && gap.initial)
    {
      // Judged against the watermark the pending answer sets.
      HyperliquidFillWatermark mark = newestOf(fills);
      if (!gap.snapshotMark || mark.timeMs >= gap.snapshotMark->timeMs)
      {
        gap.snapshotMark = std::move(mark);
      }
      gap.held.insert(gap.held.end(), std::make_move_iterator(fills.begin()),
                      std::make_move_iterator(fills.end()));
      return;
    }
    if (!haveWatermark)
    {
      // The first request failed and no live fill has set a watermark yet.
      anchor(newestOf(fills));
      return;
    }

    std::optional<int64_t> oldest;
    if (!fills.empty())
    {
      oldest = fills.front().time;
    }
    gap.held.insert(gap.held.end(), std::make_move_iterator(fills.begin()),
                    std::make_move_iterator(fills.end()));
    openGap(oldest);
  }

  // Closes the gap from the watermark; fills already held stay held.
  void openGap(std::optional<int64_t> snapshotOldest)
  {
    // The frames of the time the gap covers are not sent again.
    passUnpassed(Clock::time_point::max());
    if (halted())
    {
      return;
    }
    ++gap.generation;
    gap.active = true;
    gap.initial = false;
    gap.attempts = 0;
    gap.awaitingConnection = false;
    gap.firstPage = true;
    gap.startTime = wm.timeMs;
    gap.snapshotOldest = snapshotOldest;
    setCatchingUp(true);
    requestPage();
  }

  void onLiveFills(std::vector<hl::UserFill> fills)
  {
    if (gap.active)
    {
      gap.held.insert(gap.held.end(), std::make_move_iterator(fills.begin()),
                      std::make_move_iterator(fills.end()));
      return;
    }
    // The first request failed: live fills are all new, and the first one
    // passed on sets the watermark. It does not wait.
    const bool setsWatermark = !haveWatermark && !fills.empty();
    if (setsWatermark)
    {
      haveWatermark = true;
    }
    const Clock::time_point now = Clock::now();
    for (hl::UserFill& f : fills)
    {
      unpassed.push_back({std::move(f), now});
    }
    passUnpassed(setsWatermark ? now : Clock::time_point::min());
  }

  // An order modified before its oid was heard leaves two that a new oid may be
  // of, and a fill does not tell which. The frame that does comes right after.
  bool awaitsOwner(const hl::UserFill& f) const
  {
    return f.cloid && !ledger->findByOid(f.oid) && ledger->possibleOwners(*f.cloid, f.oid) > 1;
  }

  // Fills that came by `overdue` wait for their order no longer.
  void passUnpassed(Clock::time_point overdue)
  {
    while (!unpassed.empty() && !halted())
    {
      const Unpassed next = unpassed.front();
      if (next.came > overdue && awaitsOwner(next.fill))
      {
        if (awaitOwner(next))
        {
          return;
        }
        overdue = Clock::time_point::max();
      }
      unpassed.pop_front();
      passFill(next.fill);
    }
  }

  // Sets the timer for the end of the wait, the same end however often it is set.
  // Returns false when no thread could be started for it.
  bool awaitOwner(const Unpassed& next)
  {
    const auto left = std::chrono::ceil<std::chrono::milliseconds>(
        next.came + config.fillOwnerWait - Clock::now());
    const std::string noTimer = schedule(
        std::max(left, std::chrono::milliseconds{0}),
        [weak = weak_from_this(), s = runningSession, tid = next.fill.tid, came = next.came]
        {
          const std::shared_ptr<Impl> self = weak.lock();
          if (!self)
          {
            return;
          }
          self->post(s, Input::kFills,
                     [raw = self.get(), tid, came]
                     {
                       if (raw->unpassed.empty() || raw->unpassed.front().fill.tid != tid)
                       {
                         return;
                       }
                       if (raw->awaitsOwner(raw->unpassed.front().fill))
                       {
                         raw->logWarn(
                             "hyperliquid user stream: nothing told in time which order "
                             "fill " +
                             std::to_string(tid) +
                             " is of; it goes to the earliest of its cloid without an "
                             "oid");
                       }
                       raw->passUnpassed(came);
                     });
        });
    if (!noTimer.empty())
    {
      logWarn("hyperliquid user stream: no thread to wait for the order of a fill on (" + noTimer +
              "); passing it on at once");
      return false;
    }
    return true;
  }

  // Without a watermark: the account's most recent fills set it. Fills
  // already held stay held.
  void openInitial()
  {
    ++gap.generation;
    gap.active = true;
    gap.initial = true;
    gap.attempts = 0;
    gap.awaitingConnection = false;
    setCatchingUp(true);
    requestLatest();
  }

  // The pending request again, as a retry of the current one.
  void resend()
  {
    if (gap.initial)
    {
      requestLatest();
    }
    else
    {
      requestPage();
    }
  }

  // A failed request of the current gap: sent again later, or false when it
  // has had all its attempts.
  bool retry(std::string_view what, const std::string& error)
  {
    if (hl::isConnectionError(error) && !ws->connected())
    {
      logWarn("hyperliquid user stream: " + std::string{what} +
              " found no connection, sending it again when the websocket connects: " + error);
      gap.awaitingConnection = true;
      return true;
    }
    if (static_cast<size_t>(gap.attempts) >= config.retryDelays.size())
    {
      return false;
    }
    const std::chrono::milliseconds delay = config.retryDelays[gap.attempts++];
    logWarn("hyperliquid user stream: " + std::string{what} + " failed, retrying in " +
            std::to_string(delay.count()) + " ms: " + error);
    if (delay.count() <= 0)
    {
      resend();
      return true;
    }
    const uint64_t generation = gap.generation;
    const uint64_t s = runningSession;
    std::weak_ptr<Impl> weak = weak_from_this();
    const std::string noTimer =
        schedule(delay,
                 [weak, generation, s]
                 {
                   const std::shared_ptr<Impl> self = weak.lock();
                   if (!self)
                   {
                     return;
                   }
                   Impl* raw = self.get();
                   self->post(s, Input::kFills,
                              [raw, generation]
                              {
                                if (raw->gap.active && generation == raw->gap.generation)
                                {
                                  raw->resend();
                                }
                              });
                 });
    if (!noTimer.empty())
    {
      logWarn("hyperliquid user stream: no thread to wait out the retry delay on (" + noTimer +
              "); retrying at once");
      resend();
    }
    return true;
  }

  int attemptsMade() const { return gap.attempts + 1; }

  // Queued each time the websocket client's connection opens.
  void onWsConnected()
  {
    if (gap.active && gap.awaitingConnection)
    {
      gap.awaitingConnection = false;
      resend();
    }
  }

  // Timer: one thread, started at the first delay, that runs the one pending
  // task when it is due. One is enough: a retry is pending only while a gap is
  // open, and a fill waits for its order only while none is. The thread holds
  // the timer, not the stream, so the stream can go while it waits.

  struct Timer
  {
    std::mutex mutex;
    std::condition_variable cv;
    bool quit{false};
    std::optional<Clock::time_point> due;
    std::function<void()> task;
    std::thread thread;
  };

  // Empty when the task is pending, or dropped because the timer has quit;
  // otherwise why no thread could be started to run it, and nothing is
  // pending.
  std::string schedule(std::chrono::milliseconds delay, std::function<void()> task)
  {
    {
      std::lock_guard<std::mutex> lock(timer->mutex);
      if (timer->quit)
      {
        return {};
      }
      timer->due = Clock::now() + delay;
      timer->task = std::move(task);
      if (!timer->thread.joinable())
      {
        try
        {
          timer->thread = makeThread("hl-user-timer",
                                     [t = timer]
                                     {
                                       runTimer(*t);
                                     });
        }
        catch (const std::system_error& e)
        {
          timer->due.reset();
          timer->task = nullptr;
          return std::string{"std::system_error: "} + e.what();
        }
      }
    }
    timer->cv.notify_all();
    return {};
  }

  static void runTimer(Timer& t)
  {
    std::unique_lock<std::mutex> lock(t.mutex);
    while (!t.quit)
    {
      if (!t.due)
      {
        t.cv.wait(lock);
        continue;
      }
      if (Clock::now() < *t.due)
      {
        t.cv.wait_until(lock, *t.due);
        continue;
      }
      std::function<void()> task = std::move(t.task);
      t.task = nullptr;
      t.due.reset();
      lock.unlock();
      if (task)
      {
        task();
      }
      task = nullptr;
      lock.lock();
    }
  }

  // Called by the owner's destructor, after stop(). A handler running on the
  // timer's own thread may be the caller: the thread then ends by itself.
  void stopTimer()
  {
    std::thread thread;
    {
      std::lock_guard<std::mutex> lock(timer->mutex);
      timer->quit = true;
      timer->task = nullptr;
      timer->due.reset();
      thread = std::move(timer->thread);
    }
    timer->cv.notify_all();
    if (!thread.joinable())
    {
      return;
    }
    if (thread.get_id() == std::this_thread::get_id())
    {
      thread.detach();
    }
    else
    {
      thread.join();
    }
  }

  void requestLatest()
  {
    hl::info::UserFills request;
    request.user = config.user;
    request.aggregateByTime = false;
    const uint64_t generation = gap.generation;
    const uint64_t s = runningSession;
    std::weak_ptr<Impl> weak = weak_from_this();
    info->send(request,
               [weak, generation, s](hl::Result<std::vector<hl::UserFill>> result)
               {
                 const std::shared_ptr<Impl> self = weak.lock();
                 if (!self)
                 {
                   return;
                 }
                 Impl* raw = self.get();
                 self->post(s, Input::kFills,
                            [raw, generation, result = std::move(result)]
                            {
                              raw->onLatest(generation, result);
                            });
               });
  }

  void onLatest(uint64_t generation, const hl::Result<std::vector<hl::UserFill>>& result)
  {
    if (!gap.active || !gap.initial || generation != gap.generation)
    {
      return;
    }
    bool anchored = true;
    if (!result)
    {
      if (retry("userFills", result.error))
      {
        return;
      }
      logError("hyperliquid user stream: userFills failed " + std::to_string(attemptsMade()) +
               " times, beginning without a watermark: " + result.error);
      if (gap.snapshotMark)
      {
        anchor(std::move(*gap.snapshotMark));
      }
      else
      {
        anchored = false;
        if (!gap.held.empty())
        {
          haveWatermark = true;
        }
      }
    }
    else
    {
      std::vector<hl::UserFill> latest = result.value;
      sortByTime(latest);
      anchor(newestOf(latest));
    }
    gap.initial = false;
    gap.snapshotMark.reset();
    if (gap.refetch)
    {
      gap.refetch = false;
      if (anchored)
      {
        // A userFills message that did not decode came meanwhile: its fills
        // newer than the watermark are fetched before the held ones pass.
        openGap(std::nullopt);
        return;
      }
      logError(
          "hyperliquid user stream: the fills of a userFills message that did not decode cannot "
          "be fetched again: there is no watermark to fetch them from");
    }
    finishGap();
  }

  void requestPage()
  {
    hl::info::UserFillsByTime request;
    request.user = config.user;
    request.startTime = gap.startTime;
    request.aggregateByTime = false;
    const uint64_t generation = gap.generation;
    const uint64_t s = runningSession;
    std::weak_ptr<Impl> weak = weak_from_this();
    info->send(request,
               [weak, generation, s](hl::Result<std::vector<hl::UserFill>> result)
               {
                 const std::shared_ptr<Impl> self = weak.lock();
                 if (!self)
                 {
                   return;
                 }
                 Impl* raw = self.get();
                 self->post(s, Input::kFills,
                            [raw, generation, result = std::move(result)]
                            {
                              raw->onPage(generation, result);
                            });
               });
  }

  void onPage(uint64_t generation, const hl::Result<std::vector<hl::UserFill>>& result)
  {
    if (!gap.active || gap.initial || generation != gap.generation)
    {
      return;
    }
    if (!result)
    {
      if (retry("userFillsByTime", result.error))
      {
        return;
      }
      const std::string why =
          "userFillsByTime failed " + std::to_string(attemptsMade()) + " times: " + result.error;
      logError("hyperliquid user stream: " + why);
      noteLoss(why);
      finishGap();
      return;
    }
    gap.attempts = 0;

    std::vector<hl::UserFill> page = result.value;
    sortByTime(page);
    if (gap.firstPage)
    {
      gap.firstPage = false;
      if (!wm.tidsAtTime.empty() && !beginsAtWatermark(page))
      {
        noteLoss("the venue's fill history no longer reaches the watermark");
      }
    }
    passAll(page);
    if (halted())
    {
      return;
    }

    const bool last = page.size() < kPageSize ||
                      (gap.snapshotOldest.has_value() && page.back().time >= *gap.snapshotOldest);
    if (last)
    {
      finishGap();
      return;
    }
    const int64_t next = page.back().time;
    if (next <= gap.startTime)
    {
      // The venue may hold more fills at this millisecond than the page did;
      // they cannot be asked for, and the rest of the gap can.
      noteLoss("more fills at one millisecond than one page of userFillsByTime holds");
      gap.startTime = next + 1;
    }
    else
    {
      gap.startTime = next;
    }
    requestPage();
  }

  // The fills at the start of the page that share the watermark's time are
  // in no order the venue documents, so any of them carrying a trade id the
  // watermark saw shows that the history reaches it.
  bool beginsAtWatermark(const std::vector<hl::UserFill>& page) const
  {
    for (const auto& f : page)
    {
      if (f.time != wm.timeMs)
      {
        return false;
      }
      if (contains(wm.tidsAtTime, f.tid))
      {
        return true;
      }
    }
    return false;
  }

  void onOverflow(const Overflow& o)
  {
    logError("hyperliquid user stream: the queue stayed full for " +
             std::to_string(config.queueFullWait.count()) + " ms; " + std::to_string(o.dropped) +
             " messages were dropped, order events among them are lost");
    call(handlers.onOverflow, o.dropped);
    if (halted() || !o.fills)
    {
      return;
    }
    if (haveWatermark)
    {
      openGap(std::nullopt);
    }
    else
    {
      // The first request's answer may be among the dropped.
      openInitial();
    }
  }

  void noteLoss(std::string reason)
  {
    if (!lossFrom)
    {
      lossFrom = wm.timeMs;
      lossReason = std::move(reason);
    }
  }

  void finishGap()
  {
    std::vector<hl::UserFill> held = std::move(gap.held);
    gap.held.clear();
    sortByTime(held);
    passAll(held);
    if (halted())
    {
      return;
    }
    gap.active = false;
    gap.snapshotOldest.reset();
    if (lossFrom)
    {
      // Nothing was passed on after the gap: the window reaches up to now,
      // and nothing in it may pass later, or a later gap close would replay
      // what the owner reconciled.
      const int64_t toMs = std::max(*lossFrom, wallClockMs());
      if (toMs >= wm.timeMs)
      {
        haveWatermark = true;
        wm.timeMs = toMs + 1;
        wm.tidsAtTime.clear();
        publishWatermark();
      }
      reportLoss(toMs);
    }
    setCatchingUp(false);
  }

  void reportLoss(int64_t toMs)
  {
    const int64_t fromMs = *lossFrom;
    std::string reason = std::move(lossReason);
    lossFrom.reset();
    lossReason.clear();
    fillsLost(fromMs, toMs, reason);
  }

  void fillsLost(int64_t fromMs, int64_t toMs, const std::string& reason)
  {
    logWarn("hyperliquid user stream: fills between " + std::to_string(fromMs) + " and " +
            std::to_string(toMs) + " may be lost: " + reason);
    call(handlers.onFillsLost, fromMs, toMs, std::string_view{reason});
  }

  // A userFills message the websocket client could not decode: its fills are
  // fetched again from the watermark.
  void onUndecodableFills(const std::string& reason)
  {
    logError("hyperliquid user stream: a userFills message did not decode (" + reason +
             "); fetching its fills again");
    if (gap.active && gap.initial)
    {
      gap.refetch = true;
      return;
    }
    if (!haveWatermark)
    {
      logError(
          "hyperliquid user stream: the fills of a userFills message that did not decode cannot "
          "be fetched again: there is no watermark to fetch them from");
      return;
    }
    openGap(std::nullopt);
  }

  void passAll(const std::vector<hl::UserFill>& fills)
  {
    for (const auto& f : fills)
    {
      if (halted())
      {
        return;
      }
      passFill(f);
    }
  }

  void passFill(const hl::UserFill& f)
  {
    if (f.time < wm.timeMs || (f.time == wm.timeMs && contains(wm.tidsAtTime, f.tid)))
    {
      return;
    }
    if (lossFrom)
    {
      reportLoss(f.time);
      if (halted())
      {
        return;
      }
    }
    if (f.time > wm.timeMs)
    {
      wm.timeMs = f.time;
      wm.tidsAtTime.clear();
    }
    wm.tidsAtTime.push_back(f.tid);
    publishWatermark();
    dispatchFill(f);
  }

  void dispatchFill(const hl::UserFill& f)
  {
    const std::string cloid = f.cloid.value_or(std::string{});
    // A fill can come before any frame or answer names its oid.
    if (!ledger->findByOid(f.oid) && ledger->possibleOwners(cloid, f.oid) == 1)
    {
      bindFrameOid(cloid, f.oid, f.time);
    }
    const std::optional<Held> held = hold(
        [&]
        {
          return ledger->find(cloid, f.oid);
        });
    if (!held)
    {
      call(handlers.onForeignFill, f);
      return;
    }
    const HyperliquidLedgerOrder& order = held->order;
    const std::optional<Quantity> sz = f.sz.quantity();
    const std::optional<Price> px = f.px.price();
    if (!sz || !px)
    {
      const std::string reason =
          "fill " + std::to_string(f.tid) + " of order " + std::to_string(order.id) +
          " has a size or price the fixed point cannot hold: " + f.sz.text() + " @ " + f.px.text();
      logError("hyperliquid user stream: " + reason);
      fillsLost(f.time, f.time, reason);
      return;
    }
    const std::optional<HyperliquidOrderLedger::Increment> inc =
        ledger->onStreamFill(order.key, f.tid, *sz, *px);
    if (!inc)
    {
      return;
    }
    if (tracker)
    {
      ledger->trackFills(*tracker, order.key);
    }
    ensureSubmitted(order, f.time);
    const bool filled = inc->complete && ledger->claimStatus(order.key, OrderEventStatus::FILLED);
    OrderEvent ev;
    ev.status = filled ? OrderEventStatus::FILLED : OrderEventStatus::PARTIALLY_FILLED;
    ev.order = order;
    ev.order.filledQuantity = inc->cumulative;
    ev.fillQty = inc->qty;
    ev.fillPrice = inc->price;
    ev.isMaker = !f.crossed;
    ev.isOfEarlierOrder = ledger->isIdPassedOn(order);
    ev.exchangeTsNs = msToUnixNs(f.time);
    publish(std::move(ev));
  }

  static bool isEndStatus(const std::string& status)
  {
    return status == "filled" || isCancelStatus(status) || isRejectStatus(status);
  }

  // A replaced order's end is the replace the executor reported; the venue
  // calls it "canceled".
  bool wasReplaced(const HyperliquidLedgerOrder& order) const
  {
    if (ledger->replaced(order.key))
    {
      return true;
    }
    return tracker && tracker->getStatus(order.id) == OrderEventStatus::REPLACED;
  }

  bool trackerSaysEnded(OrderId id) const
  {
    if (!tracker)
    {
      return false;
    }
    const std::optional<OrderState> state = tracker->get(id);
    return state && state->isTerminal();
  }

  void onOrderUpdates(const std::vector<hl::WsOrderUpdate>& updates)
  {
    // The updates that report an end bind their oids first, the older oid
    // before the newer. A modify's frame reports the new order, open or ended
    // at once, and the old one canceled under the same cloid; with the old oid
    // bound before the new one, the new oid is the replacement's even when the
    // old order had none bound yet.
    std::vector<uint64_t> endedInFrame;
    std::vector<const hl::WsOrderUpdate*> bindOrder;
    for (const auto& u : updates)
    {
      bindOrder.push_back(&u);
      if (isEndStatus(u.status))
      {
        endedInFrame.push_back(u.order.oid);
      }
    }
    std::ranges::stable_sort(bindOrder, {},
                             [](const hl::WsOrderUpdate* u)
                             {
                               return std::pair{!isEndStatus(u->status), u->order.oid};
                             });
    for (const hl::WsOrderUpdate* u : bindOrder)
    {
      if (u->order.cloid)
      {
        bindFrameOid(*u->order.cloid, u->order.oid, u->statusTimestamp);
      }
    }
    passUnpassed(Clock::time_point::min());
    auto endsInFrame = [&](uint64_t oid)
    {
      return std::find(endedInFrame.begin(), endedInFrame.end(), oid) != endedInFrame.end();
    };

    for (const auto& u : updates)
    {
      if (halted())
      {
        return;
      }
      const std::optional<Held> held = hold(
          [&]
          {
            return ledger->find(u.order.cloid.value_or(std::string{}), u.order.oid);
          });
      if (!held || wasReplaced(held->order))
      {
        continue;
      }
      const HyperliquidLedgerOrder& order = held->order;
      const std::string& status = u.status;
      if (status == "open")
      {
        if (isTriggerType(order.type) || endsInFrame(u.order.oid) || trackerSaysEnded(order.id))
        {
          continue;
        }
        // SUBMITTED is claimed before ACCEPTED: once ACCEPTED is claimed the
        // ledger refuses SUBMITTED.
        ensureSubmitted(order, u.statusTimestamp);
        if (!ledger->claimStatus(order.key, OrderEventStatus::ACCEPTED))
        {
          continue;
        }
        publishStatus(order, OrderEventStatus::ACCEPTED, {}, u.statusTimestamp);
      }
      else if (status == "triggered")
      {
        if (endsInFrame(u.order.oid) || trackerSaysEnded(order.id))
        {
          continue;
        }
        ensureSubmitted(order, u.statusTimestamp);
        if (!ledger->claimStatus(order.key, OrderEventStatus::TRIGGERED))
        {
          continue;
        }
        publishStatus(order, OrderEventStatus::TRIGGERED, {}, u.statusTimestamp);
      }
      else if (isCancelStatus(status))
      {
        terminate(order, OrderEventStatus::CANCELED, status, u.statusTimestamp);
      }
      else if (isRejectStatus(status))
      {
        terminate(order, OrderEventStatus::REJECTED, status, u.statusTimestamp);
      }
      else if (status == "filled")
      {
        complete(order, u.statusTimestamp);
      }
      else
      {
        logInfo("hyperliquid user stream: order " + std::to_string(order.id) +
                " entered an unhandled status " + status);
      }
    }
  }

  // Binding a modify's new oid commits the replace when the frame comes ahead
  // of the modify's answer. The old order's REPLACED then goes out here, under
  // its turn, before anything of the frame. When the executor committed first
  // it publishes it, and takeReplace returns nothing here.
  void bindFrameOid(const std::string& cloid, uint64_t oid, int64_t statusMs)
  {
    const std::optional<Held> named = hold(
        [&]
        {
          return ledger->findByCloid(cloid);
        });
    if (!named)
    {
      return;
    }
    const HyperliquidLedgerOrder& old = named->order;
    ledger->bindOid(cloid, oid);
    // The oid can be an earlier order's under the cloid, replaced before its
    // oid was heard.
    if (const auto owner = ledger->findByOid(oid); tracker && owner && tracker->exists(owner->id))
    {
      ledger->trackOid(*tracker, owner->key, oid);
    }
    std::optional<HyperliquidOrderLedger::Replace> replace = ledger->takeReplace(old.key);
    if (!replace)
    {
      return;
    }
    if (tracker)
    {
      ledger->trackReplacement(*tracker, old.id, replace->newOrder.key);
    }
    if (replace->submitted)
    {
      publishStatus(replace->order, OrderEventStatus::SUBMITTED, {}, statusMs);
    }
    OrderEvent ev;
    ev.status = OrderEventStatus::REPLACED;
    ev.order = std::move(replace->order);
    ev.newOrder = std::move(replace->newOrder);
    if (statusMs > 0)
    {
      ev.exchangeTsNs = msToUnixNs(statusMs);
    }
    publish(std::move(ev));
  }

  void terminate(const HyperliquidLedgerOrder& order, OrderEventStatus status,
                 const std::string& reason, int64_t statusMs)
  {
    ensureSubmitted(order, statusMs);
    if (!ledger->claimStatus(order.key, status))
    {
      return;
    }
    if (tracker)
    {
      if (status == OrderEventStatus::CANCELED)
      {
        ledger->trackCanceled(*tracker, order.key);
      }
      else
      {
        ledger->trackRejected(*tracker, order.key, reason);
      }
    }
    complete(order, statusMs);
    publishStatus(order, status, reason, statusMs);
  }

  // The end of an order whose modify was left open says that it failed.
  void complete(const HyperliquidLedgerOrder& order, int64_t statusMs)
  {
    ledger->complete(order.key);
    std::optional<HyperliquidOrderLedger::Replace> failed = ledger->takeFailedReplace(order.key);
    if (!failed)
    {
      return;
    }
    OrderEvent ev;
    ev.status = OrderEventStatus::REPLACE_REJECTED;
    ev.order = std::move(failed->order);
    ev.newOrder = std::move(failed->newOrder);
    ev.rejectReason = HyperliquidOrderLedger::kFailedReplace;
    if (statusMs > 0)
    {
      ev.exchangeTsNs = msToUnixNs(statusMs);
    }
    publish(std::move(ev));
  }

  // The executor claims and publishes the same order's events on its own
  // thread; holding the order's turn keeps the bus in claim order.
  HyperliquidOrderLedger::Turn takeTurn(const HyperliquidLedgerOrder& order)
  {
    HyperliquidOrderLedger::Turn turn = ledger->turn(order.key);
    if (!turn.held())
    {
      logWarn("hyperliquid user stream: order " + std::to_string(order.id) +
              ": the executor held the order's publishing turn past the ledger's wait; its "
              "events go out without it and may reach the bus out of order");
    }
    return turn;
  }

  // An order with its turn held.
  struct Held
  {
    HyperliquidLedgerOrder order;
    HyperliquidOrderLedger::Turn turn;
  };

  // The order `look` finds in the ledger. While its turn was waited for, a
  // modify can have handed the cloid on, or the order's end have freed its id:
  // so it is looked up again under the turn.
  template <typename Look>
  std::optional<Held> hold(Look look)
  {
    std::optional<HyperliquidLedgerOrder> order = look();
    while (order)
    {
      HyperliquidOrderLedger::Turn turn = takeTurn(*order);
      std::optional<HyperliquidLedgerOrder> now = look();
      if (now && now->key == order->key)
      {
        return Held{*now, std::move(turn)};
      }
      order = std::move(now);
    }
    return std::nullopt;
  }

  // The stream can hear of an order before the executor has its answer, so
  // whichever side reports first publishes SUBMITTED; the ledger grants it
  // once.
  void ensureSubmitted(const HyperliquidLedgerOrder& order, int64_t statusMs)
  {
    if (ledger->claimStatus(order.key, OrderEventStatus::SUBMITTED))
    {
      publishStatus(order, OrderEventStatus::SUBMITTED, {}, statusMs);
    }
  }

  void publishStatus(const Order& order, OrderEventStatus status, const std::string& reason,
                     int64_t statusMs)
  {
    OrderEvent ev;
    ev.status = status;
    ev.order = order;
    ev.rejectReason = reason;
    if (statusMs > 0)
    {
      ev.exchangeTsNs = msToUnixNs(statusMs);
    }
    publish(std::move(ev));
  }

  void onUserEvent(const hl::WsUserEvent& event)
  {
    if (event.funding)
    {
      call(handlers.onFunding, *event.funding);
    }
    else if (event.liquidation)
    {
      call(handlers.onLiquidation, *event.liquidation);
    }
    else if (event.nonUserCancel)
    {
      for (const auto& c : *event.nonUserCancel)
      {
        if (halted())
        {
          return;
        }
        const std::optional<Held> held = hold(
            [&]
            {
              return ledger->findByOid(c.oid);
            });
        if (held && !wasReplaced(held->order))
        {
          terminate(held->order, OrderEventStatus::CANCELED, "nonUserCancel", 0);
        }
      }
    }
    else if (event.fills || event.twapHistory || event.twapSliceFills)
    {
      // Fills come from userFills, TWAP entries from their own feeds.
    }
    else
    {
      logInfo("hyperliquid user stream: ignored a userEvents message of kind " + event.kind);
    }
  }

  void onClearinghouseState(const hl::WsClearinghouseState& data)
  {
    call(handlers.onClearinghouseState, data.clearinghouseState);
  }

  void onSpotState(const hl::WsSpotState& data) { call(handlers.onSpotState, data.spotState); }

  void onLedgerUpdates(const hl::WsUserNonFundingLedgerUpdates& data)
  {
    for (const auto& u : data.nonFundingLedgerUpdates)
    {
      call(handlers.onLedgerUpdate, u);
    }
  }

  void onTwapSliceFills(const hl::WsUserTwapSliceFills& data)
  {
    for (const auto& s : data.twapSliceFills)
    {
      call(handlers.onTwapFill, s);
    }
  }

  void onTwapHistory(const hl::WsUserTwapHistory& data)
  {
    for (const auto& e : data.history)
    {
      call(handlers.onTwapUpdate, e);
    }
  }

  template <typename F, typename... Args>
  void call(const F& handler, Args&&... args)
  {
    if (handler && !halted())
    {
      handler(std::forward<Args>(args)...);
    }
  }

  void publish(OrderEvent ev)
  {
    if (!bus || halted())
    {
      return;
    }
    ev.publishNs = nowMonoNanos();
    bus->publish(std::move(ev));
  }

  void publishWatermark()
  {
    std::lock_guard<std::mutex> lock(viewMutex);
    viewWatermark = wm;
  }

  void setCatchingUp(bool value)
  {
    std::lock_guard<std::mutex> lock(viewMutex);
    viewCatchingUp = value;
  }

  void logInfo(const std::string& msg) const
  {
    if (logger)
    {
      logger->info(msg);
    }
  }

  void logWarn(const std::string& msg) const
  {
    if (logger)
    {
      logger->warn(msg);
    }
  }

  void logError(const std::string& msg) const
  {
    if (logger)
    {
      logger->error(msg);
    }
  }

  const std::shared_ptr<hl::WsClient> ws;
  const std::shared_ptr<hl::InfoClient> info;
  const std::shared_ptr<HyperliquidOrderLedger> ledger;
  OrderTracker* const tracker;
  OrderExecutionBus* const bus;
  const std::shared_ptr<ILogger> logger;
  const HyperliquidUserStreamConfig config;
  const HyperliquidUserStreamHandlers handlers;

  const size_t maxQueued{std::max<size_t>(config.maxQueued, 1)};

  std::mutex queueMutex;
  std::condition_variable idle;
  std::condition_variable roomFreed;
  std::deque<std::function<void()>> queue;
  size_t waitingForRoom{0};
  Overflow overflow;
  bool draining{false};
  std::thread::id drainer;
  bool started{false};
  bool stopped{false};
  std::atomic<uint64_t> session{0};
  // The session of the task running; read by the running thread only.
  uint64_t runningSession{0};
  std::vector<hl::SubscriptionId> subscriptions;
  uint64_t stopListener{0};
  uint64_t connectListener{0};
  const std::shared_ptr<Timer> timer{std::make_shared<Timer>()};

  mutable std::mutex viewMutex;
  HyperliquidFillWatermark viewWatermark;
  bool viewCatchingUp{false};

  // Owned by the strand.
  HyperliquidFillWatermark wm;
  bool haveWatermark{false};
  struct Gap
  {
    bool active{false};
    // The pending request is the one for the most recent fills, which sets
    // the watermark, not a page of the gap.
    bool initial{false};
    // The newest fill of a snapshot that came while `initial`.
    std::optional<HyperliquidFillWatermark> snapshotMark;
    uint64_t generation{0};
    // Retries made of the pending request.
    int attempts{0};
    // The pending request failed for want of a connection and is sent again
    // when the websocket connects.
    bool awaitingConnection{false};
    // A userFills message did not decode while `initial`: a gap is opened
    // from the watermark the answer sets.
    bool refetch{false};
    bool firstPage{true};
    int64_t startTime{0};
    std::optional<int64_t> snapshotOldest;
    std::vector<hl::UserFill> held;
  } gap;
  // Live fills not passed on yet: the first does not tell whose it is, and the
  // others follow it in order. The watermark is before them.
  std::deque<Unpassed> unpassed;
  std::optional<int64_t> lossFrom;
  std::string lossReason;
};

HyperliquidUserStream::HyperliquidUserStream(std::shared_ptr<hl::WsClient> ws,
                                             std::shared_ptr<hl::InfoClient> info,
                                             std::shared_ptr<HyperliquidOrderLedger> ledger,
                                             OrderTracker* tracker, OrderExecutionBus* orderBus,
                                             std::shared_ptr<ILogger> logger,
                                             HyperliquidUserStreamConfig config,
                                             HyperliquidUserStreamHandlers handlers)
    : _impl(std::make_shared<Impl>(std::move(ws), std::move(info), std::move(ledger), tracker,
                                   orderBus, std::move(logger), std::move(config),
                                   std::move(handlers)))
{
  std::weak_ptr<Impl> weak = _impl;
  _impl->stopListener = _impl->ws->addStopListener(
      [weak]
      {
        if (const std::shared_ptr<Impl> self = weak.lock())
        {
          self->onClientStopping();
        }
      });
  _impl->connectListener = _impl->ws->addConnectListener(
      [weak]
      {
        const std::shared_ptr<Impl> self = weak.lock();
        if (!self)
        {
          return;
        }
        Impl* raw = self.get();
        self->post(self->session.load(std::memory_order_acquire), Impl::Input::kFills,
                   [raw]
                   {
                     raw->onWsConnected();
                   });
      });
}

HyperliquidUserStream::~HyperliquidUserStream()
{
  if (_impl)
  {
    _impl->stop();
    _impl->stopTimer();
    _impl->ws->removeStopListener(_impl->stopListener);
    _impl->ws->removeConnectListener(_impl->connectListener);
  }
}

bool HyperliquidUserStream::start()
{
  // A handler that runs on this thread during start() may destroy the stream.
  const std::shared_ptr<Impl> impl = _impl;
  return impl->start();
}

void HyperliquidUserStream::stop() { _impl->stop(); }

HyperliquidFillWatermark HyperliquidUserStream::watermark() const
{
  std::lock_guard<std::mutex> lock(_impl->viewMutex);
  return _impl->viewWatermark;
}

bool HyperliquidUserStream::catchingUp() const
{
  std::lock_guard<std::mutex> lock(_impl->viewMutex);
  return _impl->viewCatchingUp;
}

}  // namespace lrvx
