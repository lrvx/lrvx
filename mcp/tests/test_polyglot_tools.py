"""Unit tests for the polyglot MCP tools.

Each test calls the framework-agnostic tool function directly (no MCP
client) so failure surfaces are tight. The bundled data must already
be in sync (run ``python3 scripts/sync_mcp_data.py`` once before
running these tests in a fresh checkout).
"""
from __future__ import annotations

import sys
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "mcp"))

from lrvx_mcp.tools import (
    _data,
    docs_search as docs_search_tool,
    examples,
    lookup,
    overview,
    scaffold,
    venue,
)


# ── lookup_symbol ─────────────────────────────────────────────────────


def test_lookup_symbol_known_struct():
    out = lookup.lookup_symbol("LrvxBarData")
    assert "LrvxBarData" in out
    assert "capi" in out
    # Cross-language hit: every binding should contribute *something*
    # for a core event struct unless a binding is in allowlist mode.
    assert "struct" in out


def test_bare_struct_name_maps_to_its_capi_spelling():
    assert "LrvxBarData" in lookup._ir_name_to_capi_keys("BarData")


def test_lrvx_prefixed_c_spelling_resolves_the_cpp_type():
    manifest = _data.load_binding_manifest()
    assert "SimulatedExecutor" in lookup._by_name(manifest, "cpp")
    hit = lookup._resolve_cpp("LrvxSimulatedExecutor", manifest, None)
    assert hit is not None


def test_lookup_symbol_known_macro():
    out = lookup.lookup_symbol("LRVX_SIGNAL_TYPE_MARKET")
    assert "LRVX_SIGNAL_TYPE_MARKET" in out
    assert "capi" in out
    assert "macro" in out
    assert "#define LRVX_SIGNAL_TYPE_MARKET 0" in out


def test_lookup_symbol_indicator_short_name():
    """`ema` → finds lrvx_indicator_ema in C, plus exposed forms across
    bindings (the function `ema` is exported by both pybind11 and NAPI;
    `EMA` exists as a class — that's a separate lookup)."""
    out = lookup.lookup_symbol("ema")
    assert "lrvx_indicator_ema" in out
    # Python + Node both export at least one form.
    assert "python" in out
    assert "node" in out


def test_lookup_symbol_indicator_class_name():
    """`EMA` → finds the class form across bindings."""
    out = lookup.lookup_symbol("EMA")
    assert "EMA" in out
    assert "python" in out


def _indicator_functions() -> list[str]:
    prefix = "lrvx_indicator_"
    return [fn["name"][len(prefix):]
            for fn in _data.load_ir_snapshot()["functions"]
            if fn["name"].startswith(prefix)
            and not fn["name"].startswith(prefix + "graph_")]


def _row(out: str, binding: str) -> str | None:
    """The local name in the table row of one binding."""
    for line in out.splitlines():
        if line.startswith(f"| {binding} | "):
            return line.split("`")[1]
    return None


def test_lookup_symbol_names_the_wrapper_of_each_indicator():
    """`lrvx_indicator_macd` is `macd`, not the first name of the group."""
    manifest = _data.load_binding_manifest()
    python = {s["name"] for s in manifest["bindings"]["pybind11"]["symbols"]
              if s["kind"] == "function"}
    node = {s["name"] for s in manifest["bindings"]["napi"]["symbols"]
            if s["kind"] == "function"}
    names = _indicator_functions()
    assert "macd" in names and "parkinson_vol" in names
    for name in names:
        out = lookup.lookup_symbol(f"lrvx_indicator_{name}")
        assert _row(out, "python") == name
        assert name in python
        in_node = _row(out, "node")
        assert in_node in node
        assert in_node.replace("_", "").lower() == name.replace("_", "")
        assert "No exact match" not in out


@pytest.mark.parametrize("binding, name", [
    ("python", "aggregate_range_bars"),
    ("node", "aggregateRangeBars"),
])
def test_lookup_symbol_names_the_wrapper_outside_the_indicators(binding, name):
    for language in (None, binding):
        out = lookup.lookup_symbol("lrvx_aggregate_range_bars", language=language)
        assert _row(out, binding) == name
        assert "No exact match" not in out


@pytest.mark.parametrize("kind", ["struct", "macro"])
def test_function_wrapper_is_for_functions_only(kind):
    match = {"kind": kind, "name": "lrvx_version"}
    symbols = {"version": {"name": "version", "kind": "function"}}
    assert lookup._function_wrapper(match, symbols) is None


