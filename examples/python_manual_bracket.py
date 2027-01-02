"""Take-profit and stop placed from the entry fill, the survivor cancelled.

The strategy reacts to `on_fill`, the callback every fill arrives on. In a
backtest a market entry can fill before `market_buy` returns its id, so the
entry is recognised by side, not by comparing ids.

Both exits are sized to the whole position and placed again on every entry
fill, so an entry that fills in pieces stays covered.
"""
import numpy as np

import lrvx

TICK = 0.01


def to_tick(price):
    # A trigger between ticks is rejected and leaves the position unprotected.
    return round(round(price / TICK) * TICK, 2)


class ManualBracket(lrvx.Strategy):
    def __init__(self, symbols):
        super().__init__(symbols)
        self.entered = False
        self.tp_id = None
        self.sl_id = None

    def on_trade(self, ctx, trade):
        if not self.entered:
            self.entered = True
            self.market_buy(1.0)

    def on_fill(self, ctx, ev):
        if ev.side == "buy":
            self.cancel_exits()
            size = ctx.position
            self.tp_id = self.take_profit_market(
                "sell", trigger=to_tick(ev.fill_price * 1.06), qty=size)
            self.sl_id = self.stop_market(
                "sell", trigger=to_tick(ev.fill_price * 0.98), qty=size)
        elif ctx.is_flat():
            self.cancel_exits(filled=ev.order_id)

    def cancel_exits(self, filled=None):
        for order_id in (self.tp_id, self.sl_id):
            if order_id is not None and order_id != filled:
                self.cancel_order(order_id)
        self.tp_id = self.sl_id = None


def run(prices):
    registry = lrvx.SymbolRegistry()
    btc = registry.add_symbol("binance", "BTCUSDT", tick_size=TICK)
    bt = lrvx.BacktestRunner(registry, fee_rate=0.0, initial_capital=10_000.0)
    bt.set_strategy(ManualBracket([btc]))
    ts = 1_700_000_000_000_000_000 + np.arange(len(prices), dtype=np.int64) * 1_000_000_000
    return bt.run_ohlcv(ts, np.asarray(prices, dtype=float), "BTCUSDT")


def main():
    # Entry at 50 000: take-profit at 53 000, stop at 49 000.
    fall = run(np.arange(50_000.0, 45_000.0, -50.0))
    rally = run(np.arange(50_000.0, 56_000.0, 50.0))
    # Up through the take-profit, then down through where the stop was. A stop
    # left behind would sell again and open a short. net_pnl counts closed
    # trades only, so that short would show in final_equity.
    round_trip = run(np.concatenate([np.arange(50_000.0, 53_500.0, 50.0),
                                     np.arange(53_500.0, 45_000.0, -50.0)]))

    print(f"fall       : {fall['net_pnl']:.0f}")
    print(f"rally      : {rally['net_pnl']:.0f}")
    print(f"round trip : {round_trip['net_pnl']:.0f}")

    assert round(fall["net_pnl"]) == -1_000
    assert round(rally["net_pnl"]) == 3_000
    assert round(round_trip["net_pnl"]) == 3_000
    assert round(round_trip["final_equity"]) == 13_000


if __name__ == "__main__":
    main()
