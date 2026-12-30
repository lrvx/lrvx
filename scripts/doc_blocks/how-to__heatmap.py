given_csv("data.csv")
given_my_strategies()


def sweep_is_drawn():
    ran = [r["stats"] for r in results if r["params"][0] < r["params"][1]]
    assert len(results) == 16 and all(s["total_trades"] > 0 for s in ran)
    page = open("sweep.html").read()
    assert "<svg" in page and "slow=100" in page


AFTER = {"from lrvx.report import write_heatmap": sweep_is_drawn}
