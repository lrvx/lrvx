"""What CcxtBroker does when it does not know whether an order was placed.

A placement can fail with no word of the exchange about the order: the answer is
lost on the way, or it names no order. The order may be live all the same. The
broker never sends it again. It looks for it, on the orders stream and in the
exchange's lists of orders, until it is found, or the exchange has shown that it
does not have it, or the time is up.

The exchange here is in process and loses what a test tells it to. The clock of
the event loop jumps to the next timer instead of waiting for it, and the time of
day goes with it, so the search takes its real 30 seconds and the test none.

``binance`` stands for the exchanges that are told the client order id of an
order, ``mexc`` for the rest. The orders of an exchange are called "100", "101"
and so on.
"""
from __future__ import annotations

import asyncio
import contextlib
import gc
import os
import sys
import warnings
from types import SimpleNamespace
from unittest import mock

import pytest

sys.path.insert(0, os.path.dirname(__file__))

import lrvx  # noqa: E402
import lrvx.ccxt  # noqa: E402
from lrvx import _ccxt_triggers  # noqa: E402
from lrvx.ccxt import CcxtBroker  # noqa: E402
from support.fake_ccxt import (  # noqa: E402
    CLIENT_ID_FORMS, BadResponse, ExchangeError, InsufficientFunds, ListingExchange, NetworkError,
    RequestTimeout, without_client_id)

BTC, ETH, BTC_SWAP = "BTC/USDT", "ETH/USDT", "BTC/USDT:USDT"
EPOCH = 1_790_000_000
SEARCH = [1.0, 3.0, 7.0, 15.0, 30.0]
TIMED_OUT = (BTC, "RequestTimeout: POST timed out")
NO_LISTS = (BTC, "NetworkError: no lists today")

ALL_LISTS = ("fetchOpenOrders", "fetchCanceledAndClosedOrders")
# An exchange that can show all of its orders does it in one of these ways.
FINISHED_LISTS = [("fetchCanceledAndClosedOrders",), ("fetchClosedOrders", "fetchCanceledOrders"),
                  ("fetchOrders",), ("fetchClosedOrders",)]

everywhere = pytest.mark.parametrize("exchange_id", ["binance", "mexc"])


class JumpingClock(asyncio.SelectorEventLoop):
    """An event loop that does not wait: when nothing else is due, its clock is
    set to the next timer."""

    _now = 0.0

    def time(self):
        return self._now

    def is_busy(self):
        """Whether there is something to do without waiting for a timer."""
        return bool(self._ready) or any(
            timer.when() <= self._now for timer in self._scheduled if not timer.cancelled())

    def _run_once(self):
        if not self._ready:
            timers = [timer.when() for timer in self._scheduled if not timer.cancelled()]
            self._now = max(self._now, min(timers, default=self._now))
        super()._run_once()


class Listener(lrvx.Strategy):
    def __init__(self, symbols):
        super().__init__(symbols)
        self.heard = []
        self.reasons = []
        self.trades = 0

    def on_trade(self, ctx, trade):
        self.trades += 1

    def on_fill(self, ctx, event):
        self._note(event)

    def on_order_update(self, ctx, event):
        self._note(event)

    def _note(self, event):
        fill = (round(event.fill_qty, 6), round(event.fill_price, 6)) if event.fill_qty else ()
        self.heard.append((event.order_id, event.status, *fill))
        if event.status == "REJECTED":
            self.reasons.append(event.reject_reason)


class OwnRequests(CcxtBroker):
    """A broker whose user places the stops, take-profits and trailing stops it has
    no request for, by a name the exchange itself has for the trigger or the distance.
    They go out as ``stop_market`` and so on, with that name in the params."""

    always = False

    def order_params(self, ccxt_sym, sig):
        params = super().order_params(ccxt_sym, sig)
        kind, market = sig.order_type.upper(), self._market(ccxt_sym)
        try:
            if self.always and kind not in ("MARKET", "LIMIT", "CLOSE_POSITION"):
                raise _ccxt_triggers.TriggerRefused
            if kind == "TRAILING_STOP":
                _ccxt_triggers.trailing(market, sig.side, sig.quantity, params, params)
            elif "stopPrice" in params:
                _ccxt_triggers.placement(market, _ccxt_triggers.Trigger(
                    sig.side, kind.startswith(("TP", "TAKE_PROFIT")), params["stopPrice"],
                    sig.price if kind.endswith("LIMIT") else None,
                    bool(params.get("reduceOnly"))), params)
        except _ccxt_triggers.TriggerRefused:
            name = "callbackRatio" if kind == "TRAILING_STOP" else "triggerPx"
            params[name] = params.get("stopPrice", 5.0)
        return params


class OwnStops(OwnRequests):
    """The same with every one of them, whatever requests the broker has."""

    always = True


class ClosedSpy:
    """The broker's runner, with order_closed calls written down."""

    def __init__(self, runner, closed):
        self._runner = runner
        self._closed = closed

    def order_closed(self, order_id):
        self._closed.append(order_id)
        self._runner.order_closed(order_id)

    def __getattr__(self, name):
        return getattr(self._runner, name)


class Session:
    """A broker that runs, with one strategy on every symbol of the exchange."""

    def __init__(self, exchange_id, exchange, *, broker_class=OwnRequests, on_error=None,
                 **options):
        self.exchange = exchange
        self.errors = []
        self.closed = []
        self.sent = 0
        self.ended = False

        def note(where, e):
            self.errors.append((where, f"{type(e).__name__}: {e}"))
            if on_error is not None:
                on_error(where, e)

        self.broker = broker_class(exchange_id, exchange=exchange, on_error=note, **options)

    async def play(self, script):
        self.symbols = {name: await self.broker.add_symbol(name)
                        for name in self.exchange.markets}
        self.first = next(iter(self.symbols))
        self.strategy = Listener(list(self.symbols.values()))
        self.broker.add_strategy(self.strategy)
        self.run = asyncio.create_task(self.broker.run(streams=("trades",), reconcile=False))
        await self.quiet()
        self.broker._runner = ClosedSpy(self.broker._runner, self.closed)
        await script(self)
        if not self.ended:
            await self.later(60)
            assert self.exchange.held("create") + self.exchange.held("list") == []
            assert self.broker._pending_placements == {}
            assert self.broker._strangers == {} and self.broker._kept_updates == []
            assert [t for t in self.broker._tasks if "placement" in t.get_name()] == []
            assert [s for s in self.broker._orders_streams if s.searches] == []
            await self.end("stop")
        assert self.problems() == [], "the test did not look at this"
        assert self.news() == [], "the test did not look at this"
        assert len(self.exchange.sent("create")) == self.sent, "every order is sent once"

    async def end(self, how):
        """Stop the broker. Nothing it has started may be left, and nothing
        more is asked of the exchange."""
        self.ended = True
        if how == "cancel run":
            self.run.cancel()
        else:
            await getattr(self.broker, how)()
        await asyncio.wait({self.run}, timeout=5)
        await self.quiet()
        left = asyncio.all_tasks() - {asyncio.current_task()}
        assert not left, f"still running after {how}: {left}"
        calls, listed = list(self.exchange.calls), len(self.exchange.listed)
        await self.later(60)
        assert (self.exchange.calls, len(self.exchange.listed)) == (calls, listed)

    async def quiet(self):
        """Let everything happen that waits for no timer and for no answer."""
        loop = asyncio.get_running_loop()
        for _ in range(1000):
            if not loop.is_busy():
                return
            await asyncio.sleep(0)
        raise AssertionError("there is no end to it")

    async def later(self, seconds):
        await asyncio.sleep(seconds)
        await self.quiet()

    async def at(self, seconds):
        """Go on to this time of the loop's clock, which starts at 0."""
        await self.later(seconds - asyncio.get_running_loop().time())

    async def send(self, emit):
        """Let the strategy place an order. Returns its id."""
        self.sent += 1
        order = emit(self.strategy)
        await self.quiet()
        return order

    async def buy(self, qty=1.0, price=99.0, symbol=BTC):
        return await self.send(lambda s: s.limit_buy(price, qty, symbol=symbol))

    async def act(self, emit):
        """Let the strategy do something about the orders it has."""
        emit(self.strategy)
        await self.quiet()

    async def lose(self, what, emit=None):
        """Place an order, and lose it, the answer, or the id in the answer."""
        self.exchange.loses = what
        order = await (self.buy() if emit is None else self.send(emit))
        self.exchange.loses = None
        if what != "the id":
            assert self.problems() == [(self.first, TIMED_OUT[1])], "the error is told at once"
        return order

    def news(self):
        """(order id, status, quantity and price of a fill) of what the strategy
        has heard since the last call."""
        heard, self.strategy.heard[:] = list(self.strategy.heard), []
        return heard

    def problems(self):
        errors, self.errors[:] = list(self.errors), []
        return errors

    def position(self, symbol=BTC):
        return self.strategy.position(self.symbols[symbol])

    def hears_that_it_is_unknown(self, order, *, alike=(), besides=()):
        """One error says that the outcome is not known. It names the orders
        that may be the lost one, and no other."""
        assert self.news() == [], "REJECTED would be a guess"
        assert self.closed == []
        problems = self.problems()
        [(where, text)] = [e for e in problems if "not known" in e[1]]
        assert [e for e in problems if "not known" not in e[1]] == list(besides)
        assert where == self.first
        for part in (f"order {order} ", "POST timed out", "position may differ"):
            assert part in text
        assert [oid for oid in self.exchange.orders if oid in text] == list(alike)


def play(script, exchange_id, exchange, *, may_complain=False, **options):
    """Run `script(session)` with a broker that runs, and stop the broker."""
    loop = JumpingClock()
    complaints = []
    loop.set_exception_handler(lambda _, context: complaints.append(context))
    session = Session(exchange_id, exchange, **options)
    gc.freeze()  # so that the collection below has only the objects of this test to look at
    try:
        with warnings.catch_warnings(record=True) as caught, \
                mock.patch("time.time", lambda: EPOCH + loop.time()), \
                mock.patch("time.time_ns", lambda: int((EPOCH + loop.time()) * 1e9)):
            warnings.simplefilter("always")
            loop.run_until_complete(session.play(script))
            gc.collect()
        assert may_complain or complaints == [], "the loop has something to say"
        assert [str(w.message) for w in caught if "never awaited" in str(w.message)] == []
    finally:
        gc.unfreeze()
        left = asyncio.all_tasks(loop)
        for task in left:
            task.cancel()
        if left:
            loop.run_until_complete(asyncio.wait(left))
        loop.close()


def cancel_not_sent(order):
    return (BTC, f"ValueError: CANCEL: no ccxt order id tracked for lrvx order_id={order}")


def not_looked_for(order):
    return (BTC, f"RuntimeError: it is not known whether order {order} was placed "
                 f"({TIMED_OUT[1]}), and the broker has stopped and does not look for it: "
                 "it may be live")


# ── the order is there, only the answer is lost ──────────────────────


@everywhere
def test_a_resting_order_is_found_among_the_open_ones(exchange_id):
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.lose("the answer")
        await s.at(0.9)
        assert s.news() == []
        await s.at(1)
        assert s.news() == [(order, "ACCEPTED")]
        x.fill("100", 0.4, 99.0)
        x.fill("100", 0.6, 98.0)
        await s.quiet()
        assert s.news() == [(order, "PARTIALLY_FILLED", 0.4, 99.0), (order, "FILLED", 0.6, 98.0)]
        assert s.position() == 1.0
        assert s.closed == [order]
        await s.at(60)
        assert set(x.listed_at) == {1.0}, "it is found, there is nothing more to look for"

    play(script, exchange_id, x)


@everywhere
@pytest.mark.parametrize("finished", FINISHED_LISTS, ids="+".join)
def test_a_market_order_that_is_filled_before_anyone_looks_is_found(exchange_id, finished):
    x = ListingExchange(BTC, lists=("fetchOpenOrders", *finished), fill_market_at=100.5)

    async def script(s):
        order = await s.lose("the answer", lambda s: s.market_buy(1.0))
        await s.at(1)
        assert s.news() == [(order, "FILLED", 1.0, 100.5)]
        assert s.position() == 1.0
        assert s.closed == [order]
        assert s.broker._lrvx_to_ccxt_order == {}, "there is nothing left to cancel"

    play(script, exchange_id, x)


