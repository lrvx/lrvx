"""The orders a strategy places in on_start and in on_stop.

CcxtBroker.close() closed the connection right after on_stop, so nothing on_stop
had asked for got to the exchange, and what was under way got no answer. An order
placed in on_start was refused with an error.

The exchange here is in process. It answers every request after `latency`, and
the clock of the event loop jumps to the next timer instead of waiting for it.
"""
from __future__ import annotations

import asyncio
import os
import sys
import threading
import time

import pytest

sys.path.insert(0, os.path.dirname(__file__))

from lrvx.ccxt import CcxtBroker  # noqa: E402
from support.fake_ccxt import ListingExchange, NotSupported, RequestTimeout  # noqa: E402
from test_ccxt_unknown_placement import JumpingClock, Listener  # noqa: E402

BTC, ETH = "BTC/USDT", "ETH/USDT"
NEVER = float("inf")


class Exchange(ListingExchange):
    def __init__(self, *symbols, latency=0.1, **options):
        super().__init__(*(symbols or (BTC,)), fill_market_at=options.pop("fill_market_at", 100.0),
                         **options)
        self.latency = latency
        # The time of every close(), and the requests it found without an answer.
        self.closed = []
        self.running = 0
        # How many questions about an order find none, and how many find it open.
        self.not_found = 0
        self.still_open = 0
        self.asked = 0

    async def _wait(self, call):
        assert not self.closed, f"{call} after the connection was closed"
        self.running += 1
        try:
            await asyncio.sleep(self.latency)
        finally:
            self.running -= 1

    async def _answer(self, placed):
        placed = await super()._answer(placed)
        return placed if self.fill_market_at else {"id": placed["id"]}

    async def fetch_order(self, oid, sym=None, params=None):
        self.asked += 1
        await self._wait("fetch")
        if self.not_found:
            self.not_found -= 1
            return await super().fetch_order("nobody's", sym, params)
        if self.still_open:
            self.still_open -= 1
            return dict(self.orders[oid])
        if self.orders[oid]["type"] == "market" and self.orders[oid]["status"] == "open":
            self._apply_fill(self.orders[oid], self.orders[oid]["amount"], 100.0)
        return await super().fetch_order(oid, sym, params)

    async def close(self):
        self.closed.append((asyncio.get_running_loop().time(), self.running))


class Trader(Listener):
    """Does what a test tells it to in its callbacks."""

    def __init__(self, symbols, **does):
        super().__init__(symbols)
        self.does = does
        self.called = []
        self.ids = []

    def _do(self, name):
        self.called.append(name)
        if name in self.does:
            self.ids.append(self.does[name](self))

    def on_start(self):
        self._do("on_start")

    def on_stop(self):
        self._do("on_stop")

    def on_initial_position(self, sym, qty, avg):
        self._do("on_initial_position")

    def on_trade(self, ctx, trade):
        self._do("on_trade")

    def _note(self, event):
        super()._note(event)
        self._do(event.status)


class Session:
    def __init__(self, exchange, does, *, exchange_id="binance", reconcile=False,
                 trader=Trader, broker=CcxtBroker, **options):
        self.exchange = exchange
        self.does = does
        self.errors = []
        self.reconcile = reconcile
        self.trader = trader
        self.strategy = None
        self.broker = broker(
            exchange_id, exchange=exchange,
            on_error=lambda where, e: self.errors.append((where, f"{type(e).__name__}: {e}")),
            **options)

    async def start(self):
        if self.strategy is None:
            symbols = [await self.broker.add_symbol(name) for name in self.exchange.markets]
            self.strategy = self.trader(symbols, **self.does)
            self.broker.add_strategy(self.strategy)
        self.run = asyncio.create_task(
            self.broker.run(streams=("trades",), reconcile=self.reconcile))
        await asyncio.sleep(0.01)

    async def cancel_run(self):
        """What Ctrl+C does."""
        self.run.cancel()
        with pytest.raises(asyncio.CancelledError):
            await self.run

    def trade(self):
        self.exchange.feed_trades(
            [{"price": 100.0, "amount": 1.0, "side": "buy",
              "timestamp": round(time.time() * 1000)}])

    @property
    def position(self):
        return self.strategy.position(self.strategy.symbols[0])