def test_function_wrapper_takes_the_camel_case_form():
    match = {"kind": "function", "name": "lrvx_indicator_rolling_zscore"}
    symbols = {"rollingZscore": {"name": "rollingZscore", "kind": "function"}}
    assert lookup._function_wrapper(match, symbols) is symbols["rollingZscore"]


@pytest.mark.parametrize("language", [None, "python", "node"])
def test_lookup_symbol_without_a_wrapper_lists_candidates(language):
    """A C function without a wrapper of its own: the names of its group are
    candidates, not the answer."""
    out = lookup.lookup_symbol("lrvx_indicator_graph_step", language=language)
    for binding in ("python", "node"):
        assert _row(out, binding) is None
        listed = f"- **{binding}**: no exact match" in out
        assert listed == (language in (None, binding))
    assert "Candidates from the group `indicatorgraph`: `IndicatorGraph`" in out


def test_lookup_symbol_unknown():
    out = lookup.lookup_symbol("ThisSymbolDoesNotExist_xyz")
    assert "no match" in out.lower()


def test_lookup_symbol_language_filter():
    full = lookup.lookup_symbol("LrvxBarData")
    capi_only = lookup.lookup_symbol("LrvxBarData", language="capi")
    assert "capi" in capi_only
    # Filter restricts the table; full output mentions other bindings,
    # filtered output should not.
    assert capi_only.count("|") <= full.count("|")


def test_lookup_symbol_invalid_language():
    out = lookup.lookup_symbol("LrvxBarData", language="rust")
    assert "unknown language" in out


def test_lookup_symbol_requires_string():
    out = lookup.lookup_symbol("")
    assert "required" in out.lower() or "must be" in out.lower()


def test_lookup_symbol_attaches_gotcha_when_keyed_input():
    """A gotcha keyed on `Strategy.market_buy` should attach when the
    user types `market_buy` — even if the resolver finds no symbol,
    the curated footgun is the real reason the tool exists for this
    name."""
    out = lookup.lookup_symbol("market_buy")
    assert "Gotchas" in out
    assert "tick step" in out


def test_lookup_symbol_attaches_gotcha_when_resolved():
    """When the resolver does match (e.g. `Strategy`), gotchas on any
    member key (`Strategy.symbols`) are still surfaced via tail-segment
    matching."""
    out = lookup.lookup_symbol("symbols")
    assert "subscribed" in out.lower()


@pytest.mark.parametrize(
    "klass",
    [
        "Account",
        "VenueStack",
        "LiquidationEngine",
        "FeeSchedule",
        "FundingSchedule",
        "RateLimitPolicy",
        "VenueAvailability",
        "SimulatedExecutor",
    ],
)
def test_lookup_symbol_finds_polyglot_classes(klass: str):
    """Polyglot classes (Account, VenueStack, LiquidationEngine,
    ...) have no C-ABI symbol with that exact spelling. The resolver
    must consult the inverted class->group index from
    binding_manifest.json so an AI agent searching for the class name
    actually finds it."""
    out = lookup.lookup_symbol(klass)
    assert "no match" not in out.lower(), (
        f"polyglot class {klass!r} unresolved; lookup_symbol returned:\n{out}"
    )
    assert "python" in out
    # napi should also list it (every polyglot class lives in both
    # pybind11 and napi manifests).
    assert "node" in out


# ── list_bindings ─────────────────────────────────────────────────────


@pytest.mark.parametrize("language",
                         ["capi", "python", "node", "codon"])
def test_list_bindings_non_empty(language):
    out = lookup.list_bindings(language=language)
    assert "binding" in out
    # Each surface should have at least a few symbols listed.
    rows = [l for l in out.splitlines() if l.startswith("| `")]
    assert len(rows) > 5, f"{language} surface looks empty: {out}"


def test_list_bindings_quickjs_is_documented_empty():
    """QuickJS contributes nothing today — the tool should explain that
    rather than silently returning empty."""
    out = lookup.list_bindings(language="quickjs")
    assert "QuickJS" in out or "quickjs" in out.lower()


def test_list_bindings_filter_reduces():
    full = lookup.list_bindings(language="capi", limit=200)
    filtered = lookup.list_bindings(language="capi",
                                     filter="indicator", limit=200)
    assert full.count("\n| `") > filtered.count("\n| `")
    assert "indicator" in filtered.lower()


