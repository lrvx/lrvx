sched = lrvx.FeeSchedule.binance_um_futures()       # as in the example at the top
sched.record_fill(T0, 1_000.0)
sched.record_fill(T0 + 1, 50_000_000.0)
account = lrvx.Account(account_id=1, equity=10_000.0)


def the_big_fill_moved_the_tier():
    assert transitions == [T0 + 1], transitions


AFTER = {"transitions = sched.tier_transition_ts_ns()": the_big_fill_moved_the_tier}
