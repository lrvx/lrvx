given_tape("tape", rows=50)
for name, exchange in (("a", "bybit"), ("b", "binance")):
    given_tape(name, rows=50)
    # A recorder names the exchange and the symbol, which the merge needs.
    hook = lrvx.BinaryLogRecorderHook(name, exchange_name=exchange)
    hook.add_symbol(1, "BTCUSDT")
    recorder = lrvx.Runner(lrvx.SymbolRegistry(), on_signal=print)
    recorder.set_market_data_recorder(hook)
    recorder.start()
    recorder.stop()