@everywhere
@pytest.mark.parametrize("finished", FINISHED_LISTS[:3], ids="+".join)
def test_an_order_that_has_ended_with_a_part_filled_is_found(exchange_id, finished):
    x = ListingExchange(BTC, lists=("fetchOpenOrders", *finished))

    async def script(s):
        order = await s.lose("the answer", lambda s: s.limit_sell(101.0, 1.0))
        x.fill_unseen("100", 0.4, 101.0)
        x.orders["100"]["status"] = "canceled"
        await s.at(1)
        assert s.news() == [(order, "PARTIALLY_FILLED", 0.4, 101.0), (order, "CANCELED")]
        assert s.position() == -0.4
        assert s.closed == [order]

    play(script, exchange_id, x)


@everywhere
@pytest.mark.parametrize("when", [2, 5, 14, 29])
def test_an_order_that_shows_up_later_is_found_at_the_next_look(exchange_id, when):
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.lose("the order")
        await s.at(when)
        x.arrive()
        await s.quiet()
        assert s.news() == []
        await s.at(next(t for t in SEARCH if t > when))
        assert s.news() == [(order, "ACCEPTED")]

    play(script, exchange_id, x)


@everywhere
def test_an_order_is_found_on_the_stream_of_an_exchange_without_lists(exchange_id):
    x = ListingExchange(BTC, lists=())

    async def script(s):
        order = await s.lose("the answer")
        x.fill("100", 0.4, 99.0)
        await s.at(1)
        assert s.news() == [(order, "PARTIALLY_FILLED", 0.4, 99.0)]
        x.fill("100", 0.6, 99.0)
        await s.quiet()
        assert s.news() == [(order, "FILLED", 0.6, 99.0)]
        assert s.position() == 1.0 and s.closed == [order]

    play(script, exchange_id, x)


def test_an_update_that_names_the_order_ends_the_search_at_once():
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.lose("the answer")
        x.push("100")
        await s.quiet()
        assert s.news() == [(order, "ACCEPTED")]
        await s.at(60)
        assert x.listed == []

    play(script, "binance", x)


@everywhere
def test_an_update_that_came_before_the_error_counts(exchange_id):
    """The stream was faster than the answer, and the answer never came."""
    x = ListingExchange(BTC, lists=())
    x.hold = {"create"}
    x.loses = "the answer"

    async def script(s):
        order = await s.buy()
        x.fill("100", 1.0, 99.0)
        await s.quiet()
        assert s.news() == []
        x.release("create")
        await s.at(1)
        assert s.problems() == [TIMED_OUT]
        assert s.news() == [(order, "FILLED", 1.0, 99.0)]
        assert s.position() == 1.0 and s.closed == [order]

    play(script, exchange_id, x)


def test_an_update_with_our_name_that_came_before_the_error_is_enough():
    x = ListingExchange(BTC)
    x.hold = {"create"}
    x.loses = "the answer"

    async def script(s):
        order = await s.buy()
        x.fill("100", 1.0, 99.0)
        x.release("create")
        await s.quiet()
        assert s.problems() == [TIMED_OUT]
        assert s.news() == [(order, "FILLED", 1.0, 99.0)] and s.closed == [order]
        await s.at(60)
        assert x.listed == []

    play(script, "binance", x)


def test_an_update_that_names_a_filled_order_closes_it_once():
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.lose("the answer")
        x.fill("100", 1.0, 99.0)
        await s.quiet()
        assert s.news() == [(order, "FILLED", 1.0, 99.0)] and s.closed == [order]

    play(script, "binance", x)


@pytest.mark.parametrize("lists", [ALL_LISTS, ()], ids=["lists", "no lists"])
def test_an_update_without_an_id_is_not_the_order(lists):
    """There is nothing to cancel an order by that has only a name."""
    x = ListingExchange(BTC, lists=lists)
    x.stream_says = {"id": None}

    async def script(s):
        order = await s.lose("the answer")
        x.push("100")
        await s.at(2)
        x.stream_says = {}
        x.fill("100", 0.4, 99.0)
        await s.act(lambda s: s.cancel_order(order))
        assert x.sent("cancel") == [("100", BTC)]
        assert (order, "PARTIALLY_FILLED", 0.4, 99.0) in s.news()

    play(script, "binance", x)


def test_an_order_that_is_filled_between_two_lists_is_filled():
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.lose("the answer")
        x.hold = {"list"}
        await s.at(1)
        assert [name for name, *_ in x.listed] == ["fetchOpenOrders"]
        x.fill_unseen("100", 1.0, 99.0)
        x.hold.clear()
        x.release("list")
        await s.quiet()
        assert s.news() == [(order, "FILLED", 1.0, 99.0)] and s.closed == [order]

    play(script, "mexc", x)


def test_an_order_that_is_cancelled_between_two_lists_is_cancelled():
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.lose("the answer")
        x.hold = {"list"}
        await s.at(1)
        x.orders["100"]["status"] = "canceled"
        x.hold.clear()
        x.release("list")
        await s.quiet()
        assert s.news() == [(order, "CANCELED")] and s.closed == [order]

    play(script, "mexc", x)


@everywhere
def test_a_fill_from_before_the_stream_was_open_is_asked_for(exchange_id):
    """The check of the stream ran while the list was on its way, and did not
    know the order."""
    x = ListingExchange(BTC, opens_after=4)
    x.hold = {"list"}

    async def script(s):
        order = await s.lose("the answer")
        await s.at(2)
        x.fill("100", 1.0, 99.0)
        await s.at(6)
        assert s.news() == []
        x.hold.clear()
        x.release("list")
        await s.quiet()
        assert s.news()[-1] == (order, "FILLED", 1.0, 99.0) and s.closed == [order]
        assert s.position() == 1.0

    play(script, exchange_id, x)


class OwnPlacement(CcxtBroker):
    """A subclass that places the order itself, and gives it no name."""

    async def _place_limit(self, sym, side, sig):
        res = await self.exchange.create_limit_buy_order(sym, sig.quantity, sig.price)
        self._track_order(sym, sig, res)


class KrakenFutures(ListingExchange):
    """It has every order among the cancelled ones, with nothing filled."""

    def __init__(self):
        super().__init__(BTC, lists=("fetchOpenOrders", "fetchClosedOrders", "fetchCanceledOrders"))

    async def fetch_canceled_orders(self, *args):
        await super().fetch_canceled_orders(*args)
        return [{**o, "status": "canceled", "filled": 0.0} for o in self.orders.values()]


@pytest.mark.parametrize("broker_class", [CcxtBroker, OwnPlacement], ids=["named", "not named"])
@pytest.mark.parametrize("filled, news", [
    (0.0, ("ACCEPTED",)), (0.4, ("PARTIALLY_FILLED", 0.4, 99.0)), (1.0, ("FILLED", 1.0, 99.0))],
    ids=["open", "partly filled", "filled"])
def test_kraken_futures_lists_every_order_as_cancelled(broker_class, filled, news):
    x = KrakenFutures()

    async def script(s):
        order = await s.lose("the answer")
        if filled:
            x.fill_unseen("100", filled, 99.0)
        await s.at(1)
        assert s.news() == [(order, *news)]

    play(script, "krakenfutures", x, broker_class=broker_class)


@everywhere
def test_the_stream_and_a_list_that_tell_of_the_same_order_make_one_event(exchange_id):
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.lose("the answer")
        x.hold = {"list"}
        await s.at(1)
        x.fill("100", 1.0, 99.0)  # the list on its way still says that it is open
        await s.quiet()
        x.hold.clear()
        x.release("list")
        await s.quiet()
        assert [n for n in s.news() if n != (order, "ACCEPTED")] == [(order, "FILLED", 1.0, 99.0)]
        assert s.position() == 1.0 and s.closed == [order]

    play(script, exchange_id, x)


@everywhere
def test_a_found_order_can_be_modified_and_cancelled(exchange_id):
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.lose("the answer")
        await s.at(1)
        assert s.news() == [(order, "ACCEPTED")]
        await s.act(lambda s: s.modify_order(order, 98.0, 2.0))
        assert x.sent("edit") == [("100", BTC, "limit", "buy", 2.0, 98.0)]
        await s.act(lambda s: s.cancel_order(order))
        assert x.sent("cancel") == [("100", BTC)]
        assert s.news() == [(order, "CANCELED")] and s.closed == [order]

    play(script, exchange_id, x)


@pytest.mark.parametrize("error", [
    RequestTimeout("late"), NetworkError("reset"), BadResponse("not json"), TimeoutError("late"),
    ConnectionResetError("reset"), RuntimeError("?")], ids=lambda e: type(e).__name__)
def test_whatever_does_not_say_that_the_order_was_refused_starts_the_search(error):
    x = ListingExchange(BTC)
    x.error = error
    x.loses = "the answer"

    async def script(s):
        order = await s.buy()
        assert s.problems() == [(BTC, f"{type(error).__name__}: {error}")]
        assert s.news() == []
        await s.at(1)
        assert s.news() == [(order, "ACCEPTED")]

    play(script, "binance", x)


# ── the answer names no order ────────────────────────────────────────

NO_ID = [{}, {"id": None}, {"id": ""}, None]


@everywhere
@pytest.mark.parametrize("answer", NO_ID, ids=str)
def test_an_order_whose_answer_has_no_id_is_found(exchange_id, answer):
    x = ListingExchange(BTC)
    x.answer_without_id = answer

    async def script(s):
        order = await s.lose("the id")
        await s.at(1)
        assert s.news() == [(order, "ACCEPTED")]
        x.fill("100", 1.0, 99.0)
        await s.quiet()
        assert s.news() == [(order, "FILLED", 1.0, 99.0)] and s.position() == 1.0
        s.problems()

    play(script, exchange_id, x)


def test_an_answer_without_an_id_is_told_of_at_once():
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.lose("the id")
        [(where, text)] = s.problems()
        assert where == BTC and "order id" in text
        await s.at(1)
        assert s.news() == [(order, "ACCEPTED")]

    play(script, "binance", x)


@pytest.mark.parametrize("answer", NO_ID, ids=str)
def test_an_order_whose_answer_has_no_id_and_that_no_list_has_is_rejected(answer):
    x = ListingExchange(BTC)
    x.answer_without_id = answer

    async def script(s):
        order = await s.lose("the id")
        del x.orders["100"]
        await s.at(30)
        assert s.news() == [(order, "REJECTED")] and s.closed == [order]
        [reason] = s.strategy.reasons
        assert "without an order id" in reason and "no such order" in reason
        s.problems()

    play(script, "binance", x)


# ── the exchange has no such order ───────────────────────────────────


@everywhere
@pytest.mark.parametrize("finished", FINISHED_LISTS, ids="+".join)
def test_an_order_that_no_list_has_is_rejected_when_the_time_is_up(exchange_id, finished):
    x = ListingExchange(BTC, ETH, lists=("fetchOpenOrders", *finished))

    async def script(s):
        order = await s.lose("the order")
        await s.at(29.9)
        assert s.news() == [] and s.closed == []
        await s.at(30)
        assert s.news() == [(order, "REJECTED")]
        [reason] = s.strategy.reasons
        assert "POST timed out" in reason and "no such order" in reason
        await s.at(90)
        assert s.closed == [order]
        lists = ["fetchOpenOrders", *finished]
        assert x.listed == [(name, BTC, {}) for name in lists] * 5
        assert x.listed_at == [t for t in SEARCH for _ in lists]

    play(script, exchange_id, x)


@pytest.mark.parametrize("has, asked", [
    (("fetchOrders", "fetchClosedOrders", "fetchCanceledOrders", "fetchCanceledAndClosedOrders"),
     ("fetchCanceledAndClosedOrders",)),
    (("fetchOrders", "fetchClosedOrders", "fetchCanceledOrders"),
     ("fetchClosedOrders", "fetchCanceledOrders")),
    (("fetchOrders", "fetchClosedOrders"), ("fetchOrders",)),
    (("fetchOrders", "fetchCanceledOrders"), ("fetchOrders",))], ids=lambda v: "+".join(v))
def test_the_finished_orders_are_asked_for_in_the_best_way_there_is(has, asked):
    x = ListingExchange(BTC, lists=("fetchOpenOrders", *has))

    async def script(s):
        order = await s.lose("the order")
        await s.at(1)
        assert [name for name, *_ in x.listed] == ["fetchOpenOrders", *asked]
        await s.end("stop")
        assert s.problems() == [not_looked_for(order)]

    play(script, "mexc", x)


@everywhere
@pytest.mark.parametrize("name", ALL_LISTS)
def test_only_the_last_look_has_to_work(exchange_id, name):
    x = ListingExchange(BTC)
    x.fail_lists = {name: NetworkError("no lists today")}

    async def script(s):
        order = await s.lose("the order")
        await s.at(20)
        assert s.problems() == [NO_LISTS]
        x.fail_lists.clear()
        await s.at(30)
        assert s.news() == [(order, "REJECTED")] and s.closed == [order]

    play(script, exchange_id, x)


