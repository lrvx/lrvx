"""A market buy on a spot exchange that counts it in money.

`market_buy(2)` buys 2 coins. Gate, Coinbase, Upbit and others take the sum to
spend instead, and ccxt refused the order for want of a price. The price goes with
it now, and the exchange is asked for that many coins at the price of this moment.

The first part looks at the request of the real class of ccxt; nothing leaves the
process. The second has an exchange that tells of such an order in its own way,
and looks at what the strategy hears and holds.
"""
from __future__ import annotations

import asyncio
import os
import sys
import time
from types import SimpleNamespace

import pytest

pro = pytest.importorskip("ccxt.pro")

sys.path.insert(0, os.path.dirname(__file__))

import test_ccxt_trigger_wire as wire  # noqa: E402
from support.fake_ccxt import NetworkError, listing  # noqa: E402
from test_ccxt_start_stop import BTC, Exchange, now, play  # noqa: E402
from test_ccxt_trigger_wire import no_network  # noqa: E402,F401
from test_ccxt_unknown_placement import JumpingClock  # noqa: E402

QTY = wire.QTY
PRICE = wire.LAST


# --------------------------------------------------------------------------
# The request


def order(name, kind="spot", side="buy", act=None, prepare=None, **options):
    """The one request that a market order makes, with the broker, the statuses the
    strategy has heard and the errors."""
    async def go():
        async with wire.Session(name, kind, **options) as s:
            if prepare:
                await prepare(s)
                await s.quiet()
            _, requests, heard, errors = await s.requests_of(act or (
                lambda strategy: getattr(strategy, f"market_{side}")(QTY, symbol=s.symbol)))
            body = requests[0][1] if requests else None
            assert len(requests) <= 1
            return SimpleNamespace(body=body, heard=heard, errors=errors,
                                   tickers=s.exchange.tickers, s=s)
    loop = JumpingClock()
    try:
        return loop.run_until_complete(go())
    finally:
        loop.close()


def found(body, *path):
    for key in path:
        body = body[key]
    return float(body)


# The field that takes the sum.
SUMS = {
    "bithumb": ("price",),
    "coinbase": ("order_configuration", "market_market_ioc", "quote_size"),
    "gate": ("amount",),
    "gateeu": ("amount",),
    "htx": ("amount",),
    "lbank": ("price",),
    "poloniex": ("amount",),
    "upbit": ("price",),
    "xt": ("quoteQty",),
    "bitopro": ("amount",),
    "coincheck": ("market_buy_amount",),
    "luno": ("counter_volume",),
    "toobit": ("quantity",),
    "bitget": ("size",),
    "bybit": ("qty",),
}
# The field that takes the coins.
COINS = {
    "aster": ("quantity",),
    "binance": ("quantity",),
    "bingx": ("quantity",),
    "bit2me": ("amount",),
    "coinbaseexchange": ("size",),
    "deepcoin": ("sz",),
    "kraken": ("volume",),
    "kucoin": ("size",),
    "mexc": ("quantity",),
    "okx": (0, "sz"),
    "woo": ("quantity",),
}


def known(name):
    if not hasattr(pro, name):
        pytest.skip(f"this ccxt has no {name}")


@pytest.mark.parametrize("name", SUMS)
def test_an_exchange_that_counts_money_is_told_what_the_coins_cost(name):
    known(name)
    o = order(name)
    assert found(o.body, *SUMS[name]) == QTY * PRICE
    assert (o.heard, o.errors) == (["ACCEPTED"], [])


@pytest.mark.parametrize("name", COINS)
def test_an_exchange_that_counts_coins_is_told_their_number(name):
    known(name)
    o = order(name)
    assert found(o.body, *COINS[name]) == QTY
    assert o.tickers == 0, "nothing more is asked than before"


def test_phemex_is_told_the_number_of_coins():
    body = order("phemex").body
    assert (body["qtyType"], body["baseQtyEv"]) == ("ByBase", QTY * 1e8)


@pytest.mark.parametrize("name", ["bitget", "coinbase", "gate", "htx", "upbit", "xt"])
def test_a_sale_is_counted_in_coins(name):
    o = order(name, side="sell")
    assert o.tickers == 0
    assert QTY in [float(v) for v in _leaves(o.body) if _is_number(v)]
    assert QTY * PRICE not in [float(v) for v in _leaves(o.body) if _is_number(v)]


def _leaves(body):
    if isinstance(body, (dict, list)):
        for value in body.values() if isinstance(body, dict) else body:
            yield from _leaves(value)
    else:
        yield body


def _is_number(value):
    try:
        return float(value) is not None
    except (TypeError, ValueError):
        return False


@pytest.mark.parametrize("name, path", [("gate", ("size",)), ("bybit", ("qty",)),
                                        ("bitget", ("size",))])