def play(script, exchange=None, does=None, *, session=None, **options):
    """Run `script(session)` in a loop with a clock that jumps. Returns the session,
    which can be given to play another script with the same broker."""
    loop = JumpingClock()
    complaints = []
    loop.set_exception_handler(lambda _, context: complaints.append(context))
    session = session or Session(exchange or Exchange(), does or {}, **options)

    async def go():
        await session.start()
        await script(session)
        if not session.exchange.closed:
            await session.broker.close()
        left = asyncio.all_tasks() - {asyncio.current_task(), session.run}
        assert not left, f"still running: {left}"

    try:
        loop.run_until_complete(go())
        assert complaints == [], "the loop has something to say"
    finally:
        left = asyncio.all_tasks(loop)
        for task in left:
            task.cancel()
        if left:
            loop.run_until_complete(asyncio.wait(left))
        loop.close()
    return session


def now():
    return asyncio.get_running_loop().time()


def sent(exchange):
    return [(c[0], *c[3:6]) if c[0] == "create" else c[:2] for c in exchange.calls
            if c[0] in ("create", "cancel", "edit")]


async def stop_as_ctrl_c_does(s):
    await s.cancel_run()
    await s.broker.close()


# ── on_stop ──────────────────────────────────────────────────────────


def test_a_position_is_closed_and_orders_are_cancelled_in_on_stop():
    def leave(s):
        s.cancel_all_orders()
        s.market_sell(1.0)

    async def script(s):
        s.trade()
        await asyncio.sleep(1)
        assert s.position == 1.0
        await stop_as_ctrl_c_does(s)

    x = Exchange()
    s = play(script, x, {"on_trade": lambda s: (s.market_buy(1.0), s.limit_sell(110.0, 1.0)),
                         "on_stop": leave})
    assert sent(x) == [("create", "market", "buy", 1.0), ("create", "limit", "sell", 1.0),
                       ("cancel", "101"), ("create", "market", "sell", 1.0)]
    assert x.orders["101"]["status"] == "canceled" and x.orders["102"]["status"] == "closed"
    assert s.position == 0.0
    assert [status for _, status, *_ in s.strategy.heard][-2:] == ["CANCELED", "FILLED"]
    assert s.errors == []
    assert [running for _, running in x.closed] == [0]


@pytest.mark.parametrize("count", [0, 1, 20])
def test_the_connection_is_closed_as_soon_as_the_last_order_is_answered(count):
    async def script(s):
        await stop_as_ctrl_c_does(s)

    x = Exchange(latency=0.5)
    s = play(script, x, {"on_stop": lambda s: [s.limit_sell(110.0, 1.0) for _ in range(count)]})
    assert len(x.orders) == count
    assert [status for _, status, *_ in s.strategy.heard] == ["ACCEPTED"] * count
    assert x.closed == [(pytest.approx(0.51 if count else 0.01), 0)]
    assert s.errors == []


def test_an_order_under_way_when_the_broker_stops_gets_its_answer():
    async def script(s):
        order = s.strategy.market_buy(1.0)
        await asyncio.sleep(0.05)
        await stop_as_ctrl_c_does(s)
        assert s.strategy.heard == [(order, "FILLED", 1.0, 100.0)]

    s = play(script)
    assert s.position == 1.0 and s.errors == []


def test_on_stop_does_not_wait_for_an_answer():
    called = []

    async def script(s):
        s.strategy.market_buy(1.0)
        await asyncio.sleep(0.05)
        await stop_as_ctrl_c_does(s)

    s = play(script, Exchange(latency=5), {"on_stop": lambda s: called.append(now())})
    assert called == [pytest.approx(0.06)] and s.exchange.closed == [(pytest.approx(5.01), 0)]


def test_an_order_cancelled_before_it_is_placed_is_cancelled_when_it_is():
    """The cancel goes out with the answer that brings the id of the order."""
    def leave(s):
        order = s.limit_sell(110.0, 1.0)
        s.cancel_order(order)
        return order

    async def script(s):
        await stop_as_ctrl_c_does(s)

    s = play(script, does={"on_stop": leave})
    assert sent(s.exchange) == [("create", "limit", "sell", 1.0), ("cancel", "100")]
    assert [status for _, status in s.strategy.heard] == ["ACCEPTED", "CANCELED"]
    assert s.errors == [] and s.exchange.closed == [(pytest.approx(0.21), 0)]


