"""The one price submit_bracket takes per leg, for every type of leg.

A limit leg rests at it; a leg of a conditional type waits for it. The
binding once put the price of the entry and of the take-profit into the
limit price only, so a conditional leg had a trigger of 0: a `tp_market`
at 110 sold at 100, and the one of a short never fired. The stop had the
opposite gap: a `stop_limit` had a trigger and no limit price.
"""
from __future__ import annotations

import pytest

import lrvx

SYMBOL = 1
BRACKET = 1000
ENTRY, TARGET, STOP = 3 * BRACKET, 3 * BRACKET + 1, 3 * BRACKET + 2


class _Market:
    """A long bracket and its mirror image around 100."""

    def __init__(self, long: bool) -> None:
        self.long = long
        self.enter = "buy" if long else "sell"
        self.leave = "sell" if long else "buy"
        self.sim = lrvx.SimulatedExecutor()

    def price(self, long_price: float) -> float:
        return long_price if self.long else 200.0 - long_price

    def trades_at(self, *long_prices: float) -> None:
        for p in long_prices:
            self.sim.on_bar(SYMBOL, self.price(p))

    def bracket(self, entry=("market", 0.0), target=("limit", 110.0), stop=("stop_market", 90.0)):
        self.sim.submit_bracket(
            bracket_id=BRACKET, symbol=SYMBOL,
            entry_side=self.enter, entry_type=entry[0], entry_price=self.price(entry[1]),
            quantity=1.0,
            tp_side=self.leave, tp_type=target[0], tp_price=self.price(target[1]),
            stop_side=self.leave, stop_type=stop[0], stop_trigger_price=self.price(stop[1]),
        )

    def fills(self):
        """(order id, side, price as the long bracket sees it)"""
        return [(f["order_id"], f["side"], round(self.price(f["price"]), 8))
                for f in self.sim.fills_list()]


both_sides = pytest.mark.parametrize("long", [True, False], ids=["long", "short"])


@both_sides
@pytest.mark.parametrize("entry_type, price, on_the_way, reached, filled_at", [
    ("limit", 95.0, 96.0, 95.0, 95.0),
    ("iceberg", 95.0, 96.0, 95.0, 95.0),
    ("tp_market", 95.0, 96.0, 95.0, 95.0),
    ("tp_limit", 95.0, 96.0, 95.0, 95.0),
    ("stop_market", 105.0, 104.0, 105.0, 105.0),
    ("stop_limit", 105.0, 104.0, 105.0, 105.0),
])
def test_an_entry_waits_for_its_price(long, entry_type, price, on_the_way, reached, filled_at):
    m = _Market(long)
    m.trades_at(100.0)
    m.bracket(entry=(entry_type, price))
    m.trades_at(100.0, on_the_way)
    assert m.fills() == []
    assert m.sim.bracket_state(BRACKET) == "pending_entry"
    m.trades_at(reached)
    assert m.fills() == [(ENTRY, m.enter, filled_at)]
    assert m.sim.bracket_state(BRACKET) == "entry_filled"


@both_sides
@pytest.mark.parametrize("target_type", ["limit", "iceberg", "tp_market", "tp_limit"])
def test_a_take_profit_waits_for_its_price(long, target_type):
    m = _Market(long)
    m.trades_at(100.0)
    m.bracket(target=(target_type, 110.0))
    m.trades_at(100.0, 105.0, 109.0)
    assert m.fills() == [(ENTRY, m.enter, 100.0)]
    assert m.sim.bracket_state(BRACKET) == "entry_filled"
    m.trades_at(111.0)
    assert m.fills()[1:] == [(TARGET, m.leave, 110.0)]
    assert m.sim.bracket_state(BRACKET) == "tp_filled"


@both_sides
@pytest.mark.parametrize("stop_type", ["stop_market", "stop_limit"])
def test_a_stop_waits_for_its_price(long, stop_type):
    m = _Market(long)
    m.trades_at(100.0)
    m.bracket(stop=(stop_type, 90.0))
    m.trades_at(100.0, 95.0, 91.0)
    assert m.fills() == [(ENTRY, m.enter, 100.0)]
    m.trades_at(90.0)
    assert m.fills()[1:] == [(STOP, m.leave, 90.0)]
    assert m.sim.bracket_state(BRACKET) == "stop_filled"


