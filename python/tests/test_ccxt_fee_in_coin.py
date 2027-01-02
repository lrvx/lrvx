"""The fee that a spot exchange takes out of the coins bought.

Of 1 BTC bought the account got 0.999, the position of the strategy was 1.0, and
the exchange refused the order that sold all of it: there was not enough BTC.

The exchange here keeps the coins of the account, and sells no more than it has.
"""
from __future__ import annotations

import asyncio
import os
import sys

import pytest

sys.path.insert(0, os.path.dirname(__file__))

import lrvx  # noqa: E402
import lrvx.ccxt  # noqa: E402
from support.fake_ccxt import InsufficientFunds, RequestTimeout  # noqa: E402
from test_ccxt_contract_sizes import market  # noqa: E402
from test_ccxt_initial_position import PERP, Account  # noqa: E402
from test_ccxt_run_again import again, of  # noqa: E402
from test_ccxt_start_stop import BTC, Exchange, Trader, play  # noqa: E402


class Spot(Account):
    """``tells`` is where the fee is found: "total" in the order, for all that is
    filled of it, "last" in the order for the last fill, as Binance streams it,
    "trades" in the list of trades only, or "nowhere"."""

    def __init__(self, tells="total", have=0.0, fee_in="BTC", rate=0.001, step=0.00001,
                 lists="fetchOrderTrades", sells_cost=False):
        super().__init__({"BTC": {"total": have}}, BTC)
        self.steps[BTC] = (step, 0.01)
        self.markets[BTC]["precision"]["amount"] = step
        self.tells, self.fee_in, self.rate, self.sells_cost = tells, fee_in, rate, sells_cost
        self.has.update({"fetchOrderTrades": False, "fetchMyTrades": False})
        if lists:
            self.has[lists] = True
        self.trades, self.refused, self.asked_trades = [], [], []
        self.fail_trades, self.lag = None, 0.0

    @property
    def have(self):
        return self.coins["BTC"]["total"]

    def _create(self, params, sym, type_, side, qty, price):
        qty = float(self.amount_to_precision(sym, qty))
        if side == "sell" and qty > self.have + 1e-12:
            self.refused.append(qty)
            raise InsufficientFunds(f"have {self.have}, order {qty}")
        market_at, self.fill_market_at = self.fill_market_at, None
        placed = super()._create(params, sym, type_, side, qty, price)
        self.fill_market_at = market_at
        if type_ == "market":
            self._apply_fill(self.orders[placed["id"]], qty, market_at)
        return self.said(placed["id"])

    def _apply_fill(self, order, qty, price):
        super()._apply_fill(order, qty, price)
        buys = order["side"] == "buy"
        fee = qty * self.rate if buys or self.sells_cost else 0.0
        self.trades.append({
            "order": order["id"], "amount": qty, "price": price, "at": self.now(),
            "fee": {"currency": self.fee_in if buys or self.sells_cost else "USDT", "cost": fee}})
        kept = fee if self.fee_in in ("BTC", "UBTC") else 0.0
        self.coins["BTC"]["total"] = round(self.have + (qty if buys else -qty) - kept, 10)

    @staticmethod
    def now():
        return asyncio.get_running_loop().time()

    def said(self, oid):
        """The order as the exchange tells of it."""
        o = dict(self.orders[oid])
        mine = [t for t in self.trades if t["order"] == oid]
        if mine and self.tells == "total":
            o["fee"] = {"currency": self.fee_in if o["side"] == "buy" else "USDT",
                        "cost": sum(t["fee"]["cost"] for t in mine)}
        elif mine and self.tells == "last":
            o["fee"] = dict(mine[-1]["fee"])
            o["info"] = {"n": str(mine[-1]["fee"]["cost"]), "l": str(mine[-1]["amount"])}
        return o

    def push(self, oid):
        self._queue("orders").put_nowait([self.said(oid)])

    async def fetch_order(self, oid, sym=None, params=None):
        await super().fetch_order(oid, sym, params)
        return self.said(oid)

    async def fetch_order_trades(self, oid, sym=None):
        assert self.has["fetchOrderTrades"]
        return [t for t in await self._trades(oid) if t["order"] == oid]

    async def fetch_my_trades(self, sym=None):
        assert self.has["fetchMyTrades"]
        return await self._trades("all")

    async def _trades(self, what):
        self.asked_trades.append(what)
        await self._wait("trades")
        if self.fail_trades:
            raise self.fail_trades
        told = [dict(t) for t in self.trades if t["at"] + self.lag <= self.now()]
        if self.tells == "nowhere":
            for t in told:
                t["fee"] = None
        return told


class Positions(Trader):
    """Notes what it holds at every fill."""

    def __init__(self, symbols, **does):
        super().__init__(symbols, **does)
        self.held = []

    def on_fill(self, ctx, event):
        self.held.append((event.fill_qty, round(ctx.position, 8)))
        super().on_fill(ctx, event)


def trade(script, x, trader=Positions, **options):
    async def with_exchange(s):
        # The broker reads the account first.
        await asyncio.sleep(1)
        await script(s, x)
    return play(with_exchange, x, trader=trader, **options)


def held(s):
    return round(s.position, 8)


async def buy_and_wait(s, x=None, size=1.0):
    s.strategy.market_buy(size)
    await asyncio.sleep(20)


async def tell_again(s, x):
    """The orders stream tells of the first order, now with its fee."""
    x.tells = "total"
    # There is a stream while an order is open.
    s.strategy.limit_buy(50.0, 1.0)
    await asyncio.sleep(1)
    x.push("100")
    await asyncio.sleep(1)
    assert not x._unheard


@pytest.mark.parametrize("tells", ["total", "last", "trades"])
@pytest.mark.parametrize("leave", [lambda s: s.market_sell(s.position(s.symbols[0])),
                                   lambda s: s.close_position()], ids=["sell", "close"])
