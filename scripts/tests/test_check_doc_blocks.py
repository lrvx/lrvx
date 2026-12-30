"""check_doc_blocks.py runs what the pages say, and goes red when it fails.

The pages here run against a stand-in for `lrvx` and `numpy`: the job that
starts these tests has neither. The stand-in's `lrvx.log()` writes to a file
outside the folder of the page, so a test sees which code ran and in what order.
"""
from __future__ import annotations

import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Dict, List, NamedTuple

import pytest

SCRIPTS = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(SCRIPTS))

import check_doc_blocks as gate  # noqa: E402

LRVX = '''
import os

class SymbolRegistry:
    pass

def log(*what):
    with open(os.environ["PAGE_LOG"], "a") as out:
        out.write(" ".join(map(str, what)) + "\\n")
'''
NUMPY = "def zeros(n):\n    return [0.0] * n\n"


class Failure(NamedTuple):
    page: str
    line: int
    message: str
    trace: str


def _write(path: Path, text: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")


def _py(*lines: str) -> str:
    return "\n".join(["```python", *lines, "```", ""])


def _env(root: Path) -> Dict[str, str]:
    """No lrvx of the machine, and no temporary file outside the test's folder."""
    env = {k: v for k, v in os.environ.items() if k != "PYTHONPATH"}
    env.update(PAGE_LOG=str(root / "log"), TMPDIR=str(root / "tmp"))
    (root / "tmp").mkdir(exist_ok=True)
    (root / "log").touch()
    return env


class Docs:
    """A docs folder with its setup files."""

    def __init__(self, root: Path) -> None:
        self.root, self.docs, self.setups = root, root / "docs", root / "doc_blocks"
        self.docs.mkdir()
        self.setups.mkdir()
        _write(root / "packages" / "lrvx" / "__init__.py", LRVX)
        _write(root / "packages" / "numpy.py", NUMPY)
        self.env = {**_env(root), "PYTHONPATH": str(root / "packages")}

    def page(self, name: str, *text: str) -> None:
        _write(self.docs / name, "\n".join(text))

    def setup(self, name: str, *lines: str) -> None:
        _write(self.setups / name, "\n".join(lines) + "\n")

    def run(self, *only: str):
        return gate.check(self.docs, self.setups, self.env, list(only) or None)

    def ran(self, *only: str) -> int:
        """Runs the pages, which must be green; returns the number of blocks."""
        failures, _, blocks = self.run(*only)
        assert failures == []
        return blocks

    def failures(self) -> List[Failure]:
        out = []
        for text in self.run()[0]:
            first, _, trace = text.partition("\n")
            m = re.fullmatch(r"::error file=docs/(.+?),line=(\d+)::(.*)", first)
            assert m, text
            out.append(Failure(m.group(1), int(m.group(2)), m.group(3), trace))
        return out

    def failure(self) -> Failure:
        failures = self.failures()
        assert len(failures) == 1, failures
        return failures[0]

    def problem(self) -> str:
        """The one failure that belongs to no line of a page."""
        failures = self.run()[0]
        assert len(failures) == 1, failures
        assert failures[0].startswith("::error::")
        return failures[0]

    @property
    def log(self) -> List[str]:
        return (self.root / "log").read_text().splitlines()


@pytest.fixture
def docs(tmp_path: Path, monkeypatch) -> Docs:
    docs = Docs(tmp_path)
    monkeypatch.setattr(tempfile, "tempdir", str(tmp_path / "tmp"))
    return docs


# --------------------------------------------------------------------------
# What runs, and where
# --------------------------------------------------------------------------

def test_blocks_run_from_top_to_bottom_in_one_namespace(docs):
    docs.page("a.md", "# A", _py("x = [1]", "lrvx.log('first')"), "Then:",
              _py("x.append(2)", "def show():", "    lrvx.log(x)"), _py("show()"))
    assert docs.run() == ([], 1, 3)
    assert docs.log == ["first", "[1, 2]"]


def test_lrvx_and_np_are_imported_beforehand(docs):
    docs.page("a.md", _py("lrvx.log(np.zeros(2))"))
    assert docs.ran() == 1
    assert docs.log == ["[0.0, 0.0]"]


def test_a_block_that_checks_for_main(docs):
    docs.page("a.md", _py("if __name__ == '__main__':", "    lrvx.log('main')"))
    docs.ran()
    assert docs.log == ["main"]


def test_only_the_python_blocks_run(docs):
    docs.page("a.md", "```bash", "lrvx.log('bash')", "```",
              "```", "lrvx.log('none')", "```",
              "```py", "lrvx.log('py')", "```",
              _py('--8<-- "examples/a.py"'))
    assert docs.ran() == 1
    assert docs.log == ["py"]


def test_a_block_in_a_content_tab_runs(docs):
    docs.page("a.md", '=== "Python"', "", "    ```python", "    for i in range(2):",
              "        lrvx.log(i)", "    ```", "", '=== "C++"', "",
              "    ```cpp", "    int x;", "    ```")
    assert docs.ran() == 1
    assert docs.log == ["0", "1"]


def test_annotations_of_a_setup_file(docs):
    docs.setup("a.py", "def f(x: int): ...", "lrvx.log(f.__annotations__['x'] is int)")
    docs.page("a.md", _py("pass"))
    docs.ran()
    assert docs.log == ["True"]


def test_annotations_are_evaluated_as_the_reader_would_see_them(docs):
    """The gate's own `from __future__ import annotations` must not reach the
    page: with it, a type the page forgot to import raises nothing."""
    docs.page("a.md", _py("def f(x: int): ...", "lrvx.log(f.__annotations__['x'] is int)"))
    docs.ran()
    assert docs.log == ["True"]


def test_a_page_may_postpone_its_annotations(docs):
    docs.page("a.md", _py("from __future__ import annotations",
                          "def f(x: Later): ...", "lrvx.log(f.__annotations__['x'])"))
    docs.ran()
    assert docs.log == ["Later"]


def test_each_page_has_a_process_and_an_empty_folder_of_its_own(docs):
    body = _py("import os, sys",
               "assert 'mark' not in globals() and not hasattr(sys, 'mark')",
               "assert os.listdir('.') == []",
               "mark = sys.mark = 1",
               "open('mine.txt', 'w').close()",
               "lrvx.log(os.getpid(), os.getcwd())")
    docs.page("a.md", body)
    docs.page("deep/b.md", body, _py("assert os.listdir('.') == ['mine.txt']"))
    assert docs.run() == ([], 2, 3)
    pids, folders = zip(*(line.split(" ", 1) for line in docs.log))
    assert len({*pids, str(os.getpid())}) == 3
    assert len({*folders, os.getcwd()}) == 3
    assert not any(Path(folder).exists() for folder in folders)
    assert list((docs.root / "tmp").iterdir()) == []


@pytest.mark.parametrize("call", [
    "socket.create_connection(('127.0.0.1', 9), 1)",
    "socket.socket().connect(('127.0.0.1', 9))",
    "socket.socket().connect_ex(('127.0.0.1', 9))",
    "socket.getaddrinfo('127.0.0.1', 9)",
    "urllib.request.urlopen('http://127.0.0.1:9/', timeout=1)",
    "socket.gethostbyname('127.0.0.1')",
    "socket.gethostbyaddr('127.0.0.1')",
    "socket.getnameinfo(('127.0.0.1', 9), 0)",
    "socket.socket(type=socket.SOCK_DGRAM).sendto(b'x', ('127.0.0.1', 9))",
    "socket.socket(type=socket.SOCK_DGRAM).sendmsg([b'x'], [], 0, ('127.0.0.1', 9))",
])
def test_the_network_is_off(docs, call):
    docs.page("a.md", _py("import socket, urllib.request", call))
    failure = docs.failure()
    assert "network" in failure.message
    assert failure.line == 3


def test_the_network_is_off_for_a_setup_file(docs):
    docs.page("a.md", _py("pass"))
    docs.setup("a.py", "import socket", "socket.create_connection(('127.0.0.1', 9), 1)")
    assert "network" in docs.failure().message


# --------------------------------------------------------------------------
# Failures of a page
# --------------------------------------------------------------------------

def test_an_error_has_the_line_of_the_page(docs):
    docs.page("deep/a.md", "# A", "", _py("x = 1", "", "x.missing"), _py("lrvx.log('on')"))
    failure = docs.failure()
    assert failure[:2] == ("deep/a.md", 6)
    assert "AttributeError" in failure.message and "missing" in failure.message
    assert "x.missing" in failure.trace
    assert "check_doc_blocks.py" not in failure.trace
    assert docs.log == []


def test_an_error_in_a_content_tab_has_the_line_of_the_page(docs):
    docs.page("a.md", '=== "Python"', "", "    ```python", "    x = 1",
              "    x.missing", "    ```")
    assert docs.failure().line == 5


def test_an_error_inside_a_function_of_an_earlier_block(docs):
    """The line is that of the call, and the trace leads to the function."""
    docs.page("a.md", _py("def f():", "    raise ValueError('inside')"), _py("", "f()"))
    failure = docs.failure()
    assert failure.line == 8
    assert "inside" in failure.message
    assert "line 3" in failure.trace


def test_a_syntax_error_has_the_line_of_the_page(docs):
    docs.page("a.md", "Text.", _py("x = 1", "y = = 2"))
    failure = docs.failure()
    assert failure.line == 4
    assert "SyntaxError" in failure.message


@pytest.mark.parametrize("end", ["raise SystemExit(0)", "import os; os._exit(0)"])
def test_a_block_that_ends_the_process_is_a_failure(docs, end):
    """Otherwise the blocks below it are never looked at."""
    docs.page("a.md", _py(end), _py("never_defined"))
    assert docs.failure().page == "a.md"


def test_an_exit_has_the_line_of_the_page(docs):
    docs.page("a.md", "Text.", _py("import sys", "sys.exit(0)"))
    failure = docs.failure()
    assert failure.line == 4 and "SystemExit" in failure.message


def test_every_broken_page_is_reported(docs):
    docs.page("a.md", _py("a_missing"))
    docs.page("b.md", _py("lrvx.log('b')"))
    docs.page("c.md", _py("c_missing"))
    failures, pages, blocks = docs.run()
    assert len(failures) == 2 and "a_missing" in failures[0] and "c_missing" in failures[1]
    assert (pages, blocks) == (3, 1)
    assert docs.log == ["b"]


@pytest.mark.skipif(sys.platform == "win32", reason="no Unix sockets")
def test_a_unix_socket_is_not_the_network(docs):
    """multiprocessing talks to its own processes over one."""
    docs.page("a.md", _py(
        "import socket",
        "try:",
        "    socket.socket(socket.AF_UNIX).connect('nobody-listens')",
        "except OSError:",
        "    lrvx.log('tried')"))
    docs.ran()
    assert docs.log == ["tried"]


def test_output_that_is_not_text(docs):
    docs.page("a.md", _py("import sys", "sys.stdout.buffer.write(bytes([255]))"))
    docs.page("b.md", _py("missing"))
    assert docs.failure().page == "b.md"


def test_a_page_that_does_not_end(docs, monkeypatch):
    monkeypatch.setattr(gate, "TIMEOUT_S", 0.5)
    docs.page("a.md", _py("import time", "time.sleep(4)"))
    failure = docs.failure()
    assert failure.page == "a.md"
    assert "0.5 s" in failure.message


# --------------------------------------------------------------------------
# Setup files
# --------------------------------------------------------------------------

def test_a_setup_file_runs_first_and_after_the_common_one(docs):
    docs.setup("_common.py", "lrvx.log('common', np.zeros(1))", "def given(): return 7")
    docs.setup("how-to__deep__a.py", "lrvx.log('own')", "bars = given()")
    docs.page("how-to/deep/a.md", _py("lrvx.log('page', bars, given())"))
    docs.ran()
    assert docs.log == ["common [0.0]", "own", "page 7 7"]


def test_a_setup_file_is_for_its_own_page_only(docs):
    docs.setup("_common.py", "given = 1")
    docs.setup("a.py", "bars = 1")
    docs.page("a.md", _py("lrvx.log(bars, given)"))
    docs.page("b.md", _py("lrvx.log('bars' in globals(), given)"))
    docs.ran()
    assert sorted(docs.log) == ["1 1", "False 1"]


@pytest.mark.parametrize("name", ["_common.py", "a.py"])
@pytest.mark.parametrize("bad, error", [
    ("no_such_name", "NameError"), ("y = = 1", "SyntaxError")])
def test_an_error_in_a_setup_file_names_the_file_and_the_line(docs, name, bad, error):
    docs.setup(name, "x = 1", "", bad)
    docs.page("a.md", _py("lrvx.log('ran')"))
    failure = docs.failure()
    assert failure.page == "a.md"
    assert error in failure.message
    assert re.search(rf'{re.escape(name)}", line 3\b', failure.trace), failure.trace
    assert bad in failure.trace
    assert docs.log == []


@pytest.mark.parametrize("name", ["gone.py", "how-to__gone.py", "a.b.py"])
def test_a_setup_file_without_a_page(docs, name):
    docs.page("a.md", _py("pass"))
    docs.setup(name, "x = 1")
    assert name in docs.problem()


def test_a_setup_file_of_a_page_without_python_code(docs):
    docs.page("a.md", _py('--8<-- "examples/a.py"'), "```bash", "ls", "```")
    docs.setup("a.py", "x = 1")
    assert "a.py" in docs.problem()


def test_a_helper_file_needs_no_page(docs):
    docs.page("a.md", _py("pass"))
    docs.setup("_more.py", "x = 1")
    assert docs.ran() == 1


# --------------------------------------------------------------------------
# SUBST
# --------------------------------------------------------------------------

def test_subst_replaces_text_in_every_block(docs):
    docs.setup("a.py", "SUBST = {'/data/tapes': 'here', 'BIG': '3'}")
    docs.page("a.md", _py("lrvx.log('/data/tapes/x', BIG)"), _py("lrvx.log('/data/tapes')"))
    assert docs.ran() == 2
    assert docs.log == ["here/x 3", "here"]


def test_subst_with_text_that_is_not_on_the_page(docs):
    docs.setup("a.py", "SUBST = {'/data/tapes': 'here'}")
    docs.page("a.md", "Not in a block: /data/tapes", _py("pass"))
    failure = docs.failure()
    assert "SUBST" in failure.message and "/data/tapes" in failure.message


def test_the_other_entries_name_a_line_as_it_is_on_the_page(docs):
    docs.setup("a.py", "SUBST = {'/data': '/tmp'}",
               "RAISES = {\"raise ValueError('/data')\": ValueError}")
    docs.page("a.md", _py("raise ValueError('/data')", "lrvx.log('on')"))
    docs.ran()
    assert docs.log == ["on"]


def test_subst_with_fewer_lines(docs):
    docs.setup("a.py", "SUBST = {'connect(\\n    url)': 'x = 1'}",
               "RAISES = {\"int('x')\": ValueError}")
    docs.page("a.md", _py("connect(", "    url)", "int('x')", "missing"))
    failure = docs.failure()
    assert "missing" in failure.message
    assert failure.line == 5


@pytest.mark.parametrize("new, line", [
    ("missing\\nx = 1", 2), ("x = 1\\nmissing", 3), ("x = 1\\ny = 2\\nmissing", 3)])
def test_subst_of_a_statement_on_two_lines(docs, new, line):
    docs.setup("a.py", f"SUBST = {{'connect(\\n    url)': '{new}'}}")
    docs.page("a.md", _py("connect(", "    url)"))
    assert docs.failure().line == line


def test_subst_replaces_every_occurrence_once(docs):
    docs.setup("a.py", "def load(): lrvx.log('load')",
               "SUBST = {'load()': 'lrvx.log(1)\\nload()'}")
    docs.page("a.md", _py("load()", "load()", "missing"))
    assert docs.failure().line == 4
    assert docs.log == ["1", "load", "1", "load"]


def test_a_line_that_subst_lengthens_keeps_its_number(docs):
    docs.setup("a.py", "SUBST = {'prepare()': 'x = 1\\ny = 2'}")
    docs.page("a.md", _py("prepare(); missing"))
    assert docs.failure().line == 2


def test_subst_with_several_lines(docs):
    """What stands below the replaced line is still found, and still has the
    line number it has on the page."""
    docs.setup("a.py", "SUBST = {'prepare()': 'x = 1\\ny = 2'}",
               "RAISES = {\"int('x')\": ValueError}")
    docs.page("a.md", _py("prepare()", "int('x')", "missing"))
    failure = docs.failure()
    assert "missing" in failure.message
    assert failure.line == 4


# --------------------------------------------------------------------------
# RAISES
# --------------------------------------------------------------------------

def test_raises_lets_the_block_go_on(docs):
    docs.setup("a.py", "RAISES = {\"int('x')\": ValueError}")
    docs.page("a.md", _py("lrvx.log(1)", "int('x')", "lrvx.log(2)"), _py("lrvx.log(3)"))
    assert docs.ran() == 2
    assert docs.log == ["1", "2", "3"]


@pytest.mark.parametrize("key", ["with open('f', 'w') as out:", "int('x')", "out=out)"])
def test_raises_with_any_line_of_the_statement(docs, key):
    docs.setup("a.py", f"RAISES = {{{key!r}: ValueError}}")
    docs.page("a.md", _py("with open('f', 'w') as out:", "    int('x')",
                          "    dict(a=1,", "         out=out)", "lrvx.log('on')"))
    docs.ran()
    assert docs.log == ["on"]


def test_a_statement_that_does_not_raise(docs):
    docs.setup("a.py", "RAISES = {\"int('1')\": ValueError}")
    docs.page("a.md", "Text.", _py("x = 1", "int('1')"))
    failure = docs.failure()
    assert "line 4 did not raise ValueError" in failure.message


def test_a_statement_that_raises_another_error(docs):
    docs.setup("a.py", "RAISES = {'{}[1]': ValueError}")
    docs.page("a.md", "Text.", _py("x = 1", "{}[1]"))
    failure = docs.failure()
    assert failure.line == 4
    assert "KeyError" in failure.message


def test_raises_is_only_for_its_own_statement(docs):
    docs.setup("a.py", "RAISES = {\"int('x')\": ValueError}")
    docs.page("a.md", _py("int('y')", "int('x')"))
    assert docs.failure().line == 2
    docs.page("a.md", _py("int('x')", "int('y')"))
    assert docs.failure().line == 3


def test_raises_is_only_for_its_own_block(docs):
    """The same line number in another block is another statement."""
    docs.setup("a.py", "RAISES = {\"int('x')\": ValueError}")
    docs.page("a.md", _py("int('x')"), _py("int('y')"))
    failure = docs.failure()
    assert failure.line == 6 and "'y'" in failure.message


@pytest.mark.parametrize("key, lines", [
    ("# This raises.", ["# This raises.", "x = 1"]),
    ("# This raises.", ["# This raises.", "int('x')"]),
    ("@staticmethod", ["@staticmethod", "def f(): ..."]),
])
def test_raises_with_a_line_that_no_statement_covers(docs, key, lines):
    """The entry is never looked at, so it has to be an error: either the line
    is a comment, or a decorated function has to begin at its decorator."""
    docs.setup("a.py", f"RAISES = {{{key!r}: ValueError}}")
    docs.page("a.md", _py(*lines))
    assert docs.failure().page == "a.md"


@pytest.mark.parametrize("entries", [
    "{\"int('x')\": ValueError, '{}[1]': KeyError}",
    "{'{}[1]': KeyError, \"int('x')\": ValueError}",
])
def test_two_entries_of_raises_for_one_statement(docs, entries):
    """The statement cannot raise both, whatever the order of the entries."""
    docs.setup("a.py", f"RAISES = {entries}")
    docs.page("a.md", _py("if True:", "    int('x')", "    {}[1]"))
    assert docs.failure().page == "a.md"


def test_the_line_of_a_statement_that_does_not_raise(docs):
    docs.setup("a.py", "RAISES = {'y = 2': ValueError}")
    docs.page("a.md", _py("x = 1", "y = 2"))
    assert docs.failure().line == 3


def test_raises_reaches_a_decorated_function_by_its_decorator(docs):
    docs.setup("a.py", "RAISES = {'@missing': NameError}")
    docs.page("a.md", _py("@missing", "def f(): ...", "lrvx.log('on')"))
    docs.ran()
    assert docs.log == ["on"]


# --------------------------------------------------------------------------
# AFTER
# --------------------------------------------------------------------------

def test_after_runs_between_its_block_and_the_next(docs):
    docs.setup("a.py", "def check():", "    lrvx.log('after', total)",
               "AFTER = {'total = 2': check}")
    docs.page("a.md", _py("lrvx.log('one')"),
              _py("if True:", "    total = 2", "lrvx.log('two')"),
              _py("total = 3", "lrvx.log('three')"))
    assert docs.ran() == 3
    assert docs.log == ["one", "two", "after 2", "three"]


def test_every_entry_of_after_runs(docs):
    docs.setup("a.py", "AFTER = {'x = 1': lambda: lrvx.log('x'), 'y = 2': lambda: lrvx.log('y')}")
    docs.page("a.md", _py("x = 1", "y = 2"))
    docs.ran()
    assert sorted(docs.log) == ["x", "y"]


def test_an_error_in_after_has_the_block_and_the_line_of_the_setup_file(docs):
    docs.setup("a.py", "def check():", "    x = 1", "    assert traded, 'no trades'",
               "AFTER = {'traded = 0': check}")
    docs.page("a.md", _py("x = 0"), _py("traded = 0"), _py("lrvx.log('on')"))
    failure = docs.failure()
    assert failure.line == 6
    assert "no trades" in failure.message
    assert 'a.py", line 3' in failure.trace
    assert "check_doc_blocks.py" not in failure.trace
    assert docs.log == []


def test_an_error_of_the_page_that_after_finds_has_its_line(docs):
    docs.setup("a.py", "AFTER = {'def on_bar():': lambda: on_bar()}")
    docs.page("a.md", _py("def on_bar():", "    x = 1", "    x.missing"))
    failure = docs.failure()
    assert failure.line == 4 and "missing" in failure.message


# --------------------------------------------------------------------------
# SKIP
# --------------------------------------------------------------------------

def test_skip_leaves_out_one_block(docs):
    docs.setup("a.py", "SKIP = {'import ccxt': 'not installed in CI'}")
    docs.page("a.md", _py("lrvx.log(1)"),
              _py("lrvx.log(2)", "if True:", "    import ccxt"), _py("lrvx.log(3)"))
    assert docs.ran() == 2
    assert docs.log == ["1", "3"]


def test_skip_needs_a_reason(docs):
    docs.setup("a.py", "SKIP = {'import ccxt': ''}")
    docs.page("a.md", _py("import ccxt"))
    assert "no reason" in docs.failure().message


@pytest.mark.parametrize("entry", [
    "RAISES = {'y()': NameError}", "AFTER = {'y()': lambda: None}"])
def test_an_entry_for_a_skipped_block(docs, entry):
    """It would never be looked at."""
    docs.setup("a.py", "SKIP = {'x()': 'needs an exchange'}", entry)
    docs.page("a.md", _py("x()", "y()"), _py("lrvx.log('on')"))
    assert "SKIP" in docs.failure().message


# --------------------------------------------------------------------------
# RAISES, AFTER and SKIP name a line of exactly one block
# --------------------------------------------------------------------------

ENTRIES = {"RAISES": "ValueError", "AFTER": "lambda: lrvx.log('after')", "SKIP": "'why'"}


@pytest.mark.parametrize("kind", ENTRIES)
@pytest.mark.parametrize("blocks", [
    [["y = 1"]],                            # nowhere
    [["x = 12"], ["y = 1"]],                # only as a part of a line
    [["x = 1"], ["x = 1"]],                 # in two blocks
])
def test_an_entry_that_is_not_in_one_block(docs, kind, blocks):
    docs.setup("a.py", f"{kind} = {{'x = 1': {ENTRIES[kind]}}}")
    docs.page("a.md", *(_py(*lines, "lrvx.log('ran')") for lines in blocks))
    failure = docs.failure()
    assert kind in failure.message and "x = 1" in failure.message
    assert docs.log == []


def test_an_entry_may_be_twice_in_its_block(docs):
    docs.setup("a.py", "AFTER = {'x = 1': lambda: lrvx.log('after')}")
    docs.page("a.md", _py("x = 1", "x = 1"))
    docs.ran()
    assert docs.log == ["after"]


# --------------------------------------------------------------------------
# not_run.txt
# --------------------------------------------------------------------------

def test_a_page_in_not_run_does_not_run(docs):
    docs.setup("not_run.txt", "# a comment", "", "how-to/a.md  # needs an exchange")
    docs.page("how-to/a.md", _py("lrvx.log('a')", "missing"))
    docs.page("b.md", _py("lrvx.log('b')"))
    assert docs.run() == ([], 1, 1)
    assert docs.log == ["b"]


@pytest.mark.parametrize("entry, other", [
    ("gone.md  # needs an exchange", None),
    ("a.md", None),
    ("a.md  #  ", None),
    ("text.md  # needs an exchange", None),
    ("a.md  # needs an exchange", "a.py"),
])
def test_a_wrong_entry_in_not_run(docs, entry, other):
    """No such page; no reason; a page without code; a page with a setup file."""
    docs.page("a.md", _py("pass"))
    docs.page("text.md", "Only text.", _py('--8<-- "examples/a.py"'))
    docs.setup("not_run.txt", entry)
    if other:
        docs.setup(other, "x = 1")
    problem = docs.problem()
    assert entry.split()[0] in problem and "not_run.txt" in problem


def test_every_named_page_is_looked_for(docs):
    docs.page("a.md", _py("pass"))
    failures, pages, _ = docs.run("a.md", "gone.md")
    assert pages == 1
    assert len(failures) == 1 and "gone.md" in failures[0]


def test_a_named_page_that_is_in_not_run(docs):
    """Without this the answer is "0 pages" and success."""
    docs.setup("not_run.txt", "a.md  # needs an exchange")
    docs.page("a.md", _py("pass"))
    failures, pages, _ = docs.run("a.md")
    assert pages == 0
    assert len(failures) == 1 and "needs an exchange" in failures[0]


# --------------------------------------------------------------------------
# The script
# --------------------------------------------------------------------------

@pytest.fixture
def repo(tmp_path: Path) -> Path:
    """A repository with a built stand-in, one good page and one with an error."""
    (tmp_path / "scripts" / "doc_blocks").mkdir(parents=True)
    for name in ("check_doc_blocks.py", "check_doc_examples.py", "doc_markdown.py"):
        shutil.copy2(SCRIPTS / name, tmp_path / "scripts")
    _write(tmp_path / "build" / "python" / "lrvx" / "__init__.py", LRVX)
    _write(tmp_path / "build" / "python" / "numpy.py", NUMPY)
    _write(tmp_path / "docs" / "how-to" / "good.md", _py("lrvx.log('good')") * 2)
    _write(tmp_path / "docs" / "bad.md", _py("lrvx.log('bad')", "missing"))
    return tmp_path


def _gate(repo: Path, *args: str) -> subprocess.CompletedProcess:
    return subprocess.run([sys.executable, str(repo / "scripts/check_doc_blocks.py"), *args],
                          cwd=repo, env=_env(repo), capture_output=True, text=True)


def _log(repo: Path) -> List[str]:
    return (repo / "log").read_text().splitlines()


def test_all_pages_by_default(repo):
    done = _gate(repo)
    assert done.returncode == 1
    assert "::error file=docs/bad.md,line=3::NameError" in done.stderr
    assert "2 pages, 2 Python blocks ran, 1 failure(s)" in done.stdout
    assert sorted(_log(repo)) == ["bad", "good", "good"]


def test_the_exit_code_of_a_clean_repository(repo):
    (repo / "docs" / "bad.md").unlink()
    done = _gate(repo, "--require-runtime")
    assert done.returncode == 0, done.stderr
    assert done.stderr == ""
    assert "1 pages, 2 Python blocks ran, 0 failure(s)" in done.stdout


def test_only_the_pages_that_are_named(repo):
    done = _gate(repo, "how-to/good.md")
    assert done.returncode == 0, done.stderr
    assert _log(repo) == ["good", "good"]
    assert _gate(repo, "how-to/good.md", "bad.md").returncode == 1


@pytest.mark.parametrize("page", ["how-to/gone.md", "docs/how-to/good.md"])
def test_a_named_page_that_does_not_exist(repo, page):
    """A typing error must not look like a page that passes."""
    done = _gate(repo, page)
    assert done.returncode != 0, done.stdout


def test_a_mistake_in_not_run_is_an_exit_code_too(repo):
    _write(repo / "scripts" / "doc_blocks" / "not_run.txt", "bad.md\n")
    done = _gate(repo, "how-to/good.md")
    assert done.returncode == 1
    assert "bad.md" in done.stderr


@pytest.mark.parametrize("package", [
    "raise ImportError('not built')\n",
    "def __getattr__(name):\n    raise ImportError('not built')\n",     # a source tree
])
def test_without_the_compiled_module(repo, package):
    _write(repo / "build" / "python" / "lrvx" / "__init__.py", package)
    done = _gate(repo)
    assert done.returncode == 0, done.stderr
    assert "::notice::" in done.stdout and "did not run" in done.stdout
    required = _gate(repo, "--require-runtime")
    assert required.returncode == 1
    assert "::error::" in required.stdout + required.stderr
    assert _log(repo) == []
