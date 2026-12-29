"""A pool deposit or withdrawal is for the on-chain connector: BacktestRunner
opens no order for it, and the orders emitted next to it fill as usual.
"""
from __future__ import annotations

import numpy as np

import lrvx


class Mixed(lrvx.Strategy):
    def __init__(self, symbols):
        super().__init__(symbols)
        self.sent = {}
        self.updates = []

    def on_trade(self, ctx, trade):
        if self.sent:
            return
        self.sent["provide"] = self.emit_provide_liquidity(ctx.symbol_id, 90.0, 110.0, 5.0)
        self.sent["buy"] = self.emit_market_buy(ctx.symbol_id, 1.0)
        self.sent["withdraw"] = self.emit_withdraw_liquidity(ctx.symbol_id, 5.0)

    def on_order_update(self, ctx, event):
        self.updates.append((event.order_id, event.status))


def test_liquidity_signals_open_no_orders():
    reg = lrvx.SymbolRegistry()
    sym = reg.add_symbol("test", "ETH-USDC", 0.01)
    runner = lrvx.BacktestRunner(reg, 0.0, 10_000.0)
    strategy = Mixed([sym])
    runner.set_strategy(strategy)
    ts = np.arange(4, dtype=np.int64) * 1_000_000_000 + 1_700_000_000_000_000_000
    runner.run_ohlcv(ts, np.full(4, 100.0), "ETH-USDC")

    assert len(set(strategy.sent.values())) == 3
    assert {order_id for order_id, _ in strategy.updates} == {strategy.sent["buy"]}
    assert strategy.position(sym) == 1.0
