"""What CcxtBroker asks an exchange about the stops it has there.

A stop that waits is cancelled, asked about and changed under its own id, with
the parameter that says where the exchange keeps it; one that has fired, as the
order it has sent. See test_ccxt_conditional_orders for the story they share.
"""
from __future__ import annotations

import dataclasses
import os
import sys

import pytest

sys.path.insert(0, os.path.dirname(__file__))

import lrvx.ccxt  # noqa: E402
import test_ccxt_unknown_placement as placement  # noqa: E402
from support.fake_ccxt import (  # noqa: E402
    ConditionalExchange, ExchangeError, NetworkError, OrderNotFound, can_be_asked, flag_of,
    has_stream_apart)
from test_ccxt_conditional_orders import (  # noqa: E402
    NAMES_THE_STOP, ORDERS, OTHER_SWAP, SENT, SPOT, STOP, STOP_MARKET, SWAP, Story, book_alike,
    cancels, exchanges_with, fires_and_is_filled, flag, is_filled, kucoin_spot, long_with, on,
    play, tell_that_a_stop_of_kucoin_fired, tell_that_it_fired)

CANCELS = {"cancel": lambda s, order: s.cancel_order(order),
           "cancel all": lambda s, order: s.cancel_all_orders()}
each_cancel = pytest.mark.parametrize("cancel", CANCELS.values(), ids=CANCELS)

# Where the same order goes on after the trigger, among the usual ones.
SAME_ORDER = [("bybit", SPOT), ("bybiteu", SPOT), ("bybitid", SPOT), ("kucoin", SPOT)]


def distinct(items):
    return [item for i, item in enumerate(items) if item not in items[:i]]


@pytest.mark.parametrize("symbol", [SPOT, SWAP])
@pytest.mark.parametrize("type_", [STOP_MARKET, "trailing_stop_market"])
def test_a_request_about_a_waiting_order_says_where_it_is(symbol, type_):
    """Cancels, and the questions after a break of the stream."""
    async def script(s, x):
        stop = await long_with(s, x, ORDERS[type_])
        x.drop_orders_stream()
        await s.later(10)
        s.problems()
        name = flag_of(x.exchange_id, symbol, type_)
        params = {name: True} if name else {}
        acknowledged = {"acknowledged": True} if x.exchange_id.startswith("bybit") else {}
        asks = can_be_asked(x.exchange_id, symbol, type_)
        seen[x.exchange_id, "question"] = (
            distinct(x.asked()), [("fetch", STOP, {**acknowledged, **params})] if asks else [])
        await s.act(lambda st: cancel(st, stop))
        seen[x.exchange_id, "cancel"] = x.asked(), [("cancel", STOP, params)]
        seen[x.exchange_id, "news"] = s.news(), [(stop, "CANCELED")]
        s.problems()

    for how, cancel in CANCELS.items():
        seen = {}
        for exchange_id in exchanges_with(symbol):
            play(script, exchange_id, symbol)
        wrong = {key: pair for key, pair in seen.items() if pair[0] != pair[1]}
        assert not wrong, f"{how}: {len(wrong)} of {len(seen)} (seen, wanted): {wrong}"


@pytest.mark.parametrize("symbol", [SPOT, SWAP])
def test_the_stream_of_conditional_orders_is_opened_with_the_first_of_them(symbol):
    """And earlier where the exchange would not answer whether one has triggered
    before that."""
    async def script(s, x):
        await s.buy(symbol=symbol)
        x.fill("100", 1.0, 99.0)
        await s.later(10)
        usual = list(x.watches)
        for type_ in (STOP_MARKET, "trailing_stop_market"):
            await s.send(ORDERS[type_])
        await s.later(10)
        apart = (*usual[0][:3], {**usual[0][3], "trigger": True})
        both = usual[:1] + [apart] * has_stream_apart(x.exchange_id, symbol)
        early = x.exchange_id in ("bitget", "blofin")
        seen[x.exchange_id] = (distinct(usual), distinct(x.watches)), (
            both if early else usual[:1], both)
        s.news()

    seen = {}
    for exchange_id in exchanges_with(symbol):
        play(script, exchange_id, symbol)
    wrong = {key: pair for key, pair in seen.items() if pair[0] != pair[1]}
    assert not wrong, f"{len(wrong)} of {len(seen)} (seen, wanted): {wrong}"


@on("binance", "okx", "gate", "htx", "blofin", "bitget")
@pytest.mark.parametrize("stops", [0, 1])
def test_the_usual_orders_cost_no_more_requests(exchange_id, stops):
    async def script(s, x):
        limit_sell = lambda st: st.limit_sell(110.0, 1.0)  # noqa: E731
        order = (await long_with(s, x, *[ORDERS[STOP_MARKET]] * stops, limit_sell))
        order, oid = (order[-1], "102") if stops else (order, "101")
        await s.act(lambda st: st.modify_order(order, 111.0, 1.0))
        x.fill(oid, 0.4, 111.0)
        await s.quiet()
        await s.act(lambda st: st.cancel_order(order))
        assert x.asked() == [("edit", oid, {}), ("cancel", oid, {})]
        assert s.news() == [(order, "PARTIALLY_FILLED", 0.4, 111.0), (order, "CANCELED")]
        assert s.position(SWAP) == 0.6
        x.drop_orders_stream()
        await s.later(10)
        s.problems()
        assert [r for r in x.asked() if r[1] != STOP or not stops] == (
            [("fetch", oid, {})] if x.speech.bare else [])

    play(script, exchange_id)


@each_cancel
@on("binance", "okx", "gate")
def test_a_cancel_sent_before_the_placement_is_answered_finds_the_stop(exchange_id, cancel):
    async def script(s, x):
        x.hold = {"create"}
        stop = await s.send(ORDERS[STOP_MARKET])
        await s.act(lambda st: cancel(st, stop))
        assert cancels(x) == []
        x.release("create")
        await s.quiet()
        assert cancels(x) == [("100", flag(x))]
        assert s.news()[-1:] == [(stop, "CANCELED")] and s.closed == [stop]

    play(script, exchange_id)


@each_cancel
@pytest.mark.parametrize("exchange_id, symbol", [
    *((name, SWAP) for name in ("binance", "okx", "gate", "htx", "bitget", "blofin", "weex")),
    ("okx", SPOT), ("gate", SPOT)])
def test_a_cancel_after_the_trigger_goes_to_the_order_that_was_sent(exchange_id, symbol, cancel):
    async def script(s, x):
        stop = await long_with(s, x)
        story = Story(x)
        story.fill(0.4, 95.0)
        await story.happen(s)
        x.asked()
        await s.act(lambda st: cancel(st, stop))
        assert x.asked() == [("cancel", SENT, {})]
        story.cancel()
        story.finish().tell(*story.words[-2:])
        await s.quiet()
        assert s.news() == [(stop, "TRIGGERED"), (stop, "PARTIALLY_FILLED", 0.4, 95.0),
                            (stop, "CANCELED")]
        assert s.position(symbol) == 0.6 and s.closed == [stop]

    play(script, exchange_id, symbol)


