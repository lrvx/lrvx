"""validate_strategy — static-analysis sanity check on a lrvx strategy.

The check is intentionally **static** (no exec): AST-parse the source,
verify it imports `lrvx` (or a known alias), defines at least one
function named like a callback of `lrvx.Strategy`, and contains no obvious
unsafe constructs. AI agents call
this before suggesting code; a passing check is necessary but not
sufficient for the strategy to actually work — `run_backtest` (future
tool) is the runtime check.
"""
from __future__ import annotations

import ast
import difflib
from typing import Iterable

from . import _data, indicators


_FORBIDDEN_NAMES = {"eval", "exec", "compile", "__import__", "globals", "open"}


def _strategy_hooks() -> set[str]:
    """The `on_*` callbacks of `lrvx.Strategy`, read from the binding stubs.

    Without stubs (no binding installed) the bundled binding manifest,
    which is generated from the same stubs, has the same methods.
    """
    pyi = indicators._find_pyi()
    if pyi is not None:
        for node in ast.parse(pyi.read_text(encoding="utf-8")).body:
            if isinstance(node, ast.ClassDef) and node.name == "Strategy":
                return {
                    b.name
                    for b in node.body
                    if isinstance(b, ast.FunctionDef) and b.name.startswith("on_")
                }
    manifest = _data.load_binding_manifest() or {}
    symbols = manifest.get("bindings", {}).get("pybind11", {}).get("symbols", [])
    return {
        s["name"]
        for s in symbols
        if s.get("parent") == "Strategy" and s["name"].startswith("on_")
    }


def _flatten_attrs(node: ast.AST) -> list[str]:
    out: list[str] = []
    for n in ast.walk(node):
        if isinstance(n, ast.Name):
            out.append(n.id)
        elif isinstance(n, ast.Attribute):
            out.append(n.attr)
    return out


def _imports_lrvx(tree: ast.Module) -> bool:
    for n in ast.walk(tree):
        if isinstance(n, ast.Import):
            for a in n.names:
                if a.name.split(".")[0] in {"lrvx", "lrvx", "lrvx_mcp"}:
                    return True
        elif isinstance(n, ast.ImportFrom):
            if n.module and n.module.split(".")[0] in {"lrvx", "lrvx", "lrvx_mcp"}:
                return True
    return False


def _function_names(tree: ast.Module) -> set[str]:
    return {n.name for n in ast.walk(tree) if isinstance(n, ast.FunctionDef)}


def _forbidden_calls(tree: ast.Module) -> Iterable[tuple[int, str]]:
    """Calls of the forbidden built-ins, bare or through `builtins`."""
    builtins_names = {"builtins", "__builtins__"}
    shadowed: set[str] = set()
    for n in ast.walk(tree):
        if isinstance(n, ast.Import):
            builtins_names.update(
                a.asname for a in n.names if a.name == "builtins" and a.asname
            )
        elif isinstance(n, ast.ImportFrom) and n.module != "builtins":
            # `from re import compile` is not the built-in `compile`.
            shadowed.update(a.asname or a.name for a in n.names)

    for n in ast.walk(tree):
        if isinstance(n, ast.Call):
            target = n.func
            if isinstance(target, ast.Name):
                if target.id in _FORBIDDEN_NAMES - shadowed:
                    yield n.lineno, target.id
            elif (
                isinstance(target, ast.Attribute)
                and target.attr in _FORBIDDEN_NAMES
                and isinstance(target.value, ast.Name)
                and target.value.id in builtins_names
            ):
                yield n.lineno, f"{target.value.id}.{target.attr}"


def validate_strategy(code: str) -> str:
    findings: list[str] = []

    try:
        tree = ast.parse(code)
    except SyntaxError as e:
        return f"SyntaxError at line {e.lineno}, col {e.offset}: {e.msg}"

    if not _imports_lrvx(tree):
        findings.append(
            "WARN: no `import lrvx` (or `from lrvx import ...`) "
            "detected — strategies normally need bindings."
        )

    known = _strategy_hooks()
    defined = _function_names(tree)
    hooks = defined & known
    if not hooks:
        findings.append(
            f"WARN: no recognized hook ({' / '.join(sorted(known))}) defined. "
            "Strategies need at least one entry point."
        )
    else:
        findings.append(f"hooks defined: {', '.join(sorted(hooks))}")

    for name in sorted(defined - known):
        if not name.startswith("on_"):
            continue
        close = difflib.get_close_matches(name, sorted(known), n=1, cutoff=0.8)
        if close:
            findings.append(
                f"WARN: `{name}` is not a callback of `lrvx.Strategy` and is "
                f"never called. Did you mean `{close[0]}`?"
            )

    forbidden = list(_forbidden_calls(tree))
    if forbidden:
        for lineno, name in forbidden:
            findings.append(
                f"DENY at line {lineno}: forbidden call `{name}()` — "
                "strategies must not eval/exec/compile/import dynamically."
            )

    n_classes = sum(1 for n in tree.body if isinstance(n, ast.ClassDef))
    n_funcs = sum(1 for n in tree.body if isinstance(n, ast.FunctionDef))
    findings.append(
        f"top-level: {n_classes} classes, {n_funcs} functions, "
        f"{len(code.splitlines())} lines."
    )

    has_blocking = any(line.startswith("DENY") for line in findings)
    status = "REJECT" if has_blocking else (
        "REVIEW" if any(line.startswith("WARN") for line in findings) else "OK"
    )

    return f"validate_strategy: {status}\n\n" + "\n".join(f"- {f}" for f in findings)
