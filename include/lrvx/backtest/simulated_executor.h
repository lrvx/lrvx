/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/backtest/abstract_clock.h"
#include "lrvx/backtest/backtest_config.h"
#include "lrvx/backtest/bracket_order.h"
#include "lrvx/backtest/latency_distribution.h"
#include "lrvx/backtest/latency_model.h"
#include "lrvx/backtest/order_queue_tracker.h"
#include "lrvx/backtest/rate_limit_policy.h"
#include "lrvx/backtest/venue_availability.h"
#include "lrvx/book/book_update.h"
#include "lrvx/clearing/fee_schedule.h"
#include "lrvx/engine/symbol_registry.h"
#include "lrvx/execution/abstract_executor.h"
#include "lrvx/execution/composite_order_logic.h"
#include "lrvx/execution/events/order_event.h"
#include "lrvx/util/base/move_only_function.h"
#include "lrvx/util/memory/id_map.h"
#include "lrvx/util/performance/force_inline.h"

#include <algorithm>
#include <array>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <random>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

namespace lrvx
{

struct Fill
{
  OrderId orderId{};
  SymbolId symbol{};
  Side side{};
  Price price{};
  Quantity quantity{};
  UnixNanos timestampNs{};
  // Whether this fill provided liquidity. The executor already knows -- it
  // decides maker vs taker to pick the fill price, and reports it on
  // OrderEvent -- but Fill used to drop it, which left every consumer of the
  // fill stream unable to select a tier from a FeeSchedule and forced flat
  // fee rates on results built from fills.
  bool isMaker{false};
};

struct TrailingState
{
  Price activationPrice{};  // price when trailing stop was activated
  Price currentTrigger{};   // current trigger price (moves with price)
  bool isStarted{false};    // false until there is a price to trail
};

class BacktestRunner;
class StrategyLink;

class SimulatedExecutor : public IOrderExecutor
{
 public:
  static constexpr size_t kMaxSymbols = 256;
  static constexpr size_t kDefaultOrderCapacity = 64;
  static constexpr size_t kDefaultFillCapacity = 4096;

  using OrderEventCallback = std::function<void(const OrderEvent&)>;

  explicit SimulatedExecutor(IClock& clock);

  void setOrderEventCallback(OrderEventCallback cb);
  const OrderEventCallback& orderEventCallback() const noexcept { return _callback; }

  // The BacktestRunner that set the callback and the symbol registry last
  // (BacktestRunner::setSimulatedExecutor). A runner that lets go of the
  // executor takes them back only while they are its own.
  void setRunner(const BacktestRunner* runner) noexcept { _runner = runner; }
  const BacktestRunner* runner() const noexcept { return _runner; }

  // Where the executor reads each symbol's tick. An order whose limit price,
  // trigger price or trailing distance is off a known tick is rejected at
  // submit (OrderEventStatus::REJECTED) and on replace (REPLACE_REJECTED),
  // with the reason from execution/order_price_rule.h. Fills moved by a
  // slippage model and percentage trailing triggers are snapped onto the tick
  // against the order's owner. Without a registry nothing is checked. The
  // registry must outlive the executor or be detached with nullptr.
  //
  // The tick and lot are cached per symbol and follow the registry: a value
  // a connector applies later (SymbolRegistry::applyVenueTick /
  // applyVenueLot) is read on the next order, at the cost of one atomic load
  // per check while nothing changes.
  void setSymbolRegistry(const SymbolRegistry* registry);
  const SymbolRegistry* symbolRegistry() const noexcept { return _registry; }
  // For a registry that is a copy of the entries another registry held (the
  // one BacktestRunner builds from Strategy::symbolInfos()): the venue tick
  // log of the registry the copy was taken from. A tick or lot that log holds
  // is used in place of the copied entry's, so values applied to the source
  // after the copy was taken are still followed. Call after
  // setSymbolRegistry, which resets it to the registry's own log.
  void setVenueTickLog(std::shared_ptr<const VenueTickLog> log);
  // The tick orders on `symbol` are checked against, as a raw price; 0 when
  // none is known.
  int64_t orderTickRaw(SymbolId symbol) const;
  // The lot order quantities on `symbol` are checked against, as a raw
  // quantity; 0 when the symbol declares none. An order whose quantity (or
  // iceberg visible quantity) is off a declared lot is rejected at submit
  // and on replace like an off-tick price, with reason quantity_off_lot.
  int64_t orderLotRaw(SymbolId symbol) const;

  // Apply slippage and queue-simulation settings from a BacktestConfig. May be
  // called after construction; existing orders keep their prior behavior.
  void applyConfig(const BacktestConfig& config);

  // Convenience setters for bindings without a full BacktestConfig.
  void setDefaultSlippage(const SlippageProfile& profile);
  void setSymbolSlippage(SymbolId symbol, const SlippageProfile& profile);
  void setQueueModel(QueueModel model, size_t depth);
  // For QueueModel::PRO_RATA_WITH_FIFO: the first N orders at a
  // level consume the trade FIFO; the remainder is split pro-rata
  // across the rest. Ignored in other queue models.
  void setQueueFifoTopN(size_t topN);
  // TOP_PRO_LMM: fraction of each incoming trade reserved for the
  // queue-front order. Default 0.40. Ignored in other queue models.
  void setTopPriorityShare(double share);
  // TOP_PRO_LMM: identify these orders as Lead Market Makers. LMM
  // orders get an implicit bonus multiplier during the pro-rata
  // remainder distribution.
  void setLmmOrders(const std::vector<OrderId>& ids);
  void setLmmBonusMultiplier(double multiplier);
  // TOP_PRO_LMM / PRO_RATA_WITH_PRIORITY: per-order priority weight.
  // Defaults to 1.0. Effective allocation weight in pro-rata
  // distribution = remaining × priorityMultiplier.
  void setOrderPriorityMultiplier(OrderId id, double multiplier);
  void setQueuePositionMinChangeFraction(double fraction);
  // A request with latency is carried out by the first market event at or
  // after the time it is due. When that is a book update from after that time,
  // the request goes first and meets the book that stood until then. A book
  // stands until the next one, a bar or an outage that takes the venue down.
  // When none stands, the request meets the new one.
  void setSubmitAckLatency(int64_t latencyNs, int64_t jitterNs);
  void setCancelAckLatency(int64_t latencyNs, int64_t jitterNs);
  void setReplaceAckLatency(int64_t latencyNs, int64_t jitterNs);

  // Distribution-based variants. The scalar setters above delegate
  // to these: zero jitter → Constant, non-zero → Uniform with the
  // legacy [base-jitter, base+jitter] window.
  void setSubmitAckLatencyDistribution(const LatencyDistribution& dist);
  void setCancelAckLatencyDistribution(const LatencyDistribution& dist);
  void setReplaceAckLatencyDistribution(const LatencyDistribution& dist);

  // Returns false if `name` is not a known profile, so callers can
  // surface a typo instead of silently running default latencies.
  bool applyLatencyProfile(const char* name);

  // Wire latency model (BacktestConfig::latency). Its orderDelay() is drawn
  // once per request to the venue: a submit, a cancel, a replace, or a
  // cancel-all as a whole. An order is held out of matching until the delay
  // has elapsed on the simulated clock, and its fill is stamped at the time
  // it matched; a cancel or a replace takes effect that much later. Adds to
  // the venue's ack latency of the request rather than replacing it. Passing
  // nullptr removes the model.
  void setLatencyModel(std::shared_ptr<LatencyModel> model) noexcept
  {
    _latency = std::move(model);
  }
  const std::shared_ptr<LatencyModel>& latencyModel() const noexcept { return _latency; }

  // Self-trade prevention. When set, submitOrder consults pending
  // resting orders and applies the configured mode if the incoming
  // order would cross one of the same account's resting orders.
  // Multi-account workflows: STP keys on (Order::accountId, optional
  // STP group). Two orders share an STP scope when either their
  // accountIds match, or their accounts belong to the same explicit
  // STP group (configure via setSTPGroupMembership).
  void setSTPMode(STPMode mode) noexcept { _stpMode = mode; }
  STPMode stpMode() const noexcept { return _stpMode; }

  // Opt an account into an STP group. Group id 0 removes any prior
  // mapping. Two orders belong to the same STP scope when either
  // their accountIds match (and are equal), or both accounts map to
  // the same non-zero group.
  void setSTPGroupMembership(uint64_t accountId, uint64_t groupId);
  uint64_t stpGroupFor(uint64_t accountId) const;
  // True when the simulator should treat two orders as candidates for
  // STP (same direct account, or both in the same non-zero group).
  bool sameStpScope(uint64_t a, uint64_t b) const;

  // FOK fill semantics. Real venues split:
  //   AnyPrice    — fill if cumulative liquidity along the book (at
  //                 prices crossing the order's limit) >= order qty.
  //                 Walks through multiple price levels.
  //   SinglePrice — fill if the level at the order's limit price
  //                 holds >= order qty in one trade. Reject otherwise.
  // Default is AnyPrice (matches crypto venues). CME / Eurex / most
  // US equities use SinglePrice. The simulator currently consults
  // top-of-book qty only; deeper book walks are a follow-up.
  enum class FokMode : uint8_t
  {
    AnyPrice = 0,
    SinglePrice = 1,
  };
  void setFokMode(FokMode mode) noexcept { _fokMode = mode; }
  FokMode fokMode() const noexcept { return _fokMode; }
  // String form for the Python module. Accepts "any_price" or
  // "single_price" (case-insensitive). Unknown values are ignored.
  void setFokModeByName(const std::string& name);

