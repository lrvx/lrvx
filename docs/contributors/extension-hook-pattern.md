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

## Two paths to the engine

| Runner | How the hook reaches it |
|---|---|
| `lrvx.Runner` | Through the [internal C layer](architecture-overview.md#the-internal-c-layer): a struct of C function pointers that the runner calls |
| `lrvx.BacktestRunner` | Through a C++ adapter that implements the engine's own interface, such as `lrvx::IRiskManager` |

A hook that should work in both needs both. The pieces are:

```
1. Callback struct        include/lrvx/capi/lrvx_capi.h
2. C++ implementation     src/capi/lrvx_capi.cpp
3. Python class + bridge  python/hook_bindings.h
4. C++ adapter            python/hook_bindings.h, namespace cxx_adapters
5. Setters and class      python/strategy_bindings.h
```

In the snippets below `Xxx` stands for the name of the new hook.

## Step 1: callback struct

In [`include/lrvx/capi/lrvx_capi.h`](../../include/lrvx/capi/lrvx_capi.h):

```cpp
typedef void* LrvxXxxHandle;

typedef void (*LrvxXxxOnEventFn)(void* user_data, const LrvxSignal* sig);

typedef struct {
  LrvxXxxOnEventFn on_event;
  void* user_data;
} LrvxXxxCallbacks;

LrvxXxxHandle lrvx_xxx_create(LrvxXxxCallbacks callbacks);
void lrvx_xxx_destroy(LrvxXxxHandle xxx);
void lrvx_runner_set_xxx(LrvxRunnerHandle runner, LrvxXxxHandle xxx);
void lrvx_live_engine_set_xxx(LrvxLiveEngineHandle engine, LrvxXxxHandle xxx);
```

`lrvx.Runner` is the synchronous runner by default and the live engine with `threaded=True`, so a hook needs both setters.

## Step 2: C++ implementation

In [`src/capi/lrvx_capi.cpp`](../../src/capi/lrvx_capi.cpp), create and destroy go through
[`TrackerRegistry`](../../src/capi/tracker_ownership.h), not `new`/`delete` directly:

```cpp
struct LrvxXxxImpl {
  LrvxXxxCallbacks cb;
};

LrvxXxxHandle lrvx_xxx_create(LrvxXxxCallbacks callbacks) {
  LRVX_CAPI_ENTER_NOHANDLE;
  return static_cast<LrvxXxxHandle>(
      TrackerRegistry<LrvxXxxImpl>::create(LrvxXxxImpl{callbacks}));
  LRVX_CAPI_LEAVE;
}

void lrvx_xxx_destroy(LrvxXxxHandle xxx) {
  LRVX_CAPI_ENTER_DESTROY(xxx);
  TrackerRegistry<LrvxXxxImpl>::destroy(static_cast<LrvxXxxImpl*>(xxx));
  LRVX_CAPI_LEAVE_VOID;
}
```

The `LRVX_CAPI_ENTER_*` / `LRVX_CAPI_LEAVE*` macros catch every exception and reject a null handle. Every function of this layer uses them.

Then **wire the hook into the place that fires it.** For a post-emission observer like PnLTracker, that means storing a slot on the signal handler and calling its `on_event` after the user callback. For a pre-trade gate like RiskManager, that means evaluating it inside `RunnerSignalHandler::onSignal` *before* the user callback. For an executor, that means routing emitted signals to it instead of `SimulatedExecutor`.

### Ownership: why a bare atomic pointer is not enough

A hook fired from `RunnerSignalHandler::onSignal` is reachable from the live engine's bus consumer
threads. `lrvx_xxx_destroy()` can run on a completely different thread, at any moment, including
the moment a consumer thread has already loaded the hook's pointer and is in the middle of calling
into it. Detaching first (`lrvx_runner_set_xxx(runner, NULL)`) only stops *future* dispatches from
picking the pointer up; it does nothing for one already in flight. `new`/`delete` on a bare
`std::atomic<LrvxXxxImpl*>` frees the object out from under that in-flight call — see
`tracker_ownership.h` for the full writeup.

The fix is shared ownership instead of a bare pointer, via `TrackerRegistry<T>` (create/destroy,
keyed by the handle address) and `TrackerSlot<T>` (what the consumer actually holds):

```cpp
// On the consumer (RunnerSignalHandler / LiveEngineImpl):
TrackerSlot<LrvxXxxImpl> _xxx;

void setXxx(LrvxXxxImpl* x) {
  _xxx.set(TrackerRegistry<LrvxXxxImpl>::lookup(x));
}

void onSomething(...) {
  // get() returns a strong reference that keeps the object alive for the
  // rest of this scope, no matter what destroy() does concurrently.
  if (auto x = _xxx.get(); x && x->cb.on_event != nullptr) {
    x->cb.on_event(x->cb.user_data, &payload);
  }
}
```

Lifecycle (`on_start` / `on_stop`) follows the same pattern, balanced against engine `start()` /
`stop()` so attaching mid-run fires `on_start` immediately. Anything that calls straight into
`prev->cb.on_stop(...)` synchronously inside a setter (rather than from a background dispatch
thread) does not need this treatment — the caller's own thread already serializes that access
against a later `destroy()` it makes itself.

## Step 3: Python class and bridge

In [`python/hook_bindings.h`](../../python/hook_bindings.h):

```cpp
class PyXxx {
 public:
  virtual ~PyXxx() = default;
  virtual void on_event(const PySignal& /*sig*/) {}
};

class PyXxxTrampoline : public PyXxx {
 public:
  using PyXxx::PyXxx;
  void on_event(const PySignal& sig) override {
    PYBIND11_OVERRIDE(void, PyXxx, on_event, sig);
  }
};

// The bridge: takes the GIL, contains a Python exception.
inline void xxxOnEventBridge(void* ud, const LrvxSignal* sig) {
  auto* py = static_cast<PyXxx*>(ud);
  invokeUnderGil([&] { py->on_event(pySignalFromC(sig)); });
}

// RAII over the handle.
class PyXxxOwner {
  std::shared_ptr<PyXxx> _delegate;
  LrvxXxxHandle _handle{nullptr};
 public:
  explicit PyXxxOwner(std::shared_ptr<PyXxx> d) : _delegate(std::move(d)) {
    LrvxXxxCallbacks cb{};
    cb.on_event = xxxOnEventBridge;
    cb.user_data = _delegate.get();
    _handle = lrvx_xxx_create(cb);
  }
  ~PyXxxOwner() { if (_handle) lrvx_xxx_destroy(_handle); }
  LrvxXxxHandle handle() const noexcept { return _handle; }
};
```

### Important rules

1. **Acquire the GIL.** Use the `invokeUnderGil` helper. Live engine callbacks fire from C++ consumer threads where the GIL is *not* held.
2. **Never let a Python exception out of the bridge.** The helper catches it and sends its text to the engine log. Letting an exception unwind through a C frame is undefined behaviour.
3. **A gate that did not answer denies.** Start with `uint8_t result = kGateDenied;` and set it inside the lambda, as `riskAllowBridge` does. A callable that raised then drops the signal.
4. **Hold a `shared_ptr` to the user object.** The handle does not own it, and the user's Python object must outlive the handle. `std::shared_ptr<PyXxx>` is also the holder type in the pybind11 class registration.

## Step 4: adapter for BacktestRunner

`BacktestRunner` is a C++ class and takes the engine's interfaces. In `namespace cxx_adapters` of the same header, derive from the interface and call the Python object under the same helper:

```cpp
class PyXxxCxxAdapter : public lrvx::IXxx {
 public:
  explicit PyXxxCxxAdapter(std::shared_ptr<PyXxx> delegate) : _delegate(std::move(delegate)) {}
  void onEvent(const lrvx::Order& order) override {
    invokeUnderGil([&] { _delegate->on_event(pySignalFromOrder(order)); });
  }

 private:
  std::shared_ptr<PyXxx> _delegate;
};
```

## Step 5: setters and registration

In [`python/strategy_bindings.h`](../../python/strategy_bindings.h):

- `set_xxx` on `PyStrategyRunner` and `PyLiveEngine`. Each owns a `PyXxxOwner` and passes its handle to the setter from step 1. `None` detaches.
- `set_xxx` on `PyRunner`, which forwards to whichever of the two is in use.
- `set_xxx` on `PyBacktestRunner`, which owns the adapter from step 4.
- The class itself, in the registration block:

```cpp
py::class_<lrvx::PyXxx, lrvx::PyXxxTrampoline, std::shared_ptr<lrvx::PyXxx>>(m, "Xxx")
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

- [ ] Callback struct, create, destroy and setters in `lrvx_capi.h`
- [ ] C++ implementation wired into the right firing point, through `TrackerRegistry` / `TrackerSlot` if the
      firing point is a live-engine dispatch thread
- [ ] Python class, trampoline, bridge and owner in `hook_bindings.h`
- [ ] C++ adapter, if `BacktestRunner` takes the hook
- [ ] Setters and class registration in `strategy_bindings.h`
- [ ] Tests in `python/tests/`
- [ ] `scripts/gen_pyi_stubs.py` run, stubs committed; then the generators from the [docs sync chain](ci-pipeline.md#the-docs-sync-chain)
