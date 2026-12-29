# Python and C++

lrvx is a C++ engine with a Python module. Write strategies in Python, or in C++ when you need compiled code. Both run on the same engine, so prices, fills and indicators come from the same code.

| Language | Guide | Reference |
|---|---|---|
| Python | [Python](python.md) | [API reference](../reference/python/index.md) |
| C++ | [Quickstart](../tutorials/quickstart.md) | [API reference](../reference/api/README.md) |

Python is the easiest starting point for backtesting — `BacktestRunner` for event-driven strategies, `Engine` for pre-built signal lists. Python also has the paper and live brokers, `lrvx.paper.PaperBroker` and `lrvx.ccxt.CcxtBroker`.

## AI-agent companion

[`lrvx-mcp`](https://pypi.org/project/lrvx-mcp/) is a Model Context
Protocol server. AI coding agents (Cursor, Claude Code, Cline) spawn
it locally and ask it about lrvx before generating code. It exposes
tools that resolve a symbol in C++ and in Python (`lookup_symbol`),
list the public names of one of the two (`list_bindings`), return a
starter strategy class that parses + validates (`scaffold_strategy`),
pull example code from the docs corpus (`get_example`), and search the
docs (`docs_search`). The package version is bumped in lockstep with
lrvx, so the agent's view of the API matches what you installed.
Setup is in
[the package README](https://github.com/lrvx/lrvx/tree/main/mcp).

`lookup_symbol` and `list_bindings` go down to individual methods, reported as
`Owner.method`. C++ comes first in a result, because it is the engine and
Python wraps it; the row carries the header to include. So
`SimulatedExecutor` resolves in both, `BacktestConfig` resolves in C++
alone, and `run_csv` resolves as `BacktestRunner.run_csv`.