  // Attach a venue-availability model. Submit / cancel / replace issued
  // while the venue does not take them are held and go out in the order they
  // were made: at the first market event after the outage, once its prices
  // are in place, or ahead of the next request. Market-data callbacks
  // (onTrade / onBookUpdate / onBar) are silently dropped during an outage so
  // the strategy sees a feed gap. An outage that takes the venue down applies
  // its OnOutage policy to the resting orders, whether or not an event fell
  // inside it. Passing nullptr disables outages. The executor reads the model
  // for as long as it runs: a plain pointer has to outlive it.
  void setVenueAvailability(std::shared_ptr<VenueAvailability> availability);
  void setVenueAvailability(VenueAvailability* availability);
  VenueAvailability* venueAvailability() noexcept { return _venue.get(); }

  // Attach the venue's fee ladder. The executor does not charge fees itself
  // -- it is the fill stream's owner, so this is where a result built from
  // that stream finds the schedule that prices it. BacktestRunner::result
  // hands it to BacktestResult, which then bills each fill at the tier the
  // account's 30-day notional resolves to instead of the flat
  // BacktestConfig::feeRate. Passing nullptr reverts to the flat rate.
  void setFeeSchedule(FeeSchedule* fees) noexcept { _fees = fees; }
  const FeeSchedule* feeSchedule() const noexcept { return _fees; }

  // Attach a rate-limit policy. Submit / cancel / replace consult the
  // policy first; an overflow emits OrderEventStatus::REJECTED_RATE_LIMIT
  // and the action is not committed to the simulator. Passing an
  // empty policy disables enforcement.
  void setRateLimitPolicy(const RateLimitPolicy& policy);
  void clearRateLimitPolicy();
  bool hasRateLimitPolicy() const noexcept { return _hasRateLimit; }
  RateLimitPolicy& rateLimitPolicy() { return _rateLimit; }
  const RateLimitPolicy& rateLimitPolicy() const { return _rateLimit; }

  void start() override {}
  void stop() override {}

  void submitOrder(const Order& order) override;
  void cancelOrder(OrderId orderId) override;
  // With no delay every order of the symbol is CANCELED before this returns.
  // With a cancel ack latency or a latency model it is the same request as
  // cancelOrder() on each of them: held orders cancel at once, the rest go
  // PENDING_CANCEL and stay live until their own sampled ack. The delay of the
  // model is drawn once and is the same for all of them. Like today, cancel-all
  // spends no rate-limit token per order.
  void cancelAllOrders(SymbolId symbol) override;
  void replaceOrder(OrderId oldOrderId, const Order& newOrder) override;

  // OCO: one-cancels-other
  void submitOCO(const OCOParams& params) override;

  // Native bracket primitive: a single call that submits the entry
  // leg and arms a take-profit + stop pair on entry fill. The
  // simulator manages the state machine: what one child trades comes
  // off the other (REPLACED with what is left), and the child that
  // closes the position cancels the other; cancelling the bracket
  // cancels every still-live leg, and does nothing once it has ended or
  // is being cancelled.
  // The cancel is a request to the venue: until it arrives the exits
  // go on coming off each other, but nothing is armed or grown any more.
  // The leg ids follow from the bracket id: entry_id = bracketId * 3 + 0,
  // tp_id = bracketId * 3 + 1, stop_id = bracketId * 3 + 2. All three are
  // taken from the submit on, and a bracket one of whose ids belongs to a
  // live order is refused as a whole (duplicate_order_id).
  void submitBracket(const BracketOrder& bracket);
  void cancelBracket(uint64_t bracketId);
  BracketStatus bracketStatus(uint64_t bracketId) const;

  ExchangeCapabilities capabilities() const override { return ExchangeCapabilities::simulated(); }

  void onBookUpdate(SymbolId symbol, const std::pmr::vector<BookLevel>& bids,
                    const std::pmr::vector<BookLevel>& asks);
  // Touch-only frame (BookUpdateType::TOP_OF_BOOK): the venue's complete
  // word on the touch and nothing deeper, read with the same contract as
  // CompositeBookMatrix, so an empty side means an empty side. Levels more
  // aggressive than the touch are gone, deeper ones stay as the last depth
  // frame reported them; then the same matching pass as onBookUpdate.
  void onTopOfBook(SymbolId symbol, const std::pmr::vector<BookLevel>& bids,
                   const std::pmr::vector<BookLevel>& asks);
  void onTrade(SymbolId symbol, Price price, bool isBuy);
  void onTrade(SymbolId symbol, Price price, Quantity qty, bool isBuy);
  // Close-only: sets bid=ask=last=close and matches at close. Intrabar SL/TP
  // that would have triggered against the wick are missed. Prefer the
  // high/low/close overload for realistic stop/target fills.
  void onBar(SymbolId symbol, Price close);

  // Walks the bar low -> high -> close so resting stops and take-profits match
  // against the intrabar extremes, not just the close. low-then-high is the
  // pessimistic order for a long (its protective stop is tested before its
  // target). Bars must be in non-decreasing time order.
  void onBar(SymbolId symbol, Price high, Price low, Price close);

  // Open-aware form. The open is the first price of the bar, so it is also the
  // first price an order held back from the previous bar's callback is allowed
  // to trade at: this overload moves the market to the open, releases the held
  // orders of `symbol` there, and only then walks low -> high -> close.
  // Bar-driven runs should prefer it -- the high/low/close form carries no
  // open, so it leaves held orders waiting for the next call that does.
  //
  // The clock stands at the end of the bar, `openedAt` is its beginning. An
  // order that was sent after the bar opened, from the callback of a bar of
  // another symbol or of a shorter one, does not trade at a price that may be
  // older than itself: it goes out at the close, or waits for the next bar
  // when this one ended before it was sent. A bar that opened before the end
  // of one already walked (five-minute bars next to one-minute bars) adds only
  // its close. Without `openedAt` the held orders go out at the open once the
  // clock has moved past the time they were sent, or once a bar of the symbol
  // has been walked since; with a clock that was never moved they always do.
  // Drive the clock when feeding several symbols.
  void onBar(SymbolId symbol, Price open, Price high, Price low, Price close,
             std::optional<UnixNanos> openedAt = std::nullopt);

  // Bar-callback window. A bar reaches the strategy only after the simulator
  // has walked it, so open, high, low and close are all in the market state by
  // the time the callback runs. Matching an order submitted from there is
  // look-ahead: it prints at a price that exists only because the bar has
  // already happened. While the window is open every arriving order is held
  // instead of submitted, and the next bar's open releases it. An order in the
  // book that is replaced from there is replaced at once, but it meets no price
  // before the same bar lets the held orders out, and then it does what a new
  // order does. The depth is counted so a re-entrant callback cannot close a
  // window it did not open.
  void beginBarCallbackWindow() noexcept { ++_barCallbackDepth; }
  void endBarCallbackWindow() noexcept
  {
    if (_barCallbackDepth > 0)
    {
      --_barCallbackDepth;
    }
  }
  bool barCallbackWindowOpen() const noexcept { return _barCallbackDepth > 0; }

  // RAII pairing for the window. Hold one for the span of the callback rather
  // than calling begin/end by hand: an early return or a callback that throws
  // would otherwise leave the counter up, and a window that never closes holds
  // every order submitted after it for the rest of the run -- silently, since
  // a held order reports nothing. The raw calls stay public for drivers that
  // cannot wrap the callback in a scope.
  class BarCallbackScope
  {
   public:
    explicit BarCallbackScope(SimulatedExecutor& exec) noexcept : _exec(exec)
    {
      _exec.beginBarCallbackWindow();
    }
    ~BarCallbackScope() { _exec.endBarCallbackWindow(); }

    BarCallbackScope(const BarCallbackScope&) = delete;
    BarCallbackScope& operator=(const BarCallbackScope&) = delete;
    BarCallbackScope(BarCallbackScope&&) = delete;
    BarCallbackScope& operator=(BarCallbackScope&&) = delete;

   private:
    SimulatedExecutor& _exec;
  };
  // Next-event window, the tick-matched counterpart of the bar-callback
  // window. A driver that shows the strategy a bar built from trades and then
  // keeps feeding the executor those trades (BacktestRunner::runTapeBarsOnTicks)
  // opens it around the bar callback. An order submitted while it is open goes
  // through the full submit path at the current clock -- SUBMITTED, rate
  // limits, reduce-only, the sampled wire and ack latency -- but is never
  // matched inside the call: it waits in the pending-submission queue for the
  // first market event (onTrade / onBookUpdate / onTopOfBook) at or after
  // now + latency. With zero latency that is the very next event, and the
  // order is matched against the state that event leaves, so the market state
  // the bar was built from can never fill it. With latency it meets the market
  // as any delayed order does (setSubmitAckLatency). A replace of an order in
  // the book waits for the same event; one of an order that waits on its trigger
  // is applied at once. Counted like the bar-callback window.
  void beginNextEventWindow() noexcept { ++_nextEventDepth; }
  void endNextEventWindow() noexcept
  {
    if (_nextEventDepth > 0)
    {
      --_nextEventDepth;
    }
  }
  bool nextEventWindowOpen() const noexcept { return _nextEventDepth > 0; }

