"""doc_markdown.py finds every fenced block of a page, wherever it is indented.

A block the parser misses is a block no documentation gate checks, and a wrong
line number sends the reader of an error to the wrong place.
"""
from __future__ import annotations

import shutil
import subprocess
import sys
from pathlib import Path

import pytest

SCRIPTS = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(SCRIPTS))

from doc_markdown import PYTHON, split_page  # noqa: E402


def _page(*lines: str) -> str:
    return "\n".join(lines) + "\n"


def _only(text: str):
    fences, _ = split_page(text)
    assert len(fences) == 1, fences
    return fences[0]


# --------------------------------------------------------------------------
# Where a block begins and ends
# --------------------------------------------------------------------------

def test_a_plain_fence_between_prose():
    fences, prose = split_page(_page(
        "# Title", "", "```python", "x = 1", "y = 2", "```", "after"))
    assert [(f.lang, f.start_line, f.lines) for f in fences] == [
        ("python", 4, ["x = 1", "y = 2"])]
    assert fences[0].text == "x = 1\ny = 2"
    assert prose == [(1, "# Title"), (2, ""), (7, "after")]


def test_an_empty_page_and_an_empty_block():
    assert split_page("") == ([], [])
    fence = _only(_page("```python", "```"))
    assert fence.lines == [] and fence.text == "" and not fence.is_include


def test_the_closing_fence_may_be_the_last_characters_of_the_page():
    fences, prose = split_page("```python\nx = 1\n```")
    assert [f.lines for f in fences] == [["x = 1"]]
    assert prose == []


def test_spaces_after_the_closing_fence():
    fences, prose = split_page(_page("```python", "x = 1", "```  ", "after"))
    assert [f.lines for f in fences] == [["x = 1"]]
    assert prose == [(4, "after")]


def test_a_tilde_fence():
    fence = _only(_page("~~~python", "x = 1", "~~~"))
    assert (fence.lang, fence.start_line, fence.lines) == ("python", 2, ["x = 1"])


@pytest.mark.parametrize("outer, inner", [("~~~", "```"), ("```", "~~~")])
def test_the_other_kind_of_fence_is_part_of_the_body(outer, inner):
    fences, prose = split_page(_page(
        outer + "text", inner, "x", inner, outer, "after"))
    assert [f.lines for f in fences] == [[inner, "x", inner]]
    assert prose == [(6, "after")]


def test_four_backticks_contain_a_block_of_three():
    fences, prose = split_page(_page(
        "````markdown", "```python", "x = 1", "```", "````", "after"))
    assert [(f.lang, f.start_line, f.lines) for f in fences] == [
        ("markdown", 2, ["```python", "x = 1", "```"])]
    assert prose == [(6, "after")]


def test_a_longer_fence_closes_a_shorter_one():
    fences, prose = split_page(_page("```python", "x = 1", "````", "after"))
    assert [f.lines for f in fences] == [["x = 1"]]
    assert prose == [(4, "after")]


def test_a_fence_with_a_language_does_not_close_a_block():
    fences, prose = split_page(_page("```text", "```python", "x", "```", "after"))
    assert [f.lines for f in fences] == [["```python", "x"]]
    assert prose == [(5, "after")]


def test_two_blocks_in_a_row():
    fences, prose = split_page(_page(
        "```python", "a", "```", "```bash", "b", "```"))
    assert [(f.lang, f.start_line, f.lines) for f in fences] == [
        ("python", 2, ["a"]), ("bash", 5, ["b"])]
    assert prose == []


def test_two_backticks_are_no_fence():
    fences, prose = split_page(_page("``python", "x", "``"))
    assert fences == [] and len(prose) == 3


def test_code_in_three_backticks_inside_a_line_opens_nothing():
    """Markdown allows no backtick after an opening fence of backticks."""
    fences, prose = split_page(_page(
        "```lrvx run``` starts it.", "", "```python", "x = 1", "```", "after"))
    assert [(f.lang, f.lines) for f in fences] == [("python", ["x = 1"])]
    assert prose == [(1, "```lrvx run``` starts it."), (2, ""), (6, "after")]


def test_an_unclosed_block_does_not_vanish():
    """It goes on to the end of the page, as on the site. In neither list, every
    gate would pass a page whose code nobody has looked at."""
    fences, prose = split_page(_page("before", "```python", "lrvx.nope()"))
    assert prose == [(1, "before")]
    assert [(f.lang, f.start_line, f.lines) for f in fences] == [
        ("python", 3, ["lrvx.nope()"])]