@each_cancel
@on("binance", "okx", "gate")
def test_a_cancel_finds_out_that_the_stop_has_fired(exchange_id, cancel):
    async def script(s, x):
        stop = await long_with(s, x)
        story = Story(x)
        await s.act(lambda st: cancel(st, stop))
        requests = x.asked()
        assert requests[:2] == [("cancel", STOP, flag(x)), ("fetch", STOP, flag(x))]
        assert [r for r in requests if r[0] == "cancel"][1:] == [("cancel", SENT, {})]
        story.tell()
        story.cancel()
        story.finish().tell(*story.words[2:])
        await s.quiet()
        assert s.news() == [(stop, "TRIGGERED"), (stop, "CANCELED")]
        assert s.position(SWAP) == 1.0 and s.closed == [stop]
        s.problems()

    play(script, exchange_id)


@each_cancel
@on("binance", "okx", "gate")
def test_a_cancel_that_comes_too_late_loses_no_fill(exchange_id, cancel):
    async def script(s, x):
        stop = await long_with(s, x)
        story = fires_and_is_filled(x)
        await s.act(lambda st: cancel(st, stop))
        assert cancels(x) in ([(STOP, flag(x))], [(STOP, flag(x)), (SENT, {})])
        story.tell()
        await s.later(10)
        is_filled(s, x, stop, triggered=False)
        s.problems()

    play(script, exchange_id)


@each_cancel
@pytest.mark.parametrize("exchange_id, symbol", SAME_ORDER)
def test_a_cancel_looks_once_among_the_usual_orders(exchange_id, symbol, cancel):
    async def script(s, x):
        stop = await long_with(s, x)
        x.fire(STOP)
        await s.act(lambda st: cancel(st, stop))
        assert cancels(x) == [(STOP, {"trigger": True}), (STOP, {})]
        assert s.news() == [(stop, "TRIGGERED"), (stop, "CANCELED")]
        assert s.closed == [stop]
        s.problems()

    play(script, exchange_id, symbol)


@each_cancel
@pytest.mark.parametrize("exchange_id, known", [("blofin", True), ("htx", False)])
@pytest.mark.parametrize("arrives", [True, False])
def test_a_cancel_waits_for_the_order_that_the_stop_has_sent(exchange_id, known, arrives, cancel):
    async def script(s, x):
        stop = await long_with(s, x)
        story = Story(x)
        if known:
            story.tell(story.words[0])
            await s.quiet()
        await s.act(lambda st: cancel(st, stop))
        assert cancels(x) == ([] if known else [(STOP, flag(x))])
        assert s.news() == [(stop, "TRIGGERED")] and s.closed == []
        if arrives:
            story.tell(story.words[-1])
            await s.quiet()
            assert cancels(x) == [(SENT, {})]
            assert s.news() == [(stop, "CANCELED")] and s.closed == [stop]
            s.problems()
        else:
            await s.later(60)
            assert any(STOP in text or str(stop) in text for _, text in s.problems())
            assert cancels(x) == [] and s.news() == [] and s.closed == []

    play(script, exchange_id)


@each_cancel
@kucoin_spot
@pytest.mark.parametrize("arrives", [True, False])
def test_a_cancel_waits_to_hear_what_id_a_stop_of_kucoin_goes_on_with(speech, arrives, cancel):
    async def script(s, x):
        stop = await long_with(s, x)
        order = x.fire(STOP)
        tell_that_a_stop_of_kucoin_fired(x)
        await s.quiet()
        await s.act(lambda st: cancel(st, stop))
        assert x.asked() == [] and s.news() == [(stop, "TRIGGERED")] and s.closed == []
        if arrives:
            x.tell(order)
            await s.quiet()
            assert cancels(x) == [(order, {})]
            assert s.news() == [(stop, "CANCELED")] and s.closed == [stop]
        else:
            await s.later(120)
            [(_, problem)] = s.problems()
            assert str(stop) in problem and "cancel has not been sent" in problem
            assert cancels(x) == [] and s.news() == [] and s.closed == []

    play(script, "kucoin", SPOT, speech=speech)


@each_cancel
@kucoin_spot
def test_a_cancel_of_a_stop_of_kucoin_finds_out_that_it_has_fired(speech, cancel):
    async def script(s, x):
        stop = await long_with(s, x)
        order = x.fire(STOP)
        x.hold = {"cancel"}
        await s.act(lambda st: cancel(st, stop))
        x.release("cancel")
        await s.quiet()
        tell_that_a_stop_of_kucoin_fired(x)  # while the second request is on its way
        await s.quiet()
        x.hold = set()
        x.release("cancel")
        await s.quiet()
        assert cancels(x) == [(STOP, {"trigger": True}), (STOP, {})]
        if order != STOP:
            assert s.news() == [(stop, "TRIGGERED")] and s.closed == []
            x.tell(order)
            await s.quiet()
            assert cancels(x) == [(order, {})]
        assert [e for e in s.news() if e[1] != "TRIGGERED"] == [(stop, "CANCELED")]
        x.tell(order)
        await s.later(60)
        assert cancels(x) == [] and s.news() == [] and s.closed == [stop]

    play(script, "kucoin", SPOT, speech=speech)


@each_cancel
@on("binance", "okx", "gate", "htx")
def test_a_stop_that_somebody_else_has_cancelled_is_over(exchange_id, cancel):
    async def script(s, x):
        stop = await long_with(s, x)
        x.waiting[STOP][1] = x.orders[STOP]["status"] = "canceled"
        await s.act(lambda st: cancel(st, stop))
        assert cancels(x) == [(STOP, flag(x))]
        assert s.news() == [(stop, "CANCELED")] and s.closed == [stop]
        s.problems()

    play(script, exchange_id)


@each_cancel
@pytest.mark.parametrize("exchange_id, answer", [
    ("bitget", {"status": None}), ("okx", {"status": "rejected"}), ("binance", None),
    ("blofin", None)])
def test_a_stop_that_was_not_cancelled_is_still_there(exchange_id, answer, cancel):
    async def script(s, x):
        stop = await long_with(s, x)
        if answer:
            x.empty_answers = [{**x.not_cancelled, **answer}]
        else:
            x.fail_cancel = {STOP}
        await s.act(lambda st: cancel(st, stop))
        assert cancels(x) == [(STOP, flag(x))]
        assert s.news() == [] and s.closed == [] and s.problems() != []
        x.fail_cancel = set()
        await s.act(lambda st: cancel(st, stop))
        assert cancels(x) == [(STOP, flag(x))]
        assert s.news() == [(stop, "CANCELED")] and s.closed == [stop]

    play(script, exchange_id)


@on("bitget", "blofin", "weex")
def test_a_cancel_that_does_not_find_the_stop_leaves_it_to_the_stream(exchange_id):
    async def script(s, x):
        stop = await long_with(s, x)
        story = fires_and_is_filled(x)
        await s.act(lambda st: st.cancel_order(stop))
        assert x.asked() == [("cancel", STOP, flag(x))]
        assert s.news() == [] and s.closed == [] and s.problems() != []
        await story.happen(s)
        is_filled(s, x, stop)
        s.problems()

    play(script, exchange_id)


