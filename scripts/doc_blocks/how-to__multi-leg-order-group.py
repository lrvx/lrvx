import logging

log = logging.getLogger("page")
log.propagate = False
registry = lrvx.SymbolRegistry()
btc = registry.add_symbol("binance", "BTCUSDT", tick_size=0.01).id
eth = registry.add_symbol("binance", "ETHUSDT", tick_size=0.01).id
sent = []
strategy = lrvx.Strategy([btc, eth])
runner = lrvx.Runner(registry, sent.append)
runner.add_strategy(strategy)
runner.start()

submit_ts_ns = T0
ack_ts_ns = T0 + 60_000_000     # no ack for 60 ms


class Denied(Exception):
    pass


# The block is the inside of a method: `return` ends it. The gate then goes on
# with the two orders, as after a check that passed.
SUBST = {
    "    return\ng.record_submit(0, strategy": "    raise Denied\ng.record_submit(0, strategy",
    "# After submitting leg A, on each tick:": "g.record_submit(0, strategy.emit_limit_buy(btc, 50_000.0, 0.1))",
}
RAISES = {'if breach["denied"]:': Denied}


def btc_is_sold_back():
    assert [(s.symbol, s.side, s.quantity) for s in sent] == [(btc, "sell", 0.1)]
    assert not g.recommended_actions()
    sent.clear()


def unwind_again():
    """The same group once more: its actions are not dispatched yet."""
    global g
    btc_is_sold_back()
    g = lrvx.OrderGroup(parent_signal_id=43, policy=lrvx.OrderGroupPolicy.ALL_OR_NOTHING)
    g.add_market_leg(symbol=btc, side=0, qty=0.1)
    g.add_market_leg(symbol=eth, side=1, qty=2.0)
    g.record_submit(0, order_id=102)
    g.record_submit(1, order_id=103)
    g.record_fill(0, cumulative_qty=0.1)
    g.record_failure(1)


def group_sent_it():
    assert fired == 1
    btc_is_sold_back()


def both_legs_are_sent():
    assert breach["rule"] == "maxConcentrationPct", breach
    assert [s.order_id for s in sent] == [g.leg_order_id(0), g.leg_order_id(1)]
    sent.clear()


def leader_is_cancelled():
    assert decision == "cancel_leader"
    assert [s.order_type for s in sent] == ["limit", "cancel"]
    assert sent[1].order_id == sent[0].order_id


AFTER = {
    "g.record_failure(1)": unwind_again,
    "fired = g.auto_dispatch(strategy)  # returns the number of actions sent": group_sent_it,
    "g.set_risk_limits(max_concentration_pct=0.05)  # cap at 5% of equity": both_legs_are_sent,
    "g.set_pair_latency_budget_ns(50_000_000)  # 50 ms": leader_is_cancelled,
}
