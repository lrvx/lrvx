# Trade on Hyperliquid from C++

!!! info "C++ only"
    Everything on this page lives in the connectors library (`-DLRVX_BUILD_CONNECTORS=ON`, link `lrvx::connectors`). The headers are under `connectors/include/lrvx-connectors/hyperliquid/`. Their comments are the reference; this page shows how the pieces fit together. [Connectors](../explanation/connectors.md#hyperliquid-executor) explains the design.

The Hyperliquid connector is built in layers. Use the top one when it does what you need and drop to a lower one when it does not.

| Layer | Header | What it does |
|---|---|---|
| Order executor | `hyperliquid_order_executor.h` | Engine `Order` in, `OrderEvent` out: orders, batches, cancels, modify, TP/SL, trailing stop, TWAP, leverage, isolated margin, dead man's switch |
| User stream | `hyperliquid_user_stream.h` | The account's private websocket feeds turned into order events, with a fill watermark that survives reconnects and restarts |
| Order ledger | `hyperliquid_order_ledger.h` | Shared by the two above so a fill reported by both is published once |
| Info client | `hl_info_client.h`, `hl_info_requests_{account,market,misc}.h` | Every request of the `/info` endpoint as a typed struct with a typed answer |
| Exchange client | `hl_exchange_client.h`, `hl_actions.h`, `hl_exchange_types.h` | Every action of the `/exchange` endpoint, signed and sent |
| Signer | `hl_signer.h`, `hl_crypto.h` | `ISigner`: in-process signing (`makeLocalSigner`) or the `hl_signerd` daemon (`makeDaemonSigner`) |
| Websocket client | `hl_ws_client.h`, `hl_ws_subscriptions.h`, `hl_ws_types.h` | 28 typed subscriptions, raw subscriptions, and the post channel as a transport |

`connectors/tests/integration_test_hyperliquid_testnet.cpp` runs most of this against the venue's testnet and is a good second source of examples. It runs only when `LRVX_HL_TESTNET_ENV` names a file with `HL_TESTNET_PRIVATE_KEY` and `HL_TESTNET_ADDRESS`.

## Connect to mainnet or testnet

The clients take a transport, a base URL and, for the exchange client, a signer and the network. `hl_info_client.h` holds the four endpoints: `kMainnetApiUrl`, `kTestnetApiUrl`, `kMainnetWsUrl`, `kTestnetWsUrl`.

```cpp
#include "lrvx-connectors/hyperliquid/hl_exchange_client.h"
#include "lrvx-connectors/hyperliquid/hl_info_client.h"
#include "lrvx-connectors/hyperliquid/hl_signer.h"
#include "lrvx-connectors/hyperliquid/hl_ws_client.h"
#include "lrvx-connectors/net/curl_transport.h"
#include "lrvx-connectors/net/ix_websocket_client.h"

#include <lrvx/log/console_logger.h>

#include <chrono>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>

using namespace lrvx;

struct HlClients
{
  bool mainnet{false};
  std::shared_ptr<ILogger> logger;
  std::shared_ptr<hl::ISigner> signer;
  std::shared_ptr<hl::InfoClient> info;
  std::shared_ptr<hl::ExchangeClient> exchange;
  std::shared_ptr<hl::WsClient> ws;
};

HlClients connectHyperliquid(bool mainnet, std::string_view privateKeyHex)
{
  const std::string_view api = mainnet ? hl::kMainnetApiUrl : hl::kTestnetApiUrl;
  const std::string_view wsUrl = mainnet ? hl::kMainnetWsUrl : hl::kTestnetWsUrl;
  const std::string origin =
      mainnet ? "https://app.hyperliquid.xyz" : "https://app.hyperliquid-testnet.xyz";

  HlClients c;
  c.mainnet = mainnet;
  c.logger = std::make_shared<ConsoleLogger>();
  c.signer = hl::makeLocalSigner(privateKeyHex);
  if (!c.signer)
  {
    throw std::invalid_argument("not a usable secp256k1 private key");
  }

  auto https = std::make_shared<CurlTransport>();
  c.info = std::make_shared<hl::InfoClient>(https, api);
  c.exchange = std::make_shared<hl::ExchangeClient>(https, api, c.signer, mainnet);

  // Ping interval 0: WsClient sends the venue's own {"method":"ping"} itself.
  auto socket = std::make_unique<IxWebSocketClient>(std::string{wsUrl}, origin,
                                                    /*reconnectDelayMs=*/2000, c.logger.get(),
                                                    /*pingIntervalSec=*/0);
  c.ws = std::make_shared<hl::WsClient>(std::move(socket), c.logger);
  return c;
}

// Starts the socket and waits until it is open.
bool openSocket(hl::WsClient& ws, std::chrono::seconds timeout)
{
  ws.start();
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!ws.connected() && std::chrono::steady_clock::now() < deadline)
  {
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
  }
  return ws.connected();
}
```

- The network is part of what is signed. An `ExchangeClient` built with `isMainnet = false` signs for testnet, and the venue does not accept that signature on mainnet, or the other way round. Point the URL and the flag at the same network.
- `CurlTransport` is asynchronous: a request returns at once and the answer arrives on the transport's sender thread. Both clients can share one transport.
- `makeLocalSigner` returns `nullptr` for text that is not 32 bytes of hex or not a valid key. Wipe the buffer you read the key into once the signer exists.
- `WsClient::start()` opens the socket. Subscriptions made before that are sent when it opens, and every live subscription is sent again after a reconnect, so subscribe once.

## Read any info request

Each request type of the `/info` endpoint is a struct in `hl::info` that names the type its answer decodes into. `call()` waits for the answer (10 s by default); `send()` returns at once and hands the answer to a callback on the transport's thread. Both give an `hl::Result<T>`: test it with `if (!r)` and read `r.error`, which holds the venue's text, the transport's error or the path of the field that did not decode.

The requests come in three headers, one per group. One example from each:

```cpp
#include "lrvx-connectors/hyperliquid/hl_info_requests_account.h"
#include "lrvx-connectors/hyperliquid/hl_info_requests_market.h"
#include "lrvx-connectors/hyperliquid/hl_info_requests_misc.h"

#include <iostream>

void readInfo(hl::InfoClient& info, const std::string& account)
{
  // Account group: positions and margin on the first perp dex.
  hl::Result<hl::ClearinghouseState> state =
      info.call(hl::info::ClearinghouseState{.user = account});
  if (!state)
  {
    std::cerr << "clearinghouseState: " << state.error << "\n";
    return;
  }
  for (const hl::AssetPosition& p : state.value.assetPositions)
  {
    std::cout << p.position.coin << " " << p.position.szi.text() << " at "
              << p.position.entryPx.text() << "\n";
  }

  // Market group: a book snapshot, aggregated to 5 significant figures. The
  // answer is optional because the venue answers null for a coin without a book.
  auto book = info.call(hl::info::L2Book{.coin = "BTC", .nSigFigs = 5});
  if (book && book.value && !book.value->bids().empty())
  {
    std::optional<Price> bestBid = book.value->bids().front().px.price();
    std::cout << "best bid " << book.value->bids().front().px.text() << "\n";
    (void)bestBid;
  }

  // Misc group, asynchronously: the callback runs on the transport's thread.
  info.send(hl::info::Portfolio{.user = account},
            [](hl::Result<hl::Portfolio> portfolio)
            {
              if (!portfolio)
              {
                return;
              }
              for (const auto& [period, history] : portfolio.value)
              {
                std::cout << period << " volume " << history.vlm.text() << "\n";
              }
            });
}
```

- Numbers arrive as `hl::Decimal`, the venue's text. `.price()`, `.quantity()` and `.volume()` convert exactly and give `nullopt` for a value that does not fit; `.number()` gives a double.
- `user` is always the address of the account itself: the master account, a subaccount or a vault. Asked with the address of an API wallet the venue answers with an empty result, not an error.
- `call()` must not run on the transport's own callback thread, where the answer could never arrive. Inside a callback of the same transport, use `send()`.
- Every request carries its rate-limit `weight` and its wire `type`. `hl::info::AccountRequests`, `MarketRequests` and `MiscRequests` are tuples listing every request of each group. `sendRaw()` / `callRaw()` post a body as is for anything not typed.

## Place, modify, cancel and batch orders

`HyperliquidOrderExecutorT` turns engine orders into Hyperliquid actions and publishes the outcome on an `OrderExecutionBus`. The constructor for new code takes the two clients ready made, so the program decides the transport and the signer. It reads the venue's asset maps through `info` before it returns, waiting up to 15 s for all of them.

```cpp
#include "lrvx-connectors/hyperliquid/hyperliquid_order_executor.h"

#include <lrvx/engine/symbol_registry.h>
#include <lrvx/execution/bus/order_execution_bus.h>
#include <lrvx/execution/order_tracker.h>

#include <chrono>

SymbolId registerCoin(SymbolRegistry& registry, const std::string& coin)
{
  SymbolInfo info;
  info.exchange = "hyperliquid";
  // "BTC": a perp of the first dex. "xyz:XYZ100": a builder-dex perp.
  // "PURR/USDC", "@107" or "HYPE/USDC": a spot pair.
  info.symbol = coin;
  info.type = coin.find('/') != std::string::npos || coin.starts_with("@")
                  ? InstrumentType::Spot
                  : InstrumentType::Future;
  return registry.registerSymbol(info);
}

std::unique_ptr<HyperliquidOrderExecutor> makeExecutor(
    const HlClients& c, SymbolRegistry& registry, OrderTracker& tracker, OrderExecutionBus& bus,
    std::shared_ptr<HyperliquidOrderLedger> ledger)
{
  HyperliquidExecutorOptions options;
  options.ledger = std::move(ledger);
  options.expiresAfter = std::chrono::seconds{5};
  options.assetClasses = HyperliquidAssetClasses::all();  // default: first-dex perps only
  auto executor = std::make_unique<HyperliquidOrderExecutor>(c.exchange, c.info, &registry,
                                                             &tracker, c.logger, std::move(options));
  executor->setOrderBus(&bus);
  if (!executor->assetsLoaded())
  {
    c.logger->warn("Hyperliquid asset map not loaded yet: orders are refused until it is");
  }
  return executor;
}
```

Subscribe your `IOrderExecutionListener` to the bus and call `bus.start()` before the first order. `HyperliquidExecutorOptions` also takes `vaultAddress` (trade a vault or subaccount; empty trades the account the signer acts for, which for an API wallet is its master account), `builder` (a builder fee on every `order` action), `priorityRate`, `fastCancel` (on by default) and, for the policy variants, `rateLimit` and `timeout`. With `expiresAfter` set, every action carries an expiry and the venue refuses one that waited longer, instead of executing it late. Set `accountAddress` to the account the signer trades for (an API wallet's master account): the executor then asks the venue about its own orders where its answers leave a gap, `orderStatus` for an order whose answer was lost and `openOrders` for the new oid of a modified order.

`assetClasses` picks what the executor trades, and each class enabled costs a request at construction (two for builder-dex perps). The registry entry's `symbol` says which class an order is for:

| Class | `HyperliquidAssetClasses` member | Symbol | Asset number |
|---|---|---|---|
| Perp of the first dex | `perp` (on by default) | the coin as `meta` names it: `BTC`, `kPEPE` | its index in `meta` |
| Perp of a builder-deployed dex | `builderPerp` | the coin with its dex prefix, as the dex names it: `xyz:XYZ100` | 100000 + 10000 x the dex's index in `perpDexs` + the coin's index in its dex |
| Spot pair | `spot` | the pair's coin as `spotMeta` names it (`PURR/USDC`, `@107`) or `BASE/QUOTE` in token names (`HYPE/USDC`) | 10000 + the pair's `index` |

A `BASE/QUOTE` spelling that names more than one pair is refused; use the pair's coin. A symbol of a class you did not enable is refused without a request. `assetsLoaded(HyperliquidAssetClass::Spot)` and `assetLoadError(...)` tell you about one class: each loads and fails on its own, and a class that failed is fetched again, at most every 2 s, by the next call that names one of its symbols.

```cpp
void tradeBtc(HyperliquidOrderExecutor& executor, hl::InfoClient& info, SymbolId btc)
{
  Order bid;
  bid.id = 1001;
  bid.symbol = btc;
  bid.side = Side::BUY;
  bid.type = OrderType::LIMIT;
  bid.price = Price::fromDouble(60000.0);
  bid.quantity = Quantity::fromDouble(0.001);
  bid.flags.postOnly = 1;  // Alo
  executor.submitOrder(bid);

  // Hyperliquid has no market order: MARKET is an IOC limit at order.price.
  auto mids = info.call(hl::info::AllMids{});
  if (mids)
  {
    if (auto it = mids.value.find("BTC"); it != mids.value.end())
    {
      if (std::optional<Price> mid = it->second.price())
      {
        Order buy;
        buy.id = 1002;
        buy.symbol = btc;
        buy.side = Side::BUY;
        buy.type = OrderType::MARKET;
        buy.quantity = Quantity::fromDouble(0.001);
        buy.price = marketPriceWithSlippage(*mid, Side::BUY, 0.05);
        executor.submitOrder(buy);
      }
    }
  }

  // Several orders in one signed action, one request.
  std::vector<Order> ladder;
  for (int i = 0; i < 3; ++i)
  {
    Order o = bid;
    o.id = 2000 + i;
    o.price = Price::fromDouble(59000.0 - 100.0 * i);
    ladder.push_back(o);
  }
  executor.submitOrders(ladder);

  // A modify. The replacement can keep the id of the order or, as here, take a new one.
  Order moved = bid;
  moved.id = 1003;
  moved.price = Price::fromDouble(59900.0);
  executor.replaceOrder(1001, moved);

  executor.cancelOrder(1003);
  std::vector<OrderId> ids{2000, 2001, 2002};
  executor.cancelOrders(ids);

  executor.setLeverage(btc, 5, /*isCross=*/false,
                       [](bool ok, const std::string& detail)
                       {
                         if (!ok)
                         {
                           std::cerr << "leverage: " << detail << "\n";
                         }
                       });
  executor.updateIsolatedMargin(btc, Volume::fromDouble(10.0));
  executor.placePosTpsl(btc, /*positionSide=*/Side::BUY, /*slTrigger=*/Price::fromDouble(55000.0),
                        /*tpTrigger=*/Price::fromDouble(70000.0), Quantity::fromDouble(0.001),
                        /*slLocalId=*/3001, /*tpLocalId=*/3002);
}
```

What to expect:

- Time in force: `GTC` is `Gtc`, `IOC` is `Ioc`, `POST_ONLY` or `flags.postOnly` is `Alo`. `FOK` and `GTD` have no Hyperliquid counterpart and are rejected, as are `ICEBERG` orders.
- Prices and sizes are checked before anything is sent: a size off `szDecimals` is refused with `quantity_off_lot` and a price off the five-significant-figure grid with `price_off_tick`. Nothing is rounded for you. `marketPriceWithSlippage` already returns a price on the grid.
- Every refusal, local or from the venue, arrives as `REJECTED` (a modify as `REPLACE_REJECTED`) with the reason, never as a log line only.
- An order enters the tracker right before it is sent, so `cancelOrder` and `replaceOrder` work before the venue has answered: the request then names the order by its cloid. A refused order stays in the tracker as `REJECTED`, and its id can be used again. A trailing stop has no cloid at the venue and can be cancelled only once its answer came.
- An order whose answer was lost after the request left is not refused: the venue may hold it. It stays pending, `cancelOrder` reaches it, and the executor asks `orderStatus` by cloid until the venue says what became of it (`unknownOid` is `REJECTED`).
- A modify whose answer was lost is not refused either. The executor asks the venue about the old order and its replacement and publishes `REPLACED` or `REPLACE_REJECTED` when it knows, within about 16 seconds by default. Until then `cancelOrder` on the old order cancels whichever of the two is live. The questions need `accountAddress` or `vaultAddress`; without either, or when they bring no usable answer, the user stream settles the modify: `REPLACED` when it reports the replacement, `REPLACE_REJECTED` when it reports the end of the old order alone.
- A cancel of an id the tracker does not have is `REJECTED`, reason `cancel rejected: unknown_order`.
- A batch is published as if each order had been sent alone. Trigger and trailing-stop orders cannot be batched: each is rejected and the rest of the batch still goes out. Cancels of trigger orders and cancels by cloid are split into actions of their own.
- A modify takes a non-trigger order with tif `Alo`, or a `Gtc` that would not execute. To move a trigger order, cancel it and submit a new one. The new size is what the replacement can still fill: what the old order has filled is not subtracted from it.
- A successful cancel moves the tracker to `CANCELED`. The `CANCELED` event itself comes from the user stream's order update, so run the [user stream](#run-the-user-stream-with-a-shared-ledger) next to the executor.
- `setLeverage`, `updateIsolatedMargin`, `scheduleCancel` and `cancelTwap` report through a `(bool ok, const std::string& detail)` callback. The callback may destroy the executor.
- Prices on a spot pair may have up to `8 - szDecimals` decimals (the base token's `szDecimals`), on a perp of either kind `6 - szDecimals`.
- What the venue does not take on a spot pair is refused locally, with the venue's own text in the reason: a reduce-only order, batch leg, modify or TWAP (`Reduce-only is invalid for spot trading.`), a trigger order or `placePosTpsl` (`Placing trigger orders is not enabled on spot trading yet.`), a trailing stop (`Placing trailing stop orders is not enabled on spot trading yet.`), `setLeverage` and `updateIsolatedMargin` (`Spot not supported`).
- A coin whose `meta` entry has `isDelisted` takes no new order: submits, batch legs, `placePosTpsl`, modifies and TWAPs on it are refused locally, the reason naming the coin as delisted. Cancels of orders already resting on it still go out.
- `setLeverage(symbol, n, /*isCross=*/true)` is refused locally on a coin whose `meta` entry allows isolated margin only (`marginMode` `"noCross"` or `"strictIsolated"`, or `onlyIsolated`), which most builder-dex perps are. Pass `isCross = false` for those.
- `builder.fee` is in tenths of a basis point. The venue allows at most 100 (0.1%) on a perp and 1000 (1%) on a spot pair: an order whose class the fee exceeds is refused locally, the rest of a batch still goes out. A fee above 1000 cannot go on any order.
- A modify the venue carries out ends the old order with exactly one `REPLACED`, as in a backtest: the event is the old order's, `newOrder` is the replacement, and listeners receive `onOrderReplaced(old, new)`. It reaches the bus before any event of the replacement, from whichever side learned of the replace first: the executor when the modify's answer comes first, the user stream when the venue's `orderUpdates` frame for it does. The tracker has the replacement by then, so the listener that hears `REPLACED` can cancel it. The replacement's `ACCEPTED` and fills come from the user stream. The replacement gets no `SUBMITTED`: its sequence starts with `ACCEPTED` or its fills. The replacement can keep the id of the order, which is what `emit_modify` of a strategy does, or take a new one; the id of another order is refused with `REPLACE_REJECTED`. Replacing an order the tracker does not know, or one that has been replaced under another id, is `REPLACE_REJECTED` on that id, reason `unknown_order`: name the replacement. So is a second modify while the first is on its way, with a reason that says so. A fill of the old order that comes after `REPLACED` is still published under the old id, as `PARTIALLY_FILLED`.

## Trailing stop, TWAP and the dead man's switch

```cpp
void advancedOrders(HyperliquidOrderExecutor& executor, SymbolId btc)
{
  // A trailing stop: the venue's own trailingStop action.
  Order trail;
  trail.id = 4001;
  trail.symbol = btc;
  trail.side = Side::SELL;
  trail.type = OrderType::TRAILING_STOP;
  trail.quantity = Quantity::fromDouble(0.001);
  trail.flags.reduceOnly = 1;
  trail.trailingCallbackRate = 150;               // 1.5 % retracement, in basis points
  trail.triggerPrice = Price::fromDouble(65000.0);  // activation price; zero sends none
  executor.submitOrder(trail);

  // A TWAP: the venue slices it over 30 minutes.
  HyperliquidTwapRequest twap{.symbol = btc,
                              .side = Side::BUY,
                              .quantity = Quantity::fromDouble(0.01),
                              .reduceOnly = false,
                              .minutes = 30,
                              .randomize = true};
  executor.submitTwap(twap,
                      [](hl::Result<uint64_t> twapId)
                      {
                        if (!twapId)
                        {
                          std::cerr << "twap refused: " << twapId.error << "\n";
                          return;
                        }
                        // cancelTwap(btc, twapId.value) stops it.
                        std::cout << "twap " << twapId.value << " running\n";
                      });

  // The dead man's switch: cancel every open order in 30 s unless moved again.
  executor.scheduleCancel(nowUnixNanos() + DurationNs{30'000'000'000},
                          [](bool ok, const std::string& detail)
                          {
                            if (!ok)
                            {
                              std::cerr << "scheduleCancel: " << detail << "\n";
                            }
                          });
}
```

- **Trailing stop.** Set exactly one of `trailingOffset` (a distance in price) and `trailingCallbackRate` (basis points). The order is published `SUBMITTED`, then `PENDING_TRIGGER`, and `cancelOrder` cancels it. The venue's action carries no client order id, so the executor binds the order to the oid in the answer, which is what the user stream resolves its later reports by.
- **TWAP.** `minutes` is 5 to 1440 and the size must be positive and follow the coin's `szDecimals`; anything else is refused locally. The venue refuses an order worth less than $100, which arrives in the callback's error. The slices' fills reach the user stream, not the executor: through `onForeignFill` (they move the position) and `onTwapFill` (TWAP bookkeeping, tagged with the TWAP id).
- **Dead man's switch.** At the given wall-clock time the venue cancels every open order of the account. Call `scheduleCancel` again with a later time to move the deadline, which is how a heartbeat keeps it from firing; `scheduleCancel(std::nullopt)` removes it. A time less than 5 s ahead is refused locally, and the venue allows 10 triggers a day. It refuses to set a time at all until the account has traded $1,000,000 in total.

## Run the user stream with a shared ledger

The venue reports a fill twice: in the answer to the order request (a total at an average price) and on the private stream (each fill with its trade id). `HyperliquidOrderLedger` turns both into "what this adds to what was already published", so a position moves once. Give the executor and the user stream the same ledger, the same `OrderTracker` and the same bus.

```cpp
#include "lrvx-connectors/hyperliquid/hyperliquid_user_stream.h"

void bookPositionChange(const hl::UserFill& fill);
void resetPositionsFrom(const hl::ClearinghouseState& state);
void resyncOpenOrders(const std::vector<hl::FrontendOrder>& orders);

std::unique_ptr<HyperliquidUserStream> startUserStream(
    const HlClients& c, std::shared_ptr<HyperliquidOrderLedger> ledger, OrderTracker& tracker,
    OrderExecutionBus& bus, const std::string& account,
    std::optional<HyperliquidFillWatermark> resumeFrom)
{
  HyperliquidUserStreamConfig config;
  config.user = account;  // the account itself, never the API wallet that signs for it
  config.resumeFrom = std::move(resumeFrom);

  HyperliquidUserStreamHandlers handlers;
  handlers.onForeignFill = [](const hl::UserFill& fill) { bookPositionChange(fill); };
  handlers.onTwapFill = [](const hl::TwapSliceFill& slice)
  {
    // Bookkeeping only: the same fill already reached onForeignFill.
    std::cout << "twap " << slice.twapId << " filled " << slice.fill.sz.text() << "\n";
  };
  handlers.onFillsLost = [info = c.info, account](int64_t fromMs, int64_t toMs,
                                                   std::string_view reason)
  {
    std::cerr << "fills between " << fromMs << " and " << toMs << " lost: " << reason << "\n";
    // This may run on the info transport's thread: send(), never call().
    info->send(hl::info::ClearinghouseState{.user = account},
               [](hl::Result<hl::ClearinghouseState> state)
               {
                 if (state)
                 {
                   resetPositionsFrom(state.value);
                 }
               });
  };
  handlers.onOverflow = [info = c.info, account](size_t dropped)
  {
    std::cerr << dropped << " messages dropped: reconciling orders and positions\n";
    info->send(hl::info::FrontendOpenOrders{.user = account},
               [](hl::Result<std::vector<hl::FrontendOrder>> orders)
               {
                 if (orders)
                 {
                   resyncOpenOrders(orders.value);
                 }
               });
    info->send(hl::info::ClearinghouseState{.user = account},
               [](hl::Result<hl::ClearinghouseState> state)
               {
                 if (state)
                 {
                   resetPositionsFrom(state.value);
                 }
               });
  };

  auto stream = std::make_unique<HyperliquidUserStream>(c.ws, c.info, std::move(ledger), &tracker,
                                                        &bus, c.logger, std::move(config),
                                                        std::move(handlers));
  if (!stream->start())
  {
    // Another account's stream holds this websocket client: give each
    // account a client of its own.
    throw std::runtime_error("user stream refused for " + account);
  }
  return stream;
}
```

`bookPositionChange`, `resetPositionsFrom` and `resyncOpenOrders` stand for your own position and order bookkeeping. Wiring it together:

```cpp
std::optional<HyperliquidFillWatermark> loadWatermark(const std::string& path);
void saveWatermark(const HyperliquidFillWatermark& watermark, const std::string& path);

void runHyperliquid(const HlClients& c, SymbolRegistry& registry, OrderTracker& tracker,
                    OrderExecutionBus& bus, const std::string& account)
{
  if (!openSocket(*c.ws, std::chrono::seconds{15}))
  {
    c.logger->warn("websocket not open yet: subscriptions go out when it opens");
  }
  auto ledger = std::make_shared<HyperliquidOrderLedger>();
  auto executor = makeExecutor(c, registry, tracker, bus, ledger);
  auto stream = startUserStream(c, ledger, tracker, bus, account, loadWatermark("hl.watermark"));

  // ... trade ...

  stream->stop();
  saveWatermark(stream->watermark(), "hl.watermark");
  c.ws->stop();
}
```

The stream subscribes `orderUpdates`, `userFills` (with `aggregateByTime` off) and `userEvents` for the configured user, plus `clearinghouseState`, `spotState`, the ledger updates and the TWAP feeds unless the config turns them off. For orders the ledger knows, it publishes:

| Venue report | Order event |
|---|---|
| a fill on `userFills` | `PARTIALLY_FILLED` or `FILLED` with the part not yet published, `isMaker` from the fill's `crossed` |
| order update `open` of a resting order | `ACCEPTED`, once per order (nothing for a trigger order or a trailing stop, which the executor publishes `PENDING_TRIGGER`) |
| `triggered` | `TRIGGERED` |
| `canceled`, any `...Canceled`, `scheduledCancel`, `internalCancel`, a `nonUserCancel` event | `CANCELED`, the venue's status in `rejectReason` |
| `rejected`, any `...Rejected` | `REJECTED`, the venue's status in the reason |
| `filled` | nothing of its own: the fills carry it |

The executor publishes statuses of the same orders from the answers to its requests, and the two often report the same thing. Both ask the shared ledger first (`HyperliquidOrderLedger::claimStatus`), so whichever door speaks first publishes: each order gets at most one terminal event, `SUBMITTED` never follows `ACCEPTED`, and a fill that completes an order whose end is already out is published as a fill, not as a second `FILLED`. Each door claims and publishes while it holds the order's turn in the ledger, so the bus shows an order's events in the order they were claimed, even when both doors speak at the same moment on their two threads. A door waits at most 100 ms for the other's turn; past it the events go out without it and a warning is logged.

Whichever door speaks first, every order's sequence starts with exactly one `SUBMITTED`. The venue's order update often reaches the stream before the executor reads the answer to its request, so before the stream publishes an order's `ACCEPTED`, `TRIGGERED`, `CANCELED`, `REJECTED` or a fill, it claims `SUBMITTED`; when nothing of the order was claimed yet, it publishes `SUBMITTED` first, stamped with the report's time, and the executor's `SUBMITTED` from the answer is refused. When the executor's answer came first, it published `SUBMITTED`, also ahead of a fill or a rejection the answer reports on arrival, and the stream adds none of its own. A modify's replacement gets no `SUBMITTED` from either door: the replace is reported on the old order, as one `REPLACED` naming the replacement, and the replacement's sequence starts with `ACCEPTED` or its fills. When the modify's frame reaches the stream before the executor reads the modify's answer, binding the replacement's new oid is what tells that the venue carried the modify out: the stream publishes the old order's `REPLACED` there, before anything else of the frame, and the answer adds none. Fills of `userEvents` are ignored: they repeat `userFills` without the snapshot marker that tells a reconnect apart. Handlers and publishes are serialised: they never run concurrently with each other.

Run one user stream per websocket client. `orderUpdates` and `userEvents` messages do not name the user, so the client refuses those subscriptions for a second account on the same connection, and that stream's `start()` returns false, withdraws what it subscribed and logs an error. A second stream of the same account on the same client is not refused: the two share the subscriptions and both read every message. With a ledger each, their order events are duplicated on the bus (and an order only one ledger knows reaches the other stream's `onForeignFill`); use one stream per account per connection.

Without a user stream the executor keeps a ledger of its own and publishes only what the answers to its requests report: `SUBMITTED` for every order the venue took, then a fill made on arrival or a rejection when the answer reports one. `ACCEPTED`, cancels, triggers and the later fills of a resting order then never arrive.

## Persist the watermark across restarts

The watermark is the time of the last fill the stream passed on and every trade id seen at that time (trade ids are hashes, not a sequence). The stream drops every fill at or before it, which is what keeps a reconnect's snapshot, which replays the most recent fills however old, from being counted twice. After a reconnect it closes the gap from the watermark through `userFillsByTime` before passing on anything newer.

```cpp
#include <cstdio>
#include <fstream>

void saveWatermark(const HyperliquidFillWatermark& watermark, const std::string& path)
{
  const std::string tmp = path + ".tmp";
  {
    std::ofstream out(tmp, std::ios::trunc);
    out << watermark.timeMs;
    for (uint64_t tid : watermark.tidsAtTime)
    {
      out << ' ' << tid;
    }
    out << '\n';
  }
  std::rename(tmp.c_str(), path.c_str());
}

std::optional<HyperliquidFillWatermark> loadWatermark(const std::string& path)
{
  std::ifstream in(path);
  HyperliquidFillWatermark watermark;
  if (!(in >> watermark.timeMs))
  {
    return std::nullopt;
  }
  for (uint64_t tid = 0; in >> tid;)
  {
    watermark.tidsAtTime.push_back(tid);
  }
  return watermark;
}
```

- Persist the watermark in the same write as whatever you built from the fills it covers (positions, PnL). A watermark older than the saved positions replays fills they already contain; a newer one skips fills they lack.
- With `resumeFrom` unset, `start()` asks the info endpoint for the account's most recent fills (`userFills`) and passes none of them on: the newest, with every trade id at its time, becomes the watermark (time 0 for an account with no fills), and no gap is closed. It does not wait for the websocket's snapshot, which a subscription another holder keeps alive never brings. Start that way when you keep no state across restarts, and take positions from `ClearinghouseState`.
- `catchingUp()` is true while a gap is being closed or that first answer is awaited.
- A failed request (the most recent fills, or a page of the gap) is retried after each delay of `HyperliquidUserStreamConfig::retryDelays` (0.5 s, 1 s, 2 s by default) and given up after the last. A delay is waited out on a thread the stream starts at its first delay; when that thread cannot be created, the retry is sent at once and a warning is logged. When `info` runs over the websocket's post channel and the request found no connection (`start()` before the socket opened, or a close while it was in flight), it is sent again when the connection opens, and that does not count as an attempt.
- A fill is passed on as it comes, with one exception: when an order was modified before its oid was heard, a fill under a new oid may be of either order. That fill and the ones after it wait until an order update or an answer names the oid, at most `HyperliquidUserStreamConfig::fillOwnerWait` (2 s by default) from when the fill came; then it goes to the older order and a warning is logged. The watermark does not move past a fill that waits.

## Handle foreign fills, lost fills and overflow

- **`onForeignFill`** gets every fill that resolves to no order in the ledger: an order another process or a person placed, a liquidation, a TWAP slice. It changes the position all the same, and it is the only handler through which such a fill moves it. `onTwapFill` and `onLiquidation` report the same events for bookkeeping and must not move the position again.
- **`onFillsLost(fromMs, toMs, reason)`** says that fills in that window may never have been passed on: after a reconnect the venue no longer had them (its fills-by-time history holds the most recent 10000), the request for them failed on every attempt, or a fill of one of your orders had a size or price the fixed point cannot hold (the window is then that fill's time). The position the fills add up to is then wrong by an unknown amount. Reconcile from `ClearinghouseState`. No fill older than `toMs` is passed on afterwards, so a later reconnect never replays the window you reconciled; when no fill ended the window (`toMs` is then the local clock), the watermark moves past `toMs`.
- A `userFills` message that does not decode is logged as an error and its fills are fetched again from the watermark, like a gap after a reconnect; if the info endpoint's copy does not decode either, `onFillsLost` names the window with the decoder's reason.
- **`onOverflow(dropped)`** says the handlers held the stream's thread for `queueFullWait` (10 s by default) while the queue of `maxQueued` messages was full, and `dropped` messages were thrown away. Order updates and account state among them are gone: reconcile orders and positions with the venue. Fills are not lost by it; the stream closes the gap from the watermark as after a reconnect.

The handlers run on the websocket's delivery thread, on the info transport's thread, on the stream's timer thread, or, while `start()` runs, on its caller's thread. A handler may stop or destroy the stream on any of them. A slow handler holds the queue, which is what leads to an overflow, so hand heavy work to a thread of your own. Inside a handler, ask the info endpoint with `send()`: `call()` on the info transport's thread waits for an answer that can never arrive.

## Subscribe to any websocket feed

`hl::sub` holds one struct per feed the venue documents, 28 in all (`hl::sub::AllSubscriptions` lists them). Each names the type its messages decode into.

```cpp
#include "lrvx-connectors/hyperliquid/hl_ws_subscriptions.h"

void watchMarket(hl::WsClient& ws)
{
  hl::SubscriptionId trades = ws.subscribe(
      hl::sub::Trades{.coin = "BTC"},
      [](const std::vector<hl::Trade>& batch)
      {
        for (const hl::Trade& t : batch)
        {
          std::cout << t.coin << " " << t.side << " " << t.sz.text() << " at " << t.px.text()
                    << "\n";
        }
      },
      [](std::string_view error, std::string_view data)
      {
        std::cerr << "trades: " << error << " in " << data << "\n";
      });

  ws.subscribe(hl::sub::Bbo{.coin = "BTC"},
               [](const hl::WsBbo& top)
               {
                 if (top.bbo.first && top.bbo.second)
                 {
                   std::cout << top.bbo.first->px.text() << " / " << top.bbo.second->px.text()
                             << "\n";
                 }
               });

  ws.subscribe(hl::sub::Candle{.coin = "ETH", .interval = "1m"},
               [](const hl::Candle& candle) { std::cout << candle.s << " " << candle.c.text() << "\n"; });

  // The l2 feed: a snapshot, then diffs, compressed or not, all delivered decoded.
  auto book = std::make_shared<std::optional<hl::L2Book>>();
  ws.subscribe(hl::sub::L2{.coin = "BTC"},
               [book](const hl::WsL2& message)
               {
                 if (message.snapshot)
                 {
                   *book = *message.snapshot;
                 }
                 else if (message.diff && *book)
                 {
                   std::string err;
                   if (!hl::applyL2Diff(**book, *message.diff, err))
                   {
                     book->reset();  // wait for the next snapshot
                   }
                 }
               });

  // A feed the typed set does not cover: the subscription object, its channel,
  // and an empty routing key for "every message of the channel".
  ws.subscribeRaw(R"({"type":"someNewFeed"})", "someNewFeed", "", {},
                  [](simdjson::dom::element data) { std::cout << data << "\n"; });

  ws.unsubscribe(trades);
}
```

- Handlers run on the socket's delivery thread, one message at a time. `subscribe()`, `unsubscribe()` and posts may be called from any thread, handlers included.
- Two subscriptions on one channel are told apart by a routing key (the coin, the user, coin and interval). Feeds whose messages carry nothing to tell them apart (`orderUpdates`, `userEvents`, `notification`, `allMids`, the feeds without parameters) are subscribed once per connection: a second subscription object on such a channel (another user, another dex) is refused with id 0 and a warning, while the same object again shares the feed. Subscription objects are compared as JSON values: spacing, the order of an object's keys and the spelling of a number (`1`, `1.0`) do not make another object, so two spellings of one object (possible through `subscribeRaw`) share one feed, and the venue is told to drop it only when the last holder goes. Every subscription on one channel must be of the same type; a second type is refused with id 0.
- `unsubscribe()` stops delivery of every message taken up after it returns. A handler call already under way on the delivery thread, when you unsubscribe from another thread, still runs to its end; stop the client, or synchronise with the handler, when you must know that none runs.
- The compressed feeds (`fastAssetCtxs`, `pac`, `sac`, the `c` form of `l2`) are inflated before they are decoded.
- After a reconnect every subscription is sent again and the time-series feeds start over with a message tagged `isSnapshot`. What to do with the repeat is the caller's decision; the user stream handles it for the account feeds.
- The venue answers a request it cannot read on channel `error`. A subscription it refused gets the venue's text through its `onError` and stays registered.

## Post requests over the websocket instead of HTTP

`WsClient::postTransport()` makes the socket's post channel an `ITransport`. Give it to the clients and every info request and action goes over the open websocket instead of a new HTTP request:

```cpp
HlClients overWebsocket(const HlClients& https)
{
  HlClients c = https;
  const std::string_view api = c.mainnet ? hl::kMainnetApiUrl : hl::kTestnetApiUrl;
  std::shared_ptr<ITransport> post = c.ws->postTransport();
  c.info = std::make_shared<hl::InfoClient>(post, api);
  c.exchange = std::make_shared<hl::ExchangeClient>(post, api, c.signer, c.mainnet);
  return c;
}
```

A post fails at once while the socket is closed, and the executor's constructor reads the asset map through `info`, so the socket must be open before the executor is built. `runHyperliquid` above opens it first for that reason; pass it `overWebsocket(connectHyperliquid(...))` and nothing else changes.

- The URL still matters for its path: a post to a URL ending in `/info` goes out as an info request, one ending in `/exchange` as an action.
- The venue allows 100 posts in flight across all connections; the client refuses the 101st locally (`WsClientConfig::maxInflightPosts`). A post waits `postTimeout` (10 s) for its answer.
- A post is never sent again after a reconnect: a close fails every post in flight. A refused order then arrives as a `REJECTED` with the transport's reason, and whether the venue saw it before the socket closed is unknown until the user stream or an `OrderStatus` request says.
- The answer arrives on the socket's delivery thread, so `call()` from a websocket handler would wait for itself. Use `send()` there.

## Send any exchange action directly

The executor covers trading. Everything else of the `/exchange` endpoint is a struct in `hl::action` that `ExchangeClient::call()` and `send()` sign and post:

```cpp
#include "lrvx-connectors/hyperliquid/hl_actions.h"

void exchangeActions(hl::ExchangeClient& exchange, int btcAsset)
{
  // A user-signed action: needs the account's own key.
  auto moved = exchange.call(hl::action::UsdClassTransfer{.amount = hl::Decimal{"25"}, .toPerp = false});
  if (!moved)
  {
    std::cerr << "usdClassTransfer: " << moved.error << "\n";
  }

  // An L1 order by hand, with an expiry. wireDecimal writes the exact decimal
  // without trailing zeros, which the signature depends on.
  hl::action::Order order;
  order.orders.push_back(hl::action::OrderWire{
      .asset = btcAsset,
      .isBuy = true,
      .price = hl::wireDecimal(Price::fromDouble(60000.0)),
      .size = hl::wireDecimal(Quantity::fromDouble(0.001)),
      .reduceOnly = false,
      .type = hl::action::LimitOrderType{hl::action::Tif::Alo},
      .cloid = "0x0123456789abcdef0123456789abcdef"});
  hl::SendOptions options;
  options.expiresAfterMs = static_cast<uint64_t>(nowUnixNanos().raw() / 1'000'000) + 5000;
  auto placed = exchange.call(order, options);
  if (placed)
  {
    for (const hl::OrderStatus& status : placed.value.statuses)
    {
      if (status.isResting())
      {
        std::cout << "resting, oid " << *status.oid() << "\n";
      }
      else if (status.isError())
      {
        std::cerr << "refused: " << *status.error << "\n";
      }
    }
  }
}
```

- A refusal of the whole action is a `Result` error with the venue's text. A per-order refusal inside an accepted action is in the statuses.
- `validate()` runs before anything is signed: an empty or non-decimal number, a size that is not positive, an address or cloid of the wrong shape, an empty list are refused locally. `signedBody()` returns the exact body without sending it.
- `SendOptions` carries the vault or subaccount (`vaultAddress`), the expiry and an explicit nonce. Nonces otherwise come from `hl::nextNonceMs()`, which never hands out the same value twice in one process.

## Which key signs what

Hyperliquid has two signing schemes, and the action decides which one applies:

| Scheme | Actions | Who may sign |
|---|---|---|
| L1 | orders, cancels, modify, TWAP, trailing stop, leverage, margin, `scheduleCancel`, vault and subaccount transfers, `agentSendAsset`, `cDeposit2`, `noop`, ... | an API wallet (agent) approved for the account, or the account's own key |
| user-signed | `usdSend`, `spotSend`, `withdraw3`, `usdClassTransfer`, `sendAsset`, `sendToEvmWithData`, `cDeposit`, `cWithdraw`, `tokenDelegate`, `approveAgent`, `approveBuilderFee`, `userDexAbstraction`, `userSetAbstraction` | the account's own key only |

- Run the trading process with an API wallet: it can trade, but it cannot sign a withdrawal or a transfer to another address. Several user-signed actions have an L1 twin an agent may sign: `AgentSendAsset` (only between the account's own balances), `CDeposit2`, `AgentEnableDexAbstraction`, `AgentSetAbstraction`.
- Approve the agent once with the account's own key, from a separate tool:

    ```cpp
    #include "lrvx-connectors/hyperliquid/hl_crypto.h"

    hl::Result<hl::DefaultResponse> approveAgent(hl::ExchangeClient& ownerKeyClient,
                                                 std::string_view agentKeyHex, int64_t validUntilMs)
    {
      std::optional<std::string> agent = hl::addressOfPrivateKeyHex(agentKeyHex);
      if (!agent)
      {
        return {{}, "not a usable agent key"};
      }
      return ownerKeyClient.call(hl::action::ApproveAgent{
          .agentAddress = *agent, .agentName = "bot valid_until " + std::to_string(validUntilMs)});
    }
    ```

    An account has one unnamed agent and up to three named ones; approving under a name in use replaces that agent. Do not reuse an agent address once it is deregistered.

- **Never use the agent's address as the user.** `ISigner::address()` is the address of whoever signs, which for an agent is the agent. Info requests, `HyperliquidUserStreamConfig::user` and every other `user` take the account's address (master, subaccount or vault). The venue reports nothing under an agent's address: no error, just empty answers and a silent stream.
- Vault and subaccount trading: set `HyperliquidExecutorOptions::vaultAddress` (or `SendOptions::vaultAddress`); it is part of what is signed. Actions only the master account may take (`VaultTransfer`, `CreateSubAccount`, `SubAccountTransfer`, `SubAccountSpotTransfer`, `SetReferrer`, `EvmUserModify`) are refused locally when a vault address is set.
- `makeLocalSigner` signs in this process and supports both schemes. `makeDaemonSigner` signs through `hl_signerd` and supports L1 only; the older executor constructors use it. Implement `ISigner` to keep the key elsewhere (an HSM, another process).

## Venue limits worth knowing

Observed on testnet; the venue's error text reaches the callback or the `REJECTED` event.

| Action | Limit |
|---|---|
| `scheduleCancel` | refused until the account has traded $1,000,000 in total; at least 5 s ahead; 10 triggers a day |
| `createSubAccount` | refused until the account has traded $100,000 |
| TWAP | at least $100 of value; 5 to 1440 minutes |
| `updateIsolatedMargin` | cannot remove margin down to the position's initial margin; the amount is a whole number of 1e-6 USDC |
| modify | the replacement gets a new oid and keeps the cloid; the old oid reads `canceled`. `openOrders` lists the new oid under the cloid, while `orderStatus` by that cloid returns the old, canceled order. The venue reports both in one `orderUpdates` frame, often before the modify's own answer |
| builder fee | documented, not observed: at most 0.1% of notional on a perp, 1% on a spot pair (`f` 100 and 1000, in tenths of a basis point) |
| position TP/SL | a leg of size `0` covers the whole position and follows it; a leg sized like the position is a fixed-size reduce-only trigger (what `placePosTpsl` sends). Both are cancelled when the position closes |
| trailing stop | listed by the venue as `Trailing Stop Market`, with no tif and no cloid |
| fast cancel (`fastCancel`, the `"f"` flag of `cancel` and `cancelByCloid`) | exercised: the cancel is reported 0.5 to 0.6 s after the call |
| order priority (`priorityRate`, sent as the grouping `{"p":N}`) | not exercised: the venue documents a delegatable balance of at least 10 HYPE for IOC and ALO priority fees, which the test account did not have, so the venue's answer to it is unknown |
| fills history | `userFillsByTime` reaches only the 10000 most recent fills |
