"""A strategy gets the trades made while it runs, each of them once.

Hyperliquid, Bitget and others begin every subscription with the last trades, and
ccxt hands them over as new ones. So the strategy got trades made before run() in
on_trade, and after a reconnect those it had got already.

An answer is the list that one watch_trades() returns.
"""
from __future__ import annotations

import asyncio
import os
import sys
import time
import tracemalloc
from collections import deque
from types import SimpleNamespace

import pytest

sys.path.insert(0, os.path.dirname(__file__))

import lrvx  # noqa: E402
import test_ccxt_trigger_requests as triggers  # noqa: E402
from lrvx.ccxt import CcxtBroker  # noqa: E402
from support.fake_ccxt import NetworkError  # noqa: E402
from test_ccxt_run_again import again, each_end  # noqa: E402
from test_ccxt_start_stop import BTC, ETH, Exchange, Trader, play  # noqa: E402

# Far ahead, so that a trade is made after run() unless a test sets the clock.
T0 = 4_000_000_000_000


class Tape(Exchange):
    """Every symbol has its own trades. An error among the answers is raised."""

    def __init__(self, *symbols):
        super().__init__(*symbols)
        self.streams = {name: asyncio.Queue() for name in self.markets}

    async def watch_trades(self, symbol):
        answer = await self.streams[symbol].get()
        if isinstance(answer, Exception):
            raise answer
        return answer


class Reader(Trader):
    def __init__(self, symbols, **does):
        super().__init__(symbols, **does)
        self.got = []

    def on_trade(self, ctx, trade):
        self.got.append((int(trade.symbol), trade.price, trade.quantity, trade.is_buy,
                         trade.exchange_ts_ns))


def trade(n, **other):
    return {"id": str(n), "timestamp": T0 + n, "price": 100.0 + n, "amount": 1.0, "side": "buy",
            **other}


def trades(*numbers):
    return [trade(n) for n in numbers]


def without_id(how):
    t = trade(1, id=None)
    if how == "no key":
        del t["id"]
    return t


async def tell(s, *answers, symbol=BTC):
    """Give the broker these answers. Returns what the strategy got of them."""
    s.strategy.got.clear()
    for answer in answers:
        s.exchange.streams[symbol].put_nowait(
            answer if isinstance(answer, Exception) else [dict(t) for t in answer])
    await asyncio.sleep(10)
    assert s.exchange.streams[symbol].empty()
    return list(s.strategy.got)


def heard(s, told, symbol=BTC):
    """What the strategy gets if all of these trades are passed on."""
    sym = int(s.strategy.symbols[list(s.exchange.markets).index(symbol)])
    return [(sym, t["price"], t["amount"], t["side"] == "buy", t["timestamp"] * 1_000_000)
            for t in told]


def listen(script, *symbols, **options):
    return play(script, Tape(*(symbols or (BTC,))), trader=Reader, **options)


# ── what is a repeat ─────────────────────────────────────────────────


@pytest.mark.parametrize("error", [False, True], ids=["no error", "an error between"])
def test_a_trade_of_an_earlier_answer_is_not_passed_on(error):
    between = [NetworkError("connection closed")] if error else []

    async def script(s):
        assert await tell(s, trades(1, 2), trades(3)) == heard(s, trades(1, 2, 3))
        assert await tell(s, *between, trades(1, 2, 3)) == []
        assert await tell(s, *between, trades(2), trades(1, 3)) == []
        assert await tell(s, trades(4)) == heard(s, trades(4))

    assert len(listen(script).errors) == 2 * error


@pytest.mark.parametrize("other", [
    {"id": "2"}, {"timestamp": T0 + 2}, {"price": 101.5}, {"amount": 2.0}, {"side": "sell"}],
    ids=lambda other: next(iter(other)))
def test_a_trade_that_differs_in_one_thing_is_another(other):
    """On some exchanges the trades of one event share an id."""
    async def script(s):
        await tell(s, [trade(1)])
        assert await tell(s, [trade(1, **other)]) == heard(s, [trade(1, **other)])
        assert await tell(s, [trade(1, **other), trade(1)]) == []

    listen(script)


def test_the_other_fields_do_not_make_it_another():
    async def script(s):
        await tell(s, [trade(1, info={"snapshot": False}, takerOrMaker=None)])
        assert await tell(s, [trade(1, info={"snapshot": True}, takerOrMaker="taker")]) == []

    listen(script)