def test_list_bindings_limit_truncates():
    full = lookup.list_bindings(language="capi", limit=10)
    rows = [l for l in full.splitlines() if l.startswith("| `lrvx_")]
    assert len(rows) <= 10


def test_list_bindings_invalid_language():
    out = lookup.list_bindings(language="ruby")
    assert "unknown language" in out


# ── get_example ───────────────────────────────────────────────────────


def test_get_example_known_topic():
    out = examples.get_example("backtest")
    assert "backtest" in out.lower()
    assert "```" in out, "expected fenced code block in get_example output"


def test_get_example_language_filter():
    out = examples.get_example("backtest", language="python")
    assert "python" in out.lower()
    # Should not include codon-only examples.
    assert "codon_" not in out or "python" in out.split("```")[0].lower()


def test_get_example_unknown_topic():
    out = examples.get_example("does-not-exist")
    assert "unknown topic" in out


def test_get_example_invalid_language():
    out = examples.get_example("backtest", language="rust")
    assert "unknown language" in out


def test_get_example_topic_with_no_match_is_friendly():
    out = examples.get_example("risk")  # we don't bundle risk examples yet
    assert "no examples" in out.lower() or "```" in out


# ── scaffold_strategy ─────────────────────────────────────────────────


@pytest.mark.parametrize("kind", scaffold.SUPPORTED_KINDS)
def test_scaffold_python_parses_and_validates(kind):
    """Template-rot gate for Python — every (kind) renders code that
    (a) compiles in Python, (b) passes the existing validate_strategy."""
    import ast

    from lrvx_mcp.tools import strategy

    rendered = scaffold.scaffold_strategy(language="python", kind=kind,
                                          name="MyStrat")
    # Strip the markdown wrapper to recover raw source.
    code = _extract_code_block(rendered, "python")
    assert "MyStrat" in code
    ast.parse(code)
    out = strategy.validate_strategy(code)
    # validate_strategy returns Markdown; OK status is the success signal.
    assert "OK" in out
    assert "FAIL" not in out and "missing" not in out.lower()


@pytest.mark.parametrize("kind", scaffold.SUPPORTED_KINDS)
def test_scaffold_node_parses(kind):
    """Template-rot gate for Node — ensure the rendered JS is at least
    syntactically valid by checking it via Node's `--check` if Node is
    available. Skip cleanly when Node is not installed."""
    import shutil
    import subprocess
    import tempfile

    rendered = scaffold.scaffold_strategy(language="node", kind=kind,
                                          name="MyStrat")
    code = _extract_code_block(rendered, "javascript")
    assert "MyStrat" in code

    node = shutil.which("node")
    if node is None:
        pytest.skip("node not available — JS template parse check skipped")
    with tempfile.NamedTemporaryFile(suffix=".mjs", delete=False) as f:
        f.write(code.encode("utf-8"))
        tmp = f.name
    try:
        # `node --check <file>` parses without executing.
        result = subprocess.run([node, "--check", tmp],
                                capture_output=True, text=True)
        assert result.returncode == 0, (
            f"node --check failed for {kind!r}: {result.stderr}"
        )
    finally:
        Path(tmp).unlink(missing_ok=True)


def test_scaffold_invalid_language():
    out = scaffold.scaffold_strategy(language="rust")
    assert "unsupported language" in out


def test_scaffold_missing_language_is_required():
    """language is required — picking the binding for the user is wrong."""
    out = scaffold.scaffold_strategy()
    assert "`language` is required" in out
    assert "polyglot" in out


def test_scaffold_invalid_kind():
    out = scaffold.scaffold_strategy(language="python", kind="quantum-driven")
    assert "unsupported kind" in out


def test_scaffold_invalid_name():
    out = scaffold.scaffold_strategy(language="python", name="123 not an ident")
    assert "valid identifier" in out


def test_scaffold_includes_next_steps():
    """Tool result includes a Next steps section with docs_search queries
    so the agent has explicit pointers at recording / backtest / layout."""
    rendered = scaffold.scaffold_strategy(language="python", kind="bar-driven",
                                           name="MyStrat")
    assert "## Next steps" in rendered
    assert 'docs_search("project layout")' in rendered
    assert 'docs_search("record tape")' in rendered
    assert 'docs_search("backtest")' in rendered