def test_an_order_that_has_gone_from_the_lists_is_still_suspected():
    """Lists that drop an order do not show everything, so the lost one may be
    among those they dropped."""
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.lose("the order")
        alike = [x.book(BTC), x.book(BTC)]
        await s.at(20)
        for oid in alike:
            x.orders[oid]["status"] = "in no list"
        await s.at(30)
        s.hears_that_it_is_unknown(order, alike=alike)

    play(script, "mexc", x)


@pytest.mark.parametrize("exchange_id", ["binance", "mexc", "an exchange of my own"])
@pytest.mark.parametrize("what, status", [("the answer", "ACCEPTED"), ("the order", "REJECTED")])
def test_an_exchange_that_does_not_say_what_it_has_is_asked(exchange_id, what, status):
    x = ListingExchange(BTC)
    del x.has

    async def script(s):
        order = await s.lose(what)
        await s.at(30)
        assert s.news() == [(order, status)]

    play(script, exchange_id, x)


@everywhere
@pytest.mark.parametrize("error", [ExchangeError("bad price"), InsufficientFunds("no money")],
                         ids=lambda e: type(e).__name__)
def test_a_refusal_is_final_at_once(exchange_id, error):
    x = ListingExchange(BTC)
    x.error = error
    x.loses = "the order"

    async def script(s):
        order = await s.buy()
        assert s.problems() == [(BTC, f"{type(error).__name__}: {error}")]
        assert s.news() == [(order, "REJECTED")] and s.closed == [order]
        assert s.strategy.reasons == [str(error)]
        await s.at(60)
        assert x.listed == []

    play(script, exchange_id, x)


# ── nobody can tell ──────────────────────────────────────────────────


@everywhere
@pytest.mark.parametrize("lists, emulated", [
    ((), ()),
    (("fetchOpenOrders",), ()),
    (("fetchOpenOrders", "fetchCanceledOrders"), ()),
    (("fetchCanceledAndClosedOrders",), ()),
    (("fetchCanceledAndClosedOrders",), ("fetchOpenOrders",)),
    (("fetchOpenOrders",), ("fetchCanceledAndClosedOrders",)),
    (("fetchOpenOrders",), ("fetchClosedOrders", "fetchCanceledOrders")),
    (("fetchOpenOrders",), ("fetchOrders",))], ids=str)
def test_an_exchange_that_cannot_show_all_its_orders_settles_nothing(exchange_id, lists, emulated):
    x = ListingExchange(BTC, lists=lists, emulated=emulated)

    async def script(s):
        order = await s.lose("the order")
        await s.at(29.9)
        assert s.problems() == []
        await s.at(30)
        s.hears_that_it_is_unknown(order)

    play(script, exchange_id, x)


@everywhere
@pytest.mark.parametrize("name", ALL_LISTS)
@pytest.mark.parametrize("since", [0, 16], ids=["always", "at the last look"])
def test_a_list_that_fails_to_the_end_settles_nothing(exchange_id, name, since):
    """The failure itself is told once, however often it happens."""
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.lose("the order")
        await s.at(since)
        x.fail_lists = {name: NetworkError("no lists today")}
        await s.at(30)
        s.hears_that_it_is_unknown(order, besides=[NO_LISTS])
        assert sorted(set(x.listed_at)) == SEARCH, "it goes on at the same pace"

    play(script, exchange_id, x)


@everywhere
def test_a_list_that_fails_at_first_does_not_hide_the_order(exchange_id):
    x = ListingExchange(BTC)
    x.fail_lists = {"fetchOpenOrders": NetworkError("no lists today")}

    async def script(s):
        order = await s.lose("the answer")
        await s.at(1)
        assert s.problems() == [NO_LISTS]
        x.fail_lists.clear()
        await s.at(3)
        assert s.news() == [(order, "ACCEPTED")]

    play(script, exchange_id, x)


@pytest.mark.parametrize("status", ["open", "closed"])
@pytest.mark.parametrize("ages, is_whole", [
    ([-5.0] * 19, True),
    ([-5.0] * 20, False),
    ([-5.0] * 19 + [9.0], False),  # the clocks may differ by as much
    ([-5.0] * 19 + [11.0], True),
    ([-5.0] * 40 + [11.0], True)],
    ids=["19 newer", "20 newer", "one a little older", "one older", "one older of 41"])
def test_a_page_full_of_newer_orders_may_have_left_out_the_order(status, ages, is_whole):
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.lose("the order")
        for age in ages:
            x.book(BTC, side="sell", status=status, age=age)
        await s.at(30)
        if is_whole:
            assert s.news() == [(order, "REJECTED")]
        else:
            s.hears_that_it_is_unknown(order)

    play(script, "binance", x)


def test_it_is_the_last_look_that_has_to_show_all_the_orders():
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.lose("the order")
        await s.at(20)
        for _ in range(20):
            x.book(BTC, side="sell")
        await s.at(30)
        s.hears_that_it_is_unknown(order)

    play(script, "binance", x)


@pytest.mark.parametrize("unsaid", ["amount", "price", "side", "timestamp"])
def test_an_order_that_is_not_described_in_full_may_be_ours(unsaid):
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.lose("the order")
        x.book(BTC, **{unsaid: None})
        await s.at(30)
        s.hears_that_it_is_unknown(order, alike=["100"])

    play(script, "mexc", x)


def test_an_update_of_an_order_that_may_be_ours_waits_to_the_end():
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.lose("the order")
        x.push(x.book(BTC, price=None))
        await s.at(29.9)
        assert s.news() == []
        await s.at(30)
        assert s.news() == [(0, "ACCEPTED")]
        s.hears_that_it_is_unknown(order, alike=["100"])

    play(script, "mexc", x)


def test_orders_that_look_the_same_are_not_guessed_between():
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.lose("the answer")
        x.book(BTC)
        x.book(BTC, side="sell")
        await s.at(30)
        s.hears_that_it_is_unknown(order, alike=["100", "101"])

    play(script, "mexc", x)


def test_an_order_with_our_name_is_ours_among_any_number_that_look_the_same():
    x = ListingExchange(BTC)

    async def script(s):
        x.book(BTC)
        order = await s.lose("the answer")
        x.book(BTC, clientOrderId="web_1")
        await s.at(1)
        assert s.news() == [(order, "ACCEPTED")]
        await s.act(lambda s: s.cancel_order(order))
        assert x.sent("cancel") == [("101", BTC)]
        assert s.news() == [(order, "CANCELED")]

    play(script, "binance", x)


def test_two_lost_orders_that_are_equal_are_not_told_apart():
    x = ListingExchange(BTC)

    async def script(s):
        orders = [await s.lose("the answer"), await s.lose("the answer")]
        await s.at(30)
        problems = s.problems()
        assert len(problems) == 2 and s.news() == [] and s.closed == []
        for order, (_, text) in zip(orders, problems):
            assert "not known" in text and f"order {order} " in text
            assert "100" in text and "101" in text

    play(script, "mexc", x)


def test_an_order_that_may_be_another_lost_one_is_nobodys():
    """The list has no price for it, so it may be the limit order too."""
    x = ListingExchange(BTC)

    async def script(s):
        lost = [await s.lose("the order", lambda s: s.market_buy(1.0)), await s.lose("the order")]
        x.book(BTC, price=None)
        await s.at(30)
        assert s.news() == []
        problems = s.problems()
        assert len(problems) == 2
        for order, (_, text) in zip(lost, problems):
            assert "not known" in text and f"order {order} " in text and "100" in text

    play(script, "mexc", x)


def test_two_lost_orders_with_names_are_each_found():
    x = ListingExchange(BTC)

    async def script(s):
        first = await s.lose("the answer")
        second = await s.lose("the answer")
        await s.at(1)
        assert sorted(s.news()) == [(first, "ACCEPTED"), (second, "ACCEPTED")]
        x.fill("101", 1.0, 99.0)
        await s.quiet()
        assert s.news() == [(second, "FILLED", 1.0, 99.0)]

    play(script, "binance", x)


def test_a_lost_order_is_found_by_its_name_while_another_is_looked_for():
    x = ListingExchange(BTC)

    async def script(s):
        first = await s.lose("the order")
        await s.at(0.5)
        second = await s.lose("the answer")
        x.push("100")
        await s.quiet()
        assert s.news() == [(second, "ACCEPTED")]
        await s.at(30)
        assert s.news() == [(first, "REJECTED")]

    play(script, "binance", x)


# ── stops, take-profits and trailing orders ──────────────────────────

CONDITIONAL = {
    "stop_market": lambda s: s.stop_market("sell", 95.0, 1.0),
    "stop_limit": lambda s: s.stop_limit("sell", 95.0, 94.0, 1.0),
    "take_profit_market": lambda s: s.take_profit_market("sell", 105.0, 1.0),
    "take_profit_limit": lambda s: s.take_profit_limit("sell", 105.0, 104.0, 1.0),
    "trailing_stop": lambda s: s.trailing_stop("sell", 2.0, 1.0),
    "trailing_stop_percent": lambda s: s.trailing_stop_percent("sell", 100, 1.0),
}
STOP, TRAILING = CONDITIONAL["stop_market"], CONDITIONAL["trailing_stop"]
each_conditional = pytest.mark.parametrize("emit", CONDITIONAL.values(), ids=CONDITIONAL)
BY_LEVEL = {name: emit for name, emit in CONDITIONAL.items() if "trailing" not in name}


@pytest.mark.parametrize("exchange_id", ["binance", "mexc", "okx", "gate"])
@pytest.mark.parametrize("trigger, trailing", [(False, False), (True, True), (True, False)],
                         ids=["in the same list", "in a list apart", "trailing among the stops"])
@each_conditional
def test_a_conditional_order_is_found_in_the_list_that_has_it(exchange_id, trigger, trailing, emit):
    """But a trailing one without a name: ccxt does not say how far it trails."""
    x = ListingExchange(BTC)
    x.apart = {"trigger": trigger, "trailing": trailing}

    async def script(s):
        order = await s.lose("the answer", emit)
        if exchange_id != "binance" and "100" in x.trailing:
            await s.at(30)
            s.hears_that_it_is_unknown(order, alike=["100"])
            return
        await s.at(1)
        assert s.news() == [(order, "ACCEPTED")]
        x.fill("100", 1.0, 95.0)
        await s.quiet()
        assert s.news() == [(order, "FILLED", 1.0, 95.0)] and s.position() == -1.0

    play(script, exchange_id, x)


@everywhere
@pytest.mark.parametrize("emit, apart, kinds", [
    (STOP, {"trigger": False, "trailing": False}, [{}]),
    (STOP, {"trigger": True, "trailing": False}, [{}, {"trigger": True}]),
    (STOP, {"trigger": True, "trailing": True}, [{}, {"trigger": True}]),
    (TRAILING, {"trigger": True, "trailing": True}, [{}, {"trailing": True}]),
], ids=["stop, one list", "stop, two", "stop, three", "trailing, three"])
def test_a_conditional_order_that_no_list_has_is_rejected(exchange_id, emit, apart, kinds):
    x = ListingExchange(BTC)
    x.apart = apart

    async def script(s):
        order = await s.lose("the order", emit)
        await s.at(30)
        assert s.news() == [(order, "REJECTED")] and s.closed == [order]
        assert x.listed == [(name, BTC, kind) for name in ALL_LISTS for kind in kinds] * 5

    play(script, exchange_id, x)


@pytest.mark.parametrize("exchange_id, is_whole", [
    ("binance", True), ("binanceusdm", True), ("mexc", False), ("bybit", False)])
def test_only_binance_is_known_to_have_the_trailing_orders_among_the_stops(exchange_id, is_whole):
    """ccxt says "no" of a list of trailing orders apart, which may also mean
    that the exchange does not list them."""
    x = ListingExchange(BTC)
    x.apart = {"trigger": True, "trailing": False}

    async def script(s):
        order = await s.lose("the order", TRAILING)
        await s.at(30)
        assert x.listed == [
            (name, BTC, kind) for name in ALL_LISTS for kind in ({}, {"trigger": True})] * 5
        if is_whole:
            assert s.news() == [(order, "REJECTED")] and s.closed == [order]
        else:
            s.hears_that_it_is_unknown(order)

    play(script, exchange_id, x)


@pytest.mark.parametrize("exchange_id", ["okx", "okxus", "myokx"])
def test_okx_is_told_the_type_of_the_stops_to_list(exchange_id):
    """ccxt does not ask for its finished ones without it."""
    x = ListingExchange(BTC)
    x.apart = {"trigger": True, "trailing": True}

    async def script(s):
        order = await s.lose("the order", STOP)
        await s.at(30)
        assert s.news() == [(order, "REJECTED")]
        assert x.listed == [(name, BTC, kind) for name in ALL_LISTS
                            for kind in ({}, {"trigger": True, "ordType": "conditional"})] * 5

    play(script, exchange_id, x)