  class NextEventScope
  {
   public:
    explicit NextEventScope(SimulatedExecutor& exec) noexcept : _exec(exec)
    {
      _exec.beginNextEventWindow();
    }
    ~NextEventScope() { _exec.endNextEventWindow(); }

    NextEventScope(const NextEventScope&) = delete;
    NextEventScope& operator=(const NextEventScope&) = delete;
    NextEventScope(NextEventScope&&) = delete;
    NextEventScope& operator=(NextEventScope&&) = delete;

   private:
    SimulatedExecutor& _exec;
  };

  // Orders still held, over every symbol. Orders whose symbol never gets
  // another bar stay held to the end of the run: they never reached the venue,
  // so they neither fill nor cancel.
  size_t heldOrderCount() const noexcept { return _heldBarOrders.size(); }
  // Submit everything held for `symbol` into the current market state,
  // whenever it was sent; a no-op while a window is open. onBar() releases the
  // orders by itself.
  void releaseHeldOrders(SymbolId symbol);

  // Drop every trace of a finished run -- fills, live, held and conditional
  // orders, queue positions, net positions, brackets, in-flight acks, the
  // market state and the visible ladder -- while keeping the configuration the
  // caller installed: slippage, queue model, latency distributions, rate
  // limits, STP, callbacks and the attached venue-availability model. Seeded
  // RNGs go back to their configured seeds, so a repeated run repeats. A
  // runner calls this before each run, which is what makes a second run report
  // that run instead of the sum of every run so far.
  void reset();

  const std::vector<Fill>& fills() const { return _fills; }
  std::vector<Fill> extractFills() { return std::move(_fills); }
  const std::vector<Order>& conditionalOrders() const { return _conditional_orders; }
  // The order as the executor holds it right now -- held for the next bar's
  // open or until the leg before it is out, resting, or waiting on its trigger.
  // nullptr when no such order is
  // live. The pointer is good until the next call that changes the order set.
  const Order* findOrder(OrderId orderId) const;
  // The order as the requests already given to the executor leave it. Differs
  // from findOrder() while a submit or a replace waits for the venue, for the
  // end of an outage or for its ack latency, and in the callback of
  // REPLACE_ACCEPTED. filledQuantity then counts what filled since the
  // replacement was asked for. A cancel that waits does not count, the order
  // can still be replaced until it lands. A trailing stop carries the trigger
  // it has now, after it trailed, unless a replacement of it waits. nullopt for
  // an id that is neither live nor on its way in.
  std::optional<Order> orderAsRequested(OrderId orderId) const;

  // Top-of-book accessors. Return 0 when the side is empty.
  Price bestBidPrice(SymbolId symbol) const;
  Price bestAskPrice(SymbolId symbol) const;
  // Mid of best bid and best ask. Returns 0 when either side is empty.
  Price bookMidPrice(SymbolId symbol) const;

  CompositeOrderLogic& compositeLogic() { return _compositeLogic; }

 private:
  // What the best prices were taken from. Without a book the price of the last
  // bar step stands for both, and without bars too the price of the last trade.
  enum class TouchSource : uint8_t
  {
    NONE = 0,
    TRADE = 1,
    BAR = 2,
    BOOK = 3,
  };
  struct MarketState
  {
    int64_t bestBidRaw{0};
    int64_t bestAskRaw{0};
    int64_t lastTradeRaw{0};
    int64_t bestBidQtyRaw{0};
    int64_t bestAskQtyRaw{0};
    bool hasBid{false};
    bool hasAsk{false};
    bool hasTrade{false};
    TouchSource touch{TouchSource::NONE};
    // When the last book came.
    int64_t bookNs{0};
    // The end of the last bar, and of the last one walked in full.
    std::optional<int64_t> lastBarNs;
    std::optional<int64_t> walkedToNs;
  };

  // The visible ladder as of the last book update, most aggressive level
  // first. A taker consumes it, so its size decides the price the taker pays
  // and the next order in the same step sees what the previous one left
  // behind. onBookUpdate replaces it wholesale and onTopOfBook reconciles
  // its front with the touch; a bar or a trade-only feed reports no depth,
  // and those paths keep the single-price behaviour.
  struct LadderSide
  {
    std::vector<std::pair<int64_t, int64_t>> levels;  // (priceRaw, qtyRaw)
    // The data has said what rests at this price and at every better one.
    int64_t knownToRaw{0};
    // What our own orders took since the book showed it, best price first.
    std::vector<std::pair<int64_t, int64_t>> taken{};
    // The best price as the book showed it.
    std::optional<int64_t> shownBestRaw{};
  };
  struct DepthLadder
  {
    LadderSide bids{.levels = {}, .knownToRaw = kNoBidKnown};
    LadderSide asks{.levels = {}, .knownToRaw = kNoAskKnown};

    // Keeps the storage: books and bars may take turns.
    void forget()
    {
      bids.levels.clear();
      bids.knownToRaw = kNoBidKnown;
      bids.taken.clear();
      bids.shownBestRaw.reset();
      asks.levels.clear();
      asks.knownToRaw = kNoAskKnown;
      asks.taken.clear();
      asks.shownBestRaw.reset();
    }

   private:
    static constexpr int64_t kNoBidKnown = std::numeric_limits<int64_t>::max();
    static constexpr int64_t kNoAskKnown = std::numeric_limits<int64_t>::min();
  };

  struct LadderWalk
  {
    int64_t takenRaw{0};       // size the ladder could actually supply
    int64_t worstPriceRaw{0};  // deepest level the walk reached
    Volume notional{};         // sum(price * qty) over the levels consumed
    bool walked{false};        // false when the symbol has no visible ladder
    size_t levels{0};          // price levels the walk took size from
  };

  // What a limit order left when it took all the book showed within its price.
  // It waits there while the other side of the book reaches it, and trades
  // only with size that was not there before.
  struct Leftover
  {
    OrderId orderId;
    SymbolId symbol;
    Side side;
    int64_t priceRaw;
    int64_t seenRaw;          // the size within its price it has already met
    int64_t fromBookRaw{0};   // due to it out of the book at hand
    int64_t fromTradeRaw{0};  // due to it out of the trade at hand
  };

  struct PendingReplace
  {
    OrderId orderId;
    int64_t ackAtNs{0};
    uint64_t seq{0};
    Order newOrder;
    // The `seq` of the request, from before it was sent on.
    uint64_t asked{0};
    // The order was still waiting on its trigger when the replace was sent.
    bool untriggered{false};
    // The order it brings waits on a trigger.
    bool bringsUntriggered{false};
    // Fills of the original since the replace was asked for.
    Quantity filledSince{};
    // Sent without latency inside a next-event window, or about a submission
    // or a replacement that is `forNextEvent`.
    bool forNextEvent{false};
    // The `seq` of the replacement that has yet to bring the order, or 0.
    uint64_t comesWith{0};
    // When it was sent, for one from a bar callback.
    std::optional<int64_t> sentOnBarNs{};

    bool isAbout(OrderId id) const { return orderId == id && comesWith == 0; }
  };
  struct PendingSubmission
  {
    int64_t ackAtNs;
    uint64_t seq;
    Order order;
    // Sent without latency inside a next-event window.
    bool forNextEvent{false};
  };
  enum class BufferedAction : uint8_t
  {
    SUBMIT = 0,
    CANCEL = 1,
    REPLACE = 2,
  };
  // The order a request is about, whatever id it has by now: one there is, or
  // the one that an earlier request has yet to bring. With neither there is
  // nothing it could be about.
  struct Target
  {
    OrderId id{0};
    uint64_t order{0};      // HeldId::order
    uint64_t comesWith{0};  // the `seq` of a held request or of a PendingReplace
    uint64_t asked{0};      // HeldId::asked, when the request was made
  };
  struct BufferedRequest
  {
    BufferedAction action{BufferedAction::SUBMIT};
    Order order{};
    // For a SUBMIT: its own order, without a number until it has the id.
    Target of{};
    // What its id names with none of the held requests carried out, for when the
    // one that `of` comes with is refused.
    Target without{};
    // The parts of one cancel-all share it.
    uint64_t seq{0};
    // For a CANCEL: a part of a cancel-all.
    bool cancelAll{false};
    // For a part of a cancel-all: orderDelay() as drawn for a part sent before.
    std::optional<int64_t> wayNs{};
    // For a SUBMIT: the order has its id already.
    bool holdsId{false};
    // The simulator is still behind the time it is made at.
    bool inHand{false};
    // For a REPLACE from a bar callback: when it was sent.
    std::optional<int64_t> sentOnBarNs{};
    // For a REPLACE: fills of the order that its sender had not heard of.
    Quantity filledBefore{};
  };

  MarketState& getMarketState(SymbolId symbol);
  DepthLadder* findLadder(SymbolId symbol);
  // One price for both sides, with no size: what a bar or a trade tells.
  static void setTouch(MarketState& state, Price price, TouchSource source);
  // The levels are the caller's own. A callback may write over them, unless the
  // caller holds them out of its reach, so keep() makes a copy.
  struct ArrivingBook
  {
    SymbolId symbol;
    std::span<const BookLevel> bids;
    std::span<const BookLevel> asks;
    // The update lists the book, not the touch alone.
    bool wholeDepth;
    bool outOfReach{false};
    std::vector<BookLevel> kept{};

