/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2027 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * An executor with a rate limit is not created without one. A RateLimitConfig
 * with a capacity or a refillRate of 0 used to leave no limiter at all, and
 * every order went out at once, with nothing in the log. In the same way one
 * time of 0 in an OrderTimeoutConfig switched all of its timeouts off, and so did
 * leaving the config out, except with one constructor.
 */

#include "fake_venue.h"

#include "lrvx-connectors/hyperliquid/hl_exchange_client.h"
#include "lrvx-connectors/hyperliquid/hl_info_client.h"
#include "lrvx-connectors/hyperliquid/hl_signer.h"
#include "lrvx-connectors/hyperliquid/hyperliquid_order_executor.h"

#include "../../tests/support/captured_log.h"

#include <lrvx/log/atomic_logger.h>

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::test;

namespace
{

constexpr std::array kPolicies{RateLimitPolicy::REJECT, RateLimitPolicy::WAIT,
                               RateLimitPolicy::CALLBACK};

std::string refusal(uint32_t capacity, uint32_t refillRate)
{
  return "RateLimitConfig: capacity and refillRate must be above 0, got capacity " +
         std::to_string(capacity) + " and refillRate " + std::to_string(refillRate) +
         ". To send without a limit, use an executor whose policies have none: NoPolicies or "
         "WithTimeout";
}

std::string refusal(const OrderTimeoutConfig& c)
{
  return "OrderTimeoutConfig: every time must be above 0, got submitTimeoutMs " +
         std::to_string(c.submitTimeoutMs) + ", cancelTimeoutMs " +
         std::to_string(c.cancelTimeoutMs) + ", replaceTimeoutMs " +
         std::to_string(c.replaceTimeoutMs) + " and checkIntervalMs " +
         std::to_string(c.checkIntervalMs) +
         ". To send without timeouts, use an executor whose policies have none: NoPolicies or "
         "WithRateLimit";
}

RateLimitConfig tenPerSecond() { return limitOf(10, 10, RateLimitPolicy::REJECT); }

// What the constructor throws, "created" if it does not.
template <typename Make>
std::string outcomeOf(Make&& make)
{
  try
  {
    make();
  }
  catch (const std::invalid_argument& e)
  {
    return e.what();
  }
  return "created";
}

// The two Hyperliquid constructors an offline test can use.
struct HyperliquidBase
{
  static std::shared_ptr<ILogger> logger()
  {
    AtomicLoggerOptions opts;
    opts.directory = (std::filesystem::temp_directory_path() / "lrvx_rate_limit_config").string();
    opts.basename = "hl.log";
    std::filesystem::create_directories(opts.directory);
    return std::make_shared<AtomicLogger>(opts);
  }
};

// The same signature for everything.
class SameSignature final : public hl::ISigner
{
 public:
  std::string address() const override { return "0x00000000000000000000000000000000000000aa"; }

  std::optional<hl::HlSig> signL1(std::string_view, uint64_t, std::optional<std::string_view>,
                                  std::optional<uint64_t>, bool) override
  {
    return hl::HlSig{"0x01", "0x02", 28};
  }

  std::optional<hl::HlSig> signUserSigned(std::string_view, std::string_view,
                                          std::span<const hl::TypedField>) override
  {
    return std::nullopt;
  }
};

struct HyperliquidClientsRoute : HyperliquidBase
{
  template <typename Policies>
  static auto make(ITransport& transport, SymbolRegistry& registry, OrderTracker& tracker,
                   std::optional<RateLimitConfig> limit = std::nullopt,
                   std::optional<OrderTimeoutConfig> timeout = std::nullopt)
  {
    // The venue outlives the executor.
    const std::shared_ptr<ITransport> shared(&transport,
                                             [](ITransport*)
                                             {
                                             });
    HyperliquidExecutorOptions options;
    options.rateLimit = std::move(limit);
    options.timeout = std::move(timeout);
    return std::make_unique<HyperliquidOrderExecutorT<Policies>>(
        std::make_shared<hl::ExchangeClient>(shared, "https://venue.invalid",
                                             std::make_shared<SameSignature>(), false),
        std::make_shared<hl::InfoClient>(shared, "https://venue.invalid"), &registry, &tracker,
        logger(), std::move(options));
  }
};

// Hands every request on.
class Relay final : public ITransport
{
 public:
  explicit Relay(ITransport& to) : _to(to) {}

  void post(std::string_view url, std::string_view body,
            const std::vector<std::pair<std::string_view, std::string_view>>& headers,
            MoveOnlyFunction<void(std::string_view)> onSuccess,
            MoveOnlyFunction<void(std::string_view)> onError) override
  {
    _to.post(url, body, headers, std::move(onSuccess), std::move(onError));
  }

