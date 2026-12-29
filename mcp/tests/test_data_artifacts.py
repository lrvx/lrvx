"""Schema + content validation for the bundled MCP data artifacts.

These tests run against the committed copies under
``mcp/lrvx_mcp/data/`` — they catch:

* Schema regressions in the symbols and the examples index (key set +
  value shapes).
* Docs FTS5 index integrity: opens read-only, returns hits for known
  doc terms, and excludes denied paths (``.notes/``, ``CLAUDE.md``).

The ``--check`` byte-equality gate in ``scripts/sync_mcp_data.py``
is the source of truth for "is the bundle in sync"; these tests
focus on "is the bundle *useful*" — schema + content shape that
the MCP tools read.
"""
from __future__ import annotations

import importlib.util
import json
import sqlite3
import sys
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parents[2]
DATA = REPO_ROOT / "mcp" / "lrvx_mcp" / "data"

# Make ``lrvx_mcp`` importable when running pytest from the repo root.
sys.path.insert(0, str(REPO_ROOT / "mcp"))


# ── symbols.json ──────────────────────────────────────────────────────


@pytest.fixture(scope="module")
def symbols() -> dict:
    path = DATA / "symbols.json"
    assert path.exists(), (
        f"missing {path}; run `python3 scripts/sync_mcp_data.py`")
    return json.loads(path.read_text())


def test_symbols_schema(symbols: dict) -> None:
    assert symbols["version"] == 1
    assert set(symbols) == {"version", "cpp", "python"}
    keys = {
        "type": {"name", "kind", "header"},
        "class": {"name", "kind"},
        "function": {"name", "kind"},
        "method": {"name", "kind", "parent"},
        "property": {"name", "kind", "parent", "type"},
    }
    for row in symbols["cpp"] + symbols["python"]:
        assert set(row) == keys[row["kind"]], row
    assert {row["kind"] for row in symbols["cpp"]} == {"type", "method"}
    assert {row["kind"] for row in symbols["python"]} == {
        "class", "function", "method", "property"}


def test_symbols_leave_out_the_internal_layer(symbols: dict) -> None:
    assert not [row for row in symbols["cpp"]
                if row.get("header", "").startswith("include/lrvx/capi/")]