    void keep()
    {
      if (!outOfReach && kept.empty())
      {
        const size_t bidCount = bids.size();
        kept.reserve(bidCount + asks.size());
        kept.insert(kept.end(), bids.begin(), bids.end());
        kept.insert(kept.end(), asks.begin(), asks.end());
        bids = std::span<const BookLevel>(kept).first(bidCount);
        asks = std::span<const BookLevel>(kept).subspan(bidCount);
      }
    }
  };
  // `outOfReach`: see ArrivingBook.
  void applyBook(SymbolId symbol, std::span<const BookLevel> bids,
                 std::span<const BookLevel> asks, bool wholeDepth, bool outOfReach = false);
  // Behind the records that wait and the requests due before it.
  void applyInTurn(ArrivingBook book, int64_t now);
  // A market event is processed as of `atNs`, the time it came: a callback may
  // have moved the clock since. A book takes the place of the one before, which
  // runs no callback, and then the orders meet what is there.
  void layBook(SymbolId symbol, std::span<const BookLevel> bids, std::span<const BookLevel> asks,
               bool wholeDepth, int64_t atNs);
  void meetBook(SymbolId symbol, int64_t atNs);
  // Applies a print or a bar, behind the records that wait.
  template <typename Apply>
  void applyInTurn(bool (VenueAvailability::*gate)(int64_t), Apply apply);
  void applyTrade(SymbolId symbol, Price price, Quantity qty, bool isBuy, int64_t atNs);
  // The levels from the best to the deepest, sorted into `scratch` if they
  // come in another order.
  static std::span<const BookLevel> bestFirst(std::span<const BookLevel> levels, Side side,
                                              std::vector<BookLevel>& scratch);
  static void showDepth(LadderSide& ladder, std::span<const BookLevel> levels, Side side);
  static void showTouch(LadderSide& ladder, std::span<const BookLevel> levels, Side side);
  // The volume that rests at a price besides our own orders, or nullopt when
  // the data has not said.
  std::optional<Quantity> marketVolume(SymbolId symbol, Side side, Price price);
  // Takes up to `qtyRaw` off `side` of the ladder, stopping at `limitPriceRaw`
  // (0 = no price bound), removes what it took and republishes the touch that
  // is left. Returns what the walk found.
  LadderWalk consumeLadder(SymbolId symbol, Side side, int64_t qtyRaw,
                           int64_t limitPriceRaw);
  // The size the last book showed to a taker of `side` at `limitRaw` or
  // better, with what our own orders took of it. Empty when the book does not
  // reach that price.
  std::optional<int64_t> shownWithin(SymbolId symbol, Side side, int64_t limitRaw);
  const SlippageProfile& slippageFor(SymbolId symbol) const;
  // `shownRaw`: what the book showed on the side the order takes.
  int64_t applySlippage(int64_t priceRaw, Side side, SymbolId symbol,
                        Quantity qty, double shownRaw) const;
  double shownRaw(SymbolId symbol, Side taker);

  // The order takes what the touch offers, if it crosses it: an order that
  // arrives, or a market order that found no price before.
  // `triggerBoundRaw` (0 = none) is the price that armed a conditional order:
  // its fill may be worse than that price but never better, whatever the
  // market state the trigger happened to be evaluated against says.
  // Returns whether nothing is left to do: the order is filled, or its rest is
  // in the book. `order` may name one of the books; after a fill the caller
  // finds it again by id.
  bool tryFillOrder(Order& order, int64_t triggerBoundRaw = 0);
  // Whether the price has gone through a resting limit order, which then has
  // traded whatever stood in front of it. `printed`: the trade at hand, if
  // there is one.
  bool wentThrough(const Order& order, std::optional<Price> printed);
  // The resting orders a print trades with: those it went through and those
  // whose turn in the queue has come.
  void matchTrade(SymbolId symbol, Price price, Quantity qty, Side aggressor);
  // Fills the resting orders the price went through, and the market orders
  // that waited for a price.
  void collectCrossed(SymbolId symbol, std::optional<Price> printed, std::vector<OrderId>& ids);
  void fillCrossed(const std::vector<OrderId>& ids, std::optional<Price> printed);
  void fillCrossed(SymbolId symbol);

  // The order has just come to rest: it is a leftover if the last book reaches
  // its price.
  void noteLeftover(const Order& order);
  bool isLeftover(OrderId orderId) const;
  // A new book: what it adds within the price of each leftover is due to it.
  // One it does not reach any more is an ordinary resting order.
  void measureLeftovers(SymbolId symbol);
  // A trade is due to the leftovers of `side` it reaches. Returns the size
  // they leave to the queue.
  int64_t offerTrade(SymbolId symbol, Side side, Price price, int64_t qtyRaw);
  // Fills them with what is due, the best price first, then the earliest.
  // `dueRaw` is fromBookRaw or fromTradeRaw. What they trade out of a book
  // leaves the ladder.
  void fillLeftovers(SymbolId symbol, Side side, int64_t Leftover::*dueRaw);
  void processConditionalOrders(SymbolId symbol);
  void updateTrailingStops(SymbolId symbol, Price currentPrice);
  bool checkStopTrigger(const Order& order, const MarketState& state) const;
  bool checkTakeProfitTrigger(const Order& order, const MarketState& state) const;
  bool checkTrailingStopTrigger(const Order& order, const TrailingState& trailing,
                                const MarketState& state) const;
  bool isTriggered(const Order& order);
  const TrailingState* findTrailing(OrderId orderId) const;
  TrailingState startTrailing(const Order& order);
  Price trailingTrigger(const Order& order, Price market) const;
  void triggerConditionalOrder(Order order);
  bool isConditionalOrder(OrderType type) const;
  // Once `order` is filled in full it leaves its book before the event goes
  // out, so `order` must not be used afterwards when it named a resting one.
  void executeFill(Order& order, Price price, Quantity qty, bool isMaker = false);
  void emitEvent(OrderEventStatus status, const Order& order);
  // An event of an order that is in no book. What the callback does to the
  // position can make `order` smaller, see fitExit().
  void emitInHand(OrderEventStatus status, Order& order);
  // The event with its time, which is also noted for the order.
  OrderEvent eventOf(OrderEventStatus status, const Order& order);
  // The end of an order that had its id. It is no leg of a pair or a bracket
  // any more when the event goes out.
  void emitRejected(const Order& order, const char* reason);
  // An order that never got an id: whatever has that id is left alone.
  void emitRefused(OrderEventStatus status, const Order& order, const char* reason);
  // A refused replace: `order` is the order it named, left as it was.
  void emitReplaceRejected(const Order& order, const Order& newOrder, const char* reason);
  // Same, for a replace whose order ended first: `end` is its last event.
  void refuseLate(const PendingReplace& late, OrderEvent end);
  void emitReplacement(OrderEventStatus status, const Order& old, const Order& newOrder);
  // About the order `coming` brings. Its id is not taken until it is there.
  void emitAhead(OrderEventStatus status, const PendingReplace& coming, const Order& newOrder = {});
  void emitTrailingUpdate(const Order& order, Price newTrigger);

  // Emit QUEUE_POSITION_UPDATED for every resting order whose
  // `queueAhead` has shifted by at least the configured fractional
  // threshold since the last emission. Call after any operation
  // that may shift queue positions (onTrade, onBookUpdate).
  void maybeEmitQueuePositionChanges();
  // Sends the collected position events of the orders still in the book.
  void deliverPositions(std::vector<OrderEvent> events);

  // What the order shows to the book. For an iceberg the quantity is the whole
  // order and the hidden part is kept aside, so this is what is left of the
  // visible slice.
  int64_t exposedRaw(const Order& order) const;
  // Shows the next slice of an iceberg whose visible one is filled, once the
  // refresh latency has passed.
  void maybeRefreshIceberg(const Order& order, int64_t now);

  // Market position tracking. Recomputes MarketPosition of the resting limit
  // orders after a book or trade event of `symbol` and emits
  // MARKET_POSITION_CHANGED on categorical transitions.
  void maybeEmitMarketPositionChanges(SymbolId symbol);
  MarketPosition computeMarketPosition(const Order& order, const MarketState& state) const;
  int32_t computeDistanceToBestTicks(const Order& order,
                                     const MarketState& state) const;

