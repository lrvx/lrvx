"""
python/tests/test_dex_tape.py -- the lrvx.dex tape/backtest layer.

A pool-state tape replays swaps through the exact curve into a table of price /
reserves / LP value / impermanent loss / drift. These tests pin the replay to the raw
lrvx curve to the wei, check the IL sign and magnitude against the constant-product
closed form, and check that a planted checkpoint mismatch is flagged as drift.

Run from repo root:
    PYTHONPATH=build/python python3 python/tests/test_dex_tape.py
"""
import os
import sys
from decimal import Decimal

build_dir = os.path.join(os.path.dirname(__file__), "..", "..", "build", "python")
sys.path.insert(0, os.path.abspath(build_dir))

import lrvx  # noqa: E402
from lrvx import dex  # noqa: E402

WETH, USDC = dex.Token("WETH", 18), dex.Token("USDC", 6)


def _rows(bt):
    return bt if isinstance(bt, list) else bt.to_dict("records")


def test_replay_matches_raw_curve_to_the_wei():
    pool = dex.UniswapV2(WETH, USDC, reserves=("1000 WETH", "2_000_000 USDC"), fee="0.30%")
    tape = dex.Tape(pool).from_swaps([(1, "50 WETH"), (2, "50 WETH"), (3, "100000 USDC")])
    bt = tape.replay()
    rows = _rows(bt)

    # Drive the raw curve by hand and compare reserves step by step.
    c = lrvx.AmmCurve.constant_product(1000 * 10**18, 2_000_000 * 10**6, 997, 1000)
    c.apply_swap(0, 1, 50 * 10**18)
    c.apply_swap(0, 1, 50 * 10**18)
    c.apply_swap(1, 0, 100_000 * 10**6)
    bal = c.balances()
    assert rows[-1]["reserve0"] == bal[0]
    assert rows[-1]["reserve1"] == bal[1]
    # The source pool is untouched -- replay works on a clone.
    assert pool.reserves[0].wei == 1000 * 10**18


def test_il_is_zero_at_entry_and_negative_after_a_move():
    pool = dex.UniswapV2(WETH, USDC, reserves=("1000 WETH", "2_000_000 USDC"), fee="0.30%")
    pos = dex.LpPosition(pool, value="100000 USDC")
    assert pos.impermanent_loss() == 0                  # no move yet
    pool.swap("200 WETH")                               # price drops
    il = pos.impermanent_loss()
    assert il < 0                                       # LP underperforms HODL after a move
    assert pos.value() < pos.hodl_value()


def test_il_matches_constant_product_closed_form():
    # Fee-free CP pool so the closed form IL = 2*sqrt(r)/(1+r) - 1 holds exactly,
    # where r = price_now / price_entry.
    pool = dex.UniswapV2(WETH, USDC, reserves=("1000 WETH", "2_000_000 USDC"),
                         fee="0%", fee_den=1)
    pos = dex.LpPosition(pool)
    p0 = pool.spot_price
    pool.swap("100 WETH")
    p1 = pool.spot_price
    r = p1 / p0
    closed = 2 * Decimal(r).sqrt() / (1 + r) - 1
    got = pos.impermanent_loss()
    assert abs(got - closed) < Decimal("1e-9"), (got, closed)


def test_checkpoint_drift_is_flagged():
    pool = dex.UniswapV2(WETH, USDC, reserves=("1000 WETH", "2_000_000 USDC"), fee="0.30%")
    tape = dex.Tape(pool)
    tape.swap(1, "50 WETH")
    # A checkpoint that disagrees with the replayed reserves -> drift.
    tape.checkpoint(2, "999 WETH", "2_000_000 USDC")
    bt = tape.replay()
    rows = _rows(bt)
    drift_rows = [row for row in rows if row["drift"]]
    assert len(drift_rows) == 1
    assert (bt.attrs["drift_count"] if not isinstance(bt, list) else
            sum(r["drift"] for r in rows)) == 1


def test_from_evm_logs_decodes_v2_swaps():
    pool = dex.UniswapV2(WETH, USDC, reserves=("1000 WETH", "2_000_000 USDC"), fee="0.30%")
    # amount0In = 1 WETH, the rest zero (a token0-for-token1 sell).
    one_weth = (10**18).to_bytes(32, "big").hex()
    zero = (0).to_bytes(32, "big").hex()
    log = {"blockNumber": "0x10", "data": "0x" + one_weth + zero + zero + zero}
    tape = dex.Tape.from_evm_logs(pool, [log])
    bt = tape.replay()
    rows = _rows(bt)
    c = lrvx.AmmCurve.constant_product(1000 * 10**18, 2_000_000 * 10**6, 997, 1000)
    c.apply_swap(0, 1, 10**18)
    assert rows[-1]["reserve0"] == c.balances()[0]
    assert rows[0]["ts"] == 16


