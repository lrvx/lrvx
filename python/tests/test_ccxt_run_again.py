"""stop(), and another run() after it.

The second run() made a new runner: on_start was called again, the strategy held
nothing, its orders got the numbers of the earlier ones, and the tasks of the run
before went on next to the new ones. What was filled in between was lost.
"""
from __future__ import annotations

import asyncio
import gc
import os
import sys
import time

import pytest

sys.path.insert(0, os.path.dirname(__file__))

import lrvx  # noqa: E402
from lrvx.ccxt import CcxtBroker  # noqa: E402
from support.fake_ccxt import RequestTimeout  # noqa: E402
from test_ccxt_initial_position import PERP, Account, legs, started  # noqa: E402
from test_ccxt_start_stop import (  # noqa: E402
    BTC, NEVER, Exchange, JumpingClock, Session, Trader, play, sent)

ETH_PERP = "ETH/USDT:USDT"


class Futures(Exchange):
    """A contract exchange. `positions` holds what the account has."""

    def __init__(self, *symbols, **options):
        super().__init__(*(symbols or (PERP,)), **options)
        # The arguments of every question about the positions.
        self.asked_positions = []
        # The symbols it tells of only when they are named.
        self.left_out = set()
        self.fail_positions = None
        # Called with no arguments before every answer.
        self.before_positions = lambda: None
        # Whether the question about one symbol is answered with all of them.
        self.tells_all = False
        # How long it takes to cancel a request.
        self.ends_in = 0.0

    async def _wait(self, call):
        try:
            await super()._wait(call)
        except asyncio.CancelledError:
            self.running += 1
            try:
                await asyncio.sleep(self.ends_in)
            finally:
                self.running -= 1
            raise

    async def edit_order(self, *order):
        answer = await super().edit_order(*order)
        await self._wait("edit")
        return answer

    async def fetch_positions(self, symbols=None):
        self.asked_positions.append(symbols)
        await self._wait("positions")
        if self.fail_positions:
            raise self.fail_positions
        self.before_positions()
        return [dict(p) for p in self.positions
                if (self.tells_all or p["symbol"] in symbols if symbols
                    else p["symbol"] not in self.left_out)]


async def end_with_cancel(s):
    await s.cancel_run()


async def end_with_stop(s):
    await s.broker.stop()
    with pytest.raises(asyncio.CancelledError):
        await s.run


each_end = pytest.mark.parametrize("end", [end_with_cancel, end_with_stop],
                                   ids=["cancelled", "stopped"])


async def again(s):
    """The same broker runs again, and has asked what it asks at the start."""
    await s.start()
    await asyncio.sleep(10)


def of(s):
    """The symbol and the text of every error."""
    return [(where, text.removeprefix("RuntimeError: ")) for where, text in s.errors]


def differs(held, there, sym=PERP):
    return (sym, f"the strategy holds {held} in {sym}, and binance has {there}. The position of "
                 f"the strategy is {there} now, and there is no on_fill for the difference")


def stays(held, there, sym=PERP):
    return (sym, f"the strategy holds {held} in {sym}, and binance has {there}. The position of "
                 "the strategy stays: it is not known what has become of some of its orders, and "
                 "their fills may still be reported")


# The same runner goes on.

@each_end
@pytest.mark.parametrize("reconcile", [True, False])
def test_the_strategy_goes_on_with_its_position_and_orders(end, reconcile):
    x = Futures()

    async def script(s):
        await asyncio.sleep(1)
        s.strategy.market_buy(1.0)
        resting = s.strategy.limit_buy(90.0, 1.0)
        await asyncio.sleep(1)
        x.positions = legs(("long", 1.0))
        runner = s.broker.runner
        await end(s)
        assert len(asyncio.all_tasks()) == 1
        assert s.position == 1.0

        s.strategy.heard.clear()
        await again(s)
        assert s.broker.runner is runner and s.position == 1.0
        new = s.strategy.limit_buy(80.0, 1.0)
        assert new > resting
        await asyncio.sleep(1)
        x.fill("101", 1.0, 90.0)
        s.strategy.cancel_order(new)
        s.trade()
        await asyncio.sleep(1)
        assert s.position == 2.0
        assert s.strategy.heard == [(new, "ACCEPTED"), (resting, "FILLED", 1.0, 90.0),
                                    (new, "CANCELED")]
        assert s.strategy.called.count("on_start") == 1
        assert s.strategy.called.count("on_trade") == 1
        assert "on_stop" not in s.strategy.called

    s = play(script, x, reconcile=reconcile)
    assert s.errors == []
    assert s.strategy.called.count("on_stop") == 1


def test_it_goes_on_in_another_event_loop():
    x = Futures()

    async def first(s):
        await asyncio.sleep(1)
        s.ids = [s.strategy.market_buy(1.0), s.strategy.limit_buy(90.0, 1.0)]
        await asyncio.sleep(1)
        await s.cancel_run()
        x.positions = legs(("long", 1.0))
        # So that play() leaves the broker open.
        x.closed.append(None)

    async def second(s):
        await asyncio.sleep(3)
        x.fill("101", 1.0, 90.0)
        await asyncio.sleep(1)
        assert s.position == 2.0
        assert s.strategy.heard[-1] == (s.ids[1], "FILLED", 1.0, 90.0)

    s = play(first, x, reconcile=True)
    x.closed.clear(), x._queues.clear(), x._subscriptions.clear()
    play(second, x, session=s)
    assert s.errors == [] and s.strategy.called.count("on_start") == 1


@pytest.mark.parametrize("then", ["run", "close"])
def test_an_event_loop_ends_with_an_order_under_way(then):
    """asyncio.run() cancels what is left. The next loop has nothing of it."""
    x = Futures()

    async def first(s):
        await asyncio.sleep(1)
        s.strategy.limit_buy(90.0, 1.0)
        await asyncio.sleep(1)
        await s.cancel_run()
        s.strategy.limit_buy(89.0, 1.0)
        await asyncio.sleep(1)
        left = asyncio.all_tasks() - {asyncio.current_task()}
        assert left
        for task in left:
            task.cancel()
        await asyncio.gather(*left, return_exceptions=True)
        x.closed.append(None)

    async def second(s):
        await asyncio.sleep(3)
        assert not s.run.done()
        x.fill("101", 1.0, 89.0)
        await asyncio.sleep(1)
        assert s.position == 1.0

    s = play(first, x, {"on_stop": lambda t: t.cancel_all_orders()})
    x.closed.clear(), x._queues.clear(), x._subscriptions.clear()
    if then == "run":
        play(second, x, session=s)
    else:
        loop = JumpingClock()
        loop.run_until_complete(s.broker.close())
        loop.close()
    assert {c[1] for c in sent(x) if c[0] == "cancel"} == (
        {"100"} if then == "run" else {"100", "101"})
    assert s.errors == []