# --------------------------------------------------------------------------
# The language
# --------------------------------------------------------------------------

@pytest.mark.parametrize("opening, lang", [
    ("```", ""),
    ("```python", "python"),
    ("```Python", "python"),
    ("```c++", "c++"),
    ("```objective-c", "objective-c"),
    ('```python title="x.py"', "python"),
    ('```python hl_lines="1 2" linenums="1"', "python"),
    ("```python {.annotate}", "python"),
    ("``` python", "python"),
])
def test_the_language_of_a_fence(opening, lang):
    fence = _only(_page(opening, "x = 1", "```"))
    assert (fence.lang, fence.lines) == (lang, ["x = 1"])


def test_the_names_of_python():
    assert {"python", "py", "python3"} <= PYTHON
    assert not {"", "pycon", "text", "cpp"} & PYTHON


# --------------------------------------------------------------------------
# Blocks inside tabs and lists
# --------------------------------------------------------------------------

def test_a_block_in_a_content_tab():
    fences, prose = split_page(_page(
        '=== "Python"',
        "",
        "    ```python",
        "    for x in y:",
        "",
        "        print(x)",
        "    ```",
        "",
        '=== "C++"',
        "",
        "    ```cpp",
        "    int x;",
        "    ```",
    ))
    assert [(f.lang, f.start_line, f.lines) for f in fences] == [
        ("python", 4, ["for x in y:", "", "    print(x)"]),
        ("cpp", 12, ["int x;"])]
    assert prose == [(1, '=== "Python"'), (2, ""), (8, ""),
                     (9, '=== "C++"'), (10, "")]


def test_a_block_in_a_tab_inside_a_tab():
    fence = _only(_page(
        '=== "A"', '    === "B"', "        ```python", "        if x:",
        "            y()", "        ```"))
    assert (fence.start_line, fence.lines) == (4, ["if x:", "    y()"])


def test_a_block_in_a_list():
    fences, prose = split_page(_page(
        "1. First:", "", "   ```python", "   if x:", "       y()", "   ```", "2. Second"))
    assert [(f.start_line, f.lines) for f in fences] == [(4, ["if x:", "    y()"])]
    assert prose == [(1, "1. First:"), (2, ""), (7, "2. Second")]


def test_a_body_line_with_less_indent_than_the_fence():
    fence = _only(_page("    ```text", "  a", "b", "     c", "    ```"))
    assert fence.lines == ["a", "b", " c"]


def test_the_closing_fence_need_not_have_the_indent_of_the_opening_one():
    fences, prose = split_page(_page("   ```python", "   x = 1", "```", "after"))
    assert [f.lines for f in fences] == [["x = 1"]]
    assert prose == [(4, "after")]


def test_a_block_indented_with_tabs():
    fence = _only(_page("\t```python", "\tif x:", "\t\ty()", "\t```"))
    assert (fence.start_line, fence.lines) == (2, ["if x:", "\ty()"])


def test_a_fence_indented_with_a_tab_around_a_body_indented_with_spaces():
    assert _only(_page("\t```python", "    if x:", "        y()", "\t```")).lines == [
        "if x:", "    y()"]


def test_a_fence_indented_with_spaces_around_a_body_indented_with_tabs():
    """Markdown counts a tab as four spaces, so the page shows this correctly;
    the statement in the `if` must not lose its own indent."""
    text = _only(_page("    ```python", "\tif x:", "\t\ty()", "    ```")).text
    compile(text, "body", "exec")


# --------------------------------------------------------------------------
# Line numbers
# --------------------------------------------------------------------------

def test_every_line_is_in_one_place_with_its_own_number():
    text = _page(
        "# Title", "", "```python", "a", "b", "```", "text", "",
        "- item", "", "  ~~~bash", "  c", "", "  ~~~", "last")
    fences, prose = split_page(text)
    found = dict(prose)
    markers = []
    for fence in fences:
        for number, line in enumerate(fence.lines, fence.start_line):
            assert number not in found
            found[number] = line
        markers += [fence.start_line - 1, fence.start_line + len(fence.lines)]
    assert markers == [3, 6, 11, 14]
    lines = text.splitlines()
    assert sorted([*found, *markers]) == list(range(1, len(lines) + 1))
    for number, line in found.items():
        assert line == lines[number - 1].strip()