@on("binance", "okx", "gate")
def test_cancel_all_finds_every_order_where_it_is(exchange_id):
    async def script(s, x):
        orders = await long_with(
            s, x, ORDERS[STOP_MARKET], lambda st: st.limit_sell(110.0, 1.0),
            ORDERS["trailing_stop_market"], ORDERS["stop_limit"])
        await Story(x, "104").happen(s)
        assert s.news() == [(orders[3], "TRIGGERED")]
        x.asked()
        await s.act(lambda st: st.cancel_all_orders())
        trailing = flag(x, "trailing_stop_market")
        assert sorted(cancels(x), key=str) == [
            ("101", flag(x)), ("102", {}), ("103", trailing), ("105", {})]
        assert sorted(s.news()) == [(order, "CANCELED") for order in orders]
        assert sorted(s.closed) == orders and s.position(SWAP) == 1.0

    play(script, exchange_id)


@on("binance", "okx", "gate", "htx")
def test_a_stop_that_fires_while_the_stream_is_down_is_found(exchange_id):
    async def script(s, x):
        stop = await long_with(s, x)
        x.drop_orders_stream()
        await s.quiet()
        story = Story(x)
        story.fill(0.4, 95.0)
        await s.later(10)
        assert {text for _, text in s.problems()} == {"ConnectionError: orders stream lost"}
        requests, found = x.asked(), exchange_id != "htx"
        assert requests[0] == ("fetch", STOP, flag(x))
        assert set(map(str, requests[1:])) - {str(requests[0])} == (
            {str(("fetch", SENT, {}))} if found else set())
        assert s.news() == [(stop, "TRIGGERED"), (stop, "PARTIALLY_FILLED", 0.4, 95.0)][:1 + found]
        story.fill(0.6, 94.0)
        story.finish().tell(*story.words[3:] if story.fires_aloud else story.words[2:])
        await s.quiet()
        if found:
            assert s.news() == [(stop, "FILLED", 0.6, 94.0)]
            assert s.position(SWAP) == 0 and s.closed == [stop]
        else:
            is_filled(s, x, stop, triggered=False)

    play(script, exchange_id)


@on("binance", "okx", "gate", "htx", "bitget", "blofin", "weex")
def test_a_question_after_the_trigger_is_about_the_order_that_was_sent(exchange_id):
    async def script(s, x):
        stop = await long_with(s, x)
        story = Story(x)
        await story.happen(s)
        x.drop_orders_stream()
        await s.quiet()
        x.asked()
        story.fill(0.4, 95.0)
        story.fill(0.6, 94.0)
        story.finish()
        await s.later(10)
        s.problems()
        assert distinct(x.asked()) == [("fetch", SENT, {})]
        is_filled(s, x, stop)

    play(script, exchange_id)


@on("binance", "okx", "gate")
def test_a_stop_that_is_over_before_the_stream_is_back_is_filled_at_its_price(exchange_id):
    async def script(s, x):
        stop = await long_with(s, x)
        x.drop_orders_stream()
        await s.quiet()
        story = fires_and_is_filled(x)
        await s.later(10)
        s.problems()
        is_filled(s, x, stop, triggered=False)
        story.tell()  # late, and no news

    play(script, exchange_id)


def show_a_stop_of_kucoin_that_has_fired(x, shown):
    """KuCoin does not say either whether a stop that has fired can still be asked
    about as a stop. ccxt has a word of its own for the status of such an answer."""
    ask = x.fetch_order

    async def fetch_order(oid, sym=None, params=None):
        if oid == STOP and params and x.waiting[STOP][1] != "live":
            x.requests.append(("fetch", oid, params))
            if not shown:
                raise OrderNotFound(oid)
            return {**x.orders[STOP], "status": "cancelled", "filled": None, "info": {
                "id": STOP, "stop": "loss", "status": "TRIGGERED"}}
        return await ask(oid, sym, params)

    x.fetch_order = fetch_order


@each_cancel
@pytest.mark.parametrize("exchange_id, symbol", SAME_ORDER)
def test_a_cancel_that_fails_among_the_usual_orders_is_told_of(exchange_id, symbol, cancel):
    async def script(s, x):
        stop = await long_with(s, x)
        x.fire(STOP)
        ask = x.cancel_order

        async def cancel_order(oid, sym=None, params=None):
            if not params:
                x.fail_cancel.add(oid)
            return await ask(oid, sym, params)

        x.cancel_order = cancel_order
        await s.act(lambda st: cancel(st, stop))
        assert x.asked() == [("cancel", STOP, {"trigger": True}), ("cancel", STOP, {})]
        assert "failed" in s.problems()[0][1] and s.news() == [] and s.closed == []

    play(script, exchange_id, symbol)


@each_cancel
@pytest.mark.parametrize("exchange_id, symbol, shown", [
    *((*order, False) for order in SAME_ORDER), ("kucoin", SPOT, True)])
def test_a_cancel_finds_a_filled_stop_among_the_usual_orders(exchange_id, symbol, shown, cancel):
    async def script(s, x):
        stop = await long_with(s, x)
        if exchange_id == "kucoin":
            show_a_stop_of_kucoin_that_has_fired(x, shown)
        story = fires_and_is_filled(x)
        await s.act(lambda st: cancel(st, stop))
        acknowledged = {"acknowledged": True} if exchange_id.startswith("bybit") else {}
        assert x.asked() == [("cancel", STOP, {"trigger": True}), ("cancel", STOP, {}),
                             ("fetch", STOP, {**acknowledged, "trigger": True}),
                             ("fetch", STOP, acknowledged)]
        is_filled(s, x, stop)
        assert {text for _, text in s.problems()} == {f"OrderNotFound: {STOP}"}
        story.tell()
        await s.later(5)
        assert s.news() == []

    play(script, exchange_id, symbol)


@kucoin_spot
@pytest.mark.parametrize("shown", [True, False])
def test_a_stop_of_kucoin_that_fires_while_the_stream_is_down_is_found(speech, shown):
    async def script(s, x):
        stop = await long_with(s, x)
        show_a_stop_of_kucoin_that_has_fired(x, shown)
        x.drop_orders_stream()
        await s.quiet()
        story = fires_and_is_filled(x)
        await s.later(10)
        assert distinct(x.asked()) == [("fetch", STOP, {"trigger": True}), ("fetch", STOP, {})]
        lost = {text for _, text in s.problems()} - {"ConnectionError: orders stream lost"}
        if x.speech.same_id:
            assert lost == set()
        else:
            # Nobody says that it has fired, or nobody says which order it has sent.
            assert lost == (set() if shown else {f"OrderNotFound: {STOP}"})
            assert s.news() == ([(stop, "TRIGGERED")] if shown else []) and s.closed == []
            story.tell(*story.words[-2:])
            await s.later(5)
            if not shown and not x.speech.same_name:
                # The error above is all that can be said: the order is anybody's.
                await s.later(60)
                assert {order for order, *_ in s.news()} == {0} and s.closed == []
                assert s.position(SPOT) == 1.0
                return
        is_filled(s, x, stop, triggered=False)

    play(script, "kucoin", SPOT, speech=speech)


