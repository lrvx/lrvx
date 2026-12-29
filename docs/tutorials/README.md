# Tutorials

Step-by-step lessons to get you productive with lrvx.

## Pick your language

Write strategies in Python, or in C++ when you need compiled code. Both run on the same engine. Each language has its own quickstart; the tutorials after that show both in code tabs.

| Quickstart | Audience |
|------------|----------|
| [Python quickstart](python-quickstart.md) | Quants and researchers — backtest in pandas-friendly Python |
| [C++ quickstart](quickstart.md) | Direct access to the engine — lowest latency |

## Core path

After your language quickstart, work through these. Most pages have tabs for Python and C++.

| Tutorial | What You'll Learn |
|----------|-------------------|
| [Your first lrvx backtest](first-backtest.md) | Three commands from a clean Python env to a working backtest |
| [First Strategy](first-strategy.md) | Write a simple trading strategy |
| [Multi-Timeframe Strategy](multi-timeframe-strategy.md) | Build strategies using multiple bar timeframes |
| [Recording Data](recording-data.md) | Capture live market data to disk |
| [Backtesting](backtesting.md) | Replay recorded data through your strategy |
| [Run Demo](demo.md) | End-to-end demo runner |

## Recommended order

1. **Quickstart** for your language — verify your environment works
2. **Your first lrvx backtest** — fastest path to a result on real BTC data
3. **First Strategy** — understand the core programming model
4. **Multi-Timeframe Strategy** — work with multiple bar timeframes
5. **Recording Data** — set up market data capture
6. **Backtesting** — test strategies against historical data

After completing these tutorials, move on to [How-To Guides](../how-to/README.md) for specific tasks or [Explanation](../explanation/README.md) for deeper understanding.

## Requirements per language

=== "Python"

    - Python 3.10+
    - `pip install lrvx` or build from source

=== "C++"

    - C++23 compiler (GCC 14+ or Clang 18+; MSVC or clang-cl on Windows)
    - CMake 3.22+
    - Linux (recommended), macOS, or Windows

See [Python](../bindings/python.md) for the Python package and [Build feature flags](../build/feature-flags.md) for the CMake options.
