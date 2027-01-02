/*
 * lrvx
 * https://github.com/lrvx/lrvx
 *
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "strategy_link.h"

#include "lrvx/execution/order_price_rule.h"
#include "lrvx/execution/order_tracker.h"
#include "lrvx/strategy/strategy.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <stdexcept>
#include <utility>

namespace lrvx
{

namespace
{

// The clock of a tape says little before that many records.
constexpr uint64_t kRecordsToJudge = 1000;

// The largest time there is stands for never.
int64_t later(int64_t ns, int64_t byNs)
{
  byNs = std::max<int64_t>(0, byNs);
  constexpr int64_t kLast = std::numeric_limits<int64_t>::max() - 1;
  return ns > kLast - byNs ? kLast : ns + byNs;
}

std::string inMs(int64_t ns)
{
  char text[32];
  std::snprintf(text, sizeof text, "%.3f ms", static_cast<double>(ns) / 1e6);
  return text;
}

// The simulator works these out of the book for the strategy; no exchange
// sends them.
bool isEstimate(OrderEventStatus status)
{
  return status == OrderEventStatus::QUEUE_POSITION_UPDATED ||
         status == OrderEventStatus::MARKET_POSITION_CHANGED;
}

}  // namespace

// ── DelayHistogram ──────────────────────────────────────────────────

namespace
{

constexpr int kStepBits = 6;

size_t bucketOf(uint64_t ns)
{
  const int shift = std::max(0, static_cast<int>(std::bit_width(ns)) - kStepBits - 1);
  return (static_cast<size_t>(shift) << kStepBits) + static_cast<size_t>(ns >> shift);
}

int64_t middleOf(size_t bucket)
{
  constexpr size_t kSteps = size_t{1} << kStepBits;
  const size_t shift = bucket < 2 * kSteps ? 0 : (bucket >> kStepBits) - 1;
  const uint64_t least = static_cast<uint64_t>(bucket - (shift << kStepBits)) << shift;
  return static_cast<int64_t>(least + ((uint64_t{1} << shift) >> 1));
}

}  // namespace

void DelayHistogram::add(int64_t delayNs)
{
  const size_t bucket = bucketOf(static_cast<uint64_t>(delayNs));
  if (bucket >= _buckets.size())
  {
    _buckets.resize(bucket + 1);
  }
  ++_buckets[bucket];
  ++_count;
  _least = std::min(_least, delayNs);
  _most = std::max(_most, delayNs);
}

int64_t DelayHistogram::quantile(double share) const
{
  if (_count == 0)
  {
    return 0;
  }
  const auto rank = static_cast<uint64_t>(std::ceil(share * static_cast<double>(_count)));
  uint64_t seen = 0;
  for (size_t bucket = 0; bucket < _buckets.size(); ++bucket)
  {
    seen += _buckets[bucket];
    if (seen >= rank)
    {
      return std::clamp(middleOf(bucket), _least, _most);
    }
  }
  return _most;
}

// ── StrategyLink::OnWay ─────────────────────────────────────────────

void StrategyLink::OnWay::clear()
{
  _due.clear();
  _items.clear();
  _free.clear();
  _nextSeq = 0;
}

bool StrategyLink::OnWay::later(const Due& a, const Due& b) noexcept
{
  if (a.atNs != b.atNs)
  {
    return a.atNs > b.atNs;
  }
  return a.toStrategy != b.toStrategy ? a.toStrategy : a.seq > b.seq;
}

void StrategyLink::OnWay::add(int64_t atNs, Item&& item)
{
  const bool toStrategy = !std::holds_alternative<std::unique_ptr<Request>>(item);
  size_t slot = _items.size();
  if (_free.empty())
  {
    _items.push_back(std::move(item));
  }
  else
  {
    slot = _free.back();
    _free.pop_back();
    _items[slot] = std::move(item);
  }
  _due.push_back({.atNs = atNs, .seq = _nextSeq++, .slot = slot, .toStrategy = toStrategy});
  std::ranges::push_heap(_due, later);
}

int64_t StrategyLink::OnWay::lastToStrategyNs() const noexcept
{
  int64_t lastNs = kLongAgo;
  for (const Due& due : _due)
  {
    if (due.toStrategy)
    {
      lastNs = std::max(lastNs, due.atNs);
    }
  }
  return lastNs;
}

StrategyLink::Item StrategyLink::OnWay::take()
{
  std::ranges::pop_heap(_due, later);
  const size_t slot = _due.back().slot;
  _due.pop_back();
  _free.push_back(slot);
  return std::move(_items[slot]);
}

void StrategyLink::OnWay::shift(int64_t byNs)
{
  for (Due& due : _due)
  {
    due.atNs = lrvx::later(due.atNs, byNs);
  }
}

// ── The run ─────────────────────────────────────────────────────────

int64_t StrategyLink::nowNs() const { return _runner._clock.nowNs().raw(); }

void StrategyLink::fail(const std::string& why) const
{
  _runner._running.store(false, std::memory_order_release);
  throw std::invalid_argument("BacktestRunner: strategyTime Receive: " + why);
}

std::string StrategyLink::nameOf(SymbolId symbol) const
{
  const auto info = _runner.symbolInfo(symbol);
  return info ? info->symbol + " (id " + std::to_string(symbol) + ")"
              : "symbol id " + std::to_string(symbol);
}

StrategyLink::Exchange& StrategyLink::exchangeNamed(const std::string& name, SymbolId symbol)
{
  if (const auto it = _exchanges.find(name); it != _exchanges.end())
  {
    return it->second;
  }
  const BacktestConfig& config = _runner._config;
  std::shared_ptr<LatencyModel> model = config.latency;
  if (!model)
  {
    const auto it = config.latencyByExchange.find(name);
    if (it == config.latencyByExchange.end())
    {
      std::string known;
      for (const auto& [exchange, unused] : config.latencyByExchange)
      {
        known += (known.empty() ? "'" : ", '") + exchange + "'";
      }
      fail(name.empty() ? nameOf(symbol) +
                              " has no exchange name to find a latency model by; register the "
                              "symbol with its exchange, or give one model for all of them. The "
                              "models are for " +
                              known
                        : "there is no latency model for the exchange '" + name + "' of " +
                              nameOf(symbol) + ". The models are for " + known);
    }
    model = it->second;
  }
  Exchange& exchange = _exchanges[name];
  exchange.name = name;
  exchange.recorded = dynamic_cast<const RecordedLatency*>(model.get());
  exchange.instant = model->isInstant();
  exchange.model = std::move(model);
  return exchange;
}

StrategyLink::Symbol& StrategyLink::symbolOf(SymbolId symbol)
{
  if (const auto it = _symbols.find(symbol); it != _symbols.end())
  {
    return it->second;
  }
  std::string name;
  if (const auto it = _tapeExchanges.find(symbol); it != _tapeExchanges.end())
  {
    name = it->second;
  }
  else if (const auto info = _runner.symbolInfo(symbol))
  {
    name = info->exchange;
  }
  return _symbols.emplace(symbol, Symbol{.exchange = &exchangeNamed(name, symbol)}).first->second;
}

void StrategyLink::reset(std::unordered_map<SymbolId, std::string> tapeExchanges)
{
  _tapeExchanges = std::move(tapeExchanges);
  _symbols.clear();
  _exchanges.clear();
  _orders.clear();
  _onWay.clear();
  _began = false;
  _closed = false;
  _settledNs = kLongAgo;
  _requests = 0;
  _uses = 0;
  _arriving = nullptr;
  _unanswered.clear();

  const BacktestConfig& config = _runner._config;
  _hasWay = config.latency ? !config.latency->isInstant()
                           : !std::ranges::all_of(config.latencyByExchange, [](const auto& entry)
                                                  { return entry.second->isInstant(); });

  std::vector<SymbolId> symbols;
  // order: not observable -- the ids are sorted below
  for (const auto& [symbol, unused] : _tapeExchanges)
  {
    symbols.push_back(symbol);
  }
  if (const auto* strategy = dynamic_cast<const Strategy*>(_runner._strategy);
      strategy != nullptr && symbols.empty())
  {
    for (const SymbolInfo& info : strategy->symbolInfos())
    {
      symbols.push_back(info.id);
    }
  }
  std::ranges::sort(symbols);
  for (const SymbolId symbol : symbols)
  {
    symbolOf(symbol);
  }
}

void StrategyLink::begin(int64_t ns)
{
  _began = true;
  const int64_t byNs = ns - nowNs();
  if (byNs <= 0)
  {
    return;
  }
  const auto shift = [byNs](int64_t& atNs)
  {
    if (atNs != kLongAgo)
    {
      atNs = later(atNs, byNs);
    }
  };
  _onWay.shift(byNs);
  // order: not observable -- each is shifted by itself
  for (auto& [id, own] : _orders)
  {
    shift(own.sentNs);
    shift(own.lastRequestNs);
    own.timestamps.submittedAtNs = UnixNanos::fromRaw(own.sentNs);
    own.order.createdAt = fromUnixNs(own.timestamps.submittedAtNs);
  }
  // order: not observable -- each is shifted by itself
  for (auto& [id, symbol] : _symbols)
  {
    shift(symbol.lastRequestNs);
    shift(symbol.lastCancelAllNs);
  }
}

void StrategyLink::passTime(int64_t untilNs)
{
  if (!_began)
  {
    begin(untilNs);
  }
  if (!_hasWay)
  {
    return;
  }
  for (;;)
  {
    const int64_t dueNs = _runner.sim().nextDueAfter(_settledNs);
    const int64_t arrivalNs = _onWay.nextNs();
    if (std::min(dueNs, arrivalNs) >= untilNs)
    {
      return;
    }
    if (dueNs <= arrivalNs)
    {
      settleVenue(dueNs);
    }
    else
    {
      takeNext();
    }
  }
}

void StrategyLink::noteSettled()
{
  _settledNs = nowNs();
  if (!_unanswered.empty())
  {
    for (const Request& request : std::exchange(_unanswered, {}))
    {
      arrive(request);
    }
  }
}

bool StrategyLink::isVenueDeaf() const
{
  VenueAvailability* venue = _runner.sim().venueAvailability();
  return venue != nullptr && !venue->cancelsAllowed(nowNs());
}

void StrategyLink::finish()
{
  if (_hasWay && _began)
  {
    const int64_t endNs = std::max(_onWay.lastToStrategyNs(), nowNs());
    for (;;)
    {
      const int64_t dueNs = _runner.sim().nextDueAfter(_settledNs);
      if (dueNs <= endNs && dueNs <= _onWay.nextNs())
      {
        settleVenue(dueNs);
        continue;
      }
      if (_onWay.empty())
      {
        break;
      }
      if (_onWay.nextIsRequest() && _onWay.nextNs() > endNs)
      {
        _onWay.take();
        continue;
      }
      takeNext();
    }
  }
  _onWay.clear();
  _closed = true;
  for (const auto& [name, exchange] : _exchanges)
  {
    checkClock(exchange, /*atEnd=*/true);
  }
}

