"""list_indicators — introspect lrvx for streaming + batch indicators.

Reads the .pyi stubs that ship with the binding (no need to instantiate
the actual extension at MCP startup) so the tool works even when the
compiled binding isn't installed in the same env. If the binding is
present, falls back to runtime introspection for richer metadata.
"""
from __future__ import annotations

import ast
from pathlib import Path
from typing import Optional

# Indicator class names ship in the binding's __all__; we don't enumerate
# them here. Heuristics: a streaming class has both update() and value;
# a batch function takes a float64 array first and returns one; the two
# belong together when their names match without case and underscores.

# Batch indicators that return a dict or one number. The statistics functions
# (deflated_sharpe, win_rate, ...) do the same, so the types in the stub do
# not tell them apart. test_list_indicators_matches_the_module checks this set.
_BATCH_WITHOUT_ARRAY_RESULT = frozenset(
    {"adf", "adx", "bollinger", "hurst_dfa", "macd", "stochastic"}
)

_PYI_CANDIDATES = [
    # Editable install: the binding sits next to this MCP package.
    Path(__file__).resolve().parents[3] / "python" / "lrvx" / "_lrvx" / "__init__.pyi",
    # Wheel install: rely on the installed lrvx package.
    Path("python") / "lrvx" / "_lrvx" / "__init__.pyi",
]


def _find_pyi() -> Optional[Path]:
    for p in _PYI_CANDIDATES:
        if p.exists():
            return p
    # Last resort: import lrvx and locate its stubs.
    try:
        import lrvx  # type: ignore
        pkg_dir = Path(lrvx.__file__).resolve().parent
        candidate = pkg_dir / "_lrvx" / "__init__.pyi"
        if candidate.exists():
            return candidate
    except Exception:
        pass
    return None


def _is_streaming_class(cls: ast.ClassDef) -> bool:
    """Streaming indicator classes have update() and either value/property."""
    method_names = {b.name for b in cls.body if isinstance(b, ast.FunctionDef)}
    has_update = "update" in method_names
    has_value = "value" in method_names  # property
    return has_update and has_value


def _format_init(cls: ast.ClassDef) -> str:
    for b in cls.body:
        if isinstance(b, ast.FunctionDef) and b.name == "__init__":
            args = b.args
            parts: list[str] = []
            pos = list(args.args)
            defaults = list(args.defaults)
            n_no = len(pos) - len(defaults)
            for i, a in enumerate(pos[1:], start=1):  # skip self
                d = defaults[i - 1 - (n_no - 1)] if i - 1 >= n_no - 1 else None
                if d is None and i - 1 < n_no:
                    d_str = ""
                else:
                    try:
                        d_str = " = " + ast.unparse(d) if d is not None else ""
                    except Exception:
                        d_str = ""
                ann = ": " + ast.unparse(a.annotation) if a.annotation else ""
                parts.append(f"{a.arg}{ann}{d_str}")
            return f"({', '.join(parts)})"
    return "()"


def _is_float_array(annotation: Optional[ast.expr]) -> bool:
    text = ast.unparse(annotation) if annotation is not None else ""
    return ("ArrayLike" in text or "NDArray" in text) and "float64" in text


def _is_batch_indicator(fn: ast.FunctionDef) -> bool:
    if fn.name in _BATCH_WITHOUT_ARRAY_RESULT:
        return True
    args = fn.args.args
    return bool(args) and _is_float_array(args[0].annotation) and _is_float_array(fn.returns)


def _format_call(fn: ast.FunctionDef) -> str:
    """Parameter names and defaults; the types are the same for all of them."""
    args = fn.args.args
    required = len(args) - len(fn.args.defaults)
    parts = [a.arg for a in args[:required]]
    parts += [f"{a.arg}={ast.unparse(d)}" for a, d in zip(args[required:], fn.args.defaults)]
    return f"({', '.join(parts)})"


def _name_key(name: str) -> str:
    return name.replace("_", "").lower()


def _scan(pyi_path: Path) -> list[dict]:
    tree = ast.parse(pyi_path.read_text(encoding="utf-8"))
    out: list[dict] = []
    batch = {_name_key(b.name): b for b in tree.body
             if isinstance(b, ast.FunctionDef) and _is_batch_indicator(b)}

    for node in tree.body:
        if not isinstance(node, ast.ClassDef):
            continue
        if not _is_streaming_class(node):
            continue
        # Correlation is the class of rolling_correlation.
        key = _name_key(node.name)
        fn = batch.pop(key, None) or batch.pop("rolling" + key, None)
        out.append({
            "class": node.name,
            "call": node.name + _format_init(node),
            "batch_function": fn.name if fn else None,
            "shape": _shape_hint(node),
        })
    # What is left has no streaming class.
    for fn in batch.values():
        n_inputs = sum(_is_float_array(a.annotation) for a in fn.args.args)
        out.append({
            "class": None,
            "call": fn.name + _format_call(fn),
            "batch_function": fn.name,
            "shape": _shape_of(n_inputs),
        })
    out.sort(key=lambda d: (d["class"] or d["batch_function"]).lower())
    return out


def _shape_of(n_inputs: int) -> str:
    if n_inputs == 1:
        return "single_input"
    if n_inputs == 3:
        return "ohlc_or_hlc"
    if n_inputs >= 4:
        return "multi_input"
    return "unknown"


def _shape_hint(cls: ast.ClassDef) -> str:
    """Heuristic shape detection from update() signature."""
    for b in cls.body:
        if isinstance(b, ast.FunctionDef) and b.name == "update":
            return _shape_of(len(b.args.args) - 1)  # minus self
    return "unknown"


def list_indicators(filter: Optional[str] = None) -> str:
    pyi_path = _find_pyi()
    if pyi_path is None:
        return (
            "Could not locate lrvx .pyi stubs. The MCP server reads them\n"
            "to enumerate indicators without importing the binding. Either\n"
            "install lrvx in the same env (`pip install lrvx`) or run\n"
            "the MCP server from inside the lrvx repo checkout."
        )
    rows = _scan(pyi_path)
    if filter is not None:
        f = filter.lower()
        rows = [r for r in rows if f in (r["class"] or "").lower()
                or f in (r["batch_function"] or "")]

    if not rows:
        return f"No indicators match filter {filter!r}."

    lines = [
        f"# {len(rows)} indicators in lrvx",
        "",
        "| Class | Call | Batch fn | Shape |",
        "|---|---|---|---|",
    ]
    for r in rows:
        lines.append(f"| `{r['class'] or '—'}` | `{r['call']}` "
                     f"| `{r['batch_function'] or '—'}` | {r['shape']} |")
    return "\n".join(lines)
