t0 = T0
HOUR = 3600 * 10**9


def outage_cancels_the_order():
    assert [va.is_up(t0 + HOUR + s * 10**9) for s in (-1, 0, 119, 120)] == [
        True, False, False, True]
    for order, at, price in ((1, 0, 100.0), (2, HOUR + 10**9, 100.0), (None, 2 * HOUR, 90.0)):
        exec.advance_clock(t0 + at)
        exec.on_trade(1, price, True)
        if order:
            exec.submit_order(order, "buy", 95.0, 1.0, type="limit")
    # Order 1 went with the outage; order 2, sent during it, had to wait.
    assert [fill["order_id"] for fill in exec.fills_list()] == [2], exec.fills_list()


def acks_are_slower():
    assert va.latency_multiplier(t0 + 10**9) == 50.0
    assert va.latency_multiplier(t0 + 121 * 10**9) == 1.0


AFTER = {
    "exec.set_venue_availability(va)": outage_cancels_the_order,
    "print(va.latency_multiplier(t0 + 10**9))  # 50.0": acks_are_slower,
}
