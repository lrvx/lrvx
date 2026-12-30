g = lrvx.IndicatorGraph()
g.set_bars(0, given_closes())


def node(graph, symbol):
    return graph.close(symbol) * 2


def cycle_is_refused():
    try:
        g.require(0, "a")
    except lrvx.LrvxError as error:
        assert error.code == "E_GRAPH_002", error
    else:
        raise AssertionError("the cycle was not refused")


def fix_has_values():
    for name in ("a_prev", "a", "b", "c"):
        assert np.isfinite(g.require(0, name)).all(), name


SUBST = {
    "fn=...": "fn=node",
    # The comment between the wrong graph and the right one.
    "# making `c` literally depend on `a`.": "cycle_is_refused()",
}
AFTER = {'g.add_node("c",      deps=["a_prev"], fn=...)': fix_has_values}
