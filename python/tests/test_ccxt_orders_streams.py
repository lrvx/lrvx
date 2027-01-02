"""Which orders streams CcxtBroker opens, and what it asks the exchange itself.

Not every exchange has one private stream for the whole account. Some have one
per type of market, and ccxt listens to the spot one unless it is told
otherwise; some refuse to be asked without a symbol. An order whose stream
nobody listens to fills in silence, and so does one that fills before the stream
is open. So the broker opens the streams its symbols need, and asks
``fetch_order`` about its orders once a stream is open.

The exchange here is in process. Its streams hear what those of the real one
would, and its answers wait where a test says so. The clock of the event loop
jumps to the next timer instead of waiting for it, so no test sleeps and none
depends on how fast the machine is.
"""
from __future__ import annotations

import asyncio
import gc
import os
import sys
import time
import warnings

import pytest

sys.path.insert(0, os.path.dirname(__file__))

import lrvx  # noqa: E402
from lrvx.ccxt import CcxtBroker  # noqa: E402
from support.fake_ccxt import (  # noqa: E402
    FakeOrderExchange, OrderNotFound, every_order, listing, nothing, one_market_type,
    spot_or_contracts, unified_account)

BTC, ETH = "BTC/USDT", "ETH/USDT"
BTC_SWAP, ETH_SWAP = "BTC/USDT:USDT", "ETH/USDT:USDT"
BTC_INVERSE = "BTC/USD:BTC"
BTC_FUTURE = "BTC/USDT:USDT-261225"
BTC_INVERSE_FUTURE = "BTC/USD:BTC-261225"

LISTED = {
    BTC: listing("spot"),
    ETH: listing("spot"),
    BTC_SWAP: listing("swap"),
    ETH_SWAP: listing("swap"),
    BTC_INVERSE: listing("swap", inverse=True),
    BTC_FUTURE: listing("future"),
    BTC_INVERSE_FUTURE: listing("future", inverse=True),
}

# Seconds of the loop's clock.
CHECK = 0.05
RETRY = 0.01
NEVER = 3600.0
LIMIT = 5.0

STREAM_LOST = ("orders", "ConnectionError: orders stream lost")

A_STREAM_PER_SYMBOL = [
    "aster", "binance", "binancecoinm", "binanceus", "binanceusdm", "bingx", "bitget",
    "bitstamp", "bitvavo", "cex", "coinbaseexchange", "kucoin", "kucoinfutures", "mexc",
    "phemex", "weex", "whitebit"]
A_STREAM_PER_TYPE = ["gate", "gateeu", "htx"]
ONE_STREAM = ["okx", "bybit", "kraken", "hyperliquid", "an exchange of my own"]


class JumpingClock(asyncio.SelectorEventLoop):
    """An event loop that does not wait: when nothing else is due, its clock is
    set to the next timer."""

    _now = 0.0

    def time(self):
        return self._now

    def _run_once(self):
        if not self._ready:
            timers = [timer.when() for timer in self._scheduled if not timer.cancelled()]
            self._now = max(self._now, min(timers, default=self._now))
        super()._run_once()


class Exchange(FakeOrderExchange):
    """Orders are called "100", "101" and so on, in the order they are placed."""

    def __init__(self, *symbols, **options):
        super().__init__(markets={s: dict(LISTED[s]) for s in symbols}, **options)
        # The answer to a placement or an edit has the id and nothing else.
        self.names_only = False
        # So much of an order is filled before its placement is answered.
        self.filled_at_once = 0.0
        # Placements and questions are answered when the test calls `answer`.
        self.holds_placements = False
        self.holds_questions_about = ()
        self._held = []
        self.missing = set()
        self.asked = []
        self.asked_at = []
        self.in_flight = 0
        self.most_in_flight = 0

    async def _hold(self, oid):
        answer = asyncio.get_running_loop().create_future()
        self._held.append((oid, answer))
        await answer

    @property
    def held(self):
        return [oid for oid, answer in self._held if not answer.done()]

    def answer(self, oid, error=None):
        """Let the calls about this order return, or fail with `error`."""
        assert oid in self.held
        for held, answer in self._held:
            if held == oid and not answer.done():
                if error is None:
                    answer.set_result(None)
                else:
                    answer.set_exception(error)

    def _said(self, order):
        return {"id": order["id"]} if self.names_only else order

    async def create_limit_buy_order(self, *args):
        oid = (await super().create_limit_buy_order(*args))["id"]
        if self.filled_at_once:
            self._apply_fill(self.orders[oid], self.filled_at_once, 99.0)
        if self.holds_placements:
            await self._hold(oid)
        return self._said(dict(self.orders[oid]))

    async def create_market_buy_order(self, *args):
        return self._said(await super().create_market_buy_order(*args))

    async def create_order(self, *args):
        return self._said(await super().create_order(*args))

    async def edit_order(self, *args):
        return self._said(await super().edit_order(*args))

    async def fetch_order(self, oid, sym=None, params=None):
        """Answers with the state at the time of the request."""
        self.asked.append(oid)
        self.asked_at.append(asyncio.get_running_loop().time())
        self.in_flight += 1
        self.most_in_flight = max(self.most_in_flight, self.in_flight)
        try:
            if oid in self.missing:
                raise OrderNotFound(oid)
            order = await super().fetch_order(oid, sym, params)
            if oid in self.holds_questions_about:
                await self._hold(oid)
            return order
        finally:
            self.in_flight -= 1

    def times_watched(self, symbol):
        return self.watches.count(of_symbol(symbol))


class Orders:
    """The orders for which `condition(oid)` is true when it is asked."""

    def __init__(self, condition):
        self.condition = condition

    def __contains__(self, oid):
        return self.condition(oid)


ANY = Orders(lambda oid: True)


# What a call of watch_orders was given, as FakeOrderExchange.watches has it.
def of_symbol(symbol):
    return (symbol, None, None, {})


def of_type(**params):
    return (None, None, None, params)


OF_ALL = of_type()


class Listener(lrvx.Strategy):
    def __init__(self, symbols):
        super().__init__(symbols)
        self.heard = []

    def on_fill(self, ctx, event):
        self.heard.append((event.symbol_id, round(event.fill_qty, 6), round(event.fill_price, 6)))


