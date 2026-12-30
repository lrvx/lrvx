import types

prices = given_closes(start=67_000.0)
quantities = 1.0 + np.arange(600) % 3
is_buy = (np.arange(600) % 2).astype(np.uint8)
price, qty, trade = 67_000.0, 0.5, types.SimpleNamespace(is_buy=True)


def cleared_then_filled():
    assert vp.total_volume() == 0
    vp.add_trades(prices, quantities, is_buy)
    vp.add_trade(price, qty, is_buy=trade.is_buy)


def levels_add_up():
    assert va_low <= poc <= va_high and n > 1 and at_price > 0
    assert abs(sum(lvl["volume"] for lvl in vp.levels()) / total - 1) < 1e-9
    assert abs(total / (np.dot(prices, quantities) + price * qty) - 1) < 1e-3


AFTER = {
    "vp.clear()   # start a new session": cleared_then_filled,
    "poc      = vp.poc()": levels_add_up,
}