def test_contracts_are_counted_as_before(name, path):
    o = order(name, "swap")
    assert (found(o.body, *path), o.tickers) == (QTY, 0)


@pytest.mark.parametrize("kind", ["spot", "swap"])
@pytest.mark.parametrize("side, limit", [("buy", 105.0), ("sell", 95.0)])
def test_hyperliquid_gets_the_price_its_market_orders_are_made_of(kind, side, limit):
    (sent,) = order("hyperliquid", kind, side).body["action"]["orders"]
    assert (float(sent["s"]), float(sent["p"])) == (QTY, limit)


@pytest.mark.parametrize("side, word", [("buy", "LONG"), ("sell", "SHORT")])
def test_mudrex_gets_a_price_and_the_number_of_coins(side, word):
    known("mudrex")
    o = order("mudrex", "swap", side)
    body = o.body
    assert (float(body["quantity"]), float(body["order_price"])) == (QTY, PRICE)
    assert (body["order_type"], body["trigger_type"]) == (word, "MARKET")
    assert (o.heard, o.errors) == (["ACCEPTED"], [])


def test_a_unified_account_of_bitget_counts_money_too():
    assert found(order("bitget", uta=True).body, "qty") == QTY * PRICE


@pytest.mark.parametrize("unified, qty, tickers", [(True, QTY, 0), (False, QTY * PRICE, 1)])
def test_a_unified_account_of_bybit_counts_coins(unified, qty, tickers):
    async def prepare(s):
        s.exchange.options["enableUnifiedAccount"] = unified
    o = order("bybit", prepare=prepare)
    assert (found(o.body, "qty"), o.tickers) == (qty, tickers)


def test_a_unified_account_of_bybit_takes_the_sum_of_the_user():
    async def prepare(s):
        s.exchange.options["enableUnifiedAccount"] = True
    body = order("bybit", prepare=prepare, added={"cost": 150.0}).body
    # Without a unit it is money there.
    assert (body.get("marketUnit", "quoteCoin"), body["qty"]) == ("quoteCoin", "150")


def test_nothing_is_sent_when_bybit_does_not_say_what_the_account_is():
    async def prepare(s):
        async def fails():
            raise NetworkError("no answer")
        s.exchange.is_unified_enabled = fails
    o = order("bybit", prepare=prepare)
    assert (o.body, o.heard) == (None, ["REJECTED"])
    assert "has not said whether the account is a unified one" in o.errors[0]


WORD = "createMarketBuyOrderRequiresPrice"
# Every exchange that is told a sum, and whether the account is a unified one.
TOLD_A_SUM = [*((name, False) for name in SUMS), ("bitget", True)]


def sum_in(o, name, uta):
    return found(o.body, *(("qty",) if uta else SUMS[name]))


@pytest.mark.parametrize("params", [{"cost": 150.0}, {"cost": 150.0, WORD: False}])
@pytest.mark.parametrize("name, uta", TOLD_A_SUM)
def test_a_sum_given_by_the_user_is_what_is_spent(name, uta, params):
    known(name)
    o = order(name, added=params, **({"uta": True} if uta else {}))
    assert (sum_in(o, name, uta), o.tickers, o.heard) == (150.0, 0, ["ACCEPTED"])


@pytest.mark.parametrize("name, uta", TOLD_A_SUM)
def test_a_size_that_the_user_calls_a_sum_is_what_is_spent(name, uta):
    known(name)
    uta = {"uta": True} if uta else {}

    async def in_options(s):
        options = s.exchange.options
        for where in (options, options.get("createOrder")):
            if isinstance(where, dict) and (where is options or WORD in where):
                where[WORD] = False
    orders = [order(name, added={WORD: False}, **uta)]
    if name != "bybit":  # False is what ccxt has there by itself
        orders.append(order(name, prepare=in_options, **uta))
    for o in orders:
        assert (sum_in(o, name, bool(uta)), o.tickers) == (QTY, 0)


@pytest.mark.parametrize("name", SUMS)
@pytest.mark.parametrize("params", [{"cost": 150.0}, {WORD: False}])
def test_the_words_of_ccxt_do_not_get_to_the_exchange(name, params):
    known(name)
    body = order(name, added=params).body
    assert WORD not in body and "cost" not in body


@pytest.mark.parametrize("name, word", [
    ("luno", "counter_volume"), ("coincheck", "market_buy_amount")])
def test_a_sum_in_the_word_of_the_exchange_stays(name, word):
    known(name)
    o = order(name, added={word: 150.0})
    assert (found(o.body, word), o.tickers) == (150.0, 0)