def test_all_that_was_bought_can_be_sold(tells, leave):
    async def script(s, x):
        await buy_and_wait(s)
        assert held(s) == x.have == 0.999
        assert s.strategy.entry_price(s.strategy.symbols[0]) == 100.0
        leave(s.strategy)
        await asyncio.sleep(1)

    x = Spot(tells)
    s = trade(script, x)
    # A fill says what was traded.
    assert s.strategy.held == [(1.0, 1.0 if tells == "trades" else 0.999), (0.999, 0.0)]
    assert held(s) == x.have == 0.0
    assert x.refused == s.errors == []


def test_all_of_it_can_be_sold_in_on_fill():
    def leave(s):
        if s.position(s.symbols[0]) > 0:
            s.close_position()

    x = Spot()
    s = trade(buy_and_wait, x, Trader, does={"FILLED": leave})
    assert [status for _, status, *_ in s.strategy.heard] == ["FILLED", "FILLED"]
    assert held(s) == x.have == 0.0 and x.refused == s.errors == []


@pytest.mark.parametrize("currency", ["USDT", "BNB"])
@pytest.mark.parametrize("tells", ["total", "last", "trades"])
def test_a_fee_in_another_currency_changes_nothing(tells, currency, caplog):
    async def script(s, x):
        await buy_and_wait(s)
        assert held(s) == x.have == 1.0
        await buy_and_wait(s)
        assert held(s) == x.have == 2.0

    x = Spot(tells, fee_in=currency)
    s = trade(script, x)
    # Where one trade has its fee in the quote, all of them do. BNB may run out.
    assert len(x.asked_trades) == {("trades", "USDT"): 1, ("trades", "BNB"): 2}.get(
        (tells, currency), 0)
    assert s.errors == [] and not caplog.records


@pytest.mark.parametrize("tells, seen", [
    ("total", [(0.4, 0.3996), (0.35, 0.74925), (0.25, 0.999)]),
    ("last", [(0.4, 0.3996), (0.35, 0.74925), (0.25, 0.999)]),
    ("trades", [(0.4, 0.4), (0.35, 0.7496), (0.25, 0.99925)])])
def test_every_part_of_an_order_has_its_fee(tells, seen):
    async def script(s, x):
        s.strategy.limit_buy(99.0, 1.0)
        await asyncio.sleep(1)
        for size in (0.4, 0.35, 0.25):
            x.fill("100", size, 99.0)
            x.push("100")
            await asyncio.sleep(20)
            assert held(s) == x.have
        s.strategy.close_position()
        await asyncio.sleep(1)

    x = Spot(tells)
    s = trade(script, x)
    assert [(pytest.approx(qty), position) for qty, position in seen] + [(0.999, 0.0)] \
        == s.strategy.held
    assert held(s) == x.have == 0.0 and x.refused == s.errors == []


def test_a_fee_that_is_told_with_the_last_fill_is_of_all_of_them():
    async def script(s, x):
        s.strategy.limit_buy(99.0, 1.0)
        await asyncio.sleep(1)
        x.tells = "nowhere"
        x.fill("100", 0.6, 99.0)
        await asyncio.sleep(0.1)
        assert held(s) == 0.6
        x.tells = "total"
        x.fill("100", 0.4, 99.0)
        await asyncio.sleep(0.1)
        assert held(s) == x.have == 0.999

    s = trade(script, Spot(lists=None))
    assert [position for _, position in s.strategy.held] == [0.6, 0.999] and s.errors == []


def test_a_missed_update_with_the_fee_of_one_fill():
    """What was paid for the fill before is in the trades."""
    async def script(s, x):
        s.strategy.limit_buy(99.0, 1.0)
        await asyncio.sleep(1)
        x.fill_unseen("100", 0.6, 99.0)
        x.fill("100", 0.4, 99.0)
        await asyncio.sleep(0.1)
        assert held(s) == 1.0
        await asyncio.sleep(1)
        assert held(s) == x.have == 0.999

    x = Spot("last")
    s = trade(script, x)
    assert x.asked_trades == ["100"] and s.errors == []


def test_the_fee_of_one_fill_says_nothing_of_those_before(caplog):
    async def script(s, x):
        s.strategy.limit_buy(99.0, 1.0)
        await asyncio.sleep(1)
        for x.tells, size in ("nowhere", 0.6), ("last", 0.4):
            x.fill("100", size, 99.0)
            await asyncio.sleep(1)
        assert held(s) == 1.0

    trade(script, Spot(lists=None))
    assert len(caplog.records) == 1


def test_an_older_update_does_not_tell_the_fee():
    async def script(s, x):
        s.strategy.limit_buy(99.0, 1.0)
        await asyncio.sleep(1)
        x.fill_unseen("100", 0.3, 99.0)
        older = x.said("100")
        x.tells = "nowhere"
        x.fill("100", 0.3, 99.0)
        await asyncio.sleep(0.1)
        x._queue("orders").put_nowait([older])
        await asyncio.sleep(0.1)
        assert held(s) == 0.6

    trade(script, Spot(lists=None))


def test_the_exchange_may_have_its_own_name_for_the_coin():
    async def script(s, x):
        x.markets[BTC]["baseName"] = "UBTC"
        await buy_and_wait(s)
        assert held(s) == x.have == 0.999

    assert trade(script, Spot(fee_in="UBTC")).errors == []


def test_the_same_fee_is_taken_once():
    """From the trades, and from the order that tells of it later."""
    async def script(s, x):
        await buy_and_wait(s)
        assert x.asked_trades == ["100"] and held(s) == 0.999
        for _ in range(2):
            await tell_again(s, x)
        assert held(s) == x.have == 0.999

    x = Spot("trades")
    assert trade(script, x).errors == []