class Session:
    """A broker with one strategy on every symbol of the exchange."""

    def __init__(self, exchange_id, exchange, **options):
        self.exchange = exchange
        self.errors = []
        options = {"retry_initial_delay": RETRY, "retry_max_delay": NEVER,
                   "orders_check_delay": CHECK, **options}
        self.broker = CcxtBroker(
            exchange_id, exchange=exchange,
            on_error=lambda where, e: self.errors.append((where, f"{type(e).__name__}: {e}")),
            **options)
        self.symbols = {}

    async def play(self, script, streams, symbols):
        for symbol in symbols:
            await self.add(symbol)
        self.strategy = Listener(list(self.symbols.values()))
        self.broker.add_strategy(self.strategy)
        self.run = asyncio.create_task(self.broker.run(streams=streams, reconcile=False))
        await self.quiet()
        await script(self)
        assert self.errors == [], "the test did not look at this"
        await self.end("stop")
        assert self.errors == [], "reported while the broker was stopping"

    async def end(self, how):
        """Stop the broker. Nothing it has started may be left, and nothing
        more is asked of the exchange."""
        if how == "cancel run":
            self.run.cancel()
        else:
            await asyncio.wait_for(getattr(self.broker, how)(), LIMIT)
        await asyncio.wait({self.run}, timeout=LIMIT)
        await self.quiet()
        left = asyncio.all_tasks() - {asyncio.current_task()}
        assert not left, f"still running after {how}: {left}"
        asked, watched = len(self.exchange.asked), len(self.exchange.watches)
        await self.later()
        assert (len(self.exchange.asked), len(self.exchange.watches)) == (asked, watched)

    async def add(self, symbol):
        self.symbols[symbol] = await self.broker.add_symbol(symbol)

    async def quiet(self):
        """Let everything happen that waits for no timer and for no answer."""
        for _ in range(60):
            await asyncio.sleep(0)

    async def later(self, seconds=2 * CHECK):
        await asyncio.sleep(seconds)
        await self.quiet()

    async def until(self, condition):
        now = asyncio.get_running_loop().time
        deadline = now() + LIMIT
        while not condition():
            assert now() < deadline, "it does not happen"
            await asyncio.sleep(0.001)

    async def buy(self, symbol, qty=1.0):
        """Place a limit order. Returns the exchange's id of it."""
        self.order_id = self.strategy.limit_buy(99.0, qty, symbol=symbol)
        await self.quiet()
        return list(self.exchange.orders)[-1]

    async def lose(self, symbol=None):
        self.exchange.drop_orders_stream(symbol)
        await self.quiet()
        lost = [e for e in self.errors if e == STREAM_LOST]
        self.errors = [e for e in self.errors if e != STREAM_LOST]
        return len(lost)

    def fills(self):
        """(symbol, quantity, price) of the fills heard since the last call."""
        names = {int(sym): symbol for symbol, sym in self.symbols.items()}
        heard, self.strategy.heard = self.strategy.heard, []
        return [(names[sym], qty, price) for sym, qty, price in heard]

    def problems(self):
        errors, self.errors = self.errors, []
        return errors

    def position(self, symbol):
        return self.strategy.position(self.symbols[symbol])


def play(script, exchange_id, exchange, *, streams=("trades",), symbols=None, **options):
    """Run `script(session)` with a broker that runs, and stop the broker."""
    loop = JumpingClock()
    complaints = []
    loop.set_exception_handler(lambda _, context: complaints.append(context))
    session = Session(exchange_id, exchange, **options)
    try:
        with warnings.catch_warnings(record=True) as caught:
            warnings.simplefilter("always")
            loop.run_until_complete(session.play(script, streams, symbols or exchange.markets))
            gc.collect()
        assert complaints == [], "the loop has something to say"
        assert [str(w.message) for w in caught if "never awaited" in str(w.message)] == []
    finally:
        left = asyncio.all_tasks(loop)
        for task in left:
            task.cancel()
        if left:
            loop.run_until_complete(asyncio.wait(left))
        loop.close()


async def nothing_more(s):
    pass


def failing_handler(where, error):
    """An error handler with an error of its own."""
    raise ValueError("the handler")


async def run_again(s):
    """Stop the broker and start it once more. It opens its streams when the
    test sets the result of the future this returns: the positions."""
    await s.broker.stop()
    await asyncio.wait({s.run})
    positions = asyncio.get_running_loop().create_future()

    async def fetch_positions():
        return await positions

    s.exchange.fetch_positions = fetch_positions
    s.run = asyncio.create_task(s.broker.run(streams=("trades",)))
    await s.quiet()
    return positions


def unfinished_tasks(s):
    """Those of the broker, except run() itself."""
    return asyncio.all_tasks() - {asyncio.current_task(), s.run}


# ── which streams are opened ─────────────────────────────────────────


@pytest.mark.parametrize("exchange_id", A_STREAM_PER_SYMBOL)
def test_these_exchanges_are_listened_to_symbol_by_symbol(exchange_id):
    x = Exchange(BTC, ETH, BTC_SWAP)
    play(nothing_more, exchange_id, x, streams=("orders",))
    usual = [args for args in x.watches if "trigger" not in args[3]]
    assert sorted(usual, key=str) == [of_symbol(BTC), of_symbol(BTC_SWAP), of_symbol(ETH)]


@pytest.mark.parametrize("exchange_id", A_STREAM_PER_TYPE)
def test_these_exchanges_are_listened_to_by_the_type_of_market(exchange_id):
    x = Exchange(*LISTED)
    play(nothing_more, exchange_id, x, streams=("orders",))
    assert sorted(x.watches, key=str) == sorted([
        of_type(type="spot"),
        of_type(type="swap", subType="linear"),
        of_type(type="swap", subType="inverse"),
        of_type(type="future", subType="linear"),
        of_type(type="future", subType="inverse"),
    ], key=str)


@pytest.mark.parametrize("exchange_id", ["hitbtc", "xt"])
def test_these_have_one_stream_for_spot_and_one_for_every_contract(exchange_id):
    """ccxt puts any other parameter, `subType` too, into the request."""
    x = Exchange(*LISTED)
    play(nothing_more, exchange_id, x, streams=("orders",))
    assert sorted(x.watches, key=str) == [of_type(type="spot"), of_type(type="swap")]


class SignsInOnce(Exchange):
    """ccxt.pro.phemex: only the first call to sign in on a connection waits
    for the answer, and a subscription that comes before it hears nothing."""

    def __init__(self, *symbols, **options):
        super().__init__(*symbols, **options)
        self.refuses = False
        self.sign_ins = 0
        self.connected = self.signed_in = False
        self.too_early = []

    async def authenticate(self):
        if self.connected:
            return
        self.connected = True
        self.sign_ins += 1
        await asyncio.sleep(CHECK / 2)
        if self.refuses:
            self.connected = False
            raise ConnectionError("signing in failed")
        self.signed_in = True

    async def watch_orders(self, symbol=None, *args):
        await self.authenticate()
        if not self.signed_in:
            self.too_early.append(symbol)
        return await super().watch_orders(symbol, *args)

    def drop_orders_stream(self, symbol=None):
        self.connected = self.signed_in = False
        super().drop_orders_stream(symbol)


def test_the_streams_of_phemex_wait_until_it_has_signed_in():
    x = SignsInOnce(BTC, ETH, BTC_SWAP, hears=one_market_type)

    async def script(s):
        for connection in (1, 2):
            assert x.sign_ins == connection and x.watches == []
            await s.later()
            assert sorted(x.watches, key=str) == [
                of_symbol(BTC), of_symbol(BTC_SWAP), of_symbol(ETH)]
            assert x.sign_ins == connection and x.too_early == []
            for symbol in (BTC, ETH, BTC_SWAP):
                x.fill(await s.buy(symbol), 1.0, 99.0)
                await s.quiet()
                assert s.fills() == [(symbol, 1.0, 99.0)]
            x.watches.clear()
            if connection == 1:
                assert await s.lose() == 3
                await s.later(RETRY)

    play(script, "phemex", x, streams=("orders",))


def test_every_stream_of_phemex_tells_that_it_could_not_sign_in():
    x = SignsInOnce(BTC, BTC_SWAP)
    x.refuses = True

    async def script(s):
        await s.until(lambda: len(s.errors) == 2)
        assert s.problems() == [("orders", "ConnectionError: signing in failed")] * 2
        assert x.watches == []
        x.refuses = False
        await s.later(CHECK)
        assert len(x.watches) == 2 and x.too_early == []

    play(script, "phemex", x, streams=("orders",))


def test_a_broker_of_phemex_signs_in_again_in_another_event_loop():
    """A lock that somebody has waited for belongs to the loop of that time."""
    x = SignsInOnce(BTC, ETH)
    errors = []
    broker = CcxtBroker("phemex", exchange=x, on_error=lambda where, e: errors.append(e))

    async def run():
        for symbol in (BTC, ETH):
            await broker.add_symbol(symbol)
        task = asyncio.create_task(broker.run(streams=("orders",), reconcile=False))
        await asyncio.sleep(2 * CHECK)
        await broker.stop()
        await asyncio.wait({task})

    for watched in (2, 4):
        x.connected = x.signed_in = False
        x._subscriptions.clear()
        asyncio.run(run())
        assert errors == [] and x.too_early == [] and len(x.watches) == watched