@pytest.mark.parametrize("name", ["apex", "derive", "lighter"])
def test_where_ccxt_makes_a_limit_order_of_it_the_order_is_refused_as_before(name):
    known(name)
    o = order(name)
    assert (o.body, o.heard) == (None, ["REJECTED"])
    assert "requires a price" in o.errors[0]


@pytest.mark.parametrize("name, kind, why", [
    ("bitrue", "swap", "requires the price argument"),
    ("interactivebrokers", "spot", 'requires params["cost"]'),
    ("interactivebrokers", "swap", 'requires params["cost"]')])
def test_where_it_is_not_known_what_the_exchange_counts_the_buy_is_refused(name, kind, why):
    known(name)
    o = order(name, kind)
    assert (o.body, o.heard) == (None, ["REJECTED"])
    assert why in o.errors[0]


# --------------------------------------------------------------------------
# The price


def tops(bid, ask, age=0.0):
    async def prepare(s):
        s.broker._last_tops[s.ccxt_symbol] = (bid, ask, time.monotonic() - age)
    return prepare


@pytest.mark.parametrize("prepare, price, tickers", [
    (tops(109.0, 110.0), 110.0, 0), (tops(109.0, 110.0, age=6.0), PRICE, 1),
    (tops(109.0, None), PRICE, 1), (None, PRICE, 1)], ids=["ask", "old", "no ask", "none"])
def test_the_price_is_the_best_one_to_buy_at(prepare, price, tickers):
    o = order("gate", prepare=prepare)
    assert (found(o.body, "amount"), o.tickers) == (QTY * price, tickers)


@pytest.mark.parametrize("age, price, tickers", [(0.0, 103.0, 0), (6.0, PRICE, 1)])
def test_without_a_book_it_is_the_price_of_the_last_trade(age, price, tickers):
    async def prepare(s):
        s.broker._last_trades[s.ccxt_symbol] = (103.0, time.monotonic() - age, None)
    o = order("gate", prepare=prepare)
    assert (found(o.body, "amount"), o.tickers) == (QTY * price, tickers)


@pytest.mark.parametrize("name", ["bitopro", "coincheck", "toobit"])
def test_the_sum_has_no_more_digits_than_the_exchange_takes(name):
    known(name)
    sent = found(order(name, prepare=tops(99.0, 100.123456789)).body, *SUMS[name])
    assert sent == pytest.approx(200.2469, abs=0.01) and len(str(sent)) <= len("200.2469")


def test_a_sale_on_hyperliquid_goes_by_the_bid():
    (sent,) = order("hyperliquid", side="sell", prepare=tops(120.0, 140.0)).body["action"]["orders"]
    assert float(sent["p"]) == 114.0


@pytest.mark.parametrize("ticker, price", [
    ({"bid": 97.0, "ask": 98.0, "last": 90.0}, 98.0), ({"ask": None, "last": 90.0}, 90.0)])
def test_the_ticker_is_asked_for_the_same_price(ticker, price):
    async def prepare(s):
        async def fetch_ticker(symbol, *args):
            return ticker
        s.exchange.fetch_ticker = fetch_ticker
    assert found(order("gate", prepare=prepare).body, "amount") == QTY * price


@pytest.mark.parametrize("last, why", [(None, "no ticker today"), (0.0, "the ticker has none")])
def test_an_order_without_a_price_is_rejected_with_the_reason(last, why):
    o = order("gate", last=last)
    assert (o.body, o.heard) == (None, ["REJECTED"])
    assert "takes no market buy without a price" in o.errors[0] and why in o.errors[0]


# --------------------------------------------------------------------------
# What is bought


class Shop(Exchange):
    """Every market buy is for a sum. The test says what the exchange tells of it:
    `stream()` at once, and `rest` to whoever asks."""

    def __init__(self, *symbols, step=0.0001, **options):
        super().__init__(*symbols, fill_market_at=None, **options)
        self.markets = {s: {**listing("spot"), "base": s.split("/")[0], "quote": "USDT"}
                        for s in self.markets}
        self.steps = {s: (step, 0.01) for s in self.markets}
        self.last, self.rest, self.ticker_takes = 50000.0, [], 0.0
        self.placed = {}  # what the answer to a new order tells besides the id

    def cost_to_precision(self, sym, cost):
        return self.price_to_precision(sym, cost)

    async def _answer(self, placed):
        return {**await super()._answer(placed), **self.placed}

    async def fetch_ticker(self, sym, params=None):
        await asyncio.sleep(self.ticker_takes)
        return await super().fetch_ticker(sym, params)

    async def fetch_order(self, oid, sym=None, params=None):
        self.asked += 1
        await self._wait("fetch")
        if not self.rest:
            return {"id": oid, "symbol": sym, "status": "open", "info": {}}
        return {"id": oid, "symbol": sym, "info": {},
                **(self.rest.pop(0) if len(self.rest) > 1 else self.rest[0])}

    def stream(self, **said):
        self._queue("orders").put_nowait([{
            "id": "100", "symbol": BTC, "type": "market", "side": "buy", "info": {}, **said}])

    def created(self):
        return [c[3:] for c in self.calls if c[0] == "create"]


