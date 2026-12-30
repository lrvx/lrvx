now = T0
current_marks = [(1, 47_000.0), (2, 2_800.0)]


def realised_as_on_the_page():
    assert round(other.equity(), 4) == 1_003_086.4195


def liquidated_as_on_the_page():
    assert out["liquidations_count"] == 1, out
    assert acct.position_count() == 1 and round(acct.total_notional()) == 30 * 2_800


AFTER = {
    "other.close_position(1)": realised_as_on_the_page,
    "liq = lrvx.LiquidationEngine.binance_um_futures()": liquidated_as_on_the_page,
}