@pytest.mark.parametrize("when", ["right before the stop", "in on_stop"])
def test_an_order_placed_by_another_thread_is_sent(when):
    def buy(s):
        thread = threading.Thread(target=s.market_buy, args=(1.0,))
        thread.start()
        thread.join()

    async def script(s):
        # It refuses a call that only its own thread may make.
        asyncio.get_running_loop().set_debug(True)
        if when == "right before the stop":
            buy(s.strategy)
        await s.broker.close()

    s = play(script, does={"on_stop": buy} if when == "in on_stop" else {})
    assert sent(s.exchange) == [("create", "market", "buy", 1.0)]
    assert s.position == 1.0 and s.errors == []


def test_an_edit_that_waits_for_its_turn_is_sent():
    def leave(s):
        s.modify_order(s.ids[0], 111.0, 1.0)
        s.modify_order(s.ids[0], 112.0, 1.0)

    async def script(s):
        s.trade()
        await asyncio.sleep(1)
        # It is sent before the strategy is stopped, and the second one waits.
        leave(s.strategy)
        await asyncio.sleep(0)
        await stop_as_ctrl_c_does(s)

    x = Exchange()
    s = play(script, x, {"on_trade": lambda s: s.limit_sell(110.0, 1.0)})
    assert x.orders["100"]["price"] == 112.0 and s.errors == []


@pytest.mark.parametrize("fails", ["in on_stop", "in the block"])
def test_an_exception_takes_nothing_away(fails):
    def leave(s):
        s.market_sell(1.0)
        if fails == "in on_stop":
            raise ValueError("from on_stop")

    async def script(s):
        await s.cancel_run()
        if fails == "in on_stop":
            await s.broker.close()
            return
        with pytest.raises(KeyError, match="in the block"):
            async with s.broker:
                raise KeyError("in the block")

    s = play(script, does={"on_stop": leave})
    assert sent(s.exchange) == [("create", "market", "sell", 1.0)]
    assert s.position == -1.0 and s.exchange.closed == [(pytest.approx(0.11), 0)]


def test_an_error_of_the_runner_does_not_keep_the_connection_open():
    class Failing:
        def __init__(self, runner):
            self.runner = runner

        def __getattr__(self, name):
            return getattr(self.runner, name)

        def stop(self):
            self.runner.stop()
            raise RuntimeError("from the runner")

    async def script(s):
        s.broker._runner = Failing(s.broker._runner)
        await stop_as_ctrl_c_does(s)

    s = play(script, does={"on_stop": lambda s: s.market_sell(1.0)})
    assert s.errors == [("runner.stop", "RuntimeError: from the runner")]
    assert s.position == -1.0 and s.exchange.closed == [(pytest.approx(0.11), 0)]


# ── no answer ────────────────────────────────────────────────────────


def cut_short(what, sym=BTC):
    return (sym, f"RuntimeError: {what} was cut short before the exchange answered: it is not "
                 "known whether it has taken effect")


@pytest.mark.parametrize("options, seconds", [({}, 10.0), ({"close_timeout": 3}, 3.0),
                                              ({"close_timeout": 0}, 0.0)])
def test_an_exchange_that_is_silent_is_not_waited_for_forever(options, seconds):
    def leave(s):
        s.cancel_order(s.ids[0])
        return [s.market_sell(1.0), s.limit_buy(90.0, 1.0)]

    async def script(s):
        s.trade()
        await asyncio.sleep(1)
        s.exchange.latency = NEVER
        start = now()
        await stop_as_ctrl_c_does(s)
        assert now() - start == pytest.approx(seconds)

    s = play(script, does={"on_trade": lambda s: s.limit_sell(110.0, 1.0), "on_stop": leave},
             **options)
    sell, buy = s.strategy.ids[1]
    assert sorted(s.errors) == sorted([
        cut_short(f"CANCEL of order {s.strategy.ids[0]}", "?"), cut_short(f"MARKET order {sell}"),
        cut_short(f"LIMIT order {buy}")])
    assert [running for _, running in s.exchange.closed] == [0]


def test_orders_cut_short_by_the_end_of_the_program_are_told_of():
    """The loop ends, and nobody has called close()."""
    loop = JumpingClock()
    s = Session(Exchange(latency=NEVER), {"on_trade": lambda s: s.market_buy(1.0)})

    async def go():
        await s.start()
        s.trade()
        await asyncio.sleep(1)

    try:
        loop.run_until_complete(go())
        left = asyncio.all_tasks(loop)
        for task in left:
            task.cancel()
        loop.run_until_complete(asyncio.wait(left))
    finally:
        loop.close()
    assert s.errors == [cut_short(f"MARKET order {s.strategy.ids[0]}")]


