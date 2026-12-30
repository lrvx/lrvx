now_ns = T0
btc_id, eth_id = 1, 2


def open_a_second_run():
    global rec
    rec = TraceRecorder(path="run2.lrvxrun", strategy_id="ratio-cross", run_started_ns=T0)


def signal_is_on_disk():
    rec.close()
    [signal] = TraceReader("run2.lrvxrun").read_all_signals()
    assert signal["symbol_ids"] == [btc_id, eth_id]
    assert signal["flags"] == lrvx._lrvx.SIGNAL_FLAG_REBALANCE


def all_kinds_are_read():
    assert s["signal_id"] == 42 and e["order_id"] == f["order_id"] == 7


AFTER = {
    "rec = TraceRecorder(": open_a_second_run,
    'name="pair-rotate",': signal_is_on_disk,
    'print("strategy:", reader.strategy_id)': all_kinds_are_read,
}
