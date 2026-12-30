prices = given_closes(100)


def both_have_values():
    assert 0 <= r <= 100 and min(prices) < e < max(prices)


AFTER = {"ema = lrvx.EMA(20)": both_have_values}
