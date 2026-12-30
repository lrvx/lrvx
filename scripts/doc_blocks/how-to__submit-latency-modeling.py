reg = lrvx.SymbolRegistry()
btc = reg.add_symbol("binance", "BTCUSDT", tick_size=0.01)


class BuyOnce(lrvx.Strategy):
    sent, accepted = None, None

    def on_trade(self, ctx, trade):
        if self.sent is None:
            self.sent = trade.exchange_ts_ns
            self.market_buy(0.01)

    def on_order_update(self, ctx, ev):
        if ev.status == "ACCEPTED":
            self.accepted = ev.exchange_ts_ns


def acks_are_late():
    given_tape("tape", step=1_000_000)
    strategy = BuyOnce([btc])
    bt.set_strategy(strategy)
    bt.run_tape("tape")
    assert 3_000_000 <= strategy.accepted - strategy.sent <= 8_000_000

    ex.on_best_levels(btc.id, 99.0, 5.0, 100.0, 5.0)
    ex.submit_order(1, "buy", 100.0, 1.0, "limit", btc.id)
    assert not ex.fills_list()
    ex.advance_clock(8_000_000)
    ex.on_best_levels(btc.id, 99.0, 5.0, 100.0, 5.0)
    assert ex.fills_list()


AFTER = {"import lrvx": acks_are_late}