def test_a_second_ctrl_c_closes_the_connection_at_once():
    async def script(s):
        await s.cancel_run()
        closing = asyncio.create_task(s.broker.close())
        await asyncio.sleep(2)
        assert s.exchange.closed == []
        closing.cancel()
        with pytest.raises(asyncio.CancelledError):
            await closing
        assert s.exchange.closed == [(pytest.approx(2.01), 0)]

    s = play(script, Exchange(latency=NEVER), {"on_stop": lambda s: s.market_sell(1.0)})
    assert s.errors == [cut_short(f"MARKET order {s.strategy.ids[0]}")]


def test_the_cancel_of_an_order_that_had_to_be_searched_for_is_answered():
    async def script(s):
        s.exchange.loses = "the answer"
        order = s.strategy.limit_sell(110.0, 1.0)
        s.strategy.cancel_order(order)
        await asyncio.sleep(1.25)
        assert sent(s.exchange)[-1] == ("cancel", "100")
        assert s.strategy.heard == [(order, "ACCEPTED")]
        await s.broker.close()
        assert s.strategy.heard[1:] == [(order, "CANCELED")]

    s = play(script)
    assert s.errors == [(BTC, "RequestTimeout: POST timed out")]
    assert [running for _, running in s.exchange.closed] == [0]


def test_a_cancel_that_waited_for_its_order_is_told_of_when_cut_short():
    class Silent(Exchange):
        async def cancel_order(self, oid, sym=None, params=None):
            self.latency = NEVER
            return await super().cancel_order(oid, sym, params)

    def leave(s):
        order = s.limit_sell(110.0, 1.0)
        s.cancel_order(order)
        return order

    async def script(s):
        await stop_as_ctrl_c_does(s)

    s = play(script, Silent(), {"on_stop": leave})
    assert s.errors == [cut_short(f"CANCEL of order {s.strategy.ids[0]}")]


def test_a_lost_answer_is_not_searched_for_and_the_strategy_owner_hears_of_it():
    x = Exchange()
    x.loses = "the answer"

    async def script(s):
        await stop_as_ctrl_c_does(s)

    s = play(script, x, {"on_stop": lambda s: s.limit_sell(110.0, 1.0)})
    order = s.strategy.ids[0]
    assert s.errors == [
        (BTC, "RequestTimeout: POST timed out"),
        (BTC, f"RuntimeError: it is not known whether order {order} was placed (RequestTimeout: "
              "POST timed out), and the broker has stopped and does not look for it: it may be "
              "live")]
    assert x.listed == [] and s.strategy.heard == []


@pytest.mark.parametrize("value", [-1, float("nan")])
def test_close_timeout_is_checked(value):
    with pytest.raises(ValueError, match="close_timeout must be >= 0"):
        CcxtBroker("binance", close_timeout=value)


# ── the fill of a market order that the answer does not tell of ───────


@pytest.mark.parametrize("late, seconds", [(0, 0.2), (1, 0.55), (3, 2.25)])
@pytest.mark.parametrize("how", ["not_found", "still_open"])
def test_the_exchange_is_asked_for_the_fill_of_a_market_order(how, late, seconds):
    async def script(s):
        await s.cancel_run()
        start = now()
        await s.broker.close()
        assert now() - start == pytest.approx(seconds)

    x = Exchange(fill_market_at=None)
    setattr(x, how, late)
    s = play(script, x, {"on_stop": lambda s: s.market_sell(1.0)})
    assert [h[1:] for h in s.strategy.heard if h[1] == "FILLED"] == [("FILLED", 1.0, 100.0)]
    assert s.position == -1.0 and s.errors == []
    assert x.asked == late + 1


def test_the_exchange_is_asked_for_the_fills_of_all_market_orders_at_once():
    async def script(s):
        await stop_as_ctrl_c_does(s)

    x = Exchange(fill_market_at=None)
    s = play(script, x, {"on_stop": lambda s: [s.market_sell(1.0) for _ in range(3)]})
    assert s.position == -3.0 and s.errors == []
    assert x.asked == 3 and x.closed == [(pytest.approx(0.21), 0)]