@pytest.mark.parametrize("options, unified", [
    ({"uta": True}, True), ({"watchOrders": {"uta": True}}, True),
    ({"uta": False, "watchOrders": {"uta": False}}, False), ({"watchOrders": {}}, False),
    ({"uta": True, "watchOrders": {"uta": False}}, False),
    ({"uta": False, "watchOrders": {"uta": True}}, True), ({}, False),
    ({"defaultUta": True}, True), ({"uta": False, "defaultUta": True}, False),
    ({"uta": True, "watchOrders": {"defaultUta": False}}, False)], ids=str)
def test_the_unified_account_of_bitget_has_one_stream_for_everything(options, unified):
    """ccxt reads the option of the method before the one of the exchange."""
    x = Exchange(BTC, BTC_SWAP)
    x.options = {"defaultType": "swap", **options}
    play(nothing_more, "bitget", x, streams=("orders",))
    conditional = (BTC_SWAP, None, None, {"trigger": True})
    assert sorted(x.watches, key=str) == ([of_type(type="spot")] if unified else [
        of_symbol(BTC), conditional, of_symbol(BTC_SWAP)])


def test_the_unified_account_of_another_exchange_changes_nothing():
    x = Exchange(BTC, BTC_SWAP)
    x.options = {"uta": True}
    play(nothing_more, "kucoin", x, streams=("orders",))
    assert sorted(x.watches, key=str) == [of_symbol(BTC), of_symbol(BTC_SWAP)]


@pytest.mark.parametrize("exchange_id", ONE_STREAM)
def test_the_other_exchanges_are_called_without_an_argument(exchange_id):
    calls = []

    class TakesNone(Exchange):
        async def watch_orders(self):
            calls.append(())
            return await super().watch_orders()

    async def script(s):
        for symbol in (BTC, BTC_SWAP):
            oid = await s.buy(symbol)
            s.exchange.fill(oid, 1.0, 99.0)
            await s.quiet()
            assert s.fills() == [(symbol, 1.0, 99.0)]
        assert len(calls) == 3, "one subscription, asked for the next update after each"

    play(script, exchange_id, TakesNone(BTC, BTC_SWAP), streams=("orders",))


@pytest.mark.parametrize("exchange_id, market, expected", [
    ("gate", {}, of_type(type="swap", subType="linear")),
    ("gate", {"type": "swap"}, of_type(type="swap", subType="linear")),
    ("gate", {"type": "swap", "inverse": True}, of_type(type="swap", subType="inverse")),
    ("hitbtc", {}, of_type(type="swap")),
    ("xt", {}, of_type(type="swap"))], ids=str)
def test_a_market_that_does_not_say_its_type_is_known_by_its_symbol(exchange_id, market, expected):
    x = Exchange(BTC, BTC_SWAP)
    x.markets = {BTC: {"precision": {"price": 0.01}},
                 BTC_SWAP: {"precision": {"price": 0.01}, **market}}
    play(nothing_more, exchange_id, x, streams=("orders",))
    assert sorted(x.watches, key=str) == [of_type(type="spot"), expected]


def test_a_market_that_says_only_whether_it_is_spot_is_believed():
    x = Exchange(BTC, BTC_SWAP)
    x.markets = {BTC: {"precision": {"price": 0.01}, "spot": False},
                 BTC_SWAP: {"precision": {"price": 0.01}, "spot": True}}
    play(nothing_more, "gate", x, streams=("orders",))
    assert x.watches == [of_type(type="swap", subType="linear"), of_type(type="spot")]


@pytest.mark.parametrize("exchange_id, hears, options", [
    ("binance", one_market_type, {}),
    ("bitstamp", nothing, {}),
    ("gate", one_market_type, {}),
    ("htx", one_market_type, {}),
    ("hitbtc", spot_or_contracts, {}),
    ("xt", spot_or_contracts, {}),
    ("phemex", one_market_type, {}),
    ("bitget", one_market_type, {}),
    ("bitget", unified_account, {"uta": True}),
    ("okx", every_order, {})], ids=lambda v: getattr(v, "__name__", str(v)))
def test_fills_on_every_type_of_market_are_heard_at_once(exchange_id, hears, options):
    """The stream alone tells of them: there is no fetch_order to ask."""
    symbols = [BTC, ETH, BTC_SWAP, ETH_SWAP, BTC_INVERSE, BTC_FUTURE]
    x = Exchange(*symbols, hears=hears)
    x.options = options
    x.has = {"fetchOrder": False}

    async def script(s):
        orders = {symbol: await s.buy(symbol) for symbol in symbols}
        for symbol, oid in orders.items():
            x.fill(oid, 1.0, 99.0)
        await s.quiet()
        assert sorted(s.fills()) == sorted((symbol, 1.0, 99.0) for symbol in symbols)
        assert [s.position(symbol) for symbol in symbols] == [1.0] * len(symbols)

    play(script, exchange_id, x)


# ── when they are opened ─────────────────────────────────────────────


def test_an_order_opens_the_stream_of_its_symbol_and_no_other():
    x = Exchange(BTC, ETH, hears=one_market_type)

    async def script(s):
        assert x.watches == []
        await s.buy(ETH)
        assert x.watches == [of_symbol(ETH)]
        await s.buy(ETH)
        assert x.watches == [of_symbol(ETH)], "it is open already"
        await s.buy(BTC)
        assert x.watches == [of_symbol(ETH), of_symbol(BTC)]

    play(script, "binance", x)


def test_an_order_opens_the_stream_of_its_type_of_market():
    x = Exchange(BTC, ETH, BTC_SWAP, ETH_SWAP, hears=one_market_type)

    async def script(s):
        for symbol in (BTC_SWAP, ETH_SWAP):
            await s.buy(symbol)
            assert x.watches == [of_type(type="swap", subType="linear")]
        for symbol in (ETH, BTC):
            await s.buy(symbol)
            assert x.watches == [of_type(type="swap", subType="linear"), of_type(type="spot")]

    play(script, "gate", x)


@pytest.mark.parametrize("exchange_id, hears, opened", [
    ("binance", one_market_type, [of_symbol(BTC_SWAP)]),
    ("gate", one_market_type, [of_type(type="swap", subType="linear")]),
    ("okx", every_order, [])])
def test_a_symbol_added_to_a_running_broker_is_listened_to_from_its_first_order(
        exchange_id, hears, opened):
    x = Exchange(BTC, BTC_SWAP, hears=hears)

    async def script(s):
        before = len(x.watches)
        await s.add(BTC_SWAP)
        s.strategy.emit_limit_buy(int(s.symbols[BTC_SWAP]), 99.0, 1.0)
        await s.quiet()
        assert x.watches[before:] == opened
        [oid] = x.orders
        x.fill(oid, 1.0, 99.0)
        await s.quiet()
        assert s.position(BTC_SWAP) == 1.0

    play(script, exchange_id, x, streams=("orders",), symbols=[BTC])


@pytest.mark.parametrize("exchange_id, stream", [
    ("binance", of_symbol(ETH)), ("okx", OF_ALL)])
