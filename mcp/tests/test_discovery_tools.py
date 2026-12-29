"""Unit tests for the discovery tools: symbols, examples, scaffolds, docs.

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
    docs_search as docs_search_tool,
    examples,
    lookup,
    overview,
    scaffold,
    venue,
)


# ── lookup_symbol ─────────────────────────────────────────────────────


def _row(out: str, language: str) -> list[str] | None:
    """The cells of the table row of one language."""
    for line in out.splitlines():
        if line.startswith(f"| {language} | "):
            return [cell.strip(" `") for cell in line.strip("|").split("|")]
    return None


def test_lookup_symbol_type_in_both_languages():
    out = lookup.lookup_symbol("SimulatedExecutor")
    assert _row(out, "cpp") == ["cpp", "SimulatedExecutor", "type",
                                "include/lrvx/backtest/simulated_executor.h"]
    assert _row(out, "python") == ["python", "SimulatedExecutor", "class", ""]
    assert out.index("| cpp |") < out.index("| python |"), "the definition leads"


def test_lookup_symbol_cpp_only_type():
    out = lookup.lookup_symbol("BacktestConfig")
    assert _row(out, "cpp")[3] == "include/lrvx/backtest/backtest_config.h"
    assert _row(out, "python") is None


def test_lookup_symbol_python_function():
    out = lookup.lookup_symbol("ema")
    assert _row(out, "python") == ["python", "ema", "function", ""]


def test_lookup_symbol_prefers_a_function_to_a_method_of_the_same_name():
    out = lookup.lookup_symbol("implied_vol")
    assert _row(out, "python")[1:3] == ["implied_vol", "function"]


def test_lookup_symbol_method_with_its_owner():
    out = lookup.lookup_symbol("run_csv")
    assert _row(out, "python")[1:3] == ["BacktestRunner.run_csv", "method"]


def test_lookup_symbol_property_with_its_type():
    out = lookup.lookup_symbol("fill_role")
    assert _row(out, "python") == ["python", "OrderEventData.fill_role", "property", "str"]


def test_lookup_symbol_old_c_spelling():
    out = lookup.lookup_symbol("LrvxBarData")
    assert _row(out, "python")[1] == "BarData"


def test_lookup_symbol_unknown():
    out = lookup.lookup_symbol("ThisSymbolDoesNotExist_xyz")
    assert "no match" in out.lower()


def test_lookup_symbol_language_filter():
    out = lookup.lookup_symbol("EMA", language="python")
    assert _row(out, "python") is not None
    assert _row(out, "cpp") is None


def test_lookup_symbol_invalid_language():
    out = lookup.lookup_symbol("EMA", language="rust")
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


def test_lookup_symbol_attaches_gotcha_without_a_match():
    out = lookup.lookup_symbol("Strategy.market_buy")
    assert "no match" in out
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
def test_lookup_symbol_finds_the_venue_classes(klass: str):
    out = lookup.lookup_symbol(klass)
    assert _row(out, "cpp")[2] == "type"
    assert _row(out, "python")[2] == "class"


# ── list_bindings ─────────────────────────────────────────────────────


def _rows(out: str) -> list[str]:
    return [line for line in out.splitlines() if line.startswith("| `")]


@pytest.mark.parametrize("language, minimum", [("cpp", 2500), ("python", 900)])
def test_list_bindings_is_not_a_stub(language, minimum):
    out = lookup.list_bindings(language=language, limit=1)
    assert len(_rows(out)) == 1
    assert int(out.split("(")[1].split(" ")[0]) >= minimum


def test_list_bindings_filter():
    rows = _rows(lookup.list_bindings(language="python", filter="Ema"))
    assert "| `ema` | function |  |" in rows
    assert "| `EMA` | class |  |" in rows, "the filter ignores case"
    assert all("ema" in row.lower() for row in rows)


def test_list_bindings_shows_the_header_and_the_owner():
    rows = _rows(lookup.list_bindings(language="cpp", filter="SimulatedExecutor"))
    assert ("| `SimulatedExecutor` | type | include/lrvx/backtest/simulated_executor.h |"
            in rows)
    assert "| `setSimulatedExecutor` | method | on `BacktestRunner` |" in rows


def test_list_bindings_filter_without_a_match():
    assert "No symbols match" in lookup.list_bindings(language="cpp", filter="no_such_name")


def test_list_bindings_limit_truncates():
    out = lookup.list_bindings(language="cpp", limit=10)
    assert len(_rows(out)) == 10
    assert "Truncated to 10 of" in out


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
    headers = [line for line in out.splitlines() if line.startswith("## `docs/examples/")]
    assert headers
    assert all(line.endswith(".py` — python") for line in headers)
    assert "```python" in out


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
def test_scaffold_parses_and_validates(kind):
    """Template-rot gate — every kind renders code that (a) compiles,
    (b) passes the existing validate_strategy."""
    import ast

    from lrvx_mcp.tools import strategy

    rendered = scaffold.scaffold_strategy(kind=kind, name="MyStrat")
    # Strip the markdown wrapper to recover raw source.
    code = _extract_code_block(rendered, "python")
    assert "MyStrat" in code
    ast.parse(code)
    out = strategy.validate_strategy(code)
    # validate_strategy returns Markdown; OK status is the success signal.
    assert "OK" in out
    assert "FAIL" not in out and "missing" not in out.lower()


def test_scaffold_invalid_kind():
    out = scaffold.scaffold_strategy(kind="quantum-driven")
    assert "unsupported kind" in out


def test_scaffold_invalid_name():
    out = scaffold.scaffold_strategy(name="123 not an ident")
    assert "valid identifier" in out


def test_scaffold_includes_next_steps():
    """Tool result includes a Next steps section with docs_search queries
    so the agent has explicit pointers at recording / backtest / layout."""
    rendered = scaffold.scaffold_strategy(kind="bar-driven", name="MyStrat")
    assert "## Next steps" in rendered
    assert 'docs_search("project layout")' in rendered
    assert 'docs_search("record tape")' in rendered
    assert 'docs_search("backtest")' in rendered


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
