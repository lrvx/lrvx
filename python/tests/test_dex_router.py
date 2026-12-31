"""
python/tests/test_dex_router.py -- router / arb / chain ingest.

Best-execution routing, depth-aware cross-pool arb sizing, and the address-to-Pool /
address-to-Tape ingest adapters. The arb is checked against an actual clone-based
execution to the wei; the ingest adapters run against recorded fixtures through an
injected fake RPC, so CI never touches the network.

Run from repo root:
    PYTHONPATH=build/python python3 python/tests/test_dex_router.py
"""
import os
import sys

build_dir = os.path.join(os.path.dirname(__file__), "..", "..", "build", "python")
sys.path.insert(0, os.path.abspath(build_dir))

from lrvx import dex  # noqa: E402

WETH, USDC = dex.Token("WETH", 18), dex.Token("USDC", 6)


def _word(n: int) -> str:
    return (n).to_bytes(32, "big").hex()


def test_router_best_matches_direct_quote():
    uni = dex.UniswapV2(WETH, USDC, reserves=("1000 WETH", "2_000_000 USDC"), fee="0.30%")
    ray = dex.RaydiumCp(WETH, USDC, reserves=("1000 WETH", "2_000_000 USDC"), trade_fee="0.25%")
    r = dex.Router([uni, ray])
    pool, q = r.best("50_000 USDC", into="WETH")
    # Lower fee wins; the chosen quote is exactly that pool's own quote.
    assert pool is ray
    assert q.out.wei == ray.quote("50_000 USDC", into="WETH").out.wei
    # The comparison table is sorted best-first.
    rows = r.table("50_000 USDC", into="WETH")
    recs = rows if isinstance(rows, list) else rows.to_dict("records")
    assert recs[0]["venue"] == "RaydiumCp"
    assert recs[0]["out_human"] >= recs[1]["out_human"]


def _venues(router, amount, into):
    rows = router.table(amount, into=into)
    recs = rows if isinstance(rows, list) else rows.to_dict("records")
    return [r["venue"] for r in recs]


def test_router_compares_outputs_with_different_decimals():
    # The same asset with 18 decimals on one chain and 8 on the other. The pool with 8
    # returns twice as many tokens and far fewer wei.
    wbtc18, wbtc8 = dex.Token("WBTC", 18), dex.Token("WBTC", 8)
    low = dex.UniswapV2(wbtc18, USDC, reserves=("100 WBTC", "10_000_000 USDC"), fee="0.30%")
    high = dex.RaydiumCp(wbtc8, USDC, reserves=("100 WBTC", "5_000_000 USDC"),
                         trade_fee="0.30%")
    for pools in ([low, high], [high, low]):
        r = dex.Router(pools)
        pool, q = r.best("10_000 USDC", into="WBTC")
        assert pool is high
        assert q.out.wei == high.quote("10_000 USDC", into="WBTC").out.wei
        assert _venues(r, "10_000 USDC", "WBTC") == ["RaydiumCp", "UniswapV2"]


def test_router_tells_outputs_one_wei_apart():
    # 18 decimals are more digits than a float holds, so the order has to be exact.
    a = dex.UniswapV2(WETH, USDC, reserves=("1000 WETH", "2_000_000 USDC"), fee="0.30%")
    out = a.quote("50_000 USDC", into="WETH").out.wei
    b = next(p for p in (dex.RaydiumCp(
        WETH, USDC, reserves=(WETH.amount(WETH.to_human(1000 * 10**18 + d)), "2_000_000 USDC"),
        trade_fee="0.30%") for d in range(1, 200))
        if p.quote("50_000 USDC", into="WETH").out.wei == out + 1)
    for pools in ([a, b], [b, a]):
        r = dex.Router(pools)
        assert r.best("50_000 USDC", into="WETH")[0] is b
        assert _venues(r, "50_000 USDC", "WETH") == ["RaydiumCp", "UniswapV2"]


def test_router_tie_keeps_the_order_of_the_pools():
    # Equal token amounts at 18 and 6 decimals: the first pool in the list stays first.
    usd18, usd6 = dex.Token("USD", 18), dex.Token("USD", 6)
    a = dex.UniswapV2(usd18, WETH, reserves=("1000 USD", "1000 WETH"), fee="0%")
    b = dex.RaydiumCp(usd6, WETH, reserves=("1000 USD", "1000 WETH"), trade_fee="0%")
    # 1000 in on 1000 returns half the pool, a round number at either scale.
    assert a.quote("1000 WETH", into="USD").out.human == 500
    assert b.quote("1000 WETH", into="USD").out.human == 500
    for first, second in ((a, b), (b, a)):
        r = dex.Router([first, second])
        assert r.best("1000 WETH", into="USD")[0] is first
        assert _venues(r, "1000 WETH", "USD") == [first.venue, second.venue]