def test_a_modify_opens_the_stream_of_its_order_when_it_does_not_run(exchange_id, stream):
    """The signal of a modify has the id of the order and no symbol."""
    x = Exchange(BTC, ETH)

    async def script(s):
        oid = await s.buy(ETH)
        await s.broker.stop()
        before = len(x.watches)
        s.strategy.modify_order(s.order_id, 98.0, 2.0)
        await s.quiet()
        assert x.watches[before:] == [stream]
        x.fill(oid, 2.0, 98.0)
        await s.quiet()
        assert s.fills() == [(ETH, 2.0, 98.0)]

    play(script, exchange_id, x, streams=("orders",))


@pytest.mark.parametrize("exchange_id", ["binance", "gate", "okx"])
def test_a_request_that_places_nothing_opens_no_stream(exchange_id):
    x = Exchange(BTC, ETH)

    async def script(s):
        s.strategy.modify_order(12345, 98.0, 1.0)
        s.strategy.cancel_order(12345)
        await s.later()
        assert [where for where, _ in s.problems()] == ["?", "?"], "there is no such order"
        assert x.watches == []

        await s.buy(ETH)
        await s.broker.stop()
        watched = len(x.watches)
        s.strategy.cancel_order(s.order_id)
        await s.later()
        assert x.orders["100"]["status"] == "canceled"
        assert len(x.watches) == watched

    play(script, exchange_id, x)


@pytest.mark.parametrize("ended_by", ["the error handler", "an update that makes no sense"])
def test_the_next_order_opens_and_checks_a_stream_that_has_ended(ended_by):
    x = Exchange(BTC)

    async def script(s):
        lost = await s.buy(BTC)
        await s.later()
        if ended_by == "the error handler":
            handler, s.broker.on_error = s.broker.on_error, failing_handler
            await s.lose()
            s.broker.on_error = handler
        else:
            x._send_orders([{"id": lost, "symbol": BTC, "filled": "some"}])
        await s.later()
        assert len(x.watches) == 1
        x.fill_unseen(lost, 1.0, 98.0)
        x.asked.clear()

        oid = await s.buy(BTC)
        assert len(x.watches) == 2
        assert x.asked == [oid] and s.fills() == []
        await s.later()
        assert s.fills() == [(BTC, 1.0, 98.0)]
        x.fill(oid, 1.0, 99.0)
        await s.quiet()
        assert s.fills() == [(BTC, 1.0, 99.0)]

    play(script, "okx", x)


def test_an_order_of_the_second_run_opens_the_stream_of_its_own_symbol():
    """An order of the first one is still on the book, and its stream is opened
    at the start."""
    x = Exchange(BTC, ETH, hears=one_market_type)

    async def script(s):
        await s.buy(BTC)
        number = s.order_id
        await s.broker.stop()
        await asyncio.wait({s.run})
        s.run = asyncio.create_task(s.broker.run(streams=("trades",), reconcile=False))
        await s.quiet()
        assert x.watches[-1] == of_symbol(BTC)
        x.watches.clear()

        oid = await s.buy(ETH)
        assert s.order_id == number + 1
        assert x.watches == [of_symbol(ETH)]
        await s.later()
        x.fill(oid, 1.0, 99.0)
        await s.quiet()
        assert s.fills() == [(ETH, 1.0, 99.0)]

    play(script, "binance", x)


@pytest.mark.parametrize("exchange_id", ["binance", "gate", "okx"])
def test_a_broker_that_only_watches_the_market_opens_no_private_stream(exchange_id):
    x = Exchange(BTC, ETH)

    async def script(s):
        x.feed_trades([{"price": 100.0, "amount": 1.0, "side": "buy",
                        "timestamp": round(time.time() * 1000)}])
        await s.later()
        assert x.watches == [] and x.asked == []

    play(script, exchange_id, x, streams=("trades", "book", "bbo"))


# ── one stream breaks ────────────────────────────────────────────────


def test_the_loss_of_one_stream_leaves_the_others_alone():
    x = Exchange(BTC, ETH, hears=one_market_type)

    async def script(s):
        btc, eth = await s.buy(BTC), await s.buy(ETH)
        await s.later()
        assert await s.lose(BTC) == 1
        assert (x.times_watched(BTC), x.times_watched(ETH)) == (1, 1)
        x.fill(eth, 1.0, 99.0)
        await s.quiet()
        assert s.fills() == [(ETH, 1.0, 99.0)]
        assert x.times_watched(BTC) == 1

        await s.later(1.0)
        assert x.times_watched(BTC) == 2
        x.fill(btc, 1.0, 99.0)
        await s.quiet()
        assert s.fills() == [(BTC, 1.0, 99.0)]

    play(script, "binance", x, streams=("orders",), retry_initial_delay=1.0)


def test_every_stream_has_a_retry_delay_of_its_own():
    x = Exchange(BTC, ETH, hears=one_market_type)

    async def script(s):
        await s.lose(BTC)
        await s.until(lambda: x.times_watched(BTC) == 2)
        await s.lose(BTC)
        await s.lose(ETH)
        await s.later(1.0)
        assert x.times_watched(ETH) == 2, "its first failure"
        assert x.times_watched(BTC) == 2, "its second one, the delay is an hour now"

    play(script, "binance", x, streams=("orders",), retry_multiplier=1e9)


@pytest.mark.parametrize("exchange_id", ["binance", "gate", "okx"])
def test_an_update_starts_the_retry_delay_over(exchange_id):
    x = Exchange(BTC)

    async def script(s):
        oid = await s.buy(BTC)
        for _ in range(3):
            before = len(x.watches)
            await s.lose()
            await s.later()
            assert len(x.watches) == before + 1
            x.fill(oid, 0.1, 99.0)
            await s.quiet()
            assert s.fills() == [(BTC, 0.1, 99.0)]

    play(script, exchange_id, x, streams=("orders",), retry_multiplier=1e9)


@pytest.mark.parametrize("exchange_id, hears, asked", [
    ("binance", one_market_type, [BTC]),
    ("gate", one_market_type, [BTC, ETH]),
    ("okx", every_order, [BTC, ETH, BTC_SWAP])])
def test_a_stream_that_is_back_asks_about_the_orders_it_would_have_told_of(
        exchange_id, hears, asked):
    x = Exchange(BTC, ETH, BTC_SWAP, hears=hears, bare_cancel_answer=True)

    async def script(s):
        await s.later()
        expected = []
        for symbol in (BTC, ETH, BTC_SWAP):
            live = await s.buy(symbol)
            # Nobody has said what was filled of an order that was cancelled so.
            cancelled = await s.buy(symbol)
            s.strategy.cancel_order(s.order_id)
            await s.quiet()
            if symbol in asked:
                expected += [live, cancelled]
        x.asked.clear()
        assert await s.lose(BTC) == 1
        await s.later()
        assert sorted(x.asked) == expected

    play(script, exchange_id, x, streams=("orders",))


# ── what happened before a stream was open ───────────────────────────


@pytest.mark.parametrize("exchange_id", ["okx", "bybit", "binance", "gate"])
def test_a_fill_while_the_first_stream_opens_is_found(exchange_id):
    """The answer names the order, 5 ms later it is filled, and the stream that
    would have told of it opens 145 ms after that."""
    x = Exchange(BTC, hears=one_market_type, opens_after=0.15)
    x.names_only = True

    async def script(s):
        s.strategy.market_buy(1.0)
        await s.later(0.005)
        x.fill("100", 1.0, 100.0)
        await s.later(0.3)
        assert s.fills() == [(BTC, 1.0, 100.0)]
        assert s.position(BTC) == 1.0

    play(script, exchange_id, x, orders_check_delay=0.2)