@pytest.mark.parametrize("exchange_id, symbol", SAME_ORDER)
def test_a_question_looks_among_the_usual_orders_as_well(exchange_id, symbol):
    async def script(s, x):
        stop = await long_with(s, x)
        x.drop_orders_stream()
        await s.quiet()
        x.fire(STOP)
        x.fill_unseen(STOP, 1.0, 95.0)
        await s.later(10)
        s.problems()
        acknowledged = {"acknowledged": True} if exchange_id.startswith("bybit") else {}
        assert distinct(x.asked()) == [("fetch", STOP, {**acknowledged, "trigger": True}),
                                       ("fetch", STOP, acknowledged)]
        assert s.news() == [(stop, "TRIGGERED"), (stop, "FILLED", 1.0, 95.0)]
        assert s.position(symbol) == 0 and s.closed == [stop]

    play(script, exchange_id, symbol)


def broker_for(exchange_id):
    """Binance has no edit of a waiting order on contracts, so the broker refuses
    to modify one that it has placed by its own request."""
    return placement.OwnStops if exchange_id == "binance" else placement.OwnRequests


@pytest.mark.parametrize("exchange_id, type_, params", [
    ("binance", "stop_limit", {"stopPrice": 95.0}),
    ("okx", "conditional", {"stopLossPrice": 95.0, "newSlOrdPx": 93.0})])
def test_a_stop_limit_is_modified_as_a_limit_order_once_it_has_fired(exchange_id, type_, params):
    async def script(s, x):
        stop = await long_with(s, x, ORDERS["stop_limit"])
        await s.act(lambda st: st.modify_order(stop, 93.0, 1.0))
        assert x.asked() == [("edit", STOP, params)]
        assert x.sent("edit") == [(STOP, SWAP, type_, "sell", 1.0, 93.0)]
        story = Story(x)
        story.fill(0.4, 93.0)
        await story.happen(s)
        x.asked()
        await s.act(lambda st: st.modify_order(stop, 92.0, 0.6))
        # Both count what is filled in the size of an order.
        assert x.asked() == [("edit", SENT, {})]
        assert x.sent("edit")[1:] == [(SENT, SWAP, "limit", "sell", 1.0, 92.0)]
        x.fill(SENT, 0.6, 92.0)
        await s.quiet()
        is_filled(s, x, stop, cost=0.4 * 93 + 0.6 * 92)

    play(script, exchange_id, broker_class=broker_for(exchange_id))


# ── cancels that do not go as they should ────────────────────────────


@each_cancel
@on("binance", "okx", "gate", "blofin")
@pytest.mark.parametrize("answer", [None, []], ids=str)
def test_an_answer_that_says_nothing_confirms_no_cancel(exchange_id, answer, cancel):
    async def script(s, x):
        stop = await long_with(s, x)
        x.empty_answers = [answer]
        await s.act(lambda st: cancel(st, stop))
        assert cancels(x) == [(STOP, flag(x))]
        assert s.news() == [] and s.closed == [] and s.problems() != []

    play(script, exchange_id)


@each_cancel
@pytest.mark.parametrize("exchange_id, symbol, error, questions", [
    ("binance", SWAP, NetworkError("DELETE timed out"), 0),
    ("bybit", SPOT, NetworkError("DELETE timed out"), 0),
    ("binance", SWAP, ExchangeError("too many requests"), 1),
    ("bybit", SPOT, ExchangeError("too many requests"), 1),
    ("kucoin", SPOT, ExchangeError("too many requests"), 1)])
def test_only_an_order_that_is_not_there_is_looked_for(exchange_id, symbol, error, questions,
                                                       cancel):
    async def script(s, x):
        async def fails(oid, sym=None, params=None):
            x._note_request("cancel", oid, params)
            raise error

        stop = await long_with(s, x)
        x.cancel_order = fails
        await s.act(lambda st: cancel(st, stop))
        assert [r[:2] for r in x.asked()] == [("cancel", STOP)] + [("fetch", STOP)] * questions
        assert s.news() == [] and s.closed == []
        [(_, problem)] = s.problems()
        assert str(error) in problem

    play(script, exchange_id, symbol)


@pytest.mark.parametrize("exchange_id, questions", [("bitget", 0), ("bybit", 1)])
def test_a_refused_modify_asks_only_where_a_waiting_stop_can_be_asked_about(exchange_id, questions):
    async def script(s, x):
        async def refuses(oid, *order):
            x._note_request("edit", oid, {})
            raise OrderNotFound("no such order")

        stop = await long_with(s, x)
        x.edit_order = refuses
        await s.act(lambda st: st.modify_order(stop, 96.0, 1.0))
        assert [r[:2] for r in x.asked()] == [("edit", STOP)] + [("fetch", STOP)] * questions
        assert s.news() == [] and s.closed == []
        [(_, problem)] = s.problems()
        assert "no such order" in problem

    play(script, exchange_id, SWAP, broker_class=broker_for(exchange_id))


@each_cancel
@pytest.mark.parametrize("exchange_id, symbol, sent", [
    ("binance", SWAP, SENT), ("okx", SWAP, SENT), ("gate", SPOT, SENT), ("bybit", SPOT, STOP),
    ("kucoin", SPOT, STOP)])
def test_a_refused_cancel_asks_about_the_order_that_the_stop_has_sent(
        exchange_id, symbol, sent, cancel):
    """The stop has triggered, and the update that told of the fill is lost."""
    async def script(s, x):
        async def refuses(oid, sym=None, params=None):
            x._note_request("cancel", oid, params)
            raise ExchangeError("ORDER_FINISHED")

        stop = await long_with(s, x)
        story = Story(x)
        await story.happen(s)
        assert (stop, "TRIGGERED") in s.news()
        x.fill_unseen(sent, 1.0, 95.0)
        x.asked()
        x.cancel_order = refuses
        await s.act(lambda st: cancel(st, stop))
        assert [r[:2] for r in x.asked()] == [("cancel", sent), ("fetch", sent)]
        assert s.news() == [(stop, "FILLED", 1.0, 95.0)] and s.closed == [stop]
        assert ["ORDER_FINISHED" in text for _, text in s.problems()] == [True]

    play(script, exchange_id, symbol)


@each_cancel
@pytest.mark.parametrize("exchange_id", ["bybit", "kucoin"])
def test_a_stop_that_is_filled_is_found_whatever_the_second_refusal_says(exchange_id, cancel):
    async def script(s, x):
        async def refuses(oid, sym=None, params=None):
            x._note_request("cancel", oid, params)
            raise OrderNotFound(oid) if params else ExchangeError("ORDER_FINISHED")

        stop = await long_with(s, x)
        if exchange_id == "kucoin":
            show_a_stop_of_kucoin_that_has_fired(x, True)
        fires_and_is_filled(x)
        x.cancel_order = refuses
        await s.act(lambda st: cancel(st, stop))
        assert [r[0] for r in x.asked()][:3] == ["cancel", "cancel", "fetch"]
        is_filled(s, x, stop)
        assert {text for _, text in s.problems()} == {"ExchangeError: ORDER_FINISHED"}

    play(script, exchange_id, SPOT)