def buy(*updates, exchange_id="gate", size=0.013, rest=(), wait=30.0, x=None, **options):
    """Buy 0.013 BTC at 50000, for 650 USDT, and hear the updates."""
    x = x or Shop()

    async def script(s):
        s.strategy.market_buy(size)
        await asyncio.sleep(1)
        x.rest = list(rest)
        for update in updates:
            x.stream(**update)
            await asyncio.sleep(0.5)
        await asyncio.sleep(wait)
        s.before_close = statuses(s)
        s.held = round(s.position, 8)
    return play(script, x, exchange_id=exchange_id, **options)


def statuses(s):
    return [status for _, status, *_ in s.strategy.heard]


PART = dict(status="open", filled=0.005, average=50000.0, cost=250.0)
NOTHING = dict(status="open", filled=0.0)
ALL = dict(status="closed", filled=0.0129, average=50000.0, cost=645.0)


def test_the_sum_goes_to_ccxt_as_a_size_and_a_price():
    s = buy(ALL)
    assert s.exchange.created() == [("market", "buy", 0.013, 50000.0)]
    assert (statuses(s)[-1], s.held, s.errors) == ("FILLED", 0.0129, [])


@pytest.mark.parametrize("remaining", [0.0, -0.005, 400.0, 649.995, None])
def test_what_ccxt_calls_the_rest_of_a_sum_does_not_end_the_order(remaining):
    s = buy({**PART, "remaining": remaining}, {**ALL, "remaining": remaining})
    assert statuses(s) == ["ACCEPTED", "PARTIALLY_FILLED", "FILLED"][-len(statuses(s)):]
    assert statuses(s).count("FILLED") == 1 and s.held == 0.0129


def in_info(update):
    return {**update, "info": {"executed_volume": str(update["filled"]),
                               "executed_funds": str(update["cost"])}}


# What 640 of the 650 USDT have bought: the rest would buy two steps more.
MOST = dict(filled=0.0128, average=50000.0, cost=640.0)


@pytest.mark.parametrize("name", ["bithumb", "coinbase", "gate", "upbit"])
def test_the_end_told_apart_from_the_last_fill_is_heard(name):
    s = buy(in_info({**MOST, "status": "open"}), in_info({**MOST, "status": "closed"}),
            in_info({**MOST, "status": "closed"}), exchange_id=name)
    assert [i for i in s.before_close if i != "ACCEPTED"] == ["PARTIALLY_FILLED", "FILLED"]
    assert [fill for _, _, *fill in s.strategy.heard[-2:]] == [[0.0128, 50000.0], []]
    assert (s.held, s.errors) == (0.0128, [])


@pytest.mark.parametrize("name", ["htx", "lbank", "xt"])
def test_the_end_told_apart_ends_the_questions(name):
    s = buy(dict(status="closed", filled=640.0), exchange_id=name, wait=60.0,
            rest=[{**MOST, "status": "open"}, {**MOST, "status": "closed"}])
    assert [i for i in s.before_close if i != "ACCEPTED"] == ["PARTIALLY_FILLED", "FILLED"]
    assert (s.held, s.errors) == (0.0128, [])


@pytest.mark.parametrize("name", ["hyperliquid", "mudrex"])
def test_an_order_with_a_price_that_is_for_coins_is_over_with_them(name):
    # 0.013 bought cheaper than the price it went out with.
    s = buy(dict(status="open", filled=0.013, remaining=0.0, average=49000.0, cost=637.0),
            exchange_id=name)
    assert s.exchange.created() == [("market", "buy", 0.013, 50000.0)]
    assert s.before_close[-1] == "FILLED" and s.held == 0.013


def test_an_order_closed_with_nothing_bought_is_not_filled():
    s = buy(dict(status="closed", filled=0.0))
    assert "FILLED" not in s.before_close and s.held == 0.0


@pytest.mark.parametrize("side", ["limit_buy", "market_sell"])
def test_the_end_of_an_order_counted_in_coins_is_heard_as_before(side):
    x = Shop()

    async def script(s):
        if side == "limit_buy":
            s.strategy.limit_buy(50000.0, 0.013)
        else:
            s.strategy.market_sell(0.013)
        await asyncio.sleep(1)
        said = dict(type=side.split("_")[0], side=side.split("_")[1], remaining=0.0002, **MOST)
        x.stream(status="open", **said)
        await asyncio.sleep(0.5)
        x.stream(status="closed", **said)
        await asyncio.sleep(30)
        s.before_close = statuses(s)
    s = play(script, x, exchange_id="gate")
    assert [i for i in s.before_close if i != "ACCEPTED"] == ["PARTIALLY_FILLED"]