def test_a_recorder_hears_the_runs_that_start_after_it_was_set():
    class Recorder(lrvx.MarketDataRecorderHook):
        def __init__(self):
            super().__init__()
            self.trades = 0

        def on_trade(self, *_):
            self.trades += 1

    one, two = Recorder(), Recorder()

    async def script(s):
        async def heard():
            s.trade()
            await asyncio.sleep(1)
            return one.trades, two.trades

        await asyncio.sleep(1)
        s.broker.set_market_data_recorder(one)
        assert await heard() == (0, 0)
        await s.cancel_run()
        await again(s)
        assert await heard() == (1, 0)
        s.broker.set_market_data_recorder(two)
        assert await heard() == (2, 0)
        await s.cancel_run()
        await again(s)
        assert await heard() == (2, 1)
        s.broker.set_market_data_recorder(None)
        assert await heard() == (2, 1)

    assert play(script, Futures()).errors == []


@pytest.mark.parametrize("exchange_id, streams", [("binance", 3), ("okx", 2)])
def test_the_orders_of_the_last_run_are_listened_to(exchange_id, streams):
    """OKX has one stream for the orders and one for the stops."""
    x = Futures(PERP, ETH_PERP, BTC)

    async def script(s):
        await asyncio.sleep(1)
        s.strategy.stop_limit("sell", 90.0, 89.0, 1.0)
        s.strategy.limit_buy(90.0, 1.0, symbol=s.strategy.symbols[1])
        await asyncio.sleep(1)
        x.loses = "the order"
        s.strategy.limit_buy(90.0, 1.0, symbol=s.strategy.symbols[2])
        await asyncio.sleep(1)
        opened = sorted(map(str, x.watches))
        await s.cancel_run()
        x.watches.clear()
        await again(s)
        assert sorted(map(str, x.watches)) == opened and len(opened) == streams

    play(script, x, exchange_id=exchange_id)


def test_an_order_that_is_filled_before_its_stream_is_open():
    """In the second run() as in the first."""
    x = Futures()

    async def script(s):
        await asyncio.sleep(1)
        for ccxt_id in ("100", "101"):
            x.latency = 1.0
            order = s.strategy.limit_buy(90.0, 1.0)
            await asyncio.sleep(0.5)
            x.fill_unseen(ccxt_id, 1.0, 90.0)
            x.latency = 0.1
            await asyncio.sleep(3)
            assert s.strategy.heard[-1] == (order, "FILLED", 1.0, 90.0)
            await s.cancel_run()
            await again(s)

    assert play(script, x).errors == []


def test_the_initial_position_is_told_once():
    x = Futures()
    x.positions = legs(("long", 2.0))

    async def script(s):
        await asyncio.sleep(1)
        await s.cancel_run()
        await again(s)
        assert s.position == 2.0
        assert s.strategy.called == ["on_start", "on_initial_position"]

    assert play(script, x, reconcile=True).errors == []


def test_a_run_without_streams_returns_and_another_goes_on():
    x = Futures()

    async def script(s):
        await asyncio.sleep(1)
        await s.cancel_run()
        await asyncio.wait_for(s.broker.run(streams=(), reconcile=False), 1)
        order = s.strategy.limit_buy(90.0, 1.0)
        await asyncio.sleep(1)
        await again(s)
        assert not s.run.done()
        x.fill("100", 1.0, 90.0)
        await asyncio.sleep(1)
        assert s.strategy.heard[-1] == (order, "FILLED", 1.0, 90.0)
        assert s.strategy.called.count("on_start") == 1

    assert play(script, x).errors == []


def test_stop_ends_what_it_was_called_for_and_nothing_else():
    """A run() that starts while the last one is still ending."""
    x = Futures()

    async def script(s):
        await asyncio.sleep(1)
        last = s.run
        await s.broker.stop()
        # The task of the last run() has had no turn yet.
        await s.start()
        await asyncio.sleep(3)
        assert last.cancelled() and not s.run.done()
        s.trade()
        await asyncio.sleep(1)
        assert s.strategy.called.count("on_trade") == 1

    assert play(script, x).errors == []


@pytest.mark.parametrize("end", ["stop", "cancel"])
def test_a_run_that_starts_while_the_last_one_is_ending_goes_on(end):
    """Nobody has waited for the last one."""
    x = Futures()

    async def script(s):
        await asyncio.sleep(1)
        last, stopping = s.run, None
        if end == "stop":
            stopping = asyncio.create_task(s.broker.stop())
        else:
            last.cancel()
        while True:
            await asyncio.sleep(0)
            s.run = asyncio.create_task(s.broker.run(streams=("trades",), reconcile=False))
            await asyncio.sleep(0)
            if not s.run.done():
                break
            assert "before the last run()" in str(s.run.exception())
        await asyncio.sleep(3)
        assert last.cancelled() and (stopping is None or stopping.done())
        assert not s.run.done()
        s.trade()
        await asyncio.sleep(1)
        assert s.strategy.called == ["on_start", "on_trade"]

    assert play(script, x).errors == []


def test_a_run_that_is_stopped_at_once_does_not_start():
    """It still ends what an order sent between the two has started."""
    x = Futures()

    async def script(s):
        await asyncio.sleep(1)
        await s.cancel_run()
        s.strategy.limit_buy(90.0, 1.0)
        await asyncio.sleep(1)
        assert len(asyncio.all_tasks()) > 1
        s.run = asyncio.create_task(s.broker.run(streams=("trades",), reconcile=False))
        await asyncio.sleep(0)
        await s.broker.stop()
        await asyncio.sleep(1)
        assert s.run.cancelled() and len(asyncio.all_tasks()) == 1

    assert play(script, x).errors == []


