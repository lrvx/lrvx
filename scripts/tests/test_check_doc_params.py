"""check_doc_params.py goes red for a parameter name that a call does not take.

A page that says `on_trade_qty(qty=...)` gives the reader a `TypeError`. The
gate has to see it wherever the call is written, name the right line, and stay
quiet about every call it knows nothing of.
"""
from __future__ import annotations

import shutil
import subprocess
import sys
from pathlib import Path

import pytest

SCRIPTS = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(SCRIPTS))

import check_doc_params as gate  # noqa: E402

STUB = '''
from typing import overload

class Executor:
    def __init__(self, registry, fee_rate: float = ...) -> None: ...
    def on_trade_qty(self, symbol: int, price: float, quantity: float, is_buy: bool) -> None: ...
    def submit(self, order, *, dry_run: bool = ...) -> None: ...
    @classmethod
    def load(cls, path: str) -> "Executor": ...

class Aggregator:
    def on_trade_qty(self, symbol: int, qty: float) -> None: ...

class Bar:
    @overload
    def __init__(self, interval: int) -> None: ...
    @overload
    def __init__(self, ticks: int, offset: int) -> None: ...

class Bare:
    pass

class Logger:
    def configure(self, level: int) -> None: ...

def configure(name: str, **options) -> None: ...
def window(size, mode="a") -> None: ...
def subscribe(*symbols, depth: int = ...) -> None: ...
def slot(index, /, value) -> None: ...
'''

MODULE = '''
import dataclasses
from dataclasses import dataclass, field

async def fetch(url, timeout=1.0):
    return url

@dataclass
class Plan:
    folds: int
    names: list = field(default_factory=list)
    limit = 3

@dataclasses.dataclass(frozen=True)
class Split:
    train: int

@dataclass
class LongPlan(Plan):
    years: int = 1
'''


@pytest.fixture(scope="module")
def signatures(tmp_path_factory):
    root = tmp_path_factory.mktemp("surface")
    (root / "s.pyi").write_text(STUB)
    (root / "m.py").write_text(MODULE)
    return gate.load_signatures([root / "s.pyi", root / "m.py"])


def _page(*lines: str) -> str:
    return "\n".join(lines) + "\n"


@pytest.fixture
def block(signatures):
    """The hits of a page that has only this Python block; line 1 of the block
    is line 1 in the result."""
    def check(*lines: str, reference: bool = False):
        hits = gate.check_page(_page("```python", *lines, "```"), signatures, reference)
        return [(line - 1, name, wrong) for line, name, wrong in hits]
    return check


@pytest.fixture
def prose(signatures):
    def check(*lines: str, reference: bool = True):
        return gate.check_page(_page(*lines), signatures, reference)
    return check


# --------------------------------------------------------------------------
# Calls in the blocks
# --------------------------------------------------------------------------

def test_a_wrong_keyword(block):
    assert block("e.submit(o, dry=True)") == [(1, "submit", {"dry"})]


@pytest.mark.parametrize("call", [
    "e.submit(o)",
    "e.submit(order=o, dry_run=True)",
    "e.on_trade_qty(1, price=2.0, quantity=3.0, is_buy=True)",
    "Executor.load(path='x')",
    "lrvx.Executor(registry=r, fee_rate=0.1)",
    "Executor(r, fee_rate=0.1)",
    "m.fetch(url='x', timeout=2)",
    "Plan(folds=3, names=[])",
    "Split(train=1)",
    "LongPlan(years=2)",
    "e.submit(o, **settings)",
])
def test_the_right_names(block, call):
    assert block(call) == []


@pytest.mark.parametrize("call, name, wrong", [
    ("lrvx.Executor(r, fee=0.1)", "Executor", {"fee"}),
    ("Executor.load(cls=1)", "load", {"cls"}),
    ("e.submit(self=e, order=o)", "submit", {"self"}),
    ("m.fetch('x', wait=2)", "fetch", {"wait"}),
    ("Plan(folds=3, limit=2)", "Plan", {"limit"}),
    ("Split(test=1)", "Split", {"test"}),
    ("e.submit(o, dry=1, **settings)", "submit", {"dry"}),
    ("window(1, mod='a', siz=2)", "window", {"mod", "siz"}),
])
def test_the_wrong_names(block, call, name, wrong):
    assert block(call) == [(1, name, wrong)]