@pytest.mark.parametrize("step, cost, end", [
    # A step costs 5: 4.99 buys nothing, and 5 would.
    (0.0001, 645.01, ["FILLED"]), (0.0001, 645.0, ["PARTIALLY_FILLED", "CANCELED"]),
    (0.0001, 300.0, ["PARTIALLY_FILLED", "CANCELED"]), (0.001, 645.0, ["FILLED"]),
    (0.0001, 660.0, ["FILLED"])])
@pytest.mark.parametrize("apart", [True, False])
def test_an_order_cancelled_with_a_rest_that_buys_nothing_is_filled(step, cost, end, apart):
    done = dict(status="canceled", filled=cost / 50000, average=50000.0, cost=cost)
    updates = [{**done, "status": "open"}, done] if apart else [done]
    s = buy(*updates, exchange_id="upbit", x=Shop(step=step))
    if apart and end == ["FILLED"]:
        end = ["PARTIALLY_FILLED", "FILLED"]
    assert [i for i in statuses(s) if i != "ACCEPTED"] == end
    assert s.held == round(cost / 50000, 8)


# One step is 0.0001 BTC, for 5 USDT. What is left of the sum buys less than that.
NEARLY = dict(status="open", filled=0.01296, average=50000.0, cost=648.0)
WHOLE = dict(status="closed", filled=0.013, average=50000.0, cost=650.0)


@pytest.mark.parametrize("end, last", [
    (WHOLE, "FILLED"), ({**WHOLE, "status": "canceled"}, "FILLED"),
    ({**NEARLY, "status": "canceled"}, "FILLED"), ({**NEARLY, "status": "closed"}, "FILLED")])
@pytest.mark.parametrize("name", ["coinbase", "gate"])
def test_an_order_that_the_exchange_calls_open_is_not_filled(name, end, last):
    s = buy(NEARLY, end, exchange_id=name)
    assert [i for i in s.before_close if i != "ACCEPTED"] == ["PARTIALLY_FILLED", last]
    assert (s.held, s.errors) == (end["filled"], [])


@pytest.mark.parametrize("name", ["htx", "lbank", "xt"])
def test_an_order_is_asked_about_for_as_long_as_it_is_open(name):
    s = buy(dict(status="open", filled=648.0), exchange_id=name, rest=[NEARLY, NEARLY, WHOLE])
    assert [i for i in s.before_close if i != "ACCEPTED"] == ["PARTIALLY_FILLED", "FILLED"]
    assert (s.held, s.errors) == (0.013, [])


def of_gate(name, **said):
    """What ccxt makes of the answer of Gate to a market buy."""
    parser = wire.real_exchange(name, "spot")
    (market,) = [m["id"] for m in parser.markets.values() if m["spot"]]
    order = parser.parse_order({
        "id": "100", "status": "closed", "finish_as": "filled", "currency_pair": market,
        "type": "market", "account": "spot", "side": "buy", "price": "0",
        "time_in_force": "ioc", **said})
    return {**order, "symbol": BTC}


# Two fills: 0.0485 at 68.01 and 0.025 at 68.02.
ROUNDED = dict(amount="5", left="0.001015", filled_total="4.998985", avg_deal_price="68.02")
# A recorded answer. The size bought is 0.0007.
ANOTHER = dict(amount="20", left="1.07319", filled_total="18.92681", avg_deal_price="27038.3",
               filled_amount="1")
NEAR_ONE = dict(amount="7", left="0", filled_total="7", avg_deal_price="0.9999")


@pytest.mark.parametrize("name", ["gate", "gateeu"])
@pytest.mark.parametrize("way", ["stream", "answer", "asked"])
@pytest.mark.parametrize("said, held", [
    ({**ROUNDED, "filled_amount": "0.0735"}, 0.0735),
    (ROUNDED, 4.998985 / 68.02),
    ({**ROUNDED, "filled_amount": ""}, 4.998985 / 68.02),
    ({**ROUNDED, "filled_amount": "0"}, 4.998985 / 68.02),
    # The price is more than a tick away, on either side.
    ({**ROUNDED, "filled_amount": "0.07351"}, 4.998985 / 68.02),
    ({**ROUNDED, "filled_amount": "0.07348"}, 4.998985 / 68.02),
    (ANOTHER, 0.0007),
    # The sum in the place of the size, and a price of exactly 1.
    ({**NEAR_ONE, "filled_amount": "7"}, 7 / 0.9999),
    ({**NEAR_ONE, "filled_amount": "7.0007"}, 7.0007),
    ({**NEAR_ONE, "avg_deal_price": "1", "filled_amount": "7"}, 7.0)])