@each_cancel
@on("binance", "okx", "gate")
def test_an_order_that_is_filled_is_not_cancelled(exchange_id, cancel):
    async def script(s, x):
        stop = await long_with(s, x)
        fires_and_is_filled(x)
        await s.act(lambda st: cancel(st, stop))
        assert x.asked() == [("cancel", STOP, flag(x)), ("fetch", STOP, flag(x)),
                             ("fetch", SENT, {})]
        is_filled(s, x, stop, triggered=False)
        s.problems()

    play(script, exchange_id)


@each_cancel
def test_a_cancel_that_cannot_be_sent_is_told_of(cancel):
    async def script(s, x):
        stop = await long_with(s, x)
        tell_that_it_fired(x)
        await s.act(lambda st: cancel(st, stop))
        assert s.news() == [(stop, "TRIGGERED")]
        await s.later(20)
        assert s.problems() == [], "the order may come yet"
        await s.later(40)
        [(_, problem)] = s.problems()
        assert str(stop) in problem and "cancel" in problem
        await s.act(lambda st: cancel(st, stop))
        [(_, problem)] = s.problems()
        assert str(stop) in problem and "CANCEL" in problem
        assert x.asked() == [] and s.news() == [] and s.closed == []
        x.tell(x.fire(STOP))
        await s.quiet()
        assert cancels(x) == [(SENT, {})]
        assert s.news() == [(stop, "CANCELED")] and s.closed == [stop]

    play(script, "blofin")


def test_a_stop_whose_order_is_not_found_is_told_of_once():
    async def script(s, x):
        stop = await long_with(s, x)
        tell_that_it_fired(x)
        await s.later(120)
        assert s.news() == [(stop, "TRIGGERED")] and s.closed == []
        [(_, problem)] = s.problems()
        assert str(stop) in problem and "cancel" not in problem

    play(script, "blofin")


@each_cancel
@on("kraken", "deribit")
def test_a_stop_that_is_filled_under_its_own_id_is_cancelled_under_it(exchange_id, cancel):
    async def script(s, x):
        stop = await long_with(s, x)
        x.fill_unseen(STOP, 0.4, 95.0)
        x.tell(STOP, {**x.orders[STOP], "info": {"id": STOP, "status": "open"}})
        await s.act(lambda st: cancel(st, stop))
        assert cancels(x) == [(STOP, {})]
        assert s.news() == [(stop, "TRIGGERED"), (stop, "PARTIALLY_FILLED", 0.4, 95.0),
                            (stop, "CANCELED")]
        assert s.closed == [stop]

    play(script, exchange_id)


@each_cancel
@on("hyperliquid", "phemex")
def test_a_word_about_a_trigger_changes_nothing_where_a_stop_sends_no_order(exchange_id, cancel):
    async def script(s, x):
        stop = await long_with(s, x)
        x.tell(STOP, {**x.orders[STOP], "info": {"id": STOP, "status": "Triggered"}})
        await s.act(lambda st: cancel(st, stop))
        assert cancels(x) == [(STOP, {})]
        assert s.news()[-1:] == [(stop, "CANCELED")] and s.closed == [stop]

    play(script, exchange_id)


@each_cancel
@on("woo", "woofipro", "modetrade")
def test_a_cancel_waits_for_the_order_even_when_a_part_is_filled(exchange_id, cancel):
    async def script(s, x):
        x.speech = dataclasses.replace(x.speech, **NAMES_THE_STOP)
        stop = await long_with(s, x)
        x.tell(STOP, {**x.orders[STOP], "filled": 0.4, "remaining": 0.6, "average": 95.0, "info": {
            "algoOrderId": STOP, "isTriggered": True, "totalExecutedQuantity": "0.4"}})
        await s.act(lambda st: cancel(st, stop))
        assert cancels(x) == []
        assert s.news() == [(stop, "TRIGGERED"), (stop, "PARTIALLY_FILLED", 0.4, 95.0)]
        x.fire(STOP)
        x.fill(SENT, 0.4, 95.0)
        await s.quiet()
        assert cancels(x) == [(SENT, {})]
        assert s.news() == [(stop, "CANCELED")] and s.closed == [stop]

    play(script, exchange_id)


class StopsByParams(lrvx.ccxt.CcxtBroker):
    """Its limit sells wait for a price."""

    def order_params(self, ccxt_sym, sig):
        return {"triggerPrice": 95.0} if sig.side == "sell" else {}


@each_cancel
@on("binance", "gate")
def test_a_limit_order_with_a_trigger_price_is_a_conditional_one(exchange_id, cancel):
    async def script(s, x):
        order = await long_with(s, x, lambda st: st.limit_sell(94.0, 1.0))
        x.waiting[STOP] = ["trigger", "live"]
        await s.act(lambda st: cancel(st, order))
        assert cancels(x) == [(STOP, {"trigger": True})]
        assert s.news() == [(order, "CANCELED")] and s.closed == [order]

    play(script, exchange_id, broker_class=StopsByParams)


# ── questions ────────────────────────────────────────────────────────


def broken_handler(where, e):
    raise ValueError("the handler is broken")


@pytest.mark.parametrize("on_error", [None, broken_handler])
def test_the_exchange_is_asked_until_it_answers(on_error):
    async def script(s, x):
        stop = await long_with(s, x)
        x.fail_fetch = {STOP}
        story = fires_and_is_filled(x)
        story.tell(*story.words[1:])
        await s.later(12)
        assert x.asked() == [("fetch", STOP, flag(x))] * 3, "one in 5 seconds"
        assert s.news() == []
        x.fail_fetch = set()
        await s.later(5)
        is_filled(s, x, stop)
        assert x.asked() == [("fetch", STOP, flag(x))]
        s.problems()

    play(script, "gate", on_error=on_error, may_complain=on_error is not None)


def test_a_stop_that_the_exchange_shows_no_more_is_asked_about_without_an_error():
    """The strategy can do nothing about it: its order comes on the stream."""
    async def script(s, x):
        stop = await long_with(s, x)
        story = fires_and_is_filled(x)
        del x.waiting[STOP]
        story.tell(*story.words[1:])
        await s.later(12)
        assert x.asked() == [("fetch", STOP, flag(x))] * 3
        assert s.news() == [] and s.problems() == []
        story.tell(story.words[0])
        await s.quiet()
        is_filled(s, x, stop)

    play(script, "gate")


def test_an_order_does_not_wait_for_ever_for_an_exchange_that_does_not_answer():
    async def script(s, x):
        await long_with(s, x)
        x.fail_fetch = {STOP}
        x.tell(book_alike(x))
        await s.later(40)
        assert s.news() == [(0, "ACCEPTED")]
        s.problems()

    play(script, "gate")