def sending(**own):
    """A broker whose user sends the trigger of every order as `own`."""
    class Broker(CcxtBroker):
        def order_params(self, ccxt_sym, sig):
            params = super().order_params(ccxt_sym, sig)
            params.pop("stopPrice", None)
            return {**params, **own}

    return Broker


STOP_LOSS, TAKE_PROFIT = {"stopLossPrice": 95.0}, {"takeProfitPrice": 120.0}


@pytest.mark.parametrize("exchange_id", ["okx", "okxus", "myokx"])
@pytest.mark.parametrize("emit", [None, STOP], ids=["limit", "stop"])
@pytest.mark.parametrize("own, kind", [
    (STOP_LOSS, "conditional"), (TAKE_PROFIT, "conditional"),
    ({**STOP_LOSS, **TAKE_PROFIT}, "oco"),
    ({"triggerPrice": 95.0}, "trigger"),
    ({"triggerPrice": 95.0, **STOP_LOSS}, "trigger"),
    ({"stopPrice": 95.0, **TAKE_PROFIT}, "trigger"),
    ({"triggerPrice": None, **STOP_LOSS, "takeProfitPrice": None}, "conditional"),
], ids=str)
def test_an_order_with_a_trigger_of_the_users_is_found_on_okx(exchange_id, emit, own, kind):
    """ccxt chooses the type of the order by its params, and each type is in a
    list of its own. None of them has the order by its client order id."""
    class Okx(ListingExchange):
        def _is_shown(self, name, symbol, params, order):
            return ((params or {}).get("ordType") == kind and order["status"] == "open"
                    and name == "fetchOpenOrders")

    x = Okx(BTC)
    x.apart = {"trigger": True, "trailing": True}

    async def script(s):
        order = await s.lose("the answer", emit)
        [(_, _, params)] = x.params
        assert {key: value for key, value in params.items()
                if key != "tdMode" and value is not None} == {
                    key: value for key, value in own.items() if value is not None}
        await s.at(1)
        assert s.news() == [(order, "ACCEPTED")]

    play(script, exchange_id, x, broker_class=sending(**own))


# Exchanges that give a conditional order no name, and whether they list them apart.
nameless_stops = pytest.mark.parametrize("exchange_id, apart", [
    ("okx", True), ("gate", True), ("mexc", False)], ids=["okx", "gate", "mexc"])


@nameless_stops
@pytest.mark.parametrize("gap", [0, 0.5])
@pytest.mark.parametrize("lost_first", [True, False], ids=["lost first", "lost second"])
@pytest.mark.parametrize("lost, placed", [
    ("stop_market", "take_profit_market"), ("take_profit_market", "stop_market"),
    ("stop_market", "a lower stop"), ("a lower stop", "stop_market")])
def test_a_stop_that_got_lost_does_not_take_the_order_of_another_trigger(
        exchange_id, apart, gap, lost_first, lost, placed):
    emits = {**CONDITIONAL, "a lower stop": lambda s: s.stop_market("sell", 90.0, 1.0)}
    x = ListingExchange(BTC)
    x.apart = {"trigger": apart, "trailing": False}
    requests = [("the order", emits[lost]), ("the answer", emits[placed])]

    async def script(s):
        ids = {}
        for what, emit in requests if lost_first else requests[::-1]:
            ids[what] = await s.lose(what, emit)
            await s.later(gap)
        await s.at(2)
        assert s.news() == [(ids["the answer"], "ACCEPTED")]
        await s.at(31)
        assert s.news() == [(ids["the order"], "REJECTED")]
        await s.act(lambda s: s.cancel_order(ids["the answer"]))
        assert s.news() == [(ids["the answer"], "CANCELED")]

    play(script, exchange_id, x)


@nameless_stops
@each_conditional
def test_a_stop_that_got_lost_does_not_take_an_ordinary_order(exchange_id, apart, emit):
    x = ListingExchange(BTC)
    x.apart = {"trigger": apart, "trailing": False}

    async def script(s):
        order = await s.lose("the order", emit)
        [(_, (*_, limit))] = x.lost
        x.book(BTC, side="sell", price=limit or 120.0)
        await s.act(lambda s: s.cancel_order(order))
        await s.at(30)
        s.hears_that_it_is_unknown(order, alike=["100"], besides=[cancel_not_sent(order)])
        assert x.sent("cancel") == []

    play(script, exchange_id, x)


@pytest.mark.parametrize("emit, other", [
    (lambda s: s.market_buy(1.0), {}),
    (lambda s: s.market_buy(1.0), {"type_": None}),
    (lambda s: s.market_buy(1.0), {"type_": "market", "triggerPrice": 95.0}),
    (lambda s: s.limit_buy(99.0, 1.0), {"type_": "market"}),
    (lambda s: s.limit_buy(99.0, 1.0), {"triggerPrice": 95.0}),
    (lambda s: s.limit_buy(99.0, 1.0), {"stopLossPrice": 95.0}),
    (lambda s: s.stop_market("buy", 105.0, 1.0), {"triggerPrice": 105.0}),
    (lambda s: s.stop_market("buy", 105.0, 1.0), {"type_": "market"}),
    (lambda s: s.stop_market("buy", 105.0, 1.0), {"type_": "stop_limit", "triggerPrice": 105.0}),
], ids=["market, limit", "market, no word", "market, stop", "limit, market", "limit, stop",
        "limit, stop loss", "stop, limit", "stop, market", "stop, stop limit"])
def test_a_lost_order_does_not_take_one_of_another_kind(emit, other):
    """An exchange may name a kind its own way, so it is not ruled out either."""
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.lose("the order", emit)
        x.book(BTC, **other)
        await s.at(30)
        s.hears_that_it_is_unknown(order, alike=["100"])

    play(script, "mexc", x)


@pytest.mark.parametrize("emit, says", [
    (lambda s: s.limit_buy(99.0, 1.0), {"type": None}),
    (lambda s: s.limit_buy(99.0, 1.0), {"type": "LIMIT_MAKER"}),
    (lambda s: s.limit_buy(99.0, 1.0), {"triggerPrice": 0.0, "stopPrice": "0"}),
    (lambda s: s.market_buy(1.0), {"type": "MARKET", "triggerPrice": 0.0}),
    (STOP, {"type": None}),
    (STOP, {"type": "trigger", "price": -1.0}),
    (STOP, {"triggerPrice": None, "stopPrice": None, "stopLossPrice": 95.0}),
    (CONDITIONAL["stop_limit"], {"type": "limit"}),
], ids=["limit, no word", "limit, post-only", "limit, no trigger", "market", "stop, no word",
        "stop, okx", "stop, as a stop loss", "stop limit"])
def test_an_order_is_known_whatever_the_exchange_calls_it(emit, says):
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.lose("the answer", emit)
        x.orders["100"].update(says)
        await s.at(1)
        assert s.news() == [(order, "ACCEPTED")]

    play(script, "mexc", x)


def test_a_trigger_is_known_as_ccxt_rounds_it():
    x = ListingExchange(BTC)
    x.steps[BTC] = (0.01, 0.5)

    async def script(s):
        order = await s.lose("the answer", lambda s: s.stop_market("sell", 95.04, 1.0))
        x.orders["100"].update(triggerPrice=95.0, stopPrice=95.0)
        await s.at(1)
        assert s.news() == [(order, "ACCEPTED")]

    play(script, "mexc", x)


@pytest.mark.parametrize("shown, news", [(95.0, "ACCEPTED"), (96.0, "REJECTED")])
def test_a_trigger_that_is_sent_under_a_name_of_the_exchange_is_compared(shown, news):
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.lose("the answer", STOP)
        x.orders["100"].update(triggerPrice=shown)
        await s.at(30)
        assert s.news() == [(order, news)]

    play(script, "mexc", x, broker_class=sending(triggerPx=95.0))


def test_an_order_that_shows_one_of_its_two_triggers_may_be_ours():
    x = ListingExchange(BTC)
    x.apart = {"trigger": True, "trailing": True}

    async def script(s):
        order = await s.lose("the answer", STOP)
        x.orders["100"].update(stopLossPrice=None, triggerPrice=None, stopPrice=None)
        await s.at(30)
        s.hears_that_it_is_unknown(order, alike=["100"])

    play(script, "okx", x, broker_class=sending(**STOP_LOSS, **TAKE_PROFIT))


def test_an_order_with_no_value_for_the_trigger_is_not_a_stop():
    x = ListingExchange(BTC)
    x.apart = {"trigger": True, "trailing": True}

    async def script(s):
        order = await s.lose("the order")
        await s.at(30)
        assert s.news() == [(order, "REJECTED")]
        assert x.listed == [(name, BTC, {}) for name in ALL_LISTS] * 5

    play(script, "okx", x, broker_class=sending(triggerPrice=None, stopLossPrice=None))


@pytest.mark.parametrize("trigger", [True, False], ids=["stops apart", "one list"])
@pytest.mark.parametrize("own", [STOP_LOSS, TAKE_PROFIT], ids=str)
@pytest.mark.parametrize("exchange_id", ["bitget", "bybit", "mexc"])
def test_a_stop_loss_may_be_in_a_list_that_is_not_known(exchange_id, own, trigger):
    x = ListingExchange(BTC)
    x.apart = {"trigger": trigger, "trailing": False}

    async def script(s):
        order = await s.lose("the order", STOP)
        await s.at(30)
        s.hears_that_it_is_unknown(order)

    play(script, exchange_id, x, broker_class=sending(**own))


@pytest.mark.parametrize("exchange_id", [
    "aster", "binance", "binancecoinm", "binanceus", "binanceusdm", "bitvavo", "bydfi", "coinbase",
    "cryptocom", "deribit", "derive", "extended", "gate", "gateeu", "hyperliquid", "kraken",
    "krakenfutures", "kucoin", "lighter", "myokx", "nado", "okcoin", "okx", "okxus"])
def test_a_stop_loss_is_known_to_be_among_the_stops(exchange_id):
    x = ListingExchange(BTC)
    x.apart = {"trigger": True, "trailing": False}

    async def script(s):
        order = await s.lose("the order", STOP)
        await s.at(30)
        assert s.news() == [(order, "REJECTED")] and s.closed == [order]

    broker_class = sending(**STOP_LOSS)
    if exchange_id == "lighter":  # ccxt wants a price there
        broker_class._place_stop_market = _in_a_method_of_the_user
    play(script, exchange_id, x, broker_class=broker_class)


@pytest.mark.parametrize("apart", [True, False])
@pytest.mark.parametrize("exchange_id", ["kucoin", "kucoinfutures"])
def test_a_stop_of_a_unified_account_of_kucoin_may_be_in_no_list(exchange_id, apart):
    x = ListingExchange(BTC)
    x.apart = {"trigger": apart, "trailing": False}

    async def unified():
        return True
    x.is_uta_enabled = unified

    async def script(s):
        order = await s.lose("the order", STOP)
        await s.at(30)
        s.hears_that_it_is_unknown(order)
        assert {str(params) for _, _, params in x.listed} == {"{}"}

    play(script, exchange_id, x)


@pytest.mark.parametrize("lost", ["the answer", "the order"])
@pytest.mark.parametrize("emit", BY_LEVEL.values(), ids=BY_LEVEL)
def test_a_stop_of_the_contracts_of_htx_is_among_the_stop_losses(emit, lost):
    class Htx(ListingExchange):
        def _is_shown(self, name, symbol, params, order):
            return (bool((params or {}).get("stopLossTakeProfit"))
                    and order["status"] == "open" and name == "fetchOpenOrders")

    x = Htx(BTC_SWAP)
    x.apart = {"trigger": True, "trailing": True}

    async def script(s):
        order = await s.lose(lost, emit)
        await s.at(1 if lost == "the answer" else 30)
        assert s.news() == [(order, "ACCEPTED" if lost == "the answer" else "REJECTED")]

    play(script, "htx", x, broker_class=CcxtBroker)


def test_what_ccxt_writes_into_the_params_is_not_what_was_asked():
    class Weex(ListingExchange):
        async def create_order(self, symbol, type_, side, amount, price=None, params=None):
            if params.get("stopLossPrice") is not None:
                params["triggerPrice"] = str(params["stopLossPrice"])
            return await super().create_order(symbol, type_, side, amount, price, params)

    x = Weex(BTC_SWAP)
    x.apart = {"trigger": True, "trailing": False}

    async def script(s):
        order = await s.lose("the order", STOP)
        await s.at(30)
        s.hears_that_it_is_unknown(order)

    play(script, "weex", x, broker_class=with_params({"reduceOnly": True}))