def test_gate_rounds_the_price_and_not_the_size(name, way, said, held):
    known(name)
    o = of_gate(name, **said)
    x = Shop(step=0.00001)
    if way == "answer":
        x.placed = o
    s = buy(*([o] if way == "stream" else []), rest=[o] if way == "asked" else [],
            exchange_id=name, x=x)
    assert [i for i in s.before_close if i != "ACCEPTED"] == ["FILLED"]
    assert s.held == pytest.approx(held, rel=3e-6, abs=1e-8) and s.errors == []
    assert s.strategy.entry_price(s.strategy.symbols[0]) == pytest.approx(
        float(said["filled_total"]) / held, rel=1e-5)


@pytest.mark.parametrize("name", ["gate", "gateeu"])
def test_an_answer_of_gate_with_nothing_bought_is_no_fill(name):
    known(name)
    o = of_gate(name, amount="5", left="5", filled_total="0", avg_deal_price="0",
                filled_amount="0")
    s = buy({**o, "status": "open"}, {**o, "status": "canceled"}, exchange_id=name)
    assert ([i for i in s.before_close if i != "ACCEPTED"], s.held, s.errors) == (
        ["CANCELED"], 0.0, [])


@pytest.mark.parametrize("act", ["limit_buy", "market_sell"])
def test_the_size_gate_names_is_read_for_market_buys_alone(act):
    x = Shop()

    async def script(s):
        if act == "limit_buy":
            s.strategy.limit_buy(68.02, 0.0735)
        else:
            s.strategy.market_sell(0.0735)
        await asyncio.sleep(1)
        x.stream(type=act.split("_")[0], side=act.split("_")[1], status="closed", filled=0.073,
                 average=68.02, info={**ROUNDED, "filled_amount": "0.0735"})
        await asyncio.sleep(1)
        assert abs(s.position) == pytest.approx(0.073)
    play(script, x, exchange_id="gate")


@pytest.mark.parametrize("said, price", [
    # The sum or the price of the last fill in the place of the price.
    (dict(price=650.0, cost=640.0), 640.0 / 0.0128), (dict(price=51000.0, cost=640.0), 50000.0),
    (dict(price=650.0), 650.0 / 0.0128), (dict(average=49000.0, price=650.0), 49000.0)])
def test_the_price_of_the_fill_is_what_was_paid_for_a_coin(said, price):
    s = buy(dict(status="closed", filled=0.0128, **said), exchange_id="toobit")
    assert s.strategy.entry_price(s.strategy.symbols[0]) == pytest.approx(price)


@pytest.mark.parametrize("name", ["htx", "lbank", "xt"])
def test_where_the_stream_tells_money_the_coins_are_asked_for(name):
    s = buy(NOTHING, dict(status="closed", filled=649.5, remaining=0.5),
            exchange_id=name, rest=[dict(status="open"), PART, PART, ALL])
    assert [i for i in s.before_close if i != "ACCEPTED"] == ["PARTIALLY_FILLED", "FILLED"]
    # Twice because the stream has opened, and then until the end.
    assert (s.held, s.errors, s.exchange.asked) == (0.0129, [], 2 + 3)


def test_the_end_on_the_stream_is_enough_to_ask():
    s = buy(NOTHING, dict(status="canceled"), exchange_id="htx",
            rest=[dict(status="open"), {**PART, "status": "canceled"}])
    assert [i for i in s.before_close if i != "ACCEPTED"] == ["PARTIALLY_FILLED", "CANCELED"]
    assert s.held == 0.005


def test_nothing_is_asked_of_an_order_that_has_bought_nothing_yet():
    def asked(*updates):
        return buy(*updates, exchange_id="htx").exchange.asked
    assert asked(NOTHING) == asked()


def test_the_questions_end_with_close():
    # play() looks for what is left running.
    buy(NOTHING, dict(status="closed", filled=649.5), exchange_id="htx", wait=0.0)


def test_an_exchange_that_never_tells_what_was_bought_is_told_of():
    s = buy(dict(status="closed", filled=649.5), exchange_id="htx", wait=60.0)
    assert s.held == 0.0
    assert [e for _, e in s.errors if "has not said how much market order" in e]


@pytest.mark.parametrize("name", ["htx", "lbank", "xt"])
def test_other_orders_there_are_read_from_the_stream(name):
    x = Shop()

    async def script(s):
        s.strategy.limit_buy(50000.0, 0.5)
        await asyncio.sleep(1)
        asked = x.asked
        x.stream(type="limit", status="closed", filled=0.5, average=50000.0, remaining=0.0)
        await asyncio.sleep(1)
        assert (s.position, x.asked) == (0.5, asked)
    play(script, x, exchange_id=name)