@pytest.mark.parametrize("exchange_id", ["okx", "bybit", "binance", "gate"])
def test_a_fill_the_answer_is_silent_about_is_asked_for_at_once(exchange_id):
    x = Exchange(BTC, hears=one_market_type, opens_after=NEVER, fill_market_at=100.0)
    x.names_only = True

    async def script(s):
        s.strategy.market_buy(1.0)
        await s.quiet()
        assert s.fills() == [(BTC, 1.0, 100.0)]
        assert x.asked == ["100"]

    play(script, exchange_id, x, orders_check_delay=NEVER)


def test_the_first_check_comes_orders_check_delay_after_the_subscription():
    x = Exchange(BTC)

    async def script(s):
        await s.buy(BTC)
        assert x.asked_at == [pytest.approx(0.0, abs=0.001)], "after the answer"
        x.fill_unseen("100", 1.0, 99.0)
        await s.later(0.9 * CHECK)
        assert x.asked == ["100"] and s.fills() == []
        await s.later(10 * CHECK)
        assert x.asked == ["100", "100"], "one check"
        assert x.asked_at[1] == pytest.approx(CHECK, abs=0.001)
        assert s.fills() == [(BTC, 1.0, 99.0)]

    play(script, "okx", x)


def test_a_subscription_that_fails_before_its_check_is_not_checked():
    x = Exchange(BTC)

    async def script(s):
        await s.buy(BTC)
        x.asked.clear()
        x.fill_unseen("100", 1.0, 99.0)
        await s.lose()
        await s.later(0.9)
        assert x.asked == []
        await s.later(0.2)
        assert x.asked == ["100"]
        assert x.asked_at[-1] == pytest.approx(1.0 + CHECK, abs=0.001)
        assert s.fills() == [(BTC, 1.0, 99.0)]

    play(script, "okx", x, retry_initial_delay=1.0)


def test_the_first_update_shows_that_the_stream_is_open():
    x = Exchange(BTC)

    async def script(s):
        told, lost = await s.buy(BTC), await s.buy(BTC)
        x.fill_unseen(lost, 1.0, 98.0)
        x.fill(told, 0.4, 99.0)
        await s.quiet()
        assert sorted(s.fills()) == [(BTC, 0.4, 99.0), (BTC, 1.0, 98.0)]
        x.asked.clear()
        x.fill(told, 0.6, 99.0)
        await s.quiet()
        assert s.fills() == [(BTC, 0.6, 99.0)]
        assert x.asked == [], "the updates that follow are ordinary ones"

    play(script, "okx", x, orders_check_delay=NEVER)


def test_an_order_whose_end_opens_the_stream_is_not_asked_about_again():
    x = Exchange(BTC)

    async def script(s):
        oid = await s.buy(BTC)
        assert x.asked == [oid]
        x.fill(oid, 1.0, 99.0)
        await s.later()
        assert s.fills() == [(BTC, 1.0, 99.0)]
        assert x.asked == [oid]

    play(script, "okx", x, orders_check_delay=NEVER)


def test_an_open_stream_does_not_speak_for_one_that_opens():
    x = Exchange(BTC, ETH, hears=one_market_type, fill_market_at=100.0)

    async def script(s):
        await s.buy(BTC)
        x.push("100")
        await s.quiet()
        x.asked.clear()
        x.names_only = True
        s.strategy.market_buy(1.0, symbol=ETH)
        await s.quiet()
        assert s.fills() == [(ETH, 1.0, 100.0)]
        assert x.asked == ["101"]

    play(script, "binance", x, orders_check_delay=NEVER)


@pytest.mark.parametrize("exchange_id", ["okx", "binance"])
def test_with_no_order_there_is_nothing_to_ask(exchange_id):
    x = Exchange(BTC, ETH, hears=one_market_type)

    async def script(s):
        await s.later()
        await s.lose()
        await s.later()
        assert x.asked == []

    play(script, exchange_id, x, streams=("orders",))


def test_an_order_placed_on_an_open_stream_is_not_asked_about():
    x = Exchange(BTC)

    async def script(s):
        await s.later()
        oid = await s.buy(BTC)
        await s.later()
        x.fill(oid, 1.0, 99.0)
        await s.later()
        assert s.fills() == [(BTC, 1.0, 99.0)]
        assert x.asked == []

    play(script, "okx", x, streams=("orders",))


def test_an_order_whose_answer_says_it_is_over_is_not_asked_about():
    x = Exchange(BTC, fill_market_at=100.0)

    async def script(s):
        s.strategy.market_buy(1.0)
        await s.later()
        assert s.fills() == [(BTC, 1.0, 100.0)]
        assert x.asked == []

    play(script, "okx", x)


def test_an_order_the_exchange_does_not_know_yet_is_asked_about_later():
    x = Exchange(BTC, opens_after=NEVER)
    x.names_only = True
    x.missing.add("100")

    async def script(s):
        await s.buy(BTC)
        assert x.asked == ["100"]
        assert s.errors == []
        x.missing.clear()
        x.fill_unseen("100", 1.0, 99.0)
        await s.later()
        assert s.fills() == [(BTC, 1.0, 99.0)]

    play(script, "okx", x)


def test_a_cancelled_order_the_exchange_does_not_know_yet_is_asked_about_later():
    x = Exchange(BTC, opens_after=NEVER, bare_cancel_answer=True)
    x.missing.add("100")

    async def script(s):
        oid = await s.buy(BTC)
        x.fill_unseen(oid, 0.4, 99.0)
        s.strategy.cancel_order(s.order_id)
        await s.quiet()
        assert x.asked == [oid, oid]
        x.missing.clear()
        await s.later()
        assert s.fills() == [(BTC, 0.4, 99.0)]

    play(script, "okx", x)


def test_an_order_answered_too_late_for_the_check_and_not_found_is_reported():
    """No check of the stream will ask again."""
    x = Exchange(BTC)
    x.holds_placements = True
    x.missing.add("100")

    async def script(s):
        oid = await s.buy(BTC)
        await s.later()
        assert x.asked == []
        x.answer(oid)
        await s.quiet()
        assert x.asked == [oid]
        assert s.problems() == [(BTC, "OrderNotFound: 100")]

    play(script, "okx", x)


def test_an_order_the_check_does_not_find_is_reported():
    x = Exchange(BTC)
    x.missing.add("100")

    async def script(s):
        await s.buy(BTC)
        await s.later()
        assert x.asked == ["100", "100"]
        assert s.problems() == [(BTC, "OrderNotFound: 100")]

    play(script, "okx", x)


def test_any_other_answer_to_the_early_question_is_reported():
    x = Exchange(BTC)
    x.fail_fetch.add("100")

    async def script(s):
        oid = await s.buy(BTC)
        assert s.problems() == [(BTC, "RuntimeError: fetch of 100 failed")]
        x.fail_fetch.clear()
        x.fill(oid, 1.0, 99.0)
        await s.quiet()
        assert s.fills() == [(BTC, 1.0, 99.0)]

    play(script, "okx", x, orders_check_delay=NEVER)


@pytest.mark.parametrize("request_", ["placement", "modify"])
def test_an_answer_while_the_stream_is_down_is_followed_by_a_question(request_):
    x = Exchange(BTC)

    async def script(s):
        if request_ == "modify":
            await s.buy(BTC)
        await s.later()
        await s.lose()
        x.asked.clear()
        x.names_only = True
        if request_ == "modify":
            x.on_edit = {"replace": True, "fill": (1.0, 99.0)}
            s.strategy.modify_order(s.order_id, 99.0, 1.0)
        else:
            x.filled_at_once = 1.0
            await s.buy(BTC)
        await s.quiet()
        assert list(x.orders)[-1] in x.asked
        assert s.fills() == [(BTC, 1.0, 99.0)]

    play(script, "okx", x, streams=("orders",), retry_initial_delay=NEVER)


