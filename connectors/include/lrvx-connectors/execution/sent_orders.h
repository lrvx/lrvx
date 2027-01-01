/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx-connectors/execution/request_outcome.h"

#include <lrvx/execution/order.h>
#include <lrvx/execution/order_tracker.h>
#include <lrvx/util/base/time.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace lrvx
{

// One GET that asks the venue about an order by its client order id.
struct LookupRequest
{
  std::string path;
  std::string query;
};

struct OrderLookup
{
  enum class Outcome : uint8_t
  {
    Found,
    Absent,   // the venue answered that it has no such order
    Unclear,  // no answer, or one that says neither
  };

  Outcome outcome{Outcome::Unclear};
  std::string exchangeOrderId;
  int64_t createdMs{0};  // unix ms; 0 when the venue did not say
  std::string reason;    // for Unclear
};

// `readAnswer` reads an answer of the venue: some say "no such order" with a 4xx.
template <typename ReadAnswer>
OrderLookup readLookupError(std::string_view error, const ReadAnswer& readAnswer)
{
  if (const auto http = readHttpError(error); http && isHttpRefusal(*http))
  {
    if (OrderLookup answer = readAnswer(http->body); answer.outcome == OrderLookup::Outcome::Absent)
    {
      return answer;
    }
  }
  OrderLookup out;
  out.reason = "transport error: " + std::string(error);
  return out;
}

struct LostOrderTiming
{
  // Pauses before the first questions, then one every `repeat`.
  std::vector<std::chrono::milliseconds> delays{std::chrono::seconds(1), std::chrono::seconds(2),
                                                std::chrono::seconds(4), std::chrono::seconds(8),
                                                std::chrono::seconds(16)};
  std::chrono::milliseconds repeat{std::chrono::seconds(60)};
  // For how long after it was signed the venue may still accept the request.
  // "No such order" is final only when asked later than that.
  std::chrono::milliseconds acceptWindow{std::chrono::seconds(31)};
};

struct SentOrder
{
  // Call right before the request is sent.
  void markSent();

  Order order;
  // The text the venue knows it by.
  std::string clientOrderId;
  // It is to take the place of another order.
  bool isReplace{false};
  std::vector<LookupRequest> lookups;  // Absent means that all of them say so
  // When the tracker had the order: a later entry under its id is another order.
  TimePoint openedAt{};
  TimePoint sentAt{};
  int64_t sentUnixMs{0};
  std::string reason;      // why the answer is not known
  std::string lastLookup;  // why the last question did not settle it
  size_t rounds{0};        // how many times the venue was asked
  std::chrono::steady_clock::time_point due{};
};

// Enters orders in the tracker before they are sent and closes them when the
// venue refuses. An order whose answer was lost is not refused: it may be
// working, so the venue is asked by the client order id until it says. The same
// goes for a replace, where the venue places a new order: openReplace().
//
// `reject`, `onReplace` and the tracker are touched only from open(),
// openReplace(), settle(), the search thread and the callbacks of `ask`. The
// owner calls stop() first in its destructor, then waits out the callbacks.
class SentOrders
{
 public:
  using Ask = std::function<void(const SentOrder&, const LookupRequest&,
                                 std::function<void(OrderLookup)> onAnswer)>;
  using Reject = std::function<void(const Order&, const std::string& reason)>;
  // `refusal` is null when the replace was carried out.
  using OnReplace = std::function<void(const ReplaceAnswer&, const std::string* refusal)>;

  SentOrders(OrderTracker* tracker, std::chrono::milliseconds acceptWindow, Ask ask, Reject reject,
             OnReplace onReplace = {});
  ~SentOrders();
  SentOrders(const SentOrders&) = delete;
  SentOrders& operator=(const SentOrders&) = delete;

  // Applies to the orders lost from now on.
  void setTiming(LostOrderTiming timing);

  // Call before the request is sent. Null when the tracker cannot take the
  // order; it has been rejected then, and must not be sent.
  std::shared_ptr<SentOrder> open(const Order& order, std::vector<LookupRequest> lookups);

  // The same for an order that takes the place of `oldId`, sent with the text
  // `clientOrderId`, one that no other order has. Null when the tracker does not
  // take it, see OrderTracker::onPendingReplace(); that is for the caller to
  // report. Once the request is open, `onReplace` is called exactly once, unless
  // stop() comes first.
  std::shared_ptr<SentOrder> openReplace(OrderId oldId, const Order& newOrder,
                                         std::string clientOrderId,
                                         std::vector<LookupRequest> lookups);

  // `reject` or `onReplace` is the last thing this does: it may destroy the owner.
  void settle(const std::shared_ptr<SentOrder>& sent, const VenueAck& ack);

  // No question starts once this returns. Called on the search thread itself,
  // it detaches that thread instead of joining it.
  void stop();

 private:
  struct State;
  struct Round;

  static void run(const std::shared_ptr<State>& state);
  static void ask(const std::shared_ptr<State>& state, const std::shared_ptr<Round>& round);
  static void onAnswer(const std::shared_ptr<State>& state, const std::shared_ptr<Round>& round,
                       const OrderLookup& answer);
  static void askLater(const std::shared_ptr<State>& state, const std::shared_ptr<SentOrder>& sent);
  void search(const std::shared_ptr<SentOrder>& sent);

  std::shared_ptr<State> _state;
  std::thread _thread;
};

}  // namespace lrvx
