import types

breaches, rejected = [], []
my_kill_switch = types.SimpleNamespace(activate=breaches.append)
reject_order = rejected.append


def limits_are_on():
    assert breach is None and not breaches
    assert aggregator.check_order(strategy="ema-trend", notional=600_000.0, side="buy")
    aggregator.update("ema-trend", realized_pnl=-10_001.0)
    assert len(breaches) == 1 and aggregator.snapshot().kill_switch_active


def snapshot_has_the_keys():
    assert set(snap.to_dict()) >= {
        "total_realized_pnl", "total_daily_pnl", "total_gross_exposure", "drawdown_pct",
        "kill_switch_active", "breaches", "accounts"}


AFTER = {
    "reject_order(breach.detail)": limits_are_on,
    "snap = aggregator.snapshot()": snapshot_has_the_keys,
}