void StrategyLink::moveTo(int64_t ns)
{
  if (ns <= nowNs())
  {
    return;
  }
  _runner.advanceClocks(UnixNanos::fromRaw(ns));
  if (_runner._accountRunning)
  {
    _runner.openRecord();
    _runner.closeRecord();
  }
}

void StrategyLink::settleVenue(int64_t ns)
{
  moveTo(ns);
  _runner.sim().settleNow();
  _settledNs = ns;
  if (_runner._accountRunning)
  {
    _runner.closeRecord();
  }
  _runner.tellRefused();
}

void StrategyLink::takeNext()
{
  moveTo(_onWay.nextNs());
  Item item = _onWay.take();
  if (const auto* request = std::get_if<std::unique_ptr<Request>>(&item))
  {
    arrive(**request);
    _runner.sim().settleNow();
    noteSettled();
    if (_runner._accountRunning)
    {
      _runner.closeRecord();
    }
  }
  else if (const auto* report = std::get_if<std::unique_ptr<Report>>(&item))
  {
    deliver(**report);
  }
  else if (auto* book = std::get_if<Book>(&item))
  {
    BookUpdateEvent ev(&_runner._bookMemory);
    ev.update = std::move(book->update);
    ev.seq = book->seq;
    _runner.deliver(ev);
  }
  else
  {
    _runner.deliver(std::get<TradeEvent>(item));
  }
  _runner.tellRefused();
}