 private:
  ITransport& _to;
};

struct HyperliquidUrlRoute : HyperliquidBase
{
  template <typename Policies, typename... Limit>
  static auto make(ITransport& transport, SymbolRegistry& registry, OrderTracker& tracker,
                   Limit&&... limit)
  {
    return std::make_unique<HyperliquidOrderExecutorT<Policies>>(
        std::make_unique<Relay>(transport), "https://venue.invalid/exchange", "0x01", &registry,
        &tracker, logger(), "0xaccount", std::nullopt, false, std::forward<Limit>(limit)...);
  }
};

// The venue knows one coin; the Hyperliquid executors read it when created.
Reply answerMeta(const Request&) { return answer(R"({"universe":[{"name":"BTC"}]})"); }

}  // namespace

template <typename Route>
class RateLimitOfAnExecutor : public ::testing::Test
{
 protected:
  RateLimitOfAnExecutor() { venue.setHandler(answerMeta); }

  template <typename Policies, typename... Extra>
  std::string make(Extra&&... extra)
  {
    return outcomeOf(
        [&]
        {
          Route::template make<Policies>(venue, registry, tracker, std::forward<Extra>(extra)...);
        });
  }

  FakeVenue venue;
  SymbolRegistry registry;
  OrderTracker tracker;
};

using LimitedRoutes =
    ::testing::Types<BybitRoute, BitgetRoute, HyperliquidClientsRoute, HyperliquidUrlRoute>;
TYPED_TEST_SUITE(RateLimitOfAnExecutor, LimitedRoutes);

TYPED_TEST(RateLimitOfAnExecutor, AZeroIsRefused)
{
  for (const RateLimitPolicy policy : kPolicies)
  {
    SCOPED_TRACE(static_cast<int>(policy));
    EXPECT_EQ(this->template make<WithRateLimit>(limitOf(10, 0, policy)), refusal(10, 0));
    EXPECT_EQ(this->template make<WithRateLimit>(limitOf(0, 10, policy)), refusal(0, 10));
    EXPECT_EQ(this->template make<WithRateLimit>(limitOf(0, 0, policy)), refusal(0, 0));
  }
  EXPECT_EQ(this->venue.count(), 0u) << "a refused executor has asked the venue for something";
}

TYPED_TEST(RateLimitOfAnExecutor, ANumberThatIsNotSetIsAZero)
{
  RateLimitConfig noRate;
  noRate.capacity = 10;
  EXPECT_EQ(this->template make<WithRateLimit>(std::move(noRate)), refusal(10, 0));

  RateLimitConfig noCapacity;
  noCapacity.refillRate = 10;
  EXPECT_EQ(this->template make<WithRateLimit>(std::move(noCapacity)), refusal(0, 10));
}

TYPED_TEST(RateLimitOfAnExecutor, NoConfigIsRefused)
{
  EXPECT_EQ(this->template make<WithRateLimit>(), refusal(0, 0));
  EXPECT_EQ(this->template make<FullPolicies>(), refusal(0, 0));
  EXPECT_EQ(this->venue.count(), 0u);
}

TYPED_TEST(RateLimitOfAnExecutor, TheSmallestLimitIsTaken)
{
  for (const RateLimitPolicy policy : kPolicies)
  {
    SCOPED_TRACE(static_cast<int>(policy));
    EXPECT_EQ(this->template make<WithRateLimit>(limitOf(1, 1, policy)), "created");
  }
}

TYPED_TEST(RateLimitOfAnExecutor, AnExecutorWithoutALimitNeedsNoConfig)
{
  EXPECT_EQ(this->template make<NoPolicies>(), "created");
  EXPECT_EQ(this->template make<WithTimeout>(), "created");
}

// The constructors that take the timeouts as well.
template <typename Route>
class RateLimitNextToTimeouts : public RateLimitOfAnExecutor<Route>
{
};

using TimedRoutes = ::testing::Types<BybitRoute, BitgetRoute>;
TYPED_TEST_SUITE(RateLimitNextToTimeouts, TimedRoutes);

TYPED_TEST(RateLimitNextToTimeouts, TheLimitIsNeededThereToo)
{
  EXPECT_EQ(this->template make<FullPolicies>(OrderTimeoutConfig{}), refusal(0, 0));
  EXPECT_EQ(this->template make<FullPolicies>(limitOf(10, 0, RateLimitPolicy::REJECT),
                                              OrderTimeoutConfig{}),
            refusal(10, 0));
  EXPECT_EQ(this->template make<FullPolicies>(limitOf(10, 10, RateLimitPolicy::REJECT),
                                              OrderTimeoutConfig{}),
            "created");
  EXPECT_EQ(this->template make<WithTimeout>(OrderTimeoutConfig{}), "created");
}