def test_equal_trades_of_one_answer_are_all_passed_on():
    async def script(s):
        twice = trades(1, 1, 2, 1)
        assert await tell(s, twice) == heard(s, twice)
        assert await tell(s, twice) == []
        assert await tell(s, trades(1, 3, 3, 2)) == heard(s, trades(3, 3))

    listen(script)


@pytest.mark.parametrize("how", ["None", "no key"])
def test_a_trade_without_an_id_is_always_passed_on(how):
    t = without_id(how)

    async def script(s):
        assert await tell(s, [t, t], [t], [trade(2), t]) == heard(s, [t, t, t, trade(2), t])
        assert await tell(s, [trade(2), t]) == heard(s, [t])

    listen(script)


def test_an_id_made_of_the_trade_is_no_id():
    """ccxt makes one where the exchange gives none, and equal trades get the same."""
    t = trade(1, id=f"{T0 + 1}-buy-1-101-taker")

    async def script(s):
        assert await tell(s, [t], [t]) == heard(s, [t, t])

    listen(script)


def test_equal_trades_as_ccxt_reads_them_from_mexc():
    """MEXC gives the trades of its contracts no id."""
    pro = pytest.importorskip("ccxt.pro")
    market = {"id": "BTC_USDT", "symbol": "BTC/USDT:USDT", "base": "BTC", "quote": "USDT",
              "spot": False, "swap": True, "contract": True, "type": "swap", "linear": True,
              "contractSize": 0.0001, "precision": {}, "limits": {}}
    told = {"p": 114350.4, "v": 4, "T": 2, "O": 3, "M": 2, "t": T0}
    first, second = (pro.mexc().parse_trade(dict(told), market) for _ in range(2))

    async def script(s):
        assert await tell(s, [first], [second]) == heard(s, [first, second])

    listen(script)


@pytest.mark.parametrize("form", ["{}", "{}1-7", "{}_7", "7-{}", "7-{}-1"])
def test_an_id_with_the_time_in_it_is_an_id(form):
    t = trade(1, id=form.format(T0 + 1))

    async def script(s):
        assert await tell(s, [t], [t]) == heard(s, [t])

    listen(script)


def test_new_trades_keep_their_order_and_their_time():
    """Those made during the break stand between the repeats, in any order."""
    async def script(s):
        await tell(s, trades(1, 3, 5))
        assert await tell(s, trades(6, 1, 2, 3, 9, 5, 4)) == heard(s, trades(6, 2, 9, 4))

    listen(script)


def test_symbols_are_independent():
    async def script(s):
        for symbol in (BTC, ETH):
            assert await tell(s, trades(1, 2), symbol=symbol) == heard(s, trades(1, 2), symbol)
        for symbol in (BTC, ETH):
            assert await tell(s, trades(1, 2, 3), symbol=symbol) == heard(s, trades(3), symbol)

    listen(script, BTC, ETH)


def test_many_trades_of_one_symbol_do_not_push_out_those_of_another():
    async def script(s):
        await tell(s, trades(1, 2), symbol=ETH)
        await tell(s, *(trades(*range(n, n + 500)) for n in range(0, 3000, 500)))
        assert await tell(s, trades(1, 2), symbol=ETH) == []

    listen(script, BTC, ETH)


@each_end
def test_the_next_run_knows_the_trades_of_the_run_before(end):
    async def script(s):
        await tell(s, trades(1, 2))
        await end(s)
        await again(s)
        assert await tell(s, trades(1, 2, 3)) == heard(s, trades(3))

    listen(script)


# ── how many are remembered ──────────────────────────────────────────


def test_the_last_thousand_are_remembered():
    async def script(s):
        await tell(s, *(trades(*range(n, n + 100)) for n in range(0, 2500, 100)))
        for n in range(1500, 2500, 100):
            assert await tell(s, trades(*range(n, n + 100))) == []
        assert await tell(s, trades(*range(1500, 2500))) == []

    listen(script)


def test_as_many_as_the_longest_answer_are_remembered():
    async def script(s):
        await tell(s, trades(*range(2500)), trades(2500), trades(2501), trades(2502))
        assert await tell(s, trades(*range(3, 2503))) == []

    listen(script)