// ── Records ─────────────────────────────────────────────────────────

void StrategyLink::sendTrade(const TradeEvent& ev, int64_t recvNs)
{
  Symbol& symbol = symbolOf(ev.trade.symbol);
  const int64_t atNs =
      arrivalOf(symbol, /*isBook=*/false, ev.trade.exchangeTsNs.raw(), recvNs);
  if (symbol.exchange->instant)
  {
    _runner.deliver(ev);
    return;
  }
  _onWay.add(atNs, Item{ev});
}

void StrategyLink::sendBook(BookUpdateEvent& ev, int64_t recvNs)
{
  Symbol& symbol = symbolOf(ev.update.symbol);
  const int64_t atNs =
      arrivalOf(symbol, /*isBook=*/true, ev.update.exchangeTsNs.raw(), recvNs);
  if (symbol.exchange->instant)
  {
    _runner.deliver(ev);
    return;
  }
  _onWay.add(atNs, Item{Book{.update = std::move(ev.update), .seq = ev.seq}});
}

int64_t StrategyLink::arrivalOf(Symbol& symbol, bool isBook, int64_t exchangeNs, int64_t recvNs)
{
  Exchange& exchange = *symbol.exchange;
  ++exchange.records;
  int64_t delayNs = 0;
  int64_t atNs = exchangeNs;
  if (exchange.recorded != nullptr)
  {
    if (recvNs == 0)
    {
      fail("the " + std::string(isBook ? "book" : "trade") + " record of '" + exchange.name +
           "' at " + std::to_string(exchangeNs) +
           " ns does not say when it was received, and its latency model is the one that reads "
           "this from the tape. Use a tape recorded with times of receipt, or a model that draws "
           "the delay");
    }
    delayNs = recvNs - exchangeNs + exchange.recorded->clockOffset();
    exchange.atExchangeTime += recvNs == exchangeNs ? 1 : 0;
    exchange.early += delayNs < 0 ? 1 : 0;
    exchange.smallestDelayNs = std::min(exchange.smallestDelayNs, delayNs);
    checkClock(exchange, /*atEnd=*/false);
    atNs = later(exchangeNs, delayNs);
    if (isBook)
    {
      exchange.lastBookDelayNs = delayNs;
    }
  }
  else if (!exchange.instant)
  {
    // A drawn delay overtakes nothing of its exchange. Recorded times do:
    // trades and books come over connections of their own.
    atNs = std::max(later(exchangeNs, exchange.model->feedDelay()), exchange.lastDataNs);
    exchange.lastDataNs = atNs;
  }
  if (isBook)
  {
    // A book is built from its records one by one.
    atNs = std::max(atNs, symbol.lastBookNs);
    symbol.lastBookNs = atNs;
  }
  exchange.delays.add(atNs - exchangeNs);
  if (exchange.recorded == nullptr)
  {
    exchange.smallestDelayNs = std::min(exchange.smallestDelayNs, atNs - exchangeNs);
  }
  return atNs;
}