  // Brings the simulator up to a request that is being made.
  void prepareRequest();
  // A request is held while the venue does not take it, while an order it names
  // is between books (its own event is being delivered), and while an earlier
  // held request names the same order. Requests about different orders do not
  // wait for each other. `before`: how many of the held ones are in front of it.
  bool mustWait(BufferedAction action, const Target& of, size_t before);
  bool mustWait(const BufferedRequest& request, size_t before);
  void releaseHeldRequests();
  // The venue has no part in a request about an order that has not gone out.
  void releaseUnsent(size_t from);
  // Lets the request `seq` out while others are being worked through, unless
  // some are held in front of it.
  void releaseInTurn(uint64_t seq);
  // Takes the held request at `i` out and sends it, with the parts of the same
  // cancel-all behind it that need not wait.
  void sendHeld(size_t i);
  // Whether nothing can come before a request that is being made.
  bool isNoneAhead() const;
  // A cancel or a replace that does not go out at once. It has its place behind
  // the held ones before the simulator is brought up to it: an event on the way
  // can move its order, or already be about what it asks for.
  void hold(BufferedRequest&& request);
  // Leaves the number before it to the submits that countAhead() puts in front.
  uint64_t nextHeldSeq() { return _requestSeq += 2; }
  void standInLine(BufferedRequest request);
  // What `id` names with none of the held requests carried out: the order which
  // has it, or else the one that is the first to come with it.
  Target namedNow(OrderId id) const;
  // What `id` names after the first `before` held requests if it names `without`
  // apart from them: the order the last one to give it away brings.
  Target namedAfter(size_t before, OrderId id, const Target& without) const;
  // The number of the order there is now behind `of`, 0 without one.
  uint64_t orderBehind(Target of) const;
  // Whether the order `of` is about is there under its id.
  bool isThere(const Target& of) const;
  const BufferedRequest* findHeld(uint64_t seq) const;
  // The held request `seq` goes out. The ones behind it that name the `id` it asks
  // for are about `order(without)` from here on, or about what the id names
  // without it. To be called before anybody hears of it.
  void settleBehind(uint64_t seq, OrderId id, const auto& order);
  void refuseBehind(uint64_t seq, OrderId id);
  // Same, for a replace of `of` that is carried out at once if its id is free.
  void settleBehindChange(uint64_t seq, OrderId id, const Target& of);
  // The held requests with this `seq`. They are in the order of it.
  auto heldAs(uint64_t seq)
  {
    return std::ranges::equal_range(_outageBuffer, seq, {}, &BufferedRequest::seq);
  }
  // Does `work` while the requests `seq` are in the hold list and in hand.
  template <typename Work>
  void whileInHand(uint64_t seq, Work&& work)
  {
    try
    {
      work();
    }
    catch (...)
    {
      const auto held = heldAs(seq);
      _outageBuffer.erase(held.begin(), held.end());
      throw;
    }
    for (BufferedRequest& held : heldAs(seq))
    {
      held.inHand = false;
    }
  }

  // What the calls from outside do.
  void requestCancel(OrderId orderId);
  void requestCancelAll(SymbolId symbol);
  void requestReplace(OrderId oldOrderId, const Order& newOrder, Quantity filledBefore = {});
  void submitPair(Order first, Order second);
  void openBracket(const BracketOrder& bracket);
  void closeBracket(uint64_t bracketId);

  // The venue has the request from here on. `counted`: it spends a token of
  // the rate limit; the cancels of a cancel-all do not.
  // `holdsId`: the order has its id already.
  void submit(Order order, bool holdsId);
  // How many of the held requests the submit of an order that has its id goes
  // behind. The ones about the order itself are newer: they were made while it
  // waited for a bar.
  size_t countAhead(OrderId id);
  // `held`: the request in case it was held without its id.
  void sendSubmit(Order order, bool holdsId, const BufferedRequest* held = nullptr);
  // Whether an event of the order with this id is being delivered and nothing
  // asked for so far ends the order.
  bool goesOn(OrderId id) const;
  // `of` has the number of the order only while it is there, see isThere().
  // `wayOfAll`: it is a part of a cancel-all, whose orderDelay() is this. Such a
  // part spends no token.
  void sendCancel(const Target& of, std::optional<int64_t> wayOfAll = {});
  void sendCancelAll(const std::vector<Target>& orders, int64_t wayNs,
                     std::vector<Order> cancelled = {});
  // The one orderDelay() of the cancel-all `seq`; 0 without `orders`, which are at
  // the venue or on their way there.
  int64_t wayOfCancelAll(const std::vector<Target>& orders, uint64_t seq);
  // Takes the orders the venue has not seen out of the wait. They are part of
  // "all orders" as far as the strategy is concerned, unless it submitted them
  // after `lastOrder`, the `_idSerial` a cancel-all was called at.
  std::vector<Order> takeUnsent(SymbolId symbol, uint64_t lastOrder);
  // Ends the other legs of an OCO or a bracket. The venue does it by itself,
  // so it waits for no ack and no end of an outage, and spends no token.
  void cancelLinked(std::span<const OrderId> orderIds);
  void cancelOtherLeg(std::optional<uint64_t> pair);
  bool takeEndedLeg(OrderId orderId);
  // An order the strategy has given and the venue has not seen: it waits for
  // the next bar's open, for older requests, or for the leg before it.
  Order* findUnsent(OrderId orderId);
  void dropUnsent(OrderId orderId);
  void cancelUnsent(OrderId orderId);
  void replaceUnsent(OrderId oldOrderId, const Order& newOrder, uint64_t seq);
  bool isUnsent(const Target& of);
  // Sends the first of two legs while `next` waits for its turn. Returns `next`
  // as it is after that, or nothing when it has ended meanwhile.
  std::optional<Order> sendAhead(const Order& first, const Order& next);
  // Does `work` while `order`, whose id is taken, waits for its turn.
  template <typename Work>
  std::optional<Order> whileUnsent(const Order& order, Work&& work)
  {
    std::optional<Order> waiting = order;
    _unsent.push_back(&waiting);
    try
    {
      work();
    }
    catch (...)
    {
      _unsent.pop_back();
      if (waiting)
      {
        giveUp(waiting->id);
      }
      throw;
    }
    _unsent.pop_back();
    return waiting;
  }
  // Why the venue would not take it: off the tick, off the lot.
  const char* replacementRefusal(const Order& newOrder) const;
  void sendReplace(const Target& of, const Order& newOrder, uint64_t seq,
                   std::optional<int64_t> sentOnBarNs, Quantity filledBefore);
  // `ackAtNs`: when the venue took the order; empty when it is now.
  void finishSubmission(Order& order, std::optional<int64_t> ackAtNs);
  void applyReplace(PendingReplace& replace, bool acknowledged);

  enum class Arrival : uint8_t
  {
    SUBMITTED = 0,
    ACKNOWLEDGED = 1,
    REPLACED = 2,
    TRIGGERED = 3,
  };
  // An order the venue has accepted meets the market: it is refused, waits on
  // its trigger, fills, or rests.
  void placeOrder(Order order, Arrival arrival, int64_t arrivedNs, bool waitsForTrigger);
  // The order reaches the book, and its time in force decides what happens to
  // a part that does not trade. `triggerBoundRaw` as in tryFillOrder.
  void enterBook(Order& order, Arrival arrival, int64_t triggerBoundRaw = 0);
  void restOrder(const Order& order);
  void joinQueue(const Order& order);
  // A changed order a bar lets out takes its place in the book, and nothing
  // else happens to it on the way.
  bool restsAsItStands(const Order& order);
  bool crossesBook(const Order& order, int64_t triggerBoundRaw = 0);
  // Ends an order that does not get into the book.
  void refuse(const Order& order, Arrival arrival, const char* reason);
  // What the order has left to trade: for a reduce-only one no more than the
  // position it reduces.
  int64_t tradableRaw(const Order& order) const;
  // The part of it that trades before an iceberg with a refresh delay shows its
  // next slice.
  int64_t tradableAtOnceRaw(const Order& order) const;
  // Cuts a reduce-only order that is about to get into the book to what it can
  // reduce. Returns false when that is nothing.
  bool cutToPosition(Order& order);
  void shrink(Order& order, int64_t byRaw);
  // Settles `order` against our own resting orders it would trade with.
  // Returns the reason when that refused it, and null when it goes on.
  const char* preventSelfTrade(Order& order);

  // Takes the order out of every book and queue. Requests about it stay.
  void detach(OrderId orderId);
  // Returns how many there were.
  size_t dropCancelsAbout(OrderId orderId);
  // For the end of the order: they still have to be answered. The one that is
  // being accepted is the first.
  std::vector<PendingReplace> takeReplacesAbout(OrderId orderId);
  // `asked`: the `seq` of the request for it.
  void renameOrder(OrderId from, OrderId to, uint64_t asked);
  // Takes all of `orders` off the venue, then reports them one by one.
  void finishOrders(std::span<const Order> orders, OrderEventStatus status);
  void finishOrder(Order order, OrderEventStatus status);
  // The order wherever it is: in a book, waiting on its trigger, or on its way.
  const Order* findLiveOrder(OrderId orderId);
  // The first two of those places.
  const Order* findWorkingOrder(OrderId orderId);
  const PendingSubmission* findInFlight(OrderId orderId) const;
  // The replacement on its way that is the first to give an order this id.
  const PendingReplace* findComing(OrderId orderId) const;
  // One that is not applied yet, by its number.
  const PendingReplace* findReplace(uint64_t seq) const;
  // The order there is now that a replacement on its way is going to change,
  // maybe after others. 0 when one of those did not come.
  OrderId originOf(const PendingReplace& replace) const;