def _uniswap(r0, r1):
    return dex.UniswapV2(WETH, USDC, reserves=(f"{r0} WETH", f"{r1} USDC"), fee="0.30%")


def _raydium(r0, r1):
    # The creator fee is taken from the output, which is not the default.
    return dex.RaydiumCp(WETH, USDC, reserves=(f"{r0} WETH", f"{r1} USDC"), trade_fee="0.25%",
                         creator_fee="0.10%", creator_fee_on_input=False)


VENUES = (_uniswap, _raydium)


def _final(bt, work_rows):
    if isinstance(bt, list):
        return work_rows[-1]["reserve0"], work_rows[-1]["reserve1"]
    return bt.attrs["final_reserve0"], bt.attrs["final_reserve1"]


def _drifts(bt):
    return sum(r["drift"] for r in bt) if isinstance(bt, list) else bt.attrs["drift_count"]


def _reserves(pool):
    return tuple(a.wei for a in pool.reserves)


def test_a_matching_checkpoint_changes_nothing():
    for make in VENUES:
        swaps = [(1, "50 WETH"), (3, "1000 USDC")]
        after_first = make(1000, 2_000_000)
        after_first.swap("50 WETH")
        r0, r1 = after_first.reserves

        plain = _rows(dex.Tape(make(1000, 2_000_000)).from_swaps(swaps).replay())
        bt = dex.Tape(make(1000, 2_000_000)).from_swaps(swaps).checkpoint(2, r0, r1).replay()
        rows = _rows(bt)
        assert [r["ts"] for r in rows] == [1, 2, 3]
        assert not any(r["drift"] for r in rows) and _drifts(bt) == 0
        assert (rows[1]["reserve0"], rows[1]["reserve1"]) == (r0.wei, r1.wei)
        for got, want in ((rows[0], plain[0]), (rows[2], plain[1])):
            assert (got["reserve0"], got["reserve1"], got["il"]) == (
                want["reserve0"], want["reserve1"], want["il"])


def test_the_rows_after_a_checkpoint_go_on_from_its_reserves():
    for make in VENUES:
        pool = make(1000, 2_000_000)
        tape = dex.Tape(pool).from_swaps([(1, "1000 USDC"), (3, "1000 USDC"), (4, "5 WETH")])
        tape.checkpoint(2, "2000 WETH", "4_002_000 USDC")
        bt = tape.replay()
        rows = _rows(bt)

        assert [r["drift"] for r in rows] == [False, True, False, False]
        assert _drifts(bt) == 1
        assert (rows[1]["reserve0"], rows[1]["reserve1"]) == (2000 * 10**18, 4_002_000 * 10**6)
        # The same fees as before: a new pool with these reserves makes the same swaps.
        fresh = make(2000, 4_002_000)
        assert rows[1]["price"] == float(fresh.spot_price)
        fresh.swap("1000 USDC")
        assert (rows[2]["reserve0"], rows[2]["reserve1"]) == _reserves(fresh)
        fresh.swap("5 WETH")
        assert (rows[3]["reserve0"], rows[3]["reserve1"]) == _reserves(fresh)
        assert _final(bt, rows) == _reserves(fresh)
        # Neither the pool nor the tape has moved.
        assert _reserves(pool) == (1000 * 10**18, 2_000_000 * 10**6)
        again = _rows(tape.replay())
        assert [r["reserve0"] for r in again] == [r["reserve0"] for r in rows]


def test_two_checkpoints_in_a_row():
    for make in VENUES:
        # The second one repeats the first, so it matches the state the first one left.
        tape = dex.Tape(make(1000, 2_000_000)).swap(1, "1000 USDC")
        tape.checkpoint(2, "2000 WETH", "4_000_000 USDC")
        tape.checkpoint(3, "2000 WETH", "4_000_000 USDC")
        bt = tape.replay()
        assert [r["drift"] for r in _rows(bt)] == [False, True, False]
        assert _drifts(bt) == 1

        # Another state is another drift, and the last one stands.
        tape.checkpoint(3, "500 WETH", "1_000_000 USDC")
        bt = tape.replay()
        rows = _rows(bt)
        assert [r["drift"] for r in rows] == [False, True, True]
        assert _drifts(bt) == 2
        assert _final(bt, rows) == (500 * 10**18, 1_000_000 * 10**6)