void StrategyLink::checkClock(const Exchange& exchange, bool atEnd) const
{
  if (exchange.recorded == nullptr || (!atEnd && exchange.records < kRecordsToJudge))
  {
    return;
  }
  if (2 * exchange.atExchangeTime > exchange.records)
  {
    fail(std::to_string(exchange.atExchangeTime) + " of " + std::to_string(exchange.records) +
         " records of '" + exchange.name +
         "' say they were received at the very time the exchange gave them. That is no time of "
         "receipt: an archive writes the exchange time in its place. Use a latency model that "
         "draws the delay");
  }
  const uint64_t allowed = atEnd ? exchange.records / 100 : exchange.records / 2;
  if (exchange.early > allowed)
  {
    const std::string worst = inMs(-exchange.smallestDelayNs);
    fail(std::to_string(exchange.early) + " of " + std::to_string(exchange.records) +
         " records of '" + exchange.name +
         "' say they were received before the exchange sent them, one by " + worst +
         ". The clock of the recording machine was behind that of the exchange. Give the "
         "RecordedLatency of '" +
         exchange.name + "' a clock_offset larger by " + worst +
         " and by the time a record takes at the least");
  }
}

std::vector<ReceiveStats> StrategyLink::stats() const
{
  std::vector<ReceiveStats> all;
  for (const auto& [name, exchange] : _exchanges)
  {
    all.push_back({.exchange = name,
                   .records = exchange.records,
                   .typicalDelayNs = exchange.delays.quantile(0.5),
                   .worst1PctDelayNs = exchange.delays.quantile(0.99),
                   .smallestDelayNs = exchange.records == 0 ? 0 : exchange.smallestDelayNs,
                   .earlyRecords = exchange.early,
                   .fillsDuringCancel = exchange.fillsDuringCancel});
  }
  return all;
}

// ── Requests, at the strategy ───────────────────────────────────────

OrderEvent StrategyLink::ownEvent(OrderEventStatus status, const Order& order) const
{
  OrderEvent ev;
  ev.status = status;
  ev.order = order;
  ev.exchangeTsNs = _runner._clock.nowNs();
  return ev;
}

void StrategyLink::refuseDuplicate(const Order& order)
{
  OrderEvent ev = ownEvent(OrderEventStatus::REJECTED, order);
  ev.order.createdAt = fromUnixNs(ev.exchangeTsNs);
  ev.rejectReason = kRejectDuplicateOrderId;
  ev.timestamps.rejectedAtNs = ev.exchangeTsNs;
  _runner.hear(ev);
}

void StrategyLink::sayCancelSent(const OwnOrder& own)
{
  OrderEvent ev = ownEvent(OrderEventStatus::PENDING_CANCEL, own.order);
  ev.timestamps = own.timestamps;
  _runner.hear(ev);
}

StrategyLink::OwnOrder* StrategyLink::atWork(OrderId id)
{
  const auto it = _orders.find(id);
  return it != _orders.end() && it->second.isKnown && !it->second.isOver ? &it->second : nullptr;
}