def not_ended(order, ccxt_id):
    return (BTC, f"RuntimeError: market order {order} (ccxt order {ccxt_id}) was placed, and the "
                 "exchange has not told of its end before the broker closed: the position may "
                 "differ from the account's")


def test_a_market_order_that_does_not_end_is_told_of():
    async def script(s):
        await stop_as_ctrl_c_does(s)

    x = Exchange(fill_market_at=None)
    x.still_open = 1000
    s = play(script, x, {"on_stop": lambda s: s.market_sell(1.0)})
    assert s.errors == [not_ended(s.strategy.ids[0], "100")]
    assert x.closed == [(pytest.approx(10.01), 0)]
    assert x.asked < 10


def test_an_exchange_that_cannot_be_asked_is_not_waited_for():
    async def script(s):
        await stop_as_ctrl_c_does(s)

    x = Exchange(fill_market_at=None)
    x.has["fetchOrder"] = False
    s = play(script, x, {"on_stop": lambda s: s.market_sell(1.0)})
    assert s.errors == [not_ended(s.strategy.ids[0], "100")]
    assert x.asked == 0 and x.closed == [(pytest.approx(0.11), 0)]


def test_a_resting_order_is_left_on_the_book_and_not_asked_about():
    async def script(s):
        await stop_as_ctrl_c_does(s)

    s = play(script, does={"on_stop": lambda s: s.limit_sell(110.0, 1.0)})
    assert s.exchange.asked == 0 and s.errors == []
    assert s.exchange.orders["100"]["status"] == "open"


def test_no_orders_stream_is_opened_for_what_on_stop_sends():
    async def script(s):
        await stop_as_ctrl_c_does(s)

    s = play(script, does={"on_stop": lambda s: [s.market_sell(1.0), s.limit_sell(110.0, 1.0)]})
    assert s.exchange.watches == []


def test_no_orders_stream_is_opened_for_what_a_late_answer_makes_the_strategy_send():
    class SlowToLeave(Exchange):
        async def watch_trades(self, symbol):
            try:
                return await super().watch_trades(symbol)
            finally:
                await asyncio.sleep(0.2)

    async def script(s):
        s.strategy.market_buy(1.0, symbol=s.strategy.symbols[0])
        await asyncio.sleep(0.05)
        assert [symbol for symbol, *_ in s.exchange.watches] == [BTC]
        await s.broker.close()

    x = SlowToLeave(BTC, ETH)
    s = play(script, x, {
        "FILLED": lambda s: len(s.ids) or s.limit_sell(110.0, 1.0, symbol=s.symbols[1])})
    assert sent(x) == [("create", "market", "buy", 1.0), ("create", "limit", "sell", 1.0)]
    assert [symbol for symbol, *_ in x.watches] == [BTC] and s.errors == []


# ── after on_stop ────────────────────────────────────────────────────


AFTER = ("after on_stop the broker sends only what cannot add to a position: cancels and "
         "close_position()")


def test_after_on_stop_nothing_is_sent_that_may_add_to_a_position():
    """A strategy that quotes again when an order ends does not do it while the
    broker closes."""
    async def script(s):
        s.trade()
        await asyncio.sleep(1)
        await stop_as_ctrl_c_does(s)

    def again(s):
        return [s.limit_buy(99.0, 1.0), s.modify_order(s.ids[0], 98.0, 2.0)]

    x = Exchange()
    s = play(script, x, {"on_trade": lambda s: s.limit_buy(99.0, 1.0),
                         "on_stop": lambda s: s.cancel_all_orders(), "CANCELED": again})
    assert sent(x) == [("create", "limit", "buy", 1.0), ("cancel", "100")]
    first, again = s.strategy.ids[0], s.strategy.ids[-1][0]
    assert s.errors == [
        (BTC, f"RuntimeError: LIMIT order {again} was not sent: {AFTER}"),
        ("?", f"RuntimeError: MODIFY of order {first} was not sent: {AFTER}")]


def test_a_position_can_be_closed_once_the_stop_is_cancelled():
    """One step after another: on_stop cancels, CANCELED closes the position."""
    async def script(s):
        s.trade()
        await asyncio.sleep(1)
        await stop_as_ctrl_c_does(s)

    x = Exchange("BTC/USDT:USDT")
    s = play(script, x, {
        "on_trade": lambda s: (s.market_buy(1.0), s.limit_sell(110.0, 1.0)),
        "on_stop": lambda s: s.cancel_order(s.ids[0][1]),
        "CANCELED": lambda s: s.close_position()})
    assert sent(x)[-2:] == [("cancel", "101"), ("create", "market", "sell", 1.0)]
    assert s.position == 0.0 and s.errors == []


