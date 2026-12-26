"""lookup_symbol + list_bindings — cross-language polyglot lookups.

Both tools are pure readers over the bundled artifacts produced by
``scripts/sync_mcp_data.py`` (``ir.snapshot.json`` +
``binding_manifest.json``). No live IDL parsing, no libclang —
everything ships as JSON with the wheel.
"""
from __future__ import annotations

import re
from typing import Any, Dict, Iterable, List, Optional, Tuple

from . import _data


VALID_LANGUAGES = ("cpp", "capi", "python", "node", "codon", "quickjs")
_PYBIND_KEY = "pybind11"
_NAPI_KEY = "napi"


# ── Name canonicalization ─────────────────────────────────────────────


def _ir_name_to_capi_keys(name: str) -> List[str]:
    """Cross-language name → list of probable C-API symbols.

    Accepts any binding-local form (``Ema``, ``ema``, ``BarData``,
    ``LrvxBarData``, ``lrvx_bar_data``) and returns plausible C-API
    matches. Order is preferred: most specific first.
    """
    out: List[str] = []
    n = name.strip()
    out.append(n)
    if not n.startswith("Lrvx") and re.fullmatch(r"[A-Z][A-Za-z0-9]+", n):
        out.append("Lrvx" + n)  # BarData → LrvxBarData
    if not n.startswith("lrvx_") and re.fullmatch(r"[a-z][a-z_0-9]+", n):
        out.append(f"lrvx_indicator_{n}")  # ema → lrvx_indicator_ema
    return out


def _ir_function_index(ir: dict) -> Dict[str, dict]:
    return {fn["name"]: fn for fn in ir.get("functions", [])}


def _ir_struct_index(ir: dict) -> Dict[str, dict]:
    return {st["name"]: st for st in ir.get("structs", [])}


def _ir_enum_index(ir: dict) -> Dict[str, dict]:
    return {en["name"]: en for en in ir.get("enums", [])}


def _ir_handle_index(ir: dict) -> Dict[str, dict]:
    return {h["name"]: h for h in ir.get("typedefs", [])}


def _ir_macro_index(ir: dict) -> Dict[str, dict]:
    return {m["name"]: m for m in ir.get("macros", [])}


def _format_function_signature(fn: dict) -> str:
    params = ", ".join(f"{p['type']} {p['name']}".strip()
                       for p in fn.get("params", []))
    return f"{fn['return_type']} {fn['name']}({params})"


def _format_struct_signature(st: dict) -> str:
    fields = "; ".join(f"{f['type']} {f['name']}" for f in st["fields"])
    return f"struct {st['name']} {{ {fields} }}"


def _format_enum_signature(en: dict) -> str:
    values = ", ".join(v["name"] for v in en["values"])
    return f"enum {en['name']} {{ {values} }}"


def _format_macro_signature(m: dict) -> str:
    return f"#define {m['name']} {m['value']}"


# ── Per-binding name maps ─────────────────────────────────────────────


def _flatten_binding_symbols(manifest: dict, key: str) -> List[dict]:
    return list(manifest.get("bindings", {}).get(key, {}).get("symbols", []))


def _python_local_name_for(group: str, manifest: dict) -> Tuple[List[str], List[str]]:
    grp = manifest.get("groups", {}).get(group) or {}
    py = grp.get(_PYBIND_KEY) or {}
    return list(py.get("classes") or []), list(py.get("functions") or [])


def _node_local_name_for(group: str, manifest: dict) -> Tuple[List[str], List[str]]:
    grp = manifest.get("groups", {}).get(group) or {}
    nd = grp.get(_NAPI_KEY) or {}
    return list(nd.get("classes") or []), list(nd.get("functions") or [])


def _class_to_group_index(manifest: dict, binding_key: str) -> Dict[str, str]:
    """Build a `class_name → group_name` index from the manifest's
    per-group binding metadata. Used to find a polyglot class
    (Account, VenueStack, LiquidationEngine, ...) when the IR has
    no matching C-ABI symbol with that spelling."""
    out: Dict[str, str] = {}
    for group_name, grp in (manifest.get("groups") or {}).items():
        binding = (grp or {}).get(binding_key) or {}
        for cls in binding.get("classes") or []:
            out[cls] = group_name
        for fn in binding.get("functions") or []:
            out.setdefault(fn, group_name)
    return out


