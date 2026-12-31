# Add a new indicator

!!! info "C++ extension point"
    Indicators are written in C++ and bound to Python. Most users don't need this guide: the [built-in indicators](../reference/python/indicators.md) cover the standard set.

A new indicator is one C++ class, one line in a registry, a short Python
binding, and an entry in each test list. The batch and the streaming path
share the same code, so the math is written once.

## 1. Write the C++ class

Create `include/lrvx/indicator/my_indicator.h`. The math lives in one place:
a small state object, the kernel, whose `step()` takes one input and returns
the indicator's value at that position (NaN until it is ready). Inherit from
the matching streaming mixin with that kernel to get
`update()`/`value()`/`ready()`/`reset()`/`count()` on the same class, and
implement `compute()` by folding a fresh kernel over the input:

```cpp
#pragma once

#include "lrvx/indicator/streaming.h"

#include <cmath>
#include <span>
#include <vector>

namespace lrvx::indicator
{

namespace detail
{

// Mean of the last `period` inputs, recomputed over a ring buffer.
class MyIndicatorKernel
{
 public:
  explicit MyIndicatorKernel(size_t period) : _period(period), _window(period) {}

  LRVX_INDICATOR_STEP double step(double x)
  {
    _window.push(x);
    if (_period == 0 || !_window.full())
    {
      return std::nan("");
    }
    double sum = 0.0;
    for (double v : _window.window())
    {
      sum += v;
    }
    return sum / static_cast<double>(_period);
  }

  void reset() { _window.clear(); }

 private:
  size_t _period;
  Ring _window;
};

}  // namespace detail

class MyIndicator : public StreamingSingle<MyIndicator, detail::MyIndicatorKernel>
{
 public:
  explicit MyIndicator(size_t period)
      : StreamingSingle(detail::MyIndicatorKernel(period)), _period(period)
  {
  }

  std::vector<double> compute(std::span<const double> input) const
  {
    std::vector<double> out(input.size(), std::nan(""));
    fold(detail::MyIndicatorKernel(_period), input, out);
    return out;
  }

  size_t period() const noexcept { return _period; }

 private:
  size_t _period;
};

}  // namespace lrvx::indicator

#include "lrvx/indicator/indicator.h"
static_assert(lrvx::indicator::SingleIndicator<lrvx::indicator::MyIndicator>);
```

Keep everything the kernel needs inside it and size it in the constructor:
`update()` must not allocate, and its cost must depend on the window, never on
how many values the indicator has seen. `tests/test_indicator_streaming_cost.cpp`
checks both for the built-in indicators.

The streaming mixin you choose depends on the input shape; the kernel's
`step()` takes the same arguments as `update()`:

| Input | Mixin |
|---|---|
| Single series (`compute(span)`) | `StreamingSingle<T, Kernel>` |
| `compute(high, low, close)` | `StreamingBar<T, Kernel>` |
| `compute(high, low)` | `StreamingHighLow<T, Kernel>` |
| `compute(open, high, low, close)` | `StreamingOhlc<T, Kernel>` |
| `compute(x, y)` | `StreamingPair<T, Kernel>` |
| Multi-output result struct | the class holds its kernel and one getter per output (see `MACD`, `Bollinger`, `Stochastic`) |

## 2. Register it

Add **one line** to `include/lrvx/indicator/registry.def`:

```c
LRVX_INDICATOR(MyIndicator, my_indicator, SingleInput, (size_t period))
```

The `Kind` matches the mixin you used (`SingleInput`, `BarInput`,
`HighLowInput`, `OhlcInput`, `PairInput`, or `MultiOutput`).
`lrvx.list_indicators()`, the reference page and the tests read this file.

If the constructor takes an integer length, add the smallest value that makes
sense to `kRowParamFloors` in `include/lrvx/indicator/params.h`, under the
snake-case name of the row:

```cpp
{"my_indicator", {{{"period", 1}}}, 1},
```

The C++ class accepts any value and answers NaN for a window it cannot fill.
Python checks this table instead and raises `E_IND_001`.