StrategyLink::OwnOrder& StrategyLink::addOwn(const Order& order)
{
  OwnOrder fresh{.order = order};
  fresh.order.createdAt = fromUnixNs(_runner._clock.nowNs());
  fresh.timestamps.submittedAtNs = _runner._clock.nowNs();
  fresh.sentNs = nowNs();
  fresh.use = ++_uses;
  OwnOrder& own = _orders[order.id];
  // What was sent about the order that had the id before still goes first.
  fresh.lastRequestNs = own.lastRequestNs;
  fresh.requestsOnWay = own.requestsOnWay;
  own = std::move(fresh);
  return own;
}

void StrategyLink::dropIfDone(OrderId id)
{
  const auto it = _orders.find(id);
  if (it != _orders.end() && it->second.isOver && it->second.requestsOnWay == 0)
  {
    _orders.erase(it);
  }
}

bool StrategyLink::goesStraight(OrderId id, SymbolId hint)
{
  if (!_hasWay)
  {
    return true;
  }
  if (_orders.contains(id))
  {
    return false;
  }
  const SymbolId symbol = _runner.symbolOfSent(id).value_or(hint);
  return symbol != SymbolId{} && symbolOf(symbol).exchange->instant;
}

int64_t StrategyLink::send(Request&& request, int64_t notBeforeNs)
{
  Symbol& symbol = symbolOf(request.symbol);
  int64_t atNs = std::max({later(nowNs(), symbol.exchange->model->orderDelay()), notBeforeNs,
                           symbol.lastCancelAllNs});
  if (request.kind == Request::Kind::CancelAll)
  {
    atNs = std::max(atNs, symbol.lastRequestNs);
    symbol.lastCancelAllNs = atNs;
  }
  symbol.lastRequestNs = std::max(symbol.lastRequestNs, atNs);
  _onWay.add(atNs, Item{std::make_unique<Request>(std::move(request))});
  return atNs;
}

void StrategyLink::sendAbout(OwnOrder& own, Request&& request)
{
  if (_closed)
  {
    return;
  }
  request.use = own.use;
  own.lastRequestNs = send(std::move(request), own.lastRequestNs);
  ++own.requestsOnWay;
}

void StrategyLink::submitOrder(const Order& order)
{
  if (symbolOf(order.symbol).exchange->instant)
  {
    _runner.sim().submitOrder(order);
    return;
  }
  if (atWork(order.id) != nullptr)
  {
    refuseDuplicate(order);
    return;
  }
  OwnOrder& own = addOwn(order);
  OrderEvent sent = ownEvent(OrderEventStatus::SUBMITTED, own.order);
  sent.timestamps = own.timestamps;
  sendAbout(own, {.kind = Request::Kind::Submit,
                  .id = order.id,
                  .symbol = order.symbol,
                  .order = order,
                  .seq = ++_requests});
  _runner.hear(sent);
}

void StrategyLink::submitOCO(const OCOParams& params)
{
  const Order& first = params.order1;
  const Order& second = params.order2;
  if (symbolOf(first.symbol).exchange->instant)
  {
    _runner.sim().submitOCO(params);
    return;
  }
  if (first.id == second.id || atWork(first.id) != nullptr || atWork(second.id) != nullptr)
  {
    refuseDuplicate(first);
    refuseDuplicate(second);
    return;
  }
  OwnOrder& ownFirst = addOwn(first);
  OwnOrder& ownSecond = addOwn(second);
  OrderEvent sentFirst = ownEvent(OrderEventStatus::SUBMITTED, ownFirst.order);
  sentFirst.timestamps = ownFirst.timestamps;
  OrderEvent sentSecond = ownEvent(OrderEventStatus::SUBMITTED, ownSecond.order);
  sentSecond.timestamps = ownSecond.timestamps;
  ownFirst.lastRequestNs = std::max(ownFirst.lastRequestNs, ownSecond.lastRequestNs);
  sendAbout(ownFirst, {.kind = Request::Kind::Oco,
                       .id = first.id,
                       .symbol = first.symbol,
                       .order = first,
                       .second = second,
                       .seq = ++_requests});
  if (!_closed)
  {
    ownSecond.lastRequestNs = ownFirst.lastRequestNs;
    ++ownSecond.requestsOnWay;
  }
  _runner.hear(sentFirst);
  _runner.hear(sentSecond);
}

void StrategyLink::cancelOrder(OrderId id)
{
  OwnOrder* own = atWork(id);
  if (own == nullptr)
  {
    if (goesStraight(id, SymbolId{}))
    {
      _runner.sim().cancelOrder(id);
    }
    else if (const auto symbol = _runner.symbolOfSent(id); symbol && !_closed)
    {
      // Over, as the strategy knows: no answer, but the exchange counts it.
      send({.kind = Request::Kind::Cancel, .id = id, .symbol = *symbol}, kLongAgo);
    }
    return;
  }
  const uint64_t seq = ++_requests;
  own->waiting.push_back({.isCancel = true, .seq = seq});
  sendAbout(*own, {.kind = Request::Kind::Cancel,
                   .id = id,
                   .symbol = own->order.symbol,
                   .seq = seq});
  sayCancelSent(*own);
}