# ── lookup_symbol ─────────────────────────────────────────────────────


def _resolve_capi(ir: dict, name: str) -> Optional[dict]:
    """Match `name` against the IR. Tries function/struct/enum/handle/macro
    in that order. Falls back to common naming conventions (``BarData`` →
    ``LrvxBarData``, ``ema`` → ``lrvx_indicator_ema``)."""
    candidates = _ir_name_to_capi_keys(name)
    fns = _ir_function_index(ir)
    structs = _ir_struct_index(ir)
    enums = _ir_enum_index(ir)
    handles = _ir_handle_index(ir)
    macros = _ir_macro_index(ir)

    for c in candidates:
        if c in fns:
            return {"kind": "function", "name": c,
                    "signature": _format_function_signature(fns[c]),
                    "group": fns[c].get("group", "_ungrouped")}
        if c in structs:
            return {"kind": "struct", "name": c,
                    "signature": _format_struct_signature(structs[c])}
        if c in enums:
            return {"kind": "enum", "name": c,
                    "signature": _format_enum_signature(enums[c])}
        if c in handles:
            target = handles[c].get("target") or handles[c].get("alias_of")
            return {"kind": "handle", "name": c,
                    "signature": f"typedef {target} {c}"}
        if c in macros:
            return {"kind": "macro", "name": c,
                    "signature": _format_macro_signature(macros[c]),
                    "group": macros[c].get("group", "_ungrouped")}
    return None


def _function_wrapper(ir_match: Optional[dict],
                      symbols: Dict[str, dict]) -> Optional[dict]:
    """The binding function that wraps the C function ``lrvx_indicator_<name>``
    or ``lrvx_<name>``: the camel case form where the binding has it, else
    ``<name>``."""
    if ir_match is None or ir_match["kind"] != "function":
        return None
    for prefix in ("lrvx_indicator_", "lrvx_"):
        if not ir_match["name"].startswith(prefix):
            continue
        snake = ir_match["name"][len(prefix):]
        head, *rest = snake.split("_")
        camel = head + "".join(part.capitalize() for part in rest)
        for local in (camel, snake):
            entry = symbols.get(local)
            if entry is not None and entry.get("kind") == "function":
                return entry
    return None


def _group_candidates(language: str, manifest: dict,
                      ir_match: Optional[dict]) -> List[str]:
    """Every name the binding has in the group of a C symbol."""
    if ir_match is None or not ir_match.get("group"):
        return []
    names_for = {"python": _python_local_name_for,
                 "node": _node_local_name_for}[language]
    classes, fns = names_for(ir_match["group"], manifest)
    return classes + fns


def _resolve_python(name: str, manifest: dict, ir_match: Optional[dict]) -> Optional[dict]:
    sym = _by_name(manifest, "pybind11")
    if name in sym:
        # The manifest carries the real kind; guessing it from capitalisation
        # reported every method as a "function" and dropped its owner.
        return _describe(sym[name])
    wrapper = _function_wrapper(ir_match, sym)
    if wrapper is not None:
        return _describe(wrapper)
    # Fallback: scan the inverted class→group index. Catches polyglot
    # classes like Account / VenueStack / LiquidationEngine that
    # have no C-ABI symbol by that spelling.
    py_idx = _class_to_group_index(manifest, _PYBIND_KEY)
    if name in py_idx:
        return {"name": name, "kind": "class",
                "from_group": py_idx[name]}
    return None


def _resolve_node(name: str, manifest: dict, ir_match: Optional[dict]) -> Optional[dict]:
    sym = _by_name(manifest, "napi")
    if name in sym:
        # The manifest carries the real kind; guessing it from capitalisation
        # reported every method as a "function" and dropped its owner.
        return _describe(sym[name])
    wrapper = _function_wrapper(ir_match, sym)
    if wrapper is not None:
        return _describe(wrapper)
    napi_idx = _class_to_group_index(manifest, _NAPI_KEY)
    if name in napi_idx:
        return {"name": name, "kind": "class",
                "from_group": napi_idx[name]}
    return None


