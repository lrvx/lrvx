/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx-connectors/execution/executor_policies.h"
#include "lrvx-connectors/execution/lifeline.h"
#include "lrvx-connectors/execution/sent_orders.h"

#include <lrvx/engine/symbol_registry.h>
#include <lrvx/execution/abstract_executor.h>
#include <lrvx/execution/bus/order_execution_bus.h>
#include <lrvx/execution/order.h>
#include <lrvx/execution/order_tracker.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace lrvx
{

class BitgetAuthenticatedRestClient;

namespace Bitget
{

inline std::string_view category(InstrumentType type)
{
  switch (type)
  {
    case InstrumentType::Spot:
      return "spot";
    case InstrumentType::Future:
    case InstrumentType::Inverse:
      return "mix";
    case InstrumentType::Option:
      return "option";
  }
  return "mix";
}

// Bitget's account-level position mode. tradeSide (open/close) and posSide
// (long/short) only mean what the venue's mix v2 API documents them to mean
// once the caller's account mode is known; sending them unconditionally,
// derived only from reduceOnly, is what caused a real bug. This makes the mode
// an explicit input instead of an assumption baked into every request body.
enum class PositionMode
{
  OneWay,
  Hedge,
};

struct Params
{
  std::string productType;
  std::string marginCoin;
  std::string marginMode;
  // Unused by the executor: "force" (GTC/IOC/FOK/post_only) is now derived
  // per order from Order::timeInForce / ExecutionFlags::postOnly, not from
  // one static value applied to every order regardless of what it asked
  // for. Kept on the struct for source compatibility with existing config
  // loaders that set it.
  std::string forcePolicy;
  PositionMode positionMode = PositionMode::OneWay;
};

}  // namespace Bitget

template <typename Policies = NoPolicies>
class BitgetOrderExecutorT : public IOrderExecutor
{
 public:
  using RateLimitPolicy = typename Policies::RateLimitType;
  using TimeoutPolicy = typename Policies::TimeoutType;

  explicit BitgetOrderExecutorT(std::unique_ptr<BitgetAuthenticatedRestClient> client,
                                SymbolRegistry* registry, OrderTracker* orderTracker,
                                Bitget::Params params)
      : _client(std::move(client)),
        _registry(registry),
        _orderTracker(orderTracker),
        _params(std::move(params))
  {
    _policies.rateLimit.init(RateLimitConfig{});
    _policies.timeout.init(OrderTimeoutConfig{});
    _policies.timeout.start();
  }

  template <typename P = Policies, typename = std::enable_if_t<P::RateLimitType::enabled>>
  explicit BitgetOrderExecutorT(std::unique_ptr<BitgetAuthenticatedRestClient> client,
                                SymbolRegistry* registry, OrderTracker* orderTracker,
                                Bitget::Params params, RateLimitConfig rateLimitConfig)
      : _client(std::move(client)),
        _registry(registry),
        _orderTracker(orderTracker),
        _params(std::move(params))
  {
    _policies.rateLimit.init(std::move(rateLimitConfig));
    _policies.timeout.init(OrderTimeoutConfig{});
    _policies.timeout.start();
  }

  template <typename P = Policies, typename = std::enable_if_t<P::TimeoutType::enabled>>
  explicit BitgetOrderExecutorT(std::unique_ptr<BitgetAuthenticatedRestClient> client,
                                SymbolRegistry* registry, OrderTracker* orderTracker,
                                Bitget::Params params, OrderTimeoutConfig timeoutConfig)
      : _client(std::move(client)),
        _registry(registry),
        _orderTracker(orderTracker),
        _params(std::move(params))
  {
    _policies.rateLimit.init(RateLimitConfig{});
    _policies.timeout.init(std::move(timeoutConfig));
    _policies.timeout.start();
  }

  template <typename P = Policies,
            typename = std::enable_if_t<P::RateLimitType::enabled && P::TimeoutType::enabled>>
  explicit BitgetOrderExecutorT(std::unique_ptr<BitgetAuthenticatedRestClient> client,
                                SymbolRegistry* registry, OrderTracker* orderTracker,
                                Bitget::Params params, RateLimitConfig rateLimitConfig,
                                OrderTimeoutConfig timeoutConfig)
      : _client(std::move(client)),
        _registry(registry),
        _orderTracker(orderTracker),
        _params(std::move(params))
  {
    _policies.rateLimit.init(std::move(rateLimitConfig));
    _policies.timeout.init(std::move(timeoutConfig));
    _policies.timeout.start();
  }

  ~BitgetOrderExecutorT() override;

  void submitOrder(const Order& order) override;
  void cancelOrder(OrderId orderId) override;
  void replaceOrder(OrderId oldOrderId, const Order& newOrder) override;
  bool implements(ExecutorCall call) const override
  {
    return call == ExecutorCall::Cancel || call == ExecutorCall::Replace;
  }

  void setOrderBus(OrderExecutionBus* bus) { _orderBus = bus; }

  // When the venue is asked about an order whose answer was lost.
  void setLostOrderTiming(LostOrderTiming timing) { _sent.setTiming(std::move(timing)); }

  void setLeverage(const std::string& symbol, int leverage);
  // Sets the leverage, then submits. The order is tracked from the call: a
  // cancel that comes before the leverage is set drops it, and CANCELED is
  // published here. slPrice and tpPrice above zero attach a stop-loss and a
  // take-profit to the order; a conditional order cannot carry them and is
  // rejected.
  void submitOrderWithLeverage(const Order& order, int leverage, double slPrice = 0,
                               double tpPrice = 0);

  // Position-attached stop-loss (and optionally take-profit). Bitget's
  // /api/v2/mix/order/place-pos-tpsl endpoint creates a stop that trails the
  // position itself, identified by holdSide (long|short) in hedge mode. This
  // is preferable to a free-standing plan-order because (a) Bitget always
  // attaches it to the right side of the position and (b) we can move it via
  // /modify-tpsl-order without a cancel+place round-trip.
  //
  // Pass slPrice or tpPrice = 0 to skip that leg. holdSide must be
  // HoldSide::Long or HoldSide::Short.
  //
  // The order is tracked as localId. If the call fails, it is rejected.
  void placePosTpsl(SymbolId symbol, HoldSide holdSide, double slPrice, double tpPrice,
                    OrderId localId);

  // Modify an existing pos-tpsl order's trigger price (used by the kijun trail
  // to walk the SL up without cancel+replace).
  void modifyPosTpsl(SymbolId symbol, const std::string& exchangeOrderId, double newTriggerPrice,
                     double qty);

 private:
  // Every public entry point above is a gate, and every send* below is what
  // the gate runs once the venue budget allows it -- inline on the caller
  // when a token was there, on the rate-limit policy's sender thread when the
  // WAIT policy had to wait for one. Splitting them is what makes it possible
  // for a deferred request to be sent later instead of dropped, so a send*
  // must own or re-read everything it needs rather than borrow from the
  // caller's frame.
  void sendSubmitOrder(const Order& order);
  void sendCancelOrder(OrderId orderId);
  void sendReplaceOrder(OrderId oldOrderId, const Order& newOrder);
  void sendSetLeverage(const std::string& symbol, int leverage);
  void sendSubmitOrderWithLeverage(const Order& order, int leverage, double slPrice,
                                   double tpPrice);
  void sendPlacePosTpsl(SymbolId symbol, HoldSide holdSide, double slPrice, double tpPrice,
                        OrderId localId);
  void sendModifyPosTpsl(SymbolId symbol, const std::string& exchangeOrderId,
                         double newTriggerPrice, double qty);

  struct NewOrderRequest
  {
    std::string path;
    std::string body;
    std::vector<LookupRequest> lookups;  // ask about the order by its client id
  };
  // Empty when the order cannot be sent; it has been rejected then.
  std::optional<NewOrderRequest> newOrderRequest(const Order& order, double slPrice = 0,
                                                 double tpPrice = 0);
  std::optional<NewOrderRequest> planOrderRequest(const Order& order, const SymbolInfo& info);
  std::string setLeverageBody(const std::string& symbol, int leverage) const;

  // An order is held from the moment it is tracked until it is sent, while the
  // leverage it asked for is being set. The venue does not know it yet, so its
  // cancel is carried out here.
  struct HeldOrder
  {
    std::shared_ptr<SentOrder> sent;
    bool isLeaving{false};    // place() is running
    bool isCancelled{false};  // while it was: the cancel goes after the order
  };
  void hold(const std::shared_ptr<SentOrder>& sent);
  // Both do nothing for an order that has been cancelled. drop() is false then.
  bool drop(const std::shared_ptr<SentOrder>& sent);
  void sendHeld(const std::shared_ptr<SentOrder>& sent, const std::string& path,
                const std::string& body);
  bool isHeld(OrderId id);
  // False when the order is not held.
  bool cancelHeld(OrderId id);

  // Every new order leaves through here.
  void place(const std::shared_ptr<SentOrder>& sent, const std::string& path,
             const std::string& body);
  void onSubmitAnswer(const std::shared_ptr<SentOrder>& sent, TimeoutOrderTracker::Wait wait,
                      const VenueAck& ack);
  void lookUp(const SentOrder& sent, const LookupRequest& request,
              std::function<void(OrderLookup)> onAnswer);
  // How a replace ended, and what waited for it. `refusal` is null when the
  // venue has carried it out.
  void onReplaceAnswer(const ReplaceAnswer& answer, const std::string* refusal);
  // `order` is the one the cancel was sent for: a replace can have put another
  // one under its id since, and then there is nothing to report.
  void refuseCancel(const OrderState& order, const std::string& reason);
  // The private stream does not tell of the end of a plan order, so the venue is
  // asked whether the order is over before its cancel is reported as refused.
  void onCancelRefused(const OrderState& order, bool isPlan, const std::string& reason);
  void publishRejection(const Order& order, const std::string& reason);
  void publishRateLimited(const Order& order);
  // A cancel the venue refused, or that never reached it: REJECTED on the
  // order the cancel targeted, as the simulator reports a cancel it cannot
  // carry out. The tracker is left alone, because the order is still live.
  void publishCancelRejected(const Order& order, const std::string& reason);
  // A modify the venue refused, or that never reached it: REPLACE_REJECTED
  // with the order that stays live and the replacement that was refused.
  void publishReplaceRejected(const Order& order, const Order& newOrder, const std::string& reason);
  void publishReplaced(const Order& order, const Order& newOrder);

  std::unique_ptr<BitgetAuthenticatedRestClient> _client;
  SymbolRegistry* _registry;
  OrderTracker* _orderTracker;
  Bitget::Params _params;
  Policies _policies;
  OrderExecutionBus* _orderBus = nullptr;
  // Every callback given to the client goes through guarded(_lifeline, ...):
  // the transport can answer after the executor is gone.
  std::shared_ptr<Lifeline> _lifeline{std::make_shared<Lifeline>()};
  std::mutex _heldMutex;
  std::unordered_map<OrderId, HeldOrder> _held;
  // The ids of a strategy are the same in each run, and an order of the last run
  // can still rest: the clock keeps the names of the two apart.
  std::atomic<uint64_t> _replaceSerial{
      static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::system_clock::now().time_since_epoch())
                                .count())};
  // Bitget refuses a request whose timestamp is more than 30 seconds old.
  SentOrders _sent{_orderTracker, std::chrono::seconds(31),
                   [this](const SentOrder& sent, const LookupRequest& request,
                          std::function<void(OrderLookup)> onAnswer)
                   {
                     lookUp(sent, request, std::move(onAnswer));
                   },
                   [this](const Order& order, const std::string& reason)
                   {
                     publishRejection(order, reason);
                   },
                   [this](const ReplaceAnswer& answer, const std::string* refusal)
                   {
                     onReplaceAnswer(answer, refusal);
                   }};
};

using BitgetOrderExecutor = BitgetOrderExecutorT<NoPolicies>;
using BitgetOrderExecutorWithRateLimit = BitgetOrderExecutorT<WithRateLimit>;
using BitgetOrderExecutorWithTimeout = BitgetOrderExecutorT<WithTimeout>;
using BitgetOrderExecutorFull = BitgetOrderExecutorT<FullPolicies>;

extern template class BitgetOrderExecutorT<NoPolicies>;
extern template class BitgetOrderExecutorT<WithRateLimit>;
extern template class BitgetOrderExecutorT<WithTimeout>;
extern template class BitgetOrderExecutorT<FullPolicies>;

}  // namespace lrvx
