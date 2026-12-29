[![CI](https://github.com/lrvx/lrvx/actions/workflows/ci.yml/badge.svg)](https://github.com/lrvx/lrvx/actions)
[![Docs](https://img.shields.io/badge/docs-site-blue)](https://docs.lrvx.dev)
[![PyPI](https://img.shields.io/pypi/v/lrvx?v=1)](https://pypi.org/project/lrvx/)

## lrvx

lrvx is a framework for building trading systems.

Write strategies in Python, or in C++ when you need compiled code. One C++ engine is behind both: the same order books, indicators, bar aggregation and fill simulation.

Backtests, paper trading and live execution sit behind one toolkit. In Python, one strategy class runs all three. AI agents can look up the API and drive a running engine through an MCP server.

Documentation is available at [docs.lrvx.dev](https://docs.lrvx.dev)

## Install

| Language | Install | Docs |
|----------|---------|------|
| Python | `pip install lrvx` | [quickstart](https://docs.lrvx.dev/tutorials/python-quickstart/), [reference](https://docs.lrvx.dev/reference/python/) |
| C++ | build from source with CMake | [quickstart](https://docs.lrvx.dev/tutorials/quickstart/), [reference](https://docs.lrvx.dev/reference/api/) |

The Python package needs Python 3.10 or newer. The C++ build needs a C++23 compiler and CMake 3.22 or newer.

## A strategy

```python
import lrvx

registry = lrvx.SymbolRegistry()
btc = registry.add_symbol("binance", "BTCUSDT", tick_size=0.01)

class SMACross(lrvx.Strategy):
    def __init__(self, symbols):
        super().__init__(symbols)
        self.fast = lrvx.SMA(10)
        self.slow = lrvx.SMA(30)

    def on_trade(self, ctx, trade):
        f = self.fast.update(trade.price)
        s = self.slow.update(trade.price)
        if f is None or s is None:
            return
        if f > s and ctx.is_flat():
            self.market_buy(0.01)
        elif f < s and ctx.is_long():
            self.close_position()

bt = lrvx.BacktestRunner(registry, fee_rate=0.0004, initial_capital=10_000)
bt.set_strategy(SMACross([btc]))
stats = bt.run_csv("btcusdt_1m.csv", "BTCUSDT")
print(stats["return_pct"], stats["sharpe_ratio"], stats["max_drawdown_pct"])
```

A C++ strategy has the same callbacks. [Your first strategy](https://docs.lrvx.dev/tutorials/first-strategy/) shows both side by side.

## AI companion

`lrvx-mcp` is a Model Context Protocol server that gives AI coding agents (Cursor, Claude Code, Cline) grounded access to the lrvx surface — C++ and Python symbol lookups, scaffolders, indicator and backtest tools, full-text doc search.

```bash
pip install lrvx-mcp
```

See [the package README](./mcp/README.md) for setup and the full tool list.

## Connectors

Native exchange connectors (Bybit, Bitget, Hyperliquid, Polymarket) live under [`connectors/`](./connectors/) and build with `-DLRVX_BUILD_CONNECTORS=ON`. The flag defaults to OFF so a backtest-only or research build doesn't pay the dependency cost. See the [connectors README](./connectors/README.md) for adapter notes and the optional Polymarket Rust toolchain step.

## Venue

Beyond trading on a market, lrvx can be one: the optional [`venue/`](./venue/) module adds a matching engine and the machinery around it, so many participants can trade against a single order book. See the [venue docs](https://docs.lrvx.dev/venue/).

## Build options

The CMake options are catalogued in [`docs/build/feature-flags.md`](https://docs.lrvx.dev/build/feature-flags/). The Python module, the demo, the tools, the tests, the benchmarks and the connectors are off by default. The venue module is on, and it turns the backtest code on with it, so a bare `cmake -B build` configures the C++ engine library and the venue library.

## Commercial Services

For commercial support, enterprise connectors, and custom development, visit [lrvx.dev/services](https://lrvx.dev/services).

## Contributing

Contributions are welcome via pull requests.
Please follow the existing structure and naming conventions.
Tests, benchmarks, and documentation should be included where appropriate.
Code style is enforced via `clang-format`. See [contributing guide](https://docs.lrvx.dev/how-to/contributing/).

## License

lrvx is licensed under the MIT License. See [LICENSE](./LICENSE) for details.

## Disclaimer

lrvx is provided "as is" without warranty of any kind, express or implied.
The authors are not liable for any damages or financial harm arising from its use, including trading losses or system failures.
This software is intended for educational and research purposes. Production use is at your own risk.
See [DISCLAIMER.md](./DISCLAIMER.md) for full legal notice.