  // Acks in the order the venue sent them, and what is due at the same event.
  LRVX_FORCE_INLINE void settle(int64_t atNs)
  {
    if (atNs >= _firstDueNs || atNs >= _firstExpiryNs || !_outageBuffer.empty() ||
        !_iceberg.empty())
    {
      settleWaiting(atNs);
    }
  }
  void settleWaiting(int64_t atNs);
  // Requests and expiries.
  void carryOutDue(int64_t untilNs);
  // `beforeEvent`: the event at hand is not in the market state yet, so what
  // is `forNextEvent` is passed over, and so are the requests about an order
  // that is.
  void deliverAcks(int64_t untilNs, bool beforeEvent = false);
  // Adds the due time and `seq` of each request that deliverAcks has to carry
  // out to `due`, in no order. Returns the first due time of the others.
  // An order or a new price that is due after its symbol lost the book waits for
  // the next one, and so do the later requests about that order.
  int64_t listDue(int64_t untilNs, bool beforeEvent,
                  std::vector<std::pair<int64_t, uint64_t>>& due);
  // When an outage took the book `symbol` has, max() if none did.
  int64_t bookLostAt(SymbolId symbol)
  {
    return _bookLosses.empty() ? std::numeric_limits<int64_t>::max() : lossOfBook(symbol);
  }
  int64_t lossOfBook(SymbolId symbol);
  // It is due after that, and no other book has come since.
  bool waitsForBook(const PendingSubmission& submission)
  {
    return !submission.forNextEvent && submission.ackAtNs > bookLostAt(submission.order.symbol);
  }
  bool waitsForBook(const PendingReplace& replace)
  {
    return !replace.forNextEvent && replace.ackAtNs > bookLostAt(replace.newOrder.symbol);
  }
  // A request due by then meets the book `symbol` has now, and not the one
  // that comes at `nextNs`.
  int64_t standsUntil(SymbolId symbol, int64_t nextNs);
  bool expireOrders(int64_t untilNs);
  void noteExpiry(const Order& order);
  int64_t sampleAck(LatencyDistribution& distribution);
  // Order-side wire delay from the attached LatencyModel; 0 when none is
  // attached. Negative draws are clamped -- a request cannot arrive before it
  // was sent.
  int64_t sampleOrderLatency();

  Order* findPendingOrder(OrderId orderId);
  // Looks from `place` on and leaves the place of the order there: a run of
  // orders that rest one after another is found in one pass.
  Order* findPendingOrder(OrderId orderId, size_t& place);
  // The order while it still waits on its trigger, or nullptr.
  Order* findConditionalOrder(OrderId orderId);
  // Moves bid = ask = last to `price` without running a matching pass. The bar
  // open needs the state in place before the held orders are released, so that
  // they are matched at the open and not at the previous bar's close.
  void setBarMarketState(SymbolId symbol, Price price);
  void stepBarPrice(SymbolId symbol, Price price, int64_t atNs);
  void walkBar(SymbolId symbol, Price open, Price high, Price low, Price close,
               std::optional<UnixNanos> openedAt, int64_t endNs);
  // A bar that ends at `endNs` is about to be walked.
  void noteBar(SymbolId symbol, int64_t endNs);
  // Submits the held orders of `symbol` whose sending time `due` accepts.
  template <typename Due>
  void releaseHeldOrdersIf(SymbolId symbol, const Due& due);
  // Applies what the venue did since the last look: the policy of every outage
  // that took it down in between. `marketEvent`: a feed event is being
  // delivered, as opposed to a request being made. `arriving`: the book that
  // event brings, kept before a callback can run.
  void followVenue(bool marketEvent, int64_t now, ArrivingBook* arriving = nullptr);
  void applyOutagePolicy(const VenueAvailability::Outage& outage, int64_t untilNs, bool begins);
  // Whether the venue lets an event of this feed through.
  bool feedAllowed(bool (VenueAvailability::*gate)(int64_t), int64_t now,
                   ArrivingBook* arriving = nullptr);

  // reduce_only enforcement: simulator-side net position per symbol,
  // updated in executeFill. A reduce-only submit that would open or
  // grow the position is rejected; one that overshoots is truncated.
  std::unordered_map<SymbolId, int64_t> _netPositionRaw;
  int64_t netPositionRaw(SymbolId symbol) const;

  IClock& _clock;
  OrderEventCallback _callback;

  std::vector<Order> _pending_orders;
  // Reused scratch. A callback can bring the next market event, so each event
  // takes the buffers for itself while it runs.
  std::vector<OrderId> _fillScanIds;
  std::vector<std::pair<OrderId, Quantity>> _queueFills;
  std::vector<OrderEvent> _positionEvents;
  std::vector<BookLevel> _sortedBids;
  std::vector<BookLevel> _sortedAsks;
  std::vector<Order> _conditional_orders;
  // No order in the two expires before this.
  int64_t _firstExpiryNs{std::numeric_limits<int64_t>::max()};
  std::vector<Fill> _fills;

  // The liquidation engine follows the orders it sent, and ends them the way a
  // venue does.
  friend class LiquidationEngine;
  struct LiquidationFills
  {
    int64_t quantityRaw{0};
    double notional{0.0};
  };
  // What each of them traded and the engine has not booked yet.
  std::unordered_map<OrderId, LiquidationFills> _liquidationFills;

  // A BacktestRunner that keeps the account of a venue stack.
  friend class BacktestRunner;
  // And its link to the strategy, which brings each request at the moment it
  // arrives.
  friend class StrategyLink;
  // When the venue next has something to do by itself after `ns`: an ack or an
  // expiry. The largest time there is when it has nothing.
  int64_t nextDueAfter(int64_t ns) const;
  // Does what is due by now, in between two events of the market.
  void settleNow();
  // A request about an order that is over: the venue's rate limit counts it.
  void countLate(RateLimitPolicy::ActionKind action);
  // replaceOrder() from a sender who had not heard of `filledBefore` of it.
  void replaceAsOf(OrderId oldOrderId, const Order& newOrder, Quantity filledBefore);
  // The closing order of that account, 0 when there is none. The venue sends
  // it: no rate limit applies, no delay, and no outage that stops submits.
  OrderId _runClosing{0};
  bool closesTheRun(OrderId id) const { return _runClosing != 0 && id == _runClosing; }
  // Takes the place of stepBarPrice for the four prices of a bar when it is
  // set: a liquidation is due on the way between them.
  std::function<void(SymbolId, Price, int64_t)> _walkBar;
  // The limit orders that trade before the price is at `target`, nearest first.
  std::vector<Order> limitsBefore(SymbolId symbol, Price from, Price target) const;
  // What the venue does with the orders of an account it liquidates: all of
  // them, wherever they are, but not the closing orders. No ack, no token.
  void cancelEveryOrder();

  // Trailing stop state tracking (indexed by order id)
  std::vector<std::pair<OrderId, TrailingState>> _trailing_states;

  // OCO order logic
  CompositeOrderLogic _compositeLogic{0};

  std::array<MarketState, kMaxSymbols> _marketStatesFlat{};
  std::vector<std::pair<SymbolId, MarketState>> _marketStatesOverflow;

  std::unordered_map<SymbolId, DepthLadder> _ladders;
  // On one side of a symbol in the order they trade.
  std::vector<Leftover> _leftovers;
  // An outage took the venue down: the books from before `beforeNs` are lost,
  // and only what was due by `metUntilNs` still meets them.
  struct BookLoss
  {
    int64_t beforeNs;
    int64_t metUntilNs;
  };
  std::vector<BookLoss> _bookLosses;  // by time
  // When the last of those outages began.
  int64_t _wentDownNs{std::numeric_limits<int64_t>::min()};
  // A book update that found requests due before it, and behind it what their
  // callbacks feed, in the order it comes. Whoever takes one takes them all, so
  // after a callback either the same one is in front or none is left. Each one
  // lives in the call that brought it, which takes them before it returns.
  struct WaitingRecord
  {
    int64_t atNs;
    // The feed it came by, null once the venue has let it through.
    bool (VenueAvailability::*gate)(int64_t);
    // Null for a print or a bar, which does `apply`.
    ArrivingBook* book{nullptr};
    MoveOnlyFunction<void(int64_t)> apply{};
    WaitingRecord* next{nullptr};
  };
  struct WaitingRecords
  {
    WaitingRecord* first{nullptr};
    WaitingRecord* last{nullptr};

    bool empty() const { return first == nullptr; }
    void add(WaitingRecord& record)
    {
      (first == nullptr ? first : last->next) = &record;
      last = &record;
    }
    void dropFirst() { first = first->next; }
  };
  WaitingRecords _waitingRecords;
  // The levels of the one taken last, kept for their memory.
  std::vector<BookLevel> _spareLevels;
  void takeWaitingRecords();
  // The record taken last is a bar, and those behind it wait for its close.
  // Means nothing while none waits.
  bool _walksBar{false};
  // They come ahead of a request made after the first of them came.
  void catchUp();

  // Orders submitted while a bar-callback window was open, in arrival order,
  // waiting for a bar of their symbol. `createdAt` is when they were sent.
  std::vector<Order> _heldBarOrders;
  // The replacements a bar callback sent that go to the book as a new order
  // does. The venue has them and they are in `_pending_orders`, but they meet no
  // price before a bar of their symbol lets the orders held for it out.
  struct AwaitsBar
  {
    OrderId orderId;
    SymbolId symbol;
    int64_t sentNs;
    // Its place among the requests: the `_idSerial` it was replaced at.
    uint64_t asked;
  };
  std::vector<AwaitsBar> _awaitsBar;
  bool awaitsBar(OrderId orderId) const;
  // The symbol whose bar is being walked.
  std::optional<SymbolId> _walkedSymbol;
  struct BarWalk
  {
    BarWalk(std::optional<SymbolId>& walked, SymbolId symbol) : _walked(walked)
    {
      _walked = symbol;
    }
    ~BarWalk() { _walked.reset(); }
    BarWalk(const BarWalk&) = delete;
    BarWalk& operator=(const BarWalk&) = delete;