@pytest.mark.parametrize("name", ["bithumb", "upbit"])
def test_what_ccxt_leaves_out_is_taken_from_the_answer(name):
    info = {"executed_volume": "0.0129", "executed_funds": "645"}
    s = buy(dict(status="closed", filled=None, price=650.0, info=info), exchange_id=name)
    assert s.held == 0.0129
    assert s.strategy.entry_price(s.strategy.symbols[0]) == pytest.approx(50000.0)


def test_a_sum_of_the_user_is_counted_in_coins_as_well():
    for size, params in ((0.013, {"cost": 650.0}),
                         (650.0, {"createMarketBuyOrderRequiresPrice": False})):
        s = buy({**PART, "remaining": 0.0}, ALL, size=size, broker=_with(params))
        assert s.exchange.tickers == []
        assert [i for i in statuses(s) if i != "ACCEPTED"] == ["PARTIALLY_FILLED", "FILLED"]
        assert s.held == 0.0129


def test_a_sum_in_the_word_of_the_exchange_is_counted_in_coins_as_well():
    s = buy({**PART, "remaining": 0.0}, ALL, exchange_id="luno",
            broker=_with({"counter_volume": 650.0}))
    assert [i for i in statuses(s) if i != "ACCEPTED"] == ["PARTIALLY_FILLED", "FILLED"]


def test_a_sum_of_the_user_is_known_to_be_spent():
    spent = dict(status="canceled", filled=0.01299, average=50000.0, cost=649.5)
    for size, params in ((0.013, {"cost": 650.0}),
                         (650.0, {"createMarketBuyOrderRequiresPrice": False})):
        s = buy(spent, size=size, broker=_with(params))
        assert statuses(s)[-1] == "FILLED"


def test_the_answer_to_the_placement_is_read_in_the_same_way():
    x = Shop()

    async def says(placed):
        return {**placed, "remaining": 400.0, "price": 650.0, **ALL, "average": None}
    x._answer = says
    s = buy(x=x)
    assert (statuses(s), s.held) == (["FILLED"], 0.0129)
    x = Shop()

    async def says_part(placed):
        return {**placed, **PART, "remaining": 0.0}
    x._answer = says_part
    s = buy(ALL, x=x)
    assert statuses(s) == ["PARTIALLY_FILLED", "FILLED"]


def test_a_price_that_is_a_sum_is_not_told():
    s = buy(dict(status="open", filled=0.005, price=650.0), ALL)
    (part,) = [fill for _, status, *fill in s.strategy.heard if status == "PARTIALLY_FILLED"]
    assert part == [0.005, 0.0]
    assert s.strategy.entry_price(s.strategy.symbols[0]) == pytest.approx(50000.0)


def _with(params):
    class Mine(wire.CcxtBroker):
        def order_params(self, ccxt_sym, sig):
            return {**super().order_params(ccxt_sym, sig), **params}
    return Mine


def test_the_fee_in_the_coin_comes_off_what_was_bought():
    fee = {"cost": 0.0000129, "currency": "BTC"}
    s = buy({**ALL, "fee": fee})
    assert (statuses(s).count("FILLED"), s.held) == (1, 0.0128871)
    assert [fill[:1] for _, status, *fill in s.strategy.heard if status == "FILLED"] == [[0.0129]]


@pytest.mark.parametrize("name", ["gate", "htx"])
def test_close_waits_for_what_was_bought(name):
    x = Shop()
    x.rest = [PART, ALL]

    async def script(s):
        s.strategy.market_buy(0.013)
        await asyncio.sleep(0)
    s = play(script, x, exchange_id=name)
    assert (statuses(s)[-1], round(s.position, 8), s.errors) == ("FILLED", 0.0129, [])


def frame(event, filled, money, state="NEW", kind="MARKET", fill="0"):
    market = kind == "MARKET"
    return {"symbol": "BTC_USDT", "type": kind, "quantity": "0" if market else "0.0129",
            "orderId": "100", "tradeFee": "0", "clientOrderId": "", "feeCurrency": "BTC",
            "eventType": event, "side": "BUY", "filledQuantity": filled, "filledAmount": money,
            "matchRole": "TAKER", "state": state, "tradeTime": 1, "tradeAmount": "0",
            "createTime": 1, "price": "0" if market else "50000", "tradeQty": fill,
            "tradePrice": "50000", "tradeId": filled, "ts": 1}


@pytest.mark.parametrize("kind", ["MARKET", "LIMIT"])
@pytest.mark.parametrize("placed", [True, False], ids=["from the first", "missed the first"])
@pytest.mark.parametrize("end, last", [
    (("trade", "0.0129", "645", "FILLED"), "FILLED"),
    (("canceled", "0.005", "250", "PARTIALLY_CANCELED"), "CANCELED")])
