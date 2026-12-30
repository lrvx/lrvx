"""
python/tests/test_dex.py -- the lrvx.dex comfort layer.

Symbol- and decimals-aware pricing over the exact curves. Verifies every quote still
matches the raw lrvx curve to the wei, that human construction works, that the
silent-wrong-answer footgun now raises, and that CLMM state reads back.

Run from repo root:
    PYTHONPATH=build/python python3 python/tests/test_dex.py
"""
import math
import os
import subprocess
import sys
import threading
from decimal import Decimal, ROUND_UP, localcontext

build_dir = os.path.join(os.path.dirname(__file__), "..", "..", "build", "python")
sys.path.insert(0, os.path.abspath(build_dir))

import lrvx  # noqa: E402
from lrvx import dex  # noqa: E402

WETH, USDC = dex.Token("WETH", 18), dex.Token("USDC", 6)


def test_amount_and_token():
    a = dex.Amount.parse("50_000 USDC", {"USDC": USDC, "WETH": WETH})
    assert a.wei == 50_000 * 10**6 and a.token == USDC
    assert WETH.to_wei("1.5") == 15 * 10**17
    assert repr(WETH.amount("2.5")) == "2.5 WETH"


def test_constant_product_human_and_exact():
    p = dex.UniswapV2(WETH, USDC, reserves=("1000 WETH", "2_000_000 USDC"), fee="0.30%")
    assert p.spot_price == Decimal("2000")          # exact mid, fee-excluded
    q = p.quote("10 WETH")
    # Matches the raw curve to the wei.
    assert q.exact_wei == lrvx.AmmCurve.constant_product(1000*10**18, 2_000_000*10**6, 997, 1000
                                                         ).amount_out(0, 1, 10*10**18)
    assert q.out.token == USDC and q.price_impact > 0
    # PancakeSwap-style 0.25% maps to its own fee.
    pc = dex.UniswapV2(WETH, USDC, reserves=("1000 WETH", "2_000_000 USDC"), fee="0.25%", fee_den=10000)
    assert pc.quote("10 WETH").exact_wei == lrvx.AmmCurve.constant_product(
        1000*10**18, 2_000_000*10**6, 9975, 10000).amount_out(0, 1, 10*10**18)


# Without fee_den, a fee in hundredths of a percent is priced exactly.
# Before #757 the default 1000 rounded 0.25% to 0.30% and 0.01% to 0.10%.
_AAA, _BBB = dex.Token("AAA", 6), dex.Token("BBB", 6)
_FEE_TABLE = (  # fee, fee in wei on 1000 AAA, keep num/den, amount out in wei
    ("0.30%", 3_000_000, 997, 1000, 996_006_981),
    ("0.25%", 2_500_000, 9975, 10000, 996_505_985),
    ("0.05%", 500_000, 9995, 10000, 998_501_997),
    ("0.01%", 100_000, 9999, 10000, 998_901_198),
)


def test_v2_fee_without_fee_den_is_exact():
    for fee, fee_wei, num, den, out_wei in _FEE_TABLE:
        pool = dex.UniswapV2(_AAA, _BBB, reserves=("1000000 AAA", "1000000 BBB"), fee=fee)
        q = pool.quote("1000 AAA")
        assert q.fee.wei == fee_wei, fee
        assert q.exact_wei == out_wei, fee
        assert q.exact_wei == lrvx.AmmCurve.constant_product(
            10**12, 10**12, num, den).amount_out(0, 1, 10**9), fee
    # A float fee is read the same way.
    pool = dex.UniswapV2(_AAA, _BBB, reserves=("1000000 AAA", "1000000 BBB"), fee=0.0025)
    assert pool.quote("1000 AAA").fee.wei == 2_500_000


def _v2_error(**kwargs) -> str:
    try:
        dex.UniswapV2(_AAA, _BBB, reserves=("1000000 AAA", "1000000 BBB"), **kwargs)
    except ValueError as e:
        return str(e)
    raise AssertionError(f"expected a ValueError for {kwargs}")


def test_v2_fee_that_does_not_fit_fee_den_is_refused():
    message = _v2_error(fee="0.25%", fee_den=1000)
    assert "0.25%" in message and "fee_den=1000" in message, message
    assert "0.005%" in _v2_error(fee="0.005%")
    # A fee_den that writes the fee still works.
    pool = dex.UniswapV2(_AAA, _BBB, reserves=("1000000 AAA", "1000000 BBB"), fee="0.005%",
                         fee_den=100000)
    assert pool.quote("1000 AAA").fee.wei == 50_000