   private:
    std::optional<SymbolId>& _walked;
  };
  size_t _barCallbackDepth{0};
  size_t _nextEventDepth{0};

  // Slippage config: default + per-symbol overrides
  std::array<SlippageProfile, kMaxSymbols> _slippageFlat{};
  std::array<bool, kMaxSymbols> _slippageSetFlat{};
  std::vector<std::pair<SymbolId, SlippageProfile>> _slippageOverflow;
  SlippageProfile _defaultSlippage{};

  // Per-symbol order tick, read from the registry on first use. -1 = not read.
  const SymbolRegistry* _registry{nullptr};
  const BacktestRunner* _runner{nullptr};
  mutable std::array<int64_t, kMaxSymbols> _orderTickFlat{};
  // Per-symbol order lot, read the same way.
  mutable std::array<int64_t, kMaxSymbols> _orderLotFlat{};
  // The log whose revision the two caches follow, and the revision they were
  // filled at. _venueLogOverlay: the log belongs to another registry than
  // _registry and its values replace the entry's (setVenueTickLog).
  std::shared_ptr<const VenueTickLog> _venueTicks;
  mutable uint64_t _venueLogSeen{0};
  bool _venueLogOverlay{false};
  void followVenueLog() const;

  // Seeds as configured, kept so reset() can put the generators back where a
  // fresh executor would have them.
  uint64_t _cancelAckSeed{42};
  uint64_t _icebergJitterSeed{0xC0FFEEC0FFEEULL};

  OrderQueueTracker _queueTracker;
  QueueModel _queueModel{};
  double _queuePosMinFraction{0.05};

  // Per-order lifecycle-stage timestamps. Populated as statuses fire
  // (SUBMITTED, ACCEPTED, fills, CANCELED, REJECTED, TRIGGERED,
  // EXPIRED). Each emitted OrderEvent receives the current snapshot.
  //
  // An id with an entry is taken. An order gets its id when the simulator has
  // the order, one that waits for the next bar included, and gives it up right
  // before its last event: the callback of that event may use it again.
  struct HeldId
  {
    OrderTimestamps timestamps;
    // Tells the order from an earlier one with the same id, and stays with it
    // through its replacements. 0: it is filled, and has the id until the last
    // of the requests that came too late is answered.
    uint64_t order{0};
    // Same, and is a new one after a replacement that starts over at the venue.
    uint64_t since{0};
    // The `seq` of the request that gave it the id.
    uint64_t asked{0};
  };
  IdMap<HeldId> _heldIds;
  uint64_t _idSerial{0};

  OrderTimestamps& timestampsFor(OrderId id);
  bool isTaken(OrderId id) const { return _heldIds.contains(id); }
  // Whether the order that had `id` at `serial` still has it, not replaced.
  bool isSameOrder(OrderId id, uint64_t serial) const;
  // Not taken, and no held submit but the one `besides` is going to ask for it.
  bool isFree(OrderId id, uint64_t besides = 0) const;
  bool takeId(OrderId id)
  {
    ++_idSerial;
    const auto [held, isNew] = _heldIds.insert(id);
    if (isNew)
    {
      held->order = _idSerial;
      held->since = _idSerial;
      held->asked = ++_requestSeq;
    }
    return isNew;
  }
  // What was noted about the order with this id is not about it any more.
  void renewId(OrderId id) { _heldIds[id].since = ++_idSerial; }
  void freeId(OrderId id);
  // Same, for an order the venue refused: what it was a leg of goes on
  // without it.
  void dropId(OrderId id);
  void giveUp(OrderId id);
  // Runs `work` for an order that is in no book. An exception out of it leaves
  // the order behind, so its id is free again.
  template <typename Work>
  decltype(auto) orGiveUp(OrderId id, Work&& work)
  {
    const uint64_t run = _run;
    try
    {
      return work();
    }
    catch (...)
    {
      if (run == _run)
      {
        giveUp(id);
      }
      throw;
    }
  }
  // Same, and the order counts as known meanwhile.
  template <typename Work>
  decltype(auto) inHand(Order& order, Work&& work)
  {
    const Listed between{_betweenBooks, order};
    return orGiveUp(order.id, work);
  }

  struct PendingCancel
  {
    OrderId orderId;
    int64_t ackAtNs;
    uint64_t seq;
    // Sent without latency about a submission or a replacement that is
    // `forNextEvent`.
    bool forNextEvent{false};
    // The `seq` of the replacement that has yet to bring the order, or 0.
    uint64_t comesWith{0};

    bool isAbout(OrderId id) const { return orderId == id && comesWith == 0; }
  };
  // Deques: the ack that is due is at or near the front.
  std::deque<PendingCancel> _pendingCancels;
  LatencyDistribution _cancelAckDist;
  std::mt19937_64 _cancelAckRng{42};

  // Last emitted MarketPosition per resting order. Used to debounce
  // MARKET_POSITION_CHANGED emission so it fires only on categorical
  // transitions, not on every tick.
  std::unordered_map<OrderId, MarketPosition> _lastEmittedMarketPosition;
  // An order came to rest or a taker ate the ladder since positions were last
  // looked at, so they may have changed on any symbol.
  bool _positionsStale{false};

  std::deque<PendingReplace> _pendingReplaces;
  LatencyDistribution _replaceAckDist;

  std::deque<PendingSubmission> _pendingSubmissions;
  LatencyDistribution _submitAckDist;

  // No request on its way is due before this. It can be behind: deliverAcks()
  // moves it on.
  int64_t _firstDueNs{std::numeric_limits<int64_t>::max()};
  // What deliverAcks() lists the due requests in, kept for its memory.
  std::vector<std::pair<int64_t, uint64_t>> _spareDue;

  RateLimitPolicy _rateLimit;
  // The policy exactly as setRateLimitPolicy() installed it. reset() restores
  // it: a policy's consumed-token log is timestamped, and a clock rewound to
  // the start of the next run never expires entries the previous run wrote.
  // Tuning applied through the mutable rateLimitPolicy() accessor after
  // installation is not part of the snapshot and has to be reapplied.
  RateLimitPolicy _rateLimitAsInstalled;
  bool _hasRateLimit{false};

  STPMode _stpMode{STPMode::None};
  std::unordered_map<uint64_t, uint64_t> _stpGroupMembership;
  FokMode _fokMode{FokMode::AnyPrice};

  std::shared_ptr<VenueAvailability> _venue;
  // Non-owning; the VenueStack (or the caller) outlives the executor.
  FeeSchedule* _fees{nullptr};
  std::shared_ptr<LatencyModel> _latency{};
  std::deque<BufferedRequest> _outageBuffer;

  // The orders a cancel-all has yet to ask for. Its events can end them, give
  // their ids to other orders, and rename them. One that runs inside another
  // keeps its own behind those of the outer one.
  std::vector<Target> _cancelTargets;

  // Held requests are being worked through, or will be in a moment: a new
  // one joins behind them.
  bool _inTurn{false};
  struct InTurn
  {
    explicit InTurn(SimulatedExecutor& exec)
        : _exec(exec), _run(exec._run), _was(std::exchange(exec._inTurn, true))
    {
    }
    ~InTurn()
    {
      if (_run == _exec._run)
      {
        _exec._inTurn = _was;
      }
    }
    InTurn(const InTurn&) = delete;
    InTurn& operator=(const InTurn&) = delete;

   private:
    SimulatedExecutor& _exec;
    uint64_t _run;
    bool _was;
  };
  // Orders in requests, so acks due at the same instant keep it.
  uint64_t _requestSeq{0};
  // Legs that ended with their pair while they were in no book. Each is
  // reported cancelled when its turn comes.
  std::vector<OrderId> _endedLegs;
  void countFillForRequests(OrderId orderId, Quantity fill);
  // Calls `work(newOrder, filledSince)` for each replace of the order that the
  // venue has and has not applied yet, the ones that name the id an earlier one
  // brings included.
  void forEachReplaceOf(OrderId orderId, const auto& work);
  // What has happened to orders since the first held replace was made. Which of
  // them a held replace is about is certain only when it goes out, and then it
  // is brought up to date.
  struct Change
  {
    uint64_t at{0};     // _requestSeq by then
    uint64_t order{0};  // HeldId::order
    Quantity fill{};
    // An exit of a bracket was fitted to it.
    int64_t boughtRaw{0};
    int64_t openRaw{std::numeric_limits<int64_t>::max()};
  };
  std::deque<Change> _whileHeld;
  void noteForHeldReplaces(OrderId orderId, Change change);
  // `order` of the held replace `seq`, which goes out for the order `serial`.
  // Returns the fills of that order since the request was made.
  Quantity bringUpToDate(Order& order, uint64_t seq, uint64_t serial) const;
  // An order with `filled` of it done grows by what the entry of its bracket
  // bought, and has no more left than the bracket has open.
  static void fitToBracket(Order& order, Quantity filled, int64_t boughtRaw, int64_t openRaw);
  // Orders whose turn has not come, see whileUnsent(). Empty: the order has ended.
  std::vector<std::optional<Order>*> _unsent;
  // Orders in no book while their own event is delivered: SUBMITTED and
  // ACCEPTED come before an order rests, TRIGGERED between trigger and fill.
  std::vector<Order*> _betweenBooks;
  // Replaces whose REPLACE_ACCEPTED is being delivered.
  std::vector<PendingReplace*> _acceptedReplaces;
  template <typename T>
  class Listed
  {
   public:
    Listed(std::vector<T*>& list, T& item) : _list(list), _item(item) { _list.push_back(&item); }
    ~Listed()
    {
      // It may have been taken off the list meanwhile.
      if (!_list.empty() && _list.back() == &_item)
      {
        _list.pop_back();
      }
    }
    Listed(const Listed&) = delete;
    Listed& operator=(const Listed&) = delete;