## 3. Bind it to Python

In `python/indicator_bindings.h`, include the new header and add the class
next to the others. The helper follows the `Kind` of the registry row:

```cpp
bindSingleIndicator<lrvx::indicator::MyIndicator>(m, "MyIndicator")
    .def(checkedInit<lrvx::indicator::MyIndicator, size_t>("my_indicator"),
         py::arg("period"));
```

| Kind | Helper |
|---|---|
| `SingleInput` | `bindSingleIndicator` |
| `BarInput` | `bindBarIndicator` |
| `HighLowInput` | `bindHighLowIndicator` |
| `OhlcInput` | `bindOhlcIndicator` |
| `PairInput` | `bindPairIndicator` |
| `MultiOutput` | none: write the `py::class_` by hand, as `MACD` and `Bollinger` do |

The built-in indicators also have a batch function, such as
`lrvx.ema(arr, period)`. It is a separate `m.def` in the same file:

```cpp
m.def(
    "my_indicator", [](lrvx_py::Series<double, "input"> input, size_t period)
    { return computeSingle(checkedIndicator<lrvx::indicator::MyIndicator>("my_indicator", period), input); },
    py::arg("input"), py::arg("period"));
```

## 4. Add it to the tests

| File | What to add |
|---|---|
| `tests/test_streaming_parity.cpp` | The header, a case that compares `update()` with `compute()`, and the class name in `CoversEveryRegistryRow` |
| `tests/support/streaming_indicator_cases.h` | The header and the constructor arguments in `kCases`. `tests/test_indicator_graph_streaming.cpp` takes its cases from here |
| `tests/test_indicator_streaming_cost.cpp` | A `checkNoAllocation` line |
| `python/tests/test_indicator_param_floors.py` | A row in `ROWS` with the class, its smallest arguments and the batch function |

Three of these fail until you add the row: the parity test, the graph test
and the Python one. The cost test does not notice a missing indicator.

## 5. Build, regenerate, run the tests

```sh
cmake --build build
python3 scripts/gen_indicator_docs.py
python3 scripts/gen_pyi_stubs.py
ctest --test-dir build
PYTHONPATH=build/python python3 python/tests/test_indicator_param_floors.py
```

`gen_indicator_docs.py` rewrites the table in the
[Python indicator reference](../reference/python/indicators.md), and
`gen_pyi_stubs.py` the type stubs. CI fails when either is out of date.

You now have:

- `lrvx::indicator::MyIndicator` in C++ with `compute()` (batch) and
  `update()`/`value()`/`ready()`/`reset()` (streaming) on the same instance.
- `lrvx.MyIndicator(...)` in Python with `compute(arr)` and
  `update(v)` / `value` / `ready` / `reset()` on the same instance.
- `"MyIndicator"` in `lrvx.list_indicators()`.

Batch and streaming agree **by construction**: `update()` runs one `step()` of the
instance's kernel and `compute()` runs the same `step()` over the whole input
on a fresh kernel, so there is no separate streaming logic to drift. The
parity test compares every step bit for bit.

## Reading the existing indicators

Every indicator listed in `registry.def` (EMA, SMA, RSI, ATR, MACD, ...)
follows exactly this pattern. Look at any `include/lrvx/indicator/<name>.h`
for a working example.

## Cost of a streaming update

An `update()` is one kernel step. The mixin keeps no input history, so the
cost of a step depends only on the indicator's parameters. Recursive
indicators (SMA's running sum, EMA, RMA, RSI, DEMA, TEMA, Slope, ATR, MACD)
step in O(1). Indicators that recompute their window each step to keep the
exact numerics of a two-pass computation (Skewness, Kurtosis, RollingZScore,
Correlation, AutoCorrelation, ShannonEntropy, WMA, HMA, KAMA, CCI, CHOP, Bollinger,
Stochastic, ParkinsonVol, RogersSatchellVol) step in O(period). Memory is a
ring buffer of at most the last `period` inputs, allocated when the indicator
is constructed.
