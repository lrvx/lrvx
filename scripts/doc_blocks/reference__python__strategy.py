registry = lrvx.SymbolRegistry()
btc = registry.add_symbol("binance", "BTCUSDT", tick_size=0.01)
strategy, signals = lrvx.Strategy([btc]), []
on_signal = signals.append
symbol, price, qty, is_buy, ts_ns = btc, 100.0, 1.0, True, T0
bid_prices, bid_qtys, ask_prices, ask_qtys = [99.9], [1.0], [100.1], [1.0]
open, high, low, close, volume = 100.0, 101.0, 99.0, 100.5, 5.0
given_csv("data.csv")
given_csv("btcusdt.csv")
given_csv("btcusdt_trades.csv")
given_tape("data/tape", rows=1200)
given_tape("tape", rows=1200)
SUBST = {
    "Strategy(symbols: list[Symbol | int])": "lrvx.Strategy([btc])",     # a signature
    "volume, ...)": "volume)",
}


def with_handlers(**handlers):
    """A strategy of the handlers that the page defines outside of a class."""
    return type("Handlers", (lrvx.Strategy,), handlers)([btc])


def symbol_reads_as_shown():
    assert int(btc) == 1 and str(btc) == "Symbol(binance:BTCUSDT, id=1)"


def option_is_found():
    assert [option.name for option in calls] == ["BTC-27MAR26-100000-C"]


def handlers_buy():
    ts, *ohlcv = given_bars()
    for handlers in ({"on_trade": on_trade}, {"on_bar": on_bar}):
        runner = lrvx.BacktestRunner(registry)
        runner.set_strategy(with_handlers(**handlers))
        if "on_bar" in handlers:
            runner.run_bars(ts, ts + MINUTE, *ohlcv, symbol="BTCUSDT")
        else:
            runner.run_tape("tape")
        assert runner.open_positions()["quantity"].tolist() == [0.01], f"{list(handlers)}: no trade"


def breakout_trades():
    assert given_run(Breakout([btc]), registry)["total_trades"] > 3


def limit_is_kept():
    gated = lrvx.Runner(registry, on_signal)
    gated.set_risk_manager(MaxWorking(1.0))
    buyer = lrvx.Strategy([btc])
    gated.add_strategy(buyer)
    gated.start()
    signals.clear()
    buyer.limit_buy(99.0, 0.7)
    buyer.limit_buy(98.0, 0.7)
    assert [signal.quantity for signal in signals] == [0.7]


def reason_is_known():
    class Closed(lrvx.RiskManager):
        def allow(self, signal):
            return False

    gated = lrvx.Runner(registry, on_signal)
    gated.set_risk_manager(Closed())
    gated.add_strategy(with_handlers(on_trade=on_trade))
    gated.start()
    gated.on_trade(btc, 100.0, 1.0, True, T0)
    assert lrvx.last_error().endswith("[risk_manager]")


def runs_have_data():
    global runner
    assert bt.run_csv("data.csv", "BTCUSDT")["total_trades"] == 0      # it never trades
    runner = lrvx.BacktestRunner(registry)
    runner.set_strategy(with_handlers(
        on_bar=lambda self, ctx, bar: ctx.is_flat() and self.market_buy(0.01)))


def position_is_open():
    assert open_["quantity"].tolist() == [0.01]
    assert abs(stats["unrealized_pnl"] - open_["unrealized_pnl"].sum()) < 1e-9


def both_halves_trade():
    global runner
    assert stats["total_trades"] > 3
    sides = []

    def exchange(sig):
        on_signal(sig)
        sides.append(sig.side)
        on_exchange_fill(sig, sig.quantity, price, ts_ns)

    runner = lrvx.Runner(registry, exchange)
    runner.add_strategy(SMAcross([btc]))
    runner.start()
    for price in given_closes():
        runner.on_trade(btc, price, 1.0, True, ts_ns)
    assert len(sides) > 4 and sides[:4] == ["buy", "sell"] * 2, sides


AFTER = {
    "int(btc)   # 1": symbol_reads_as_shown,
    "calls = registry.find_symbols(": option_is_found,
    "# detect breakout on bar close": handlers_buy,
    "class Breakout(lrvx.Strategy):": breakout_trades,
    "class MaxWorking(lrvx.RiskManager):": limit_is_kept,
    "why = lrvx.last_error()": reason_is_known,
    'stats = bt.run_csv("data.csv", "BTCUSDT")  # explicit symbol name': runs_have_data,
    "open_ = runner.open_positions()": position_is_open,
    "class SMAcross(lrvx.Strategy):": both_halves_trade,
}