void StrategyLink::cancelAllOrders(SymbolId symbol)
{
  if (symbolOf(symbol).exchange->instant)
  {
    _runner.sim().cancelAllOrders(symbol);
    return;
  }
  std::vector<OrderId> ids;
  // order: not observable -- the ids are sorted below
  for (const auto& [id, own] : _orders)
  {
    if (own.order.symbol == symbol && own.isKnown && !own.isOver)
    {
      ids.push_back(id);
    }
  }
  if (ids.empty())
  {
    return;
  }
  std::ranges::sort(ids);
  const uint64_t seq = ++_requests;
  for (const OrderId id : ids)
  {
    _orders.at(id).waiting.push_back({.isCancel = true, .seq = seq});
  }
  if (!_closed)
  {
    send({.kind = Request::Kind::CancelAll, .symbol = symbol, .seq = seq}, kLongAgo);
  }
  for (const OrderId id : ids)
  {
    sayCancelSent(_orders.at(id));
  }
}

void StrategyLink::replaceOrder(OrderId id, const Order& newOrder)
{
  OwnOrder* own = atWork(id);
  if (own == nullptr)
  {
    if (goesStraight(id, newOrder.symbol))
    {
      _runner.sim().replaceOrder(id, newOrder);
      return;
    }
    OrderEvent ev = ownEvent(OrderEventStatus::REPLACE_REJECTED, newOrder);
    ev.order.id = id;
    ev.newOrder = newOrder;
    ev.rejectReason = kRejectUnknownOrder;
    _runner.hear(ev);
    return;
  }
  const uint64_t seq = ++_requests;
  OrderEvent sent = ownEvent(OrderEventStatus::REPLACE_SUBMITTED, own->order);
  sent.newOrder = newOrder;
  sent.timestamps = own->timestamps;
  own->waiting.push_back(
      {.isCancel = false, .seq = seq, .newOrder = newOrder, .knownFills = own->knownFills});
  sendAbout(*own, {.kind = Request::Kind::Replace,
                   .id = id,
                   .symbol = own->order.symbol,
                   .order = newOrder,
                   .knownFills = own->knownFills,
                   .seq = seq});
  _runner.hear(sent);
}

std::optional<Order> StrategyLink::orderAsRequested(OrderId id) const
{
  const auto it = _orders.find(id);
  if (it == _orders.end())
  {
    // Of an instant exchange, or none.
    const auto order = _runner.sim().orderAsRequested(id);
    const bool isInstant = order && (!_hasWay || [&]
                                     {
                                       const auto symbol = _symbols.find(order->symbol);
                                       return symbol != _symbols.end() &&
                                              symbol->second.exchange->instant; }());
    return isInstant ? order : std::nullopt;
  }
  const OwnOrder& own = it->second;
  if (!own.isKnown || own.isOver)
  {
    return std::nullopt;
  }
  const auto change = std::ranges::find(own.waiting.rbegin(), own.waiting.rend(), false,
                                        &Waiting::isCancel);
  if (change == own.waiting.rend())
  {
    return own.order;
  }
  Order order = change->newOrder;
  order.filledQuantity = own.knownFills - change->knownFills;
  return order;
}

// ── Requests, at the exchange ───────────────────────────────────────

void StrategyLink::arrive(const Request& request)
{
  struct Arriving
  {
    const Request*& slot;
    ~Arriving() { slot = nullptr; }
  };
  _arriving = &request;
  const Arriving arriving{_arriving};
  SimulatedExecutor& venue = _runner.sim();
  switch (request.kind)
  {
    case Request::Kind::Submit:
      venue.submitOrder(request.order);
      break;
    case Request::Kind::Oco:
      venue.submitOCO({.order1 = request.order, .order2 = request.second});
      noteArrived(request.second.id);
      break;
    case Request::Kind::CancelAll:
      venue.cancelAllOrders(request.symbol);
      return;
    case Request::Kind::Cancel:
    case Request::Kind::Replace:
      if (!arriveLate(request))
      {
        _unanswered.push_back(request);
        return;
      }
      break;
  }
  if (request.use != 0)
  {
    noteArrived(request.id);
  }
}

void StrategyLink::noteArrived(OrderId id)
{
  if (const auto it = _orders.find(id); it != _orders.end())
  {
    --it->second.requestsOnWay;
    dropIfDone(id);
  }
}

