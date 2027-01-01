"""
python/tests/test_amm_curve.py — price a DEX swap from Python.

The exact AMM curves, bound as AmmCurve, price a swap to the wei with int amounts.
Run from repo root:
    PYTHONPATH=build/python python3 python/tests/test_amm_curve.py
"""

import os
import sys

build_dir = os.path.join(os.path.dirname(__file__), "..", "..", "build", "python")
sys.path.insert(0, os.path.abspath(build_dir))

import pytest  # noqa: E402

import lrvx  # noqa: E402
from lrvx import dex  # noqa: E402

E18 = 10**18
WETH, USDC = dex.Token("WETH", 18), dex.Token("USDC", 6)


def _pools():
    curve = lrvx.AmmCurve
    return {
        "constant_product": curve.constant_product(1000 * E18, 2000 * E18),
        "raydium_cp": curve.raydium_cp(1000 * E18, 2000 * E18, 2500),
        "raydium_cp, creator fee on output": curve.raydium_cp(1000 * E18, 2000 * E18, 2500, 500,
                                                              False),
        "uniswap_v3": curve.uniswap_v3(2**96, 1000 * E18, 3000),
    }


def main():
    # Constant product (Uniswap v2, 997/1000), reserves 1000 / 2000 (18 decimals).
    cp = lrvx.AmmCurve.constant_product(1000 * 10**18, 2000 * 10**18, 997, 1000)
    assert cp.token_count() == 2
    assert cp.amount_out(0, 1, 10**18) == 1992013962079806432, "constant-product to the wei"
    assert cp.balances()[0] == 1000 * 10**18

    # apply_swap moves the pool; a clone is independent.
    clone = cp.clone()
    cp.apply_swap(0, 1, 10**18)
    assert cp.balances()[0] == 1001 * 10**18
    assert clone.balances()[0] == 1000 * 10**18, "clone is independent"

    # Uniswap v3, the live USDC/WETH 0.05% snapshot, in range: 1000 USDC -> WETH.
    v3 = lrvx.AmmCurve.uniswap_v3(1959100328691929984878240664321702, 2580696918646962643, 500)
    assert v3.amount_out(0, 1, 1000000000) == 611128907033491490, "v3 matches QuoterV2"

    # Raydium CP (Solana), 0.25% trade fee, no creator fee.
    ray = lrvx.AmmCurve.raydium_cp(13831187668587, 13771991024747, 2500)
    assert ray.amount_out(0, 1, 1000000000) > 0

    # CLMM state read-back: v3 returns its exact sqrt price + liquidity, others None.
    assert v3.sqrt_price() == 1959100328691929984878240664321702, "v3 sqrt price read-back"
    assert v3.liquidity() == 2580696918646962643, "v3 liquidity read-back"
    assert cp.sqrt_price() is None and ray.sqrt_price() is None, "non-CLMM returns None"

    print("test_amm_curve: OK (constant-product + v3 to the wei, clone, raydium, CLMM read-back)")


def test_main() -> None:
    """Entry point pytest can collect.

    Everything in this file lives in main(), which used to run only
    under __main__ -- so `pytest python/tests` executed none of it.
    CI invoked the file by name, and when that named step went away
    the coverage would have gone with it.
    """
    main()


def _refused(pool, i, j, error, *words):
    """Both calls raise the error with these words, and the pool stays as it is."""
    before = pool.balances(), pool.sqrt_price(), pool.liquidity()
    for call in (pool.amount_out, pool.apply_swap):
        with pytest.raises(error) as caught:
            call(i, j, E18)
        for word in words:
            assert word in str(caught.value), str(caught.value)
        assert (pool.balances(), pool.sqrt_price(), pool.liquidity()) == before


def test_token_numbers_the_pool_does_not_have_are_refused() -> None:
    for name, pool in _pools().items():
        for wrong in (2, 10**9):
            for i, j in ((0, wrong), (1, wrong), (wrong, 0), (wrong, 1), (wrong, wrong)):
                _refused(pool, i, j, IndexError, str(wrong), "2 tokens")
        for i, j in ((0, -1), (-1, 0), (-1, -1)):
            _refused(pool, i, j, TypeError)
        assert pool.amount_out(0, 1, E18) > 0 and pool.amount_out(1, 0, E18) > 0, name


def test_a_token_into_itself_is_refused() -> None:
    for pool in _pools().values():
        _refused(pool, 0, 0, ValueError, "both 0")
        _refused(pool, 1, 1, ValueError, "both 1")


def test_constant_product_fee_limits() -> None:
    build = lrvx.AmmCurve.constant_product
    for num, den in ((1, 1000), (999, 1000), (1000, 1000), (1, 1)):
        assert build(1000 * E18, 2000 * E18, num, den).amount_out(0, 1, E18) > 0
    for num, den in ((0, 1000), (1001, 1000), (1003, 1000), (0, 0), (1, 0), (997, 0)):
        with pytest.raises(ValueError, match=f"fee_num is {num} and fee_den is {den};"):
            build(1000 * E18, 2000 * E18, num, den)


