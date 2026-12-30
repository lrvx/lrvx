#!/usr/bin/env python3
"""scripts/check_doc_blocks.py

Run the Python blocks that are written in the Markdown pages themselves.
`check_doc_examples.py` runs the files under `docs/examples/`; this gate runs
the rest, the code inside content tabs included.

The blocks of a page run from top to bottom in one namespace, as a reader would
paste them, in a process of their own, in an empty folder and without a
network. `lrvx` and `np` are imported beforehand.

A page that needs more than that, a data file or an object the text only talks
about, has a setup file `scripts/doc_blocks/<page>.py`, with `__` for each `/`
of the path: `how-to__rate-limits.py`. It runs before the first block, in the
same namespace, after `_common.py`, whose helpers make bars and tapes. It can
also set:

* `SUBST = {"text on the page": "text to run"}`, for a path such as `/data/tapes`;
* `RAISES = {"line": ValueError}`: the statement that starts with or contains
  this line has to raise that error;
* `AFTER = {"line": function}`: called when the block with this line has run,
  for example to run the strategy that the block defines;
* `SKIP = {"line": "reason"}`: the block with this line does not run.

A line is given without its indent and must be in exactly one block of the page.
An entry that matches nothing or has no effect is an error, so the files cannot
rot.

Pages that cannot run at all are in `scripts/doc_blocks/not_run.txt`, one
`page  # reason` per line.

Usage:
    python3 scripts/check_doc_blocks.py                 # all pages
    python3 scripts/check_doc_blocks.py how-to/x.md     # these pages, relative to docs/
    python3 scripts/check_doc_blocks.py --require-runtime   # CI with a build
"""
from __future__ import annotations

import argparse
import ast
import json
import os
import re
import subprocess
import sys
import tempfile
import traceback
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from typing import Dict, List, Optional, Tuple

from check_doc_examples import _child_env, _runtime_available
from doc_markdown import PYTHON, Fence, split_page

REPO_ROOT = Path(__file__).resolve().parents[1]
DOCS_DIR = REPO_ROOT / "docs"
SETUP_DIR = REPO_ROOT / "scripts" / "doc_blocks"
TIMEOUT_S = 120


def python_blocks(page: Path) -> List[Fence]:
    fences, _ = split_page(page.read_text(encoding="utf-8"))
    return [f for f in fences if f.lang in PYTHON and not f.is_include]


def setup_file(setup_dir: Path, page: str) -> Path:
    return setup_dir / (page[:-len(".md")].replace("/", "__") + ".py")


def load_not_run(path: Path) -> Dict[str, str]:
    out: Dict[str, str] = {}
    if path.exists():
        for raw in path.read_text(encoding="utf-8").splitlines():
            page, _, reason = raw.partition("#")
            if page.strip():
                out[page.strip()] = reason.strip()
    return out


# --------------------------------------------------------------------------
# In the child process: one page
# --------------------------------------------------------------------------

class PageError(Exception):
    pass


_NETWORK_EVENTS = {
    "socket.connect", "socket.sendto", "socket.sendmsg", "socket.getaddrinfo",
    "socket.gethostbyname", "socket.gethostbyaddr", "socket.getnameinfo"}


def _no_network() -> None:
    import socket

    def refuse(event: str, args: tuple) -> None:
        # Processes of one machine may talk over a Unix socket.
        if event in _NETWORK_EVENTS and (
                getattr(args[0], "family", None) != getattr(socket, "AF_UNIX", -1)):
            raise PageError("a documentation block tried to use the network")

    sys.addaudithook(refuse)


def _find(key: str, blocks: List[Fence], what: str) -> Tuple[int, int]:
    """The block with the line `key` and the number of that line in it."""
    hits = [(b, i) for b, block in enumerate(blocks)
            for i, line in enumerate(block.lines, 1) if line.strip() == key]
    if len({b for b, _ in hits}) != 1:
        raise PageError(f"{what}: the line {key!r} is in "
                        f"{len({b for b, _ in hits})} blocks, not in one")
    return hits[0]