@pytest.fixture(scope="module")
def sync():
    path = REPO_ROOT / "scripts" / "sync_mcp_data.py"
    spec = importlib.util.spec_from_file_location("sync_mcp_data", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def test_scan_cpp_gives_methods_to_the_enclosing_type(sync) -> None:
    text = """class Outer final : public Base
{
 public:
  void first();
  struct Helper
  {
    int hidden();
  };
  [[nodiscard]] bool second() const;
};

inline int free()
{
  return stray();
}
"""
    assert sync._scan_cpp({"include/lrvx/outer.h": text}) == [
        {"name": "Outer", "kind": "type", "header": "include/lrvx/outer.h"},
        {"name": "first", "kind": "method", "parent": "Outer"},
        {"name": "second", "kind": "method", "parent": "Outer"},
    ]


def test_scan_pyi_kinds(sync) -> None:
    text = """
class Box:
    ONE: int
    def __init__(self) -> None: ...
    def open(self) -> None: ...
    @property
    def size(self) -> float: ...
    @size.setter
    def size(self, arg0: float) -> None: ...
def make() -> Box: ...
"""
    assert sync._scan_pyi(text) == [
        {"name": "Box", "kind": "class"},
        {"name": "make", "kind": "function"},
        {"name": "ONE", "kind": "property", "type": "int", "parent": "Box"},
        {"name": "open", "kind": "method", "parent": "Box"},
        {"name": "size", "kind": "property", "type": "float", "parent": "Box"},
    ]


# ── examples_index.json ───────────────────────────────────────────────


@pytest.fixture(scope="module")
def examples_index() -> dict:
    path = DATA / "examples_index.json"
    assert path.exists()
    return json.loads(path.read_text())


def test_examples_index_schema(examples_index: dict) -> None:
    assert examples_index["version"] == 1
    assert isinstance(examples_index["examples"], list)
    assert len(examples_index["examples"]) > 0


def test_examples_index_entries(examples_index: dict) -> None:
    valid_topics = {
        "strategy", "connector", "indicator",
        "event-handler", "risk", "backtest",
    }
    valid_languages = {"python", "cpp"}
    for ex in examples_index["examples"]:
        assert {"path", "language", "topic", "size_bytes", "sha256"} <= ex.keys()
        assert ex["language"] in valid_languages, ex
        assert ex["topic"] in valid_topics, ex
        assert ex["path"].startswith("docs/examples/"), ex["path"]
        assert (REPO_ROOT / ex["path"]).exists(), (
            f"index points at missing file: {ex['path']}")


# ── gotchas.json ──────────────────────────────────────────────────────


@pytest.fixture(scope="module")
def gotchas() -> dict:
    path = DATA / "gotchas.json"
    assert path.exists(), (
        f"missing {path}; gotchas are hand-curated, see "
        f"mcp/lrvx_mcp/data/gotchas.json")
    return json.loads(path.read_text())


def test_gotchas_schema(gotchas: dict) -> None:
    """Every non-schema entry is a list of dicts with the required
    fields; ids are unique within a key."""
    required = {"id", "summary", "context", "fix"}
    for key, entries in gotchas.items():
        if key.startswith("$"):
            continue
        assert isinstance(entries, list), key
        assert entries, f"{key}: empty entry list"
        seen_ids = set()
        for entry in entries:
            assert required <= entry.keys(), (key, entry)
            assert entry["id"] not in seen_ids, f"{key}: duplicate id {entry['id']!r}"
            seen_ids.add(entry["id"])


def test_gotchas_keys_are_symbols(sync) -> None:
    symbols_json = (DATA / "symbols.json").read_text()
    assert sync._validate_gotchas(DATA / "gotchas.json", symbols_json) == []


@pytest.mark.parametrize("key", ["Strategy.no_such_method", "symbols", "NoSuchType"])
def test_gotcha_key_that_is_no_symbol(sync, tmp_path, key) -> None:
    path = tmp_path / "gotchas.json"
    entry = {"id": "x", "summary": "x", "context": "x", "fix": "x"}
    path.write_text(json.dumps({key: [entry]}))
    (error,) = sync._validate_gotchas(path, (DATA / "symbols.json").read_text())
    assert repr(key) in error


# ── docs.fts.sqlite ───────────────────────────────────────────────────


@pytest.fixture(scope="module")
def docs_db():
    path = DATA / "docs.fts.sqlite"
    # Generated at package time, not committed; a fresh checkout does
    # not have it until the sync script runs.
    assert path.exists(), (
        "docs.fts.sqlite missing -- run scripts/sync_mcp_data.py first")
    # Open read-only + immutable so the test path mirrors how MCP
    # opens it at request time.
    uri = f"file:{path}?mode=ro&immutable=1"
    conn = sqlite3.connect(uri, uri=True)
    yield conn
    conn.close()


def test_docs_db_has_rows(docs_db) -> None:
    n = docs_db.execute("SELECT COUNT(*) FROM docs").fetchone()[0]
    assert n > 50, f"expected a non-trivial docs index, got {n} rows"


def test_docs_db_known_query_hits(docs_db) -> None:
    # `walk-forward` is split on the dash by the tokenizer, so quote
    # the bigram. This mirrors how MCP's docs_search will phrase queries.
    rows = docs_db.execute(
        'SELECT path FROM docs WHERE docs MATCH ? LIMIT 5',
        ('"walk forward"',),
    ).fetchall()
    assert len(rows) > 0, "expected hits for 'walk forward'"


def test_docs_db_excludes_internal_paths(docs_db) -> None:
    # Allowlist enforcement — denied roots and CLAUDE.md must never
    # appear in the index.
    n_internal = docs_db.execute(
        "SELECT COUNT(*) FROM docs "
        "WHERE path LIKE '%/.notes/%' "
        "   OR path LIKE '.notes/%' "
        "   OR path LIKE '%/CLAUDE.md' "
        "   OR path LIKE 'CLAUDE.md'"
    ).fetchone()[0]
    assert n_internal == 0, "internal/private docs leaked into FTS index"


def test_docs_db_only_allowed_roots(docs_db) -> None:
    paths = [r[0] for r in docs_db.execute("SELECT path FROM docs").fetchall()]
    allowed_roots = {
        "docs/bindings", "docs/how-to", "docs/tutorials",
        "docs/reference", "docs/explanation", "docs/errors",
        "docs/venue",
    }
    for p in paths:
        prefix = "/".join(p.split("/")[:2])
        assert prefix in allowed_roots, f"unexpected root: {p}"


def test_docs_db_includes_venue_pages(docs_db) -> None:
    """Regression test: `docs/venue/` was missing from `ALLOWED_DOC_ROOTS`, so
    `docs_search` could not surface a single page of the venue module --
    the matching engine, the ledger, the multi-agent demo, none of it
    existed as far as an agent using MCP could tell. Measured cost of
    including it: +192,512 bytes to docs.fts.sqlite (+7.76%), landing
    the whole `data/` bundle at ~4.3 MB against a 10 MB soft cap.
    """
    rows = docs_db.execute(
        "SELECT COUNT(*) FROM docs WHERE path LIKE 'docs/venue/%'"
    ).fetchone()[0]
    assert rows >= 5, f"expected several venue pages indexed, got {rows}"
