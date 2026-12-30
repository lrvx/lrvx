executor, symbol = lrvx.SimulatedExecutor(), 1


def fills_are_worse():
    for i, one in enumerate((symbol, 2)):
        executor.on_book_snapshot(one, [(99.75, 10.0)], [(100.0, 10.0)])
        executor.submit_order(i + 1, "buy", 0.0, 1.0, type="market", symbol=one)
    fills = [fill["price"] for fill in executor.fills_list()]
    # Three ticks of 0.25 for the symbol of the page, 5 bps for any other.
    assert np.allclose(fills, [100.75, 100.05]), fills


AFTER = {'executor.set_default_slippage("fixed_bps", bps=5.0)': fills_are_worse}
