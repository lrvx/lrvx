# SignalPath

What happens to a signal between the strategy that emits it and the venue in a live host. [`Runner`](runner.md) and [`LiveEngine`](live_engine.md) each have one, reached with `signals()`.

Lives at `include/lrvx/live/signal_path.h`.

```cpp
class SignalPath
{
 public:
  using Gate = std::function<bool(const Signal&)>;
  using Observer = std::function<void(const Signal&)>;

  void setKillSwitch(Gate gate);
  void setOrderValidator(Gate gate);
  void setRiskManager(Gate gate);
  void setPnLTracker(Observer observer);
  void setStorageSink(Observer observer);
  void setExecutor(const std::shared_ptr<IOrderExecutor>& executor);
  void setTraceRecorder(std::shared_ptr<run::TraceRecorder> recorder);
  void setTraceFeedTsNs(int64_t ts) noexcept;
  void setRefusalHandler(SignalRefusalHandler handler);
};
```

An empty function or a null pointer detaches. The parts can be swapped from any thread while signals are on their way, except the refusal handler, which is set before the first signal.

## The order of a signal

1. The trace recorder captures it. A record that cannot be written costs the record and not the order; the log says so once for a recorder.
2. The gates are asked: kill switch, order validator, risk manager. The first one that answers `false` drops the signal.
3. `onSignal` of the host sees it.
4. The executor gets the order, cancel or replace it stands for.
5. The PnL tracker and the storage sink see it.

All of it runs on the thread that emits.

The gates are not asked about a Cancel, a CancelAll, a reduce-only order or a Modify that surely adds no risk, as in [`BacktestRunner`](../backtest/backtest_runner.md). Any other Modify is shown to them as the order it would become.

An `onSignal` that places orders itself sends them twice when an executor is attached as well.

## Modify

A Modify carries an id, a new price and a new quantity. The rest of the order comes from the record the path keeps while a gate or an executor is attached. A Modify of an order that is not on record is refused: the executor is sent nothing, and `onSignal` sees it only when an executor is attached. An order leaves the record with its cancel or when `orderClosed()` names it.

## Refusals

```cpp
struct SignalRefusal
{
  const Signal& signal;
  std::string_view token;
  const std::string& reason;
};
```

A signal that a gate drops, or a Modify of an unknown order, goes to the refusal handler, on the thread that emitted. `token` is one of `kill_switch`, `order_validator`, `risk_manager` and `unknown_order`; `reason` is a sentence for a log. Without a handler the reason is logged as a warning.

The strategy that sent the order is told as well, by an [order event](runner.md#refused-orders).
