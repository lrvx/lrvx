#!/usr/bin/env python3
"""scripts/check_doc_params.py

Verify that the parameter names the docs give for a Python call are the real
ones. `check_doc_symbols.py` proves that a function exists; a page that calls
`on_trade_qty(qty=...)` when the parameter is `quantity` passes it, and the
reader gets a `TypeError`.

Checked against the signatures in `python/lrvx/_lrvx/__init__.pyi` and in the
Python modules under `python/lrvx/`:

* keyword arguments of the calls in Python blocks;
* parameter names in the headings and in the first column of the tables of the
  Python reference: `on_trade_qty(symbol, price, quantity, is_buy)`.

A call is matched by the name of the function only, so a name that several
classes share passes when it fits any of them.

Usage:
    python3 scripts/check_doc_params.py
"""
from __future__ import annotations

import ast
import re
import sys
from pathlib import Path
from typing import Dict, List, Set, Tuple

from doc_markdown import PYTHON, split_page

REPO_ROOT = Path(__file__).resolve().parents[1]
DOCS_DIR = REPO_ROOT / "docs"
PY_PKG_DIR = REPO_ROOT / "python" / "lrvx"
STUB = PY_PKG_DIR / "_lrvx" / "__init__.pyi"
GENERATED = {DOCS_DIR / "reference" / "python" / "_api_index.md"}
REFERENCE = (DOCS_DIR / "reference" / "python", DOCS_DIR / "bindings")

# name -> the parameters of each function so called
Signatures = Dict[str, List[List[str]]]
ANY = ["**"]           # the function takes any keyword

_SIGNATURE_RE = re.compile(r"`(?:[\w.]+\.)?(\w+)\(([^`]*)`")
_CELL_RE = re.compile(r"(?<!\\)\|")


def load_signatures(files: List[Path]) -> Signatures:
    """A `*args` parameter keeps its star: no keyword can name it."""
    out: Signatures = {}
    dataclasses: Dict[str, Tuple[List[str], List[str]]] = {}    # bases, own fields

    def add(name: str, args: ast.arguments) -> None:
        names = [a.arg for a in args.posonlyargs + args.args + args.kwonlyargs
                 if a.arg not in ("self", "cls")]
        if args.vararg:
            names.append("*" + args.vararg.arg)
        out.setdefault(name, []).append(ANY if args.kwarg else names)

    for path in files:
        for node in ast.walk(ast.parse(path.read_text(encoding="utf-8"))):
            if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef)):
                if node.name != "__init__":
                    add(node.name, node.args)
            elif isinstance(node, ast.ClassDef):
                for sub in node.body:
                    if isinstance(sub, ast.FunctionDef) and sub.name == "__init__":
                        add(node.name, sub.args)
                if any("dataclass" in ast.dump(d) for d in node.decorator_list):
                    dataclasses[node.name] = (
                        [getattr(b, "attr", getattr(b, "id", "")) for b in node.bases],
                        [s.target.id for s in node.body
                         if isinstance(s, ast.AnnAssign)
                         and isinstance(s.target, ast.Name)])

    def fields(name: str) -> List[str]:
        bases, own = dataclasses.get(name, ([], []))
        return [f for base in bases for f in fields(base)] + own

    for name in dataclasses:
        out.setdefault(name, []).append(fields(name))
    return out


def _wrong(name: str, used: Set[str], signatures: Signatures) -> Set[str]:
    """The names in `used` that no function called `name` takes."""
    known = signatures.get(name)
    if not known or any(k is ANY or used <= set(k) for k in known):
        return set()
    return min((used - set(k) for k in known), key=len)


def _check_block(text: str, first: int, signatures: Signatures,
                 own: Set[str]) -> List[Tuple[int, str, Set[str]]]:
    """`own` holds the names the page has defined so far; this block adds its own."""
    try:
        tree = ast.parse(text)
    except SyntaxError:
        return []          # a fragment
    own |= {n.name for n in ast.walk(tree)
            if isinstance(n, (ast.FunctionDef, ast.AsyncFunctionDef, ast.ClassDef))}
    out = []
    for node in ast.walk(tree):
        if not isinstance(node, ast.Call):
            continue
        name = (node.func.attr if isinstance(node.func, ast.Attribute)
                else getattr(node.func, "id", ""))
        wrong = _wrong(name, {k.arg for k in node.keywords if k.arg}, signatures)
        if wrong and name not in own:
            out.append((first + node.lineno - 1, name, wrong))
    return out


def _split_args(text: str) -> List[str]:
    """The arguments up to the parenthesis that closes the call."""
    args, depth = [""], 0
    for ch in text:
        if ch in "([{":
            depth += 1
        elif ch in ")]}":
            depth -= 1
            if depth < 0:
                return args
        if ch == "," and depth == 0:
            args.append("")
        else:
            args[-1] += ch
    return []              # never closed: not a call


def _check_line(line: str, signatures: Signatures) -> List[Tuple[str, Set[str]]]:
    line = line.strip()    # a content tab indents its lines
    if line.startswith("|"):
        line = _CELL_RE.split(line)[1]
    elif not line.startswith("#"):
        return []
    out = []
    for name, args in _SIGNATURE_RE.findall(line):
        names = [re.split(r"[=:]", a)[0].strip().removeprefix("**")
                 for a in _split_args(args)]
        wrong = _wrong(name, {n for n in names if re.fullmatch(r"\*?[A-Za-z_]\w*", n)},
                       signatures)
        if wrong:
            out.append((name, wrong))
    return out


def check_page(text: str, signatures: Signatures,
               reference: bool) -> List[Tuple[int, str, Set[str]]]:
    fences, prose = split_page(text)
    own: Set[str] = set()
    found = [hit for f in fences if f.lang in PYTHON and not f.is_include
             for hit in _check_block(f.text, f.start_line, signatures, own)]
    if reference:
        found += [(lineno, *hit) for lineno, line in prose
                  for hit in _check_line(line, signatures)]
    return sorted(found, key=lambda hit: hit[0])


def main() -> int:
    signatures = load_signatures([STUB, *sorted(PY_PKG_DIR.rglob("*.py"))])
    pages = [p for p in sorted(DOCS_DIR.rglob("*.md")) if p not in GENERATED]
    count = 0
    for page in pages:
        reference = any(root in page.parents for root in REFERENCE)
        for lineno, name, wrong in check_page(
                page.read_text(encoding="utf-8"), signatures, reference):
            count += 1
            known = " or ".join(dict.fromkeys(
                "(" + ", ".join(k) + ")" for k in signatures[name]))
            print(f"::error file={page.relative_to(REPO_ROOT)},line={lineno}::"
                  f"`{name}` has no parameter {', '.join(sorted(wrong))}; "
                  f"it takes {known}", file=sys.stderr)
    if count:
        return 1
    print(f"OK: the parameter names in {len(pages)} pages match "
          f"{len(signatures)} signatures.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