def test_arb_interior_optimum_matches_clone_execution():
    # Two pools, same pair, different prices -> a profitable cross-pool arb.
    cheap = dex.UniswapV2(WETH, USDC, reserves=("1000 WETH", "2_000_000 USDC"), fee="0.30%")
    dear = dex.UniswapV2(WETH, USDC, reserves=("1000 WETH", "2_100_000 USDC"), fee="0.30%")
    a = dex.arb(cheap, dear)
    assert a.profitable and a.profit.wei > 0
    assert 0 < a.size.wei < dear.reserves[1].wei            # an interior optimum
    assert a.route == ("UniswapV2", "UniswapV2")            # buy WETH on cheap, sell on dear

    # Re-run the route on clones and confirm the realised profit is exactly a.profit.
    buy, sell = cheap.clone(), dear.clone()                 # cheap WETH is on `cheap`
    t0_out = buy.swap(USDC.amount(USDC.to_human(a.size.wei)), into="WETH").out
    t1_back = sell.swap(WETH.amount(t0_out.human), into="USDC").out
    assert t1_back.wei - a.size.wei == a.profit.wei

    # No edge when the pools are identical.
    same = dex.arb(cheap.clone(), cheap.clone())
    assert not same.profitable and same.route is None


def test_arb_profit_is_the_maximum():
    cheap = dex.UniswapV2(WETH, USDC, reserves=("1000 WETH", "2_000_000 USDC"), fee="0.30%")
    dear = dex.UniswapV2(WETH, USDC, reserves=("1000 WETH", "2_100_000 USDC"), fee="0.30%")
    a = dex.arb(cheap, dear)

    def profit_at(x):
        t0 = cheap._c.amount_out(1, 0, x)            # USDC(1)->WETH(0) on cheap
        return dear._c.amount_out(0, 1, t0) - x      # WETH->USDC on dear

    # No nearby size beats the reported optimum.
    for dx in (-1000, -10, -1, 1, 10, 1000):
        assert profit_at(a.size.wei + dx) <= a.profit.wei


def test_arb_searches_past_a_v3_pools_current_balances():
    # Little liquidity at the current price (2000 to 2001 USDC), a lot from 2001 to 2100:
    # the best size is far above balances() of the v3 pool, which the search used to cap at.
    def tick(price):
        import math
        return int(math.sqrt(price * 1e6 / 1e18) * 2 ** 96)

    thin, deep = 10 ** 12, 10 ** 17
    cheap = dex.UniswapV3(WETH, USDC, tick(2000), thin, fee="0.05%",
                          ticks=[(tick(2001), deep - thin), (tick(2100), -deep)])
    dear = dex.UniswapV2(WETH, USDC, reserves=("5000 WETH", "10_500_000 USDC"), fee="0.30%")
    a = dex.arb(cheap, dear)
    assert a.size.wei == 70_100_242_106, f"arb size {a.size.human} USDC, want 70100.242106"
    assert a.profit.wei == 1_587_470_190, f"arb profit {a.profit.human} USDC, want 1587.47019"


def test_arb_searches_past_a_v3_range_with_no_liquidity_at_the_price():
    # Same pools, but no liquidity at the current price: the swap passes the empty range
    # for free and continues at the next tick, so the profit is almost the same.
    def tick(price):
        import math
        return int(math.sqrt(price * 1e6 / 1e18) * 2 ** 96)

    deep = 10 ** 17
    cheap = dex.UniswapV3(WETH, USDC, tick(2000), 0, fee="0.05%",
                          ticks=[(tick(2001), deep), (tick(2100), -deep)])
    dear = dex.UniswapV2(WETH, USDC, reserves=("5000 WETH", "10_500_000 USDC"), fee="0.30%")
    a = dex.arb(cheap, dear)
    assert a.size.wei == 70_099_580_993, f"arb size {a.size.human} USDC, want 70099.580993"
    assert a.profit.wei == 1_587_469_834, f"arb profit {a.profit.human} USDC, want 1587.469834"