def _substitute(text: str, subst: Dict[str, str]) -> Tuple[str, List[int]]:
    """The text to run, and for each of its lines the line it stood on."""
    lines = list(range(1, text.count("\n") + 2))
    for old, new in subst.items():
        at = text.find(old)
        while at >= 0:
            first = text.count("\n", 0, at)
            last = first + old.count("\n")
            lines[first:last + 1] = [lines[first]] * new.count("\n") + [lines[last]]
            text = text[:at] + new + text[at + len(old):]
            at = text.find(old, at + len(new))
    return text, lines


def _first_line(node: ast.stmt) -> int:
    return min([node.lineno] + [d.lineno for d in getattr(node, "decorator_list", [])])


def run_page(page: Path, blocks: List[Fence], setups: List[Path],
             at: List[int]) -> int:
    """Run the blocks; returns how many ran. `at[0]` is the line of the block
    that runs, for an error raised outside the page."""
    ns: Dict[str, object] = {"__name__": "__main__"}
    exec("import lrvx\nimport numpy as np", ns)
    # dont_inherit: the `from __future__` of this script is not for the page.
    for path in setups:
        exec(compile(path.read_text(encoding="utf-8"), str(path), "exec",
                     dont_inherit=True), ns)
    subst = ns.pop("SUBST", {})
    raises = {k: (*_find(k, blocks, "RAISES"), v)
              for k, v in ns.pop("RAISES", {}).items()}
    after = [(k, _find(k, blocks, "AFTER")[0], v)
             for k, v in ns.pop("AFTER", {}).items()]
    skip = set()
    for key, reason in ns.pop("SKIP", {}).items():
        skip.add(_find(key, blocks, "SKIP")[0])
        if not reason:
            raise PageError(f"SKIP: {key!r} has no reason")
    for old in subst:
        if not any(old in block.text for block in blocks):
            raise PageError(f"SUBST: {old!r} is in no block of the page")
    for key, b in [(k, v[0]) for k, v in raises.items()] + [a[:2] for a in after]:
        if b in skip:
            raise PageError(f"the block with the line {key!r} is in SKIP")

    ran = flags = 0
    for number, block in enumerate(blocks):
        if number in skip:
            continue
        at[0] = block.start_line
        # Empty lines in front give the tracebacks the lines of the page.
        shift = block.start_line - 1
        text, lines = _substitute("\n" * shift + block.text, subst)
        tree = ast.parse(text, str(page))
        for node in ast.walk(tree):
            for attr in ("lineno", "end_lineno"):
                if getattr(node, attr, None):
                    setattr(node, attr, lines[getattr(node, attr) - 1])
        expected = {k: (line + shift, error) for k, (b, line, error) in raises.items()
                    if b == number}
        for node in tree.body:
            here = [k for k, (line, _) in expected.items()
                    if _first_line(node) <= line <= (node.end_lineno or node.lineno)]
            code = compile(ast.Module([node], []), str(page), "exec", flags,
                           dont_inherit=True)
            flags = code.co_flags & annotations.compiler_flag
            if not here:
                exec(code, ns)
                continue
            line, error = expected.pop(here[0])
            try:
                exec(code, ns)
            except error:
                continue
            at[0] = line
            raise PageError(f"line {line} did not raise {error.__name__}")
        for key in expected:
            raise PageError(f"RAISES: {key!r} is in no statement, or in one that "
                            f"another entry covers")
        for _, b, function in after:
            if b == number:
                function()
        ran += 1
    return ran


def _child(job: Path) -> int:
    spec = json.loads(job.read_text(encoding="utf-8"))
    page = Path(spec["page"])
    at = [1]
    _no_network()
    try:
        ran = run_page(page, python_blocks(page),
                       [Path(p) for p in spec["setups"]], at)
    except BaseException as exc:            # SystemExit of a block is a failure too
        lines = traceback.format_exc().splitlines()
        own = [i for i, line in enumerate(lines) if __file__ in line]
        # Drop the frames of this script: the reader wants those of the page.
        keep = lines[own[-1] + 2:] if own else lines
        in_page = re.search(rf'File "{re.escape(str(page))}", line (\d+)',
                            "\n".join(lines))
        job.with_suffix(".out").write_text(json.dumps({
            "line": int(in_page.group(1)) if in_page else at[0],
            "error": f"{type(exc).__name__}: {exc}"[:300],
            "trace": [line[:300] for line in keep]}), encoding="utf-8")
        return 1
    job.with_suffix(".out").write_text(json.dumps({"ran": ran}), encoding="utf-8")
    return 0


