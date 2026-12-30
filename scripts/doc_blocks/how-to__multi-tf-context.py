def enters_when_the_long_bar_is_up():
    entered = []

    class Recorded(TrendFollower):
        def maybe_enter(self, ctx, bar):
            entered.append(bar.close)

    registry = lrvx.SymbolRegistry()
    btc = registry.add_symbol("binance", "BTCUSDT", tick_size=0.01)
    runner = lrvx.Runner(registry, lambda signal: None)
    runner.add_strategy(Recorded([btc]))
    runner.start()
    # A short bar before any long one, after one that rises, after one that falls.
    for param, open_, close in ((M5, 100, 101), (H4, 100, 110), (M5, 110, 111),
                                (H4, 110, 105), (M5, 105, 106)):
        runner.on_bar(btc, open_, max(open_, close), min(open_, close), close,
                      bar_type=TIME_BARS, bar_type_param=param)
    runner.stop()
    assert entered == [111.0], entered


AFTER = {"class TrendFollower(Strategy):": enters_when_the_long_bar_is_up}