def test_a_fee_that_grows_is_taken_to_the_end():
    async def script(s, x):
        s.strategy.limit_buy(99.0, 1.0)
        await asyncio.sleep(1)
        x.fill_unseen("100", 0.5, 99.0)
        for cost in (0.0, 0.0002, 0.0005, 0.0002):
            x._queue("orders").put_nowait([dict(x.orders["100"], fee={
                "currency": "BTC", "cost": cost})])
            await asyncio.sleep(0.1)
            seen.append(held(s))

    seen = []
    trade(script, Spot("nowhere"))
    assert seen == [0.5, 0.4998, 0.4995, 0.4995]


def test_a_rebate_in_the_coin_is_added():
    async def script(s, x):
        s.strategy.limit_buy(99.0, 1.0)
        await asyncio.sleep(1)
        for size in (0.5, 0.5):
            x.fill("100", size, 99.0)
            await asyncio.sleep(1)
        assert held(s) == x.have == 1.0002
        s.strategy.close_position()
        await asyncio.sleep(1)

    x = Spot(rate=-0.0002)
    s = trade(script, x)
    assert s.strategy.held == [(0.5, 0.5001), (0.5, 1.0002), (1.0002, 0.0)]
    assert x.have == 0.0 and s.errors == []


def test_a_sale_that_costs_coins():
    async def script(s, x):
        await buy_and_wait(s)
        s.strategy.market_sell(0.5)
        await asyncio.sleep(1)
        assert held(s) == x.have == 0.4985

    # An order to sell says the fee in BTC.
    class Costs(Spot):
        def said(self, oid):
            return {**super().said(oid), "fee": self.trades[-1]["fee"]}

    assert trade(script, Costs(sells_cost=True)).errors == []


# ── What is left of a closed position ────────────────────────────────


def test_what_is_less_than_a_step_is_no_position():
    async def script(s, x):
        await buy_and_wait(s)
        assert held(s) == 0.999
        s.strategy.market_sell(s.position)
        await asyncio.sleep(1)
        assert held(s) == 0.0 and x.have == 0.009
        await buy_and_wait(s)
        assert held(s) == 0.999

    s = trade(script, Spot(step=0.01))
    assert s.strategy.held == [(1.0, 0.999), (0.99, 0.0), (1.0, 0.999)] and s.errors == []


def test_what_is_less_than_a_step_stays_until_something_is_sold():
    async def script(s, x):
        for position in (0.00999, 0.01998):
            await buy_and_wait(s, size=0.01)
            assert held(s) == position

    assert trade(script, Spot(step=0.01)).errors == []


def test_a_partial_sale_leaves_the_rest():
    async def script(s, x):
        await buy_and_wait(s)
        s.strategy.market_sell(0.5)
        await asyncio.sleep(1)
        assert held(s) == x.have == 0.499

    trade(script, Spot(step=0.01))


@pytest.mark.parametrize("tells", ["total", "trades"])
@pytest.mark.parametrize("step", [0.00001, 0.01])
def test_a_short_that_is_bought_back(tells, step):
    """The strategy sold coins that were on the account before."""
    async def script(s, x):
        s.strategy.market_sell(1.0)
        await asyncio.sleep(1)
        await buy_and_wait(s)
        assert held(s) == 0.0
        # The next position does not count what is gone.
        await buy_and_wait(s)
        assert held(s) == 0.999

    s = trade(script, Spot(tells, have=2.0, step=step), spot_position="zero")
    assert s.strategy.held[:2] == [(1.0, -1.0), (1.0, 0.0)] and s.errors == []


def test_a_short_that_is_bought_back_in_two_orders():
    async def script(s, x):
        s.strategy.market_sell(1.0)
        await asyncio.sleep(1)
        await buy_and_wait(s, size=0.5)
        assert held(s) == -0.5005
        s.strategy.close_position()
        await asyncio.sleep(1)
        assert held(s) == 0.0

    assert trade(script, Spot(have=2.0), spot_position="zero").errors == []


@pytest.mark.parametrize("tells", ["total", "trades"])
def test_as_much_sold_as_bought_is_no_position(tells):
    """The coins that were on the account before pay the fee."""
    async def script(s, x):
        for _ in range(3):
            await buy_and_wait(s)
            assert held(s) == 0.999
            s.strategy.market_sell(1.0)
            await asyncio.sleep(1)
            assert held(s) == 0.0

    x = Spot(tells, have=2.0)
    s = trade(script, x, spot_position="zero")
    assert x.have == 1.997 and s.errors == []


def test_a_position_that_turns_over():
    async def script(s, x):
        await buy_and_wait(s)
        s.strategy.market_sell(1.5)
        await asyncio.sleep(1)
        assert held(s) == -0.501
        await buy_and_wait(s, size=1.5)
        assert held(s) == 0.9975
        assert s.strategy.entry_price(s.strategy.symbols[0]) == 100.0

    assert trade(script, Spot(have=2.0), spot_position="zero").errors == []


def test_a_position_that_turns_over_and_back():
    async def script(s, x):
        await buy_and_wait(s)
        s.strategy.market_sell(1.5)
        await asyncio.sleep(1)
        await buy_and_wait(s, size=0.5)
        assert held(s) == 0.0

    assert trade(script, Spot(have=2.0), spot_position="zero").errors == []


def test_a_rest_that_no_fee_has_left_stays():
    async def script(s, x):
        s.strategy.limit_buy(99.0, 1.0)
        await asyncio.sleep(1)
        x.fill("100", 0.995, 99.0)
        await asyncio.sleep(1)
        s.strategy.close_position()
        await asyncio.sleep(1)
        assert held(s) == x.have == 0.005

    assert trade(script, Spot(step=0.01, fee_in="USDT")).errors == []