# --------------------------------------------------------------------------
# In the parent
# --------------------------------------------------------------------------

def _run(page: Path, setups: List[Path], env: Dict[str, str]) -> Dict:
    with tempfile.TemporaryDirectory(prefix="doc-block-") as tmp:
        job, cwd = Path(tmp) / "job.json", Path(tmp) / "cwd"
        cwd.mkdir()
        job.write_text(json.dumps({"page": str(page),
                                   "setups": [str(s) for s in setups]}),
                       encoding="utf-8")
        try:
            proc = subprocess.run(
                [sys.executable, str(Path(__file__).resolve()), "--child", str(job)],
                cwd=cwd, env=env, capture_output=True, encoding="utf-8",
                errors="replace", stdin=subprocess.DEVNULL, timeout=TIMEOUT_S)
        except subprocess.TimeoutExpired:
            return {"line": 1, "error": f"did not finish in {TIMEOUT_S} s"}
        out = job.with_suffix(".out")
        if not out.exists():
            return {"line": 1, "error": f"the process ended with {proc.returncode}",
                    "trace": proc.stderr.splitlines()}
        return json.loads(out.read_text(encoding="utf-8"))


def check(docs_dir: Path, setup_dir: Path, env: Dict[str, str],
          only: Optional[List[str]] = None) -> Tuple[List[str], int, int]:
    """Returns the failures, the pages that ran and the blocks that ran."""
    pages = {p.relative_to(docs_dir).as_posix(): p
             for p in sorted(docs_dir.rglob("*.md")) if python_blocks(p)}
    not_run = load_not_run(setup_dir / "not_run.txt")
    failures: List[str] = []

    for page, reason in not_run.items():
        if page not in pages:
            failures.append(f"::error::not_run.txt: {page} has no Python block")
        elif not reason:
            failures.append(f"::error::not_run.txt: {page} has no reason")
        elif setup_file(setup_dir, page).exists():
            failures.append(f"::error::{page} is in not_run.txt and has a setup file")
    known = {setup_file(setup_dir, page) for page in pages}
    for path in sorted(setup_dir.glob("*.py")):
        if not path.name.startswith("_") and path not in known:
            failures.append(f"::error::{path.name}: no page with a Python block "
                            f"has this setup file")

    for page in only or []:
        if page not in pages:
            failures.append(f"::error::{page}: no such page with a Python block")
        elif page in not_run:
            failures.append(f"::error::{page} is in not_run.txt: {not_run[page]}")

    chosen = [p for p in pages if p not in not_run and (not only or p in only)]
    common = [p for p in [setup_dir / "_common.py"] if p.exists()]

    def one(page: str) -> Dict:
        own = setup_file(setup_dir, page)
        return _run(pages[page].resolve(), common + ([own] if own.exists() else []), env)

    blocks = 0
    with ThreadPoolExecutor(os.cpu_count() or 2) as pool:
        for page, result in zip(chosen, pool.map(one, chosen)):
            if "error" not in result:
                blocks += result["ran"]
                continue
            failures.append(
                f"::error file=docs/{page},line={result['line']}::{result['error']}\n"
                + "\n".join(f"    {line}" for line in result.get("trace", [])[-15:]))
    return failures, len(chosen), blocks


def main() -> int:
    parser = argparse.ArgumentParser(description="Run the Python blocks of the docs.")
    parser.add_argument("pages", nargs="*", help="pages relative to docs/; all by default")
    parser.add_argument("--require-runtime", action="store_true",
                        help="fail if lrvx cannot be imported instead of doing nothing")
    parser.add_argument("--child", type=Path, help=argparse.SUPPRESS)
    args = parser.parse_args()
    if args.child:
        return _child(args.child)

    env = _child_env()
    if not _runtime_available(env):
        level = "error" if args.require_runtime else "notice"
        print(f"::{level}::lrvx is not importable: the blocks of the docs did not "
              f"run. Build the Python bindings or set PYTHONPATH.")
        return int(args.require_runtime)

    failures, pages, blocks = check(DOCS_DIR, SETUP_DIR, env, args.pages)
    for failure in failures:
        print(failure, file=sys.stderr)
    print(f"{pages} pages, {blocks} Python blocks ran, {len(failures)} failure(s).")
    return int(bool(failures))


if __name__ == "__main__":
    sys.exit(main())
