#!/usr/bin/env python3
"""scripts/sync_mcp_data.py

Bundle canonical artifacts into the lrvx-mcp package data directory so
the installable package works offline. Four artifacts:

* ``errors/E_*.md``         copy of ``docs/errors/E_*.md``
* ``symbols.json``          the C++ types and methods of ``include/lrvx``
                            and the classes, functions, methods and
                            properties of the Python stubs
                            (``python/lrvx/_lrvx/__init__.pyi``).
* ``examples_index.json``   index of the runnable files of
                            ``docs/examples/`` (path, language, topic,
                            sha256), and a copy of each of them.
* ``docs.fts.sqlite``       SQLite FTS5 full-text index over an
                            allowlisted set of doc roots (NEVER
                            ``.notes/``, NEVER ``CLAUDE.md``).
                            Generated, never committed: it is a pure
                            function of ``docs/`` whose bytes vary with
                            the libsqlite that wrote them, so a
                            committed copy conflicted on every pair of
                            branches touching docs. The wheel job builds
                            it at package time.

CI gate: ``--check`` rebuilds every committed artifact in memory and
exits 1 on any byte-level drift from the committed copies; for the FTS
index it is a build step instead — it proves the index still builds
from docs/. Total bundle size is clamped to 10 MB so the wheel stays
light. Needs only the standard library.
"""
from __future__ import annotations

import argparse
import ast
import hashlib
import json
import re
import sqlite3
import sys
import tempfile
from pathlib import Path
from typing import Any, Dict, List, Tuple

REPO_ROOT = Path(__file__).resolve().parent.parent

# ── Paths ─────────────────────────────────────────────────────────────

SRC_ERRORS_DIR = REPO_ROOT / "docs" / "errors"
SRC_PYI = REPO_ROOT / "python" / "lrvx" / "_lrvx" / "__init__.pyi"
SRC_CPP_HEADERS = REPO_ROOT / "include" / "lrvx"
SRC_EXAMPLES = REPO_ROOT / "docs" / "examples"
SRC_DOCS = REPO_ROOT / "docs"

DST_DATA = REPO_ROOT / "mcp" / "lrvx_mcp" / "data"
DST_SYMBOLS = DST_DATA / "symbols.json"
DST_EXAMPLES = DST_DATA / "examples_index.json"
DST_FTS = DST_DATA / "docs.fts.sqlite"
DST_GOTCHAS = DST_DATA / "gotchas.json"

SCHEMA_VERSION = 1

# Total bundle budget. The symbols and the examples index are small; the
# FTS index dominates. 10 MB is a soft cap choice — re-evaluate if the
# docs corpus grows.
BUNDLE_BUDGET_BYTES = 10 * 1024 * 1024


# ── Docs FTS allowlist ────────────────────────────────────────────────

# Hard allowlist of doc roots indexed by ``docs_search``. Listing is
# additive — every directory the FTS may index appears here. Anything
# outside is silently skipped. Never index ``.notes/`` (private
# tracker / strategy / roadmap), never index CLAUDE.md (author-only
# instructions).
ALLOWED_DOC_ROOTS = (
    "bindings",
    "how-to",
    "tutorials",
    "reference",
    "explanation",
    "errors",
    "venue",
)
DENIED_NAMES = {"CLAUDE.md", "claude.md"}


def _is_allowed_doc(rel_to_docs: Path) -> bool:
    if not rel_to_docs.parts:
        return False
    if rel_to_docs.parts[0] not in ALLOWED_DOC_ROOTS:
        return False
    if rel_to_docs.name in DENIED_NAMES:
        return False
    if rel_to_docs.suffix.lower() != ".md":
        return False
    return True


# ── Builders ──────────────────────────────────────────────────────────


def _dumps(payload: Dict[str, Any]) -> str:
    """JSON with sorted keys, so ``--check`` can compare plain bytes."""
    return json.dumps(payload, indent=2, sort_keys=True) + "\n"


_CPP_TYPE = re.compile(r"^\s*(?:class|struct)\s+([A-Z][A-Za-z_0-9]*)\s*(?:final\s*)?(?::|\{|$)")
_CPP_METHOD = re.compile(
    r"^\s{2}(?:\[\[[^\]]*\]\]\s*)?(?:virtual\s+|static\s+|explicit\s+|constexpr\s+|inline\s+)*"
    r"[A-Za-z_][\w:<>,&*\s]*?\b([a-z][A-Za-z_0-9]*)\s*\(")