@everywhere
@each_conditional
def test_a_conditional_order_may_be_in_a_list_that_ccxt_says_nothing_of(exchange_id, emit):
    x = ListingExchange(BTC)
    x.apart = {"trigger": None, "trailing": None}

    async def script(s):
        order = await s.lose("the order", emit)
        await s.at(30)
        s.hears_that_it_is_unknown(order)

    play(script, exchange_id, x)


@pytest.mark.parametrize("emit", [STOP, TRAILING], ids=["stop", "trailing"])
def test_a_ccxt_that_cannot_be_asked_says_nothing_of_other_lists(emit):
    """The older versions have no feature_value."""
    x = ListingExchange(BTC)
    x.feature_value = None

    async def script(s):
        order = await s.lose("the order", emit)
        await s.at(30)
        s.hears_that_it_is_unknown(order)

    play(script, "binance", x)


@everywhere
@pytest.mark.parametrize("emit", [lambda s: s.limit_buy(99.0, 1.0), lambda s: s.market_buy(1.0)],
                         ids=["limit", "market"])
def test_an_ordinary_order_is_looked_for_in_the_ordinary_lists(exchange_id, emit):
    x = ListingExchange(BTC)
    x.apart = {"trigger": None, "trailing": None}

    async def script(s):
        order = await s.lose("the order", emit)
        await s.at(30)
        assert s.news() == [(order, "REJECTED")]
        assert all(params == {} for _, _, params in x.listed)

    play(script, exchange_id, x)


# ── cancels and modifies while the search is on ──────────────────────

CANCELS = {
    "cancel_order": lambda s, order: s.cancel_order(order),
    "cancel_all_orders": lambda s, order: s.cancel_all_orders(symbol=BTC),
    "both, twice": lambda s, order: [s.cancel_order(order), s.cancel_all_orders(symbol=BTC),
                                     s.cancel_order(order), s.cancel_all_orders(symbol=BTC)],
}
each_cancel = pytest.mark.parametrize("cancel", CANCELS.values(), ids=CANCELS)


@everywhere
@each_cancel
def test_a_cancel_goes_out_once_when_the_order_is_found(exchange_id, cancel):
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.lose("the answer")
        await s.at(0.5)
        await s.act(lambda s: cancel(s, order))
        # cancel_all_orders() asks for the open orders, and there its name shows
        # whose it is.
        at_once = exchange_id == "binance" and cancel is not CANCELS["cancel_order"]
        assert x.sent("cancel") == ([("100", BTC)] if at_once else [])
        await s.at(1)
        assert x.sent("cancel") == [("100", BTC)]
        assert s.news() == [(order, "ACCEPTED"), (order, "CANCELED")]
        await s.at(60)
        assert x.sent("cancel") == [("100", BTC)] and s.closed == [order]

    play(script, exchange_id, x)


@everywhere
@each_cancel
def test_a_cancel_from_before_the_error_is_not_forgotten(exchange_id, cancel):
    x = ListingExchange(BTC)
    x.hold = {"create"}
    x.loses = "the answer"

    async def script(s):
        order = await s.buy()
        await s.act(lambda s: cancel(s, order))
        x.release("create")
        await s.at(1)
        assert s.problems() == [TIMED_OUT]
        assert x.sent("cancel") == [("100", BTC)]
        assert s.news() == [(order, "ACCEPTED"), (order, "CANCELED")]

    play(script, exchange_id, x)


def test_a_cancel_goes_out_when_the_stream_names_the_order():
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.lose("the answer")
        await s.act(lambda s: s.cancel_order(order))
        x.push("100")
        await s.quiet()
        assert x.sent("cancel") == [("100", BTC)]
        assert s.news() == [(order, "ACCEPTED"), (order, "CANCELED")]

    play(script, "binance", x)


@everywhere
def test_cancel_all_is_remembered_for_the_orders_of_its_symbol_only(exchange_id):
    x = ListingExchange(BTC, ETH)

    async def script(s):
        first = await s.lose("the answer")
        second = await s.lose("the answer", lambda s: s.limit_sell(101.0, 1.0, symbol=BTC))
        x.loses = "the answer"
        other = await s.buy(symbol=ETH)
        assert s.problems() == [(ETH, TIMED_OUT[1])]
        await s.act(lambda s: s.cancel_all_orders(symbol=BTC))
        await s.at(1)
        assert sorted(x.sent("cancel")) == [("100", BTC), ("101", BTC)]
        assert sorted(s.news()) == sorted([
            (first, "ACCEPTED"), (first, "CANCELED"), (second, "ACCEPTED"), (second, "CANCELED"),
            (other, "ACCEPTED")])

    play(script, exchange_id, x)


@everywhere
@each_cancel
def test_a_cancel_of_an_order_that_turns_out_to_be_over_needs_nothing(exchange_id, cancel):
    x = ListingExchange(BTC, fill_market_at=100.5)

    async def script(s):
        order = await s.lose("the answer", lambda s: s.market_buy(1.0))
        await s.act(lambda s: cancel(s, order))
        await s.at(1)
        assert s.news() == [(order, "FILLED", 1.0, 100.5)]
        assert x.sent("cancel") == []

    play(script, exchange_id, x)


@everywhere
@each_cancel
def test_a_cancel_of_an_order_that_the_exchange_does_not_have_needs_nothing(exchange_id, cancel):
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.lose("the order")
        await s.act(lambda s: cancel(s, order))
        await s.at(30)
        assert s.news() == [(order, "REJECTED")] and s.closed == [order]
        assert x.sent("cancel") == []

    play(script, exchange_id, x)


@everywhere
@each_cancel
def test_a_cancel_that_could_not_be_sent_is_told_of(exchange_id, cancel):
    x = ListingExchange(BTC, lists=("fetchOpenOrders",))

    async def script(s):
        order = await s.lose("the order")
        await s.act(lambda s: cancel(s, order))
        await s.at(29.9)
        assert s.problems() == []
        await s.at(30)
        s.hears_that_it_is_unknown(order, besides=[cancel_not_sent(order)])
        assert x.sent("cancel") == []

    play(script, exchange_id, x)


@everywhere
def test_a_remembered_cancel_that_the_exchange_refuses_leaves_the_order_as_it_is(exchange_id):
    x = ListingExchange(BTC)
    x.fail_cancel = {"100"}

    async def script(s):
        order = await s.lose("the answer")
        await s.act(lambda s: s.cancel_order(order))
        await s.at(1)
        assert s.problems() == [(BTC, "RuntimeError: cancel of 100 failed")]
        assert s.news() == [(order, "ACCEPTED")]
        x.fail_cancel.clear()
        await s.act(lambda s: s.cancel_order(order))
        assert s.news() == [(order, "CANCELED")]

    play(script, exchange_id, x)


@everywhere
def test_a_modify_of_an_order_that_is_looked_for_is_an_error(exchange_id):
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.lose("the answer")
        await s.act(lambda s: s.modify_order(order, 98.0, 2.0))
        [(_, text)] = s.problems()
        assert "MODIFY" in text and f"order_id={order}" in text
        await s.at(1)
        assert s.news() == [(order, "ACCEPTED")]
        assert x.sent("edit") == []
        await s.act(lambda s: s.modify_order(order, 98.0, 2.0))
        assert x.sent("edit") == [("100", BTC, "limit", "buy", 2.0, 98.0)]

    play(script, exchange_id, x)


# ── an update that comes when the search is over ─────────────────────

each_failure = pytest.mark.parametrize("lists", [ALL_LISTS, ("fetchOpenOrders",)],
                                       ids=["rejected", "unknown"])


@each_failure
def test_an_update_with_our_name_still_reaches_its_order(lists):
    x = ListingExchange(BTC, lists=lists)

    async def script(s):
        order = await s.lose("the order")
        await s.at(31)
        if lists == ALL_LISTS:
            assert s.news() == [(order, "REJECTED")]
        else:
            s.hears_that_it_is_unknown(order)
        x.push(x.arrive())
        await s.quiet()
        assert s.news() == [(order, "ACCEPTED")]
        x.fill("100", 0.4, 99.0)
        await s.quiet()
        assert s.news() == [(order, "PARTIALLY_FILLED", 0.4, 99.0)] and s.position() == 0.4
        await s.act(lambda s: s.cancel_order(order))
        assert x.sent("cancel") == [("100", BTC)]
        assert s.news() == [(order, "CANCELED")]

    play(script, "binance", x)


@each_failure
def test_a_remembered_cancel_goes_out_however_late_the_order_shows_up(lists):
    x = ListingExchange(BTC, lists=lists)

    async def script(s):
        order = await s.lose("the order")
        await s.act(lambda s: s.cancel_order(order))
        await s.at(31)
        s.news(), s.problems()
        x.push(x.arrive())
        await s.quiet()
        assert x.sent("cancel") == [("100", BTC)]
        assert s.news() == [(order, "ACCEPTED"), (order, "CANCELED")]

    play(script, "binance", x)


def test_an_update_with_our_name_counts_after_one_without_it():
    x = ListingExchange(BTC, lists=("fetchOpenOrders",))

    async def script(s):
        order = await s.lose("the order")
        await s.at(30)
        s.hears_that_it_is_unknown(order)
        x.arrive()
        x.stream_says = {"clientOrderId": None}
        x.push("100")
        await s.quiet()
        assert s.news() == [(0, "ACCEPTED")]
        x.stream_says = {}
        x.fill("100", 1.0, 99.0)
        await s.quiet()
        assert s.news() == [(order, "FILLED", 1.0, 99.0)] and s.position() == 1.0

    play(script, "binance", x)


def test_the_names_of_lost_orders_are_not_kept_for_ever(monkeypatch):
    monkeypatch.setattr(lrvx.ccxt, "_FINISHED_ORDERS_KEPT", 3)
    x = ListingExchange(BTC)

    async def script(s):
        orders = [await s.lose("the order") for _ in range(5)]
        await s.at(30)
        assert sorted(s.news()) == [(order, "REJECTED") for order in orders]
        for _ in orders:
            x.push(x.arrive())
        await s.quiet()
        assert s.news() == [(order, "ACCEPTED") for order in (0, 0, *orders[2:])]

    play(script, "binance", x)


class AsksTwice(CcxtBroker):
    """A subclass that makes up the params of an order anew."""

    async def _place_limit(self, sym, side, sig):
        self._params_of(sym, sig)
        await super()._place_limit(sym, side, sig)


@pytest.mark.parametrize("broker_class", [CcxtBroker, AsksTwice])
def test_the_names_of_orders_that_are_not_lost_are_not_kept(broker_class):
    x = ListingExchange(BTC, fill_market_at=100.5)

    async def script(s):
        await s.buy()
        await s.send(lambda s: s.market_buy(1.0))
        await s.lose("the answer")
        await s.at(1)
        x.loses, x.error = "the order", InsufficientFunds("no money")
        await s.buy()
        assert s.broker._placements_by_client_id == {}
        s.news(), s.problems()

    play(script, "binance", x, broker_class=broker_class)


# ── the client order id ──────────────────────────────────────────────

# Exchanges the broker sends no id to, as it knows no rule for it.
NOT_NAMED = ["mexc", "bingx", "bitfinex", "bitmex", "bitstamp", "coinbaseexchange", "cryptocom",
             "deribit", "an exchange of my own"]


def ids_sent(x):
    return [(params or {}).get("clientOrderId") for _, _, params in x.params]


def with_params(params):
    """A broker of a user who adds these to every order."""
    class Mine(CcxtBroker):
        def order_params(self, ccxt_sym, sig):
            return {**super().order_params(ccxt_sym, sig), **params}
    return Mine


@pytest.mark.parametrize("exchange_id", CLIENT_ID_FORMS)
def test_every_order_gets_an_id_of_its_own_in_the_form_of_the_exchange(exchange_id):
    x = ListingExchange(BTC, fill_market_at=100.5)

    async def script(s):
        await s.buy()
        await s.send(lambda s: s.limit_sell(101.0, 1.0, tif="ioc"))
        await s.send(lambda s: s.market_buy(1.0))
        await s.send(lambda s: s.close_position())
        s.news()

    play(script, exchange_id, x)
    if exchange_id.startswith("coinbase"):  # ccxt sends this one, and drops the other
        for _, _, params in x.params:
            assert params.pop("client_order_id") == params["clientOrderId"]
    assert [without_client_id(params, exchange_id) for _, _, params in x.params] == [
        {}, {"timeInForce": "IOC"}, {}, {}]
    assert len(set(ids_sent(x))) == 4