@pytest.mark.parametrize("over", [True, False])
def test_an_order_waits_no_longer_for_a_stop_that_has_not_sent_it(over):
    async def script(s, x):
        stop = await long_with(s, x)
        x.tell(book_alike(x))
        x.fail_fetch = {STOP, "103"}
        await s.later(1)
        assert s.news() == [] and x.asked() == [("fetch", STOP, flag(x))]
        if over:
            await s.act(lambda st: st.cancel_order(stop))
        else:
            await Story(x).happen(s)
        assert s.news() == [(stop, "CANCELED" if over else "TRIGGERED")]
        x.asked()
        await s.later(5)
        assert s.news() == [(0, "ACCEPTED")] and x.asked() == []
        s.problems()

    play(script, "gate")


@pytest.mark.parametrize("exchange_id, symbol, error", [
    ("binance", SWAP, None), ("gate", SWAP, None), ("bybit", SWAP, None),
    ("bybit", SPOT, "RuntimeError"), ("kucoin", SPOT, "RuntimeError")])
def test_a_question_is_put_twice_only_where_the_order_may_have_moved(exchange_id, symbol, error):
    async def script(s, x):
        await long_with(s, x)
        order = x.orders.pop(STOP)
        if error:
            x.orders[STOP] = order
            x.fail_fetch = {STOP}
        x.drop_orders_stream()
        await s.later(10)
        acknowledged = {"acknowledged": True} if exchange_id.startswith("bybit") else {}
        streams = 1 + has_stream_apart(exchange_id, symbol)
        assert x.asked() == [("fetch", STOP, {**acknowledged, **flag(x)})] * streams
        lost, *answers = distinct(s.problems())
        assert "orders stream lost" in lost[1] and len(answers) == 1

    play(script, exchange_id, symbol)


@pytest.mark.parametrize("exchange_id, symbol", SAME_ORDER)
@pytest.mark.parametrize("state, heard", [("fired", ["TRIGGERED"]), ("canceled", ["CANCELED"])])
def test_a_stop_among_the_usual_orders_has_fired_if_it_is_open(exchange_id, symbol, state, heard):
    async def script(s, x):
        stop = await long_with(s, x)
        x.drop_orders_stream()
        await s.quiet()
        x.waiting[STOP][1] = state
        x.orders[STOP]["status"] = "open" if state == "fired" else state
        await s.later(10)
        s.problems()
        streams = 1 + has_stream_apart(exchange_id, symbol)
        assert len(x.asked()) == 2 * streams
        assert s.news() == [(stop, name) for name in heard]
        assert s.closed == ([stop] if state == "canceled" else [])

    play(script, exchange_id, symbol)


def test_nothing_is_asked_about_an_order_that_is_known_to_be_over():
    async def script(s, x):
        stop = await long_with(s, x)
        story = fires_and_is_filled(x)
        story.tell(*story.words[1:])
        await s.quiet()
        assert x.asked() == [("fetch", STOP, flag(x))]
        is_filled(s, x, stop)

    play(script, "gate")


def test_what_a_stop_did_before_its_cancel_was_taken_is_found_at_once():
    """The stream is down, and the exchange has fired the stop it said to cancel."""
    async def script(s, x):
        stop = await long_with(s, x)
        x.empty_answers = [{**x.not_cancelled, "id": STOP}]
        await s.act(lambda st: st.cancel_order(stop))
        assert s.news() == [(stop, "CANCELED")]
        x.asked()
        x.drop_orders_stream()
        await s.quiet()
        fires_and_is_filled(x)
        await s.later(10)
        s.problems()
        assert x.asked() == [("fetch", STOP, flag(x)), ("fetch", SENT, {})]
        assert s.news() == [(stop, "PARTIALLY_FILLED", 1.0, 94.4)]
        assert s.position(SWAP) == 0

    play(script, "binance")


# ── the stream of the conditional orders ─────────────────────────────


def streams_apart(x):
    return [stream for stream in x._subscriptions.values() if stream.params.get("trigger")]


@on("okx", "gate")
def test_a_break_of_the_stream_of_conditional_orders_alone_is_enough_to_ask(exchange_id):
    async def script(s, x):
        stop = await long_with(s, x)
        [stream] = streams_apart(x)
        stream.updates.put_nowait(ConnectionError("orders stream lost"))
        await s.quiet()
        fires_and_is_filled(x)
        await s.later(10)
        assert s.problems() == [("orders", "ConnectionError: orders stream lost")]
        assert x.asked() == [("fetch", STOP, flag(x)), ("fetch", SENT, {})]
        is_filled(s, x, stop)

    play(script, exchange_id)


@on("okx", "gate")
def test_the_stream_of_conditional_orders_comes_back_as_it_was(exchange_id):
    """ccxt writes into the params it is given."""
    async def script(s, x):
        async def watch_orders(symbol=None, since=None, limit=None, params=None):
            said = dict(params or {})
            if params:
                params.clear()
            return await ConditionalExchange.watch_orders(x, symbol, since, limit, said)

        x.watch_orders = watch_orders
        await long_with(s, x)
        seen = distinct(x.watches)
        assert [bool(params.get("trigger")) for *_, params in seen] == [False, True]
        x.drop_orders_stream()
        await s.later(10)
        assert distinct(x.watches) == seen
        s.problems()

    play(script, exchange_id)


@pytest.mark.parametrize("unified", [True, False])
def test_the_unified_account_of_bitget_has_one_stream(unified):
    async def script(s, x):
        x.options = {"uta": unified}
        await s.buy(symbol=SWAP)
        await s.send(ORDERS[STOP_MARKET])
        await s.later(10)
        assert [bool(params.get("trigger")) for *_, params in distinct(x.watches)] == (
            [False] if unified else [False, True])
        s.news()

    play(script, "bitget")


def test_a_stop_that_the_exchange_does_not_show_yet_is_no_error():
    async def script(s, x):
        await s.buy(symbol=SWAP)
        await s.later(10)
        x.hold = {"create"}
        stop = await s.send(ORDERS[STOP_MARKET])
        order = x.orders.pop(STOP)
        x.hold = set()
        x.release("create")
        await s.quiet()
        assert x.asked()[-1:] == [("fetch", STOP, flag(x))] and s.problems() == []
        x.orders[STOP] = order
        await s.later(10)
        assert s.news()[-1:] == [(stop, "ACCEPTED")]

    play(script, "okx")


def somebody_elses_stop(x, symbol=SWAP):
    other = x.book(symbol, type_="market", side="sell", price=None, triggerPrice=95.0)
    x.waiting[other] = [flag_of(x.exchange_id, symbol, STOP_MARKET), "live"]
    return other


@on("okx", "gate", "blofin")
@pytest.mark.parametrize("under_way", [
    None, lambda st: st.limit_sell(120.0, 0.5),
    lambda st: st.stop_market("sell", 90.0, 0.5, symbol=OTHER_SWAP)],
    ids=["nothing", "a usual order", "a stop on another symbol"])
def test_a_stop_of_somebody_else_is_not_heard_of(exchange_id, under_way):
    async def script(s, x):
        await long_with(s, x)
        if under_way is not None:
            x.hold = {"create"}
            await s.send(under_way)
        x.tell(somebody_elses_stop(x))
        await s.quiet()
        if under_way is not None:
            x.release("create")
            await s.later(10)
        assert [e for e in s.news() if e[0] == 0] == []

    play(script, exchange_id, SWAP, OTHER_SWAP)


