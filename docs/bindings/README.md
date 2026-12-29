# Python and C++

lrvx is a C++ engine with a Python module. Write strategies in Python, or in C++ when you need compiled code. Both run on the same engine, so prices, fills and indicators come from the same code.

| Language | Guide | Reference |
|---|---|---|
| Python | [Python](python.md) | [API reference](../reference/python/index.md) |
| C++ | [Quickstart](../tutorials/quickstart.md) | [API reference](../reference/api/README.md) |

Python is the easiest starting point for backtesting — `BacktestRunner` for event-driven strategies, `Engine` for pre-built signal lists. Python also has the paper and live brokers, `lrvx.paper.PaperBroker` and `lrvx.ccxt.CcxtBroker`.

## AI coding agents

An AI coding agent can read the docs as plain text: [`llms.txt`](https://docs.lrvx.dev/llms.txt) is the index and [`llms-full.txt`](https://docs.lrvx.dev/llms-full.txt) has every page. The Python package ships type stubs with the signature of every function. A project made with [`lrvx new`](../how-to/lrvx-new.md) has an `AGENTS.md` that tells the agent where these are and how to run and check the code.