async def _in_a_method_of_the_user(self, sym, side, sig):
    self._track_order(sym, sig, await self.exchange.create_order(
        sym, sig.order_type, side, sig.quantity, sig.price or None, self._params_of(sym, sig)))


class OwnTakeProfits(OwnRequests):
    """A user who places the take-profits with a method of their own."""

    _place_tp_market = _place_tp_limit = _in_a_method_of_the_user


class OwnStopMarkets(OwnRequests):
    _place_stop_market = _in_a_method_of_the_user


@pytest.mark.parametrize("exchange_id", CLIENT_ID_FORMS)
@each_conditional
def test_conditional_orders_get_an_id_where_the_exchange_gives_it_back(exchange_id, emit):
    x = ListingExchange(BTC)

    async def script(s):
        await s.send(emit)
        s.news()

    # The words of OwnRequests make a stop of a take-profit there.
    play(script, exchange_id, x, broker_class=OwnTakeProfits if exchange_id in (
        "krakenfutures", "whitebit") else OwnRequests)
    [(_, _, params)] = x.params
    if exchange_id in ("okx", "okxus", "myokx", "gate", "gateeu", "gateio"):
        assert not {"clientOrderId", "text", "clOrdId"} & set(params)
    else:
        without_client_id(params, exchange_id)


@pytest.mark.parametrize("exchange_id", NOT_NAMED)
def test_the_other_exchanges_get_no_id(exchange_id):
    x = ListingExchange(BTC)

    async def script(s):
        await s.buy()
        await s.send(lambda s: s.market_buy(1.0))
        await s.send(lambda s: s.limit_sell(101.0, 1.0, tif="ioc"))
        await s.send(STOP)
        s.news()

    # Bitstamp has no stops on spot.
    play(script, exchange_id, x,
         broker_class=OwnStopMarkets if exchange_id == "bitstamp" else OwnRequests)
    assert [params for _, _, params in x.params][:3] == [None, None, {"timeInForce": "IOC"}]
    [stop] = [params for _, _, params in x.params][3:]
    assert 95.0 in stop.values()
    assert not {"clientOrderId", "text", "clOrdId", "clientOid"} & set(stop)


@pytest.mark.parametrize("emit", [lambda s: s.limit_buy(99.0, 1.0), STOP], ids=["limit", "stop"])
def test_the_contracts_of_htx_get_no_id(emit):
    """They take a whole number."""
    x = ListingExchange(BTC_SWAP)

    async def script(s):
        await s.send(emit)
        s.news()

    play(script, "htx", x)
    assert ids_sent(x) == [None]


@pytest.mark.parametrize("exchange_id, name", [
    ("binance", "clientOrderId"), ("binance", "newClientOrderId"), ("binance", "clientAlgoId"),
    ("bybit", "orderLinkId"), ("hyperliquid", "client_id"),
    ("okx", "clOrdId"), ("bitget", "clientOid"), ("kucoin", "clientOid"), ("gate", "text"),
    ("kraken", "cl_ord_id"), ("krakenfutures", "cliOrdId"), ("phemex", "clOrdID"),
    ("htx", "client-order-id"), ("mexc", "clientOrderId")])
def test_an_id_that_the_user_sets_is_the_one_that_is_used(exchange_id, name):
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.lose("the answer")
        assert x.params == [("create", "100", {name: "t-mine"})]
        x.push("100")
        await s.quiet()
        assert s.news() == [(order, "ACCEPTED")], "the update names it"

    play(script, exchange_id, x, broker_class=with_params({name: "t-mine"}))


@pytest.mark.parametrize("exchange_id", ["coinbase", "coinbaseadvanced"])
@pytest.mark.parametrize("name", ["clientOrderId", "client_order_id"])
def test_coinbase_gets_the_id_of_the_user_under_the_name_that_ccxt_sends(exchange_id, name):
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.lose("the answer")
        [(_, _, params)] = x.params
        assert params["client_order_id"] == "mine"
        x.push("100")
        await s.quiet()
        assert s.news() == [(order, "ACCEPTED")]

    play(script, exchange_id, x, broker_class=with_params({name: "mine"}))


@pytest.mark.parametrize("exchange_id, sent, given_back", [
    ("gate", "mine", "t-mine"), ("gateeu", "mine", "t-mine"), ("gateio", "mine", "t-mine"),
    ("hyperliquid", "0xABCDEF", "0xabcdef")])
def test_an_id_of_the_user_that_the_exchange_spells_its_own_way_is_known(
        exchange_id, sent, given_back):
    class Speller(ListingExchange):
        def name_of(self, params):
            assert params["clientOrderId"] == sent
            return given_back

    x = Speller(BTC)

    async def script(s):
        order = await s.lose("the answer")
        x.push("100")
        await s.quiet()
        assert s.news() == [(order, "ACCEPTED")]

    play(script, exchange_id, x, broker_class=with_params({"clientOrderId": sent}))


def test_kraken_gets_no_id_beside_the_userref_of_the_user():
    """It takes one or the other."""
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.lose("the answer")
        assert x.params == [("create", "100", {"userref": 7})]
        await s.at(1)
        assert s.news() == [(order, "ACCEPTED")]

    play(script, "kraken", x, broker_class=with_params({"userref": 7}))


@everywhere
def test_an_id_given_to_two_orders_does_not_make_one_of_them_the_other(exchange_id):
    x = ListingExchange(BTC)

    async def script(s):
        lost = await s.lose("the order")
        other = await s.buy()
        assert s.news() == [(other, "ACCEPTED")]
        await s.at(30)
        assert s.news() == [(lost, "REJECTED")]
        await s.act(lambda s: s.cancel_order(other))
        assert x.sent("cancel") == [("100", BTC)]
        assert s.news() == [(other, "CANCELED")]

    play(script, exchange_id, x, broker_class=with_params({"clientOrderId": "mine"}))


@everywhere
def test_an_id_given_to_two_orders_does_not_take_the_one_that_waits_for_its_answer(exchange_id):
    x = ListingExchange(BTC)

    async def script(s):
        lost = await s.lose("the order")
        x.hold = {"create"}
        other = await s.buy()
        await s.at(1)
        x.release("create")
        await s.quiet()
        x.fill("100", 1.0, 99.0)
        await s.quiet()
        assert s.news() == [(other, "ACCEPTED"), (other, "FILLED", 1.0, 99.0)]
        assert s.closed == [other]
        await s.at(30)
        assert s.news() == [(lost, "REJECTED")]

    play(script, exchange_id, x, broker_class=with_params({"clientOrderId": "mine"}))


@everywhere
def test_an_id_given_to_two_orders_does_not_settle_whose_the_order_is(exchange_id):
    x = ListingExchange(BTC)

    async def script(s):
        lost = await s.lose("the order")
        x.hold = {"create"}
        other = await s.buy()
        await s.at(30)
        s.hears_that_it_is_unknown(lost, alike=["100"])
        x.release("create")
        await s.quiet()
        assert s.news() == [(other, "ACCEPTED")]

    play(script, exchange_id, x, broker_class=with_params({"clientOrderId": "mine"}))


@everywhere
@pytest.mark.parametrize("shown", ["by a list", "by the stream", "after a list that failed"])
def test_of_two_lost_orders_with_one_id_the_first_gets_the_only_order(exchange_id, shown):
    x = ListingExchange(BTC)

    async def script(s):
        first = await s.lose("the answer")
        await s.at(0.5)
        second = await s.lose("the order")
        if shown == "by the stream":
            x.push("100")
        if shown == "after a list that failed":
            x.fail_lists = {"fetchOpenOrders": NetworkError("no lists today")}
            await s.at(1)
            assert s.problems() == [NO_LISTS]
            x.fail_lists.clear()
            await s.at(2)
            assert s.news() == [], "the first is still looking"
        await s.at(3)
        assert s.news() == [(first, "ACCEPTED")]
        await s.at(30.5)
        assert s.news() == [(second, "REJECTED")] and s.closed == [second]
        await s.act(lambda s: s.cancel_order(first))
        assert x.sent("cancel") == [("100", BTC)]
        assert s.news() == [(first, "CANCELED")]

    play(script, exchange_id, x, broker_class=with_params({"clientOrderId": "mine"}))


def test_of_two_lost_orders_with_one_id_the_second_is_known_by_it_too():
    x = ListingExchange(BTC)

    async def script(s):
        first = await s.lose("the answer")
        await s.at(0.5)
        second = await s.lose("the answer")
        await s.at(1)
        assert s.news() == [(first, "ACCEPTED")]
        x.push("101")
        await s.quiet()
        assert s.news() == [(second, "ACCEPTED")]

    play(script, "binance", x, broker_class=with_params({"clientOrderId": "mine"}))


@pytest.mark.parametrize("exchange_id", ["binance", "htx", "gate"])
def test_a_modify_that_places_a_new_order_gives_it_a_new_id(exchange_id):
    x = ListingExchange(BTC)
    x.has["editOrder"] = "emulated"
    x.on_edit = {"replace": True}

    async def script(s):
        order = await s.buy()
        for price in (98.0, 97.0):
            await s.act(lambda s: s.modify_order(order, price, 1.0))
        s.news()

    play(script, exchange_id, x)
    assert [call for call, _, _ in x.params] == ["create", "edit", "edit"]
    assert [without_client_id(params, exchange_id) for _, _, params in x.params] == [{}, {}, {}]
    assert len(set(ids_sent(x))) == 3


@pytest.mark.parametrize("exchange_id", ["bybit", "okx", "gate", "kraken"])
def test_a_modify_that_changes_the_order_in_place_has_no_id(exchange_id):
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.buy()
        await s.act(lambda s: s.modify_order(order, 98.0, 1.0))
        s.news()

    play(script, exchange_id, x)
    assert x.params[1:] == [("edit", "100", None)]


@everywhere
def test_a_modify_whose_answer_is_lost_is_not_looked_for(exchange_id):
    class Forgetful(ListingExchange):
        async def edit_order(self, *args):
            await super().edit_order(*args)
            raise RequestTimeout("PUT timed out")

    x = Forgetful(BTC)

    async def script(s):
        order = await s.buy()
        assert s.news() == [(order, "ACCEPTED")]
        await s.act(lambda s: s.modify_order(order, 98.0, 1.0))
        assert [text for _, text in s.problems()] == ["RequestTimeout: PUT timed out"]
        await s.at(60)
        assert x.listed == [] and len(x.sent("edit")) == 1

    play(script, exchange_id, x)


def test_an_order_without_a_number_is_treated_as_before():
    """A signal made by hand may have order_id 0: nobody could be told of it."""
    x = ListingExchange(BTC)
    x.loses = "the answer"

    async def script(s):
        s.sent += 1
        s.broker._on_signal(SimpleNamespace(
            symbol=int(s.symbols[BTC]), order_type="LIMIT", side="buy", quantity=1.0, price=99.0,
            order_id=0))
        await s.at(60)
        assert s.problems() == [TIMED_OUT]
        assert x.params == [("create", "100", None)]
        assert x.listed == []

    play(script, "binance", x)


# ── which order is ours where it has no name ─────────────────────────


@pytest.mark.parametrize("theirs, is_ours", [
    ({}, True),
    ({"side": "sell"}, False),
    ({"qty": 1.1}, False),
    ({"qty": 0.9}, False),
    ({"price": 99.01}, False),
    ({"age": 10.0}, True),
    ({"age": 10.001}, False),
    ({"clientOrderId": "x-broker-1"}, True)], ids=str)
def test_our_order_is_known_by_what_was_asked_for(theirs, is_ours):
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.lose("the order")
        x.book(BTC, **theirs)
        await s.at(30)
        assert s.news() == [(order, "ACCEPTED" if is_ours else "REJECTED")]

    play(script, "mexc", x)


@pytest.mark.parametrize("name, is_ours", [
    ("mine", True), ("web_1", False), (None, True), ("", True), ("0", True), ("12345", True)],
    ids=repr)
def test_an_id_of_the_user_need_not_come_back_from_every_exchange(name, is_ours):
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.lose("the order")
        x.book(BTC, clientOrderId=name)
        await s.at(30)
        assert s.news() == [(order, "ACCEPTED" if is_ours else "REJECTED")]

    play(script, "mexc", x, broker_class=with_params({"clientOrderId": "mine"}))


def test_an_id_of_the_user_that_does_come_back_decides():
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.lose("the answer")
        x.book(BTC)
        await s.at(1)
        assert s.news() == [(order, "ACCEPTED")]
        await s.act(lambda s: s.cancel_order(order))
        assert x.sent("cancel") == [("100", BTC)]
        assert s.news() == [(order, "CANCELED")]

    play(script, "mexc", x, broker_class=with_params({"clientOrderId": "mine"}))