# ── edits ────────────────────────────────────────────────────────────


@pytest.mark.parametrize("exchange_id, size", [("blofin", 1.0), ("htx", 0.6)])
def test_a_stop_is_not_modified_until_its_order_is_known(exchange_id, size):
    async def script(s, x):
        stop = await long_with(s, x, ORDERS["stop_limit"])
        x.speech = dataclasses.replace(x.speech, streamed=True)
        tell_that_it_fired(x)
        await s.act(lambda st: st.modify_order(stop, 93.0, 1.0))
        assert x.asked() == [] and s.news() == [(stop, "TRIGGERED")]
        [(_, problem)] = s.problems()
        assert str(stop) in problem and "MODIFY" in problem
        x.fill(x.fire(STOP), 0.4, 94.0)
        await s.quiet()
        await s.act(lambda st: st.modify_order(stop, 93.0, 0.6))
        assert x.sent("edit") == [(SENT, SWAP, "limit", "sell", size, 93.0)]
        x.fill(SENT, x.orders[SENT]["remaining"], 93.0)
        await s.quiet()
        assert s.news()[-1][1] == "FILLED" and s.closed == [stop]

    play(script, exchange_id)


@pytest.mark.parametrize("exchange_id, symbol", [("bybit", SPOT), ("bybit", SWAP),
                                                 ("kucoin", SPOT)])
def test_a_stop_limit_that_goes_on_as_the_same_order_is_modified_as_a_limit_order(
        exchange_id, symbol):
    async def script(s, x):
        x.speech = dataclasses.replace(x.speech, same_id=True)
        stop = await long_with(s, x, ORDERS["stop_limit"])
        x.fire(STOP)
        x.tell(STOP, {**x.says(STOP), "status": "triggered"})
        await s.quiet()
        assert s.news() == [(stop, "TRIGGERED")]
        await s.act(lambda st: st.modify_order(stop, 93.0, 1.0))
        assert x.asked() == [("edit", STOP, {})]
        assert x.sent("edit") == [(STOP, symbol, "limit", "sell", 1.0, 93.0)]

    play(script, exchange_id, symbol)


@pytest.mark.parametrize("exchange_id", ["bitmex", "deribit", "kraken"])
def test_a_stop_limit_that_is_partly_filled_is_modified_as_a_limit_order(exchange_id):
    async def script(s, x):
        stop = await long_with(s, x, ORDERS["stop_limit"])
        x.fill_unseen(STOP, 0.4, 94.0)
        x.tell(STOP, {**x.orders[STOP], "info": {"id": STOP, "status": "open"}})
        await s.quiet()
        assert s.news() == [(stop, "TRIGGERED"), (stop, "PARTIALLY_FILLED", 0.4, 94.0)]
        await s.act(lambda st: st.modify_order(stop, 93.0, 0.6))
        [(_, number, params)] = x.asked()
        [(*_, type_, side, _, price)] = x.sent("edit")
        assert (number, type_, side, price) == (STOP, "limit", "sell", 93.0)
        assert "stopPrice" not in params and "triggerPrice" not in params

    play(script, exchange_id)


@pytest.mark.parametrize("fired", [False, True])
def test_an_edit_that_places_a_new_order_places_one_of_the_same_kind(fired):
    async def script(s, x):
        stop = await long_with(s, x, ORDERS["stop_limit"])
        if fired:
            await Story(x).happen(s)
            s.news()
        x.asked()
        await s.act(lambda st: st.modify_order(stop, 93.0, 1.0))
        [(_, number, params)] = x.asked("edit")
        [(*_, type_, side, qty, price)] = x.sent("edit")
        assert (side, qty, price) == ("sell", 1.0, 93.0)
        params = {key: value for key, value in params.items() if "rice" in key}
        if fired:
            assert (number, type_, params) == (SENT, "limit", {})
        else:
            assert (number, type_, params) == (STOP, "limit", {"stopLossPrice": 95.0})

    play(script, "binance" if fired else "aster", has={"editOrder": "emulated"})


@on("blofin", "deepcoin")
def test_the_order_of_a_stop_has_the_size_the_stop_was_given_last(exchange_id):
    async def script(s, x):
        stop = await long_with(s, x)
        await s.act(lambda st: st.modify_order(stop, 95.0, 0.5))
        assert x.orders[STOP]["amount"] == 0.5
        await fires_and_is_filled_by_half(x).happen(s)
        is_filled(s, x, stop, qty=0.5, cost=47.5)

    def fires_and_is_filled_by_half(x):
        story = Story(x)
        story.fill(0.5, 95.0)
        return story.finish()

    play(script, exchange_id, broker_class=placement.OwnStops)


@on("binance", "bitget")
def test_a_stop_keeps_its_name_when_it_is_modified(exchange_id):
    async def script(s, x):
        stop = await long_with(s, x)
        await s.act(lambda st: st.modify_order(stop, 96.0, 1.0))
        x.asked()
        story = Story(x)
        story.fill(1.0, 94.4)
        story.tell(story.words[-1])
        await s.quiet()
        assert s.news()[-1] == (stop, "FILLED", 1.0, 94.4) and s.closed == [stop]
        assert x.asked() == []

    play(script, exchange_id, broker_class=broker_for(exchange_id))


@pytest.mark.parametrize("exchange_id, symbol", [
    ("bybit", SPOT), ("bybit", SWAP), ("blofin", SWAP), ("gate", SWAP), ("okx", SWAP)])
def test_a_stop_that_fires_while_it_is_modified_is_heard_of_at_once(exchange_id, symbol):
    async def script(s, x):
        async def edit_order(oid, *order):
            answer = await super(ConditionalExchange, x).edit_order(oid, *order)
            await x._wait("edit")
            return x._bare(oid) if x.speech.bare else answer

        stop = await long_with(s, x)
        x.edit_order, x.hold = edit_order, {"edit"}
        await s.act(lambda st: st.modify_order(stop, 96.0, 1.0))
        x.waiting[STOP][1] = "fired"
        said = x.says(STOP)
        x.tell(STOP, {**said, "status": "triggered"} if exchange_id == "bybit" else said)
        await s.quiet()
        assert s.news() == [(stop, "TRIGGERED")]
        x.release("edit")
        await fires_and_is_filled(x).happen(s)
        is_filled(s, x, stop, triggered=False)

    play(script, exchange_id, symbol)


def replaces_when_edited(x):
    """An edit places another order, and cancels the old one. Hold "edit" to have
    it answered later."""
    async def edit_order(oid, sym, type_, side, qty, price=None, params=None):
        answer = await super(ConditionalExchange, x).edit_order(
            oid, sym, type_, side, qty, price, params)
        new, name = answer["id"], x.name_of(params or {})
        if oid in x.waiting:
            x.waiting[new] = x.waiting.pop(oid)
        if name:
            x.orders[new]["clientOrderId"] = name
        await x._wait("edit")
        return x._bare(new)

    x.on_edit = {"replace": True}
    x.edit_order = edit_order