@pytest.mark.parametrize("size", [501, 1000, 1500])
@pytest.mark.parametrize("order", [1, -1], ids=["oldest first", "newest first"])
def test_a_reconnect_after_almost_as_many_trades_as_an_answer_has(size, order):
    """One trade of the answer before is still in the next one."""
    async def script(s):
        await tell(s, trades(*range(size)[::order]))
        for n in range(size, 4 * size, size - 1):
            await tell(s, *(trades(k) for k in range(n, n + size - 2)))
            missed = n + size - 2
            answer = trades(*range(missed - size + 1, missed + 1)[::order])
            assert await tell(s, answer) == heard(s, trades(missed))

    listen(script)


@pytest.mark.parametrize("new", [1, 700, 1500])
def test_an_answer_is_compared_before_anything_is_forgotten(new):
    async def script(s):
        await tell(s, trades(*range(1000)))
        made = trades(*range(1000, 1000 + new))
        assert await tell(s, made + trades(*range(1000))) == heard(s, made)

    listen(script)


@pytest.mark.parametrize("size", [1000, 1500])
def test_a_cache_returned_whole_each_time(size):
    """What ccxt does with newUpdates=False. The cache drops its oldest trade when
    it is full."""
    async def script(s):
        cache = deque(trades(*range(size - 5)), maxlen=size)
        assert await tell(s, cache) == heard(s, cache)
        answers = []
        for n in range(size - 5, size + 15):
            cache.append(trade(n))
            answers.append(list(cache))
        assert await tell(s, *answers) == heard(s, trades(*range(size - 5, size + 15)))

    listen(script)


def test_the_memory_does_not_grow_without_limit():
    async def script(s):
        async def used_after(numbers):
            for n in numbers:
                await tell(s, trades(*range(n, n + 500)))
            s.strategy.got.clear()
            return tracemalloc.get_traced_memory()[0]

        tracemalloc.start()
        try:
            before = await used_after(range(0, 3000, 500))
            after = await used_after(range(3000, 13000, 500))
        finally:
            tracemalloc.stop()
        # Ten bytes for each of the 10,000 trades; a key alone takes more.
        assert after - before < 100_000

    listen(script)


# ── trades made before run() ─────────────────────────────────────────


@pytest.fixture
def clock(monkeypatch):
    """The local clock, which is at the end of the millisecond T0 until a test sets it."""
    c = SimpleNamespace(ms=T0)
    monkeypatch.setattr(time, "time_ns", lambda: c.ms * 1_000_000 + 999_999)
    return c


def test_trades_made_before_run_are_left_out_of_the_first_answer(clock):
    async def script(s):
        answer = trades(-1, 1, -3_600_000, 0, -2, 2)
        assert await tell(s, answer) == heard(s, trades(1, 0, 2))

    listen(script)


@pytest.mark.parametrize("none", [{"timestamp": None}, {"timestamp": 0}, {}],
                         ids=["None", "0", "no key"])
def test_a_trade_without_a_time_is_passed_on(clock, none):
    t = {"id": "1", "price": 101.0, "amount": 1.0, "side": "buy", **none}

    async def script(s):
        assert [price for _, price, *_ in await tell(s, [trade(-5), t, trade(5)])] == [101.0, 105.0]

    listen(script)


def test_what_is_traded_while_the_broker_starts_is_passed_on(clock):
    """The time that counts is that of the call, not of the first subscription."""
    class Slow(Tape):
        async def fetch_positions(self, symbols=None):
            clock.ms += 5000
            return []

    x = Slow("BTC/USDT:USDT")

    async def script(s):
        assert clock.ms == T0 + 5000
        told = await tell(s, trades(-1, 1, 4999, 5001), symbol="BTC/USDT:USDT")
        assert told == heard(s, trades(1, 4999, 5001), "BTC/USDT:USDT")

    play(script, x, trader=Reader, reconcile=True)


@pytest.mark.parametrize("before", [[[]], [[], []], [NetworkError("no connection")],
                                    [[], NetworkError("no connection"), []]],
                         ids=["empty", "two empty", "an error", "both"])
def test_the_first_answer_is_the_first_with_trades(clock, before):
    async def script(s):
        assert await tell(s, *before, trades(-2, -1, 1)) == heard(s, trades(1))

    listen(script)


