"""Liquidation inside a BacktestRunner replay.

`set_venue_stack` gives the runner the stack's fills and fees. The stack's
Account stays empty until the strategy writes its position there, and an
account with no position is never liquidated.

The liquidation engine is detached from the stack's executor. Attached, it
closes by sending a market order into the same replay: the order comes back to
the strategy's own `on_fill`, and on bars it fills one bar later, after the
walk has already reported no liquidation. Detached, the walk settles the
account on the spot at the mark plus the profile's slippage, and the strategy
closes its own position.
"""
import numpy as np

import lrvx


class Margined(lrvx.Strategy):
    def __init__(self, symbols, stack, size, take_profit):
        super().__init__(symbols)
        self.acct = stack.account()
        self.fees = stack.fees()
        self.liq = stack.liquidation()
        self.liq.set_executor(None)
        self.symbol = int(symbols[0])
        self.size = size
        self.take_profit = take_profit
        self.entered = False
        self.liquidated = False

    def on_trade(self, ctx, trade):
        self.step(ctx, trade.price)

    def on_bar(self, ctx, bar):
        self.step(ctx, bar.close)

    def step(self, ctx, price):
        if self.liquidated:
            return
        outcome = self.liq.on_mark(self.symbol, price)
        if outcome["liquidations_count"] > 0:
            self.liquidated = True
            self.close_position()
        elif not self.entered:
            self.entered = True
            self.market_buy(self.size)
        elif price >= self.take_profit and ctx.is_long():
            self.close_position()

    def on_fill(self, ctx, ev):
        if self.liquidated:
            return  # the walk has settled the account already
        # open_position adds a leg and never nets, so realise the old leg at
        # the fill price and open one for what the strategy holds now.
        self.acct.set_mark(self.symbol, ev.fill_price)
        self.acct.close_position(self.symbol)
        if not ctx.is_flat():
            self.acct.open_position(self.symbol, ctx.position, ev.fill_price)
        self.acct.add_equity(-self.fees.fee_for(
            ts_ns=ev.exchange_ts_ns, notional=ev.fill_qty * ev.fill_price,
            is_maker=ev.is_maker))


def run(prices, size, bars):
    registry = lrvx.SymbolRegistry()
    btc = registry.add_symbol("binance", "BTCUSDT", tick_size=0.01)
    stack = lrvx.VenueStack.binance_um_futures(account_id=42, equity=10_000.0)
    bt = lrvx.BacktestRunner(registry, fee_rate=0.0004, initial_capital=10_000.0)
    bt.set_strategy(Margined([btc], stack, size, take_profit=51_000.0))
    bt.set_venue_stack(stack)

    px = np.asarray(prices, dtype=float)
    ts = 1_700_000_000_000_000_000 + np.arange(len(px), dtype=np.int64) * 1_000_000_000
    if bars:
        stats = bt.run_bars(ts, ts + 999_999_999, px, px, px, px,
                            np.full(len(px), 100.0), "BTCUSDT")
    else:
        stats = bt.run_ohlcv(ts, px, "BTCUSDT")
    return stack, stats


def main():
    fall = np.arange(50_000.0, 40_000.0, -100.0)
    rally = np.arange(50_000.0, 52_000.0, 100.0)

    for bars in (False, True):
        name = "bars  " if bars else "trades"

        # 2 BTC on 10 000 of equity is 10x: liquidated near 45 200.
        stack, stats = run(fall, size=2.0, bars=bars)
        left = stack.account().equity()
        print(f"{name} fall : liquidations={stack.liquidation().liquidations_count()} "
              f"account={left:.2f}")
        assert stack.liquidation().liquidations_count() == 1
        assert stack.account().position_count() == 0
        assert 0.0 <= left < 1_000.0

        # Nobody is liquidated on the way up, so both ledgers agree.
        stack, stats = run(rally, size=0.1, bars=bars)
        print(f"{name} rally: liquidations={stack.liquidation().liquidations_count()} "
              f"account={stack.account().equity():.2f} runner={stats['final_equity']:.2f}")
        assert stack.liquidation().liquidations_count() == 0
        assert abs(stack.account().equity() - stats["final_equity"]) < 1e-6
        assert stats["final_equity"] > 10_000.0


if __name__ == "__main__":
    main()