def test_a_checkpoint_before_the_first_swap():
    for make in VENUES:
        tape = dex.Tape(make(1000, 2_000_000)).swap(2, "10 WETH")
        tape.checkpoint(1, "3000 WETH", "6_000_000 USDC")
        rows = _rows(tape.replay())
        assert [r["drift"] for r in rows] == [True, False]
        fresh = make(3000, 6_000_000)
        fresh.swap("10 WETH")
        assert (rows[1]["reserve0"], rows[1]["reserve1"]) == _reserves(fresh)
        # Same as a tape that starts with these reserves.
        plain = _rows(dex.Tape(make(3000, 6_000_000)).swap(2, "10 WETH").replay())
        assert abs(rows[1]["il"] - plain[0]["il"]) < 1e-15


def test_added_and_removed_liquidity_is_no_gain_or_loss():
    for make in VENUES:
        swaps = [(1, "100 WETH"), (3, "0.01 WETH")]
        moved = make(1000, 2_000_000)
        moved.swap("100 WETH")
        r0, r1 = moved.reserves
        for factor in (Decimal(3), Decimal("0.25")):
            tape = dex.Tape(make(1000, 2_000_000)).from_swaps(swaps)
            tape.checkpoint(2, r0.human * factor, r1.human * factor)
            rows = _rows(tape.replay())
            assert rows[1]["drift"]
            # The price moved before the liquidity did, and that loss stays. The last swap
            # is small against the pool and adds little to it.
            assert rows[0]["il"] < -1e-3
            assert abs(rows[2]["il"] - rows[0]["il"]) < 1e-5


def test_a_uniswap_v3_checkpoint_is_only_compared():
    def pool():
        return dex.UniswapV3.from_price(WETH, USDC, 2000, 10**18, fee="0.05%")

    plain = _rows(dex.Tape(pool()).from_swaps([(1, "0.1 WETH"), (3, "0.1 WETH")]).replay())
    tape = dex.Tape(pool()).from_swaps([(1, "0.1 WETH"), (3, "0.1 WETH")])
    tape.checkpoint(2, "5 WETH", "5 USDC")
    bt = tape.replay()
    rows = _rows(bt)
    assert [r["drift"] for r in rows] == [False, True, False] and _drifts(bt) == 1
    assert rows[1]["price"] == plain[0]["price"]
    assert rows[2]["price"] == plain[1]["price"]


def _raises(message, call, *args, **kwargs):
    try:
        call(*args, **kwargs)
    except ValueError as error:
        assert all(word in str(error) for word in message), error
    else:
        raise AssertionError(f"no ValueError naming {message}")


def _close(got, want, tolerance="1e-30"):
    return abs(got - Decimal(want)) < Decimal(tolerance)


def _v3(sqrt_price_x96, t0=WETH, t1=USDC, liquidity=2**20 * 10**6):
    return dex.UniswapV3(t0, t1, sqrt_price_x96, liquidity)


def test_v3_position_below_inside_and_above_its_range():
    # The square roots of these prices are exact in Q96. For 18 and 6 decimals and for 18
    # and 18, P is the price at 2**76; the range is [P, 16P] and the entry is at 4P.
    for t0, t1, price, liquidity in (
            (WETH, USDC, Decimal(10**12) / 2**40, 2**20 * 10**6),
            (dex.Token("AAA", 18), dex.Token("BBB", 18), Decimal(1) / 2**40, 2**20 * 10**18)):
        pos = dex.LpPosition(_v3(2**77, t0, t1, liquidity), lower=price, upper=16 * price)
        for sqrt_price, value, hodl, loss in (
                (2**75, Decimal(3) / 16, Decimal(17) / 16, Decimal(-14) / 17),  # P/4
                (2**76, Decimal(3) / 4, Decimal(5) / 4, Decimal(-2) / 5),       # P
                (2**77, 2, 2, 0),                                               # 4P
                (2**78, 3, 5, Decimal(-2) / 5),                                 # 16P
                (2**79, 3, 17, Decimal(-14) / 17)):                             # 64P
            now = _v3(sqrt_price, t0, t1, liquidity)
            assert _close(pos.value(now), value, "1e-26"), (sqrt_price, pos.value(now))
            assert _close(pos.hodl_value(now), hodl, "1e-26"), (sqrt_price, pos.hodl_value(now))
            assert _close(pos.impermanent_loss(now), loss, "1e-26"), sqrt_price


