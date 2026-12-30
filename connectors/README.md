# Connectors

Native exchange connectors for the lrvx engine.

Adapters in this directory:

- **Bybit V5** — WebSocket + REST executor.
- **Bitget V2** — WebSocket + classic account REST executor.
- **Hyperliquid** — the full info and exchange API, typed websocket feeds, an executor and a private user stream; signs in process, or through `utils/hl_signerd.py` for the executor's older constructors.
- **Polymarket** — WebSocket market data. The Rust FFI executor signs an order version the venue no longer accepts.

Bybit and Bitget order handling has gaps that matter for real money (stop cancels on Bitget, fills on Bybit's private stream, lost answers on both). Read [Known gaps in order handling](../docs/explanation/connectors.md#known-gaps-in-order-handling) before trading through them.

## The live fill contract

Every connector here reports fills under the same rules; see [docs/explanation/connectors.md](../docs/explanation/connectors.md) for the reasoning behind each.

- `OrderEvent::fillQty` is the size that just traded, `order.filledQuantity` the cumulative one.
- `OrderEvent::fillPrice` is the price it traded at. Unset means the position is booked at zero.
- A fill is published only when the venue reported the price it traded at. An unpriced increment is held for the next priced report, not published at zero and not dropped.
- One event per execution, even when the venue announces it on two channels.
- `order.id` is the id the engine issued (sent as the venue's client order id and read back), never the venue's own order id.
- A venue rejection publishes `REJECTED` with the venue's reason text and leaves no live order behind.
- Every event carries `recvNs`, stamped on receipt, and every book event carries `sourceExchange`.

`tests/unit_test_*_fill_contract.cpp` pins this per venue, offline.

## Ticks and refusals

At `start()` each connector reads its symbols' instrument info (price tick, size step) from the venue's public endpoint and registers the symbols with the venue's tick, marked known (a symbol registered before `start()` with no tick declared takes the venue's in place; a declared one is kept and a difference reported); the executors then refuse an off-tick price locally with the simulator's reason (`price_off_tick`, `trigger_off_tick`) and send on-tick prices exactly. The venue's size step reaches the entry the same way, as `SymbolInfo::lotSize` (Bybit, Bitget and Hyperliquid from the response; Polymarket's documented two size decimals, 0.01), and the Bybit, Bitget and Hyperliquid executors refuse a quantity off it with `quantity_off_lot`; none of them changes a quantity on the way out. A failed load is logged as an error and leaves the tick unknown, with prices sent as given. A refused or undelivered cancel, replace or position stop publishes an event with the venue's error text. The endpoints, fields and rules are in [docs/explanation/connectors.md](../docs/explanation/connectors.md#order-prices-and-the-tick); the recorded responses the parsers are tested against live in `tests/fixtures/instrument_info/`.

## Build

The connectors are part of the lrvx repo and are built when the parent project is configured with `-DLRVX_BUILD_CONNECTORS=ON`. The static library exposes the target `lrvx::connectors` (alias of `lrvx-connectors`).

```bash
cmake -B build -DLRVX_BUILD_CONNECTORS=ON
cmake --build build --target lrvx-connectors
```

`ixwebsocket` and `simdjson` come in via FetchContent at configure time, so a fresh clone needs no submodules. System dependencies: OpenSSL, zlib, libcurl. The Polymarket executor additionally needs the Rust toolchain (cargo); pass `-DLRVX_ENABLE_POLYMARKET_ORDER_EXECUTOR=OFF` to skip it.

## Tests

The integration tests under `tests/` connect to live exchange endpoints, so they are not part of the default ctest run. To build them:

```bash
cmake -B build -DLRVX_BUILD_CONNECTORS=ON \
                -DLRVX_BUILD_TESTS=ON \
                -DLRVX_BUILD_CONNECTOR_INTEGRATION_TESTS=ON
cmake --build build
```

To register them with `ctest` (still requires network access at runtime):

```bash
cmake -B build ... -DLRVX_RUN_CONNECTOR_INTEGRATION_TESTS=ON
```

## Hyperliquid signing

The client constructor of the Hyperliquid executor takes any `hl::ISigner`; `hl::makeLocalSigner` signs in this process (Keccak-256 and secp256k1 through OpenSSL, the same signatures as the official Python SDK). The executor's older constructors keep signing through a small Python daemon that wraps the official [`hyperliquid-python-sdk`](https://github.com/hyperliquid-dex/hyperliquid-python-sdk):

```bash
pip install git+https://github.com/hyperliquid-dex/hyperliquid-python-sdk.git
python3 connectors/utils/hl_signerd.py
```

The daemon signs L1 actions only (orders, cancels, leverage); actions the account itself must sign (transfers, agent approval) need a local signer. [Hyperliquid](../docs/how-to/hyperliquid.md) covers both.

## Polymarket configuration

The executor signs V1 orders, and the venue [stopped accepting those](https://docs.polymarket.com/v2-migration) on 28 April 2026, so the setup below does not get an order filled today. Market data needs none of it.

The executor expects a proxy wallet:

1. Connect a wallet at <https://polymarket.com> and enable trading. This creates a proxy wallet on Polygon.
2. Deposit USDC to fund the proxy wallet.
3. Note the proxy wallet address (account settings or API).

Pass the trading wallet's private key and the proxy wallet address into `PolymarketOrderExecutor`:

```cpp
#include <lrvx-connectors/polymarket/polymarket_order_executor.h>

lrvx::PolymarketOrderExecutor executor(
    "0xYOUR_PRIVATE_KEY_HEX",      // trading wallet private key
    "0xYOUR_PROXY_WALLET_ADDRESS", // proxy / funder wallet
    logger
);

if (executor.init()) {
    executor.warmup();
    executor.prefetch(tokenId);
    auto result = executor.buy(tokenId, Volume::fromDouble(10.0));
}
```

Recommended: keep credentials in env vars (`PM_PRIVATE_KEY`, `PM_FUNDER_WALLET`) rather than in source.

## License

MIT — same as lrvx.

## Disclaimer

The authors are not affiliated with any exchange listed above and accept no responsibility for trading losses or regulatory issues arising from use of this code. Comply with each venue's terms of service.