def test_a_function_that_takes_any_keyword(block):
    """Another class has a `configure` that takes only `level`."""
    assert block("configure('x', colour=1, size=2)") == []


def test_a_name_that_two_classes_share(block):
    """Fits either: passes. Fits neither, though each name exists: an error."""
    assert block("x.on_trade_qty(1, qty=2.0)") == []
    assert block("x.on_trade_qty(1, quantity=2.0, is_buy=True)") == []
    assert block("x.on_trade_qty(1, price=1.0, qty=2.0)") != []
    assert block("x.on_trade_qty(1, price=1.0, quantity=1.0, amount=2.0)") == [
        (1, "on_trade_qty", {"amount"})]


def test_overloaded_constructors(block):
    assert block("Bar(interval=1)", "Bar(ticks=1, offset=2)") == []
    assert len(block("Bar(interval=1, offset=2)")) == 1


def test_the_fields_a_dataclass_inherits(block):
    assert block("LongPlan(folds=3, years=2)") == []


@pytest.mark.parametrize("call", [
    "unknown(anything=1)",
    "x.unknown(anything=1)",
    "Bare(anything=1)",
    "handlers[0](anything=1)",
    "make()(anything=1)",
    "(lambda a: a)(a=1)",
])
def test_a_call_that_cannot_be_resolved_is_ignored(block, call):
    assert block(call) == []


def test_a_function_of_the_block_itself(block):
    assert block("def window(rows): ...", "window(rows=3)") == []
    assert block("class Executor:", "    def submit(self, qty): ...",
                 "Executor().submit(qty=3)") == []
    assert block("class Bar:", "    def __init__(self, day): ...", "Bar(day=3)") == []


def test_an_async_function_of_the_block_itself(block):
    assert block("async def fetch(symbol): ...", "asyncio.run(fetch(symbol=3))") == []


def test_a_function_of_an_earlier_block_of_the_page(signatures):
    assert gate.check_page(_page(
        "```python", "def window(rows): ...", "```",
        "Then call it:",
        "```python", "window(rows=3)", "```"), signatures, False) == []


def test_calls_inside_other_statements(block):
    assert block(
        "class Mine:",
        "    def on_start(self):",
        "        if self.ready:",
        "            return [e.submit(o, dry=1) for o in self.orders]",
    ) == [(4, "submit", {"dry"})]


def test_the_line_of_a_call_after_an_empty_line(block):
    assert block("x = 1", "", "e.submit(o, dry=1)", "e.submit(o, wet=1)") == [
        (3, "submit", {"dry"}), (4, "submit", {"wet"})]


def test_a_call_in_a_content_tab(signatures):
    assert gate.check_page(_page(
        '=== "Python"', "", "    ```python", "    x = 1",
        "    e.submit(o, dry=1)", "    ```"), signatures, False) == [
            (5, "submit", {"dry"})]


@pytest.mark.parametrize("lang, checked", [
    ("python", True), ("py", True), ("python3", True), ("Python", True),
    ("text", False), ("cpp", False), ("", False)])
def test_only_python_blocks(signatures, lang, checked):
    hits = gate.check_page(_page("```" + lang, "e.submit(o, dry=1)", "```"),
                           signatures, False)
    assert bool(hits) is checked


def test_an_include_is_left_to_its_own_gate(block):
    assert block('--8<-- "examples/a.py"') == []


def test_a_fragment_does_not_hide_the_next_block(signatures):
    assert gate.check_page(_page(
        "```python", "e.submit(o, dry=1", "```",
        "```python", "e.submit(o, dry=1)", "```"), signatures, False) == [
            (5, "submit", {"dry"})]


# --------------------------------------------------------------------------
# Headings and tables of the reference
# --------------------------------------------------------------------------

@pytest.mark.parametrize("signature", [
    "on_trade_qty(symbol, price, quantity, is_buy)",
    "on_trade_qty(symbol, qty)",
    "Executor.on_trade_qty(symbol, qty)",
    "lrvx.Executor(registry, fee_rate=0.0004)",
    "submit(order, *, dry_run=False)",
    "submit(order: Order, dry_run: bool = False) -> None",
    "submit()",
    "submit(...)",
    "configure(name, **options)",
    "window(size=(1, 2), mode='a')",
    "window(size: Dict[str, int], mode)",
    "window(size: Tuple[int, float, str], mode=(A, B, C))",
    "slot(index, value)",
    "unknown(anything)",
    "submit",
])
def test_a_right_signature(prose, signature):
    assert prose(f"### `{signature}`") == []
    assert prose(f"| `{signature}` | Text. |") == []


