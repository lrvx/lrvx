/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * The Hyperliquid executor calls tryAcquire() with no onRejected callback
 * on all three order paths, so a submit, cancel or replace that the
 * client-side limiter refuses returns silently: no transport call, no
 * OrderEvent, and -- for a cancel -- an OrderTracker that goes on
 * reporting the order as live. That is the exact failure the onRejected
 * overload of tryAcquire was added for, and the one Bitget already wires
 * up through publishRateLimited().
 *
 * hl_sign_with_sdk() is shadowed here by the same link seam
 * unit_test_order_serialization_hyperliquid.cpp uses: this translation
 * unit's definition satisfies the linker before hl_signer.cpp.o is
 * searched, so no signing helper and no socket are involved.
 */

#include "lrvx-connectors/hyperliquid/hl_signer.h"
#include "lrvx-connectors/hyperliquid/hyperliquid_order_executor.h"

#include <lrvx/common.h>
#include <lrvx/engine/symbol_registry.h>
#include <lrvx/execution/abstract_execution_listener.h>
#include <lrvx/execution/bus/order_execution_bus.h>
#include <lrvx/execution/events/order_event.h>
#include <lrvx/execution/order.h>
#include <lrvx/execution/order_tracker.h>
#include <lrvx/log/atomic_logger.h>

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace lrvx::hl
{
std::optional<HlSig> hl_sign_with_sdk(const HlSignParams&)
{
  return HlSig{"0xdeadbeef", "0xcafebabe", 27};
}
}  // namespace lrvx::hl

using namespace lrvx;

namespace
{

// The executor has a transport-injecting constructor and a rate-limited
// constructor, but no constructor that takes both -- and the rate-limited
// one builds a real CurlTransport and fetches the asset map from
// api.hyperliquid.xyz before it returns, which is not something an offline
// test can use. The tests below are written against the overload that is
// missing; without it they fail with the signature they need.
//
// needs: HyperliquidOrderExecutorT(std::unique_ptr<ITransport> transport,
//            std::string restUrl, std::string privateKeyHex, SymbolRegistry* registry,
//            OrderTracker* orderTracker, std::shared_ptr<ILogger> logger,
//            std::string accountAddress, std::optional<std::string> vaultAddress,
//            bool mainnet, RateLimitConfig rateLimitConfig)
//
// It has to be usable from another translation unit: an explicit
// instantiation of the class template does not instantiate its member
// templates, so the existing rate-limit constructors, declared in the header
// and defined in the .cpp, would not link here. Defining this one in the
// header (as the non-template constructors effectively are, through the
// explicit instantiations) is the straightforward way.
template <typename Exec>
inline constexpr bool kHasRateLimitedTransportCtor =
    std::is_constructible_v<Exec, std::unique_ptr<ITransport>, std::string, std::string,
                            SymbolRegistry*, OrderTracker*, std::shared_ptr<ILogger>, std::string,
                            std::optional<std::string>, bool, RateLimitConfig>;

constexpr const char* kMissingCtor =
    "no offline constructor for a rate-limited Hyperliquid executor. needs: "
    "HyperliquidOrderExecutorT(std::unique_ptr<ITransport>, std::string restUrl, "
    "std::string privateKeyHex, SymbolRegistry*, OrderTracker*, std::shared_ptr<ILogger>, "
    "std::string accountAddress, std::optional<std::string> vaultAddress, bool mainnet, "
    "RateLimitConfig)";

std::string tempLogDir()
{
  auto dir = std::filesystem::temp_directory_path() / "lrvx_hl_rate_limit_test_logs";
  std::filesystem::create_directories(dir);
  return dir.string();
}

std::shared_ptr<AtomicLogger> makeLogger(const char* name)
{
  AtomicLoggerOptions opts;
  opts.directory = tempLogDir();
  opts.basename = name;
  return std::make_shared<AtomicLogger>(opts);
}

// Answers the asset-map fetch the constructor makes and records everything
// else, so an order call can be told apart from the meta round-trip.
class FakeTransport final : public ITransport
{
 public:
  void post(std::string_view url, std::string_view body,
            const std::vector<std::pair<std::string_view, std::string_view>>&,
            MoveOnlyFunction<void(std::string_view)> onSuccess,
            MoveOnlyFunction<void(std::string_view)>) override
  {
    if (url.ends_with("/info"))
    {
      if (onSuccess)
      {
        onSuccess(R"({"universe":[{"name":"BTC"}]})");
      }
      return;
    }
    calls.push_back(std::string(body));
    if (onSuccess)
    {
      onSuccess(nextResponse);
    }
  }