def _scan_cpp(headers: Dict[str, str]) -> List[Dict[str, str]]:
    """The types of the C++ headers and their methods.

    A class/struct declared at column 0 is a top-level type and owns the
    methods that follow (`_CPP_METHOD` recognizes only members indented
    exactly two spaces). One declared with any leading indentation is a
    private nested helper living inside the type whose body is already
    open: it must not become the new owner, or every method the enclosing
    type declares after it would be attributed to the helper. It is not
    part of the surface either, so it is not recorded.
    """
    types = set()
    methods = set()
    for path, text in headers.items():
        current = None
        for line in text.splitlines():
            if line.startswith("};"):
                current = None
            m = _CPP_TYPE.match(line)
            if m:
                if not line[:1].isspace():
                    current = m.group(1)
                    types.add((current, path))
                continue
            if current:
                m = _CPP_METHOD.match(line)
                if m:
                    methods.add((current, m.group(1)))
    return ([{"name": n, "kind": "type", "header": h} for n, h in sorted(types)]
            + [{"name": m, "kind": "method", "parent": c} for c, m in sorted(methods)])


def _scan_pyi(text: str) -> List[Dict[str, str]]:
    """The classes and functions of the Python stubs, with the methods and
    the properties of each class."""
    classes = []
    functions = set()
    members: Dict[Tuple[str, str], Dict[str, str]] = {}
    for item in ast.parse(text).body:
        if isinstance(item, ast.FunctionDef):
            functions.add(item.name)
        if not isinstance(item, ast.ClassDef):
            continue
        classes.append(item.name)
        for member in item.body:
            row = None
            if isinstance(member, ast.FunctionDef):
                decorators = {ast.unparse(d) for d in member.decorator_list}
                if "property" in decorators:
                    row = {"name": member.name, "kind": "property"}
                    if member.returns is not None:
                        row["type"] = ast.unparse(member.returns)
                elif not any(d.endswith(".setter") for d in decorators):
                    row = {"name": member.name, "kind": "method"}
            elif isinstance(member, ast.AnnAssign) and isinstance(member.target, ast.Name):
                row = {"name": member.target.id, "kind": "property",
                       "type": ast.unparse(member.annotation)}
            if row is not None and not row["name"].startswith("__"):
                members.setdefault((item.name, row["name"]), {**row, "parent": item.name})
    return ([{"name": c, "kind": "class"} for c in sorted(set(classes))]
            + [{"name": f, "kind": "function"} for f in sorted(functions)]
            + [row for _, row in sorted(members.items())])


def _build_symbols_json() -> str:
    # include/lrvx/capi is the layer the Python module is built on, not a
    # surface to program against.
    headers = {
        str(f.relative_to(REPO_ROOT)): f.read_text(encoding="utf-8", errors="ignore")
        for f in sorted(SRC_CPP_HEADERS.rglob("*.h"))
        if f.relative_to(SRC_CPP_HEADERS).parts[0] != "capi"
    }
    return _dumps({
        "version": SCHEMA_VERSION,
        "cpp": _scan_cpp(headers),
        "python": _scan_pyi(SRC_PYI.read_text(encoding="utf-8")),
    })


_LANG_BY_EXT = {".py": "python", ".cpp": "cpp"}


def _topic_for(name: str) -> str:
    """Heuristic topic inference from filename. The taxonomy mirrors the
    ``get_example`` tool's accepted topics. Order matters —
    ``backtest`` wins over ``connector`` for files like
    ``*_backtest_vs_live.*`` where both keywords appear.
    """
    n = name.lower()
    if "indicator" in n:
        return "indicator"
    if "risk" in n:
        return "risk"
    if "event" in n:
        return "event-handler"
    if "backtest" in n:
        return "backtest"
    if "ccxt" in n:
        return "connector"
    return "strategy"


def _example_sources() -> List[Path]:
    return [p for p in sorted(SRC_EXAMPLES.glob("*")) if p.suffix in _LANG_BY_EXT]


def _build_examples_json() -> str:
    out = []
    for path in _example_sources():
        data = path.read_bytes()
        out.append({
            "path": str(path.relative_to(REPO_ROOT)),
            "language": _LANG_BY_EXT[path.suffix],
            "topic": _topic_for(path.name),
            "size_bytes": len(data),
            "sha256": hashlib.sha256(data).hexdigest(),
        })
    return _dumps({"version": SCHEMA_VERSION, "examples": out})


