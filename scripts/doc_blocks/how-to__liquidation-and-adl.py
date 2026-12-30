now_ns = T0


def position_is_liquidated():
    assert outcome["liquidated"] and eng.position_count() == 0


def executor_closes_the_position():
    executor.on_book_snapshot(1, [(49_000.0, 9.0)], [(49_010.0, 9.0)])
    liq.open_position(account_id=7, symbol=1, quantity=5.0,
                      entry_price=50_000.0, equity=1000.0)
    liq.on_mark(symbol=1, mark_price=49_000.0)
    assert len(executor.fills_list()) == 1 and liq.liquidations_count() == 1


def account_is_liquidated():
    assert liq.on_marks([(1, 40_000.0), (2, 3_000.0)])["liquidated"]


AFTER = {
    "eng = lrvx.LiquidationEngine()": position_is_liquidated,
    "liq.set_max_cascade_depth(5)": executor_closes_the_position,
    "liq.attach_account(acct)": account_is_liquidated,
}