@pytest.mark.parametrize("step", [0.00001, 0.01])
@pytest.mark.parametrize("parts", [(1.0,), (0.99, 0.01), (0.5, 0.49, 0.01)])
def test_the_parts_of_an_order_leave_what_one_fill_would(parts, step):
    """The account had coins before, so that as much can be sold as was bought."""
    async def script(s, x):
        await buy_and_wait(s)
        s.strategy.limit_sell(101.0, 1.0)
        await asyncio.sleep(1)
        for part in parts:
            x.fill("101", part, 101.0)
            await asyncio.sleep(1)
        assert held(s) == 0.0
        # Another order is another position.
        s.strategy.market_sell(0.01)
        await asyncio.sleep(1)
        assert held(s) == -0.01

    s = trade(script, Spot(have=2.0, step=step), spot_position="zero")
    assert len(s.strategy.held) == len(parts) + 2 and s.errors == []


@pytest.mark.parametrize("parts", [(1.5,), (0.99, 0.51), (0.99, 0.01, 0.5)])
def test_the_parts_of_an_order_that_turns_the_position_over(parts):
    async def script(s, x):
        await buy_and_wait(s)
        s.strategy.limit_sell(101.0, 1.5)
        await asyncio.sleep(1)
        for part in parts:
            x.fill("101", part, 101.0)
            await asyncio.sleep(1)
        assert held(s) == -0.501
        assert s.strategy.entry_price(s.strategy.symbols[0]) == 101.0

    assert trade(script, Spot(have=2.0, step=0.01), spot_position="zero").errors == []


def test_another_order_does_not_go_on_from_the_rest():
    async def script(s, x):
        await buy_and_wait(s)
        for size, left in ((0.99, 0.0), (0.01, -0.01)):
            s.strategy.market_sell(size)
            await asyncio.sleep(1)
            assert held(s) == left

    assert trade(script, Spot(have=2.0, step=0.01), spot_position="zero").errors == []


def test_a_position_sold_before_its_fee_was_known():
    async def script(s, x):
        s.strategy.market_buy(1.0)
        await asyncio.sleep(0.15)
        s.strategy.market_sell(1.0)
        await asyncio.sleep(20)
        assert x.asked_trades == ["100"] and held(s) == 0.0

    assert trade(script, Spot("trades", have=2.0), spot_position="zero").errors == []


@pytest.mark.parametrize("step, events", [
    # The late fee of the purchase comes between two parts of the sale.
    (0.01, [(1, 1.0, 0.005, 0.995), (2, -0.99, 0.0, 0.0), (1, 0.0, 0.002, 0.0),
            (2, -0.01, 0.0, 0.0)]),
    # The late fee is all that was left. It has no part in the next position.
    (0.0, [(1, 1.0, 0.0, 1.0), (2, -0.999, 0.0, 0.001), (1, 0.0, 0.001, 0.0),
           (3, 1.0, 0.0, 1.0), (4, -1.001, 0.0, -0.001)]),
    # Each part of the sale has a rebate, told with it or after it.
    (0.0, [(1, 1.0, 0.001, 0.999), (2, -0.5, -0.001, 0.5), (2, -0.499, -0.001, 0.0)]),
    (0.0, [(1, 1.0, 0.001, 0.999), (2, -0.5, 0.0, 0.499), (2, 0.0, -0.001, 0.5),
           (2, -0.499, 0.0, 0.0)]),
])
def test_what_is_left_after_each_fill(step, events):
    runner, strategy, sym, _ = runner_with(lot_size=step or None)
    orders = {}
    for order, fill, fee, left in events:
        side = "buy" if order in (1, 3) else "sell"
        if order not in orders:
            orders[order] = getattr(strategy, f"market_{side}")(1.0)
        runner.on_order_event(orders[order], sym, side, "PARTIALLY_FILLED", "market", abs(fill),
                              100.0, base_fee=fee)
        assert round(strategy.position(sym), 8) == left, (order, fill)
    runner.stop()


@pytest.mark.parametrize("step", [0.00000001, 0.00001])
def test_a_rebate_as_large_as_what_is_left_after_a_late_fee(step):
    """The fee of the purchase comes between two parts of a sale with a rebate."""
    async def script(s, x):
        s.strategy.market_buy(1.0)
        await asyncio.sleep(0.1)
        x.rate = -0.0002
        s.strategy.limit_sell(101.0, 0.9991)
        await asyncio.sleep(0.1)
        x.fill("101", 0.5, 101.0)
        await asyncio.sleep(0.1)
        assert held(s) == 0.5001
        await asyncio.sleep(20)
        assert held(s) == 0.4991
        x.fill("101", 0.4991, 101.0)
        await asyncio.sleep(1)
        assert held(s) == round(x.have - 1.0, 8) == 0.00009982

    class Rebates(Spot):
        def said(self, oid):
            o = super().said(oid)
            if o["side"] == "sell":
                o["fee"] = {"currency": "BTC", "cost": sum(
                    t["fee"]["cost"] for t in self.trades if t["order"] == oid)}
            return o

    x = Rebates("trades", have=1.0, step=step, sells_cost=True)
    assert trade(script, x, spot_position="zero").errors == []


def test_a_late_fee_is_no_event_of_the_strategy():
    async def script(s, x):
        s.strategy.market_buy(1.0)
        await asyncio.sleep(0.15)
        heard = list(s.strategy.heard)
        assert heard and held(s) == 1.0
        await asyncio.sleep(20)
        assert held(s) == 0.999 and s.strategy.heard == heard

    assert trade(script, Spot("trades")).errors == []


