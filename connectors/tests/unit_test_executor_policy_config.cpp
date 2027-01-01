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
 * every order went out at once, with nothing in the log.
 */

#include "fake_venue.h"

#include "lrvx-connectors/hyperliquid/hl_exchange_client.h"
#include "lrvx-connectors/hyperliquid/hl_info_client.h"
#include "lrvx-connectors/hyperliquid/hl_signer.h"
#include "lrvx-connectors/hyperliquid/hyperliquid_order_executor.h"

#include <lrvx/log/atomic_logger.h>

#include <gtest/gtest.h>

#include <array>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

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

struct HyperliquidClientsRoute : HyperliquidBase
{
  template <typename Policies>
  static auto make(ITransport& transport, SymbolRegistry& registry, OrderTracker& tracker,
                   std::optional<RateLimitConfig> limit = std::nullopt)
  {
    // The venue outlives the executor.
    const std::shared_ptr<ITransport> shared(&transport,
                                             [](ITransport*)
                                             {
                                             });
    HyperliquidExecutorOptions options;
    options.rateLimit = std::move(limit);
    return std::make_unique<HyperliquidOrderExecutorT<Policies>>(
        std::make_shared<hl::ExchangeClient>(shared, "https://venue.invalid",
                                             hl::makeDaemonSigner("0x01"), false),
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