  std::vector<std::string> calls;
  std::string nextResponse =
      R"({"status":"ok","response":{"type":"order","data":{"statuses":[{"resting":{"oid":777}}]}}})";
};

// Reads the raw OrderEvent rather than the typed callback: REJECTED and
// REJECTED_RATE_LIMIT both arrive at onOrderRejected(), so the typed form
// cannot tell a venue rejection from a budget refusal -- which is the whole
// difference a listener has to act on. The order is kept too: a refusal has
// to name the order it refused, not just its id.
class RejectionWatcher final : public IOrderExecutionListener
{
 public:
  RejectionWatcher() : IOrderExecutionListener(11) {}

  struct Rejection
  {
    OrderEventStatus status;
    Order order;
    std::string reason;
  };

  void onOrderEvent(const OrderEvent& ev) override
  {
    if (ev.status != OrderEventStatus::REJECTED &&
        ev.status != OrderEventStatus::REJECTED_RATE_LIMIT)
    {
      return;
    }
    std::lock_guard<std::mutex> lk(_m);
    _rejected.push_back({ev.status, ev.order, ev.rejectReason});
  }

  std::vector<Rejection> rejected()
  {
    std::lock_guard<std::mutex> lk(_m);
    return _rejected;
  }

 private:
  std::mutex _m;
  std::vector<Rejection> _rejected;
};

RateLimitConfig limitConfig(uint32_t capacity, uint32_t refillRate)
{
  RateLimitConfig cfg;
  cfg.capacity = capacity;
  cfg.refillRate = refillRate;
  cfg.policy = RateLimitPolicy::REJECT;
  return cfg;
}

Order makeOrder(OrderId id, SymbolId symbol)
{
  Order o;
  o.id = id;
  o.symbol = symbol;
  o.side = Side::BUY;
  o.type = OrderType::LIMIT;
  o.price = Price::fromDouble(60000.0);
  o.quantity = Quantity::fromDouble(1.0);
  return o;
}

// Everything the three tests share, so the constructor under test appears
// once. Templated on the executor so the body is only instantiated when the
// constructor it needs exists.
template <typename Exec>
struct Harness
{
  std::unique_ptr<FakeTransport> owner{std::make_unique<FakeTransport>()};
  FakeTransport* transport{owner.get()};
  SymbolRegistry registry;
  OrderTracker tracker;
  SymbolId symbol{0};
  OrderExecutionBus bus;
  RejectionWatcher watcher;
  std::unique_ptr<Exec> executor;

  explicit Harness(const char* logName, RateLimitConfig cfg)
  {
    SymbolInfo info;
    info.exchange = "hyperliquid";
    info.symbol = "BTC";
    info.type = InstrumentType::Future;
    symbol = registry.registerSymbol(info);

    executor = std::make_unique<Exec>(std::move(owner), std::string("https://unused.invalid/order"),
                                      std::string("0x01"), &registry, &tracker, makeLogger(logName),
                                      std::string("0xaccount"), std::optional<std::string>{}, false,
                                      std::move(cfg));

    bus.subscribe(&watcher);
    bus.start();
    executor->setOrderBus(&bus);
  }

