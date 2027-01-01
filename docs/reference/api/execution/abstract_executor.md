# IOrderExecutor

`IOrderExecutor` defines the interface for components responsible for submitting, canceling, and replacing orders. It acts as the execution gateway in both simulated and live environments.

```cpp
struct OCOParams
{
  Order order1;
  Order order2;
};

class IOrderExecutor : public ISubsystem {
public:
  virtual ~IOrderExecutor() = default;

  virtual void submitOrder(const Order& order) = 0;

  // Batch submit; the default walks the batch through submitOrder. A venue
  // adapter with a real batch endpoint overrides this and advertises it via
  // capabilities().supportsBatchSubmit.
  virtual void submitOrders(std::span<const Order> orders);

  virtual void cancelOrder(OrderId orderId) {}
  virtual void cancelAllOrders(SymbolId symbol) {}
  virtual void replaceOrder(OrderId oldOrderId, const Order& newOrder) {}

  // OCO: one-cancels-other
  virtual void submitOCO(const OCOParams& params) {}

  // False for each of the four above that this executor leaves empty
  virtual bool implements(ExecutorCall call) const { return true; }

  // Capability discovery
  virtual ExchangeCapabilities capabilities() const { return ExchangeCapabilities::none(); }
};
```

## Purpose

* Abstract execution interface used by strategies and internal components to place and manage orders.

## Order Management

| Method           | Description                                            |
| ---------------- | ------------------------------------------------------ |
| `submitOrder`    | Sends a new order to the execution venue or simulator. |
| `submitOrders`   | Sends one tick's orders together. The default loops `submitOrder`; an adapter for a venue with a native batch endpoint coalesces them into one request and advertises `supportsBatchSubmit`. |
| `cancelOrder`    | Cancels a previously submitted order by ID.            |
| `cancelAllOrders`| Cancels all pending orders for a given symbol.         |
| `replaceOrder`   | Replaces an existing order with new parameters.        |

## Calls an executor leaves out

`submitOrder` is required. The other calls have empty defaults, so an executor that leaves one out
says so in `implements`:

```cpp
bool implements(ExecutorCall call) const override
{
  return call == ExecutorCall::Cancel || call == ExecutorCall::Replace;
}
```

`Runner`, `LiveEngine` and `BacktestRunner` ask before they call:

| Missing call | What the runner does |
| ------------ | -------------------- |
| `ExecutorCall::CancelAll` | sends `cancelOrder` for every order it has at work on the symbol |
| `ExecutorCall::Cancel` | refuses a cancel, and a cancel-all when `CancelAll` is missing too |
| `ExecutorCall::Replace` | refuses a modify; the order stays as it is |
| `ExecutorCall::SubmitOco` | refuses an OCO signal |

A backtest is not told what a custom executor filled, so its orders at work are all it has sent and not
cancelled: `cancelOrder` may name an order that is already closed.

A refused signal is reported to the refusal handler of `Runner` and `LiveEngine`
(`signals().setRefusalHandler`, a warning in the log without one) or to
`BacktestRunner::setSignalDropHandler`, with the token `unsupported_by_executor`.
A modify and an OCO are also answered by an order event to the strategy, see
[Refused orders](../live/runner.md#refused-orders).

## OCO Orders

```cpp
// Submit two linked orders - when one fills/cancels, the other is auto-canceled
OCOParams params{
  .order1 = takeProfitOrder,
  .order2 = stopLossOrder
};
executor->submitOCO(params);
```

| Method     | Description                                                   |
| ---------- | ------------------------------------------------------------- |
| `submitOCO`| Submits two linked orders (one-cancels-other).                |

## Capability Discovery

```cpp
auto caps = executor->capabilities();
if (caps.supportsOCO) {
  executor->submitOCO(params);
} else {
  // Handle OCO manually
}
```

| Method        | Description                                           |
| ------------- | ----------------------------------------------------- |
| `capabilities`| Returns `ExchangeCapabilities` describing what the executor supports. |

See [ExchangeCapabilities](exchange_capabilities.md) for full capability list.

## Notes

* Implements `ISubsystem`, enabling lifecycle coordination via `start()` and `stop()`.
* Can be backed by mocks, simulators, or real exchange adapters.
* Actual routing and fill simulation logic resides in concrete subclasses.
* Every method but `submitOrder` has a default.