def test_raydium_cp_fee_limits() -> None:
    build = lrvx.AmmCurve.raydium_cp
    whole = 1_000_000
    for trade, creator, on_input in ((0, 0, True), (whole - 1, 0, True), (0, whole - 1, True),
                                     (whole // 2, whole // 2 - 1, True),
                                     (whole - 1, whole - 1, False)):
        assert build(10**30, 10**30, trade, creator, on_input).amount_out(0, 1, 10**27) > 0
    for trade, creator, on_input, words in (
            (whole, 0, True, "trade_fee_rate is 1000000"),
            (whole, 0, False, "trade_fee_rate is 1000000"),
            (whole + 1, 0, True, "trade_fee_rate is 1000001"),
            (0, whole, True, "creator_fee_rate is 1000000"),
            (0, whole, False, "creator_fee_rate is 1000000"),
            (whole // 2, whole // 2, True, "trade_fee_rate + creator_fee_rate is 1000000"),
            (whole - 1, whole - 1, True, "trade_fee_rate + creator_fee_rate is 1999998")):
        with pytest.raises(ValueError) as caught:
            build(10**30, 10**30, trade, creator, on_input)
        assert words in str(caught.value), str(caught.value)


def test_uniswap_v3_fee_and_price_limits() -> None:
    build = lrvx.AmmCurve.uniswap_v3
    for fee in (0, 999_999):
        assert build(2**96, 10**30, fee).amount_out(0, 1, 10**24) > 0
    for fee in (1_000_000, 1_000_001, 2_000_000):
        with pytest.raises(ValueError, match=f"fee_pips is {fee};"):
            build(2**96, 10**30, fee)
    with pytest.raises(ValueError, match="sqrt_price_x96 is 0;"):
        build(0, 10**30, 500)


def test_a_dex_pool_refuses_a_token_into_itself():
    pools = (dex.UniswapV2(WETH, USDC, reserves=("1000 WETH", "2_000_000 USDC")),
             dex.RaydiumCp(WETH, USDC, reserves=("1000 WETH", "2_000_000 USDC")),
             dex.UniswapV3.from_price(WETH, USDC, 2000, 10**18))
    for pool in pools:
        before = pool.reserves[0].wei, pool.reserves[1].wei
        for call in (pool.quote, pool.swap):
            for amount, into in (("10 WETH", "WETH"), ("10 USDC", USDC)):
                with pytest.raises(ValueError, match="two different tokens"):
                    call(amount, into=into)
        assert (pool.reserves[0].wei, pool.reserves[1].wei) == before



def test_raydium_cp_keeps_the_liquidity_providers_share_of_the_fee() -> None:
    # The example of issue 1057: 1,000,000 of each token (6 decimals), fee 0.25%.
    pool = lrvx.AmmCurve.raydium_cp(10**12, 10**12, 2500)
    pool.apply_swap(0, 1, 10**10)  # fee 25, protocol 3, fund 1 (in whole tokens)
    assert pool.balances()[0] == 1009996000000
    assert pool.amount_out(1, 0, 10**10) == 10073717658  # what the program gives

    # With no protocol and fund shares the whole fee stays.
    kept = lrvx.AmmCurve.raydium_cp(10**12, 10**12, 2500, protocol_fee_rate=0, fund_fee_rate=0)
    kept.apply_swap(0, 1, 10**10)
    assert kept.balances()[0] == 10**12 + 10**10

    # The same pool through the dex class, with the shares as percentages.
    tok = dex.Token("TOK", 6)
    ray = dex.RaydiumCp(tok, USDC, reserves=("1_000_000 TOK", "1_000_000 USDC"))
    ray.swap("10_000 TOK")
    assert ray.reserves[0].wei == 1009996000000
    zero = dex.RaydiumCp(tok, USDC, reserves=("1_000_000 TOK", "1_000_000 USDC"),
                         protocol_fee="0%", fund_fee="0%")
    zero.swap("10_000 TOK")
    assert zero.reserves[0].wei == 10**12 + 10**10


def test_raydium_cp_share_limits() -> None:
    build = lrvx.AmmCurve.raydium_cp
    for protocol, fund in ((0, 0), (1_000_000, 0), (500_000, 500_000)):
        assert build(10**30, 10**30, 2500, protocol_fee_rate=protocol,
                     fund_fee_rate=fund).amount_out(0, 1, 10**27) > 0
    for protocol, fund in ((1_000_001, 0), (0, 1_000_001), (600_000, 400_001)):
        with pytest.raises(ValueError, match=f"protocol_fee_rate is {protocol} and fund_fee_rate is {fund};"):
            build(10**30, 10**30, 2500, protocol_fee_rate=protocol, fund_fee_rate=fund)
    with pytest.raises(ValueError, match="shares of the trade fee"):
        dex.RaydiumCp(WETH, USDC, reserves=("1 WETH", "1 USDC"), protocol_fee="60%", fund_fee="41%")


if __name__ == "__main__":
    main()