def _build_docs_fts(out_path: Path) -> None:
    """Write a SQLite FTS5 index of allowlisted docs to ``out_path``.

    The output file is overwritten. The schema is deliberately small so
    the bundle stays light:

        CREATE VIRTUAL TABLE docs USING fts5(path, title, body,
                                              tokenize='porter');

    ``path`` is the repo-relative path. ``title`` is the first ``# ``
    heading or the filename if absent. ``body`` is the full file
    contents.
    """
    if out_path.exists():
        out_path.unlink()
    out_path.parent.mkdir(parents=True, exist_ok=True)
    conn = sqlite3.connect(out_path)
    try:
        conn.execute(
            "CREATE VIRTUAL TABLE docs USING fts5("
            "path UNINDEXED, title, body, tokenize='porter unicode61')"
        )
        # Files are inserted in deterministic order so the resulting
        # sqlite file is byte-stable across runs.
        rows: List[Tuple[str, str, str]] = []
        for md in sorted(SRC_DOCS.rglob("*.md")):
            rel = md.relative_to(SRC_DOCS)
            if not _is_allowed_doc(rel):
                continue
            text = md.read_text(errors="replace")
            title = ""
            for line in text.splitlines():
                stripped = line.strip()
                if stripped.startswith("# "):
                    title = stripped[2:].strip()
                    break
            if not title:
                title = md.stem
            rows.append((str("docs" / rel), title, text))
        # Single transaction for determinism + speed.
        conn.execute("BEGIN")
        conn.executemany(
            "INSERT INTO docs(path, title, body) VALUES (?, ?, ?)", rows
        )
        conn.execute("COMMIT")
        # FTS5 maintains internal aux tables; an `optimize` pass merges
        # them into a single segment so the on-disk layout is canonical
        # and equality-checkable.
        conn.execute("INSERT INTO docs(docs) VALUES('optimize')")
        conn.commit()
    finally:
        conn.close()


# ── Sync helpers ──────────────────────────────────────────────────────


def _sync_text(dst: Path, text: str, drifts: List[str], *, check_only: bool) -> None:
    new = text.encode("utf-8")
    if dst.exists() and dst.read_bytes() == new:
        return
    if check_only:
        drifts.append(str(dst.relative_to(REPO_ROOT)))
        return
    dst.parent.mkdir(parents=True, exist_ok=True)
    dst.write_bytes(new)


def _sync_example_sources(drifts: List[str], *, check_only: bool) -> None:
    """Copy the runnable example SOURCES (not just the index) into
    data/docs/examples/ so `get_example` can serve them from an installed
    wheel -- previously only the index shipped and every source read
    'unavailable' off-checkout."""
    dst_dir = DST_DATA / "docs" / "examples"
    srcs = _example_sources()
    for src in srcs:
        dst = dst_dir / src.name
        new = src.read_bytes()
        if dst.exists() and dst.read_bytes() == new:
            continue
        if check_only:
            drifts.append(str(dst.relative_to(REPO_ROOT)))
            continue
        dst.parent.mkdir(parents=True, exist_ok=True)
        dst.write_bytes(new)
    # Drop stale bundled copies whose source was removed.
    if dst_dir.exists():
        keep = {s.name for s in srcs}
        for old in dst_dir.glob("*"):
            if old.name not in keep:
                if check_only:
                    drifts.append(str(old.relative_to(REPO_ROOT)) + " (stale)")
                else:
                    old.unlink()


def _generate_docs_fts(dst: Path, *, check_only: bool) -> int:
    """Build the docs FTS index; return its size in bytes.

    The one artifact here that is generated rather than committed: on
    ``--check`` it is built to a temp path — the same build the wheel
    job runs at package time, so a doc that breaks indexing fails the
    gate — and nothing is compared, because there is no committed copy
    to compare against.
    """
    if check_only:
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td) / dst.name
            _build_docs_fts(tmp)
            return tmp.stat().st_size
    _build_docs_fts(dst)
    return dst.stat().st_size


def _validate_gotchas(gotchas_path: Path, symbols_json: str) -> List[str]:
    """Return a list of error strings for any gotcha key that is not a
    symbol, or an ``Owner.member``, of ``symbols.json``."""
    if not gotchas_path.exists():
        return []
    try:
        data = json.loads(gotchas_path.read_text())
    except Exception as exc:
        return [f"{gotchas_path.relative_to(REPO_ROOT)}: invalid JSON: {exc}"]

    symbols = json.loads(symbols_json)
    rows = symbols["cpp"] + symbols["python"]
    universe = {row["name"] for row in rows if "parent" not in row}
    universe |= {f"{row['parent']}.{row['name']}" for row in rows if "parent" in row}

    errors: List[str] = []

    for key, entries in data.items():
        if key.startswith("$"):
            continue  # schema/comment slot
        if not isinstance(entries, list):
            errors.append(f"gotchas.json: {key!r} value must be a list")
            continue
        if key not in universe:
            errors.append(
                f"gotchas.json: {key!r} is no C++ or Python symbol. "
                f"Did the symbol get renamed?"
            )
        for i, entry in enumerate(entries):
            for required in ("id", "summary", "context", "fix"):
                if required not in entry:
                    errors.append(
                        f"gotchas.json: {key!r}[{i}] missing field "
                        f"{required!r}"
                    )
    return errors