@pytest.mark.parametrize("first", [trades(1), trades(-1), [trade(1, timestamp=None)],
                                   [trade(1, id=None)], [trade(-1, id=None)]],
                         ids=["new", "old", "without a time", "without an id", "old without an id"])
@pytest.mark.parametrize("between", [[], [[]], [NetworkError("connection closed")]],
                         ids=["at once", "an empty one between", "an error between"])
def test_later_answers_are_not_held_against_the_clock(clock, first, between):
    """The local clock may be ahead of that of the exchange."""
    async def script(s):
        await tell(s, first)
        clock.ms += 60_000
        assert await tell(s, *between, trades(-9, 5), trades(-8)) == heard(s, trades(-9, 5, -8))

    listen(script)


@pytest.mark.parametrize("error", [False, True], ids=["no error", "an error between"])
def test_a_trade_left_out_does_not_come_later(clock, error):
    async def script(s):
        assert await tell(s, trades(-2, -1)) == []
        between = [NetworkError("connection closed")] if error else []
        assert await tell(s, *between, trades(-2, -1, 1), trades(-1)) == heard(s, trades(1))

    listen(script)


@each_end
def test_trades_made_between_two_runs_are_left_out(clock, end):
    async def script(s):
        assert await tell(s, trades(-1, 1)) == heard(s, trades(1))
        await end(s)
        clock.ms = T0 + 1000
        await again(s)
        assert await tell(s, trades(-1, 1, 2, 999, 1000)) == heard(s, trades(1000))
        assert await tell(s, trades(2, 999, 3)) == heard(s, trades(3))

    listen(script)


@each_end
def test_an_answer_of_repeats_is_the_first_of_a_run(clock, end):
    async def script(s):
        await tell(s, trades(1, 2))
        await end(s)
        clock.ms = T0 + 1000
        await again(s)
        assert await tell(s, trades(1, 2)) == []
        assert await tell(s, trades(3)) == heard(s, trades(3))

    listen(script)


def test_every_symbol_has_its_own_first_answer(clock):
    async def script(s):
        assert await tell(s, trades(-2, 1)) == heard(s, trades(1))
        assert await tell(s, trades(-2, 1), symbol=ETH) == heard(s, trades(1), ETH)
        assert await tell(s, trades(-1)) == heard(s, trades(-1))

    listen(script, BTC, ETH)


# ── the last price ───────────────────────────────────────────────────
#
# A stop market sell waits for 94.75, so it is refused if the last price is 90.

on_bybit = ("bybit", triggers.SPOT)


def test_a_repeated_trade_does_not_replace_a_newer_price():
    async def script(s, x):
        ahead = round(time.time() * 1000) + 3_600_000
        first = trade(1, price=100.0, timestamp=ahead)
        second = trade(2, price=90.0, timestamp=ahead)
        for answer in ([first], [second], [first]):
            x.feed_trades(answer)
            await s.quiet()
        placed = await triggers.place(s, x, triggers.order("stop market sell"))
        assert placed.refusal and x.tickers == []

    triggers.play(script, *on_bybit)


def test_a_repeated_trade_does_not_make_an_old_price_fresh():
    """The clock of the exchange is ahead, so the time of the trade does not show its age."""
    async def script(s, x):
        x.last = 90.0
        t = trade(1, price=100.0, timestamp=round(time.time() * 1000) + 3_600_000)
        x.feed_trades([t])
        await s.later(5.1)
        x.feed_trades([dict(t)])
        await s.quiet()
        placed = await triggers.place(s, x, triggers.order("stop market sell"))
        assert x.tickers == [x.symbol] and placed.refusal

    triggers.play(script, *on_bybit)


def test_a_trade_made_before_run_is_not_the_last_price():
    """It is a second old, so its age alone would not rule it out."""
    async def script(s, x):
        x.last = 90.0
        triggers.tell_trades(x, 100.0, age=1.0)
        await s.quiet()
        placed = await triggers.place(s, x, triggers.order("stop market sell"))
        assert x.tickers == [x.symbol] and placed.refusal

    triggers.play(script, *on_bybit)


# ── ccxt itself ──────────────────────────────────────────────────────