def test_windows_line_ends():
    fences, prose = split_page(
        'a\r\n\r\n    ```python\r\n    x = 1\r\n    --8<-- "f.py"\r\n    ```\r\nb\r\n')
    assert [(f.lang, f.start_line, f.lines) for f in fences] == [
        ("python", 4, ["x = 1", '--8<-- "f.py"'])]
    assert fences[0].is_include
    assert prose == [(1, "a"), (2, ""), (7, "b")]


# --------------------------------------------------------------------------
# Includes
# --------------------------------------------------------------------------

@pytest.mark.parametrize("body, include", [
    (['--8<-- "examples/a.py"'], True),
    (['  --8<--   "examples/a.py"  '], True),
    (["", '--8<-- "examples/a.py"'], True),
    (['--8<-- "examples/a.py:start:end"'], True),
    ([], False),
    (["x = 1"], False),
    (['# see --8<-- "examples/a.py"'], False),
    ([';--8<-- "examples/a.py"'], False),
    (['--8<-- "examples/a.py" and more'], False),
    (['--8<-- ""'], False),
    (["--8<--"], False),
])
def test_is_include(body, include):
    assert _only(_page("```python", *body, "```")).is_include is include


def test_an_include_in_a_content_tab():
    assert _only(_page('=== "P"', "", "    ```python",
                       '    --8<-- "examples/a.py"', "    ```")).is_include


# --------------------------------------------------------------------------
# The older gates that now use the parser: code in a content tab
# --------------------------------------------------------------------------

@pytest.fixture
def repo(tmp_path: Path) -> Path:
    """A repository with the gates, a Python surface of one class and no page."""
    (tmp_path / "scripts").mkdir()
    for name in ("doc_markdown", "check_doc_symbols", "check_doc_snippets",
                 "check_doc_cpp_examples"):
        shutil.copy2(SCRIPTS / f"{name}.py", tmp_path / "scripts")
    stub = tmp_path / "python" / "lrvx" / "_lrvx" / "__init__.pyi"
    stub.parent.mkdir(parents=True)
    stub.write_text("class Engine:\n    def run(self) -> None: ...\n")
    (stub.parents[1] / "__init__.pyi").write_text("from ._lrvx import Engine as Engine\n")
    (tmp_path / "docs").mkdir()
    return tmp_path


def _gate(repo: Path, name: str, *args: str) -> subprocess.CompletedProcess:
    return subprocess.run(
        [sys.executable, str(repo / "scripts" / f"{name}.py"), *args],
        cwd=repo, capture_output=True, text=True)


def test_symbols_in_a_content_tab(repo):
    page = repo / "docs" / "a.md"
    tab = _page('=== "Python"', "", "    ```python", "    e = lrvx.Engine()",
                "    e.run()", "    ```")
    page.write_text(tab)
    good = _gate(repo, "check_doc_symbols")
    assert good.returncode == 0, good.stderr

    page.write_text(tab.replace("e.run()", "lrvx.Missing()"))
    bad = _gate(repo, "check_doc_symbols")
    assert bad.returncode == 1
    assert "file=docs/a.md,line=5::" in bad.stderr
    assert "lrvx.Missing" in bad.stderr


def test_snippets_in_a_content_tab(repo):
    page = repo / "docs" / "a.md"
    page.write_text(_page('=== "Python"', "", "    ```python",
                          '    --8<-- "examples/a.py"', "    ```"))
    good = _gate(repo, "check_doc_snippets", "--min-includes", "1")
    assert good.returncode == 0, good.stderr

    page.write_text(_page('=== "Python"', "", "    ```python", "    x = 1", "    ```"))
    bad = _gate(repo, "check_doc_snippets")
    assert bad.returncode == 1
    assert "docs/a.md: 1 inline block(s)" in bad.stderr


def test_cpp_examples_in_a_content_tab(repo):
    (repo / "docs" / "a.md").write_text(_page(
        "```cpp", "int fragment;", "```", "",
        '=== "C++"', "", "    ```cpp", "    class Mine : public lrvx::Strategy",
        "    {", "    };", "    ```"))
    listed = _gate(repo, "check_doc_cpp_examples", "--list")
    assert listed.returncode == 0, listed.stderr
    assert listed.stdout.split() == ["docs/a.md:7"]