@pytest.mark.parametrize("opened", ["for the first time", "again"])
@pytest.mark.parametrize("check", ["over", "waiting"])
def test_an_order_answered_too_late_for_the_check_is_asked_about(opened, check):
    x = Exchange(BTC)

    async def script(s):
        if opened == "again":
            await s.later()
        if check == "waiting":
            await s.buy(BTC)
            x.holds_questions_about = {"100"}
        x.holds_placements = True
        oid = await s.buy(BTC)
        if opened == "again":
            await s.lose()
        await s.later()
        assert oid not in x.asked
        x.names_only = True
        x.fill_unseen(oid, 1.0, 99.0)
        x.answer(oid)
        await s.quiet()
        assert s.fills() == [(BTC, 1.0, 99.0)]
        assert x.asked.count(oid) == 1

    play(script, "okx", x, streams=("orders",))


def test_the_latest_cancelled_orders_are_counted_for_each_stream(monkeypatch):
    monkeypatch.setattr(lrvx.ccxt, "_ENDED_ORDERS_ASKED", 2)
    x = Exchange(BTC, ETH, hears=one_market_type, bare_cancel_answer=True)

    async def script(s):
        await s.later()
        cancelled = []
        for symbol in (BTC, ETH, ETH, ETH):
            cancelled.append(await s.buy(symbol))
            s.strategy.cancel_order(s.order_id)
            await s.quiet()
        for symbol, latest in ((BTC, cancelled[:1]), (ETH, cancelled[2:])):
            x.asked.clear()
            assert await s.lose(symbol) == 1
            await s.later()
            assert x.asked == latest

    play(script, "binance", x, streams=("orders",))


def test_the_check_of_another_stream_asks_for_no_question():
    x = Exchange(BTC, ETH, hears=one_market_type)

    async def script(s):
        eth = await s.buy(ETH)
        await s.later()
        x.asked.clear()
        x.holds_placements = True
        oid = await s.buy(BTC)
        assert await s.lose(ETH) == 1
        await s.later()
        assert x.asked == [eth]
        x.answer(oid)
        await s.later()
        assert x.asked == [eth]

    play(script, "binance", x, streams=("orders",))


@pytest.mark.parametrize("exchange_id", ["bybit", "bybiteu", "bybitid"])
def test_bybit_gets_the_acknowledgement_with_every_question(exchange_id):
    x = Exchange(BTC)

    async def script(s):
        await s.buy(BTC)
        await s.later()
        assert [c for c in x.calls if c[0] == "fetch"] == [
            ("fetch", "100", BTC, {"acknowledged": True})] * 2

    play(script, exchange_id, x)


def test_an_exchange_may_write_into_the_parameters_of_a_question():
    given = []

    class Writes(Exchange):
        async def fetch_order(self, oid, sym=None, params=None):
            given.append(dict(params))
            params.clear()
            return await super().fetch_order(oid, sym, params)

    async def script(s):
        await s.buy(BTC)
        await s.later()
        assert given == [{"acknowledged": True}] * 2

    play(script, "bybit", Writes(BTC))


@pytest.mark.parametrize("named", [{}, {"id": None}, {"id": "another"}], ids=str)
def test_an_answer_is_about_the_order_that_was_asked_about(named):
    class Names(Exchange):
        async def fetch_order(self, *args):
            order = await super().fetch_order(*args)
            del order["id"]
            return {**order, **named}

    x = Names(BTC, fill_market_at=100.0)
    x.names_only = True

    async def script(s):
        s.strategy.market_buy(1.0)
        await s.later()
        assert s.fills() == [(BTC, 1.0, 100.0)]

    play(script, "okx", x)


def test_with_nothing_to_ask_there_is_nothing_to_warn_of(caplog):
    x = Exchange(BTC)
    x.has = {"fetchOrder": False}

    async def script(s):
        await s.later()
        await s.lose()
        await s.later()

    play(script, "okx", x, streams=("orders",))
    assert [r.getMessage() for r in caplog.records] == []


def test_an_exchange_without_fetch_order_is_warned_of_once(caplog):
    x = Exchange(BTC, ETH, hears=one_market_type)
    x.has = {"fetchOrder": False}

    async def script(s):
        await s.buy(BTC)
        oid = await s.buy(ETH)
        await s.later()
        await s.lose()
        await s.later()
        x.fill(oid, 1.0, 99.0)
        await s.quiet()
        assert s.fills() == [(ETH, 1.0, 99.0)]
        assert x.asked == []

    play(script, "binance", x)
    assert sum("fetch_order" in r.getMessage() for r in caplog.records) == 1


# ── questions do not hold the stream ─────────────────────────────────


@pytest.mark.parametrize("exchange_id", ["okx", "binance"])
@pytest.mark.parametrize("opened", ["for the first time", "again"])
def test_updates_are_heard_while_no_question_is_answered(opened, exchange_id):
    x = Exchange(BTC, hears=one_market_type)

    async def script(s):
        if opened == "for the first time":
            x.holds_questions_about = ANY
        one, two = await s.buy(BTC), await s.buy(BTC)
        await s.later()
        if opened == "again":
            x.holds_questions_about = ANY
            await s.lose()
            await s.later()
        assert set(x.held) == {one, two}
        for oid, qty in ((one, 0.4), (one, 0.6), (two, 1.0)):
            x.fill(oid, qty, 99.0)
            await s.quiet()
            assert s.fills() == [(BTC, qty, 99.0)]
        assert s.position(BTC) == pytest.approx(2.0)

    play(script, exchange_id, x)


@pytest.mark.parametrize("asked_by", ["the answers", "one check", "two checks"])
def test_no_more_than_five_questions_wait_at_a_time(asked_by):
    x = Exchange(BTC, ETH, hears=one_market_type)

    async def script(s):
        if asked_by != "the answers":
            await s.later()
        x.holds_questions_about = ANY
        orders = [await s.buy(ETH if asked_by == "two checks" and i % 2 else BTC)
                  for i in range(12)]
        if asked_by != "the answers":
            assert x.asked == []
            await s.lose()
            await s.later()
        for _ in orders:
            assert x.held
            x.answer(x.held[0])
            await s.quiet()
        assert sorted(x.asked) == orders
        assert x.most_in_flight == 5

    play(script, "binance", x, streams=("orders",),
         orders_check_delay=NEVER if asked_by == "the answers" else CHECK)


@pytest.mark.parametrize("trouble", ["an error", "no answer"])
def test_trouble_with_one_question_does_not_stop_the_others(trouble):
    x = Exchange(BTC)

    async def script(s):
        await s.later()
        orders = [await s.buy(BTC) for _ in range(8)]
        for oid in orders:
            x.fill_unseen(oid, 1.0, 99.0)
        # Whichever order the broker begins with.
        first_asked = Orders(lambda oid: oid == x.asked[0])
        if trouble == "an error":
            x.fail_fetch = first_asked
        else:
            x.holds_questions_about = first_asked
        await s.lose()
        await s.later()
        assert sorted(x.asked) == orders
        assert s.fills() == [(BTC, 1.0, 99.0)] * 7
        assert s.problems() == ([(BTC, f"RuntimeError: fetch of {x.asked[0]} failed")]
                                if trouble == "an error" else [])

    play(script, "okx", x, streams=("orders",))


def test_the_questions_asked_while_the_broker_reconciles_count_too():
    x = Exchange(BTC)
    x.holds_questions_about = ANY

    async def script(s):
        positions = await run_again(s)
        for _ in range(4):
            await s.buy(BTC)
        positions.set_result([])
        await s.quiet()
        for _ in range(4):
            await s.buy(BTC)
        assert x.in_flight == 5

    play(script, "okx", x, orders_check_delay=NEVER)