def test_poloniex_counts_coins(kind, placed, end, last):
    """What ccxt itself makes of the messages there is money, or a fill twice."""
    parser = wire.real_exchange("poloniex", "spot")
    frames = [frame("trade", "0.005", "250", "PARTIALLY_FILLED", kind), frame(*end, kind)]
    if placed:
        frames.insert(0, frame("place", "0", "0", kind=kind))
    (market,) = [m["id"] for m in parser.markets.values() if m["spot"]]
    client = SimpleNamespace(resolve=lambda *_: None)
    updates = []
    for raw in frames:
        parser.handle_order(client, {"channel": "orders", "data": [{**raw, "symbol": market}]})
        updates.append({**parser.orders[-1], "id": "100", "symbol": BTC})
        updates[-1]["trades"] = list(updates[-1].get("trades") or ())
    x = Shop()

    async def script(s):
        if kind == "LIMIT":
            s.strategy.limit_buy(50000.0, 0.0129)
        else:
            s.strategy.market_buy(0.0129)
        await asyncio.sleep(1)
        for update in updates:
            x.stream(**update)
            await asyncio.sleep(0.5)
    s = play(script, x, exchange_id="poloniex")
    assert statuses(s)[-1] == last
    assert round(s.position, 8) == float(end[1])
    assert s.strategy.entry_price(s.strategy.symbols[0]) == pytest.approx(50000.0)


# --------------------------------------------------------------------------
# While the price is asked for


def test_an_order_cancelled_before_its_price_is_known_is_not_sent():
    x = Shop()
    x.ticker_takes = 5.0

    async def script(s):
        oid = s.strategy.market_buy(0.013)
        await asyncio.sleep(1)
        s.strategy.cancel_order(oid)
        await asyncio.sleep(10)
        assert (x.calls, statuses(s), s.errors) == ([], ["CANCELED"], [])
    play(script, x, exchange_id="gate")


def test_close_says_that_an_order_without_a_price_was_not_sent():
    x = Shop()
    x.ticker_takes = 1000.0

    async def script(s):
        s.strategy.market_buy(0.013)
        await asyncio.sleep(1)
    s = play(script, x, exchange_id="gate")
    assert x.calls == [] and statuses(s) == ["REJECTED"]
    assert [("stopped waiting for the ticker" in str(e), "not known whether" in str(e))
            for e in s.errors] == [(True, False)]


def test_other_orders_do_not_wait_for_the_price():
    x = Shop()
    x.ticker_takes = 5.0

    async def script(s):
        resting = s.strategy.limit_buy(40000.0, 1.0)
        await asyncio.sleep(1)
        s.strategy.market_buy(0.013)
        s.strategy.market_sell(0.5)
        s.strategy.cancel_order(resting)
        await asyncio.sleep(1)
        assert [c[0] for c in x.calls] == ["create", "create", "cancel"]
        assert x.created()[1] == ("market", "sell", 0.5, None)
        start = now()
        await asyncio.sleep(5)
        assert x.created()[2] == ("market", "buy", 0.013, 50000.0) and now() - start <= 5
    play(script, x, exchange_id="gate")


def test_closing_a_position_buys_by_the_sum():
    x = Shop()

    async def script(s):
        s.broker._on_signal(SimpleNamespace(
            order_type="CLOSE_POSITION", side="buy", symbol=s.strategy.symbols[0], order_id=77,
            quantity=0.013, price=0.0, trigger_price=0.0, reduce_only=False, post_only=False))
        await asyncio.sleep(1)
        assert x.created() == [("market", "buy", 0.013, 50000.0)]
    play(script, x, exchange_id="gate")


@pytest.mark.parametrize("amount, is_found", [
    (650.0, True), (0.013, True), (0.0129, False), (None, False)])
def test_an_order_whose_answer_is_lost_is_found_by_the_sum_or_the_coins(amount, is_found):
    x = Shop()
    x.loses = "the answer"

    async def script(s):
        s.strategy.market_buy(0.013)
        await asyncio.sleep(0.05)
        x.orders["100"].update(amount=amount, clientOrderId=None)
        x.rest = [ALL]
        await asyncio.sleep(60)
        x.stream(**ALL)
        await asyncio.sleep(1)
        assert len(x.created()) == 1, "it is not sent again"
        assert round(s.position, 8) == (0.0129 if is_found else 0.0)
        # Another size may be the coins that were bought: it is named, and not taken.
        assert is_found != any("it may be one of these ccxt orders: 100" in e for _, e in s.errors)
    play(script, x, exchange_id="lbank")