def _copy_if_different(src: Path, dst: Path, *, check_only: bool) -> bool:
    if not src.exists():
        return True
    src_bytes = src.read_bytes()
    if dst.exists() and dst.read_bytes() == src_bytes:
        return True
    if check_only:
        return False
    dst.parent.mkdir(parents=True, exist_ok=True)
    dst.write_bytes(src_bytes)
    return True


def main(argv=None) -> int:
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--check", action="store_true",
                   help="don't write; exit 1 on drift")
    args = p.parse_args(argv)

    drifts: list[str] = []

    # 1. Error catalog. Sync set of E_*.md files exactly; report extras
    # under mcp/lrvx_mcp/data/errors/ that aren't in the canonical list.
    dst_errors_dir = DST_DATA / "errors"
    src_pages = sorted(SRC_ERRORS_DIR.glob("E_*.md"))
    src_names = {p.name for p in src_pages}
    if dst_errors_dir.is_dir():
        for existing in dst_errors_dir.glob("*.md"):
            if existing.name not in src_names:
                if args.check:
                    drifts.append(
                        str(existing.relative_to(REPO_ROOT)) + " (stale)"
                    )
                else:
                    existing.unlink()
    for src in src_pages:
        dst = dst_errors_dir / src.name
        if not _copy_if_different(src, dst, check_only=args.check):
            drifts.append(str(dst.relative_to(REPO_ROOT)))

    # 2. Symbols and examples index — JSON.
    symbols_json = _build_symbols_json()
    _sync_text(DST_SYMBOLS, symbols_json, drifts, check_only=args.check)
    _sync_text(DST_EXAMPLES, _build_examples_json(), drifts, check_only=args.check)
    _sync_example_sources(drifts, check_only=args.check)

    # 3. Docs FTS5 index — generated, not committed; --check only
    # proves it builds.
    fts_bytes = _generate_docs_fts(DST_FTS, check_only=args.check)

    # 4. gotchas.json — hand-curated, not regenerated. Validate that
    # every key still resolves to a real symbol; otherwise a rename
    # silently orphans the entry.
    drifts.extend(_validate_gotchas(DST_GOTCHAS, symbols_json))

    # 5. Bundle budget. Reported (not enforced) on --check; enforced on
    # write so an over-budget commit fails locally before it lands.
    # The FTS index may only exist in a temp dir under --check, so its
    # size is carried over from the build instead of read off disk.
    if DST_DATA.exists():
        total = fts_bytes + sum(
            p.stat().st_size for p in DST_DATA.rglob("*")
            if p.is_file() and p != DST_FTS)
        if total > BUNDLE_BUDGET_BYTES:
            print(
                f"::error::lrvx-mcp bundled data is "
                f"{total / 1024 / 1024:.2f} MB, over the "
                f"{BUNDLE_BUDGET_BYTES / 1024 / 1024:.0f} MB budget. "
                f"Trim docs FTS scope or move it to an extra.",
                file=sys.stderr,
            )
            if not args.check:
                return 2

    if drifts:
        print("::error::lrvx-mcp bundled data is out of sync:", file=sys.stderr)
        for d in drifts:
            print(f"  {d}", file=sys.stderr)
        print("Run: python3 scripts/sync_mcp_data.py", file=sys.stderr)
        return 1

    if args.check:
        print("OK: lrvx-mcp bundled data in sync.")
    else:
        n_pages = len(src_pages)
        n_gotchas = sum(
            len(v) for k, v in
            (json.loads(DST_GOTCHAS.read_text()) if DST_GOTCHAS.exists() else {}).items()
            if not k.startswith("$") and isinstance(v, list)
        )
        print(
            f"synced: {n_pages} error page(s) + symbols.json + "
            f"examples_index.json + docs.fts.sqlite + "
            f"{n_gotchas} gotcha(s) → "
            f"{DST_DATA.relative_to(REPO_ROOT)}"
        )
    return 0


if __name__ == "__main__":
    sys.exit(main())
