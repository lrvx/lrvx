---
code: E_RUN_005
title: Exchange read during a receive-time backtest
severity: error
---

# E_RUN_005 — Exchange read during a receive-time backtest

A strategy read the fills of its runner, or a part of its `VenueStack`, while a
run with `strategy_time="receive"` was in progress.

In such a run the strategy is behind the exchange, and these are the exchange:
they already hold fills that the strategy hears of only when the report has
arrived. A live strategy could not know them, so the read is refused.

## How to fix

Ask the strategy, which knows what has arrived:

=== "Python"

    ```python
    class MyStrategy(lrvx.Strategy):
        def on_trade(self, ctx, trade):
            # Not stack.account().position_count().
            if self.position() == 0:
                self.market_buy(1.0)
    ```

The position, the entry price, the open orders and the order statuses of the
strategy are all of the moment it has got to. If it needs its balance, add up
`on_fill`. Read the stack and the fills of the runner before the run or after it.

## When this fires

During `run_tape` or `run_tapes` of a `BacktestRunner` built with
`strategy_time="receive"`, on a call of

- any method of `stack.executor()`, `stack.account()`, `stack.liquidation()` or
  `stack.fees()`, also one that was looked up before the run;
- `runner.session_fills()` or `runner.session_fills_list()`.

With `strategy_time="exchange"`, the default, the strategy and the exchange are
at the same moment and nothing is refused.