def test_an_order_found_on_the_stream_is_not_looked_for_in_the_list_on_its_way():
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.lose("the answer")
        x.book(BTC)
        x.hold = {"list"}
        await s.at(1)
        x.push("100")
        await s.quiet()
        assert s.news() == [(order, "ACCEPTED")]
        x.hold.clear()
        x.release("list")
        await s.at(5)
        assert s.news() == []
        await s.act(lambda s: s.cancel_order(order))
        assert x.sent("cancel") == [("100", BTC)]
        assert s.news() == [(order, "CANCELED")]

    play(script, "mexc", x, broker_class=with_params({"clientOrderId": "mine"}))


def test_an_order_whose_update_leaves_out_the_symbol_is_found():
    x = ListingExchange(BTC, lists=())
    x.stream_says = {"symbol": None}

    async def script(s):
        order = await s.lose("the answer")
        x.fill("100", 1.0, 99.0)
        await s.at(1)
        assert s.news() == [(order, "FILLED", 1.0, 99.0)] and s.position() == 1.0

    play(script, "mexc", x)


@pytest.mark.parametrize("seconds", [9, 20])
def test_the_age_of_an_order_is_counted_from_its_sending(seconds):
    """The answer may take longer to fail than the clocks may differ."""
    x = ListingExchange(BTC)
    x.hold = {"create"}
    x.loses = "the answer"

    async def script(s):
        order = await s.buy()
        await s.at(seconds)
        x.release("create")
        await s.at(seconds + 1)
        assert s.problems() == [TIMED_OUT]
        assert s.news() == [(order, "ACCEPTED")]

    play(script, "mexc", x)


@pytest.mark.parametrize("kind", ["stop_limit", "take_profit_limit"])
@pytest.mark.parametrize("off, is_ours", [(0.0, True), (0.5, False)], ids=["equal", "another"])
def test_a_conditional_order_with_a_limit_is_known_by_its_price(kind, off, is_ours):
    price, trigger = {"stop_limit": (94.0, 95.0), "take_profit_limit": (104.0, 105.0)}[kind]
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.lose("the order", CONDITIONAL[kind])
        x.book(BTC, type_=kind, side="sell", price=price + off, triggerPrice=trigger)
        await s.at(30)
        assert s.news() == [(order, "ACCEPTED" if is_ours else "REJECTED")]

    play(script, "mexc", x)


def test_an_order_that_a_subclass_sends_on_other_terms_is_known_by_them():
    class Cheaper(CcxtBroker):
        async def _place_limit(self, sym, side, sig):
            await super()._place_limit(sym, side, SimpleNamespace(
                order_id=sig.order_id, order_type=sig.order_type, side=sig.side,
                quantity=sig.quantity, price=sig.price - 0.5))

    x = ListingExchange(BTC)

    async def script(s):
        order = await s.lose("the answer")
        assert x.orders["100"]["price"] == 98.5
        await s.at(1)
        assert s.news() == [(order, "ACCEPTED")]

    play(script, "mexc", x, broker_class=Cheaper)


def test_an_order_of_others_that_was_heard_of_before_is_not_the_lost_one():
    x = ListingExchange(BTC)

    async def script(s):
        known = await s.buy(price=98.0)
        x.push(x.book(BTC))
        await s.quiet()
        assert s.news() == [(known, "ACCEPTED"), (0, "ACCEPTED")]
        lost = await s.lose("the order")
        await s.at(30)
        assert s.news() == [(lost, "REJECTED")]

    play(script, "mexc", x)


def test_an_update_that_came_before_the_order_was_sent_is_not_about_it():
    x = ListingExchange(BTC, lists=())

    async def script(s):
        first = await s.lose("the order", lambda s: s.limit_buy(98.0, 1.0))
        x.push(x.book(BTC))  # waits for the first
        await s.at(0.5)
        second = await s.lose("the order")
        await s.at(30)
        assert s.news() == [(0, "ACCEPTED")]
        s.hears_that_it_is_unknown(first)
        await s.at(30.5)
        s.hears_that_it_is_unknown(second)

    play(script, "mexc", x)


def test_an_order_on_another_symbol_is_not_ours():
    class ListsEverySymbol(ListingExchange):
        def _is_shown(self, name, symbol, params, order):
            return super()._is_shown(name, None, params, order)

    x = ListsEverySymbol(BTC, ETH)

    async def script(s):
        order = await s.lose("the order")
        x.book(ETH)
        await s.at(30)
        assert s.news() == [(order, "REJECTED")]

    play(script, "mexc", x)


@pytest.mark.parametrize("emit", [lambda s: s.market_buy(1.0), STOP], ids=["market", "stop"])
def test_the_price_of_an_order_without_a_limit_says_nothing(emit):
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.lose("the answer", emit)
        x.orders["100"]["price"] = 123.0
        await s.at(1)
        assert s.news() == [(order, "ACCEPTED")]

    play(script, "mexc", x)


@pytest.mark.parametrize("state", ["open", "filled"])
def test_an_order_the_broker_knows_is_not_the_lost_one(state):
    x = ListingExchange(BTC)

    async def script(s):
        known = await s.buy()
        if state == "filled":
            x.fill("100", 1.0, 99.0)
            await s.quiet()
        s.news()
        lost = await s.lose("the order")
        await s.at(30)
        assert s.news() == [(lost, "REJECTED")]
        if state == "open":
            await s.act(lambda s: s.cancel_order(known))
            assert s.news() == [(known, "CANCELED")]

    play(script, "mexc", x)


@pytest.mark.parametrize("asked, placed", [((1.239, 99.04), (1.23, 99.0)),
                                           ((1.2, 99.06), (1.2, 99.1))], ids=str)
def test_the_exchange_rounds_what_was_asked_for(asked, placed):
    x = ListingExchange(BTC)
    x.steps[BTC] = (0.01, 0.1)

    async def script(s):
        order = await s.lose("the answer", lambda s: s.limit_buy(asked[1], asked[0]))
        assert (x.orders["100"]["amount"], x.orders["100"]["price"]) == placed
        x.book(BTC, qty=placed[0] + 0.01, price=placed[1])
        x.book(BTC, qty=placed[0], price=placed[1] + 0.1)
        await s.at(1)
        assert s.news() == [(order, "ACCEPTED")]
        await s.act(lambda s: s.cancel_order(order))
        assert x.sent("cancel") == [("100", BTC)]
        assert s.news() == [(order, "CANCELED")]

    play(script, "mexc", x)


def test_an_exchange_that_cannot_round_places_what_was_asked_for():
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.lose("the order", lambda s: s.limit_buy(99.0, 0.3))
        x.amount_to_precision = x.price_to_precision = None
        x.book(BTC, qty=0.2)
        x.book(BTC, qty=0.3, price=98.0)
        x.book(BTC, qty=0.1 * 3)  # 0.30000000000000004
        await s.at(1)
        assert s.news() == [(order, "ACCEPTED")]
        await s.act(lambda s: s.cancel_order(order))
        assert x.sent("cancel") == [("102", BTC)]
        assert s.news() == [(order, "CANCELED")]

    play(script, "mexc", x)


class SlowEdits(ListingExchange):
    """An edit is a cancel and a new order, and its answer can be held."""

    def __init__(self, *symbols):
        super().__init__(*symbols)
        self.has["editOrder"] = "emulated"
        self.on_edit = {"replace": True}

    async def edit_order(self, *args):
        answer = await super().edit_order(*args)
        await self._wait("edit")
        return answer


def test_an_equal_order_that_an_edit_is_placing_is_not_the_lost_one():
    x = SlowEdits(BTC)
    x.hold = {"edit"}

    async def script(s):
        known = await s.buy(price=98.0)
        lost = await s.lose("the order")
        await s.act(lambda s: s.modify_order(known, 99.0, 1.0))
        await s.at(1)
        assert s.news() == [(known, "ACCEPTED")]
        x.release("edit")
        await s.at(30)
        assert (lost, "REJECTED") in s.news()
        await s.act(lambda s: s.cancel_order(known))
        assert x.sent("cancel") == [("101", BTC)]
        assert s.news() == [(known, "CANCELED")]

    play(script, "mexc", x)


def test_an_edit_on_another_symbol_does_not_hold_the_search():
    x = SlowEdits(BTC, ETH)
    x.hold = {"edit"}

    async def script(s):
        known = await s.buy(symbol=ETH)
        lost = await s.lose("the answer")
        await s.act(lambda s: s.modify_order(known, 98.0, 1.0))
        await s.at(1)
        assert s.news() == [(known, "ACCEPTED"), (lost, "ACCEPTED")]
        x.release("edit")
        await s.quiet()
        s.news()

    play(script, "mexc", x)


def test_an_equal_order_that_waits_for_its_answer_is_not_the_lost_one():
    x = ListingExchange(BTC)

    async def script(s):
        lost = await s.lose("the order")
        x.hold = {"create"}
        other = await s.buy()
        await s.at(1)
        assert s.news() == []
        x.release("create")
        await s.quiet()
        assert s.news() == [(other, "ACCEPTED")]
        await s.at(30)
        assert s.news() == [(lost, "REJECTED")]

    play(script, "mexc", x)


def test_an_equal_order_without_a_name_is_not_ours_where_ours_has_one():
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.lose("the order")
        x.book(BTC)
        await s.at(30)
        assert s.news() == [(order, "REJECTED")]

    play(script, "binance", x)


# ── the orders of others ─────────────────────────────────────────────


@pytest.mark.parametrize("state", ["waiting for the answer", "looking for the order"])
def test_an_order_with_a_name_of_its_own_is_heard_of_at_once(state):
    x = ListingExchange(BTC)
    x.loses = "the answer"
    if state == "waiting for the answer":
        x.hold = {"create"}

    async def script(s):
        order = await s.buy()
        x.fill(x.book(BTC, clientOrderId="web_1"), 1.0, 99.0)
        await s.quiet()
        assert s.news() == [(0, "FILLED", 1.0, 99.0)]
        if x.held("create"):
            x.release("create")
        await s.at(1)
        assert s.problems() == [TIMED_OUT]
        assert s.news() == [(order, "ACCEPTED")]

    play(script, "binance", x)


@pytest.mark.parametrize("said", [None, "", "0", "12345", 0], ids=repr)
def test_an_order_whose_name_says_nothing_waits_for_the_first_look(said):
    x = ListingExchange(BTC)
    x.stream_says = {"clientOrderId": said}

    async def script(s):
        order = await s.lose("the order")
        theirs = x.book(BTC, clientOrderId="web_1")
        x.push(theirs)
        x.fill(theirs, 1.0, 99.0)
        await s.at(0.9)
        assert s.news() == [], "it may be ours"
        await s.at(1)
        assert s.news() == [(0, "ACCEPTED"), (0, "FILLED", 1.0, 99.0)], "the lists tell"
        await s.at(30)
        assert s.news() == [(order, "REJECTED")]

    play(script, "binance", x)


@pytest.mark.parametrize("exchange_id, said", [("kraken", "0"), ("krakenfutures", None)])
def test_our_order_that_the_stream_does_not_name_is_found_in_the_lists(exchange_id, said):
    x = ListingExchange(BTC)
    x.stream_says = {"clientOrderId": said}

    async def script(s):
        order = await s.lose("the answer")
        x.fill("100", 0.4, 99.0)
        await s.at(1)
        assert s.news() == [(order, "PARTIALLY_FILLED", 0.4, 99.0)]
        x.fill("100", 0.6, 99.0)
        await s.quiet()
        assert s.news() == [(order, "FILLED", 0.6, 99.0)] and s.position() == 1.0

    play(script, exchange_id, x)


@everywhere
def test_an_order_on_another_symbol_does_not_wait(exchange_id):
    x = ListingExchange(BTC, ETH)
    x.stream_says = {"clientOrderId": None}

    async def script(s):
        known = await s.buy(symbol=ETH)  # so the stream of ETH is open as well
        assert s.news() == [(known, "ACCEPTED")]
        lost = await s.lose("the order")
        x.fill(x.book(ETH), 1.0, 99.0)
        await s.quiet()
        assert s.news() == [(0, "FILLED", 1.0, 99.0)]
        await s.at(30)
        assert s.news() == [(lost, "REJECTED")]

    play(script, exchange_id, x)


def test_updates_of_orders_that_may_be_the_lost_one_are_heard_in_the_end():
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.lose("the answer")
        x.book(BTC)
        x.fill("100", 1.0, 99.0)
        x.fill("101", 0.5, 99.0)
        await s.at(29.9)
        assert s.news() == []
        await s.at(30)
        assert sorted(s.news()) == [(0, "FILLED", 1.0, 99.0), (0, "PARTIALLY_FILLED", 0.5, 99.0)]
        s.hears_that_it_is_unknown(order, alike=["100", "101"])

    play(script, "mexc", x)