@pytest.mark.parametrize("cancel", [
    lambda s: s.cancel_order(s.ids[0]), lambda s: s.cancel_all_orders()], ids=["one", "all"])
def test_orders_can_be_cancelled_after_on_stop(cancel):
    async def script(s):
        s.trade()
        await asyncio.sleep(1)
        await stop_as_ctrl_c_does(s)

    x = Exchange()
    s = play(script, x, {"on_trade": lambda s: s.limit_sell(110.0, 1.0),
                         "on_stop": lambda s: s.market_sell(1.0), "FILLED": cancel})
    assert sent(x)[-1] == ("cancel", "100") and x.orders["100"]["status"] == "canceled"
    assert s.errors == []


def test_a_signal_to_close_the_position_is_sent_after_on_stop():
    class Close:
        order_type, side, symbol = "CLOSE_POSITION", "sell", None
        order_id, quantity, price, trigger_price = 77, 1.0, 0.0, 0.0
        reduce_only = post_only = False

    def close(s):
        Close.symbol = s.symbols[0]
        session[0].broker._on_signal(Close)

    session = []

    async def script(s):
        session.append(s)
        await stop_as_ctrl_c_does(s)

    x = Exchange("BTC/USDT:USDT")
    s = play(script, x, {"on_stop": lambda s: s.limit_sell(110.0, 1.0), "ACCEPTED": close})
    assert sent(x)[-1] == ("create", "market", "sell", 1.0) and s.errors == []


# ── close() and stop() ───────────────────────────────────────────────


@pytest.mark.parametrize("at_once", [False, True])
def test_close_twice(at_once):
    async def script(s):
        await s.cancel_run()
        if at_once:
            await asyncio.gather(s.broker.close(), s.broker.close())
        else:
            await s.broker.close()
            await s.broker.close()

    s = play(script, does={"on_stop": lambda s: s.market_sell(1.0)})
    assert s.strategy.called.count("on_stop") == 1
    assert s.position == -1.0 and s.errors == []
    assert [running for _, running in s.exchange.closed] == [0, 0]


def test_a_broker_that_was_closed_can_run_again_in_another_loop():
    async def script(s):
        await asyncio.sleep(1)
        await s.cancel_run()
        # Two at once, so that one of them waits for the other.
        await asyncio.gather(s.broker.close(), s.broker.close())

    x = Exchange()
    s = play(script, x, {"on_start": lambda s: s.limit_sell(110.0, 1.0)})
    watches = len(x.watches)
    x.closed.clear()
    # The queues of the streams belong to the loop that is over.
    x._queues.clear()
    x._subscriptions.clear()
    play(script, x, session=s)
    assert sent(x) == [("create", "limit", "sell", 1.0)] * 2
    assert [status for _, status in s.strategy.heard] == ["ACCEPTED"] * 2
    assert watches > 0 and len(x.watches) == 2 * watches
    assert len(x.closed) == 2 and s.errors == []


def test_close_without_run():
    x = Exchange()
    broker = CcxtBroker("binance", exchange=x)
    loop = JumpingClock()
    try:
        loop.run_until_complete(broker.close())
    finally:
        loop.close()
    assert x.closed == [(0.0, 0)]


def test_stop_alone_does_not_stop_the_strategies():
    async def script(s):
        order = s.strategy.market_buy(1.0)
        await asyncio.sleep(0.05)
        await s.broker.stop()
        assert now() == pytest.approx(0.06) and s.exchange.closed == []
        await asyncio.sleep(1)
        assert s.strategy.heard == [(order, "FILLED", 1.0, 100.0)]
        assert "on_stop" not in s.strategy.called
        await s.broker.close()

    assert play(script).errors == []


# ── on_start ─────────────────────────────────────────────────────────