def _by_name(manifest: dict, key: str) -> Dict[str, dict]:
    """name -> the most informative entry for it.

    Prefer a class/type over a method of the same name, so `Account` resolves
    to the type rather than to some `account()` accessor.
    """
    rank = {"class": 0, "type": 0, "function": 1, "global": 2, "method": 3,
            "struct": 0, "enum": 0, "handle": 1, "c_import": 4}
    out: Dict[str, dict] = {}
    for s in _flatten_binding_symbols(manifest, key):
        cur = out.get(s["name"])
        if cur is None or rank.get(s.get("kind"), 9) < rank.get(cur.get("kind"), 9):
            out[s["name"]] = s
    return out


def _describe(entry: dict) -> dict:
    """Manifest entry -> a lookup row, keeping the real kind and its owner."""
    row = {"name": entry["name"], "kind": entry.get("kind", "symbol")}
    if entry.get("parent"):
        row["name"] = f"{entry['parent']}.{entry['name']}"
    if entry.get("header"):
        row["signature"] = entry["header"]
    return row


def _resolve_codon(name: str, manifest: dict, ir_match: Optional[dict]) -> Optional[dict]:
    sym = _by_name(manifest, "codon")
    if name in sym:
        return _describe(sym[name])
    if ir_match is not None and ir_match.get("name") in sym:
        return _describe(sym[ir_match["name"]])
    return None


def _resolve_cpp(name: str, manifest: dict, ir_match: Optional[dict]) -> Optional[dict]:
    """The engine itself. Every other surface is a wrapper over this one, and
    it was absent from the manifest entirely -- so `SimulatedExecutor` resolved
    to its Python and Node wrappers while the class itself was invisible, and
    a C++-only type like `BacktestConfig` resolved nowhere at all."""
    sym = _by_name(manifest, "cpp")
    if name in sym:
        return _describe(sym[name])
    # Lrvx-prefixed C spellings map back to the C++ type they wrap.
    if name.startswith("Lrvx") and name[len("Lrvx"):] in sym:
        return _describe(sym[name[len("Lrvx"):]])
    return None


def _resolve_quickjs(name: str, manifest: dict, ir_match: Optional[dict]) -> Optional[dict]:
    sym = _by_name(manifest, "quickjs")
    if name in sym:
        return _describe(sym[name])
    # The prelude wraps `__lrvx_<capi name>` globals.
    if ir_match is not None:
        g = f"__{ir_match.get('name', '')}"
        if g in sym:
            return _describe(sym[g])
    return None