  ~Harness() { bus.stop(); }
};

template <typename Exec>
void rejectedSubmitIsReported()
{
  if constexpr (kHasRateLimitedTransportCtor<Exec>)
  {
    Harness<Exec> h("hl_rl_submit.log", limitConfig(1, 1));

    h.executor->submitOrder(makeOrder(1, h.symbol));
    h.executor->submitOrder(makeOrder(2, h.symbol));
    h.bus.flush();

    ASSERT_EQ(h.transport->calls.size(), 1u) << "the second order must not reach the venue";

    const auto rejected = h.watcher.rejected();
    ASSERT_EQ(rejected.size(), 1u)
        << "a submit the client-side limiter refused produced no event at all";
    EXPECT_EQ(rejected[0].order.id, 2u);
    EXPECT_EQ(rejected[0].status, OrderEventStatus::REJECTED_RATE_LIMIT)
        << "a client-side budget refusal published as a plain REJECTED is indistinguishable "
           "from a venue rejection, and the two call for opposite reactions";

    // A submit that never left the process is not an order: the tracker must
    // not be holding one.
    EXPECT_FALSE(h.tracker.exists(2)) << "a refused submit was recorded as a live order";
  }
  else
  {
    FAIL() << kMissingCtor;
  }
}

template <typename Exec>
void rejectedCancelIsReported()
{
  if constexpr (kHasRateLimitedTransportCtor<Exec>)
  {
    Harness<Exec> h("hl_rl_cancel.log", limitConfig(1, 1));

    h.executor->submitOrder(makeOrder(1, h.symbol));
    ASSERT_EQ(h.transport->calls.size(), 1u);

    h.executor->cancelOrder(1);
    h.bus.flush();

    EXPECT_EQ(h.transport->calls.size(), 1u);

    const auto rejected = h.watcher.rejected();
    ASSERT_EQ(rejected.size(), 1u)
        << "the cancel never left the process and nothing said so -- the tracker still reports "
           "order 1 as live";
    EXPECT_EQ(rejected[0].order.id, 1u);
    EXPECT_EQ(rejected[0].status, OrderEventStatus::REJECTED_RATE_LIMIT);

    // The refusal has to carry the order it refused, resolved from the
    // tracker, not a bare shell with nothing but an id: a listener that has to
    // re-place or reconcile the cancel has no other source for the symbol,
    // side, price and size.
    const Order expected = makeOrder(1, h.symbol);
    EXPECT_EQ(rejected[0].order.symbol, expected.symbol);
    EXPECT_EQ(rejected[0].order.side, expected.side);
    EXPECT_EQ(rejected[0].order.price.raw(), expected.price.raw());
    EXPECT_EQ(rejected[0].order.quantity.raw(), expected.quantity.raw());

    // And the order itself is untouched: a cancel that was never sent cannot
    // have changed anything at the venue.
    const auto state = h.tracker.get(1);
    ASSERT_TRUE(state.has_value()) << "the refused cancel lost the order it targeted";
    EXPECT_EQ(state->status, OrderEventStatus::SUBMITTED);
    EXPECT_FALSE(state->isTerminal());
  }
  else
  {
    FAIL() << kMissingCtor;
  }
}

template <typename Exec>
void rejectedReplaceIsReported()
{
  if constexpr (kHasRateLimitedTransportCtor<Exec>)
  {
    Harness<Exec> h("hl_rl_replace.log", limitConfig(1, 1));

    h.executor->submitOrder(makeOrder(1, h.symbol));
    ASSERT_EQ(h.transport->calls.size(), 1u);

    Order replacement = makeOrder(2, h.symbol);
    replacement.price = Price::fromDouble(60500.0);
    h.executor->replaceOrder(1, replacement);
    h.bus.flush();

    EXPECT_EQ(h.transport->calls.size(), 1u);
    const auto rejected = h.watcher.rejected();
    ASSERT_EQ(rejected.size(), 1u) << "a replace the limiter refused left no trace on the bus";
    EXPECT_EQ(rejected[0].status, OrderEventStatus::REJECTED_RATE_LIMIT);
  }
  else
  {
    FAIL() << kMissingCtor;
  }
}

// RateLimitPolicy::CALLBACK is the third way a request can be refused, and it
// has to reach the bus like the other two. The configured callback is a
// notification for the operator; the OrderEvent is what the strategy acts on,
// and a policy that notifies and then says nothing to the bus leaves the
// order in exactly the silence the gate was built to end.
template <typename Exec>
void callbackPolicyRefusalIsReported()
{
  if constexpr (kHasRateLimitedTransportCtor<Exec>)
  {
    std::atomic<int> notified{0};
    RateLimitConfig cfg = limitConfig(1, 1);
    cfg.policy = RateLimitPolicy::CALLBACK;
    cfg.onRateLimited = [&notified](OrderId, std::chrono::nanoseconds)
    {
      ++notified;
    };

    Harness<Exec> h("hl_rl_callback.log", std::move(cfg));

    h.executor->submitOrder(makeOrder(1, h.symbol));
    h.executor->submitOrder(makeOrder(2, h.symbol));
    h.bus.flush();

    EXPECT_EQ(h.transport->calls.size(), 1u)
        << "CALLBACK notified and sent the order anyway, over the budget";
    EXPECT_EQ(notified.load(), 1) << "the configured rate-limit callback never fired";

    const auto rejected = h.watcher.rejected();
    ASSERT_EQ(rejected.size(), 1u) << "CALLBACK denied the submit and published nothing at all";
    EXPECT_EQ(rejected[0].order.id, 2u);
    EXPECT_EQ(rejected[0].status, OrderEventStatus::REJECTED_RATE_LIMIT);
  }
  else
  {
    FAIL() << kMissingCtor;
  }
}

// Control: inside the budget the submit goes out and nothing is reported as
// rejected. Green once the constructor exists; it is the counterweight to
// the three tests above, which must not be satisfiable by rejecting
// everything.
template <typename Exec>
void submitInsideTheBudgetIsNotReported()
{
  if constexpr (kHasRateLimitedTransportCtor<Exec>)
  {
    Harness<Exec> h("hl_rl_control.log", limitConfig(4, 4));

    h.executor->submitOrder(makeOrder(1, h.symbol));
    h.bus.flush();

    EXPECT_EQ(h.transport->calls.size(), 1u);
    EXPECT_TRUE(h.watcher.rejected().empty());
  }
  else
  {
    FAIL() << kMissingCtor;
  }
}

// Under WAIT a deferred request runs on the sender thread, and a request the
// executor refuses answers onResult on that thread. Destroying the executor
// from that answer calls stop() on the sender thread itself: stop() must not
// self-join, and a request queued behind it must be refused, not sent.
void destroyedFromADeferredResult()
{
  using Exec = HyperliquidOrderExecutorWithRateLimit;
  RateLimitConfig cfg = limitConfig(1, 20);
  cfg.policy = RateLimitPolicy::WAIT;
  Harness<Exec> h("hl_rl_self_destroy.log", std::move(cfg));

  std::mutex m;
  std::condition_variable cv;
  bool destroyed = false;
  std::optional<std::pair<bool, std::string>> queuedResult;

  h.executor->setLeverage(h.symbol, 5, true);
  ASSERT_EQ(h.transport->calls.size(), 1u) << "the first request holds the only token";

  h.executor->setLeverage(h.symbol, 0, true,
                          [&](bool, const std::string&)
                          {
                            h.executor.reset();
                            std::lock_guard lk(m);
                            destroyed = true;
                            cv.notify_all();
                          });
  h.executor->setLeverage(h.symbol, 0, true,
                          [&](bool ok, const std::string& detail)
                          {
                            std::lock_guard lk(m);
                            queuedResult.emplace(ok, detail);
                            cv.notify_all();
                          });

  std::unique_lock lk(m);
  ASSERT_TRUE(cv.wait_for(lk, std::chrono::seconds(5),
                          [&]
                          {
                            return destroyed && queuedResult.has_value();
                          }))
      << "the deferred request never ran, or the one queued behind it was never answered";
  EXPECT_FALSE(queuedResult->first);
  EXPECT_EQ(queuedResult->second, "client-side rate limit")
      << "the request queued behind the destroying one must be refused by the limiter, not "
         "carried out by an executor that no longer exists";
}

}  // namespace

TEST(HyperliquidRateLimitReject, ExecutorDestroyedFromADeferredResultOnTheSenderThread)
{
  destroyedFromADeferredResult();
}

TEST(HyperliquidRateLimitReject, RejectedSubmitIsReported)
{
  rejectedSubmitIsReported<HyperliquidOrderExecutorWithRateLimit>();
}

TEST(HyperliquidRateLimitReject, RejectedCancelIsReported)
{
  rejectedCancelIsReported<HyperliquidOrderExecutorWithRateLimit>();
}

TEST(HyperliquidRateLimitReject, RejectedReplaceIsReported)
{
  rejectedReplaceIsReported<HyperliquidOrderExecutorWithRateLimit>();
}

TEST(HyperliquidRateLimitReject, CallbackPolicyRefusalIsReported)
{
  callbackPolicyRefusalIsReported<HyperliquidOrderExecutorWithRateLimit>();
}

TEST(HyperliquidRateLimitReject, SubmitInsideTheBudgetIsNotReported)
{
  submitInsideTheBudgetIsNotReported<HyperliquidOrderExecutorWithRateLimit>();
}