def test_orders_of_on_start_are_sent_in_their_order():
    def begin(s):
        ids = [s.market_buy(1.0), s.limit_sell(110.0, 1.0)]
        s.cancel_order(ids[1])
        return ids

    async def script(s):
        await asyncio.sleep(1)

    s = play(script, does={"on_start": begin})
    assert sent(s.exchange) == [("create", "market", "buy", 1.0), ("create", "limit", "sell", 1.0),
                                ("cancel", "101")]
    buy, sell = s.strategy.ids[0]
    assert sorted(s.strategy.heard) == sorted([
        (buy, "FILLED", 1.0, 100.0), (sell, "ACCEPTED"), (sell, "CANCELED")])
    assert s.position == 1.0 and s.errors == []


def test_on_start_reads_the_position_of_the_account():
    """And an order it places is counted once: not in the position that is
    fetched and again when it is filled."""
    read = []

    class Account(Exchange):
        async def fetch_positions(self):
            await self._wait("positions")
            held = 2.0 + sum(o["filled"] for o in self.orders.values())
            return [{"symbol": BTC, "side": "long", "contracts": held, "entryPrice": 90.0}]

    async def script(s):
        await asyncio.sleep(1)

    s = play(script, Account(), {
        "on_start": lambda s: (read.append(s.position()), s.market_buy(1.0)),
        "on_initial_position": lambda s: read.append(s.position())}, reconcile=True)
    assert read == [2.0, 2.0]
    assert s.strategy.called[:2] == ["on_start", "on_initial_position"]
    assert s.position == 3.0 and s.errors == []


def test_every_position_is_told_of_and_an_exception_stops_nothing():
    class Account(Exchange):
        async def fetch_positions(self):
            return [{"symbol": sym, "side": side, "contracts": held, "entryPrice": 90.0}
                    for sym, side, held in ((BTC, "long", 2.0), (ETH, "long", 0.0),
                                            ("SOL/USDT", "short", 3.0))]

    told = []

    class Told(Trader):
        def on_initial_position(self, sym, qty, avg):
            told.append((sym, qty, avg))
            raise ValueError(f"about {sym}")

    async def script(s):
        s.trade()
        await asyncio.sleep(1)

    x = Account(BTC, ETH, "SOL/USDT")
    s = play(script, x, {"on_trade": lambda s: s.market_buy(1.0, symbol=s.symbols[0])},
             reconcile=True, trader=Told)
    assert told == [(BTC, 2.0, 90.0), ("SOL/USDT", 3.0, 90.0)]
    assert s.errors == [(BTC, f"ValueError: about {BTC}"),
                        ("SOL/USDT", "ValueError: about SOL/USDT")]
    assert [s.strategy.position(sym) for sym in s.strategy.symbols] == [3.0, 0.0, -3.0]


def test_positions_are_not_asked_for_without_reconcile():
    class Account(Exchange):
        async def fetch_positions(self):
            raise AssertionError("nobody has asked for this")

    async def script(s):
        await asyncio.sleep(1)

    s = play(script, Account(), {"on_start": lambda s: s.market_buy(1.0)})
    assert s.position == 1.0 and s.errors == []


def test_a_strategy_that_has_not_been_started_is_not_stopped():
    class Account(Exchange):
        async def fetch_positions(self):
            await self._wait("positions")

    async def script(s):
        assert s.broker.runner is None
        await stop_as_ctrl_c_does(s)

    s = play(script, Account(latency=5), {"on_start": lambda s: s.market_buy(1.0)}, reconcile=True)
    assert s.strategy.called == [] and s.exchange.calls == []
    assert s.exchange.closed == [(pytest.approx(0.01), 0)]


def test_nothing_is_started_after_the_broker_has_closed():
    class Account(Exchange):
        async def fetch_positions(self):
            await asyncio.sleep(5)
            return []

    async def script(s):
        await s.broker.close()
        await asyncio.sleep(20)
        assert s.run.cancelled() and s.broker.runner is None

    s = play(script, Account(), {"on_start": lambda s: s.market_buy(1.0)}, reconcile=True)
    assert s.strategy.called == [] and sent(s.exchange) == [] and s.errors == []


@pytest.mark.parametrize("error, told", [
    (NotSupported("no positions here"), []),
    (RequestTimeout("GET timed out"), [("positions", "RequestTimeout: GET timed out")])])
def test_the_strategies_start_when_positions_cannot_be_fetched(error, told):
    class Account(Exchange):
        async def fetch_positions(self):
            raise error

    async def script(s):
        await asyncio.sleep(1)

    s = play(script, Account(), {"on_start": lambda s: s.market_buy(1.0)}, reconcile=True)
    assert s.position == 1.0 and s.errors == told