def _fake_rpc(table):
    """An RPC double: table maps (method) -> result, or (method, key) for eth_call data."""
    def rpc(method, params):
        if method == "eth_call":
            return table[("eth_call", params[0]["data"])]
        return table[method]
    return rpc


def test_from_evm_pool_v2_and_v3():
    # v2 getReserves(): (reserve0, reserve1, blockTimestampLast).
    v2_reserves = "0x" + _word(1000 * 10**18) + _word(2_000_000 * 10**6) + _word(0)
    rpc_v2 = _fake_rpc({("eth_call", "0x0902f1ac"): v2_reserves})
    pool = dex.from_evm_pool("0xpool", WETH, USDC, rpc_v2, kind="v2", fee="0.30%")
    assert pool.reserves[0].wei == 1000 * 10**18
    assert pool.reserves[1].wei == 2_000_000 * 10**6

    # v3 slot0() first word is sqrtPriceX96; liquidity() is one word.
    slot0 = "0x" + _word(1959100328691929984878240664321702) + _word(0) * 6
    liq = "0x" + _word(2580696918646962643)
    rpc_v3 = _fake_rpc({("eth_call", "0x3850c7bd"): slot0,
                        ("eth_call", "0x1a686502"): liq})
    v3 = dex.from_evm_pool("0xpool", USDC, WETH, rpc_v3, kind="v3", fee="0.05%")
    assert v3.sqrt_price == 1959100328691929984878240664321702
    assert v3.quote("1000 USDC").exact_wei == 611128907033491490   # the known snapshot


def test_tape_from_evm_logs():
    pool = dex.UniswapV2(WETH, USDC, reserves=("1000 WETH", "2_000_000 USDC"), fee="0.30%")
    one_weth = _word(10**18)
    zero = _word(0)
    logs = [{"blockNumber": "0x10", "data": "0x" + one_weth + zero + zero + zero}]
    rpc = _fake_rpc({"eth_getLogs": logs})
    tape = dex.tape_from_evm_logs(pool, rpc, from_block=15, to_block=17, address="0xpool")
    bt = tape.replay()
    rows = bt if isinstance(bt, list) else bt.to_dict("records")
    c = dex.UniswapV2(WETH, USDC, reserves=("1000 WETH", "2_000_000 USDC"), fee="0.30%")
    c.swap("1 WETH")
    assert rows[-1]["reserve0"] == c.reserves[0].wei


def _rows(tape):
    bt = tape.replay()
    return bt if isinstance(bt, list) else bt.to_dict("records")


def _v2_log(in0, in1, out0, out1, **fields):
    return {"blockNumber": "0x10", "data": "0x" + "".join(map(_word, (in0, in1, out0, out1))),
            **fields}


# Two swaps of the mainnet pool 0x88e6a0c2ddd26feeb64f039a2c41296fcb3f5640, USDC/WETH 0.05%:
# the sqrt price and the liquidity before the swap, its log, and the sqrt price after it.
V3_SWAPS = [
    # USDC in, 0xd0f648cb90177e06a71c2aa0b7269a6cbce96d06c1dd5fc84fcd60253453849c
    (0x6127d921deead23d3520c94df533, 0x148bf2d11d41ddb0,
     {"blockNumber": "0x1984b52", "removed": False, "data": "0x"
      "000000000000000000000000000000000000000000000000000000000aaf2960"
      "fffffffffffffffffffffffffffffffffffffffffffffffffe763ff5beac5045"
      "0000000000000000000000000000000000006127c5f7f71c6f3e5e3580bb6da6"
      "000000000000000000000000000000000000000000000000148bf2d11d41ddb0"
      "00000000000000000000000000000000000000000000000000000000000316c7"},
     0x6127c5f7f71c6f3e5e3580bb6da6),
    # WETH in, 0x5f11fb8fb9600954991fcb144427ad366dc53263b4701d466aa0e1c6ff43bfa5
    (0x61303a070ab21119d96ffda8011d, 0x148bfa7a60ad6c24,
     {"blockNumber": "0x198497a", "removed": False, "data": "0x"
      "fffffffffffffffffffffffffffffffffffffffffffffffffffffffffbe61c19"
      "000000000000000000000000000000000000000000000000009765051c77515f"
      "00000000000000000000000000000000000061304164612cc587a789b4096623"
      "000000000000000000000000000000000000000000000000148bfa7a60ad6c24"
      "00000000000000000000000000000000000000000000000000000000000316ce"},
     0x61304164612cc587a789b4096623),
]