@on("binance", "bitget")
def test_a_stop_in_the_place_of_another_has_a_name_of_its_own(exchange_id):
    async def script(s, x):
        replaces_when_edited(x)
        stop = await long_with(s, x)
        before = x.orders[STOP]["clientOrderId"]
        await s.act(lambda st: st.modify_order(stop, 96.0, 1.0))
        assert x.orders["102"]["clientOrderId"] not in (None, before)
        x.asked()
        story = Story(x, "102")
        story.fill(1.0, 94.4)
        story.tell(story.words[-1])
        await s.quiet()
        assert s.news()[-1] == (stop, "FILLED", 1.0, 94.4) and s.closed == [stop]
        assert x.asked() == []

    play(script, exchange_id, has={"editOrder": "emulated"}, broker_class=placement.OwnStops)


@on("binance", "gate", "bitget", "blofin")
def test_a_stop_in_the_place_of_another_is_a_stop(exchange_id):
    async def script(s, x):
        replaces_when_edited(x)
        stop = await long_with(s, x)
        await s.act(lambda st: st.modify_order(stop, 96.0, 1.0))
        x.tell("102")
        await s.quiet()
        assert s.news() == []
        await fires_and_is_filled(x, "102").happen(s)
        is_filled(s, x, stop)

    play(script, exchange_id, broker_class=broker_for(exchange_id))


@each_cancel
@on("binance", "gate", "bitget", "blofin")
def test_a_stop_in_the_place_of_another_is_cancelled_as_a_stop(exchange_id, cancel):
    async def script(s, x):
        replaces_when_edited(x)
        stop = await long_with(s, x)
        x.waiting[STOP][1] = "fired"
        late = x.says(STOP)
        x.waiting[STOP][1] = "live"
        await s.act(lambda st: st.modify_order(stop, 96.0, 1.0))
        x._send_orders([late], trigger=has_stream_apart(exchange_id, SWAP))
        await s.quiet()
        x.asked()
        await s.act(lambda st: cancel(st, stop))
        assert cancels(x) == [("102", flag(x))], "the first of them says nothing about it"
        assert s.news() == [(stop, "CANCELED")]

    play(script, exchange_id, broker_class=broker_for(exchange_id))


@each_cancel
@on("binance", "gate")
def test_an_order_in_the_place_of_that_of_a_stop_is_a_usual_one(exchange_id, cancel):
    async def script(s, x):
        replaces_when_edited(x)
        stop = await long_with(s, x, ORDERS["stop_limit"])
        await Story(x).happen(s)
        await s.act(lambda st: st.modify_order(stop, 93.0, 1.0))
        x.fill("103", 0.4, 93.0)
        await s.quiet()
        assert s.news() == [(stop, "TRIGGERED"), (stop, "PARTIALLY_FILLED", 0.4, 93.0)]
        x.asked()
        await s.act(lambda st: cancel(st, stop))
        assert x.asked() == [("cancel", "103", {})]
        assert s.news() == [(stop, "CANCELED")]

    play(script, exchange_id)


@each_cancel
@on("kraken", "deribit")
def test_an_order_in_the_place_of_a_stop_that_was_partly_filled_is_a_usual_one(
        exchange_id, cancel):
    async def script(s, x):
        replaces_when_edited(x)
        stop = await long_with(s, x, ORDERS["stop_limit"])
        x.fill_unseen(STOP, 0.4, 94.0)
        x.tell(STOP, {**x.orders[STOP], "info": {"id": STOP, "status": "open"}})
        await s.quiet()
        assert s.news() == [(stop, "TRIGGERED"), (stop, "PARTIALLY_FILLED", 0.4, 94.0)]
        await s.act(lambda st: st.modify_order(stop, 93.0, 0.6))
        x.asked()
        await s.act(lambda st: cancel(st, stop))
        assert x.asked() == [("cancel", "102", {})]
        assert s.news() == [(stop, "CANCELED")]

    play(script, exchange_id)


@on("binance", "gate", "bitget", "okx")
def test_a_new_stop_may_be_told_of_before_the_edit_is_answered(exchange_id):
    async def script(s, x):
        replaces_when_edited(x)
        stop = await long_with(s, x)
        x.hold = {"edit"}
        await s.act(lambda st: st.modify_order(stop, 96.0, 1.0))
        x.tell("102", {**x.says("102"), "status": "canceled"})
        await s.quiet()
        assert s.news() == [] and s.closed == []
        x.hold = set()
        x.release("edit")
        await s.quiet()
        assert s.news() == [(stop, "CANCELED")] and s.closed == [stop]
        assert x.asked("cancel", "fetch") == []

    play(script, exchange_id, broker_class=broker_for(exchange_id))


def test_a_new_stop_does_not_wait_once_the_edit_is_answered():
    async def script(s, x):
        replaces_when_edited(x)
        stop, _ = await long_with(s, x, *[ORDERS[STOP_MARKET]] * 2, qty=2.0)
        x.hold = {"edit"}
        await s.act(lambda st: st.modify_order(stop, 96.0, 1.0))
        x.tell("103", {**x.orders["103"], "status": "open", "filled": 1.0, "average": 94.4,
                       "remaining": 0.0, "info": {"id": "103", "status": "open"}})
        await s.quiet()
        assert s.news() == []
        x.hold = {"fetch"}
        x.release("edit")
        await s.quiet()
        assert s.news()[-1] == (stop, "FILLED", 1.0, 94.4)
        assert x.asked("fetch") == []

    play(script, "kraken")


def test_a_stop_of_somebody_else_is_not_heard_of_while_another_symbol_is_edited():
    async def script(s, x):
        await long_with(s, x)
        order = await s.send(lambda st: st.stop_market("sell", 90.0, 0.5, symbol=OTHER_SWAP))
        x.tell("102")
        await s.quiet()
        s.news()
        replaces_when_edited(x)
        x.hold = {"edit"}
        await s.act(lambda st: st.modify_order(order, 91.0, 0.5))
        x.tell(somebody_elses_stop(x))
        await s.quiet()
        x.release("edit")
        await s.later(10)
        assert s.news() == []

    play(script, "okx", SWAP, OTHER_SWAP)


@on("binance", "okx")
@pytest.mark.parametrize("answer", ["the fill", "no id"])
def test_the_answer_to_an_edit_after_the_trigger_is_about_the_stop(exchange_id, answer):
    async def script(s, x):
        async def edit_order(oid, *order):
            said = await super(ConditionalExchange, x).edit_order(oid, *order)
            return {**said, "id": None, "status": None} if answer == "no id" else said

        stop = await long_with(s, x, ORDERS["stop_limit"])
        await Story(x).happen(s)
        x.edit_order = edit_order
        if answer == "the fill":
            x.on_edit = {"fill": (1.0, 93.0)}
            await s.act(lambda st: st.modify_order(stop, 93.0, 1.0))
            is_filled(s, x, stop, cost=93.0)
            return
        await s.act(lambda st: st.modify_order(stop, 93.0, 1.0))
        x.asked()
        await s.act(lambda st: st.cancel_order(stop))
        assert x.asked() == [("cancel", SENT, {})]
        assert s.news() == [(stop, "TRIGGERED"), (stop, "CANCELED")]

    play(script, exchange_id)