@pytest.mark.parametrize("end", ["stop", "close"])
@pytest.mark.parametrize("reconcile", [True, False])
def test_a_run_that_is_ended_before_it_starts_anything(end, reconcile):
    """It is still ending the stream of an order that was sent between the two."""
    x = Futures()

    async def script(s):
        await asyncio.sleep(1)
        await s.cancel_run()
        s.strategy.market_buy(1.0)
        s.strategy.limit_buy(90.0, 1.0)
        await asyncio.sleep(1)
        x.asked_positions.clear()
        s.run = asyncio.create_task(s.broker.run(streams=("trades",), reconcile=reconcile))
        await asyncio.sleep(0)
        await (s.broker.stop() if end == "stop" else s.broker.close())
        assert s.run.cancelled() and x.asked_positions == []
        s.trade()
        await asyncio.sleep(1)
        assert "on_trade" not in s.strategy.called
        if end == "close":
            # A strategy that has stopped opens nothing.
            assert s.position == 0.0 and sent(x)[-1][:4] == ("create", "market", "sell", 1.0)
            [(_, text)] = s.errors
            assert "was not sent: after on_stop the broker sends only" in text

    def after_stop(t):
        if "on_stop" in t.called:
            t.market_buy(3.0)

    play(script, x, {"on_stop": lambda t: t.market_sell(1.0), "FILLED": after_stop})


@pytest.mark.parametrize("turns", range(1, 20))
def test_a_run_ends_at_any_moment_of_its_start(turns):
    x = Futures(latency=0.0)

    async def script(s):
        await asyncio.sleep(1)
        await s.cancel_run()
        s.run = asyncio.create_task(s.broker.run(streams=("trades",)))
        for _ in range(turns):
            await asyncio.sleep(0)
        await s.broker.stop()
        for _ in range(3):
            await asyncio.sleep(0)
        assert s.run.cancelled() and len(asyncio.all_tasks()) == 1

    assert play(script, x).errors == []


@pytest.mark.parametrize("asks", ["about an order", "for a lost order"])
def test_stop_waits_for_the_end_of_every_request(asks):
    x = Futures()

    async def script(s):
        await asyncio.sleep(1)
        if asks == "for a lost order":
            x.loses = "the order"
        s.strategy.limit_buy(90.0, 1.0)
        while not (x.listed if x.loses else x.asked):
            await asyncio.sleep(0.01)
        assert x.running == 1
        x.ends_in = 0.5
        await s.broker.stop()
        assert x.running == 0

    play(script, x)


def test_a_stream_that_has_failed_is_ended_without_a_complaint():
    """Nothing else is running any more."""
    x = Futures()

    async def script(s):
        await asyncio.sleep(1)
        await s.cancel_run()
        s.strategy.limit_buy(90.0, 1.0)
        await asyncio.sleep(1)
        x._send_orders([{"id": "100", "symbol": PERP, "filled": "some"}])
        await asyncio.sleep(1)
        assert len(asyncio.all_tasks()) == 1
        await s.broker.close()
        gc.collect()

    assert play(script, x).errors == []


def test_two_closes_at_once_stop_the_strategy_once():
    """The second one does not take the connection from the first."""
    x = Futures()

    async def script(s):
        await asyncio.sleep(1)
        s.strategy.market_buy(1.0)
        await asyncio.sleep(1)
        await asyncio.gather(s.broker.close(), s.broker.close())
        assert s.strategy.called.count("on_stop") == 1 and s.position == 0.0
        assert all(running == 0 for _, running in x.closed)

    assert play(script, x, {"on_stop": lambda t: t.market_sell(1.0)}).errors == []


def test_a_close_that_is_cancelled_ends_nothing_of_another():
    x = Futures()

    async def script(s):
        await asyncio.sleep(1)
        s.strategy.market_buy(1.0)
        await asyncio.sleep(1)
        x.latency = 2.0
        first = asyncio.create_task(s.broker.close())
        await asyncio.sleep(0.01)
        with pytest.raises(asyncio.TimeoutError):
            await asyncio.wait_for(s.broker.close(), 1)
        assert x.closed == [] and not first.done()
        await first
        assert s.position == 0.0

    assert play(script, x, {"on_stop": lambda t: t.market_sell(1.0)}).errors == []


def test_stop_before_run_and_twice():
    async def script(s):
        await asyncio.sleep(1)
        await asyncio.gather(s.broker.stop(), s.broker.stop())
        await s.broker.stop()
        await again(s)
        assert not s.run.done()

    assert play(script, Futures()).errors == []


def test_two_runs_at_once_are_refused():
    async def script(s):
        await asyncio.sleep(1)
        for _ in range(2):
            with pytest.raises(RuntimeError, match=r"run\(\) was called before the last run\(\) or "
                                                   r"close\(\) has ended"):
                await s.broker.run(streams=("trades",), reconcile=False)
        assert not s.run.done()
        s.trade()
        await asyncio.sleep(1)
        assert s.strategy.called == ["on_start", "on_trade"]

    assert play(script, Futures()).errors == []


def test_a_run_while_the_broker_closes_is_refused():
    async def script(s):
        await asyncio.sleep(1)
        s.strategy.market_buy(1.0)
        closing = asyncio.ensure_future(s.broker.close())
        await asyncio.sleep(0.01)
        with pytest.raises(RuntimeError, match="before the last"):
            await s.broker.run(streams=("trades",), reconcile=False)
        await closing

    s = play(script, Futures())
    assert s.errors == [] and s.position == 1.0


def test_one_task_that_fails_ends_the_others():
    """on_error raises: so does run(), and nothing goes on without it."""
    x = Futures(PERP, ETH_PERP)
    x.watched = []

    async def watch_trades(symbol):
        x.watched.append(symbol)
        await asyncio.sleep(1 if symbol == PERP else NEVER)
        raise RequestTimeout("no trades")

    x.watch_trades = watch_trades

    def refuse(where, error):
        raise KeyError(where)

    async def script(s):
        s.broker.on_error = refuse
        with pytest.raises(KeyError):
            await s.run
        assert asyncio.all_tasks() == {asyncio.current_task()}
        s.broker.on_error = lambda *_: None
        await again(s)
        assert x.watched[:4] == [PERP, ETH_PERP] * 2 and not s.run.done()

    play(script, x)


