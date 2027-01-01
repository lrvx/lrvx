// One instrument on three exchanges: the best price over all of them, one position, and an order
// sent where the price is best.
//
//   cmake -B build -DLRVX_BUILD_DEMO=ON -DCMAKE_BUILD_TYPE=Release
//   cmake --build build --target cpp_multi_exchange
//   ./build/demo/cpp_multi_exchange

#include "lrvx/book/composite_book_matrix.h"
#include "lrvx/engine/symbol_registry.h"
#include "lrvx/execution/abstract_execution_listener.h"
#include "lrvx/execution/abstract_executor.h"
#include "lrvx/execution/order_router.h"
#include "lrvx/position/aggregated_position_tracker.h"

#include <array>
#include <iostream>
#include <memory>
#include <memory_resource>
#include <string>
#include <utility>

using namespace lrvx;

// --8<-- [start:instrument]
// The id an instrument has in the classes that look at all exchanges: the first symbol of the
// group it was mapped in. A symbol that was not mapped stands for itself.
SymbolId instrumentOf(const SymbolRegistry& registry, SymbolId symbol)
{
  const auto group = registry.getEquivalentSymbols(symbol);
  return group.empty() ? symbol : group[0];
}

// The way back: the symbol an exchange has for the instrument, 0 if it does not have it.
SymbolId symbolOn(const SymbolRegistry& registry, ExchangeId exchange, SymbolId instrument)
{
  if (registry.getExchangeForSymbol(instrument) == exchange)
  {
    return instrument;
  }
  return registry.getEquivalentOnExchange(instrument, exchange);
}
// --8<-- [end:instrument]

// --8<-- [start:books]
// Takes the books as the connectors publish them, each under its exchange's own symbol, and gives
// them to the matrix under the instrument's id.
class InstrumentBooks : public IMarketDataSubscriber
{
 public:
  InstrumentBooks(const SymbolRegistry& registry, CompositeBookMatrix<4>& matrix)
      : _registry(registry), _matrix(matrix)
  {
  }

  SubscriberId id() const override { return 1; }

  void onBookUpdate(const BookUpdateEvent& ev) override
  {
    _event.update = ev.update;
    _event.update.symbol = instrumentOf(_registry, ev.update.symbol);
    _event.sourceExchange = ev.sourceExchange;
    _event.recvNs = ev.recvNs;
    _matrix.onBookUpdate(_event);
  }

 private:
  const SymbolRegistry& _registry;
  CompositeBookMatrix<4>& _matrix;
  BookUpdateEvent _event{std::pmr::get_default_resource()};  // keeps its memory between updates
};
// --8<-- [end:books]

// --8<-- [start:positions]
// Books the fills of every exchange under the instrument's id. A sell is a negative quantity.
class InstrumentFills : public IOrderExecutionListener
{
 public:
  InstrumentFills(const SymbolRegistry& registry, AggregatedPositionTracker<4>& positions)
      : IOrderExecutionListener(/*id=*/2), _registry(registry), _positions(positions)
  {
  }

  void onOrderPartiallyFilled(const Order& order, Quantity quantity, Price price) override
  {
    onFill(order, quantity, price);
  }

  void onOrderFilled(const Order& order, Quantity quantity, Price price) override
  {
    onFill(order, quantity, price);
  }

 private:
  void onFill(const Order& order, Quantity quantity, Price price)
  {
    _positions.onFill(_registry.getExchangeForSymbol(order.symbol),
                      instrumentOf(_registry, order.symbol),
                      order.side == Side::BUY ? quantity : Quantity{} - quantity, price);
  }

  const SymbolRegistry& _registry;
  AggregatedPositionTracker<4>& _positions;
};
// --8<-- [end:positions]

// --8<-- [start:orders]
// The router's way to one exchange: an order for the instrument leaves with the exchange's own
// symbol.
class ExchangeOrders : public IRoutableExecutor
{
 public:
  ExchangeOrders(const SymbolRegistry& registry, ExchangeId exchange, IOrderExecutor& executor)
      : _registry(registry), _exchange(exchange), _executor(executor)
  {
  }

  bool submit(SymbolId instrument, Side side, Price price, Quantity quantity,
              OrderId orderId) override
  {
    const SymbolId symbol = symbolOn(_registry, _exchange, instrument);
    if (symbol == 0)
    {
      return false;  // the exchange does not have it: the router may try another one
    }
    Order order;
    order.id = orderId;
    order.symbol = symbol;
    order.side = side;
    order.type = OrderType::LIMIT;
    order.price = price;
    order.quantity = quantity;
    _executor.submitOrder(order);
    return true;
  }

  bool cancel(OrderId orderId) override
  {
    _executor.cancelOrder(orderId);
    return true;
  }

 private:
  const SymbolRegistry& _registry;
  ExchangeId _exchange;
  IOrderExecutor& _executor;
};
// --8<-- [end:orders]

// Stands for the executor of a connector: fills every order at once, at the price it is told.
class PaperExchange : public IOrderExecutor
{
 public:
  PaperExchange(std::string name, const SymbolRegistry& registry, IOrderExecutionListener& listener,
                Price fillPrice)
      : _name(std::move(name)), _registry(registry), _listener(listener), _fillPrice(fillPrice)
  {
  }

  void submitOrder(const Order& order) override
  {
    std::cout << _name << ": " << (order.side == Side::BUY ? "buy " : "sell ")
              << order.quantity.toDouble() << " "
              << _registry.getSymbolName(order.symbol).second << " at " << _fillPrice.toDouble()
              << "\n";
    _listener.onOrderFilled(order, order.quantity, _fillPrice);
  }

 private:
  std::string _name;
  const SymbolRegistry& _registry;
  IOrderExecutionListener& _listener;
  Price _fillPrice;
};

