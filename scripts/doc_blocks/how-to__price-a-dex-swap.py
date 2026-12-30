from decimal import Decimal


def refused(size, message):
    try:
        pool.quote(size)
    except ValueError as error:
        assert message in str(error), error
    else:
        raise AssertionError(f"{size} got a quote")


def quote_is_the_one_shown():
    assert pool.spot_price == 2000
    assert str(q.out).startswith("19743.160687") and q.exact_wei == 19743160687
    assert str(q.price_impact).startswith("0.01284")
    assert str(q.avg_price).startswith("1974.31")


def only_the_clone_moved():
    assert pool.spot_price == 2000 and sized.spot_price < 2000


def v3_quote_is_the_one_shown():
    assert v3.quote("1000 USDC").exact_wei == 611128907033491490
    assert abs(v3b.spot_price / v3.spot_price - 1) < Decimal("1e-9")


def table_is_the_one_shown():
    rows = pool.depth(["1 WETH", "10 WETH"])
    if hasattr(rows, "to_dict"):      # with pandas installed
        rows = rows.to_dict("records")
    assert [round(float(row["impact_pct"]), 3) for row in rows] == [0.399, 1.284]


# Both lines raise, so each is a call that checks the error in the comment.
SUBST = {
    'pool.quote("1 DAI") ': 'refused("1 DAI", "unknown token \'DAI\'")',
    'pool.quote("0.000000000001 WETH")':
        'refused("0.000000000001 WETH", "swap of 0.000000000001 WETH -> USDC returned 0 -- ")',
}
AFTER = {
    'q = pool.quote("10 WETH")': quote_is_the_one_shown,
    "sized = pool.clone()": only_the_clone_moved,
    "v3.sqrt_price, v3.liquidity      # the current state, exact": v3_quote_is_the_one_shown,
    'pool.depth(["1 WETH", "10 WETH", "50 WETH", "200 WETH"])': table_is_the_one_shown,
}
