registry = lrvx.SymbolRegistry()
BTC = registry.add_symbol("binance", "BTCUSDT", tick_size=0.01).id
ETH = registry.add_symbol("binance", "ETHUSDT", tick_size=0.01).id
now = T0
given_csv("btcusdt.csv")


class SmaCross(lrvx.Strategy):
    def __init__(self, symbols):
        super().__init__(symbols)
        self.fast, self.slow = lrvx.SMA(10), lrvx.SMA(30)

    def on_trade(self, ctx, trade):
        fast, slow = self.fast.update(trade.price), self.slow.update(trade.price)
        if slow is None:
            return
        if fast > slow and ctx.is_flat():
            self.market_buy(1.0)
        elif fast < slow and ctx.is_long():
            self.close_position()


my_strategy = SmaCross([BTC])


liquidated = None
SUBST = {'print("liquidated:", outcome["liquidated"])':
         'liquidated = outcome["liquidated"]; print("liquidated:", liquidated)'}


def position_is_liquidated():
    # 5 BTC from 50_000 on an equity of 10_000: at 48_000 nothing is left.
    assert liquidated and exec_.fill_count == 1 and acct.position_count() == 0
    assert fee_paid > 0


def the_stack_fills_and_bills():
    assert stats["total_trades"] and stack.executor().fill_count >= 2 * stats["total_trades"]


AFTER = {
    "acct.open_position(symbol=BTC, quantity=5.0, entry_price=50_000.0)": position_is_liquidated,
    "runner.set_venue_stack(stack)": the_stack_fills_and_bills,
}
