reg = lrvx.SymbolRegistry()
btc = reg.add_symbol("binance", "BTCUSDT", tick_size=0.01)
eth_usd = reg.add_symbol("binance", "ETHUSD", tick_size=0.01)
given_tape("data/tape", rows=1200, step=MINUTE)


class InAndOut(lrvx.Strategy):
    bars = 0

    def on_bar(self, ctx, bar):
        self.bars += 1
        if self.bars % 10 == 3:
            self.market_buy(0.1)
        elif self.bars % 10 == 8:
            self.close_position()


my_strategy = InAndOut([btc])


def executor_slips():
    for symbol in (int(btc), int(eth_usd)):
        ex.on_book_snapshot(symbol, [(100.0, 5.0)], [(101.0, 5.0)])
        ex.submit_order(symbol, "buy", 0, 1.0, "market", symbol)
        ex.submit_order(symbol + 10, "sell", 0, 1.0, "market", symbol)
    assert len(ex.fills_list()) == 4
    assert all(f["price"] > 101 for f in ex.fills_list() if f["side"] == "buy")


def bars_traded():
    assert my_strategy.bars > 200 and stats["total_trades"] > 0
    for name in ("net_pnl", "return_pct", "sharpe_ratio", "sortino_ratio", "calmar_ratio",
                 "max_drawdown_pct", "win_rate", "profit_factor"):
        assert name in stats, name


def curves_have_rows():
    assert len(ts) == len(eq) == len(dd) == stats["total_trades"]
    header, *rows = open("equity.csv").read().split()
    assert header == "timestamp_ns,equity,drawdown_pct" and len(rows) == 2


AFTER = {
    'ex.set_queue_model("tob")                       # top-of-book queue': executor_slips,
    "bt.set_strategy(my_strategy)": bars_traded,
    "curve = bt.equity_curve()   # dict of numpy arrays": curves_have_rows,
}