def test_tape_from_evm_logs_of_a_v3_pool():
    for before, liquidity, log, after in V3_SWAPS:
        asked = []

        def rpc(method, params):
            if method == "eth_call":
                return "0x" + _word(before if params[0]["data"] == "0x3850c7bd" else liquidity)
            asked.append(params[0])
            return [log]

        pool = dex.from_evm_pool("0xpool", USDC, WETH, rpc, kind="v3", fee="0.05%")
        rows = _rows(dex.tape_from_evm_logs(pool, rpc, from_block=1, to_block=2))
        # The v3 Swap event, asked from the address that the pool was read from.
        assert asked[0]["address"] == "0xpool"
        assert asked[0]["topics"] == [
            "0xc42079f94a6350d7e6235f29174924f928cc2ac818eb64fed8004e115fbcca67"]
        # The replayed price is the one that the chain had after the swap.
        chain = dex.UniswapV3(USDC, WETH, after, liquidity, fee="0.05%")
        assert [row["price"] for row in rows] == [float(chain.spot_price)]
        assert rows[0]["price"] != float(pool.spot_price)
        assert rows[0]["ts"] == int(log["blockNumber"], 16)


def test_from_evm_pool_keeps_the_address():
    rpc = _fake_rpc({("eth_call", "0x0902f1ac"): "0x" + _word(10**21) + _word(2 * 10**12) + _word(0),
                     "eth_getLogs": [_v2_log(10**18, 0, 0, 1990 * 10**6)]})
    pool = dex.from_evm_pool("0xpool", WETH, USDC, rpc, kind="v2")
    assert pool.address == pool.clone().address == "0xpool"
    assert len(_rows(dex.tape_from_evm_logs(pool.clone(), rpc, 1, 2))) == 1
    by_hand = dex.UniswapV2(WETH, USDC, reserves=("1000 WETH", "2_000_000 USDC"))
    assert by_hand.address is None


def test_from_evm_logs_skips_a_log_of_a_block_that_was_rolled_back():
    pool = dex.UniswapV2(WETH, USDC, reserves=("1000 WETH", "2_000_000 USDC"))
    logs = [_v2_log(10**18, 0, 0, 1990 * 10**6, removed=True),
            _v2_log(2 * 10**18, 0, 0, 3980 * 10**6, removed=False)]
    expected = pool.clone()
    expected.swap("2 WETH")
    rows = _rows(dex.Tape.from_evm_logs(pool, logs))
    assert [int(r["reserve0"]) for r in rows] == [expected.reserves[0].wei]


def test_from_evm_logs_takes_the_input_less_what_was_returned():
    pool = dex.UniswapV2(WETH, USDC, reserves=("1000 WETH", "2_000_000 USDC"))
    for log, amount in ((_v2_log(10**12, 10_000 * 10**6, 4 * 10**18, 0), "10000 USDC"),
                        (_v2_log(5 * 10**18, 7, 10**18, 7900 * 10**6), "4 WETH")):
        expected = pool.clone()
        expected.swap(amount)
        rows = _rows(dex.Tape.from_evm_logs(pool, [log]))
        assert [(int(r["reserve0"]), int(r["reserve1"])) for r in rows] == [
            tuple(r.wei for r in expected.reserves)]


def test_evm_logs_need_a_pool_that_logs_swaps():
    ray = dex.RaydiumCp(WETH, USDC, reserves=("1000 WETH", "2_000_000 USDC"))
    for call in (lambda: dex.Tape.from_evm_logs(ray, []),
                 lambda: dex.tape_from_evm_logs(ray, lambda method, params: [], 1, 2, "0xpool")):
        try:
            call()
        except ValueError as e:
            assert "RaydiumCp" in str(e)
        else:
            raise AssertionError("a RaydiumCp pool was accepted")


