import contextlib
import io

given_csv("data/btcusdt_1m.csv")
given_tape("tape", rows=30)
registry = lrvx.SymbolRegistry()
symbol = registry.add_symbol("binance", "BTCUSDT", tick_size=0.01)


def prints_trades_and_books():
    runner = lrvx.BacktestRunner(registry)
    runner.set_strategy(PrintingStrategy([symbol]))
    with contextlib.redirect_stdout(io.StringIO()) as out:
        runner.run_tape("tape")
    text = out.getvalue()
    assert "Trades seen: 30" in text and text.count("Trade: ") == 30 and "Book: " in text


def buys_after_every_tenth_trade():
    sent = []
    runner = lrvx.Runner(registry, sent.append)
    runner.add_strategy(TenthTradeBuyer([symbol]))
    runner.start()
    for i in range(30):
        runner.on_trade(symbol, 100.0 + i, 1.0, True, T0 + i)
    runner.stop()
    assert [(s.side, round(s.price, 2)) for s in sent] == [("buy", 108.99), ("buy", 118.99), ("buy", 128.99)]


def saw_every_bar():
    assert strat.trade_count == 600


AFTER = {
    "class PrintingStrategy(lrvx.Strategy):": prints_trades_and_books,
    "class TenthTradeBuyer(lrvx.Strategy):": buys_after_every_tenth_trade,
    "strat = PrintingStrategy([btc])": saw_every_bar,
}