bool StrategyLink::arriveLate(const Request& request)
{
  const bool isCancel = request.kind == Request::Kind::Cancel;
  const auto it = _orders.find(request.id);
  if (it == _orders.end() || request.use == 0)
  {
    if (isVenueDeaf())
    {
      return false;
    }
    _runner.sim().countLate(RateLimitPolicy::ActionKind::Cancel);
    return true;
  }
  OwnOrder& own = it->second;
  // The id has gone to another order since: this one was over long ago.
  const bool isOfBefore = own.use != request.use;
  if (!isOfBefore && !own.end)
  {
    if (isCancel)
    {
      _runner.sim().cancelOrder(request.id);
    }
    else
    {
      _runner.sim().replaceAsOf(request.id, request.order, own.fills - request.knownFills);
    }
    return true;
  }
  if (isVenueDeaf())
  {
    return false;
  }
  _runner.sim().countLate(isCancel ? RateLimitPolicy::ActionKind::Cancel
                                   : RateLimitPolicy::ActionKind::Replace);
  if (isCancel && (isOfBefore || own.isOver))
  {
    // The strategy has heard of the end, which answers a cancel.
    return true;
  }
  OrderEvent late = ownEvent(
      isCancel ? OrderEventStatus::REJECTED : OrderEventStatus::REPLACE_REJECTED,
      isOfBefore ? request.order : own.end->order);
  if (!isOfBefore)
  {
    late.timestamps = own.end->timestamps;
  }
  const bool isFilled = !isOfBefore && own.end->status == OrderEventStatus::FILLED;
  if (isCancel)
  {
    late.rejectReason = isFilled ? "late_cancel_after_fill"
                                 : std::string{kCancelRejectedPrefix} + kRejectUnknownOrder;
  }
  else
  {
    late.newOrder = request.order;
    late.rejectReason = isFilled ? "late_replace_after_fill" : kRejectUnknownOrder;
  }
  sendReport(late, isOfBefore ? nullptr : &own, /*isEnd=*/false);
  return true;
}

// ── Reports ─────────────────────────────────────────────────────────

bool StrategyLink::endsOrder(const OrderEvent& ev, const OwnOrder& own)
{
  if (!isTerminalStatus(ev.status) || ev.status == OrderEventStatus::REPLACED ||
      ev.isRefusedCancel())
  {
    return false;
  }
  // Of an order the exchange has taken, these refuse another request.
  const bool isOfRequest = ev.status == OrderEventStatus::REJECTED_RATE_LIMIT ||
                           (ev.status == OrderEventStatus::REJECTED &&
                            ev.rejectReason == kRejectDuplicateOrderId);
  return !(own.isTaken && isOfRequest);
}

void StrategyLink::report(const OrderEvent& ev)
{
  if (!_hasWay || symbolOf(ev.order.symbol).exchange->instant)
  {
    _runner.hear(ev);
    return;
  }
  auto it = _orders.find(ev.order.id);
  if (it == _orders.end() || (it->second.isOver && it->second.end))
  {
    const bool isAtWork = ev.status == OrderEventStatus::SUBMITTED ||
                          ev.status == OrderEventStatus::ACCEPTED ||
                          ev.status == OrderEventStatus::PENDING_TRIGGER ||
                          ev.status == OrderEventStatus::TRIGGERED ||
                          ev.status == OrderEventStatus::PARTIALLY_FILLED;
    if (!isAtWork || ev.order.id == 0)
    {
      sendReport(ev, it == _orders.end() ? nullptr : &it->second, /*isEnd=*/false);
      return;
    }
    // Sent by another than the strategy, which has yet to hear of it.
    OwnOrder& other = addOwn(ev.order);
    other.isSent = false;
    other.isKnown = false;
    other.isTaken = true;
    it = _orders.find(ev.order.id);
  }

  OwnOrder& own = it->second;
  const bool isEnd = endsOrder(ev, own);
  if (ev.status == OrderEventStatus::PARTIALLY_FILLED || ev.status == OrderEventStatus::FILLED)
  {
    own.fills += ev.fillQty;
    if (std::ranges::contains(own.waiting, true, &Waiting::isCancel))
    {
      ++symbolOf(ev.order.symbol).exchange->fillsDuringCancel;
    }
  }
  if (isEnd)
  {
    own.end = ev;
  }
  if (own.isSent)
  {
    if (ev.status == OrderEventStatus::SUBMITTED)
    {
      own.isTaken = true;
      return;
    }
    if (ev.status == OrderEventStatus::REPLACE_SUBMITTED ||
        (ev.status == OrderEventStatus::PENDING_CANCEL &&
         std::ranges::contains(own.waiting, true, &Waiting::isCancel)))
    {
      // The strategy has been told so when it sent the request.
      return;
    }
  }
  sendReport(ev, &own, isEnd);
}

