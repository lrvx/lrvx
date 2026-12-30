SUBST = {"/tmp/strategy_state.json": "strategy_state.json"}
registry = lrvx.SymbolRegistry()
sym = registry.add_symbol("binance", "BTCUSDT", tick_size=0.01)


class Before(lrvx.Strategy):
    """The strategy that the page replaces."""

    def on_start(self):
        self.prices = []

    def on_trade(self, ctx, trade):
        self.prices.append(trade.price)

    def on_stop(self):
        SNAPSHOT.write_text(json.dumps({"prices": self.prices}))


runner = lrvx.Runner(registry, on_signal=print)
runner.add_strategy(Before([sym]))
runner.start()
for i in range(50):
    runner.on_trade(sym, 100.0 + i, 1.0, True, T0 + i)


def prices_were_carried_over():
    runner.on_trade(sym, 150.0, 1.0, True, T0 + 50)
    runner.stop()
    saved = json.loads(SNAPSHOT.read_text())["prices"]
    assert saved == [100.0 + i for i in range(51)]


AFTER = {"runner.replace_strategy(0, EmaStrategy([sym], fast=12, slow=26))":
         prices_were_carried_over}
