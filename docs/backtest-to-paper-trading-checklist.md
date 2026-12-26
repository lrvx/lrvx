# Backtest to paper trading checklist

Use this checklist when moving a strategy from a backtest to paper trading.

1. Record the data period, instrument and strategy settings used in the backtest.
2. Confirm that fees, slippage assumptions and position sizing are written down.
3. Start paper trading with the same settings before making any tuning changes.
4. Compare the first paper trades with the backtest logic, including entry timing and order size.
5. Note every difference caused by live data delays, rejected orders or partial fills.
6. Review the results after a fixed sample of trades rather than after a single winning or losing trade.

This keeps the comparison fair and makes it easier to explain why paper results differ from the backtest.