   private:
    std::vector<T*>& _list;
    T& _item;
  };
  bool _marketSeen{false};
  // The number of the run: reset() starts the next one, and a callback can call
  // it in the middle of a feed or a request. Nothing of what was under way
  // belongs to the new run, so tell() and leaveIfOver() leave it with RunOver,
  // and inRun() ends it there.
  uint64_t _run{0};
  struct RunOver
  {
  };
  void leaveIfOver(uint64_t run) const
  {
    if (run != _run)
    {
      throw RunOver{};
    }
  }
  // Every call from outside goes through this.
  template <typename Work>
  void inRun(Work&& work)
  {
    try
    {
      work();
    }
    catch (const RunOver&)
    {
    }
  }
  void tell(const OrderEvent& ev)
  {
    if (_callback)
    {
      const uint64_t run = _run;
      _callback(ev);
      leaveIfOver(run);
    }
  }
  // Up to when followVenue has looked. Starts at the first market event, or
  // where the venue was attached if that came later.
  std::optional<int64_t> _venueSeenNs;
  bool _venueFollowed{false};
  // Tells one attached schedule from the next.
  uint64_t _schedule{0};

  // Native bracket state. Keyed by user-provided bracketId.
  std::unordered_map<uint64_t, BracketStatus> _brackets;
  // What an order is to its bracket. `serial` tells the bracket from another
  // one submitted later under the same bracketId.
  struct BracketRole
  {
    uint64_t bracketId{0};
    uint64_t serial{0};
    OrderId BracketStatus::*leg{&BracketStatus::entryOrderId};
  };
  // Each leg for as long as it has its id, also after the bracket is over.
  std::unordered_map<OrderId, BracketRole> _legToBracket;
  // A bracket whose legs can still trade. `openRaw`: what the entry has bought
  // and the exits have not sold yet. `fillsTold`: fills of the legs that are
  // being reported and have not been followed yet, `tpFillsTold` and
  // `stopFillsTold` those of one exit. `cancelled`: a cancel of the armed
  // bracket is on its way to the legs.
  struct ActiveBracket
  {
    BracketOrder order;
    uint64_t serial{0};
    int64_t enteredRaw{0};
    int64_t openRaw{0};
    int fillsTold{0};
    int tpFillsTold{0};
    int stopFillsTold{0};
    bool cancelled{false};

    void countTold(OrderId BracketStatus::*leg, int fills)
    {
      fillsTold += fills;
      tpFillsTold += leg == &BracketStatus::tpOrderId ? fills : 0;
      stopFillsTold += leg == &BracketStatus::stopOrderId ? fills : 0;
    }
  };
  std::unordered_map<uint64_t, ActiveBracket> _activeBrackets;
  ActiveBracket* activeBracket(const BracketRole& role);
  // Whether the order `orderId` is what `role` says.
  bool isLeg(OrderId orderId, const BracketRole& role) const;
  // A fill of a leg is counted before it is reported, since the callback may
  // end or rename the leg, and acted on after that.
  std::optional<BracketRole> noteBracketFill(OrderId orderId, Quantity fill);
  void followBracketFill(const BracketRole& role, const Order& filled);
  // Instead of followBracketFill(), after an exception out of the callback.
  void abandonBracketFill(const BracketRole& role);
  // Ends a bracket whose entry is over and left nothing for the exits to do,
  // and a cancelled one that has no legs any more.
  void endIfOver(const BracketRole& role);
  void armBracket(const BracketRole& role);
  BracketStatus endBracket(uint64_t bracketId, BracketState state);
  // The leg ends without being filled, which can be the end of its bracket.
  void leaveBracket(OrderId orderId);
  // Grows an exit by what the entry has just bought, unless the bracket is
  // cancelled, and cuts it to what is still open. The venue does it by itself:
  // no request, no ack, no token.
  void fitExit(const BracketRole& exit, int64_t boughtRaw);
  // An exit that meets the market while a fill of another leg is being reported
  // is cut to what is still open here, since fitExit() comes after the
  // callback. False: nothing is open.
  LRVX_NO_INLINE bool cutToBracket(Order& order);

  // Native iceberg state. Keyed by parent OrderId. `hiddenRaw` is
  // the remaining hidden quantity that has not yet been exposed to
  // the book. `visibleRaw` is the slice size used on each refresh.
  // `refreshLatencyNs` is the configured delay between a visible
  // tranche filling and the next one being exposed (0 = instant).
  struct IcebergState
  {
    int64_t hiddenRaw{0};
    int64_t visibleRaw{0};
    int64_t refreshLatencyNs{0};
    int64_t refreshDueNs{0};  // when the next refresh becomes eligible
  };
  std::unordered_map<OrderId, IcebergState> _iceberg;
  int64_t _icebergRefreshLatencyNs{0};

 public:
  // Queue priority on refresh. "back" (default) sends
  // the refreshed slice to the back of the queue. "retain" keeps the
  // refresh in the same queue position as the prior slice (CME-style).
  enum class IcebergPriorityMode : uint8_t
  {
    Back = 0,
    Retain = 1,
  };

 private:
  // Per-refresh size jitter as a fraction (0.0 disables;
  // 0.10 = ±10% uniform). Default 0 keeps refresh slicing deterministic.
  double _icebergSizeRandomisationPct{0.0};
  IcebergPriorityMode _icebergPriorityMode{IcebergPriorityMode::Back};
  std::mt19937_64 _icebergJitterRng{0xC0FFEEC0FFEEULL};

 public:
  // Child-arm policy. "on_full_fill" (default) arms TP+stop
  // once at the moment of full entry fill. "on_partial_fill" arms
  // children at the running entry-fill quantity on every partial,
  // resizing via replace as more entry quantity fills.
  enum class BracketArmMode : uint8_t
  {
    OnFullFill = 0,
    OnPartialFill = 1,
  };
  void setBracketChildArmMode(BracketArmMode mode) noexcept { _bracketArmMode = mode; }
  BracketArmMode bracketChildArmMode() const noexcept { return _bracketArmMode; }

  // Configure the default native-iceberg refresh latency (the delay
  // between a visible tranche fully filling and the next one being
  // exposed to the book). Applies to orders of type
  // OrderType::ICEBERG submitted after this call.
  void setIcebergRefreshLatency(int64_t latencyNs) noexcept
  {
    _icebergRefreshLatencyNs = latencyNs;
  }
  int64_t icebergRefreshLatencyNs() const noexcept { return _icebergRefreshLatencyNs; }

  // Per-refresh visible-slice size jitter as a fraction
  // (0.0 = deterministic; 0.10 = ±10% uniform).
  // The jitter is sampled from an internal RNG seeded deterministically;
  // call setIcebergJitterSeed to reproduce a specific draw sequence.
  void setIcebergSizeRandomisationPct(double pct) noexcept
  {
    _icebergSizeRandomisationPct = pct;
  }
  double icebergSizeRandomisationPct() const noexcept
  {
    return _icebergSizeRandomisationPct;
  }
  void setIcebergJitterSeed(uint64_t seed) noexcept
  {
    _icebergJitterSeed = seed;
    _icebergJitterRng.seed(seed);
  }
  // Queue priority on refresh.
  //   Back    — refreshed slice goes to the back of the queue (the
  //             default; matches most crypto venues).
  //   Retain  — refreshed slice keeps the same queue position as the
  //             prior slice (CME options + some Eurex contracts).
  void setIcebergPriorityMode(IcebergPriorityMode mode) noexcept
  {
    _icebergPriorityMode = mode;
  }
  IcebergPriorityMode icebergPriorityMode() const noexcept
  {
    return _icebergPriorityMode;
  }
  // Builds a lowercased copy of the name, which allocates for anything past
  // the small-string buffer.
  void setIcebergPriorityModeByName(const std::string& name);
  // Diagnostic: remaining hidden quantity for an iceberg order, or 0
  // if none.
  int64_t icebergHiddenRemainingRaw(OrderId id) const
  {
    auto it = _iceberg.find(id);
    return it == _iceberg.end() ? 0 : it->second.hiddenRaw;
  }

 private:
  BracketArmMode _bracketArmMode{BracketArmMode::OnFullFill};
};

}  // namespace lrvx
