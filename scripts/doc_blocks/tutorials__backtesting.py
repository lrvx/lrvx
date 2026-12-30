given_csv("btcusdt_1m.csv")
SUBST = {"/data/btcusdt_1m.csv": "btcusdt_1m.csv"}


def has_trades():
    assert stats["total_trades"]


AFTER = {"class CrossAboveSMA(lrvx.Strategy):": has_trades}
