"""Fenced code blocks of a Markdown page, for the documentation gates.

One parser, so that no gate misses the code inside a content tab
(`=== "Python"`), which is indented by four spaces.
"""
from __future__ import annotations

import re
from dataclasses import dataclass
from typing import List, Tuple

# A fence can be longer than three characters so that a block can contain a
# fence (the doc-gates page shows a ```python block inside a ````markdown one).
# After backticks the rest of the line holds none: "```x``` is ..." is prose.
_FENCE_RE = re.compile(r"^(?P<indent>\s*)(?P<mark>`{3,}(?=[^`]*$)|~{3,})"
                       r"[ \t]*(?P<lang>[A-Za-z0-9_+-]*)")
_INCLUDE_RE = re.compile(r'^\s*--8<--\s+".+?"\s*$')

PYTHON = {"python", "py", "python3"}


@dataclass
class Fence:
    lang: str          # lower case, "" when the fence names none
    start_line: int    # line of the page that holds the first line of the body
    lines: List[str]   # body without the indent of the fence

    @property
    def text(self) -> str:
        return "\n".join(self.lines)

    @property
    def is_include(self) -> bool:
        """The body is a real file pulled in with `--8<--`."""
        return any(_INCLUDE_RE.match(line) for line in self.lines)


def _without_indent(line: str, indent: str) -> str:
    if line.startswith(indent):
        return line[len(indent):]
    # Markdown counts a tab as four spaces.
    code = line.lstrip()
    spaces = line[:len(line) - len(code)].expandtabs(4)
    return spaces[len(indent.expandtabs(4)):] + code


def split_page(text: str) -> Tuple[List[Fence], List[Tuple[int, str]]]:
    """The fenced blocks of a page and its other lines with their numbers.

    A block that is never closed goes on to the end of the page.
    """
    fences: List[Fence] = []
    prose: List[Tuple[int, str]] = []
    current = None
    mark = indent = ""
    for lineno, line in enumerate(text.splitlines(), 1):
        m = _FENCE_RE.match(line)
        if current is None:
            if m:
                current = Fence(m.group("lang").lower(), lineno + 1, [])
                fences.append(current)
                mark, indent = m.group("mark"), m.group("indent")
            else:
                prose.append((lineno, line))
        elif (m and line.strip() == m.group("mark")
                and m.group("mark")[0] == mark[0]
                and len(m.group("mark")) >= len(mark)):
            current = None
        else:
            current.lines.append(_without_indent(line, indent))
    return fences, prose
