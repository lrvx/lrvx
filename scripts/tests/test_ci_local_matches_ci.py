"""scripts/ci-local.sh says it runs the same documentation checks as CI.

It listed them by hand and nothing compared the two lists, so nine checks
were added to CI and never to the script: a green local run still failed.
"""

from __future__ import annotations

import re
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
SCRIPT = re.compile(r"scripts/((?:check|gen|scan|sync)_\w+\.py)")


def docs_job() -> str:
    text = (REPO / ".github" / "workflows" / "ci.yml").read_text()
    body = text.split("\n  verify-docs-current:\n", 1)[1]
    return re.split(r"\n  [\w-]+:\n", body, maxsplit=1)[0]


def test_ci_local_runs_every_check_of_the_docs_job():
    in_ci = set(SCRIPT.findall(docs_job()))
    in_local = set(SCRIPT.findall((REPO / "scripts" / "ci-local.sh").read_text()))
    assert len(in_ci) > 20, "the docs job was not found or not read in full"
    assert in_ci - in_local == set()