def test_questions_nobody_answers_make_room_for_the_check():
    x = Exchange(BTC)
    x.holds_questions_about = ANY

    async def script(s):
        orders = [await s.buy(BTC) for _ in range(7)]
        assert x.held == orders[:5]
        x.holds_questions_about = ()
        for oid in orders:
            x.fill_unseen(oid, 1.0, 99.0)
        await s.later()
        assert s.fills() == [(BTC, 1.0, 99.0)] * 7
        assert sorted(x.asked[5:]) == orders

    play(script, "okx", x)


@pytest.mark.parametrize("trouble", ["a check has dropped it", "the error handler fails"])
def test_a_question_asked_before_the_run_opens_its_streams_does_not_end_it(trouble, caplog):
    """The order is placed while the broker is reconciling."""
    x = Exchange(BTC)
    x.holds_questions_about = {"100"}

    async def script(s):
        positions = await run_again(s)
        oid = await s.buy(BTC)
        assert x.held == [oid]
        positions.set_result([])
        await s.quiet()

        if trouble == "the error handler fails":
            handler, s.broker.on_error = s.broker.on_error, failing_handler
            x.answer(oid, RuntimeError("the fetch"))
            await s.quiet()
            s.broker.on_error = handler
        else:
            x.push(oid)
            await s.quiet()
            assert x.asked == [oid, oid]
        assert not s.run.done()
        x.fill(oid, 1.0, 99.0)
        await s.quiet()
        assert s.fills() == [(BTC, 1.0, 99.0)]

    play(script, "okx", x, orders_check_delay=NEVER)
    assert [str(r.exc_info[1]) for r in caplog.records] == (
        ["the handler"] if trouble == "the error handler fails" else [])


def test_a_question_dropped_before_its_turn_does_not_end_the_run():
    """In one turn of the loop the order is answered and the broker opens its
    streams; in the next an update of the order comes before the question."""
    x = Exchange(BTC)
    x.holds_placements = True

    async def script(s):
        positions = await run_again(s)
        oid = await s.buy(BTC)
        asyncio.get_running_loop().call_soon(x.push, oid)
        x.answer(oid)
        positions.set_result([])
        await s.quiet()
        assert x.asked == [oid], "the question of the check, and not the one before it"
        assert not s.run.done()

    play(script, "okx", x, orders_check_delay=NEVER)


def test_the_orders_that_still_wait_for_an_answer_are_asked_about_first():
    x = Exchange(BTC)
    x.holds_questions_about = ANY

    async def script(s):
        orders = [await s.buy(BTC) for _ in range(9)]
        await s.later()
        x.answer(orders[0])
        x.answer(orders[1])
        await s.quiet()
        assert x.held == orders[2:7]
        # Its end is known now, so there is nothing to ask.
        x.fill(orders[7], 1.0, 99.0)
        await s.quiet()

        x.asked.clear()
        x.holds_questions_about = ()
        assert await s.lose() == 1
        await s.later()
        waiting = orders[2:7] + orders[8:]
        assert x.asked[:6] == waiting
        assert sorted(x.asked[6:]) == orders[:2]
        assert s.fills() == [(BTC, 1.0, 99.0)]

    play(script, "okx", x, streams=("orders",))


def test_a_stream_that_keeps_breaking_asks_about_every_order():
    """Between two breaks there is time for five answers."""
    class Slow(Exchange):
        async def fetch_order(self, *args):
            order = await super().fetch_order(*args)
            await asyncio.sleep(1.0)
            return order

    x = Slow(BTC)

    async def script(s):
        orders = [await s.buy(BTC) for _ in range(12)]
        await s.later(10.0)
        x.asked.clear()
        x.fill_unseen(orders[-1], 1.0, 99.0)
        for _ in range(3):
            assert await s.lose() == 1
            await s.later(1.5)
        assert set(x.asked) == set(orders)
        assert s.fills() == [(BTC, 1.0, 99.0)]

    play(script, "okx", x, retry_multiplier=1.0)


def test_questions_that_are_answered_leave_nothing_behind():
    x = Exchange(BTC)

    def tasks_over():
        gc.collect()
        return sum(isinstance(o, asyncio.Task) and o.done() for o in gc.get_objects())

    async def script(s):
        await s.buy(BTC)
        before = tasks_over()
        for _ in range(20):
            await s.buy(BTC)
        assert len(x.asked) == 21 and x.in_flight == 0
        assert tasks_over() - before < 5

    play(script, "okx", x, orders_check_delay=NEVER)


def test_orders_on_hundreds_of_symbols_do_not_hold_up_the_loop():
    """Each has a stream of its own, and none of them is open yet."""
    x = Exchange(BTC)
    x.markets = {f"C{i}/USDT:USDT": listing("swap") for i in range(300)}

    async def script(s):
        start = time.process_time()
        for symbol in x.markets:
            s.strategy.limit_buy(99.0, 1.0, symbol=symbol)
        await s.until(lambda: len(x.asked) == 2 * len(x.markets))
        # It takes a tenth of a second, and takes half a minute if every order
        # is looked for in every stream.
        assert time.process_time() - start < 5.0

    play(script, "binance", x, streams=("orders",))


# ── a fill heard of twice ────────────────────────────────────────────


@pytest.mark.parametrize("first", ["the answer", "the stream"])
def test_a_fill_in_the_answer_on_the_stream_and_in_the_check_is_one_fill(first):
    x = Exchange(BTC)
    x.filled_at_once = 0.4
    x.holds_placements = True

    async def script(s):
        oid = await s.buy(BTC)
        if first == "the stream":
            x.push(oid)
            await s.quiet()
        x.answer(oid)
        await s.quiet()
        x.push(oid)
        await s.later()
        assert oid in x.asked
        assert s.fills() == [(BTC, 0.4, 99.0)]
        x.fill(oid, 0.6, 98.0)
        x.push(oid)
        await s.later()
        assert s.fills() == [(BTC, 0.6, 98.0)]
        assert s.position(BTC) == pytest.approx(1.0)

    play(script, "okx", x)


def test_an_answer_older_than_the_stream_takes_nothing_back():
    x = Exchange(BTC)

    async def script(s):
        await s.later()
        oid = await s.buy(BTC)
        x.fill_unseen(oid, 0.4, 99.0)
        x.holds_questions_about = {oid}
        await s.lose()
        await s.later()
        assert x.held == [oid]
        x.fill(oid, 0.6, 98.0)
        await s.quiet()
        assert s.position(BTC) == pytest.approx(1.0)
        heard = s.fills()
        x.answer(oid)
        await s.quiet()
        assert s.fills() == []
        assert s.position(BTC) == pytest.approx(1.0)
        assert sum(qty for _, qty, _ in heard) == pytest.approx(1.0)

    play(script, "okx", x, streams=("orders",))


# ── the broker stops ─────────────────────────────────────────────────

ways_to_end = pytest.mark.parametrize("how", ["stop", "close", "cancel run"])


@ways_to_end
@pytest.mark.parametrize("busy_with", [
    "opening the streams", "waiting to subscribe again", "the early questions", "the checks"])
def test_nothing_is_left_of_a_broker_that_has_stopped(busy_with, how):
    x = Exchange(BTC, ETH, hears=one_market_type,
                 opens_after=NEVER if busy_with == "opening the streams" else None)
    if busy_with == "the early questions":
        x.holds_questions_about = ANY

    async def script(s):
        orders = [await s.buy(BTC), await s.buy(ETH)]
        if busy_with == "the early questions":
            assert x.held == orders
        elif busy_with == "the checks":
            await s.later()
            x.holds_questions_about = ANY
            await s.lose()
            await s.until(lambda: sorted(x.held) == orders)
        elif busy_with == "waiting to subscribe again":
            assert await s.lose() == 2
        await s.end(how)

    play(script, "binance", x, orders_check_delay=(
        NEVER if busy_with == "the early questions" else CHECK),
        retry_initial_delay=NEVER if busy_with == "waiting to subscribe again" else RETRY)