def test_a_late_fee_that_turns_the_position_over_has_its_price():
    async def script(s, x):
        x.lag = 10.0
        s.strategy.market_buy(1.0)
        await asyncio.sleep(1)
        x.rate = 0.0
        s.strategy.limit_buy(99.0, 0.0005)
        await asyncio.sleep(1)
        x.fill("101", 0.0005, 99.0)
        await asyncio.sleep(1)
        s.strategy.market_sell(1.0)
        await asyncio.sleep(1)
        sym = s.strategy.symbols[0]
        assert held(s) == 0.0005 and s.strategy.entry_price(sym) < 100.0
        await asyncio.sleep(40)
        assert (held(s), s.strategy.entry_price(sym)) == (-0.0005, 100.0)

    assert trade(script, Spot("trades", have=1.0), spot_position="zero").errors == []


def test_a_stop_that_triggers_and_fills_in_one_update_has_its_fee():
    async def script(s, x):
        s.strategy.stop_limit("buy", 101.0, 101.0, 1.0)
        await asyncio.sleep(1)
        x._apply_fill(x.orders["100"], 1.0, 101.0)
        s.broker._dispatch_order_update({**x.said("100"), "triggered": True})
        assert [status for _, status, *_ in s.strategy.heard][-2:] == ["TRIGGERED", "FILLED"]
        assert held(s) == x.have == 0.999

    assert trade(script, Spot()).errors == []


@pytest.mark.parametrize("step, lot", [
    (0.01, 0.01), (1e-8, 1e-8), (1e-9, None)])
def test_the_registry_knows_the_step_of_a_spot_symbol(step, lot):
    async def script(s, x):
        assert s.broker._registry.lot_size(s.strategy.symbols[0]) == lot

    trade(script, Spot(step=step))


# ── Trades ───────────────────────────────────────────────────────────


@pytest.mark.parametrize("lists", ["fetchOrderTrades", "fetchMyTrades"])
def test_the_trades_of_the_order_are_asked_for(lists):
    async def script(s, x):
        s.strategy.market_buy(1.0)
        s.strategy.market_buy(2.0)
        await asyncio.sleep(20)
        assert held(s) == x.have == 2.997

    x = Spot("trades", lists=lists)
    s = trade(script, x)
    assert x.asked_trades == (["100", "101"] if lists == "fetchOrderTrades" else ["all"] * 2)
    assert s.errors == []


def test_a_trade_that_is_listed_late_is_waited_for(caplog):
    async def script(s, x):
        x.lag = 3.0
        await buy_and_wait(s)
        assert held(s) == x.have == 0.999

    x = Spot("trades")
    s = trade(script, x)
    assert len(x.asked_trades) == 3 and s.errors == [] and not caplog.records


def test_an_order_is_asked_about_once_at_a_time():
    async def script(s, x):
        s.strategy.limit_buy(99.0, 1.0)
        await asyncio.sleep(1)
        for size in (0.4, 0.35, 0.25):
            x.fill("100", size, 99.0)
            await asyncio.sleep(0.05)
        await asyncio.sleep(20)
        assert x.asked_trades == ["100"] and held(s) == x.have == 0.999

    assert trade(script, Spot("trades")).errors == []


def test_nothing_is_asked_when_the_stream_tells_the_fee_soon():
    async def script(s, x):
        s.strategy.limit_buy(99.0, 1.0)
        await asyncio.sleep(1)
        x.tells = "nowhere"
        x.fill("100", 0.5, 99.0)
        await asyncio.sleep(0.1)
        x.tells = "total"
        x.push("100")
        await asyncio.sleep(20)
        assert x.asked_trades == [] and held(s) == x.have == 0.4995

    assert trade(script, Spot()).errors == []


def test_a_new_fill_is_asked_about_as_many_times(caplog):
    async def script(s, x):
        s.strategy.limit_buy(99.0, 1.0)
        await asyncio.sleep(1)
        x.fail_trades = RequestTimeout("slow")
        x.fill("100", 0.5, 99.0)
        # The last of the four questions is asked after 14.5 seconds.
        await asyncio.sleep(14)
        x.fill("100", 0.5, 99.0)
        await asyncio.sleep(1)
        assert len(x.asked_trades) >= 4
        x.fail_trades = None
        await asyncio.sleep(5)
        assert held(s) == x.have == 0.999

    assert trade(script, Spot("trades")).errors == [] and not caplog.records


def test_a_question_that_fails_is_asked_again(caplog):
    async def script(s, x):
        x.fail_trades = RequestTimeout("slow")
        s.strategy.market_buy(1.0)
        await asyncio.sleep(1)
        x.fail_trades = None
        await asyncio.sleep(1)
        assert held(s) == 0.999

    assert trade(script, Spot("trades")).errors == [] and not caplog.records


def test_a_fee_told_while_the_question_fails_is_known(caplog):
    async def script(s, x):
        s.strategy.limit_buy(50.0, 1.0)
        x.fail_trades = RequestTimeout("slow")
        s.strategy.market_buy(1.0)
        await asyncio.sleep(0.1)
        x.latency = 2
        await asyncio.sleep(1)
        assert x.asked_trades and held(s) == 1.0
        x.tells = "total"
        x.push("101")
        await asyncio.sleep(20)
        assert held(s) == x.have == 0.999

    assert trade(script, Spot("trades")).errors == [] and not caplog.records


def told(caplog):
    return [r.getMessage() for r in caplog.records]


@pytest.mark.parametrize("why, lists, asked", [
    ("neither its orders nor a list of trades on binance tell of it", None, 0),
    ("its trades do not tell of it", "fetchOrderTrades", 1)])
def test_a_fee_that_nothing_tells_of_is_warned_of_once(why, lists, asked, caplog):
    async def script(s, x):
        for position in (1.0, 2.0):
            await buy_and_wait(s)
            assert held(s) == position

    x = Spot("nowhere", lists=lists)
    s = trade(script, x)
    assert told(caplog) == [
        f"ccxt broker: the fee of order 100 in {BTC} is not known ({why}). If binance has taken it "
        "out of the coins bought, the position of the strategy is more than the account has, and "
        "an order to sell all of it is refused"]
    assert len(x.asked_trades) == asked and s.errors == []


