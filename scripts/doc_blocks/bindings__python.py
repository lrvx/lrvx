import asyncio
import sys
import types

T0 = 1_704_067_200_000_000_000      # so that the bars cover the times of the page's signals
given_csv("btcusdt_1m.csv")
price, qty, is_buy, ts_ns = 100.0, 1.0, True, T0
bid_prices, bid_qtys, ask_prices, ask_qtys = [99.9], [2.0], [100.1], [2.0]
sent = []


def send_to_exchange(sig):
    sent.append(sig.side)
    on_exchange_fill(sig, sig.quantity, price, ts_ns)


class OfflineBinance:
    """Stands in for ccxt.pro.binance: 600 trades, and an order fills at once."""
    markets = {"BTC/USDT": {"precision": {"price": 0.01, "amount": 0.001}}}
    orders = []

    def __init__(self, config):
        self.closes = iter(given_closes())

    def set_sandbox_mode(self, on):
        pass

    async def load_markets(self):
        pass

    async def fetch_positions(self, symbols):
        return []

    async def watch_orders(self):
        await asyncio.sleep(60)         # cancelled when the trades end

    async def watch_trades(self, symbol):
        await asyncio.sleep(0)
        self.last = next(self.closes, None)
        if self.last is None:
            raise asyncio.CancelledError
        return [{"timestamp": T0 // 10**6, "price": self.last, "amount": 1.0, "side": "buy"}]

    async def create_market_buy_order(self, symbol, amount, params=None):
        self.orders.append(amount)
        return {"id": str(len(self.orders)), "symbol": symbol, "status": "closed",
                "filled": amount, "average": self.last}

    create_market_sell_order = create_market_buy_order


sys.modules["ccxt"] = types.ModuleType("ccxt")
sys.modules["ccxt.pro"] = types.SimpleNamespace(binance=OfflineBinance)
sys.modules["ccxt"].pro = sys.modules["ccxt.pro"]


def started_runner(strategy):
    out = lrvx.Runner(registry, on_signal)
    out.add_strategy(strategy)
    out.start()
    return out


def fills_reach_the_strategy():
    global runner, price
    runner = started_runner(SMAcross([btc]))
    for price in given_closes():
        runner.on_trade(btc, price, qty, is_buy, ts_ns)
    assert len(sent) > 4 and sent[:4] == ["buy", "sell"] * 2


def paper_broker_fills():
    paper = PaperBroker(registry=registry)
    paper.set_strategy(SMAcross([btc]))
    paper.start()
    for i, close in enumerate(given_closes()):
        paper.observe_trade(btc, close, qty, is_buy, ts_ns=T0 + i * MINUTE)
    paper.stop()
    assert len(paper.fills_list()) > 4


class Buyer(lrvx.Strategy):
    def on_trade(self, ctx, trade):
        self.market_buy(0.01)


def orders_reach_the_exchange():
    global runner
    assert len(OfflineBinance.orders) > 4
    sent.clear()
    runner = started_runner(Buyer([btc]))       # sends an order on the trade of the last block


def gate_denies():
    messages = []
    lrvx.set_log_callback(lambda level, msg: messages.append(msg))
    runner.on_trade(btc, 100.0, 1.0, True, ts_ns)
    lrvx.set_log_callback(None)
    assert not sent
    assert "RiskManager.allow raised: RuntimeError: limits service is down" in messages[0]


def has_trades():
    assert stats["total_trades"]


RAISES = {"asyncio.run(main())": asyncio.CancelledError}
AFTER = {
    "def on_signal(sig):": fills_reach_the_strategy,
    'stats = bt.run_csv("btcusdt_1m.csv", "BTCUSDT")': has_trades,
    "broker = PaperBroker(registry=registry)": paper_broker_fills,
    "asyncio.run(main())": orders_reach_the_exchange,
    "class Gate(lrvx.RiskManager):": gate_denies,
    "engine = lrvx.Engine(initial_capital=100_000, fee_rate=0.0001)": has_trades,
}