@pytest.mark.parametrize("signature, name, wrong", [
    ("on_trade_qty(symbol, amount)", "on_trade_qty", {"amount"}),
    ("Executor.submit(order, dry)", "submit", {"dry"}),
    ("lrvx.Executor(registry, fee=0.0004)", "Executor", {"fee"}),
    ("submit(order, *, dry=False)", "submit", {"dry"}),
    ("submit(order: Order, dry: bool = False) -> None", "submit", {"dry"}),
    ("submit(self, order)", "submit", {"self"}),
    ("submit(order, **options)", "submit", {"options"}),
    ("window(size=(1, 2), mod='a')", "window", {"mod"}),
    ("window(size: Dict[str, int], mod)", "window", {"mod"}),
])
def test_a_wrong_signature(prose, signature, name, wrong):
    assert prose("Text.", "", f"### `{signature}`") == [(3, name, wrong)]
    assert prose("| Call | Text |", "|---|---|", f"| `{signature}` | Text. |") == [
        (3, name, wrong)]


def test_a_signature_with_any_number_of_arguments(prose):
    assert prose("### `subscribe(*symbols, depth=5)`") == []


def test_a_keyword_cannot_name_the_arguments_behind_a_star(block):
    assert block("subscribe(symbols=[1])") == [(1, "subscribe", {"symbols"})]


def test_only_what_follows_a_definition_is_excused(signatures):
    assert gate.check_page(_page(
        "```python", "window(rows=3)", "```",
        "```python", "def window(rows): ...", "```"), signatures, False) == [
            (2, "window", {"rows"})]


def test_an_inherited_field_whose_class_is_named_through_its_module(tmp_path):
    path = tmp_path / "plans.py"
    path.write_text("@dataclass\nclass Plan:\n    folds: int\n\n"
                    "@dataclass\nclass Long(plans.Plan):\n    years: int\n")
    assert gate.load_signatures([path])["Long"] == [["folds", "years"]]


def test_a_star_before_a_parameter_that_takes_one_value(prose):
    assert prose("### `load(*path)`") == [(1, "load", {"*path"})]


def test_text_with_a_parenthesis_that_is_never_closed(prose):
    assert prose("### `load(file`") == []


def test_a_default_in_braces(prose):
    assert prose("### `window(size={a, b, c}, mode)`") == []


def test_a_call_after_the_signature(prose):
    assert prose("### `load(path).run(1, now)`") == []


def test_a_type_inside_a_type(prose):
    """`float` is a part of the type, not a parameter."""
    assert prose("### `window(size: Tuple[int, float, List[int]], mode)`") == []


def test_a_result_in_parentheses(prose):
    assert prose("### `window(size, mode) -> (int, str)`") == []


def test_two_signatures_in_one_heading(prose):
    assert prose("## `submit(dry)` and `load(path)` and `load(file)`") == [
        (1, "submit", {"dry"}), (1, "load", {"file"})]


def test_every_level_of_heading(prose):
    for level in range(1, 7):
        assert len(prose("#" * level + " `load(file)`")) == 1


def test_only_the_first_column_of_a_table(prose):
    assert prose("| Name | See `load(file)` |") == []
    assert prose("| `load(path)` | not `load(file)` |") == []


def test_a_type_with_an_escaped_bar_in_a_table(prose):
    assert prose(r"| `load(path: str \| None)` | Text. |") == []
    assert prose(r"| `load(file: str \| None)` | Text. |") == [(1, "load", {"file"})]


@pytest.mark.parametrize("line", [
    "### `load(file)`",
    "| `load(file)` | Text. |",
])
def test_headings_and_tables_in_a_content_tab(prose, line):
    assert prose('=== "Python"', "", "    " + line) == [(3, "load", {"file"})]


def test_text_that_is_neither_heading_nor_table(prose):
    assert prose("Call `load(file)`.", "- `load(file)`") == []


