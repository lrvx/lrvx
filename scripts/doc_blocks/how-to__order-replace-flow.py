given_tape("tape", books=False)
reg = lrvx.SymbolRegistry()
btc = reg.add_symbol("binance", "BTCUSDT", tick_size=0.01)


def watcher_sees_lost_replaces():
    class Racer(ReplaceWatcher):
        """Moves a bid away a second after placing it, often too late."""
        trades = 0

        def on_trade(self, ctx, trade):
            self.trades += 1
            if self.trades % 5 == 1:
                self.bid = self.limit_buy(round(trade.price - 0.01, 2), 0.1)
            elif self.trades % 5 == 2:
                self.modify_order(self.bid, round(trade.price - 5, 2), 0.1)
            elif self.trades % 5 == 0:
                self.cancel_order(self.bid)

    racer = Racer([btc])
    runner = lrvx.BacktestRunner(reg, replace_ack_latency_ns=1_500_000_000)
    runner.set_strategy(racer)
    runner.run_tape("tape")
    assert racer.replaces_lost > 0


AFTER = {"class ReplaceWatcher(lrvx.Strategy):": watcher_sees_lost_replaces}