@pytest.mark.parametrize("end", ["stop", "close"])
@pytest.mark.parametrize("first", [True, False], ids=["first run", "second run"])
def test_a_run_that_waits_for_the_positions_ends_too(end, first):
    x = Futures(latency=5.0)

    async def script(s):
        if not first:
            await asyncio.sleep(20)
            await s.cancel_run()
            await s.start()
        await asyncio.sleep(1)
        assert x.running == 1
        await asyncio.wait_for(getattr(s.broker, end)(), 1)
        with pytest.raises(asyncio.CancelledError):
            await s.run
        assert s.strategy.called == ([] if first else ["on_start"] + ["on_stop"] * (end == "close"))

    assert play(script, x, reconcile=True).errors == []


# What happened in between.

@each_end
@pytest.mark.parametrize("size", [1.0, 0.25])
def test_a_fill_that_was_missed_is_reported_once(end, size):
    x = Futures()

    async def script(s):
        await asyncio.sleep(1)
        order = s.strategy.limit_buy(90.0, 1.0)
        await asyncio.sleep(1)
        await end(s)
        x.fill_unseen("100", size, 90.0)
        x.positions = legs(("long", size))
        await again(s)
        x.push("100")
        await asyncio.sleep(1)
        status = "FILLED" if size == 1.0 else "PARTIALLY_FILLED"
        assert s.strategy.heard == [(order, "ACCEPTED"), (order, status, size, 90.0)]
        assert s.position == size

    assert play(script, x, reconcile=True).errors == []


def test_a_fill_that_somebody_has_undone_is_reported_too():
    x = Futures()

    async def script(s):
        await asyncio.sleep(1)
        order = s.strategy.limit_buy(90.0, 1.0)
        await asyncio.sleep(1)
        await s.cancel_run()
        x.fill_unseen("100", 1.0, 90.0)
        x.positions = []
        x.asked_positions.clear()
        await again(s)
        assert s.strategy.heard[-1] == (order, "FILLED", 1.0, 90.0)
        assert s.position == 0.0 and x.asked_positions == [None, [PERP]] * 6

    assert of(play(script, x, reconcile=True)) == [differs("1", "0")]


def test_a_fill_while_the_positions_are_asked_for_is_reported_once():
    x = Futures()

    async def script(s):
        await asyncio.sleep(1)
        order = s.strategy.limit_buy(90.0, 1.0)
        await asyncio.sleep(1)
        await s.cancel_run()

        def fill():
            x.before_positions = lambda: None
            x.fill_unseen("100", 1.0, 90.0)
            x.positions = legs(("long", 1.0))

        x.before_positions = fill
        await again(s)
        assert s.strategy.heard == [(order, "ACCEPTED"), (order, "FILLED", 1.0, 90.0)]
        assert s.position == 1.0
        assert len(x.asked_positions) == 3

    assert play(script, x, reconcile=True).errors == []


@pytest.mark.parametrize("late", ["order", "position"])
def test_an_exchange_tells_of_a_fill_in_one_place_first(late):
    """It is counted once, and nobody else has traded."""
    x = Futures()

    async def script(s):
        await asyncio.sleep(1)
        order = s.strategy.limit_buy(90.0, 1.0)
        await asyncio.sleep(1)
        await s.cancel_run()
        if late == "order":
            x.positions = legs(("long", 1.0))
        else:
            x.fill_unseen("100", 1.0, 90.0)
        await s.start()
        await asyncio.sleep(3)
        if late == "order":
            x.fill_unseen("100", 1.0, 90.0)
        else:
            x.positions = legs(("long", 1.0))
        await asyncio.sleep(5)
        x.push("100")
        await asyncio.sleep(1)
        assert s.strategy.heard == [(order, "ACCEPTED"), (order, "FILLED", 1.0, 90.0)]
        assert s.position == 1.0

    assert play(script, x, reconcile=True).errors == []


def test_an_open_order_does_not_hide_that_the_position_was_closed():
    x = Futures()

    async def script(s):
        await asyncio.sleep(1)
        s.strategy.market_buy(1.0)
        s.strategy.limit_sell(110.0, 1.0)
        await asyncio.sleep(1)
        await s.cancel_run()
        x.positions = []
        await again(s)
        assert s.position == 0.0

    assert of(play(script, x, reconcile=True)) == [differs("1", "0")]


@pytest.mark.parametrize("others", [0.0, 5.0])
def test_fills_that_go_on_do_not_hold_up_the_start(others):
    """`others` is what somebody else has bought."""
    x = Futures()

    async def script(s):
        await asyncio.sleep(1)
        s.strategy.limit_buy(90.0, 100.0)
        await asyncio.sleep(1)
        await s.cancel_run()

        def fill():
            x.fill_unseen("100", 1.0, 90.0)
            x.positions = legs(("long", x.orders["100"]["filled"] + others))

        x.before_positions = fill
        await again(s)
        assert s.position == 6.0 and len(x.asked_positions) == 7
        s.trade()
        await asyncio.sleep(1)
        assert s.strategy.called.count("on_trade") == 1

    assert of(play(script, x, reconcile=True)) == ([stays("6", "11")] if others else [])


@pytest.mark.parametrize("before, after, held, there, entry", [
    (legs(("long", 2.0)), [], "2", "0", None),
    (legs(("long", 2.0)), legs(("long", 0.0)), "2", "0", None),
    (legs(("long", 2.0)), legs(("short", 1.5), entryPrice=95.0), "2", "-1.5", 95.0),
    (legs(("long", 2.0)), legs(("long", 1.0)) + legs(("long", 2.0), entryPrice=120.0), "2", "3",
     110.0),
    (legs(("long", 2.0)), legs(("long", 3.0), entryPrice=None), "2", "3", 90.0),
    ([], legs(("long", 0.00000001), entryPrice=95.0), "0", "0.00000001", 95.0)])
