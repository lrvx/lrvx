# Extension Hook Pattern

How to add a callback hook to lrvx (PnLTracker, RiskManager, Executor, etc.) and make it available in Python.

If you're consuming a hook (writing a `RiskManager` in Python, say), see [Python](../bindings/python.md) instead. This guide is for adding the *hook itself*.

## What a hook is

A hook is a Python class that the user subclasses and the engine calls at a specific point. The Python module has nine:

| Hook                      | What it does                                                  |
|---------------------------|---------------------------------------------------------------|
| `PnLTracker`              | Observes every emitted signal, computes PnL                   |
| `StorageSink`             | Persists every emitted signal                                 |
| `RiskManager`             | Pre-trade gate; can drop a signal                             |
| `KillSwitch`              | Halts trading globally                                        |
| `OrderValidator`          | Per-order validation                                          |
| `MarketDataRecorderHook`  | Receives every trade/book update fed in                       |
| `Executor`                | Replaces SimulatedExecutor with a real broker / paper-trading |
| `ExecutionListener`       | Observes order lifecycle (fills / rejects / etc.)             |
| `ReplaySource`            | Custom event source. No runner in the Python module takes one |

Plus `set_log_callback` (single function, not a class).

## Two runners, two shapes

| Runner | What it takes |
|---|---|
| `lrvx.Runner` | A function of a `lrvx::Signal`. The hooks belong to `lrvx::SignalPath`, which the synchronous runner and the live engine behind `threaded=True` share |
| `lrvx.BacktestRunner` | An object that implements the engine's own interface, such as `lrvx::IRiskManager` |

`Executor` and the market data recorder are objects on both sides: `lrvx::IOrderExecutor` and `lrvx::IMarketDataRecorder`.

The pieces of a hook are:

```
1. The place that fires it    include/lrvx/live/signal_path.h, src/live/signal_path.cpp
2. Python class               python/hook_bindings.h
3. Adapter for BacktestRunner python/hook_bindings.h, namespace cxx_adapters
4. Setters and class          python/strategy_bindings.h
```

In the snippets below `Xxx` stands for the name of the new hook.

## Step 1: fire it in the core

For everything that looks at a signal the place is `SignalPath`: a pre-trade gate is asked in `passesGates()`, an observer is called at the end of `send()`, and the order goes to the executor in between. A new observer is a slot, a setter and a call:

```cpp
// signal_path.h
void setXxx(Observer observer);
Attached<Observer> _xxx;

// signal_path.cpp
void SignalPath::setXxx(Observer observer)
{
  _xxx.exchange(slotValue(std::move(observer)));
}

void SignalPath::send(const Signal& signal, const Observer& onSignal)
{
  ...
  notify(_xxx, signal);
}
```

A C++ strategy can use the hook from here on: `runner.signals().setXxx(...)`. Test it in `tests/test_signal_path.cpp`.

### Ownership: why a bare pointer is not enough

`send()` runs on the consumer threads of the live engine, and a setter can run on any other thread at any moment, including the moment a consumer is inside the hook. So the slot is a `lrvx::Attached<T>` (`include/lrvx/live/attached.h`), and whoever fires the hook takes a strong reference first:

```cpp
// get() keeps the object alive for the rest of this scope, no matter who
// swaps it out meanwhile.
if (const auto xxx = _xxx.get())
{
  (*xxx)(signal);
}
```

A hook with a lifecycle (`start` / `stop`) goes into an `AttachedSubsystem<T>`: attached to a running host it is started at once, and replacing it stops the previous one.

## Step 2: Python class

In [`python/hook_bindings.h`](../../python/hook_bindings.h):

```cpp
class PyXxx
{
 public:
  void on_event(const PySignal& /*signal*/) {}
};
```

Its methods are what `super()` gets to: they do nothing, or give the default answer of a gate. The engine never calls them. It calls the method of the Python object by name, with `callHook` from [`python/handler_call.h`](../../python/handler_call.h). There is no trampoline class: `PYBIND11_OVERRIDE` takes a call that arrives while the same method runs for one through `super()`, and an event caused inside the hook would be lost.

`observerOf()` and `gateOf()` in the same header turn a hook into the function `SignalPath` takes. They take the GIL, contain what Python raises and hold the hook, so an observer or a gate of a live runner needs nothing more.

### Rules for a call into Python

1. **Take the GIL.** Use the `invokeUnderGil` helper. The live engine calls from C++ threads, where the GIL is *not* held.
2. **Never let a Python exception out.** The helper catches it and sends its text to the engine log. An exception that unwinds into the engine leaves an event half delivered, and on one of the engine's threads it ends the process.
3. **A gate that did not answer denies.** Start with `bool allowed = false;` and set it inside the lambda, as `gateOf` does. A callable that raised then drops the signal.
4. **Hold a `shared_ptr` to the hook.** `std::shared_ptr<PyXxx>` is also the holder type in the pybind11 class registration. It does not keep the Python half of the object alive; `py::keep_alive<1, 2>()` on the setter does.

## Step 3: adapter for BacktestRunner

`BacktestRunner` takes the engine's interfaces. In `namespace cxx_adapters`, derive from the interface and call the Python object under the same helper:

```cpp
class PyXxxCxxAdapter : public lrvx::IXxx
{
 public:
  explicit PyXxxCxxAdapter(std::shared_ptr<PyXxx> delegate) : _delegate(std::move(delegate)) {}
  void onEvent(const lrvx::Order& order) override
  {
    invokeUnderGil([&] { callHook(_delegate, "on_event", pySignalFromOrder(order)); });
  }

 private:
  std::shared_ptr<PyXxx> _delegate;
};
```

## Step 4: setters and registration

In [`python/strategy_bindings.h`](../../python/strategy_bindings.h):

- `set_xxx` on `PyRunner`, for both kinds of live runner:

```cpp
void set_xxx(std::shared_ptr<PyXxx> hook)
{
  signals().setXxx(cxx_adapters::observerOf(std::move(hook), "on_event", "Xxx.on_event"));
}
```

- `set_xxx` on `PyBacktestRunner`, which owns the adapter from step 3.
- The setters are registered with `py::keep_alive<1, 2>()`. `None` detaches.
- The class itself, in the registration block:

```cpp
py::class_<lrvx::PyXxx, std::shared_ptr<lrvx::PyXxx>>(m, "Xxx")
    .def(py::init<>())
    .def("on_event", &lrvx::PyXxx::on_event, py::arg("signal"));
```

User code:

```python
class MyXxx(lrvx.Xxx):
    def on_event(self, sig):
        ...

runner.set_xxx(MyXxx())
```

## Tests

Follow the existing cases in [`python/tests/test_hooks.py`](../../python/tests/test_hooks.py). A test should: subclass the hook → attach it to a runner → fire a scenario → assert the callback ran the expected number of times with the expected payload. A gate also needs a case where the callable raises and the signal is dropped.

## Checklist

- [ ] Slot, setter and call in the core, held by `Attached` / `AttachedSubsystem`
- [ ] A C++ test next to the ones of `SignalPath`
- [ ] Python class in `hook_bindings.h`
- [ ] Adapter, if `BacktestRunner` takes the hook
- [ ] Setters with `py::keep_alive<1, 2>()` and class registration in `strategy_bindings.h`
- [ ] Tests in `python/tests/`
- [ ] `scripts/gen_pyi_stubs.py` run, stubs committed; then the generators from the [docs sync chain](ci-pipeline.md#the-docs-sync-chain)
