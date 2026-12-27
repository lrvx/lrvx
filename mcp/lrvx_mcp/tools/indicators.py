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
# a batch counterpart has the same name apart from case and underscores
# (SMA → sma, RollingZScore → rolling_zscore).

# Batch indicators without a class. Nothing in the stubs tells them apart from
# other functions that take arrays, so they are named here; test_tools.py
# fails when the module has one that is missing.
_BATCH_ONLY = frozenset({
    "adf", "adx", "cvd", "hurst_dfa", "obv", "rolling_hurst", "vwap",
})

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


def _key(name: str) -> str:
    return name.lower().replace("_", "")


def _batch_function(class_name: str, functions: dict[str, ast.FunctionDef]) -> Optional[str]:
    """The batch counterpart of a class, or None.

    A `rolling_` function comes first: `correlation` is the coefficient of two
    whole series, and the batch form of `Correlation` is `rolling_correlation`.
    """
    by_key = {_key(name): name for name in functions}
    key = _key(class_name)
    return by_key.get("rolling" + key) or by_key.get(key)


def _scan(pyi_path: Path) -> list[dict]:
    tree = ast.parse(pyi_path.read_text(encoding="utf-8"))
    out: list[dict] = []
    functions = {b.name: b for b in tree.body if isinstance(b, ast.FunctionDef)}

    for node in tree.body:
        if not isinstance(node, ast.ClassDef):
            continue
        if not _is_streaming_class(node):
            continue
        out.append({
            "class": node.name,
            "constructor": _format_init(node),
            "batch_function": _batch_function(node.name, functions),
            "shape": _shape_hint(node),
        })
    for name in _BATCH_ONLY & functions.keys():
        out.append({
            "class": None,
            "constructor": None,
            "batch_function": name,
            "shape": _shape(len(_array_args(functions[name]))),
        })
    out.sort(key=lambda d: (d["class"] or d["batch_function"]).lower())
    return out


def series_names(attribute: str) -> Optional[list[str]]:
    """The series an indicator class or batch function takes, in order.

    `ATR` and `atr` give ["high", "low", "close"]. None when the stubs are not
    there or don't have the name.
    """
    pyi_path = _find_pyi()
    if pyi_path is None:
        return None
    for node in ast.parse(pyi_path.read_text(encoding="utf-8")).body:
        if getattr(node, "name", None) != attribute:
            continue
        if isinstance(node, ast.FunctionDef):
            return [a.arg for a in _array_args(node)]
        if isinstance(node, ast.ClassDef):
            # compute() has no argument names in the stubs, update() has.
            for b in node.body:
                if isinstance(b, ast.FunctionDef) and b.name == "update":
                    return [a.arg for a in b.args.args[1:]]
    return None


def _array_args(fn: ast.FunctionDef) -> list[ast.arg]:
    return [a for a in fn.args.args
            if a.annotation and "numpy" in ast.unparse(a.annotation)]


def _shape_hint(cls: ast.ClassDef) -> str:
    """Heuristic shape detection from update() signature."""
    for b in cls.body:
        if isinstance(b, ast.FunctionDef) and b.name == "update":
            return _shape(len(b.args.args) - 1)  # minus self
    return "unknown"


def _shape(inputs: int) -> str:
    if inputs == 1:
        return "single_input"
    if inputs == 3:
        return "ohlc_or_hlc"
    if inputs >= 4:
        return "multi_input"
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
        f = _key(filter)
        rows = [r for r in rows if f in _key(r["class"] or "")
                or f in _key(r["batch_function"] or "")]

    if not rows:
        return f"No indicators match filter {filter!r}."

    lines = [
        f"# {len(rows)} indicators in lrvx",
        "",
        "| Class | Constructor | Batch fn | Shape |",
        "|---|---|---|---|",
    ]
    for r in rows:
        batch = r["batch_function"] or "—"
        cls = f"`{r['class']}`" if r["class"] else "—"
        constructor = f"`{r['class']}{r['constructor']}`" if r["class"] else "—"
        lines.append(f"| {cls} | {constructor} | `{batch}` | {r['shape']} |")
    return "\n".join(lines)