@both_sides
def test_a_stop_limit_the_market_jumps_over_rests_at_its_price(long):
    m = _Market(long)
    m.trades_at(100.0)
    m.bracket(stop=("stop_limit", 90.0))
    m.trades_at(88.0, 89.0)
    assert m.fills() == [(ENTRY, m.enter, 100.0)]
    assert m.sim.bracket_state(BRACKET) == "entry_filled"
    m.trades_at(90.0)
    assert m.fills()[1:] == [(STOP, m.leave, 90.0)]


@both_sides
@pytest.mark.parametrize("leg, leg_type, price, way, filled_at", [
    ("entry", "tp_market", 95.0, 94.0, 96.0),
    ("entry", "tp_limit", 95.0, 94.0, 95.0),
    ("entry", "stop_market", 105.0, 105.0, 106.0),
    ("target", "limit", 110.0, 111.0, 110.0),
    ("target", "iceberg", 110.0, 111.0, 110.0),
    ("target", "tp_market", 110.0, 111.0, 109.0),
    ("target", "tp_limit", 110.0, 111.0, 110.0),
    ("stop", "stop_market", 90.0, 90.0, 89.0),
])
def test_only_a_market_leg_pays_the_slippage(long, leg, leg_type, price, way, filled_at):
    m = _Market(long)
    m.sim.set_default_slippage("fixed_ticks", ticks=1, tick_size=1.0)
    m.trades_at(100.0)
    m.bracket(**{leg: (leg_type, price)})
    m.trades_at(100.0, way)
    assert m.fills()[-1] == ({"entry": ENTRY, "target": TARGET, "stop": STOP}[leg],
                             m.enter if leg == "entry" else m.leave, filled_at)


@both_sides
@pytest.mark.parametrize("target_type", ["limit", "iceberg", "tp_market", "tp_limit"])
@pytest.mark.parametrize("stop_type", ["stop_market", "stop_limit"])
@pytest.mark.parametrize("path", [
    (100.0, 104.0, 110.0), (100.0, 113.0), (97.0, 90.0), (100.0, 86.0, 90.0, 95.0),
    (108.0, 92.0, 109.5, 110.5),
], ids=["to the target", "over the target", "to the stop", "over the stop", "back and forth"])
def test_exits_fill_like_orders_sent_one_by_one(long, target_type, stop_type, path):
    m = _Market(long)
    m.trades_at(100.0)
    m.bracket(target=(target_type, 110.0), stop=(stop_type, 90.0))
    alone = _Market(long)
    alone.trades_at(100.0)
    alone.sim.submit_order(TARGET, alone.leave, alone.price(110.0), 1.0, type=target_type,
                           symbol=SYMBOL)
    alone.sim.submit_order(STOP, alone.leave, alone.price(90.0), 1.0, type=stop_type,
                           symbol=SYMBOL)
    for p in path:
        m.trades_at(p)
        alone.trades_at(p)
        # The bracket cancels the other exit, so only the first fill compares.
        assert m.fills()[1:] == alone.fills()[:1], p


@pytest.mark.parametrize("leg, name, accepted", [
    ("entry", "trailing_stop", None),
    ("target", "market", ("limit", "iceberg", "tp_market", "tp_limit")),
    ("target", "stop_market", ("limit", "iceberg", "tp_market", "tp_limit")),
    ("target", "trailing_stop", ("limit", "iceberg", "tp_market", "tp_limit")),
    ("stop", "market", ("stop_market", "stop_limit")),
    ("stop", "iceberg", ("stop_market", "stop_limit")),
    ("stop", "limit", ("stop_market", "stop_limit")),
    ("stop", "tp_market", ("stop_market", "stop_limit")),
    ("stop", "trailing_stop", ("stop_market", "stop_limit")),
])
def test_a_leg_that_cannot_wait_for_its_price_is_refused(leg, name, accepted):
    m = _Market(True)
    m.trades_at(100.0)
    with pytest.raises(ValueError, match=f"'{name}'") as refusal:
        m.bracket(**{leg: (name, 100.0)})
    for other in accepted or ():
        assert f"'{other}'" in str(refusal.value)
    m.trades_at(100.0)
    assert m.fills() == []
