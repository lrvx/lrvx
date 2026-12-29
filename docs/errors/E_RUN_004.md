---
code: E_RUN_004
title: Order from another thread during a backtest
severity: error
since: 0.12.3
---

# E_RUN_004 — Order from another thread during a backtest

A strategy sent, changed or cancelled an order from one thread while its
backtest was running on another. During a run, orders come from the strategy's
own callbacks (`on_start`, `on_trade`, `on_bar`, `on_fill` and so on). The order
is refused at once, whatever its symbol, and the run goes on.

A backtest holds a symbol's lock for as long as that symbol's handler runs. An
order for the symbol from another thread would wait for the lock while holding
the GIL, the handler needs the GIL to finish, and the process would hang.

## How to fix

=== "Python"

    ```python
    import queue

    class MyStrategy(lrvx.Strategy):
        def __init__(self, symbols):
            super().__init__(symbols)
            self.wanted = queue.SimpleQueue()

        def on_trade(self, ctx, trade):
            # Other threads put into self.wanted; the handler sends.
            while not self.wanted.empty():
                side, qty = self.wanted.get()
                if side == "buy":
                    self.market_buy(qty)
                else:
                    self.market_sell(qty)
    ```

If the other thread only computes something, let it return the result and send
the order in the handler that waited for it.

## When this fires

- A timer or a worker thread calls `strategy.market_buy(...)` while `run_tape`,
  `run_bars` or another `run_*` call is in progress.
- A handler starts a thread, or gives work to a pool, and that work sends the
  order.

Calls that only read, such as `position()` or `ctx`, are not refused: they wait
for the run's next callback or its end. Orders sent before the run, after it,
or through a live `Runner` are not affected.