@ways_to_end
@pytest.mark.parametrize("fails", ["the stream", "the question"])
def test_a_failure_at_the_moment_of_the_stop_is_not_left_unread(fails, how):
    """The error may have got to any point between the exchange and the broker."""
    async def script(s, x, turns):
        oid = await s.buy(BTC)
        await s.later()
        await s.lose()
        if fails == "the question":
            x.holds_questions_about = {oid}
            await s.later()
            x.answer(oid, RuntimeError("the fetch"))
        else:
            await s.later(RETRY + 0.1 * CHECK)
            x.drop_orders_stream()
        for _ in range(turns):
            await asyncio.sleep(0)
        await s.end(how)
        s.problems()

    for turns in range(8):
        x = Exchange(BTC, hears=one_market_type)
        play(lambda s, x=x, turns=turns: script(s, x, turns), "binance", x)


@ways_to_end
def test_an_order_placed_right_before_the_end_leaves_nothing(how):
    x = Exchange(BTC, ETH, hears=one_market_type)
    x.holds_questions_about = ANY

    async def script(s):
        await s.buy(BTC)
        s.strategy.limit_buy(99.0, 1.0, symbol=ETH)
        await s.end(how)

    play(script, "binance", x, orders_check_delay=NEVER)


@pytest.mark.parametrize("stream", ["open", "opening"])
def test_a_placement_answered_after_the_run_was_cancelled_is_not_asked_about(stream):
    x = Exchange(BTC)

    async def script(s):
        if stream == "open":
            await s.later()
        x.holds_placements = True
        oid = await s.buy(BTC)
        s.run.cancel()
        await asyncio.wait({s.run})
        x.answer(oid)
        await s.quiet()
        assert x.asked == []
        assert not unfinished_tasks(s)

    play(script, "okx", x, streams=("orders",))


def test_a_stream_that_ends_takes_its_questions_with_it():
    x = Exchange(BTC, ETH, hears=one_market_type)
    x.holds_questions_about = ANY

    async def script(s):
        btc, eth = await s.buy(BTC), await s.buy(ETH)
        assert x.held == [btc, eth]
        handler, s.broker.on_error = s.broker.on_error, failing_handler
        await s.lose(BTC)
        s.broker.on_error = handler
        assert x.held == [eth]
        assert x.in_flight == 1

    play(script, "binance", x, orders_check_delay=NEVER)


@pytest.mark.parametrize("how", ["stop", "close"])
def test_a_broker_that_trades_after_its_run_was_cancelled_can_be_stopped(how):
    """The stop has nobody to share the work with, and orders are still being placed."""
    x = Exchange(BTC, ETH, hears=one_market_type)

    async def script(s):
        s.run.cancel()
        await asyncio.wait({s.run})
        await s.buy(BTC)
        s.strategy.limit_buy(99.0, 1.0, symbol=ETH)
        await s.end(how)

    play(script, "binance", x)


@pytest.mark.parametrize("run", ["runs", "has been cancelled"])
@pytest.mark.parametrize("how", ["stop", "close"])
def test_a_placement_answered_while_the_broker_stops_leaves_nothing(how, run):
    """The answer may come at any point of the stop, or after it. close() waits
    for it."""
    def answered_after(turns):
        x = Exchange(BTC)
        x.holds_placements = True
        x.holds_questions_about = ANY
        over = []

        async def end(s):
            await getattr(s.broker, how)()
            assert x.in_flight == 0, "the broker has not waited for its question"

        async def script(s):
            if run == "has been cancelled":
                s.run.cancel()
                await asyncio.wait({s.run})
            oid = await s.buy(BTC)
            stop = asyncio.create_task(end(s))
            for _ in range(turns):
                await asyncio.sleep(0)
            over.append(stop.done())
            asked = len(x.asked)
            x.answer(oid)
            await asyncio.wait_for(stop, LIMIT)
            await s.quiet()
            assert not unfinished_tasks(s)
            assert not over[0] or len(x.asked) == asked

        play(script, "okx", x, orders_check_delay=NEVER)
        return over[0]

    assert {answered_after(turns) for turns in range(12)} == (
        {False} if how == "close" else {False, True})


@pytest.mark.parametrize("how", ["stop", "close"])
def test_a_broker_that_stops_waits_for_its_questions_to_end(how):
    """The exchange needs some time to drop a request."""
    class Slow(Exchange):
        async def fetch_order(self, *args):
            try:
                return await super().fetch_order(*args)
            finally:
                await asyncio.sleep(1.0)

    x = Slow(BTC)
    x.holds_questions_about = ANY

    async def script(s):
        oid = await s.buy(BTC)
        assert x.held == [oid]
        await getattr(s.broker, how)()
        assert not unfinished_tasks(s)

    play(script, "okx", x, orders_check_delay=NEVER)


def test_a_broker_that_was_stopped_begins_anew():
    """Its streams are opened again, and until then its orders are asked about."""
    x = Exchange(BTC, ETH, hears=one_market_type, bare_cancel_answer=True)

    async def script(s):
        await s.buy(BTC)
        eth = await s.buy(ETH)
        order_on_eth = s.order_id
        await s.broker.stop()
        x.asked.clear()
        x.watches.clear()

        x.names_only = True
        x.filled_at_once = 1.0
        await s.buy(BTC)
        assert x.watches == [of_symbol(BTC)]
        assert x.asked == ["102"]
        assert s.fills() == [(BTC, 1.0, 99.0)]

        # Nobody listens to this symbol now.
        s.strategy.cancel_order(order_on_eth)
        await s.quiet()
        assert x.orders[eth]["status"] == "canceled"
        assert x.asked == ["102"]

        x.filled_at_once = 0.0
        await s.buy(ETH)
        assert x.watches == [of_symbol(BTC), of_symbol(ETH)]
        assert x.asked == ["102", "103"]

    play(script, "binance", x, streams=("orders",), orders_check_delay=NEVER)


@pytest.mark.parametrize("how", ["stop", "cancel run"])
def test_a_broker_asks_in_every_event_loop_it_runs_in(how):
    """More questions than go out at a time, so that some of them wait."""
    x = Exchange(BTC, fill_market_at=100.0)
    x.names_only = True
    s = Session("okx", x)

    async def first():
        await s.add(BTC)
        s.strategy = Listener([s.symbols[BTC]])
        s.broker.add_strategy(s.strategy)

    async def trade():
        s.run = asyncio.create_task(s.broker.run(streams=("trades",), reconcile=False))
        await s.quiet()
        for _ in range(12):
            s.strategy.market_buy(1.0)
        await s.later()
        assert s.fills() == [(BTC, 1.0, 100.0)] * 12

    async def cancel_all():
        tasks = asyncio.all_tasks() - {asyncio.current_task()}
        for t in tasks:
            t.cancel()
        await asyncio.gather(*tasks, return_exceptions=True)

    for parts in ([first(), trade(), s.end(how)], [trade(), cancel_all()]):
        # The queues of the exchange belong to the loop of their time.
        x._queues.clear()
        x._subscriptions.clear()
        loop = JumpingClock()
        try:
            for part in parts:
                loop.run_until_complete(part)
        finally:
            loop.close()
    assert s.errors == []