@pytest.mark.parametrize("language", ["codon", "quickjs"])
@pytest.mark.parametrize("kind", scaffold.SUPPORTED_KINDS)
def test_scaffold_codon_quickjs_renders(language, kind):
    """Template-rot gate for the new languages — every (language, kind)
    combination renders with the strategy class name substituted."""
    rendered = scaffold.scaffold_strategy(language=language, kind=kind,
                                           name="MyStrat")
    assert "MyStrat" in rendered
    assert "scaffold_strategy:" in rendered  # markdown header
    assert "## Next steps" in rendered


def _extract_code_block(rendered: str, lang: str) -> str:
    """Pull the body of the first ```<lang> ... ``` fence."""
    in_block = False
    out: list[str] = []
    for line in rendered.splitlines():
        if not in_block and line.strip() == f"```{lang}":
            in_block = True
            continue
        if in_block and line.strip() == "```":
            break
        if in_block:
            out.append(line)
    return "\n".join(out)


# ── docs_search ───────────────────────────────────────────────────────


def test_docs_search_known_query():
    out = docs_search_tool.docs_search("walk forward", k=3)
    assert "walk forward" in out.lower() or "walk-forward" in out.lower()
    assert "docs/" in out


def test_docs_search_phrase_with_punctuation():
    """Inputs with dashes / punctuation must not blow up the FTS5 parser."""
    out = docs_search_tool.docs_search("walk-forward", k=3)
    assert "no matches" not in out.lower()


def test_docs_search_multi_word_and_matches():
    """Plain multi-word queries AND-match every token rather than
    requiring an exact phrase. A query like `ccxt fetch_ohlcv historical`
    has to find docs where every term appears, but they need not be
    adjacent. The previous default phrase-quoted, returning zero hits
    on natural agent queries.
    """
    out = docs_search_tool.docs_search("ccxt fetch_ohlcv historical", k=5)
    assert "no matches" not in out.lower()
    assert "docs/" in out


def test_docs_search_explicit_phrase_still_works():
    """Wrapping in double quotes preserves exact-phrase ranking."""
    out = docs_search_tool.docs_search('"walk forward"', k=3)
    assert "walk forward" in out.lower() or "walk-forward" in out.lower()
    assert "docs/" in out


@pytest.mark.parametrize("query, words", [
    ("on_trade", "on_trade"),
    ("lrvx::venue", "lrvx venue"),
    ("C++ API (stable)", "C API stable"),
    ("tape: record", "tape record"),
    ("record AND (tape", "record tape"),
    ('"walk forward', "walk forward"),
])
def test_docs_search_punctuation_falls_back_to_plain_words(query, words):
    """Text that is not a valid FTS5 expression finds what its words find."""
    def hits(text):
        out = docs_search_tool.docs_search(text, k=5)
        return [line for line in out.splitlines() if line.startswith("## `")]

    assert hits(query)
    assert hits(query) == hits(words)


@pytest.mark.parametrize("query", [
    '"walk forward"',
    "tape AND record",
    "walkforward OR tape",
    "tape NOT bracket",
    "backtest*",
    "title: tape",
])
def test_docs_search_operators_reach_fts5_unchanged(query, monkeypatch):
    seen = []
    search = docs_search_tool._search
    monkeypatch.setattr(docs_search_tool, "_search",
                        lambda db, q, k: seen.append(q) or search(db, q, k))
    out = docs_search_tool.docs_search(query, k=3)
    assert seen == [query]
    assert "docs/" in out


@pytest.mark.parametrize("query", ["???", "(", ":: *", "NOT"])
def test_docs_search_without_words_gives_a_short_message(query):
    out = docs_search_tool.docs_search(query)
    assert "no words" in out
    assert "fts5" not in out.lower()


def test_docs_search_unknown_query_is_friendly():
    out = docs_search_tool.docs_search("xyzpdq nonexistentterm zzzqqq")
    assert "no matches" in out.lower()


def test_docs_search_excludes_internal_paths():
    """Sanity — even if a term appears in private docs, it must not leak."""
    out = docs_search_tool.docs_search("roadmap", k=10)
    # The .notes/roadmap.md is gitignored AND filtered by the
    # allowlist when building the FTS index. Query may legitimately hit
    # docs that mention 'roadmap'; what we check is no internal path.
    assert ".notes/" not in out
    assert "/CLAUDE.md" not in out
    assert "\nCLAUDE.md" not in out


def test_docs_search_invalid_input():
    assert "non-empty" in docs_search_tool.docs_search("")
    assert "positive" in docs_search_tool.docs_search("x", k=0)