def test_the_account_is_right(before, after, held, there, entry):
    x = Futures()
    x.positions = before

    async def script(s):
        await asyncio.sleep(1)
        await s.cancel_run()
        x.positions = after
        await again(s)
        assert s.position == float(there) and s.strategy.heard == []
        assert s.strategy.entry_price(s.strategy.symbols[0]) == entry

    s = play(script, x, reconcile=True)
    assert of(s) == [differs(held, there)]


def test_the_same_position_is_not_spoken_of():
    """A sum of fills is not a round number in floating point."""
    x = Futures()

    async def script(s):
        await asyncio.sleep(1)
        for size in (0.1, 0.2):
            s.strategy.market_buy(size)
        await asyncio.sleep(1)
        await s.cancel_run()
        x.positions = legs(("long", 0.3))
        await again(s)

    assert play(script, x, reconcile=True).errors == []


def test_it_may_be_in_parts():
    """0.1 and 0.2 are not 0.3 in floating point."""
    x = Futures()
    x.positions = legs(("long", 0.3))

    async def script(s):
        await asyncio.sleep(1)
        await s.cancel_run()
        x.positions = legs(("long", 0.1), ("long", 0.2))
        await again(s)
        assert s.position == 0.3

    assert play(script, x, reconcile=True).errors == []


def test_a_position_that_is_no_number_of_steps():
    """The exchange lets an order of 0.5 contracts reduce it, say."""
    x = Futures()
    x.positions = legs(("long", 1.5))
    x.steps = {PERP: (1.0, 0.1)}

    async def script(s):
        await asyncio.sleep(1)
        await s.cancel_run()
        await again(s)
        assert s.position == 1.5

    assert play(script, x, reconcile=True).errors == []


def test_without_reconcile_nothing_is_compared():
    x = Futures()

    async def script(s):
        await asyncio.sleep(1)
        s.strategy.market_buy(1.0)
        await asyncio.sleep(1)
        await s.cancel_run()
        await again(s)
        assert s.position == 1.0

    assert play(script, x).errors == [] and x.asked_positions == []


def test_while_a_fill_may_be_missing_the_position_stays():
    """The order cannot be asked about; its fill is told of later, once."""
    x = Futures()

    async def script(s):
        await asyncio.sleep(1)
        order = s.strategy.limit_buy(90.0, 1.0)
        await asyncio.sleep(1)
        await s.cancel_run()
        x.fill_unseen("100", 1.0, 90.0)
        x.positions = legs(("long", 1.0))
        x.fail_fetch = {"100"}
        await again(s)
        assert s.position == 0.0
        assert stays("0", "1") in of(s)
        x.push("100")
        await asyncio.sleep(1)
        assert s.position == 1.0 and s.strategy.heard[-1] == (order, "FILLED", 1.0, 90.0)

    play(script, x, reconcile=True)


@pytest.mark.parametrize("why", ["no order", "not this one", "is being placed", "is being changed"])
def test_an_order_that_the_exchange_is_not_asked_about(why):
    """Its fill may still come, and is not counted twice."""
    exchange_id = "bitget" if why == "not this one" else "binance"
    x = Futures()

    async def script(s):
        await asyncio.sleep(1)
        if why == "is being placed":
            x.latency = 20.0
            s.strategy.market_buy(1.0)
        elif why == "not this one":
            s.strategy.stop_limit("buy", 110.0, 111.0, 1.0)
        else:
            order = s.strategy.limit_buy(90.0, 1.0)
        await asyncio.sleep(0.5)
        if why == "is being changed":
            x.latency = 20.0
            s.strategy.modify_order(order, 91.0, 1.0)
            await asyncio.sleep(0.1)
        elif why == "no order":
            x.has["fetchOrder"] = False
        await s.cancel_run()
        x.latency = 0.1
        x.positions = legs(("long", 1.0))
        x.listed.clear()
        await again(s)
        assert s.position == 0.0
        assert [text for _, text in of(s)] == [
            stays("0", "1")[1].replace("binance", exchange_id)]
        if why == "is being placed":
            assert x.listed == []
            await asyncio.sleep(20)
            assert s.position == 1.0

    play(script, x, reconcile=True, exchange_id=exchange_id)


def test_an_order_that_the_exchange_has_forgotten_fills_no_more():
    x = Futures()

    async def script(s):
        await asyncio.sleep(1)
        s.strategy.limit_buy(90.0, 1.0)
        await asyncio.sleep(1)
        await s.cancel_run()
        x.positions = legs(("long", 1.0))
        x.not_found = 100
        await again(s)
        assert s.position == 1.0 and differs("0", "1") in of(s)

    play(script, x, reconcile=True)


def test_an_order_in_another_symbol_holds_up_nothing():
    x = Futures(PERP, ETH_PERP)
    x.positions = legs(("long", 1.0)) + legs(("long", 2.0), sym=ETH_PERP)

    async def script(s):
        await asyncio.sleep(1)
        s.strategy.limit_buy(90.0, 1.0, symbol=s.strategy.symbols[1])
        await asyncio.sleep(1)
        await s.cancel_run()
        x.positions = []
        x.fail_fetch = {"100"}
        await again(s)
        assert [s.strategy.position(sym) for sym in s.strategy.symbols] == [0.0, 2.0]
        assert differs("1", "0") in of(s) and stays("2", "0", ETH_PERP) in of(s)

    play(script, x, reconcile=True)


@pytest.mark.parametrize("arrives", [True, False])
def test_a_placement_whose_answer_was_lost(arrives):
    """run() was cancelled while the broker looked for the order."""
    x = Futures()

    async def script(s):
        await asyncio.sleep(1)
        x.loses = "the answer" if arrives else "the order"
        order = s.strategy.limit_buy(90.0, 1.0)
        x.fail_lists = {name: RequestTimeout("no list") for name in
                        ("fetchOpenOrders", "fetchCanceledAndClosedOrders")}
        await asyncio.sleep(0.5)
        await s.cancel_run()
        x.loses, x.fail_lists = None, {}
        if arrives:
            x.fill_unseen("100", 1.0, 90.0)
        x.positions = legs(("long", 1.0))
        s.errors.clear()
        await again(s)
        if arrives:
            assert s.strategy.heard[-1] == (order, "FILLED", 1.0, 90.0)
            assert s.position == 1.0 and s.errors == []
        else:
            # It was sent a moment ago, and the lists may be late.
            assert s.position == 0.0 and of(s) == [stays("0", "1")]

    play(script, x, reconcile=True)


