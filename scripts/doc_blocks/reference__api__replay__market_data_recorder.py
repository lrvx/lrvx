SUBST = {"/data/btcusdt": "data/btcusdt"}
runner = lrvx.Runner(lrvx.SymbolRegistry(), on_signal=print)


def events_are_recorded():
    runner.start()
    runner.on_book_snapshot(1, [99.9], [1.0], [100.1], [2.0], T0)
    runner.on_trade(1, 100.0, 0.5, True, T0 + 1)
    runner.stop()
    assert len(lrvx.DataReader("data/btcusdt").read_trades()) == 1
    assert hook.stats()["book_updates_written"] == 1 and hook.stats()["errors"] == 0


AFTER = {"runner.set_market_data_recorder(hook)": events_are_recorded}
