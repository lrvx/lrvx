"""scaffold_strategy — return a starter strategy that compiles + validates.

The output is the rendered template content (not a file path). Templates
live in ``mcp/lrvx_mcp/data/templates/strategy/<lang>/<kind>.tmpl`` and
are rendered with ``string.Template``. Only the strategy class name is
substituted (``${name}``) — anything more is policy that should live in
a project scaffolder, not in an MCP tool.

Two CI tests are the template-rot gate that keeps the tool honest as
the surrounding APIs evolve. ``mcp/tests/test_polyglot_tools.py`` asserts
that the Python and Node results parse, and that the Python ones pass
``validate_strategy``. ``mcp/tests/test_scaffold_strategy.py`` runs the
Node and QuickJS ones and asserts that they open and close a position.
"""
from __future__ import annotations

import re
import string
from typing import Optional

from . import _data


SUPPORTED_LANGUAGES = ("python", "node", "codon", "quickjs")
SUPPORTED_KINDS = ("bar-driven", "trade-driven", "hybrid")
_VALID_NAME = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*$")

# Pointers the agent should follow after scaffolding. Surfaced both in
# the strategy template comments (so the rendered file carries them)
# and in the trailing "Next steps" section of this tool's response, so
# whether the agent reads its own generated file or the tool result, it
# learns where the canonical recording / backtest paths live.
NEXT_STEPS = (
    ('project layout',
     'where strategy / data / backtest live in a lrvx project'),
    ('record tape',
     'capture market data into a `.lrvx`, including historical backfill'),
    ('realistic backtest',
     'wire a venue-realistic backtest (fees + funding + liquidation + '
     'rate limits) in one call via `lrvx.VenueStack.binance_um_futures(...)`'),
    ('backtest',
     'drive the strategy off a recorded tape'),
)


def scaffold_strategy(language: Optional[str] = None,
                      kind: str = "bar-driven",
                      name: str = "MyStrategy") -> str:
    if language is None or language == "":
        return (
            "scaffold_strategy: `language` is required. "
            f"Supported: {', '.join(SUPPORTED_LANGUAGES)}. "
            "lrvx is polyglot — picking the binding for the user is wrong; "
            "ask which language they want before calling this tool."
        )
    if language not in SUPPORTED_LANGUAGES:
        return (
            f"scaffold_strategy: unsupported language {language!r}. "
            f"Supported: {', '.join(SUPPORTED_LANGUAGES)}."
        )
    if kind not in SUPPORTED_KINDS:
        return (
            f"scaffold_strategy: unsupported kind {kind!r}. "
            f"Supported: {', '.join(SUPPORTED_KINDS)}."
        )
    if not _VALID_NAME.match(name or ""):
        return (
            f"scaffold_strategy: name {name!r} is not a valid identifier. "
            f"Use a class-name-shaped string, e.g. 'EmaCrossStrategy'."
        )

    tmpl_path = _data.template_path(language, kind)
    if tmpl_path is None:
        return (
            f"scaffold_strategy: template "
            f"`templates/strategy/{language}/{kind}.tmpl` is not bundled. "
            f"This is a packaging bug — reinstall lrvx-mcp or report it."
        )

    raw = tmpl_path.read_text(encoding="utf-8")
    rendered = string.Template(raw).safe_substitute(name=name)

    fence_lang = {
        "node": "javascript",
        "quickjs": "javascript",
        "codon": "python",
    }.get(language, language)
    next_steps = "\n".join(
        f"- `docs_search(\"{q}\")` — {desc}"
        for q, desc in NEXT_STEPS
    )
    return (
        f"# scaffold_strategy: {language} / {kind} / `{name}`\n\n"
        f"```{fence_lang}\n{rendered.rstrip()}\n```\n\n"
        f"## Next steps\n\n{next_steps}\n"
    )