class Venue:
    """A websocket server that begins every subscription with the last trades."""

    def __init__(self, exchange_id):
        self.exchange_id = exchange_id
        self.trades = []
        self.subscribed = 0
        self.ws = None

    def frame(self, trades, action):
        if self.exchange_id == "hyperliquid":
            return {"channel": "trades", "data": [
                {"coin": "BTC", "side": "B", "px": str(t["price"]), "sz": "1",
                 "time": t["timestamp"], "hash": "0x0", "tid": int(t["id"])} for t in trades]}
        return {"action": action, "ts": T0,
                "arg": {"instType": "USDT-FUTURES", "channel": "trade", "instId": "BTCUSDT"},
                "data": [{"ts": str(t["timestamp"]), "price": str(t["price"]), "size": "1",
                          "side": "buy", "tradeId": t["id"]} for t in reversed(trades)]}

    async def serve(self, request):
        from aiohttp import WSMsgType, web

        self.ws = ws = web.WebSocketResponse()
        await ws.prepare(request)
        async for message in ws:
            if message.type == WSMsgType.TEXT and '"subscribe"' in message.data:
                await ws.send_json(self.frame(self.trades, "snapshot"))
                self.subscribed += 1
        return ws

    async def send(self, n):
        self.trades.append(trade(n))
        await self.ws.send_json(self.frame(self.trades[-1:], "update"))


def connected_to(url, exchange_id, pro):
    """The exchange of ccxt with one market and no address but this one."""
    def moved(urls):
        return {k: moved(v) for k, v in urls.items()} if isinstance(urls, dict) else url

    quote, market_id = ("USDC", "0") if exchange_id == "hyperliquid" else ("USDT", "BTCUSDT")
    x = getattr(pro, exchange_id)()
    x.urls["api"] = moved(x.urls["api"])
    x.set_markets([{
        "id": market_id, "symbol": f"BTC/{quote}:{quote}", "base": "BTC", "quote": quote,
        "settle": quote, "baseId": "0", "baseName": "BTC", "quoteId": quote, "settleId": quote,
        "type": "swap", "spot": False, "swap": True, "future": False, "option": False,
        "contract": True, "linear": True, "inverse": False, "active": True, "contractSize": 1.0,
        "precision": {"price": 0.1, "amount": 0.001}, "limits": {}, "info": {}}])
    return x


async def until(condition):
    async def wait():
        while not condition():
            await asyncio.sleep(0.002)

    await asyncio.wait_for(wait(), 10)


@pytest.mark.parametrize("exchange_id", ["hyperliquid", "bitget"])
def test_ccxt_brings_every_trade_of_the_run_once(exchange_id):
    pro = pytest.importorskip("ccxt.pro")
    from aiohttp import web

    got = []

    class Prices(lrvx.Strategy):
        def on_trade(self, ctx, t):
            got.append(t.price)

    async def script():
        venue = Venue(exchange_id)
        app = web.Application()
        app.router.add_get("/", venue.serve)
        server = web.AppRunner(app)
        await server.setup()
        site = web.TCPSite(server, "127.0.0.1", 0)
        await site.start()
        port = server.addresses[0][1]
        x = connected_to(f"ws://127.0.0.1:{port}/", exchange_id, pro)
        broker = CcxtBroker(exchange_id, exchange=x, retry_initial_delay=0.01)
        run = None
        try:
            broker.add_strategy(Prices([await broker.add_symbol(name) for name in x.markets]))
            # These two are made before run().
            an_hour_ago = round(time.time() * 1000) - 3_600_000
            venue.trades = [trade(n, timestamp=an_hour_ago + n) for n in (1, 2)]
            run = asyncio.create_task(broker.run(streams=("trades",), reconcile=False))
            await until(lambda: venue.subscribed == 1)
            for n in (3, 4, 5):
                await venue.send(n)
            await until(lambda: 105.0 in got)

            # This one is made while there is no connection.
            venue.trades.append(trade(6))
            await venue.ws.close()
            await until(lambda: venue.subscribed == 2)
            await venue.send(7)
            await until(lambda: 107.0 in got)
        finally:
            if run is not None:
                run.cancel()
                await asyncio.gather(run, return_exceptions=True)
            await broker.close()
            await server.cleanup()

    asyncio.run(script())
    assert got == [100.0 + n for n in range(3, 8)]
