given_csv("btcusdt_1m.csv")
sides = []
SUBST = {"print(sig.side, sig.order_type, sig.quantity)":
         "print(sig.side, sig.order_type, sig.quantity); sides.append(sig.side)"}


def ema_is_ready():
    assert ema.ready and ema.value < prices[-1]


def buys_and_sells():
    assert sides[:3] == ["buy", "sell", "buy"], sides


def has_trades():
    assert stats["total_trades"]


AFTER = {
    "ema = lrvx.EMA(20)": ema_is_ready,
    "class SMACross(lrvx.Strategy):": buys_and_sells,
    "bt = lrvx.BacktestRunner(registry, fee_rate=0.0004, initial_capital=10_000)": has_trades,
}
