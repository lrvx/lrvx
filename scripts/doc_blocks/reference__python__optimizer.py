rng = np.random.default_rng(1)
group1, group2 = rng.normal(0.0, 1.0, (2, 200))
x = np.arange(50.0)
y = -2 * x
data = rng.normal(5.0, 1.0, 200)
SUBST = {", ...]": "]"}       # the arrays go on where the page has dots


def pipeline_traded():
    assert idx.size > 10 and len(trade_pnls) > 10 and lo < med < hi
    assert np.isfinite(param_sharpes).all() and -1 <= r <= 1


AFTER = {"p_value = float(np.mean(random_pnls >= base_pnl))": pipeline_traded}