def lookup_symbol(name: str, language: Optional[str] = None) -> str:
    """Resolve a symbol across bindings.

    Returns Markdown — a small table per binding that exports the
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

    ir = _data.load_ir_snapshot()
    manifest = _data.load_binding_manifest()
    if ir is None or manifest is None:
        return ("lookup_symbol: bundled IR / manifest data missing. "
                "Reinstall lrvx-mcp; the wheel ships the snapshots.")

    capi_match = _resolve_capi(ir, name)
    py_match = _resolve_python(name, manifest, capi_match)
    nd_match = _resolve_node(name, manifest, capi_match)
    cd_match = _resolve_codon(name, manifest, capi_match)
    qj_match = _resolve_quickjs(name, manifest, capi_match)
    cpp_match = _resolve_cpp(name, manifest, capi_match)

    rows: List[Tuple[str, dict]] = []
    # C++ first: it is the definition, the rest are wrappers.
    if language is None or language == "cpp":
        if cpp_match is not None:
            rows.append(("cpp", cpp_match))
    if language is None or language == "capi":
        if capi_match is not None:
            rows.append(("capi", capi_match))
    if language is None or language == "python":
        if py_match is not None:
            rows.append(("python", py_match))
    if language is None or language == "node":
        if nd_match is not None:
            rows.append(("node", nd_match))
    if language is None or language == "codon":
        if cd_match is not None:
            rows.append(("codon", cd_match))
    if language is None or language == "quickjs":
        if qj_match is not None:
            rows.append(("quickjs", qj_match))

    # Without an exact match, list the names of the group as candidates and do
    # not present any of them as the answer.
    unmatched: List[str] = []
    for binding, match in (("python", py_match), ("node", nd_match)):
        if match is not None or language not in (None, binding):
            continue
        names = _group_candidates(binding, manifest, capi_match)
        if names:
            unmatched.append(
                f"- **{binding}**: no exact match for `{capi_match['name']}`. "
                f"Candidates from the group `{capi_match['group']}`: "
                + ", ".join(f"`{n}`" for n in names)
            )

    gotchas = _collect_gotchas(name, rows)

    if not rows:
        body = (
            f"# lookup_symbol: no match for `{name}`\n\n"
            f"Tried C++, C-API, Python, Node, Codon, QuickJS"
            f"{' (filtered to ' + language + ')' if language else ''}."
            f" Use `list_bindings(language=...)` to browse the surface."
        )
        if unmatched:
            body += "\n\n## No exact match\n\n" + "\n".join(unmatched)
        if gotchas:
            body += "\n\n## Gotchas\n\n" + _format_gotchas(gotchas)
        return body

    out = [f"# lookup_symbol: `{name}`", ""]
    out.append("| Binding | Local name | Kind | Signature |")
    out.append("|---|---|---|---|")
    for binding, m in rows:
        sig = m.get("signature", "")
        out.append(
            f"| {binding} | `{m.get('name', '')}` | {m.get('kind', '')} | "
            f"`{sig}` |" if sig else
            f"| {binding} | `{m.get('name', '')}` | {m.get('kind', '')} |  |"
        )

    if unmatched:
        out += ["", "## No exact match", "", *unmatched]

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
    any of the resolved per-binding names. Hand-curated entries live in
    ``mcp/lrvx_mcp/data/gotchas.json``."""
    data = _data.load_gotchas()
    if not data:
        return []
    # Build the candidate-key set: the user's input plus everything we
    # resolved across bindings. Match is case-sensitive on full key.
    candidates = {input_name}
    for _, m in rows:
        n = m.get("name")
        if n:
            candidates.add(n)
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
    like ``Strategy.market_buy`` matches a resolved name of just
    ``market_buy`` (Python) or ``lrvx_strategy_market_buy`` (C-API).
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
    """Enumerate the exports of one binding surface."""
    if language not in VALID_LANGUAGES:
        return (
            f"list_bindings: unknown language {language!r}. "
            f"Valid: {', '.join(VALID_LANGUAGES)}."
        )
    if not isinstance(limit, int) or limit <= 0:
        return "list_bindings: `limit` must be a positive integer."

    manifest = _data.load_binding_manifest()
    if manifest is None:
        return ("list_bindings: bundled binding_manifest.json missing. "
                "Reinstall lrvx-mcp.")

    binding_key = {"python": "pybind11", "node": "napi"}.get(language, language)
    symbols = list(_flatten_binding_symbols(manifest, binding_key))

    if filter:
        f = filter.lower()
        symbols = [s for s in symbols if f in s.get("name", "").lower()]

    total = len(symbols)
    truncated = False
    if total > limit:
        symbols = symbols[:limit]
        truncated = True

    if total == 0:
        return (
            f"# {language} binding\n\nNo symbols match"
            + (f" filter {filter!r}" if filter else "")
            + ". Call without a filter to browse the full surface."
        )

    lines = [f"# {language} binding ({total} symbol(s)"
             + (f" matching {filter!r}" if filter else "")
             + ")", ""]
    lines.append("| Name | Kind | Group / Notes |")
    lines.append("|---|---|---|")
    for s in symbols:
        # A bare method name is not actionable; show what owns it, and for C++
        # the header to include.
        notes = (s.get("group") or s.get("from_group")
                 or s.get("header") or "")
        if s.get("parent"):
            notes = f"on `{s['parent']}`" + (f" — {notes}" if notes else "")
        lines.append(
            f"| `{s.get('name', '')}` | {s.get('kind', '')} | "
            f"{notes} |"
        )

    if truncated:
        lines.append("")
        lines.append(
            f"_Truncated to {limit} of {total}; pass a higher `limit` "
            f"or use `filter` to narrow._"
        )
    return "\n".join(lines)
