from decimal import Decimal

FIRST, LAST = 19_000_000, 19_000_500       # the block range of the page


def words(*values):
    return "0x" + "".join(f"{value:064x}" for value in values)


# A chain with one v2 pair, USDC/WETH: ten sales of 50 WETH in the range of the
# page and a price of its own in the latest block. The v3 pool is that of
# how-to/price-a-dex-swap.md.
before, latest = [50_000_000 * 10**6, 25_000 * 10**18], [70_000_000 * 10**6, 18_000 * 10**18]
at_end, swap_logs = list(before), []
for i in range(10):
    paid = 50 * 10**18
    got = at_end[0] * paid * 997 // (at_end[1] * 1000 + paid * 997)
    at_end = [at_end[0] - got, at_end[1] + paid]
    swap_logs.append({"blockNumber": hex(FIRST + 1 + i), "topics": [],
                      "data": words(0, paid, got, 0)})


def balances(weth_, usdc_):
    return [{"accountIndex": i, "uiTokenAmount": {"amount": str(amount)}}
            for i, amount in ((1, weth_), (2, usdc_))]


pool_address, base_vault, quote_vault = "pool", "vault0", "vault1"
# Sales of 10 and 20 WETH in one second: only the order of the signatures tells
# which came first. Of the 0.25% fee of a sale, the protocol (12%) and fund (4%)
# shares are set aside before the next one comes; the rest stays in the pool.
vaults = [(10**21, 2 * 10**12)]
moves = []
for size in (10**19, 2 * 10**19):
    weth_, usdc_ = vaults[-1]
    fee = -(-size * 2500 // 10**6)
    paid = size - fee
    got = usdc_ * paid // (weth_ + paid)
    kept = size - fee * 120_000 // 10**6 - fee * 40_000 // 10**6
    vaults.append((weth_ + kept, usdc_ - got))
    moves.append(((weth_, usdc_), (weth_ + size, usdc_ - got)))
sales = {name: {"blockTime": 5,
                "transaction": {"message": {"accountKeys": ["user", "vault0", "vault1"]}},
                "meta": {"preTokenBalances": balances(*moves[i][0]),
                         "postTokenBalances": balances(*moves[i][1])}}
         for i, name in enumerate(["first", "second"])}


def rpc(method, params):
    if method == "getSignaturesForAddress":
        return [{"signature": "second"}, {"signature": "first"}]
    if method == "getTransaction":
        return sales[params[0]]
    if method == "eth_getLogs":
        assert (int(params[0]["fromBlock"], 16), int(params[0]["toBlock"], 16)) == (FIRST, LAST)
        return swap_logs
    call, block = params
    return {"0x0902f1ac": words(*(latest if block == "latest" else before), 0),
            "0x3850c7bd": words(1959100328691929984878240664321702, 0, 0, 0, 0, 0, 1),
            "0x1a686502": words(2580696918646962643)}[call["data"]]


def rows_of(table):
    return table.to_dict("records") if hasattr(table, "to_dict") else table


def venues_rank_as_shown():
    rows = rows_of(r.table("50000 USDC", into="WETH"))
    assert pool is ray and [
        (row["venue"], round(row["out_human"], 4), round(row["impact_pct"], 3)) for row in rows
    ] == [("RaydiumCp", 24.3308, 2.677), ("UniswapV2", 24.3189, 2.725)]


def arb_is_the_one_shown():
    assert str(a.size).startswith("21717.774391") and str(a.profit).startswith("469.578256")
    assert a.route == ("UniswapV2", "UniswapV2") and a.profitable


def prices_are_weth_per_usdc():
    assert 1500 < 1 / pool.spot_price < 1700
    assert abs(1 / v2.spot_price - Decimal(70_000_000) / 18_000) < 1


def ticks_matter_only_past_the_range():
    small, large = "100000 USDC", "2000000 USDC"
    assert str(pool.quote(small).out) == str(with_ticks.quote(small).out)
    assert str(pool.quote(large).out) == "1199.298504904092913028 WETH"
    assert str(with_ticks.quote(large).out) == "1103.723231793456950185 WETH"


def replay_ends_where_the_chain_does():
    rows = rows_of(bt)
    assert len(rows) == 10
    assert [rows[-1]["reserve0"], rows[-1]["reserve1"]] == at_end


def solana_sales_are_in_order():
    rows = rows_of(tape.replay())
    assert [(row["reserve0"], row["reserve1"]) for row in rows] == vaults[1:]
    assert not any(row["drift"] for row in rows)


AFTER = {
    "r = dex.Router([uni, ray])": venues_rank_as_shown,
    "a = dex.arb(cheap, dear)": arb_is_the_one_shown,
    "pool.spot_price       # read from slot0() + liquidity()": prices_are_weth_per_usdc,
    "with_ticks = dex.UniswapV3(usdc, weth, pool.sqrt_price, pool.liquidity,":
        ticks_matter_only_past_the_range,
    "def rpc_at(block):": replay_ends_where_the_chain_does,
    "tape = dex.tape_from_solana(ray, signatures, rpc, vault0=base_vault, vault1=quote_vault)":
        solana_sales_are_in_order,
}