def test_docs_search_clamps_k():
    """A huge k is silently clamped (no error)."""
    out = docs_search_tool.docs_search("walk forward", k=10_000)
    # Result must still be Markdown; specific row count depends on
    # corpus, just verify we got *something* and not an error.
    assert "docs_search" in out or "## " in out


# ── lrvx_overview ────────────────────────────────────────────────────


def test_lrvx_overview_returns_markdown_catalogue():
    """overview is the 'what can you do?' tool. Must be a
    standalone markdown narrative covering every tool category and
    the canonical workflows."""
    out = overview.lrvx_overview()
    assert len(out) > 500
    # Categories.
    assert "Discovery" in out
    assert "Building a backtest" in out
    assert "Live engine inspection" in out
    assert "Calibration" in out
    # Workflow callouts.
    assert "realistic backtest" in out
    assert "VenueStack" in out
    # Hard-pointed tool names that should always be listed.
    for tool_name in (
        "docs_search",
        "lookup_symbol",
        "get_example",
        "scaffold_strategy",
        "validate_strategy",
        "run_backtest",
        "explain_decision",
        "place_order",
    ):
        assert tool_name in out, f"lrvx_overview missing tool reference: {tool_name}"


def test_lrvx_overview_lists_recent_venue_stack_additions():
    """The recent-additions section keeps the toolkit's most-recent
    surface visible without forcing the agent to crawl every
    individual tool description."""
    out = overview.lrvx_overview()
    assert "VenueStack" in out
    assert "on_marks" in out
    assert "cross-margin" in out.lower()


def test_lrvx_overview_covers_paper_and_live_trading():
    """overview must cover the full toolkit — not just MCP
    tools. Paper trading (PaperBroker) and live trading (CcxtBroker)
    are first-class paths an AI agent should know about when the
    user moves beyond pure backtest."""
    out = overview.lrvx_overview()
    assert "PaperBroker" in out
    assert "CcxtBroker" in out
    assert "paper trading" in out.lower()
    assert "live trading" in out.lower()


def test_lrvx_overview_mentions_replay_viewer():
    """The replay viewer is the visualisation path — agents directing
    users to inspect a tape should reach for `lrvx tape view`."""
    out = overview.lrvx_overview()
    assert "replay viewer" in out.lower()
    assert "lrvx tape view" in out


def test_lrvx_overview_covers_cli_subcommands():
    """The `lrvx` CLI carries half the toolkit (project scaffold,
    tape ops, archive pulls, reports, bundles). Overview must list
    the canonical subcommands."""
    out = overview.lrvx_overview()
    for cmd in ("lrvx new", "lrvx tape record", "lrvx tape view",
                "lrvx report", "lrvx bundle", "lrvx archive"):
        assert cmd in out, f"CLI subcommand missing from overview: {cmd}"


def test_lrvx_overview_covers_control_plane_safety():
    """The MCP control plane has explicit safety semantics (scoped
    tokens, OOB approval, rate limits, audit). Agents directing
    users to live trading must surface these — not just the tool
    names."""
    out = overview.lrvx_overview()
    assert "scope" in out.lower()
    assert "out-of-band" in out.lower() or "OOB" in out
    assert "audit" in out.lower()


# ── lrvx_venue_guide ──────────────────────────────────────────────────


def test_lrvx_venue_guide_covers_the_module_surface():
    """The venue guide is how an agent discovers that lrvx can BE a
    market, not just trade on one. It must name the build flag, the
    include prefix, and the pieces an agent needs to assemble one."""
    out = venue.lrvx_venue_guide()
    assert len(out) > 500
    # How to get it at all.
    assert "LRVX_BUILD_VENUE" in out
    assert "lrvx-venue/" in out
    assert "lrvx::venue" in out
    # The capability that justifies the module.
    assert "Multi-agent" in out or "multi-agent" in out
    # Core pieces an agent has to reach for.
    assert "matching_engine.h" in out
    assert "ledger.h" in out
    assert "cross_margin" in out
    # Steer away from the wrong tool for a plain historical backtest.
    assert "run_backtest" in out


def test_lrvx_venue_guide_flags_the_two_margin_models():
    """The venue and backtest margin models coexist deliberately;
    an agent that mixes them for one account gets wrong numbers."""
    out = venue.lrvx_venue_guide()
    assert "LiquidationEngine" in out
    assert "CrossMarginManager" in out