def test_every_order_is_warned_of_while_the_trades_cannot_be_had(caplog):
    async def script(s, x):
        x.fail_trades = RequestTimeout("slow")
        for _ in range(2):
            await buy_and_wait(s)

    x = Spot("trades")
    trade(script, x)
    assert [(text.split(" in ")[0][-3:], "(RequestTimeout: slow)" in text)
            for text in told(caplog)] == [("100", True), ("101", True)]
    assert len(x.asked_trades) == 8


def test_nothing_is_asked_of_a_sale():
    async def script(s, x):
        s.strategy.market_sell(1.0)
        await asyncio.sleep(20)

    x = Spot("nowhere", have=1.0)
    trade(script, x, spot_position="zero")
    assert x.asked_trades == []


def test_a_question_under_way_ends_with_the_broker():
    async def script(s, x):
        s.strategy.market_buy(1.0)
        await asyncio.sleep(0.4)
        assert x.asked_trades == ["100"]

    # play() sees to it that no task is left.
    assert trade(script, Spot("trades")).errors == []


# ── What exchanges say ───────────────────────────────────────────────


def coin(**o):
    return lrvx.ccxt._fee_in_coin(o, {"BTC", "UBTC"}, o.pop("filled", 1.0), o.pop("before", 0.0),
                                  o.pop("fee_before", 0.0))


def paid(cost, currency="BTC", **trade):
    return {"fee": {"currency": currency, "cost": cost}, **trade}


@pytest.mark.parametrize("expected, said", [
    (None, {}),
    (None, {"fee": None, "fees": []}),
    (None, {"fee": {"currency": "BTC", "cost": None}}),
    (None, {"fee": {"cost": 0.001}}),
    (None, {"fee": {"currency": None, "cost": 0.001}}),
    (0.001, paid(0.001)),
    (0.001, paid("0.001")),
    (0.001, paid(0.001, "UBTC")),
    (0.0, paid(0.1, "USDT")),
    (0.001, {"fee": None, "fees": [{"currency": "BTC", "cost": 0.001},
                                   {"currency": "BNB", "cost": 0.2}]}),
    # Kraken: what it is worth in dollars.
    (None, {**paid(0.1, "USD"), "info": {"fee_usd_equiv": "0.1"}}),
    # Binance: of one fill.
    (0.0004, {**paid(0.0004), "info": {"n": "0.0004", "l": "1.0"}}),
    (0.001, {**paid(0.0004), "info": {"n": "0.0004", "l": "0.4"}, "before": 0.6,
             "fee_before": 0.0006}),
    (None, {**paid(0.0004), "info": {"n": "0.0004", "l": "0.4"}, "before": 0.6,
            "fee_before": None}),
    (None, {**paid(0.0004), "info": {"n": "0.0004", "l": "0.4"}, "before": 0.5,
            "fee_before": 0.0005}),
    # Trades, all of them or the last one.
    (0.001, {"trades": [paid(0.0006, amount=0.6), paid(0.0004, amount=0.4)]}),
    (0.001, {"trades": [paid(0.0004, amount=0.4)], "before": 0.6, "fee_before": 0.0006,
             **paid(0.0004)}),
    (None, {"trades": [paid(0.0004, amount=0.4)], **paid(0.0004)}),
    (0.001, {"trades": [{"amount": 1.0}], **paid(0.001)}),
])
def test_what_an_order_says_of_its_fee(expected, said):
    assert coin(**said) == (None if expected is None else pytest.approx(expected))


def test_a_fee_as_large_as_the_order_is_not_believed():
    async def script(s, x):
        await buy_and_wait(s)
        assert held(s) == 1.0

    class Wrong(Spot):
        def said(self, oid):
            return {**super().said(oid), "fee": {"currency": "BTC", "cost": 1.0}}

    trade(script, Wrong(lists=None))


# ── Another run() ────────────────────────────────────────────────────


@pytest.mark.parametrize("tells", ["total", "trades", "nowhere"])
@pytest.mark.parametrize("mode", [None, "zero", "balance"])
def test_another_run_does_not_take_the_fee_again(tells, mode):
    async def script(s, x):
        s.strategy.market_buy(1.0)
        # With trades the run ends before they are asked for.
        await asyncio.sleep(0.2)
        assert held(s) == (0.999 if tells == "total" else 1.0)
        await s.cancel_run()
        await again(s)
        known = tells != "nowhere" or mode == "balance"
        assert held(s) == (0.999 if known else 1.0)
        await tell_again(s, x)
        assert held(s) == x.have == 0.999
        s.strategy.close_position()
        await asyncio.sleep(1)
        assert held(s) == x.have == 0.0

    x = Spot(tells)
    s = trade(script, x, spot_position=mode, reconcile=True)
    assert [where for where, _ in of(s)] == [BTC] * (tells == "nowhere" and mode == "balance")
    assert x.refused == []


@pytest.mark.parametrize("mode", [None, "zero", "balance"])
@pytest.mark.parametrize("runs", [1, 2])
def test_what_is_less_than_a_step_is_no_position_in_another_run(mode, runs):
    async def script(s, x):
        await buy_and_wait(s)
        for _ in range(runs):
            await s.cancel_run()
            await again(s)
        assert held(s) == x.have == 0.999
        s.strategy.close_position()
        await asyncio.sleep(1)
        assert held(s) == 0.0 and x.have == 0.009

    s = trade(script, Spot(step=0.01), spot_position=mode, reconcile=True)
    assert s.errors == []