def test_the_lists_that_fail_again_are_told_of():
    x = Futures()

    async def script(s):
        await asyncio.sleep(1)
        x.loses = "the order"
        x.fail_lists = {"fetchOpenOrders": RequestTimeout("no list")}
        s.strategy.limit_buy(90.0, 1.0)
        await asyncio.sleep(100)
        await s.cancel_run()
        x.positions = legs(("long", 1.0))
        s.errors.clear()
        await again(s)
        assert s.position == 0.0 and not s.run.done()
        assert set(s.errors) == {(PERP, "RequestTimeout: no list"), (PERP, "RuntimeError: " + stays(
            "0", "1")[1])}

    play(script, x, reconcile=True)


@pytest.mark.parametrize("age, alike, newer, known", [
    (100.0, 0, 0, True), (20.0, 0, 0, False), (100.0, 2, 0, False), (100.0, 0, 25, False)],
    ids=["old", "sent a moment ago", "two are like it", "a page of newer orders"])
def test_an_order_that_no_list_has_was_not_placed(monkeypatch, age, alike, newer, known):
    """Unless a list may be late or may not show it."""
    x = Futures()
    now = time.time
    later = 0.0
    monkeypatch.setattr(time, "time", lambda: now() + later)

    async def script(s):
        nonlocal later
        if alike:
            s.broker.order_params = lambda sym, sig: {"clientOrderId": "mine"}
        await asyncio.sleep(1)
        x.loses = "the order"
        s.strategy.limit_buy(90.0, 1.0)
        await asyncio.sleep(0.5)
        await s.cancel_run()
        for _ in range(alike):
            x.book(PERP, price=90.0)
        later = age
        for _ in range(newer):
            x.book(PERP, price=80.0)
        x.positions = legs(("long", 1.0))
        s.errors.clear()
        await again(s)
        [(_, text)] = of(s)
        assert ("The position of the strategy stays" in text) is not known
        assert s.position == (1.0 if known else 0.0)

    # Mexc is not sure to give back the name of an order.
    play(script, x, reconcile=True, exchange_id="mexc" if alike else "binance")


@pytest.mark.parametrize("first", ["the start", "the cancel"])
def test_a_lost_order_is_found_once(first):
    """cancel_all_orders() and the start look for it at the same time."""
    x = Futures()

    async def script(s):
        await asyncio.sleep(1)
        x.loses = "the answer"
        order = s.strategy.limit_buy(90.0, 1.0)
        x.fail_lists = {name: RequestTimeout("no list") for name in
                        ("fetchOpenOrders", "fetchCanceledAndClosedOrders")}
        await asyncio.sleep(0.5)
        await s.cancel_run()
        x.loses, x.fail_lists = None, {}
        s.errors.clear()
        if first == "the start":
            await s.start()
        s.strategy.cancel_all_orders()
        if first == "the cancel":
            await asyncio.sleep(0.05)
            await s.start()
            # The start finds it while its cancel is still on the way.
            await asyncio.sleep(0.03)
            x.latency = 1.0
            await asyncio.sleep(0.02)
            x.latency = 0.1
        await asyncio.sleep(3)
        assert s.strategy.heard == [(order, "ACCEPTED"), (order, "CANCELED")]
        assert [c for c in sent(x) if c[0] == "cancel"] == [("cancel", "100")]

    assert play(script, x, reconcile=True).errors == []


def test_no_list_is_asked_for_when_nothing_was_lost():
    x = Futures()

    async def script(s):
        await asyncio.sleep(1)
        s.strategy.limit_buy(90.0, 1.0)
        await asyncio.sleep(1)
        await s.cancel_run()
        x.listed.clear()
        await again(s)
        assert x.listed == []

    assert play(script, x, reconcile=True).errors == []


@pytest.mark.parametrize("long", [2.0, 3.0])
def test_both_a_long_and_a_short_do_not_stop_it(long):
    """Nor do they pass for the position when their sum is the same."""
    x = Futures()
    x.positions = legs(("long", 2.0))

    async def script(s):
        await asyncio.sleep(1)
        await s.cancel_run()
        x.positions = legs(("long", long), ("short", 1.0))
        await again(s)
        assert s.position == 2.0 and not s.run.done()

    assert of(play(script, x, reconcile=True)) == [
        (PERP, f"the strategy holds 2 in {PERP}, and binance has both a long position of {long:g} and a "
               "short one of 1. The position of the strategy stays")]


def test_nobody_knows_which_of_two_strategies_traded():
    x = Futures()

    async def script(s):
        await asyncio.sleep(1)
        s.strategy.market_buy(0.1), s.other.market_buy(0.2)
        await asyncio.sleep(1)
        await s.cancel_run()
        x.positions = legs(("long", 0.3))
        await again(s)
        assert s.errors == []
        await s.cancel_run()
        x.positions = legs(("long", 0.25))
        await again(s)
        sym = s.strategy.symbols[0]
        assert (s.position, s.other.position(sym)) == (0.1, 0.2)
        assert of(s) == [(PERP, (
            f"the 2 strategies in {PERP} hold 0.3 together, and binance has 0.25. Their positions "
            "stay: nobody says whose the difference is. Call broker.runner.correct_position("
            "strategy, symbol, position, avg_entry_price) for the one it belongs to"))]
        s.errors.clear()
        s.broker.runner.correct_position(s.other, sym, 0.15, 95.0)
        await s.cancel_run()
        await again(s)
        assert s.errors == [] and s.other.position(sym) == 0.15

    class Two(Trader):
        def __init__(self, symbols, **does):
            super().__init__(symbols, **does)
            session.other = Trader(symbols)
            session.broker.add_strategy(session.other)

    session = Session(x, {}, reconcile=True, trader=Two)
    play(script, x, session=session)


