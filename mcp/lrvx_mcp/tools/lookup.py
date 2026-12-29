"""lookup_symbol + list_bindings — the names of the C++ engine and of the
Python binding.

Both tools are pure readers over ``symbols.json``, which
``scripts/sync_mcp_data.py`` builds from the C++ headers and the Python
stubs. It ships with the wheel.
"""
from __future__ import annotations

from typing import Dict, List, Optional, Tuple

from . import _data


# C++ first: it is the definition, Python wraps it.
VALID_LANGUAGES = ("cpp", "python")


# ── lookup_symbol ─────────────────────────────────────────────────────


def _by_name(symbols: dict, language: str) -> Dict[str, dict]:
    """name -> the most informative entry for it.

    Prefer a class/type over a method of the same name, so `Account` resolves
    to the type rather than to some `account()` accessor.
    """
    rank = {"class": 0, "type": 0, "function": 1, "method": 2, "property": 3}
    out: Dict[str, dict] = {}
    for s in symbols[language]:
        cur = out.get(s["name"])
        if cur is None or rank[s["kind"]] < rank[cur["kind"]]:
            out[s["name"]] = s
    return out


def _describe(entry: dict) -> dict:
    """Symbol entry -> a lookup row, with its owner and where it is declared."""
    row = {"name": entry["name"], "kind": entry["kind"],
           "notes": entry.get("header") or entry.get("type") or ""}
    if entry.get("parent"):
        row["name"] = f"{entry['parent']}.{entry['name']}"
    return row


def _resolve(name: str, symbols: dict, language: str) -> Optional[dict]:
    by_name = _by_name(symbols, language)
    # The type names of the C layer were the C++ ones with this prefix.
    entry = by_name.get(name) or by_name.get(name.removeprefix("Lrvx"))
    return _describe(entry) if entry is not None else None


def lookup_symbol(name: str, language: Optional[str] = None) -> str:
    """Resolve a symbol in C++ and in Python.

    Returns Markdown — a table with one row per language that has the
    symbol. Unknown returns "no match" and a hint to call
    ``list_bindings`` for browsing.
    """
    if not name or not isinstance(name, str):
        return "lookup_symbol: `name` is required and must be a string."
    if language is not None and language not in VALID_LANGUAGES:
        return (
            f"lookup_symbol: unknown language {language!r}. "
            f"Valid: {', '.join(VALID_LANGUAGES)}."
        )

    symbols = _data.load_symbols()
    if symbols is None:
        return ("lookup_symbol: bundled symbols.json missing. "
                "Reinstall lrvx-mcp.")

    rows: List[Tuple[str, dict]] = []
    for surface in VALID_LANGUAGES if language is None else (language,):
        match = _resolve(name, symbols, surface)
        if match is not None:
            rows.append((surface, match))

    gotchas = _collect_gotchas(name, rows)

    if not rows:
        body = (
            f"# lookup_symbol: no match for `{name}`\n\n"
            f"Tried {'C++ and Python' if language is None else language}."
            f" Use `list_bindings(language=...)` to browse the surface."
        )
        if gotchas:
            body += "\n\n## Gotchas\n\n" + _format_gotchas(gotchas)
        return body

    out = [f"# lookup_symbol: `{name}`", ""]
    out.append("| Language | Name | Kind | Header / type |")
    out.append("|---|---|---|---|")
    for surface, m in rows:
        notes = f"`{m['notes']}`" if m["notes"] else ""
        out.append(f"| {surface} | `{m['name']}` | {m['kind']} | {notes} |")

    if gotchas:
        out.append("")
        out.append("## Gotchas")
        out.append("")
        out.append(_format_gotchas(gotchas))
    return "\n".join(out)


def _format_gotchas(gotchas: List[dict]) -> str:
    lines = []
    for g in gotchas:
        lines.append(f"- **{g['summary']}**")
        lines.append(f"  - When: {g['context']}")
        lines.append(f"  - Fix: {g['fix']}")
    return "\n".join(lines)


# ── Gotcha merge ──────────────────────────────────────────────────────


def _collect_gotchas(input_name: str,
                     rows: List[Tuple[str, dict]]) -> List[dict]:
    """Return any curated gotchas whose key matches the input name or
    any of the resolved names. Hand-curated entries live in
    ``mcp/lrvx_mcp/data/gotchas.json``."""
    data = _data.load_gotchas()
    if not data:
        return []
    # The user's input plus everything it resolved to. Match is
    # case-sensitive on full key.
    candidates = {input_name} | {m["name"] for _, m in rows}
    seen_ids: set[str] = set()
    out: List[dict] = []
    for key, entries in data.items():
        if key.startswith("$"):
            continue  # schema/comment slot
        if key not in candidates and not _key_matches_loosely(key, candidates):
            continue
        for entry in entries:
            eid = entry.get("id") or ""
            if eid in seen_ids:
                continue
            seen_ids.add(eid)
            out.append(entry)
    return out


def _key_matches_loosely(key: str, candidates: set) -> bool:
    """Allow a gotcha key to match by trailing component too — so a key
    like ``Strategy.market_buy`` matches a name of just ``market_buy``.
    The match is anchored on the last path segment."""
    tail = key.rsplit(".", 1)[-1]
    if tail in candidates:
        return True
    for c in candidates:
        if c.endswith("_" + tail) or c.endswith(tail):
            return True
    return False


# ── list_bindings ─────────────────────────────────────────────────────


def list_bindings(language: str, filter: Optional[str] = None,
                  limit: int = 50) -> str:
    """Enumerate the public names of one language."""
    if language not in VALID_LANGUAGES:
        return (
            f"list_bindings: unknown language {language!r}. "
            f"Valid: {', '.join(VALID_LANGUAGES)}."
        )
    if not isinstance(limit, int) or limit <= 0:
        return "list_bindings: `limit` must be a positive integer."

    data = _data.load_symbols()
    if data is None:
        return ("list_bindings: bundled symbols.json missing. "
                "Reinstall lrvx-mcp.")

    symbols = data[language]
    if filter:
        f = filter.lower()
        symbols = [s for s in symbols if f in s["name"].lower()]

    total = len(symbols)
    truncated = False
    if total > limit:
        symbols = symbols[:limit]
        truncated = True

    if total == 0:
        return (
            f"# {language}\n\nNo symbols match"
            + (f" filter {filter!r}" if filter else "")
            + ". Call without a filter to browse the full surface."
        )

    lines = [f"# {language} ({total} symbol(s)"
             + (f" matching {filter!r}" if filter else "")
             + ")", ""]
    lines.append("| Name | Kind | Owner / header / type |")
    lines.append("|---|---|---|")
    for s in symbols:
        # A bare method name is not actionable; show what owns it, and for C++
        # the header to include.
        notes = s.get("header") or s.get("type") or ""
        if s.get("parent"):
            notes = f"on `{s['parent']}`" + (f" — {notes}" if notes else "")
        lines.append(
            f"| `{s['name']}` | {s['kind']} | {notes} |"
        )

    if truncated:
        lines.append("")
        lines.append(
            f"_Truncated to {limit} of {total}; pass a higher `limit` "
            f"or use `filter` to narrow._"
        )
    return "\n".join(lines)