def test_a_corrected_position_has_no_fees_of_before():
    async def script(s, x):
        await buy_and_wait(s)
        await s.cancel_run()
        x.coins["BTC"]["total"] = 0.5
        await again(s)
        assert held(s) == 0.5
        x.coins["BTC"]["total"] = 1.0
        s.strategy.market_sell(0.501)
        await asyncio.sleep(1)
        # As much as the fee of the purchase was, and it stays a position.
        assert held(s) == -0.001

    trade(script, Spot(), spot_position="balance", reconcile=True)


def test_the_next_run_goes_on_asking(caplog):
    async def script(s, x):
        x.fail_trades = RequestTimeout("slow")
        s.strategy.market_buy(1.0)
        await asyncio.sleep(0.2)
        await s.cancel_run()
        await s.start()
        await asyncio.sleep(2)
        assert x.asked_trades and held(s) == 1.0
        x.fail_trades = None
        await asyncio.sleep(20)
        assert held(s) == x.have == 0.999

    assert trade(script, Spot("trades"), reconcile=True).errors == [] and not caplog.records


def test_a_fee_that_the_account_has_told_is_not_asked_for(caplog):
    async def script(s, x):
        x.fail_trades = RequestTimeout("slow")
        s.strategy.market_buy(1.0)
        await asyncio.sleep(0.2)
        await s.cancel_run()
        await s.start()
        await asyncio.sleep(8)
        asked = len(x.asked_trades)
        await asyncio.sleep(30)
        assert held(s) == 0.999 and len(x.asked_trades) == asked

    trade(script, Spot("trades"), spot_position="balance", reconcile=True)
    assert not caplog.records


def test_a_fill_while_the_account_is_asked_has_its_fee():
    class Moving(Spot):
        meanwhile = None

        async def fetch_balance(self, *args):
            answer = {"BTC": dict((await super().fetch_balance(*args))["BTC"])}
            if self.meanwhile:
                self.meanwhile()
                self.meanwhile = None
            return answer

    async def script(s, x):
        def fill():
            x._apply_fill(x.orders["100"], 0.5, 99.0)
            s.broker._dispatch_order_update(x.said("100"))

        s.strategy.limit_buy(99.0, 1.0)
        await asyncio.sleep(1)
        x.fill("100", 0.5, 99.0)
        await asyncio.sleep(0.1)
        assert held(s) == x.have == 0.4995
        await s.cancel_run()
        x.tells, x.meanwhile = "nowhere", fill
        await again(s)
        await tell_again(s, x)
        assert held(s) == x.have == 0.999

    trade(script, Moving(lists=None), spot_position="balance", reconcile=True)


def test_after_close_the_fees_begin_anew():
    async def script(s, x):
        await buy_and_wait(s)
        await s.cancel_run()
        await s.broker.close()
        x.closed.clear()
        await again(s)
        assert held(s) == 0.0
        await buy_and_wait(s)
        s.strategy.market_sell(1.0)
        await asyncio.sleep(1)
        assert held(s) == 0.0

    trade(script, Spot(have=1.0), spot_position="zero")


def test_what_is_filled_after_the_account_was_compared_has_its_fee():
    async def script(s, x):
        s.strategy.limit_buy(99.0, 1.0)
        await asyncio.sleep(1)
        x.fill("100", 0.5, 99.0)
        await asyncio.sleep(0.1)
        await s.cancel_run()
        x.coins["BTC"]["total"] = 0.3
        await again(s)
        assert held(s) == 0.3
        x.fill("100", 0.5, 99.0)
        await asyncio.sleep(1)
        assert held(s) == x.have == 0.7995

    trade(script, Spot(), spot_position="balance", reconcile=True)


def test_the_rest_of_an_account_is_not_taken_for_a_fee():
    """The account has as much as the strategy with coins of somebody else."""
    async def script(s, x):
        await buy_and_wait(s)
        await s.cancel_run()
        x.coins["BTC"]["total"] = 1.0
        await again(s)
        await tell_again(s, x)
        assert held(s) == 1.0

    assert trade(script, Spot("nowhere"), spot_position="balance", reconcile=True).errors == []


# ── Who pays ─────────────────────────────────────────────────────────


def test_each_strategy_pays_for_its_own_orders():
    async def script(s, x):
        s.strategy.market_buy(1.0)
        other.market_buy(2.0)
        await asyncio.sleep(1)
        assert (held(s), round(other.position(other.symbols[0]), 8)) == (0.999, 1.998)
        other.close_position()
        await asyncio.sleep(1)
        assert (held(s), other.position(other.symbols[0])) == (0.999, 0.0)

    class Two(Trader):
        def __init__(self, symbols, **does):
            nonlocal other
            super().__init__(symbols, **does)
            other = other or Trader(symbols)

    other = None

    class Broker(lrvx.ccxt.CcxtBroker):
        def add_strategy(self, strategy):
            super().add_strategy(strategy)
            super().add_strategy(other)

    s = trade(script, Spot(), Two, broker=Broker)
    assert s.errors == s.exchange.refused == []


def test_an_order_of_nobody_changes_no_position():
    async def script(s, x):
        await buy_and_wait(s)
        oid = x.book(BTC)
        x.push(oid)
        x.fill(oid, 1.0, 99.0)
        await asyncio.sleep(20)
        assert held(s) == 0.999 and len(x.asked_trades) == 0

    assert trade(script, Spot()).errors == []


def test_an_edited_order_pays_for_each_of_its_parts():
    async def script(s, x):
        order = s.strategy.limit_buy(99.0, 1.0)
        await asyncio.sleep(1)
        x.fill("100", 0.4, 99.0)
        await asyncio.sleep(1)
        x.on_edit = {"replace": True}
        s.strategy.modify_order(order, 98.0, 0.6)
        await asyncio.sleep(1)
        assert list(x.orders) == ["101"]
        x.fill("101", 0.6, 98.0)
        await asyncio.sleep(20)
        assert held(s) == x.have == 0.999

    assert trade(script, Spot()).errors == []