def test_v3_position_entered_on_an_edge_of_its_range():
    price = Decimal(10**12) / 2**40
    # On the lower edge the stake is all token0, worth four times as much at 4P.
    pos = dex.LpPosition(_v3(2**76), value="7.5 USDC", lower=price, upper=16 * price)
    assert pos.impermanent_loss() == 0 and _close(pos.value(), "7.5")
    assert _close(pos.value(_v3(2**77)), 20)
    assert _close(pos.hodl_value(_v3(2**77)), 30)
    assert _close(pos.impermanent_loss(_v3(2**77)), Decimal(-1) / 3, "1e-26")
    # On the upper edge it is all token1, which keeps its value when held.
    pos = dex.LpPosition(_v3(2**78), value="7.5 USDC", lower=price, upper=16 * price)
    assert pos.impermanent_loss() == 0 and _close(pos.value(), "7.5")
    assert _close(pos.hodl_value(_v3(2**77)), "7.5")
    assert _close(pos.value(_v3(2**77)), 5)
    assert _close(pos.value(_v3(2**79)), "7.5")


def test_v3_position_follows_the_pool_it_was_made_with():
    eth, usd = dex.Token("ETHX", 18), dex.Token("USDX", 18)
    q96 = 2**96
    low, high = int(q96 / 1.0001**300), int(q96 * 1.0001**300)
    pool = dex.UniswapV3(eth, usd, q96, 10**22, fee="0.0001%",
                         ticks=[(low, 10**22), (high, -10**22)])
    pos = dex.LpPosition(pool, lower=1.0001**-600, upper=1.0001**600)
    assert round(pos.value(), 2) == Decimal("591.06")
    assert pos.impermanent_loss() == 0
    pool.swap("290 USDX")
    assert round(pos.impermanent_loss(), 4) == Decimal("-0.0138")


def test_v3_position_with_a_very_wide_range_is_a_v2_position():
    v2 = dex.UniswapV2(WETH, USDC, reserves=("1000 WETH", "2_000_000 USDC"), fee="0%", fee_den=1)
    wide = dex.LpPosition(dex.UniswapV3.from_price(WETH, USDC, v2.spot_price, 10**18),
                          lower="1e-12", upper="1e18")
    pos = dex.LpPosition(v2)
    for swap in ("200 WETH", "1_500_000 USDC"):
        v2.swap(swap)
        now = dex.UniswapV3.from_price(WETH, USDC, v2.spot_price, 10**18)
        assert pos.impermanent_loss() < Decimal("-0.001")
        assert _close(wide.impermanent_loss(now), pos.impermanent_loss(), "1e-4")


def test_v3_position_needs_a_range_and_the_others_refuse_one():
    v3 = _v3(2**77)
    for prices in ({}, {"lower": 1}, {"upper": 1}, {"lower": 2, "upper": 1},
                   {"lower": 1, "upper": 1}, {"lower": 0, "upper": 1},
                   {"lower": 1, "upper": float("inf")}, {"lower": float("nan"), "upper": 1}):
        _raises(("lower", "upper"), dex.LpPosition, v3, **prices)
    for make in VENUES:
        for prices in ({"lower": 1800, "upper": 2200}, {"lower": 1800}, {"upper": 2200}):
            _raises(("lower", "upper"), dex.LpPosition, make(1000, 2_000_000), **prices)


def test_v3_replay_has_no_value_or_loss():
    pool = dex.UniswapV3.from_price(WETH, USDC, 2000, 10**18, fee="0.05%")
    rows = _rows(dex.Tape(pool).from_swaps([(1, "0.1 WETH"), (2, "50 USDC")]).replay())
    assert [(r["lp_value"], r["il"]) for r in rows] == [(None, None)] * 2
    assert all(r["price"] > 0 for r in rows)


if __name__ == "__main__":
    for fn in (test_replay_matches_raw_curve_to_the_wei,
               test_il_is_zero_at_entry_and_negative_after_a_move,
               test_il_matches_constant_product_closed_form,
               test_checkpoint_drift_is_flagged,
               test_from_evm_logs_decodes_v2_swaps,
               test_a_matching_checkpoint_changes_nothing,
               test_the_rows_after_a_checkpoint_go_on_from_its_reserves,
               test_two_checkpoints_in_a_row,
               test_a_checkpoint_before_the_first_swap,
               test_added_and_removed_liquidity_is_no_gain_or_loss,
               test_a_uniswap_v3_checkpoint_is_only_compared,
               test_v3_position_below_inside_and_above_its_range,
               test_v3_position_entered_on_an_edge_of_its_range,
               test_v3_position_follows_the_pool_it_was_made_with,
               test_v3_position_with_a_very_wide_range_is_a_v2_position,
               test_v3_position_needs_a_range_and_the_others_refuse_one,
               test_v3_replay_has_no_value_or_loss):
        fn()
        print("ok:", fn.__name__)
    print("test_dex_tape: OK")