def test_an_order_waits_for_the_searches_that_may_still_find_it():
    x = ListingExchange(BTC)

    async def script(s):
        first = await s.lose("the order", lambda s: s.limit_sell(101.0, 1.0))
        await s.at(0.5)
        second = await s.lose("the answer")
        x.fill("100", 0.4, 99.0)
        await s.at(1)
        assert s.news() == [], "the first has seen that it is not its own"
        await s.at(1.5)
        assert s.news() == [(second, "PARTIALLY_FILLED", 0.4, 99.0)]
        await s.at(30)
        assert s.news() == [(first, "REJECTED")]

    play(script, "mexc", x)


def test_a_name_says_nothing_where_ours_is_not_known():
    """An exchange may name the orders that have been sent without a name."""
    x = ListingExchange(BTC)
    x.stream_says = {"clientOrderId": "web_1"}

    async def script(s):
        order = await s.lose("the answer")
        x.fill("100", 1.0, 99.0)
        await s.at(0.9)
        assert s.news() == []
        await s.at(1)
        assert s.news() == [(order, "FILLED", 1.0, 99.0)] and s.position() == 1.0

    play(script, "mexc", x)


def test_an_order_with_a_name_waits_for_the_edit_that_may_have_placed_it():
    x = SlowEdits(BTC)
    x.hold = {"edit"}

    async def script(s):
        order = await s.buy()
        await s.at(5)  # the orders stream has been checked
        await s.act(lambda s: s.modify_order(order, 98.0, 1.0))
        x.fill("101", 0.4, 98.0)
        await s.quiet()
        assert s.news() == [(order, "ACCEPTED")]
        x.release("edit")
        await s.quiet()
        assert (order, "PARTIALLY_FILLED", 0.4, 98.0) in s.news() and s.position() == 0.4

    play(script, "binance", x)


def test_an_order_with_other_terms_waits_for_one_look_where_ours_has_no_name():
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.lose("the order")
        x.fill(x.book(BTC, side="sell", price=101.0, clientOrderId="web_1"), 1.0, 101.0)
        await s.at(1)
        assert s.news() == [(0, "FILLED", 1.0, 101.0)]
        await s.at(30)
        assert s.news() == [(order, "REJECTED")]

    play(script, "mexc", x)


# ── the rest goes on ─────────────────────────────────────────────────


@everywhere
def test_other_orders_and_the_streams_do_not_wait_for_the_search(exchange_id):
    x = ListingExchange(BTC, ETH)

    async def script(s):
        lost = []
        for qty in (1.0, 2.0, 3.0, 4.0, 5.0, 6.0):
            lost.append(await s.lose("the answer", lambda s: s.limit_buy(99.0, qty)))
        x.hold = {"list"}
        await s.at(1)
        assert len(x.held("list")) == 5, "no more than so many at once"
        other = await s.buy(symbol=ETH)
        x.fill("106", 1.0, 99.0)
        x.feed_trades([{"price": 100.0, "amount": 1.0, "side": "buy", "symbol": BTC,
                        "timestamp": EPOCH * 1000}])
        await s.quiet()
        assert s.news() == [(other, "ACCEPTED"), (other, "FILLED", 1.0, 99.0)]
        assert s.strategy.trades == 1
        x.hold.clear()
        while x.held("list"):
            x.release("list")
            await s.quiet()
        assert sorted(s.news()) == [(order, "ACCEPTED") for order in lost]

    play(script, exchange_id, x)


@everywhere
@pytest.mark.parametrize("what", ["the answer", "the id"])
def test_a_subclass_that_places_the_order_itself_is_helped_as_well(exchange_id, what):
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.lose(what)
        assert x.params == [("create", "100", None)]
        await s.at(1)
        assert s.news() == [(order, "ACCEPTED")]
        x.fill("100", 1.0, 99.0)
        await s.quiet()
        assert s.news() == [(order, "FILLED", 1.0, 99.0)] and s.position() == 1.0
        s.problems()

    play(script, exchange_id, x, broker_class=OwnPlacement)


class FailsAfterwards(CcxtBroker):
    async def _place_limit(self, sym, side, sig):
        await super()._place_limit(sym, side, sig)
        raise RuntimeError("a bug of my own")


@everywhere
def test_an_order_that_has_an_id_is_not_looked_for_whatever_fails_then(exchange_id):
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.buy()
        assert s.problems() == [(BTC, "RuntimeError: a bug of my own")]
        await s.at(60)
        assert x.listed == []
        assert s.news() == [(order, "ACCEPTED")] and s.closed == []

    play(script, exchange_id, x, broker_class=FailsAfterwards)


@everywhere
def test_an_order_without_an_id_is_looked_for_whatever_fails_then(exchange_id):
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.lose("the id")
        assert (BTC, "RuntimeError: a bug of my own") in s.problems()
        await s.at(1)
        assert s.news() == [(order, "ACCEPTED")]

    play(script, exchange_id, x, broker_class=FailsAfterwards)


def broken_handler(where, e):
    raise RuntimeError("the handler is broken")


@everywhere
@pytest.mark.parametrize("what", ["the answer", "the order"])
def test_an_on_error_that_raises_does_not_end_the_search(exchange_id, what):
    x = ListingExchange(BTC)
    x.fail_lists = {"fetchOpenOrders": NetworkError("no lists today")}

    async def script(s):
        order = await s.lose(what)
        await s.at(1)
        assert s.problems() == [NO_LISTS]
        x.fail_lists.clear()
        await s.at(30)
        assert s.news() == [(order, "ACCEPTED" if what == "the answer" else "REJECTED")]

    # asyncio tells of what the handler has raised about the placement.
    play(script, exchange_id, x, on_error=broken_handler, may_complain=True)


@everywhere
def test_an_on_error_that_raises_at_the_end_holds_nothing_back(exchange_id):
    x = ListingExchange(BTC, lists=())
    x.stream_says = {"clientOrderId": None}

    async def script(s):
        order = await s.lose("the order")
        await s.act(lambda s: s.cancel_order(order))
        x.fill(x.book(BTC, side="sell"), 1.0, 99.0)
        await s.at(30)
        assert s.news() == [(0, "FILLED", 1.0, 99.0)]
        s.hears_that_it_is_unknown(order, besides=[cancel_not_sent(order)])

    play(script, exchange_id, x, on_error=broken_handler, may_complain=True)


@everywhere
def test_an_orders_stream_that_has_died_does_not_prevent_the_search(exchange_id):
    x = ListingExchange(BTC)
    x.hold = {"create"}
    x.loses = "the answer"

    async def script(s):
        order = await s.buy()
        x.drop_orders_stream()
        await s.quiet()
        [stream] = s.broker._orders_streams
        assert stream.task.done()
        x.release("create")
        await s.at(1)
        assert s.problems() == [("orders", "ConnectionError: orders stream lost"), TIMED_OUT]
        assert s.news() == [(order, "ACCEPTED")]

    play(script, exchange_id, x, on_error=broken_handler, may_complain=True)


def test_a_list_that_makes_no_sense_ends_nothing_but_the_search():
    x = ListingExchange(BTC)

    async def script(s):
        lost = await s.lose("the order")
        await s.act(lambda s: s.cancel_order(lost))
        x.book(BTC, qty="a lot")
        await s.at(1)
        assert cancel_not_sent(lost) in s.problems()
        x.orders.clear()
        order = await s.buy()
        assert s.news() == [(order, "ACCEPTED")]
        await s.at(60)
        s.problems()

    play(script, "mexc", x)


# ── the broker stops ─────────────────────────────────────────────────

each_end = pytest.mark.parametrize("how", ["stop", "close", "cancel run"])


@everywhere
@each_end
@pytest.mark.parametrize("busy", [False, True], ids=["between two looks", "asking for a list"])
def test_the_search_ends_with_the_broker(exchange_id, how, busy):
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.lose("the order")
        if busy:
            x.hold = {"list"}
        await s.at(1.5)
        assert bool(x.held("list")) == busy
        await s.end(how)
        assert s.news() == [], "nobody has found out anything"
        assert s.problems() == [not_looked_for(order)]

    play(script, exchange_id, x)


@everywhere
@each_end
def test_a_cancel_that_waits_for_the_search_is_told_of_when_the_broker_stops(exchange_id, how):
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.lose("the order")
        await s.act(lambda s: s.cancel_order(order))
        await s.at(2)
        await s.end(how)
        assert s.problems() == [not_looked_for(order), cancel_not_sent(order)]

    play(script, exchange_id, x)


@everywhere
@each_end
def test_an_answer_that_is_lost_after_the_stop_starts_no_search(exchange_id, how):
    x = ListingExchange(BTC)
    x.hold = {"create"}
    x.loses = "the answer"

    async def script(s):
        order = await s.buy()
        if how == "cancel run":
            s.run.cancel()
        else:
            asyncio.ensure_future(getattr(s.broker, how)())
        await s.quiet()
        x.release("create")
        await s.quiet()
        assert s.problems() == [TIMED_OUT, not_looked_for(order)]
        await s.end(how)
        assert x.listed == []

    play(script, exchange_id, x)


@everywhere
@each_end
def test_an_answer_that_is_lost_at_the_moment_of_the_stop_leaves_nothing_behind(exchange_id, how):
    x = ListingExchange(BTC)
    x.hold = {"create"}
    x.loses = "the answer"

    async def script(s):
        order = await s.buy()
        await s.act(lambda s: s.cancel_order(order))
        x.release("create")
        await s.end(how)
        assert s.problems() == [TIMED_OUT, not_looked_for(order), cancel_not_sent(order)]
        assert x.listed == []

    play(script, exchange_id, x)


@everywhere
def test_an_answer_that_is_lost_while_the_broker_stops_leaves_nothing_behind(exchange_id):
    class SlowToLeave(ListingExchange):
        async def watch_orders(self, *args):
            try:
                return await super().watch_orders(*args)
            except asyncio.CancelledError:
                leaving = asyncio.ensure_future(self._wait("leave"))
                while not leaving.done():  # run() and stop() both cancel it
                    with contextlib.suppress(asyncio.CancelledError):
                        await asyncio.shield(leaving)
                raise

    x = SlowToLeave(BTC)
    x.hold = {"create", "leave"}
    x.loses = "the answer"

    async def script(s):
        order = await s.buy()
        await s.act(lambda s: s.cancel_order(order))
        stopping = asyncio.create_task(s.broker.stop())
        await s.quiet()
        assert not stopping.done()
        x.release("create")
        await s.quiet()
        assert s.problems() == [TIMED_OUT]
        x.release("leave")
        await stopping
        assert s.problems() == [not_looked_for(order), cancel_not_sent(order)]
        await s.end("stop")
        assert x.listed == []

    play(script, exchange_id, x)


# ── how long it looks ────────────────────────────────────────────────


@everywhere
@pytest.mark.parametrize("given_as", [list, iter])
def test_the_pauses_between_the_looks_can_be_set(exchange_id, given_as):
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.lose("the order")
        await s.at(1.4)
        assert s.news() == []
        await s.at(1.5)
        assert s.news() == [(order, "REJECTED")]
        assert sorted(set(x.listed_at)) == [0.0, 0.5, 1.5]

    play(script, exchange_id, x, placement_search_delays=given_as([0, 0.5, 1]))


@everywhere
def test_without_pauses_there_is_no_look_at_the_lists(exchange_id):
    x = ListingExchange(BTC)

    async def script(s):
        order = await s.lose("the id")
        s.news()
        assert [e for e in s.problems() if f"order {order} " in e[1] and "not known" in e[1]]
        await s.at(60)
        assert x.listed == []

    play(script, exchange_id, x, placement_search_delays=())


def test_without_pauses_an_update_with_our_name_is_still_enough():
    x = ListingExchange(BTC)
    x.hold = {"create"}
    x.loses = "the answer"

    async def script(s):
        order = await s.buy()
        x.push("100")
        x.release("create")
        await s.at(60)
        assert s.problems() == [TIMED_OUT]
        assert s.news() == [(order, "ACCEPTED")]

    play(script, "binance", x, placement_search_delays=())


def test_the_pauses_are_a_field_of_the_broker():
    broker = CcxtBroker("binance", exchange=ListingExchange(BTC))
    assert tuple(broker.placement_search_delays) == (1, 2, 4, 8, 15)
    with pytest.raises(ValueError, match="placement_search_delays"):
        CcxtBroker("binance", exchange=ListingExchange(BTC), placement_search_delays=(1, -1))


if __name__ == "__main__":
    sys.exit(pytest.main([__file__, "-q"]))
