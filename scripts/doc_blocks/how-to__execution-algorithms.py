now_ns = session_open_ns = T0


def bar_ts_ns(hour, minute):
    return T0 + (hour * 60 + minute) * MINUTE


def twap_reaches_the_target():
    for i in range(12):
        on_tick(T0 + i * 300_000_000_000)
    on_fill(10.0)
    assert twap.is_done() and round(twap.filled_qty, 6) == 10.0


def waits_for_the_open():
    twap.step(session_open_ns - 1, sim)
    assert twap.submitted_qty == 0
    twap.step(session_open_ns, sim)
    assert twap.submitted_qty > 0


def follows_the_curve():
    vwap.step(bar_ts_ns(9, 30), sim)
    assert round(vwap.submitted_qty, 3) == 22.222      # 1000 of the 4500 on the curve


def two_slices_went_out():
    assert ice.submitted_qty == 20.0


def takes_its_share():
    for i in range(100):
        on_trade(T0 + i, 1, 100.0, 2.0, True)
    assert round(pov.submitted_qty, 6) == 10.0          # 5 percent of 200


AFTER = {
    "from lrvx.execution_algos import TWAPExecutor": twap_reaches_the_target,
    "start_time_ns=session_open_ns,": waits_for_the_open,
    "from lrvx.execution_algos import VWAPExecutor": follows_the_curve,
    "from lrvx.execution_algos import IcebergExecutor": two_slices_went_out,
    "from lrvx.execution_algos import POVExecutor": takes_its_share,
}
