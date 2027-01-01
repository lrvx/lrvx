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
#include "lrvx-connectors/execution/timeout_order_tracker.h"
#include "lrvx-connectors/hyperliquid/hl_actions.h"
#include "lrvx-connectors/hyperliquid/hl_exchange_client.h"
#include "lrvx-connectors/hyperliquid/hl_info_client.h"
#include "lrvx-connectors/hyperliquid/hl_info_types_account.h"
#include "lrvx-connectors/hyperliquid/hyperliquid_order_ledger.h"
#include "lrvx-connectors/util/rate_limit_config.h"

#include <lrvx/engine/symbol_registry.h>
#include <lrvx/execution/bus/order_execution_bus.h>
#include <lrvx/execution/order_tracker.h>
#include <lrvx/log/abstract_logger.h>
#include <lrvx/net/abstract_transport.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace lrvx
{

// Hyperliquid has no market-order primitive: a market order is an IOC limit
// at reference * (1 + slippage) for a buy and reference * (1 - slippage) for a
// sell, rounded to 5 significant figures. A caller that wants a market order
// sets order.type = MARKET and order.price = marketPriceWithSlippage(mid,
// side, 0.05). Prices of 100000 and above are rounded to an integer
// instead, which HL accepts regardless of significant figures. The executor
// still clamps the decimals to the asset's 6 - szDecimals (8 - szDecimals on
// a spot pair) when it sends.
//
// The arithmetic is exact fixed point: slippage is rounded to the nearest
// 1e-8, and a result exactly halfway between two allowed prices goes up for a
// buy and down for a sell. A market trigger's limit price uses the same rule.
//
// Returns a zero Price when reference is not positive, slippage is outside
// [0, 1) or rounds to 1, or the result is zero or does not fit a Price;
// submitOrder rejects that as an unpriced market order.
Price marketPriceWithSlippage(Price reference, Side side, double slippage);

// The venue's kinds of tradable asset, each with its own asset numbering,
// price precision and metadata. The spelling of the engine symbol
// (SymbolInfo::symbol) selects the class:
//
//  - Perp: a coin of the first perp dex as `meta` names it ("BTC"), with no
//    '/', ':', '@' or '#'. Asset: the coin's index in meta's universe.
//  - BuilderPerp: a name with ':', as the builder dex names the coin
//    ("xyz:XYZ100"). Asset: 100000 + 10000 * the dex's index in `perpDexs` +
//    the coin's index in that dex's universe.
//  - Spot: a name with '/' or starting with '@'. Either the pair's coin as
//    `spotMeta` names it ("PURR/USDC", "@107"), or BASE/QUOTE in token names
//    ("HYPE/USDC"); a BASE/QUOTE that matches more than one pair is refused.
//    Asset: 10000 + the pair's `index` field (not its position). Sizes follow
//    the base token's szDecimals.
//
// A name starting with '#' is an outcome side, which is not traded. Prices
// have at most 5 significant figures (an integer is always allowed) and at
// most 6 - szDecimals decimals on a perp, 8 - szDecimals on a spot pair.
//
// The venue does not support these on a spot pair, so they are refused
// locally with the venue's wording in the reason: reduce-only orders (single,
// batch leg, modify or TWAP), trigger orders and placePosTpsl, TRAILING_STOP,
// setLeverage and updateIsolatedMargin.
enum class HyperliquidAssetClass : uint8_t
{
  Perp,
  BuilderPerp,
  Spot,
};

// Each class enabled costs a weight-20 request at construction (two for
// BuilderPerp).
struct HyperliquidAssetClasses
{
  bool perp{true};
  bool builderPerp{false};
  bool spot{false};

  static constexpr HyperliquidAssetClasses all() { return {true, true, true}; }
  constexpr bool has(HyperliquidAssetClass c) const
  {
    return c == HyperliquidAssetClass::Perp          ? perp
           : c == HyperliquidAssetClass::BuilderPerp ? builderPerp
                                                     : spot;
  }
};

// Settings for the constructor that takes ready clients. Move-only (the
// policy settings hold move-only callbacks).
struct HyperliquidExecutorOptions
{
  // The vault or subaccount every action is for. Unset or empty trades the
  // signer's account (for an API wallet, its master account).
  std::optional<std::string> vaultAddress;
  // Shared with HyperliquidUserStream, so a fill reported by both is
  // published once. nullptr: the executor keeps its own.
  std::shared_ptr<HyperliquidOrderLedger> ledger;
  // A builder fee on every "order" action (submitOrder, submitOrders,
  // placePosTpsl). The venue caps it at 100 tenths of a basis point (0.1%) on
  // a perp and 1000 (1%) on a spot pair; an order whose class cap the fee
  // exceeds is refused locally.
  std::optional<hl::action::Builder> builder;
  // Priority rate in 1e-8 of notional, put on order actions where the venue
  // allows it: all orders IOC (MARKET counts), or all non-reduce-only ALO.
  std::optional<uint64_t> priorityRate;
  // Every action carries expiresAfter = send time + this, so the venue
  // refuses a late action instead of executing it. A refused action costs
  // five times the usual address-based rate limit.
  std::optional<std::chrono::milliseconds> expiresAfter;
  // Use the venue's fast cancel flag. A fast cancel cannot reach a trigger
  // order, so trigger-order cancels never carry it.
  bool fastCancel{true};
  // Used by the policies the executor type enables, ignored otherwise. A
  // rate-limit policy needs its config; an unset timeout takes the defaults.
  std::optional<RateLimitConfig> rateLimit;
  std::optional<OrderTimeoutConfig> timeout;
  // Default: perps of the first dex only. The constructor reads the asset map
  // of each enabled class (`meta`; `perpDexs` and `allPerpMetas`; `spotMeta`).
  // A symbol of a class not enabled is refused without a request.
  HyperliquidAssetClasses assetClasses{};
  // The account the signer trades for when vaultAddress is unset (an API
  // wallet's master, or the key's own address). The executor queries the
  // venue for this account (or vaultAddress) after a lost order answer and
  // after a modify (see submitOrder, replaceOrder); with neither address it
  // makes no such query.
  std::optional<std::string> accountAddress;
  // The wait before each of those queries, one attempt per entry. What is not
  // settled after the last one is left as it is, with an error in the log,
  // except a modify the venue shows no trace of (see replaceOrder).
  std::vector<std::chrono::milliseconds> venueQueryBackoff{
      std::chrono::milliseconds{500}, std::chrono::milliseconds{1000},
      std::chrono::milliseconds{2000}, std::chrono::milliseconds{4000},
      std::chrono::milliseconds{8000}};
};

// The venue slices a TWAP over `minutes` (5 to 1440). Slice fills reach the
// user stream, not this executor, tagged with the TWAP id.
struct HyperliquidTwapRequest
{
  SymbolId symbol{};
  Side side{Side::BUY};
  Quantity quantity{};
  bool reduceOnly{false};
  int minutes{0};
  bool randomize{false};
};

template <typename Policies = NoPolicies>
class HyperliquidOrderExecutorT
{
 public:
  using RateLimitPolicy = typename Policies::RateLimitType;
  using TimeoutPolicy = typename Policies::TimeoutType;

  // Actions are signed by the key and executed for the key's account (an API
  // wallet's master) or for vaultAddress (empty is none). accountAddress is
  // as in HyperliquidExecutorOptions; empty is none.
  //
  // restUrl is the /exchange endpoint or the API base; the asset map is read
  // from /info on the same base. `mainnet` must agree with that host when it
  // is one of the venue's two (see the constructor taking clients).
  HyperliquidOrderExecutorT(std::string restUrl, std::string privateKeyHex,
                            SymbolRegistry* registry, OrderTracker* orderTracker,
                            std::shared_ptr<ILogger> logger, std::string accountAddress,
                            std::optional<std::string> vaultAddress, bool mainnet);

  // Transport-injecting overload. Production code always goes through the
  // constructor above, which owns a real CurlTransport; this one exists so
  // tests can hand in a fake ITransport and observe the exact request body
  // this executor builds, without a live signing helper or network access.
  HyperliquidOrderExecutorT(std::unique_ptr<ITransport> transport, std::string restUrl,
                            std::string privateKeyHex, SymbolRegistry* registry,
                            OrderTracker* orderTracker, std::shared_ptr<ILogger> logger,
                            std::string accountAddress, std::optional<std::string> vaultAddress,
                            bool mainnet);

  // Transport-injecting overload of the rate-limited constructor. The
  // rate-limited constructor below builds its own CurlTransport and fetches
  // the asset map over the network before it returns, so the limiter
  // could not be exercised without a network; this one takes both the
  // transport and the budget.
  //
  // Defined here rather than in the .cpp on purpose: an explicit
  // instantiation of a class template does not instantiate its member
  // templates, so a constructor template defined in the .cpp is not available
  // to any other translation unit.
  template <typename P = Policies, typename = std::enable_if_t<P::RateLimitType::enabled>>
  HyperliquidOrderExecutorT(std::unique_ptr<ITransport> transport, std::string restUrl,
                            std::string privateKeyHex, SymbolRegistry* registry,
                            OrderTracker* orderTracker, std::shared_ptr<ILogger> logger,
                            std::string accountAddress, std::optional<std::string> vaultAddress,
                            bool mainnet, RateLimitConfig rateLimitConfig)
      : HyperliquidOrderExecutorT(
            LegacySetup{std::shared_ptr<ITransport>(std::move(transport)), std::move(restUrl),
                        std::move(privateKeyHex), std::move(accountAddress),
                        std::move(vaultAddress), mainnet, std::move(rateLimitConfig), std::nullopt},
            registry, orderTracker, std::move(logger))
  {
  }

  // Safe to call from inside one of this executor's callbacks (on the
  // transport's thread). The clients are released on a separate thread once
  // the running callbacks return, since a transport destroyed on its own
  // thread would join itself. Callbacks that answer later are no-ops.
  ~HyperliquidOrderExecutorT();

  template <typename P = Policies, typename = std::enable_if_t<P::RateLimitType::enabled>>
  HyperliquidOrderExecutorT(std::string restUrl, std::string privateKeyHex,
                            SymbolRegistry* registry, OrderTracker* orderTracker,
                            std::shared_ptr<ILogger> logger, std::string accountAddress,
                            std::optional<std::string> vaultAddress, bool mainnet,
                            RateLimitConfig rateLimitConfig);

  template <typename P = Policies, typename = std::enable_if_t<P::TimeoutType::enabled>>
  HyperliquidOrderExecutorT(std::string restUrl, std::string privateKeyHex,
                            SymbolRegistry* registry, OrderTracker* orderTracker,
                            std::shared_ptr<ILogger> logger, std::string accountAddress,
                            std::optional<std::string> vaultAddress, bool mainnet,
                            OrderTimeoutConfig timeoutConfig);

  template <typename P = Policies,
            typename = std::enable_if_t<P::RateLimitType::enabled && P::TimeoutType::enabled>>
  HyperliquidOrderExecutorT(std::string restUrl, std::string privateKeyHex,
                            SymbolRegistry* registry, OrderTracker* orderTracker,
                            std::shared_ptr<ILogger> logger, std::string accountAddress,
                            std::optional<std::string> vaultAddress, bool mainnet,
                            RateLimitConfig rateLimitConfig, OrderTimeoutConfig timeoutConfig);

  // Takes ready clients, so the caller picks the transport (HTTPS or the
  // websocket post channel) and the signer. Reads the asset map of every
  // enabled class through `info` before returning, waiting up to 15 s in all.
  // The constructors above build an HTTPS transport, sign through hl_signerd
  // and trade first-dex perps only.
  //
  // Both clients must address the same network, since asset numbering
  // differs between networks. When their hosts differ, or a host is the
  // mainnet or testnet API while `exchange` signs for the other network, no
  // asset map is read and every call is refused with that reason, which is
  // logged once and returned by assetLoadError().
  HyperliquidOrderExecutorT(std::shared_ptr<hl::ExchangeClient> exchange,
                            std::shared_ptr<hl::InfoClient> info, SymbolRegistry* registry,
                            OrderTracker* orderTracker, std::shared_ptr<ILogger> logger,
                            HyperliquidExecutorOptions options = {});

  // ok is true only when the venue answered {"status":"ok"}; detail carries
  // the venue's error, the transport error, or why the request was not sent.
  // Any callback handed to a method below may destroy the executor.
  using ResultCallback = std::function<void(bool ok, const std::string& detail)>;
  using LeverageCallback = ResultCallback;

  // submitOrder sends HL's "limit" order object for LIMIT and MARKET (MARKET
  // is an IOC limit at order.price, which must be set -- see
  // marketPriceWithSlippage) and HL's "trigger" object for STOP_MARKET,
  // STOP_LIMIT, TAKE_PROFIT_MARKET and TAKE_PROFIT_LIMIT, with
  // order.triggerPrice as triggerPx. A market trigger still carries a limit
  // price on the wire: the trigger moved 10% to the aggressive side, then
  // onto the price grid in the same direction; order.price is ignored. An
  // accepted trigger order is published SUBMITTED, then PENDING_TRIGGER, and
  // stays cancellable.
  //
  // Time in force: GTC is "Gtc", IOC is "Ioc", flags.postOnly makes "Alo";
  // FOK and GTD are rejected.
  //
  // TRAILING_STOP goes out as HL's trailingStop action: a retracement of
  // order.trailingOffset in price, or of order.trailingCallbackRate basis
  // points when the offset is zero (exactly one must be set), activated at
  // order.triggerPrice when set. Published SUBMITTED, then PENDING_TRIGGER.
  // ICEBERG is rejected.
  //
  // Every order is registered in the ledger under its cloid before it is
  // sent, so a fill reported by both the answer and the user stream is
  // published once. A trailing stop has no cloid on the wire: it is
  // registered under a local one and bound to the answer's oid.
  //
  // An order enters the tracker right before it is sent and takes the
  // answer's oid as its exchange id, so it can be cancelled or replaced
  // before the venue has answered: such a request names it by its cloid. (A
  // trailing stop has none on the wire and waits for its oid.) An order the
  // venue refuses stays in the tracker as REJECTED. One the tracker cannot
  // take, because it is full of live orders or has the id, is REJECTED
  // unsent. The tracker is told each published fill quantity exactly once,
  // whichever door published it. A fill without a usable avgPx is neither
  // published nor told; the user stream's priced fills of it are.
  //
  // A failure that proves the request never left the process (a local
  // refusal, a signing failure, or a transport error reported before
  // post() returned) publishes REJECTED. A later transport error may come
  // after the venue took the order, so the order stays pending and the
  // executor polls orderStatus by cloid (see
  // HyperliquidExecutorOptions::venueQueryBackoff):
  //  - "unknownOid": REJECTED, naming the transport error;
  //  - an oid that belongs to another order: settles nothing; when the
  //    ledger holds an oid of the order's own, orderStatus is asked by that
  //    oid instead;
  //  - a replace committed meanwhile: the order ends with its REPLACED;
  //  - a rejected status: REJECTED;
  //  - otherwise the oid goes to the tracker, SUBMITTED is published, then
  //    PENDING_TRIGGER, TRIGGERED or CANCELED as the status says, or for
  //    "filled" the filled size without a fill (orderStatus has no price).
  // While unsettled, the order stays pending and an error is logged. A
  // trailing stop's lost answer cannot be queried (no cloid): an error is
  // logged, and the order stays pending with nothing to cancel it by.
  //
  // The executor and the user stream both publish status events, each
  // claiming them in the ledger under the order's turn
  // (HyperliquidOrderLedger::claimStatus, ::turn), so the bus sees at most
  // one terminal status per order, in claim order. Every order the venue had
  // starts with exactly one SUBMITTED, from whichever door spoke first; an
  // order it never had is REJECTED alone. A fill that completes an order is
  // FILLED when that claim succeeds, else PARTIALLY_FILLED at the full
  // quantity. Events about an order the ledger never held go out unclaimed.
  // A refused cancel's REJECTED claims nothing and is dropped once a
  // terminal status was claimed.
  //
  // A cancel or modify goes by the venue's oid when known, by cloid
  // otherwise. A successful cancel moves the tracker to CANCELED; the
  // CANCELED event comes from the user stream. A cancel of an id the tracker
  // does not have is REJECTED, "cancel rejected: unknown_order", unsent.
  //
  // Every call that places an order refuses a delisted coin locally (cancels,
  // setLeverage and updateIsolatedMargin still go out), and every "order"
  // action refuses a builder fee above the asset class's cap.
  void submitOrder(const Order& order);

  // Several orders in one signed action: one IP weight unit per 40 orders
  // (each still counts against the address budget). Each is published as if
  // submitted alone; symbols may be mixed. The venue prioritises ALO-only
  // batches, but the batch is sent as given. Trigger and trailing-stop orders
  // cannot be batched and are rejected; the rest still go out.
  void submitOrders(std::span<const Order> orders);

  // Several cancels in one action. Each one is reported as cancelOrder
  // reports it. Cancels of trigger orders (a fast cancel cannot reach them)
  // and cancels by cloid go in actions of their own.
  void cancelOrders(std::span<const OrderId> ids);
  void cancelOrder(OrderId id);
  // Sends HL's modify action, addressed by the venue's oid or, when the venue
  // acknowledged the order without one, by its cloid. HL's modify without
  // always_place (which this connector does not send) takes a non-trigger
  // order only, with tif Alo or a Gtc that would not execute, which the venue
  // overrides to Alo; a trigger order passed as n is refused locally with
  // REPLACE_REJECTED, cancel it and submit a new one instead.
  //
  // The venue carries out a modify by cancelling the order and placing the
  // replacement under the same cloid with a new oid, which the answer does
  // not carry. The user stream reports both in one orderUpdates message,
  // often before the answer. Afterwards orderStatus by cloid still returns
  // the old order, while openOrders and cancelByCloid reach the replacement.
  //
  // The replacement is announced to the ledger before sending
  // (HyperliquidOrderLedger::beginReplace) and takes its new oid from the
  // stream or from openOrders, which the executor polls once the answer came
  // (see HyperliquidExecutorOptions::venueQueryBackoff). On success the ledger
  // hands the cloid to the replacement (commitReplace); the old order keeps
  // its oids, so its late fills stay its own. An old order sent without a
  // cloid gives its replacement no handle: it cannot be cancelled through the
  // tracker, which is logged as an error. On a refusal the replacement is
  // given up (abortReplace) and REPLACE_REJECTED is published, unless the
  // stream already bound a new oid: the venue issues one only for a modify it
  // carried out, so the replacement stands.
  //
  // An answer lost after the request left (submitOrder says when that is; an
  // HTTP 4xx other than 408 is a refusal) says nothing of the modify, so it
  // stays in flight until the stream reports the replacement or the executor
  // finds out. Each attempt asks orderStatus of the old order and, when that
  // reads canceled, openOrders and orderStatus by cloid for the replacement:
  //  - the replacement is there: REPLACED, as if the answer had come, then
  //    what its status says when it has ended;
  //  - the old order was filled or rejected, or the venue does not know it:
  //    REPLACE_REJECTED;
  //  - the old order is open, or canceled with no replacement in sight, and
  //    stays so to the last attempt: REPLACE_REJECTED, and CANCELED for a
  //    canceled one;
  //  - no usable answer, or no account address to ask for: an error is
  //    logged, and only the stream can settle it.
  // Meanwhile a cancel of the old order goes by cloid, which names whichever
  // of the two is live, and a cancel of the replacement is REJECTED.
  //
  // n.id is a new engine order id or oldId itself, as Strategy::emitModify
  // sends it: the replacement then goes on under the id of the old order. Any
  // other id the tracker or ledger already holds, or a modify of an order whose
  // previous modify is in flight or that has ended, is refused locally with
  // REPLACE_REJECTED. n.quantity is what the new order is to work, not counting
  // what the old one has filled.
  //
  // A carried-out modify ends the old order with exactly one REPLACED
  // (listeners get onOrderReplaced(old, new)). It is claimed when the replace
  // commits and published by the door that committed it, ahead of every
  // event of the replacement (HyperliquidOrderLedger::takeReplace): by the
  // executor on the answer's thread, or by the user stream when the frame's
  // new oid commits it. That door records the replace in the tracker first
  // (a user stream without a tracker leaves it to the executor), so the
  // replacement can be cancelled from the listener that hears of it. No
  // SUBMITTED is published for the replacement; its events come from the user
  // stream. Late fills of the old order are published and raise its filled
  // quantity in the tracker, where it stays REPLACED. When the two share an
  // engine id, the tracker's record under it is the replacement's from the
  // REPLACED on, and a late fill of the old order goes out as PARTIALLY_FILLED
  // and leaves the record alone.
  //
  // A refusal is REPLACE_REJECTED with the live order and n; the client-side
  // rate limit's is REJECTED_RATE_LIMIT on the live order. An oldId the
  // tracker does not know is REPLACE_REJECTED with reason
  // kRejectUnknownOrder, n and, as the live order, a copy of n under oldId.
  // The reason is the same for an order a modify has replaced already: the
  // cloid would name the replacement.
  void replaceOrder(OrderId oldId, const Order& n);

  // Position-attached stop-loss and take-profit, the HL counterpart of
  // BitgetOrderExecutorT::placePosTpsl. Both legs go out as reduce-only
  // market trigger orders in ONE "order" action with grouping
  // "positionTpsl", so the venue ties them to the position and cancels them
  // when the position is closed by other means. positionSide is the side of
  // the open position (BUY = long); the legs trade the opposite side. Pass a
  // zero trigger to skip that leg. qty must be positive; the legs are sent
  // as fixed-size reduce-only triggers, never the whole-position size "0"
  // form. slLocalId / tpLocalId are the engine order ids the legs are
  // tracked and published under; cancelOrder works on them. Refused on a
  // spot pair.
  void placePosTpsl(SymbolId symbol, Side positionSide, Price slTrigger, Price tpTrigger,
                    Quantity qty, OrderId slLocalId, OrderId tpLocalId);

  // Sends HL's updateLeverage action for the symbol's asset, signed like
  // every other L1 action. The answer is logged and handed to onResult (on
  // the transport's thread, or inline when the request is refused before it
  // is sent) so a caller knows whether the leverage is in effect. Refused on
  // a spot pair, and with isCross on a perp whose meta entry rules out cross
  // margin (marginMode "noCross" or "strictIsolated", or onlyIsolated).
  void setLeverage(SymbolId symbol, int leverage, bool isCross, LeverageCallback onResult = {});

  // Adds (amount > 0) or removes (amount < 0) USDC margin on the symbol's
  // isolated position. The amount must be a non-zero whole number of 1e-6
  // USDC. Refused on a spot pair; removal is refused on a "strictIsolated"
  // coin. The venue refuses removal down to the initial margin; that refusal
  // reaches onResult.
  void updateIsolatedMargin(SymbolId symbol, Volume amount, ResultCallback onResult = {});

  // The venue's dead man's switch: at `at` (wall clock) it cancels every open
  // order of the account; nullopt removes it. A time less than 5 s ahead is
  // refused locally. Calling again with a later time moves the deadline. The
  // venue allows 10 triggers a day and refuses a time until the account has
  // traded $1,000,000; that refusal reaches onResult.
  void scheduleCancel(std::optional<UnixNanos> at, ResultCallback onResult = {});

  using TwapCallback = std::function<void(hl::Result<uint64_t> twapId)>;
  // Starts a TWAP order; the callback gets the venue's TWAP id or why there
  // is none. A size that is not positive at the coin's szDecimals, minutes
  // outside 5..1440, or reduce-only on a spot pair is refused locally. The
  // venue's $100 minimum value is left to the venue.
  void submitTwap(const HyperliquidTwapRequest& request, TwapCallback onResult);
  void cancelTwap(SymbolId symbol, uint64_t twapId, ResultCallback onResult = {});

  // The ledger orders are registered in, to hand to the user stream.
  std::shared_ptr<HyperliquidOrderLedger> ledger() const { return _ledger; }

  // The bus every OrderEvent of this executor goes to. Without one, inline
  // fills and venue rejections reach no listener. Same hook
  // BybitOrderExecutorT has.
  //
  // A publish on a full bus waits for every required consumer. A consumer
  // that calls into (or destroys) this executor from its callback while the
  // bus is full can therefore block for good, waiting for room only it can
  // make. Either avoid that when the bus can fill, or size the bus for the
  // largest burst the executor and the user stream can publish.
  void setOrderBus(OrderExecutionBus* bus) { _orderBus = bus; }

  // True once the asset map of every enabled class is loaded. Classes load
  // and fail independently. Until a class loads, every call naming one of its
  // symbols is refused with the class and its last failure, and starts a new
  // fetch (at most once every 2 s, not waited for). A class is loaded once
  // its answers decode and list at least one asset.
  bool assetsLoaded() const;
  // Whether that class's map is loaded; false for a class not enabled.
  bool assetsLoaded(HyperliquidAssetClass assetClass) const;
  // Why that class's map is not loaded ("spotMeta: Transport error: ..."),
  // "not enabled" for a class the options leave out, empty once loaded.
  std::string assetLoadError(HyperliquidAssetClass assetClass) const;

 private:
  // What the constructors that build their own clients were given.
  struct LegacySetup
  {
    std::shared_ptr<ITransport> transport;
    std::string restUrl;
    std::string privateKeyHex;
    std::string accountAddress;
    std::optional<std::string> vaultAddress;
    bool mainnet{true};
    std::optional<RateLimitConfig> rateLimit;
    std::optional<OrderTimeoutConfig> timeout;
  };

  HyperliquidOrderExecutorT(LegacySetup setup, SymbolRegistry* registry, OrderTracker* orderTracker,
                            std::shared_ptr<ILogger> logger);

  // One order of an "order" action: the engine order it stands for, its HL
  // order wire and the cloid it was registered under.
  struct OrderLeg
  {
    HyperliquidLedgerOrder order;
    hl::action::OrderWire wire;
    std::string cloid;
  };

  // The order an engine id names and what the venue can be told of it by.
  struct NamedOrder
  {
    HyperliquidLedgerOrder order;
    std::optional<uint64_t> oid;
    std::string cloid;  // empty when the venue knows the order by none
    bool replaced{false};
  };

  // A cancel resolved against the tracker and the asset map.
  struct CancelTarget
  {
    HyperliquidLedgerOrder order;
    int asset{-1};
    std::optional<uint64_t> oid;
    std::string cloid;
    bool trigger{false};
    bool modifying{false};  // a modify of the order was in flight
    TimeoutOrderTracker::Wait wait{};
  };

  // A modify on its way to the venue.
  struct ModifyRequest
  {
    HyperliquidLedgerOrder order;  // the one it replaces
    HyperliquidLedgerOrder replacement;
    std::string cloid;            // empty for an order the ledger does not know
    std::optional<uint64_t> oid;  // of the replaced order
    std::string dex;
  };

  // What the venue tells of a modify whose answer was lost.
  struct ModifyTrace
  {
    hl::OrderStatusResponse old;
    // Another order under the cloid: resting, or as orderStatus names it.
    std::optional<hl::OpenOrder> resting;
    std::optional<hl::OrderWithStatus> named;
  };

  // The symbol's registry entry, its asset class, asset index and size
  // decimals (-1 when the venue's metadata carried none), or why the symbol
  // cannot be sent.
  struct AssetRef
  {
    SymbolInfo info;
    HyperliquidAssetClass assetClass{HyperliquidAssetClass::Perp};
    int asset{-1};
    int szDecimals{-1};
    bool delisted{false};
    std::string isolatedOnly;
    bool strictIsolated{false};
    std::string error;
  };

  // One asset as a class's map holds it. delisted and isolatedOnly come from
  // a perp's meta entry: isolatedOnly names the entry's member that rules out
  // cross margin, empty when the coin takes it; strictIsolated is marginMode
  // "strictIsolated", under which margin cannot be removed.
  struct VenueAsset
  {
    int asset{-1};
    int szDecimals{-1};
    bool delisted{false};
    std::string isolatedOnly;
    bool strictIsolated{false};
  };

  // The map of one asset class and the state of its fetch.
  struct AssetClassState
  {
    // Every spelling the class accepts (see HyperliquidAssetClass).
    std::unordered_map<std::string, VenueAsset> assets;
    // Spot BASE/QUOTE spellings that name more than one pair.
    std::unordered_map<std::string, std::string> ambiguous;
    bool loaded{false};
    bool attempted{false};
    std::chrono::steady_clock::time_point lastAttempt{};
    std::string lastError{"not fetched yet"};
  };

  static constexpr size_t kAssetClassCount = 3;

  // Shared tail of every constructor. Unset policy settings take the
  // policy's defaults when defaultPolicies is set, and leave the policy
  // uninitialised otherwise.
  void setUp(HyperliquidExecutorOptions options, bool defaultPolicies);

  // Constructor-time fetch of every enabled class: waits up to 15 s in all.
  void loadAssetIds();
  // Lazy retry while the class's map is still empty, throttled to one
  // attempt per kAssetRetryInterval. Never waits for the answer; true when
  // the map is loaded on return.
  bool ensureAssetClass(HyperliquidAssetClass assetClass);
  // Sends the requests of the given classes, waiting up to `wait` for all
  // their answers, or not at all without one.
  void fetchAssetClasses(const std::vector<HyperliquidAssetClass>& classes,
                         std::optional<std::chrono::milliseconds> wait);
  // Installs a class's map, or records why it could not be read.
  void setClassLoaded(HyperliquidAssetClass assetClass, AssetClassState loaded);
  void setClassFailed(HyperliquidAssetClass assetClass, const std::string& error);
  AssetRef resolveAsset(SymbolId symbol);
  // Why no order may go out on the asset (see submitOrder), empty when it may.
  // carriesBuilder: the order goes in an "order" action, which carries
  // options.builder.
  std::string orderRefusal(const AssetRef& ref, bool carriesBuilder) const;

  // Runs caller code (a result callback). False when the executor was
  // destroyed while it ran, by that code or by another thread: the handler
  // must then return without touching a member.
  template <typename F, typename... Args>
  [[nodiscard]] bool callUser(const F& f, Args&&... args);

  hl::SendOptions sendOptions() const;
  // Posts a signed body; onAnswer gets the raw answer or the transport's
  // error, unless the executor is being destroyed by then.
  void post(std::string body, std::function<void(hl::Result<std::string>)> onAnswer);
  // post() for an order or modify request. `sent` is false when the transport
  // reported its error before its post() returned, on the calling thread: the
  // request never left the process (see submitOrder).
  void postOrder(std::string body,
                 std::function<void(hl::Result<std::string>, bool sent)> onAnswer);

  // Why the two clients do not belong together (see the constructor taking
  // clients), empty when they do.
  std::string clientMismatch() const;
  // The user the venue queries are for: vaultAddress, else accountAddress;
  // empty with neither.
  std::string queryUser() const;
  // Sends `request` after each wait of options.venueQueryBackoff, on a thread
  // of its own, until `settle` returns true for an answer; then `giveUp`
  // with the last failure. Both run under the lifeline and are skipped once
  // the executor is being destroyed.
  template <typename R>
  void pollVenue(R request, std::function<bool(const hl::Result<typename R::Response>&)> settle,
                 std::function<void(const std::string& lastFailure)> giveUp);
  // pollVenue with `ask` making the requests of one attempt. It runs outside
  // the lifeline and must not touch the executor.
  template <typename T>
  void pollVenueWith(std::function<hl::Result<T>(hl::InfoClient&)> ask,
                     std::function<bool(const hl::Result<T>&)> settle,
                     std::function<void(const std::string& lastFailure)> giveUp);
  // The answer to an order request was lost after it was sent: the legs stay
  // pending and the venue is asked about them.
  void onLostOrderAnswer(const std::vector<OrderLeg>& legs, const std::string& error);
  // Settles a pending order from the venue's orderStatus answer; false when
  // the answer settles nothing.
  bool settleLostOrder(const OrderLeg& leg, const std::string& error,
                       const hl::OrderStatusResponse& answer);
  // Asks orderStatus by the order's own oid, after the answer by its cloid
  // named another order.
  void askLostOrderByOid(const OrderLeg& leg, uint64_t oid);
  bool settleLostOrderByOid(const OrderLeg& leg, uint64_t oid,
                            const hl::OrderStatusResponse& answer);
  // The venue calls an order replaced by a modify canceled as well: until the
  // modify is settled, that status does not end the order.
  bool mayBeReplaced(OrderId key, const std::string& status) const;
  // Applies the venue's status of an oid that is the order's own.
  void applyLostOrderStatus(const HyperliquidLedgerOrder& order, const std::string& cloid,
                            const hl::OrderWithStatus& found);
  // Whether a late answer about the order must not touch what its id names by
  // now: it ended REJECTED and the id was sent again under another cloid. By
  // the oid for an order the venue knows by no cloid. The caller holds the
  // order's turn.
  bool idReused(OrderId key, const std::string& cloid,
                std::optional<uint64_t> oid = std::nullopt) const;
  // Which order an oid the venue shows under a modify's cloid belongs to, by its
  // ledger key: the replaced one, its replacement, or an earlier one. An order whose own oid is
  // not known is told by its price and size; nullopt when both orders match.
  std::optional<OrderId> ownerOf(const ModifyRequest& modify, uint64_t oid,
                                 const hl::Decimal& limitPx, const hl::Decimal& origSz) const;
  // Gives a modify up and publishes REPLACE_REJECTED; true when the old order
  // is live again. False when the user stream already bound the replacement's
  // oid, which the venue issues only for a modify it carried out: then the
  // modify is finished instead.
  bool rejectModify(const ModifyRequest& modify, const std::string& reason);
  // Moves the tracker and the ledger to the replacement of a modify the venue
  // carried out, and publishes REPLACED unless the user stream did.
  void finishModify(const ModifyRequest& modify);
  // Nothing more is asked about the modify: the user stream or the order's own
  // end settles it.
  void leaveModifyOpen(const ModifyRequest& modify);
  void publishFailedReplace(OrderId key);
  // Completes the order in the ledger; a modify left open has failed then.
  void complete(OrderId key);
  // The answer to a modify was lost after it was sent: the replace stays
  // pending and the venue is asked about both orders.
  void onLostModifyAnswer(const ModifyRequest& modify, const std::string& error);
  // Settles it from what the venue told; false, with the old order's status in
  // `unsettled` when it has one, when that does not tell yet.
  bool settleLostModify(const ModifyRequest& modify, const std::string& error,
                        const ModifyTrace& trace, std::optional<hl::OrderWithStatus>& unsettled);
  // Reads the replacement's oid from openOrders when no one has bound it.
  void learnReplacementOid(const ModifyRequest& modify);
  // Signs and posts an action whose answer is DefaultResponse, and reports
  // it to onResult.
  template <typename A>
  void sendForResult(const A& action, const std::string& logLine, ResultCallback onResult);

  // Registers each leg (registerOrder) and returns those that were taken.
  std::vector<OrderLeg> registerLegs(std::vector<OrderLeg> legs);
  // Puts an order about to be sent into the ledger and the tracker, so a cancel
  // or a modify finds it before the answer; rejects it and returns false when
  // either refuses. Sets the order's key. venueCloid is the cloid the venue knows
  // it by, empty when the wire carries none.
  bool registerOrder(HyperliquidLedgerOrder& order, const std::string& cloid,
                     std::string_view venueCloid);
  // The answer to the order's own request names its oid.
  void learnOwnOid(const HyperliquidLedgerOrder& order, uint64_t oid);
  // nullopt for an id the tracker does not know.
  std::optional<NamedOrder> named(OrderId id) const;
  // The order an answer about `order` is reported on: the one that has replaced
  // it since, when that one kept its engine id.
  HyperliquidLedgerOrder namedNow(const HyperliquidLedgerOrder& order) const;
  void sendOrderAction(std::vector<OrderLeg> legs, hl::action::Grouping grouping);
  void onOrderAnswer(const std::vector<OrderLeg>& legs, const hl::Result<std::string>& raw);
  void onOrderStatus(const OrderLeg& leg, const hl::Json& status);
  void sendTrailingStop(const Order& submitted);
  void sendPlacePosTpsl(SymbolId symbol, Side positionSide, Price slTrigger, Price tpTrigger,
                        Quantity qty, OrderId slLocalId, OrderId tpLocalId);
  void sendSetLeverage(SymbolId symbol, int leverage, bool isCross, LeverageCallback onResult);
  void sendUpdateIsolatedMargin(SymbolId symbol, Volume amount, ResultCallback onResult);
  void sendScheduleCancel(std::optional<UnixNanos> at, ResultCallback onResult);
  void sendTwap(const HyperliquidTwapRequest& request, TwapCallback onResult);
  void sendCancelTwap(SymbolId symbol, uint64_t twapId, ResultCallback onResult);

  // What the rate-limit gate runs once the venue budget allows the request:
  // inline on the caller when a token was there, on the policy's sender
  // thread when the WAIT policy had to wait for one. A deferred send runs
  // after its entry point returned, so it re-reads the tracker instead of
  // borrowing state from the caller's frame.
  void sendSubmitOrder(const Order& order);
  void sendSubmitOrders(const std::vector<Order>& orders);
  void sendCancels(const std::vector<OrderId>& localIds);
  void sendCancelGroup(std::vector<CancelTarget> targets, bool byOid, bool fast);
  void sendReplaceOrder(OrderId oldLocalId, const Order& n);

  // Whether a status event about the order may go out: claimed in the
  // ledger, or about an order the ledger does not know (see submitOrder).
  bool mayPublish(OrderId key, OrderEventStatus status);
  // The order's publishing turn in the ledger (HyperliquidOrderLedger::turn);
  // a wait that ran out is logged.
  HyperliquidOrderLedger::Turn takeTurn(OrderId key);
  // REJECTED for an order the ledger does not hold: a refusal before it was
  // registered. Claims nothing.
  void publishRejection(const Order& order, const std::string& reason);
  // REJECTED for an order registered in the ledger, claimed there.
  void publishRegisteredRejection(const HyperliquidLedgerOrder& order, const std::string& reason);
  // Ends a registered order the venue refused, or that never reached it.
  void endRejected(const HyperliquidLedgerOrder& order, const std::string& cloid,
                   const std::string& reason);
  // REJECTED_RATE_LIMIT. `live`: the refused request was a cancel or modify
  // of a live order (claimed when the ledger holds it), not a new order.
  void publishRateLimited(const HyperliquidLedgerOrder& order, bool live);
  // A cancel the venue refused, or that never reached it: REJECTED on the
  // order the cancel targeted, as the simulator reports a cancel it cannot
  // carry out. The tracker is left alone, because the order is still live.
  // Not claimed (see submitOrder), and not published once the order has a
  // terminal status claimed.
  void publishCancelRejected(const HyperliquidLedgerOrder& order, const std::string& reason);
  // A modify the venue refused, or that never reached it: REPLACE_REJECTED
  // with the order it named and the replacement that was refused. Published
  // after the order's end as well: the replace needs an outcome of its own.
  void publishReplaceRejected(const HyperliquidLedgerOrder& order, const Order& newOrder,
                              const std::string& reason);
  // The old order's REPLACED. publishReplaced publishes it unclaimed (an old
  // order the ledger never held); publishDueReplaced publishes it when the
  // ledger hands it over (takeReplace). The caller holds the old order's
  // turn, and the replacement's when it can.
  void publishReplaced(const Order& order, const Order& newOrder);
  void publishDueReplaced(const HyperliquidLedgerOrder& old);
  // A status event without a fill, claimed (mayPublish).
  void publishStatus(const HyperliquidLedgerOrder& order, OrderEventStatus status,
                     const std::string& reason = {});
  void publishFill(const HyperliquidLedgerOrder& order, Quantity fillQty, Price fillPrice,
                   Quantity cumulative, bool complete);
  void publishUnpricedFill(const HyperliquidLedgerOrder& order, Quantity filled);

  SymbolRegistry* _registry;
  OrderTracker* _orderTracker;
  std::shared_ptr<ILogger> _logger;
  OrderExecutionBus* _orderBus = nullptr;

  std::shared_ptr<hl::ExchangeClient> _exchange;
  std::shared_ptr<hl::InfoClient> _info;
  std::shared_ptr<HyperliquidOrderLedger> _ledger;
  HyperliquidExecutorOptions _options;
  // Lets a response that arrives after destruction began find the executor
  // gone instead of touching freed members: the clients, and so their
  // transport, may be shared with code that outlives the executor.
  std::shared_ptr<Lifeline> _lifeline;
  // Set once at construction (clientMismatch); every call is refused with it.
  std::string _setupError;

  mutable std::mutex _assetMutex;
  // Indexed by HyperliquidAssetClass.
  std::array<AssetClassState, kAssetClassCount> _assetClasses;

  Policies _policies;
};

using HyperliquidOrderExecutor = HyperliquidOrderExecutorT<NoPolicies>;
using HyperliquidOrderExecutorWithRateLimit = HyperliquidOrderExecutorT<WithRateLimit>;
using HyperliquidOrderExecutorWithTimeout = HyperliquidOrderExecutorT<WithTimeout>;
using HyperliquidOrderExecutorFull = HyperliquidOrderExecutorT<FullPolicies>;

extern template class HyperliquidOrderExecutorT<NoPolicies>;
extern template class HyperliquidOrderExecutorT<WithRateLimit>;
extern template class HyperliquidOrderExecutorT<WithTimeout>;
extern template class HyperliquidOrderExecutorT<FullPolicies>;

}  // namespace lrvx
