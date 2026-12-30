rows = 3001     # a tick bar closes on the trade after its last one
timestamps = T0 + np.arange(rows, dtype=np.int64) * 1_000_000_000
prices = given_closes(rows, start=50_000.0)
quantities = np.ones(rows)
is_buy = np.arange(rows, dtype=np.uint8) % 2
given_tape("data", rows=rows)


def has_bars():
    assert len(bars) > 1 and (bars["high_raw"] >= bars["low_raw"]).all()


def bars_hold_every_trade():
    has_bars()
    assert len(tick_bars) == rows // 500 and (highs >= lows).all()


AFTER = {f"bars = lrvx.aggregate_{kind}_bars(timestamps, prices, quantities, is_buy,": has_bars
         for kind in ("time", "tick", "volume", "range", "renko", "heikin_ashi")}
AFTER['reader = lrvx.DataReader("./data")'] = bars_hold_every_trade
