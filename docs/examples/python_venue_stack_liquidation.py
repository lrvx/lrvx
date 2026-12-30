"""Fees, funding and liquidation inside a BacktestRunner replay.

After `set_venue_stack` the run keeps the stack's account: it starts flat with
the account's equity, books every fill and fee, pays funding from the stack's
schedule and liquidates the account when it goes under water. The strategy
does nothing for it, and the stats and the account hold the same numbers.

A stack comes with a funding rate of 0, so set a rate or load a tape.

If your strategy keeps the account itself, with `open_position`,
`close_position`, `add_equity` and `on_mark`, pass
`set_venue_stack(stack, track_account=False)`. The run then uses only the fills
and fees of the stack. Without it, a strategy that writes to the account stops
the run with an error.
"""
import numpy as np

import lrvx


class BuyAndHold(lrvx.Strategy):
    def __init__(self, symbols, size):
        super().__init__(symbols)
        self.size = size
        self.entered = False

    def on_trade(self, ctx, trade):
        self.enter()

    def on_bar(self, ctx, bar):
        self.enter()

    def enter(self):
        if not self.entered:
            self.entered = True
            self.market_buy(self.size)


def run(prices, size, bars):
    registry = lrvx.SymbolRegistry()
    btc = registry.add_symbol("binance", "BTCUSDT", tick_size=0.01)
    stack = lrvx.VenueStack.binance_um_futures(account_id=42, equity=10_000.0)
    stack.funding().set_constant_rate(0.0001)
    bt = lrvx.BacktestRunner(registry)  # the capital is the account's equity
    bt.set_strategy(BuyAndHold([btc], size))
    bt.set_venue_stack(stack)

    # One price every ten minutes, from 22:13 UTC: funding is due at 00:00 and 08:00.
    px = np.asarray(prices, dtype=float)
    step = 600_000_000_000
    ts = 1_700_000_000_000_000_000 + np.arange(len(px), dtype=np.int64) * step
    if bars:
        stats = bt.run_bars(ts, ts + step, px, px, px, px,
                            np.full(len(px), 100.0), "BTCUSDT")
    else:
        stats = bt.run_ohlcv(ts, px, "BTCUSDT")
    return stack, stats, bt.funding_payments()


def main():
    fall = np.arange(50_000.0, 40_000.0, -100.0)
    rally = np.arange(50_000.0, 60_000.0, 100.0)

    for bars in (False, True):
        name = "bars  " if bars else "trades"

        # 2 BTC on 10 000 of equity is 10x: liquidated near 45 200.
        stack, stats, payments = run(fall, size=2.0, bars=bars)
        print(f"{name} fall : liquidations={stats['liquidations']} "
              f"funding={stats['total_funding']:.2f} "
              f"final_equity={stats['final_equity']:.2f}")
        assert stats["liquidations"] == 1
        assert stack.account().position_count() == 0
        assert 0.0 <= stats["final_equity"] < 1_000.0
        assert stack.account().equity() == stats["final_equity"]
        assert len(payments["amount"]) == 1

        # Nobody is liquidated on the way up. The long pays funding twice.
        stack, stats, payments = run(rally, size=0.1, bars=bars)
        print(f"{name} rally: liquidations={stats['liquidations']} "
              f"funding={stats['total_funding']:.2f} "
              f"final_equity={stats['final_equity']:.2f}")
        assert stats["liquidations"] == 0
        assert len(payments["amount"]) == 2
        assert abs(sum(payments["amount"]) - stats["total_funding"]) < 1e-6
        assert stats["final_equity"] > 10_000.0


if __name__ == "__main__":
    main()