def test_a_comment_in_a_block_is_no_heading(prose):
    assert prose("```bash", "# `load(file)`", "| `load(file)` | x |", "```") == []


def test_headings_outside_the_reference(prose):
    assert prose("### `load(file)`", "| `load(file)` | x |", reference=False) == []


def test_errors_come_in_the_order_of_the_page(prose):
    hits = prose("## `load(a)`", "```python", "e.load(b=1)", "```",
                 "| `load(c)` | x |", "```python", "e.load(d=1)", "```")
    assert hits == [(1, "load", {"a"}), (3, "load", {"b"}),
                    (5, "load", {"c"}), (7, "load", {"d"})]


# --------------------------------------------------------------------------
# The script
# --------------------------------------------------------------------------

@pytest.fixture
def repo(tmp_path: Path) -> Path:
    """A repository with the gate, a stub, a module and a page without errors."""
    (tmp_path / "scripts").mkdir()
    for name in ("check_doc_params.py", "doc_markdown.py"):
        shutil.copy2(SCRIPTS / name, tmp_path / "scripts")
    _write(tmp_path, "python/lrvx/_lrvx/__init__.pyi", STUB)
    _write(tmp_path, "python/lrvx/tools/plans.py", MODULE)
    _write(tmp_path, "docs/how-to/a.md", "```python\nExecutor.load(path='x')\n```\n")
    return tmp_path


def _write(repo: Path, name: str, text: str) -> None:
    path = repo / name
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")


def _run(repo: Path) -> subprocess.CompletedProcess:
    return subprocess.run([sys.executable, str(repo / "scripts/check_doc_params.py")],
                          cwd=repo, capture_output=True, text=True)


def test_a_clean_repository(repo):
    done = _run(repo)
    assert done.returncode == 0, done.stderr
    assert done.stderr == ""
    assert done.stdout.startswith("OK") and "1 pages" in done.stdout


def test_the_message_names_the_page_the_line_and_the_parameters(repo):
    _write(repo, "docs/how-to/b.md",
           "Text.\n\n```python\nx = 1\nx.on_trade_qty(amount=1)\n```\n")
    done = _run(repo)
    assert done.returncode == 1
    assert "OK" not in done.stdout
    (line,) = done.stderr.splitlines()
    assert line.startswith("::error file=docs/how-to/b.md,line=5::")
    assert "on_trade_qty" in line and "amount" in line
    assert "(symbol, price, quantity, is_buy)" in line and "(symbol, qty)" in line


def test_the_modules_of_the_package_are_known(repo):
    _write(repo, "docs/b.md", "```python\nPlan(fold=1)\n```\n")
    done = _run(repo)
    assert done.returncode == 1
    assert "file=docs/b.md,line=2::" in done.stderr


def test_every_error_is_reported(repo):
    bad = "```python\nExecutor.load(file=1)\nExecutor.load(name=1)\n```\n"
    _write(repo, "docs/b.md", bad)
    _write(repo, "docs/deep/er/c.md", bad)
    done = _run(repo)
    assert done.returncode == 1
    assert [line.split("::")[1] for line in done.stderr.splitlines()] == [
        "error file=docs/b.md,line=2", "error file=docs/b.md,line=3",
        "error file=docs/deep/er/c.md,line=2", "error file=docs/deep/er/c.md,line=3"]


@pytest.mark.parametrize("page, red", [
    ("docs/reference/python/engine.md", True),
    ("docs/reference/python/deep/engine.md", True),
    ("docs/bindings/python.md", True),
    ("docs/how-to/b.md", False),
    ("docs/reference/api/engine.md", False),
    ("docs/reference/python/_api_index.md", False),       # generated
])
def test_headings_are_checked_in_the_python_reference(repo, page, red):
    _write(repo, page, "### `load(file)`\n")
    done = _run(repo)
    assert done.returncode == int(red), done.stderr
    assert (f"file={page},line=1::" in done.stderr) is red


def test_text_outside_ascii(repo):
    _write(repo, "docs/b.md", "\u0426\u0435\u043d\u0430\n\n```python\nExecutor.load(file=1)\n```\n")
    done = _run(repo)
    assert done.returncode == 1
    assert "file=docs/b.md,line=4::" in done.stderr