@pytest.mark.parametrize("tells_all", [False, True])
def test_a_symbol_that_the_exchange_leaves_out_is_asked_for(tells_all):
    """Bybit tells of the contracts margined in USDT unless a symbol is named."""
    x = Futures(PERP, ETH_PERP)
    x.tells_all = tells_all

    async def script(s):
        await asyncio.sleep(1)
        for sym in s.strategy.symbols:
            s.strategy.market_buy(1.0, symbol=sym)
        await asyncio.sleep(1)
        await s.cancel_run()
        x.positions, x.left_out = legs(("long", 1.0)) + legs(("long", 1.0), sym=ETH_PERP), {ETH_PERP}
        x.asked_positions.clear()
        await again(s)
        assert x.asked_positions == [None, [ETH_PERP]]
        assert [s.strategy.position(sym) for sym in s.strategy.symbols] == [1.0, 1.0]

    assert play(script, x, reconcile=True).errors == []


@pytest.mark.parametrize("fails", ["all", "the symbol"])
def test_the_position_stays_when_the_exchange_does_not_answer(fails):
    x = Futures()

    async def script(s):
        await asyncio.sleep(1)
        s.strategy.market_buy(1.0)
        await asyncio.sleep(1)
        await s.cancel_run()

        def fail():
            x.fail_positions = RequestTimeout("GET timed out")

        if fails == "all":
            fail()
        else:
            x.before_positions = fail
        await again(s)
        assert s.position == 1.0 and not s.run.done()

    assert play(script, x, reconcile=True).errors == [
        ("positions", "RequestTimeout: GET timed out")]


@pytest.mark.parametrize("fields", [{}, {"entryPrice": None, "notional": 2.0}])
def test_a_position_whose_size_ccxt_does_not_know(fields):
    """On Bitfinex and WhiteBIT."""
    x = Futures()
    x.positions = legs(("long", None), **fields)
    about = (f"binance has a position in {PERP}, and ccxt does not say how large it is: the "
             "position of the strategy ")

    async def script(s):
        await asyncio.sleep(1)
        assert of(s) == [(PERP, about + "starts at zero")] and s.position == 0.0
        s.errors.clear()
        s.strategy.market_buy(1.0)
        await asyncio.sleep(1)
        await s.cancel_run()
        await again(s)
        assert of(s) == [(PERP, about + "is not compared with it")] and s.position == 1.0

    play(script, x, reconcile=True)


def test_it_is_not_spoken_of_where_no_strategy_trades():
    x = Futures(PERP, ETH_PERP)
    x.positions = legs(("long", None), sym=ETH_PERP)
    assert play(started, x, reconcile=True, trader=lambda symbols: Trader(symbols[:1])).errors == []


@pytest.mark.parametrize("contracts, size", [(None, 2.0), (3.0, 3.0)])
def test_a_position_that_tells_an_amount(contracts, size):
    x = Futures()
    x.positions = legs(("long", contracts), amount=2.0)
    s = play(started, x, reconcile=True)
    assert s.position == size and s.errors == []


# Coins.

def test_the_coins_of_the_account_are_compared_if_they_are_the_position():
    x = Account({"BTC": {"total": 1.0}})
    x.steps = {BTC: (0.1, 0.01)}

    async def script(s):
        await asyncio.sleep(1)
        s.strategy.market_buy(0.5)
        await asyncio.sleep(1)
        await s.cancel_run()
        # The fee was taken in coins. What is left of a step is no difference.
        x.coins = {"BTC": {"total": 1.5004}}
        await again(s)
        assert s.position == 1.5 and s.errors == []
        await s.cancel_run()
        x.coins = {"BTC": {"total": 1.2}}
        entry, x.last = s.strategy.entry_price(s.strategy.symbols[0]), 150.0
        assert entry != 150.0
        await again(s)
        assert s.position == 1.2 and of(s) == [differs("1.5", "1.2", BTC)]
        assert s.strategy.entry_price(s.strategy.symbols[0]) == entry

    play(script, x, reconcile=True, spot_position="balance")


def test_coins_that_no_order_can_sell_are_no_difference():
    x = Account({"BTC": {"total": 0.0}})
    x.steps = {BTC: (0.1, 0.01)}

    async def script(s):
        await asyncio.sleep(1)
        s.strategy.limit_buy(90.0, 1.0)
        await asyncio.sleep(1)
        x.fill("100", 0.505, 90.0)
        await asyncio.sleep(1)
        await s.cancel_run()
        x.coins = {"BTC": {"total": 0.505}}
        await again(s)
        assert s.position == 0.505 and s.errors == []

    play(script, x, reconcile=True, spot_position="balance")


def test_coins_that_could_be_of_two_symbols_are_not_compared():
    x = Account({}, BTC, "BTC/USDC")

    async def script(s):
        await asyncio.sleep(1)
        s.strategy.market_buy(1.0)
        await asyncio.sleep(1)
        await s.cancel_run()
        x.coins = {"BTC": {"total": 1.0}}
        await again(s)
        assert s.position == 1.0 and s.errors == []

    play(script, x, reconcile=True, spot_position="balance")


def test_coins_that_are_worth_less_than_an_order_are_still_held():
    x = Account({"BTC": {"total": 1.0}}, cost=5.0)

    async def script(s):
        await asyncio.sleep(1)
        s.strategy.market_sell(0.99)
        await asyncio.sleep(1)
        await s.cancel_run()
        x.coins = {"BTC": {"total": 0.01}}
        await again(s)
        assert s.position == 0.01 and s.errors == []

    play(script, x, reconcile=True, spot_position="balance")


def test_coins_that_came_meanwhile_are_entered_at_the_last_price():
    x = Account({})

    async def script(s):
        await asyncio.sleep(1)
        await s.cancel_run()
        x.coins, x.last = {"BTC": {"total": 2.0}}, 150.0
        await again(s)
        assert (s.position, s.strategy.entry_price(s.strategy.symbols[0])) == (2.0, 150.0)
        assert of(s) == [differs("0", "2", BTC)]

    play(script, x, reconcile=True, spot_position="balance")