// A book of one level, as the connector of `exchange` publishes it.
void publishBook(IMarketDataSubscriber& subscriber, ExchangeId exchange, SymbolId symbol,
                 double bid, double ask)
{
  BookUpdateEvent ev(std::pmr::get_default_resource());
  ev.update.symbol = symbol;
  ev.update.type = BookUpdateType::SNAPSHOT;
  ev.update.bids.emplace_back(Price::fromDouble(bid), Quantity::fromDouble(1.0));
  ev.update.asks.emplace_back(Price::fromDouble(ask), Quantity::fromDouble(1.0));
  ev.sourceExchange = exchange;
  subscriber.onBookUpdate(ev);
}

int main()
{
  // --8<-- [start:registry]
  SymbolRegistry registry;

  const ExchangeId binance = registry.registerExchange("Binance");
  const ExchangeId bybit = registry.registerExchange("Bybit");
  const ExchangeId kraken = registry.registerExchange("Kraken");

  // Each exchange has its own symbol, with its own id: the connectors work with these.
  const SymbolId btcBinance = registry.registerSymbol(binance, "BTCUSDT");
  const SymbolId btcBybit = registry.registerSymbol(bybit, "BTCUSDT");
  const SymbolId btcKraken = registry.registerSymbol(kraken, "XBTUSDT");

  // They are one instrument.
  const std::array<SymbolId, 3> btcSymbols = {btcBinance, btcBybit, btcKraken};
  registry.mapEquivalentSymbols(btcSymbols);
  const SymbolId btc = instrumentOf(registry, btcBinance);  // the same for all three
  // --8<-- [end:registry]

  auto matrix = std::make_unique<CompositeBookMatrix<4>>();
  InstrumentBooks books(registry, *matrix);
  publishBook(books, binance, btcBinance, 50000.0, 50010.0);
  publishBook(books, bybit, btcBybit, 50100.0, 50110.0);
  publishBook(books, kraken, btcKraken, 49900.0, 49910.0);

  // --8<-- [start:quotes]
  const auto bid = matrix->bestBid(btc);
  const auto ask = matrix->bestAsk(btc);
  if (bid.valid && ask.valid)
  {
    std::cout << "Best bid: " << Price::fromRaw(bid.priceRaw).toDouble() << " on "
              << registry.getExchange(bid.exchange)->nameView() << "\n"
              << "Best ask: " << Price::fromRaw(ask.priceRaw).toDouble() << " on "
              << registry.getExchange(ask.exchange)->nameView() << "\n";
  }
  if (matrix->hasArbitrageOpportunity(btc))
  {
    std::cout << "Arbitrage: " << Price::fromRaw(bid.priceRaw - ask.priceRaw).toDouble() << "\n";
  }
  // --8<-- [end:quotes]

  auto positions = std::make_unique<AggregatedPositionTracker<4>>();
  InstrumentFills fills(registry, *positions);
  PaperExchange binanceExecutor("Binance", registry, fills, Price::fromDouble(50010.0));
  PaperExchange bybitExecutor("Bybit", registry, fills, Price::fromDouble(50100.0));
  PaperExchange krakenExecutor("Kraken", registry, fills, Price::fromDouble(49910.0));

  // --8<-- [start:router]
  ExchangeOrders toBinance(registry, binance, binanceExecutor);
  ExchangeOrders toBybit(registry, bybit, bybitExecutor);
  ExchangeOrders toKraken(registry, kraken, krakenExecutor);

  OrderRouter<4> router;
  router.registerExecutor(binance, &toBinance);
  router.registerExecutor(bybit, &toBybit);
  router.registerExecutor(kraken, &toKraken);
  router.setCompositeBook(matrix.get());
  router.setRoutingStrategy(RoutingStrategy::BestPrice);
  router.setFailoverPolicy(FailoverPolicy::FailoverToBest);

  // A buy goes where the ask is lowest, a sell where the bid is highest.
  ExchangeId routedTo = InvalidExchangeId;
  const RoutingError err = router.route(btc, Side::BUY, Price::fromDouble(50020.0),
                                        Quantity::fromDouble(1.0), /*orderId=*/1, &routedTo);
  if (err != RoutingError::Success)
  {
    std::cerr << "the order was not sent\n";
    return 1;
  }

  // Or name the exchange yourself.
  router.routeTo(bybit, btc, Side::SELL, Price::fromDouble(50100.0), Quantity::fromDouble(0.3),
                 /*orderId=*/2);
  // --8<-- [end:router]

  // --8<-- [start:total]
  const auto onKraken = positions->position(kraken, btc);
  const auto total = positions->totalPosition(btc);
  const Volume pnl = positions->unrealizedPnl(btc, Price::fromDouble(50200.0));
  std::cout << "Position on Kraken: " << onKraken.quantity.toDouble() << "\n"
            << "Position on all exchanges: " << total.quantity.toDouble() << "\n"
            << "PnL at 50200: " << pnl.toDouble() << "\n";
  // --8<-- [end:total]

  // An instrument of one exchange is in no group and goes the same way, under its own symbol.
  const SymbolId mnt = instrumentOf(registry, registry.registerSymbol(bybit, "MNTUSDT"));
  PaperExchange mntExecutor("Bybit", registry, fills, Price::fromDouble(1.25));
  ExchangeOrders mntOrders(registry, bybit, mntExecutor);
  const auto buyMnt = [&](ExchangeOrders& orders)
  {
    return orders.submit(mnt, Side::BUY, Price::fromDouble(1.25), Quantity::fromDouble(2.0),
                         /*orderId=*/3);
  };
  if (buyMnt(mntOrders) && !buyMnt(toKraken))
  {
    std::cout << "Kraken does not have MNTUSDT\n";
  }
  return 0;
}