TYPED_TEST(RateLimitNextToTimeouts, ATimeoutOfZeroIsRefused)
{
  for (int OrderTimeoutConfig::*time :
       {&OrderTimeoutConfig::submitTimeoutMs, &OrderTimeoutConfig::cancelTimeoutMs,
        &OrderTimeoutConfig::replaceTimeoutMs, &OrderTimeoutConfig::checkIntervalMs})
  {
    for (const int value : {0, -1})
    {
      OrderTimeoutConfig config;
      config.*time = value;
      const std::string expected = refusal(config);
      SCOPED_TRACE(expected);
      EXPECT_EQ(this->template make<FullPolicies>(limitOf(10, 10, RateLimitPolicy::REJECT),
                                                  std::move(config)),
                expected);

      OrderTimeoutConfig alone;
      alone.*time = value;
      EXPECT_EQ(this->template make<WithTimeout>(std::move(alone)), expected);
    }
  }

  OrderTimeoutConfig shortest;
  shortest.submitTimeoutMs = shortest.cancelTimeoutMs = shortest.replaceTimeoutMs = 1;
  shortest.checkIntervalMs = 1;
  EXPECT_EQ(this->template make<WithTimeout>(std::move(shortest)), "created");
}

TEST(HyperliquidTimeouts, ATimeoutOfZeroIsRefused)
{
  FakeVenue venue;
  SymbolRegistry registry;
  OrderTracker tracker;
  OrderTimeoutConfig config;
  config.cancelTimeoutMs = 0;
  const std::string expected = refusal(config);
  EXPECT_EQ(outcomeOf(
                [&]
                {
                  HyperliquidClientsRoute::make<WithTimeout>(venue, registry, tracker, std::nullopt,
                                                             std::move(config));
                }),
            expected);
  EXPECT_EQ(venue.count(), 0u) << "a refused executor has asked the venue for something";
}

// Without an OrderTimeoutConfig the times are the defaults: 3 s for a cancel.
TEST(TimeoutsOfAnExecutor, NoConfigTakesTheDefaults)
{
  test_support::CapturedLog log;
  FakeVenue venue;
  venue.setHandler(
      [](const Request& q)
      {
        return q.body.find(R"("type":"meta")") != std::string::npos ? answerMeta(q) : held();
      });
  SymbolRegistry registry;
  OrderTracker tracker;
  SymbolInfo btc;
  btc.exchange = "hyperliquid";
  btc.symbol = "BTC";
  const SymbolId onBybit = registerBtc(registry, "bybit");
  const SymbolId onBitget = registerBtc(registry, "bitget");
  const SymbolId onHyperliquid = registry.registerSymbol(btc);

  auto bybit = BybitRoute::make<WithTimeout>(venue, registry, tracker);
  auto bybitFull = BybitRoute::make<FullPolicies>(venue, registry, tracker, tenPerSecond());
  auto bitget = BitgetRoute::make<WithTimeout>(venue, registry, tracker);
  auto bitgetFull = BitgetRoute::make<FullPolicies>(venue, registry, tracker, tenPerSecond());
  // The constructor that takes an address signs in another process, hl_signerd;
  // it sets its timeouts up in the same place.
  auto hyperliquid = HyperliquidClientsRoute::make<WithTimeout>(venue, registry, tracker);

  OrderId last = 0;
  const auto sendAndCancel = [&](auto& executor, SymbolId symbol)
  {
    Order order;
    order.id = ++last;
    order.symbol = symbol;
    order.side = Side::BUY;
    order.type = OrderType::LIMIT;
    order.price = Price::fromDouble(60000);
    order.quantity = Quantity::fromDouble(0.01);
    executor.submitOrder(order);
    executor.cancelOrder(order.id);
  };
  sendAndCancel(*bybit, onBybit);
  sendAndCancel(*bybitFull, onBybit);
  sendAndCancel(*bitget, onBitget);
  sendAndCancel(*bitgetFull, onBitget);
  sendAndCancel(*hyperliquid, onHyperliquid);

  for (OrderId id = 1; id <= last; ++id)
  {
    const std::string line =
        "Rejecting timed out order: orderId=" + std::to_string(id) + " op=cancel";
    EXPECT_TRUE(eventually(
        [&]
        {
          return log.mentioning(log.warnings(), line) == 1;
        },
        std::chrono::seconds(10)))
        << line;
  }
}
