given_csv("data/btcusdt_1m.csv")
given_tape("data/tape", rows=3000, step=MINUTE)
ts_start_arr, opens, highs, lows, closes, vols = given_bars()
ts_end_arr = ts_start_arr + MINUTE


def has_trades():
    assert stats["total_trades"]


AFTER = {
    "strat = SmaCrossover([btc])": has_trades,
    'stats = bt.run_tape_bars("data/tape", interval_seconds=300, symbol="BTCUSDT")': has_trades,
    'stats = bt.run_tape_bars_on_ticks("data/tape", interval_seconds=300, symbol="BTCUSDT")':
        has_trades,
    "stats = bt.run_bars(": has_trades,
}