def test_uniswap_v3_readback_and_from_price():
    # token0=USDC(6), token1=WETH(18) -- the live 0.05% snapshot.
    v3 = dex.UniswapV3(USDC, WETH, 1959100328691929984878240664321702, 2580696918646962643, "0.05%")
    assert v3.quote("1000 USDC").exact_wei == 611128907033491490     # QuoterV2, to the wei
    assert v3.sqrt_price == 1959100328691929984878240664321702        # read-back
    assert v3.liquidity == 2580696918646962643
    # from_price reconstructs a sqrtPriceX96 close to the real one (same human price).
    built = dex.UniswapV3.from_price(USDC, WETH, price=v3.spot_price, liquidity=2580696918646962643,
                                     fee="0.05%")
    assert abs(built.sqrt_price - v3.sqrt_price) / v3.sqrt_price < Decimal("1e-15")


def test_uniswap_v3_takes_ticks_in_any_order():
    def tick(price):
        return int(math.sqrt(price * 1e6 / 1e18) * 2**96)

    def out(ticks):
        pool = dex.UniswapV3(WETH, USDC, tick(2000), 6 * 10**16, fee="0.05%", ticks=ticks)
        return pool.quote("10 WETH").exact_wei

    a, b = (tick(1800), 10**16), (tick(1990), 5 * 10**16)
    c, d = (tick(2010), -5 * 10**16), (tick(2200), -(10**16))
    assert out([a, b, c, d]) == 19528_049892
    assert out([b, a, c, d]) == 19528_049892
    # The tick at 1990 is the edge of two positions, one entry for each.
    b1, b2 = (tick(1990), 2 * 10**16), (tick(1990), 3 * 10**16)
    assert out([a, b1, b2, c, d]) == 19528_049892


def test_raydium_cp_fee():
    ray = dex.RaydiumCp(dex.Token("WSOL", 9), USDC, reserves=("13831.187668587 WSOL",
                        "13771991.024747 USDC"), trade_fee="0.25%")
    assert ray.quote("1 WSOL").exact_wei == lrvx.AmmCurve.raydium_cp(
        13831187668587, 13771991024747, 2500, 0, True).amount_out(0, 1, 10**9)


def test_guardrail_kills_the_footgun():
    # Regression: token0=USDC here; quoting a WETH amount the wrong way must raise,
    # not return a silent ~0.
    v3 = dex.UniswapV3(USDC, WETH, 1959100328691929984878240664321702, 2580696918646962643, "0.05%")
    # An unknown token raises.
    try:
        v3.quote("1 DAI"); raise AssertionError("expected unknown-token error")
    except ValueError:
        pass
    # A dust WETH amount that would vanish to 0 raises instead of lying.
    raised = False
    try:
        v3.quote("0.000000000001 WETH")
    except ValueError:
        raised = True
    assert raised, "a vanishing output must raise, not return a quiet 0"


_VENUES = {
    "UniswapV2": lambda fee: dex.UniswapV2(WETH, USDC, reserves=("1000 WETH", "2_000_000 USDC"),
                                           fee=fee),
    "RaydiumCp": lambda fee: dex.RaydiumCp(WETH, USDC, reserves=("1000 WETH", "2_000_000 USDC"),
                                           trade_fee=fee),
    "UniswapV3": lambda fee: dex.UniswapV3.from_price(WETH, USDC, 2000, 10**18, fee=fee),
}


def _refused(build, *words) -> None:
    try:
        build()
    except ValueError as e:
        for word in words:
            assert word in str(e), str(e)
    else:
        raise AssertionError(f"no error with {words}")


def test_swap_returns_the_quote():
    # swap() used to report a price impact of 0 for every size.
    for build in _VENUES.values():
        for amount in ("10 WETH", "20_000 USDC", "200 WETH"):
            pool = build("0.30%")
            quoted, swapped = pool.quote(amount), pool.swap(amount)
            for field in dex.Quote.__slots__:
                got, want = getattr(swapped, field), getattr(quoted, field)
                if isinstance(want, dex.Amount):
                    got, want = (got.token, got.wei), (want.token, want.wei)
                assert got == want, (pool.venue, amount, field, got, want)
            assert swapped.price_impact > 0
            assert pool.quote(amount).out.wei < swapped.out.wei  # and the pool moved


def test_fee_range():
    for name, build in _VENUES.items():
        assert build("0%").quote("1 WETH").fee.wei == 0
        assert build("99%").quote("1 WETH").fee.wei == 99 * 10**16
        for fee in ("-1%", "-0.0001%", "100%", "150%", 1, 1.5, -0.01, Decimal("NaN"), "free"):
            _refused(lambda: build(fee), "fee", repr(fee))
        assert build(0.003).quote("1 WETH").out.wei == build("0.30%").quote("1 WETH").out.wei, name