@pytest.mark.parametrize("mode", [None, "zero"])
def test_otherwise_they_are_not(mode, caplog):
    x = Account({"BTC": {"total": 1.0}})

    async def script(s):
        await asyncio.sleep(1)
        s.strategy.market_buy(0.5)
        await asyncio.sleep(1)
        await s.cancel_run()
        caplog.clear()
        await again(s)
        assert s.position == 0.5
        assert [r for r in caplog.records if "on the account" in r.getMessage()] == []

    assert play(script, x, reconcile=True, spot_position=mode).errors == []
    assert len(x.balances) == 1


def test_a_balance_that_cannot_be_read_leaves_the_position():
    x = Account({"BTC": {"total": 1.0}})

    async def script(s):
        await asyncio.sleep(1)
        await s.cancel_run()
        x.fail_balance = RequestTimeout("GET timed out")
        await again(s)
        assert s.position == 1.0

    assert play(script, x, reconcile=True, spot_position="balance").errors == [
        ("balance", f"RuntimeError: the position is not compared with the account in {BTC}, because "
                    "the balance is not known: RequestTimeout: GET timed out")]


# What belongs to the runner.

@pytest.mark.parametrize("reconcile", [True, False])
def test_a_strategy_that_cannot_be_attached_is_not_passed_over(reconcile):
    async def script():
        broker = CcxtBroker("binance", exchange=Futures())
        good = Trader([await broker.add_symbol(PERP)])
        broker.add_strategy(good)
        broker.add_strategy(object())
        for _ in range(2):
            with pytest.raises(TypeError):
                await asyncio.wait_for(broker.run(streams=("trades",), reconcile=reconcile), 5)
        assert good.called == []
        await broker.close()
        assert good.called == []

    asyncio.run(script())


def test_a_start_that_fails_half_way_starts_anew(monkeypatch):
    """The strategies that were started are stopped first, like by close()."""
    x = Futures()
    start = lrvx.Runner.start

    def fails(runner):
        start(runner)
        raise OSError("no space left")

    async def script(s):
        with pytest.raises(OSError):
            await s.run
        failed = s.broker.runner
        monkeypatch.undo()
        await again(s)
        assert s.broker.runner is not failed
        assert [c for c in s.strategy.called if c.startswith("on_")] == [
            "on_start", "on_stop", "on_start"]
        first, _, second = s.strategy.ids
        assert first == second
        assert [call[:2] for call in sent(x)] == [
            ("create", "limit"), ("cancel", "100"), ("create", "limit")]
        s.trade()
        await asyncio.sleep(1)
        assert s.strategy.called[-1] == "on_trade"

    monkeypatch.setattr(lrvx.Runner, "start", fails)
    assert play(script, x, {"on_start": lambda t: t.limit_buy(90.0, 1.0),
                            "on_stop": lambda t: t.cancel_all_orders()}).errors == []


def test_a_start_that_fails_after_close_starts_anew_too():
    async def script():
        broker = CcxtBroker("binance", exchange=Futures())
        good = Trader([await broker.add_symbol(PERP)])
        broker.add_strategy(good)
        run = asyncio.create_task(broker.run(streams=("trades",), reconcile=False))
        await asyncio.sleep(0.01)
        await broker.close()
        assert run.cancelled()
        broker.add_strategy(object())
        for _ in range(2):
            with pytest.raises(TypeError):
                await asyncio.wait_for(
                    broker.run(streams=("trades",), reconcile=False), 5)
        await broker.close()
        assert good.called == ["on_start", "on_stop"]

    asyncio.run(script())


@pytest.mark.parametrize("end", ["stop", "close"])
def test_a_run_that_is_ended_while_it_stops_what_the_last_one_has_started(end, monkeypatch):
    x = Futures(latency=5)
    start = lrvx.Runner.start

    def fails(runner):
        start(runner)
        raise OSError("no space left")

    async def script(s):
        with pytest.raises(OSError):
            await s.run
        monkeypatch.undo()
        await s.start()
        now = asyncio.get_running_loop().time()
        await getattr(s.broker, end)()
        assert asyncio.get_running_loop().time() - now < 1
        assert s.run.cancelled() and s.broker.runner is None
        await asyncio.sleep(20)
        assert s.strategy.called == ["on_start", "on_stop"]

    monkeypatch.setattr(lrvx.Runner, "start", fails)
    play(script, x, {"on_stop": lambda t: t.limit_sell(110.0, 1.0)})


def test_a_strategy_cannot_join_later():
    async def script(s):
        await asyncio.sleep(1)
        with pytest.raises(RuntimeError, match=r"Trader was added after run\(\) has started"):
            s.broker.add_strategy(Trader(s.strategy.symbols))
        await s.cancel_run()
        with pytest.raises(RuntimeError, match=r"call close\(\) first"):
            s.broker.add_strategy(Trader(s.strategy.symbols))

    x = Futures()
    s = play(script, x)
    late = Trader(s.strategy.symbols)
    s.broker.add_strategy(late)
    x.closed.clear(), x._queues.clear(), x._subscriptions.clear()

    async def both(s):
        await asyncio.sleep(1)
        assert late.called == ["on_start"] and s.strategy.called.count("on_start") == 2

    play(both, x, session=s)


def test_after_close_the_orders_are_numbered_anew():
    """A cancel does not go to the order that had the number before."""
    x = Futures()

    async def first(s):
        await asyncio.sleep(1)
        s.strategy.market_buy(1.0)
        s.ids = [s.strategy.limit_buy(90.0, 1.0), s.strategy.limit_buy(89.0, 1.0)]
        await asyncio.sleep(1)

    async def second(s):
        await asyncio.sleep(1)
        assert s.position == 0.0
        s.strategy.limit_buy(70.0, 1.0)
        assert s.strategy.limit_buy(80.0, 1.0) == s.ids[0]
        await asyncio.sleep(1)
        s.strategy.cancel_order(s.ids[0])
        await asyncio.sleep(1)
        # The third one has had no order yet.
        s.strategy.cancel_order(s.ids[1])
        await asyncio.sleep(1)
        assert [c for c in sent(x) if c[0] == "cancel"] == [("cancel", "104")]
        assert len(s.errors) == 1

    s = play(first, x)
    assert s.errors == []
    x.closed.clear(), x._queues.clear(), x._subscriptions.clear()
    play(second, x, session=s)