def test_a_fee_of_a_contract_changes_nothing():
    class Contracts(Exchange):
        async def _answer(self, placed):
            return {**await super()._answer(placed), "fee": {"currency": "BTC", "cost": 0.001}}

    async def script(s, x):
        s.strategy.market_buy(1.0)
        await asyncio.sleep(20)
        assert s.position == 1.0
        assert s.broker._registry.lot_size(s.strategy.symbols[0]) is None

    contracts = Contracts(PERP)
    contracts.markets[PERP] = market(PERP)
    contracts.markets[PERP]["precision"]["amount"] = 0.01
    assert trade(script, contracts).errors == []


# ── Runner.on_order_event(base_fee=) ─────────────────────────────────


def runner_with(strategy_class=Positions, lot_size=None):
    registry = lrvx.SymbolRegistry()
    sym = registry.add_symbol("x", "BTCUSDT", 0.01, lot_size=lot_size)
    signals = []
    runner = lrvx.Runner(registry, on_signal=signals.append)
    strategy = strategy_class([sym])
    runner.add_strategy(strategy)
    runner.start()
    return runner, strategy, sym, signals


def test_the_runner_takes_the_fee_off_the_position():
    runner, strategy, sym, _ = runner_with()

    def fill(side, qty, price, **fee):
        order = strategy.market_buy(qty) if side == "buy" else strategy.market_sell(qty)
        runner.on_order_event(order, sym, side, "FILLED", "market", qty, price, **fee)
        return round(strategy.position(sym), 8)

    assert fill("buy", 1.0, 100.0, base_fee=0.001) == 0.999
    assert strategy.entry_price(sym) == 100.0
    assert fill("buy", 1.0, 110.0, base_fee=-0.001) == 2.0
    assert fill("sell", 0.999, 120.0) == 1.001
    assert strategy.entry_price(sym) == pytest.approx(105.005)
    assert fill("sell", 1.0, 120.0, base_fee=0.001) == 0.0
    assert [qty for qty, _ in strategy.held] == [1.0, 1.0, 0.999, 1.0]
    runner.stop()


@pytest.mark.parametrize("lot, left", [(0.01, 0.0), (None, 0.009), (0.001, 0.009)])
def test_the_runner_drops_a_rest_that_cannot_be_sold(lot, left):
    runner, strategy, sym, _ = runner_with(lot_size=lot)
    for side, qty, fee in (("buy", 1.0, 0.001), ("sell", 0.99, 0.0)):
        order = strategy.market_buy(qty) if side == "buy" else strategy.market_sell(qty)
        runner.on_order_event(order, sym, side, "FILLED", "market", qty, 100.0, base_fee=fee)
    assert round(strategy.position(sym), 8) == left
    runner.stop()


@pytest.mark.parametrize("parts", [(1.0,), (0.99, 0.01), (0.5, 0.49, 0.01)])
def test_the_runner_is_left_with_what_one_fill_would_leave(parts):
    runner, strategy, sym, _ = runner_with(lot_size=0.01)
    bought, sold = strategy.market_buy(1.0), strategy.market_sell(1.0)
    runner.on_order_event(bought, sym, "buy", "FILLED", "market", 1.0, 100.0, base_fee=0.001)
    for part in parts:
        runner.on_order_event(sold, sym, "sell", "PARTIALLY_FILLED", "market", part, 100.0)
    assert round(strategy.position(sym), 8) == 0.0
    runner.on_order_event(strategy.market_sell(0.01), sym, "sell", "FILLED", "market", 0.01, 100.0)
    assert round(strategy.position(sym), 8) == -0.01
    runner.stop()


def test_the_runner_hears_of_a_fee_after_the_sale():
    runner, strategy, sym, _ = runner_with(lot_size=0.01)
    bought, sold = strategy.market_buy(1.0), strategy.market_sell(0.99)
    runner.on_order_event(bought, sym, "buy", "FILLED", "market", 1.0, 100.0)
    runner.on_order_event(sold, sym, "sell", "FILLED", "market", 0.99, 100.0)
    runner.on_order_event(bought, sym, "buy", "PARTIALLY_FILLED", "market", 0.0, 0.0,
                          base_fee=0.001)
    assert round(strategy.position(sym), 8) == 0.0
    runner.stop()


def test_a_fee_told_of_later_is_no_fill():
    runner, strategy, sym, _ = runner_with()
    order = strategy.market_buy(1.0)
    runner.on_order_event(order, sym, "buy", "FILLED", "market", 1.0, 100.0)
    runner.on_order_event(order, sym, "buy", "PARTIALLY_FILLED", "market", 0.0, 0.0,
                          base_fee=0.001)
    runner.on_order_event(777, sym, "buy", "PARTIALLY_FILLED", "market", 0.0, 0.0,
                          base_fee=0.001)
    assert round(strategy.position(sym), 8) == 0.999
    assert strategy.entry_price(sym) == 100.0
    assert [qty for qty, _ in strategy.held] == [1.0]
    runner.stop()


@pytest.mark.parametrize("fee, status, text", [
    (0.001, "ACCEPTED", "base_fee is the fee of a fill, and ACCEPTED is none"),
    (float("nan"), "FILLED", "base_fee"), (float("inf"), "FILLED", "base_fee")])
def test_a_fee_that_is_none_is_refused(fee, status, text):
    runner, strategy, sym, _ = runner_with()
    order = strategy.market_buy(1.0)
    with pytest.raises(ValueError, match=text):
        runner.on_order_event(order, sym, "buy", status, fill_qty=1.0, fill_price=1.0,
                              base_fee=fee)
    assert strategy.position(sym) == 0.0
    runner.stop()