def test_fee_finer_than_the_pool_keeps_is_refused():
    # 0.00005% was read as no fee, and 0.25005% as 0.25%.
    for name in ("RaydiumCp", "UniswapV3"):
        for fee in ("0.00005%", "0.25005%", 0.0000001):
            _refused(lambda: _VENUES[name](fee), repr(fee), "0.0001%")
        _VENUES[name]("0.0001%")
        _VENUES[name]("0.2501%")


def test_raydium_cp_fees_together():
    def build(trade, creator, on_input):
        return dex.RaydiumCp(WETH, USDC, reserves=("1000 WETH", "2_000_000 USDC"),
                             trade_fee=trade, creator_fee=creator, creator_fee_on_input=on_input)

    assert build("60%", "39%", True).quote("1 WETH").out.wei > 0
    assert build("60%", "40%", False).quote("1 WETH").out.wei > 0  # taken one after the other
    _refused(lambda: build("60%", "40%", True), "'60%'", "'40%'", "sum")
    for creator in ("-1%", "100%"):
        for on_input in (True, False):
            _refused(lambda: build("0.25%", creator, on_input), "creator_fee", repr(creator))


def test_clone_and_depth():
    p = dex.UniswapV2(WETH, USDC, reserves=("1000 WETH", "2_000_000 USDC"), fee="0.30%")
    c = p.clone()
    p.swap("100 WETH")
    assert c.reserves[0].wei == 1000 * 10**18      # clone untouched
    assert p.reserves[0].wei == 1100 * 10**18      # original moved
    rows = c.depth(["1 WETH", "50 WETH", "200 WETH"])
    impacts = [r["impact_pct"] for r in (rows if isinstance(rows, list)
                                         else rows.to_dict("records"))]
    assert impacts == sorted(impacts) and impacts[0] > 0   # monotone slippage


def test_cross_venue_and_arb_one_liners():
    # Best execution: same notional, the two CP venues (v3 is a different pool scale).
    v2 = dex.UniswapV2(WETH, USDC, reserves=("1000 WETH", "2_000_000 USDC"), fee="0.30%")
    ray = dex.RaydiumCp(WETH, USDC, reserves=("1000 WETH", "2_000_000 USDC"), trade_fee="0.25%")
    outs = {p.venue: p.quote("50_000 USDC").out.human for p in (v2, ray)}
    assert outs["RaydiumCp"] > outs["UniswapV2"]   # lower fee -> more out


def test_import_preserves_decimal_context():
    code = (
        "from decimal import getcontext\n"
        "before = getcontext().prec\n"
        "import lrvx.dex\n"
        "after = getcontext().prec\n"
        "assert before == after, f'decimal prec changed: {before} -> {after}'\n"
    )
    env = os.environ.copy()
    env["PYTHONPATH"] = os.pathsep.join(p for p in sys.path if p)
    proc = subprocess.run([sys.executable, "-c", code], env=env, capture_output=True, text=True)
    assert proc.returncode == 0, proc.stderr or proc.stdout


def test_to_wei_exact_in_new_thread():
    result = []
    error = []

    def worker():
        try:
            result.append(dex.Token("X", 18).to_wei("12345678901234.123456789012345678"))
        except BaseException as exc:  # noqa: BLE001
            error.append(exc)

    thread = threading.Thread(target=worker)
    thread.start()
    thread.join()
    assert not error, error[0]
    assert result == [12345678901234123456789012345678]


def test_repr_ignores_caller_decimal_context():
    a, b = dex.Token("AAA", 18), dex.Token("BBB", 18)
    pool = dex.UniswapV2(a, b, reserves=("3 AAA", "10 BBB"))
    quote = pool.quote("0.1 AAA")
    expected = (repr(pool), pool._repr_html_(), repr(quote))
    with localcontext() as ctx:
        ctx.rounding = ROUND_UP
        assert (repr(pool), pool._repr_html_(), repr(quote)) == expected
    assert "px=3.33" in expected[0]
    assert "3.3333" in expected[1]


if __name__ == "__main__":
    for fn in (test_amount_and_token, test_constant_product_human_and_exact,
               test_v2_fee_without_fee_den_is_exact, test_v2_fee_that_does_not_fit_fee_den_is_refused,
               test_uniswap_v3_readback_and_from_price, test_raydium_cp_fee,
               test_guardrail_kills_the_footgun, test_swap_returns_the_quote,
               test_fee_range, test_fee_finer_than_the_pool_keeps_is_refused,
               test_raydium_cp_fees_together, test_clone_and_depth,
               test_cross_venue_and_arb_one_liners, test_import_preserves_decimal_context,
               test_to_wei_exact_in_new_thread, test_repr_ignores_caller_decimal_context,
               test_uniswap_v3_takes_ticks_in_any_order):
        fn()
        print("ok:", fn.__name__)
    print("test_dex: OK")