def test_tape_from_solana_vault_deltas():
    WSOL = dex.Token("WSOL", 9)
    pool = dex.RaydiumCp(WSOL, USDC, reserves=("13831.187668587 WSOL",
                         "13771991.024747 USDC"), trade_fee="0.25%")
    # A swap that sold 1 WSOL into vault0 and paid USDC out of vault1.
    tx = {
        "blockTime": 1700,
        "transaction": {"message": {"accountKeys": [{"pubkey": "vault0"},
                                                    {"pubkey": "vault1"}]}},
        "meta": {
            "preTokenBalances": [{"accountIndex": 0, "uiTokenAmount": {"amount": "0"}},
                                 {"accountIndex": 1, "uiTokenAmount": {"amount": "1000000000"}}],
            "postTokenBalances": [{"accountIndex": 0, "uiTokenAmount": {"amount": "1000000000"}},
                                  {"accountIndex": 1, "uiTokenAmount": {"amount": "998000000"}}],
        },
    }
    rpc = _fake_rpc({"getTransaction": tx})
    tape = dex.tape_from_solana(pool, ["sig1"], rpc, vault0="vault0", vault1="vault1")
    bt = tape.replay()
    rows = bt if isinstance(bt, list) else bt.to_dict("records")
    # vault0 (WSOL) gained 1 WSOL -> a token0-for-token1 sell of 1e9 wei.
    c = dex.RaydiumCp(WSOL, USDC, reserves=("13831.187668587 WSOL",
                      "13771991.024747 USDC"), trade_fee="0.25%")
    c.swap("1 WSOL")
    assert rows[-1]["reserve0"] == c.reserves[0].wei
    assert rows[0]["ts"] == 1700


def _solana_tx(block_time, change0, change1):
    """A transaction that changes the balances of the two vaults by these amounts."""
    def balances(a, b):
        return [{"accountIndex": 0, "uiTokenAmount": {"amount": str(a)}},
                {"accountIndex": 1, "uiTokenAmount": {"amount": str(b)}}]
    return {"blockTime": block_time,
            "transaction": {"message": {"accountKeys": ["vault0", "vault1"]}},
            "meta": {"preTokenBalances": balances(10**21, 10**13),
                     "postTokenBalances": balances(10**21 + change0, 10**13 + change1)}}


def test_tape_from_solana_takes_signatures_from_new_to_old():
    # Three swaps in one second, then one in the next: only the order of the node tells them apart.
    history = {"a": _solana_tx(100, 10**19, -1),        # sells 10 WETH
               "b": _solana_tx(100, -1, 5 * 10**9),     # buys WETH for 5,000 USDC
               "c": _solana_tx(100, 2 * 10**19, -1),    # sells 20 WETH
               "d": _solana_tx(101, -1, 7 * 10**9)}     # buys WETH for 7,000 USDC

    def rpc(method, params):
        if method == "getSignaturesForAddress":
            return [{"signature": s} for s in ("d", "c", "b", "a")]
        return history[params[0]]

    def pool():
        return dex.UniswapV2(WETH, USDC, reserves=("1000 WETH", "2_000_000 USDC"))

    signatures = [s["signature"] for s in rpc("getSignaturesForAddress", ["pool"])]
    bt = dex.tape_from_solana(pool(), signatures, rpc, "vault0", "vault1").replay()
    rows = bt if isinstance(bt, list) else bt.to_dict("records")

    expected = pool()
    reserves = []
    for amount in ("10 WETH", "5000 USDC", "20 WETH", "7000 USDC"):
        expected.swap(amount)
        reserves.append(tuple(r.wei for r in expected.reserves))
    assert [(int(r["reserve0"]), int(r["reserve1"])) for r in rows] == reserves
    assert [r["ts"] for r in rows] == [100, 100, 100, 101]


if __name__ == "__main__":
    for fn in (test_router_best_matches_direct_quote,
               test_router_compares_outputs_with_different_decimals,
               test_router_tells_outputs_one_wei_apart,
               test_router_tie_keeps_the_order_of_the_pools,
               test_arb_interior_optimum_matches_clone_execution,
               test_arb_profit_is_the_maximum,
               test_arb_searches_past_a_v3_pools_current_balances,
               test_arb_searches_past_a_v3_range_with_no_liquidity_at_the_price,
               test_from_evm_pool_v2_and_v3,
               test_tape_from_evm_logs,
               test_tape_from_evm_logs_of_a_v3_pool,
               test_from_evm_pool_keeps_the_address,
               test_from_evm_logs_skips_a_log_of_a_block_that_was_rolled_back,
               test_from_evm_logs_takes_the_input_less_what_was_returned,
               test_evm_logs_need_a_pool_that_logs_swaps,
               test_tape_from_solana_vault_deltas,
               test_tape_from_solana_takes_signatures_from_new_to_old):
        fn()
        print("ok:", fn.__name__)
    print("test_dex_router: OK")