void StrategyLink::sendReport(const OrderEvent& ev, const OwnOrder* own, bool isEnd)
{
  Exchange& exchange = *symbolOf(ev.order.symbol).exchange;
  auto report = std::make_unique<Report>(Report{.event = ev, .isEnd = isEnd});
  if (own != nullptr)
  {
    report->use = own->use;
    if (own->isSent)
    {
      const UnixNanos sentAt = UnixNanos::fromRaw(own->sentNs);
      report->event.timestamps.submittedAtNs = sentAt;
      report->event.order.createdAt = fromUnixNs(sentAt);
    }
  }
  if (_arriving != nullptr)
  {
    report->request = _arriving->seq;
  }
  int64_t delayNs = exchange.lastReportDelayNs;
  if (exchange.recorded != nullptr)
  {
    if (!exchange.lastBookDelayNs)
    {
      fail("a report of '" + exchange.name +
           "' takes as long as its last book did, and the tape has no book of it before " +
           std::to_string(nowNs()) +
           " ns. Record the books with the trades, or use a model that draws the delay");
    }
    delayNs = *exchange.lastBookDelayNs;
  }
  else if (!isEstimate(ev.status))
  {
    delayNs = exchange.model->fillDelay();
  }
  if (isEstimate(ev.status))
  {
    // Nothing waits for it: one for each record would hold up the reports.
    exchange.lastEstimateNs =
        std::max({later(nowNs(), delayNs), exchange.lastReportNs, exchange.lastEstimateNs});
    _onWay.add(exchange.lastEstimateNs, Item{std::move(report)});
    return;
  }
  exchange.lastReportDelayNs = delayNs;
  exchange.lastReportNs = std::max(later(nowNs(), delayNs), exchange.lastReportNs);
  _onWay.add(exchange.lastReportNs, Item{std::move(report)});
}

void StrategyLink::dropAnswered(OwnOrder& own, const Report& report)
{
  const OrderEvent& ev = report.event;
  const bool isOfAny = ev.status == OrderEventStatus::REJECTED_RATE_LIMIT;
  const bool isOfCancel = ev.status == OrderEventStatus::REJECTED;
  const auto find = [&](auto&& matches)
  {
    return std::ranges::find_if(own.waiting, [&](const Waiting& waiting)
                                { return (isOfAny || waiting.isCancel == isOfCancel) &&
                                         matches(waiting); });
  };
  auto it = find([&](const Waiting& waiting)
                 { return report.request != 0 && waiting.seq == report.request; });
  if (it == own.waiting.end() && !isOfAny && !isOfCancel)
  {
    it = find([&](const Waiting& waiting)
              { return waiting.newOrder.price == ev.newOrder.price &&
                       waiting.newOrder.triggerPrice == ev.newOrder.triggerPrice &&
                       waiting.newOrder.quantity == ev.newOrder.quantity; });
  }
  if (it == own.waiting.end())
  {
    it = find([](const Waiting&)
              { return true; });
  }
  if (it != own.waiting.end())
  {
    own.waiting.erase(it);
  }
}

void StrategyLink::hearOf(OwnOrder& own, const Report& report)
{
  const OrderEvent& ev = report.event;
  own.isKnown = true;
  own.timestamps = ev.timestamps;
  switch (ev.status)
  {
    case OrderEventStatus::PARTIALLY_FILLED:
    case OrderEventStatus::FILLED:
      own.knownFills += ev.fillQty;
      own.order = ev.order;
      break;
    case OrderEventStatus::REPLACED:
      own.order = ev.newOrder;
      dropAnswered(own, report);
      break;
    case OrderEventStatus::REPLACE_REJECTED:
      dropAnswered(own, report);
      break;
    case OrderEventStatus::REJECTED:
    case OrderEventStatus::REJECTED_RATE_LIMIT:
      if (!report.isEnd)
      {
        dropAnswered(own, report);
      }
      break;
    case OrderEventStatus::TRAILING_UPDATED:
      own.order.triggerPrice = ev.newTrailingPrice;
      break;
    case OrderEventStatus::SUBMITTED:
    case OrderEventStatus::ACCEPTED:
    case OrderEventStatus::PENDING_TRIGGER:
    case OrderEventStatus::TRIGGERED:
      own.order = ev.order;
      break;
    default:
      break;
  }
  if (report.isEnd)
  {
    own.isOver = true;
    own.waiting.clear();
  }
}

void StrategyLink::deliver(const Report& report)
{
  const OrderId id = report.event.order.id;
  const auto it = _orders.find(id);
  const bool isOfIt = it != _orders.end() && it->second.use == report.use;
  if (isEstimate(report.event.status) && (!isOfIt || it->second.isOver))
  {
    return;
  }
  if (isOfIt)
  {
    hearOf(it->second, report);
  }
  _runner.hear(report.event);
  dropIfDone(id);
}

}  // namespace lrvx
