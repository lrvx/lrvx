#!/usr/bin/env python3
"""Decide whether a pull request can change what the C++ jobs build or run.

Prints `cpp=true` or `cpp=false`, the form that $GITHUB_OUTPUT takes, and the
reason on stderr. It is false only when no changed file can alter what those
jobs find: documentation, and the Python, Node, Codon and QuickJS sources. The
few C++ tests that read a page or a data file under docs/ run in linux-gcc too,
which every pull request gets. Anything else is true: an unknown path, a push
to main, a git command that failed.

The checkout has to be the merge commit of the pull request with its parents
(actions/checkout with `fetch-depth: 2`).
"""
from __future__ import annotations

import os
import subprocess
import sys
from pathlib import PurePosixPath

LIGHT_DIRS = ("docs", "python", "node", "codon", "quickjs", "mcp")
LIGHT_FILES = {"mkdocs.yml", "tools/codegen/binding_parity.yaml"}

# Inside LIGHT_DIRS, but part of the C++ build: the QuickJS library embeds
# quickjs/lrvx, the venue's tests and its standalone mirror read docs/venue.
CPP_DIRS = ("quickjs/lrvx", "docs/venue")
CPP_SUFFIXES = {".c", ".cc", ".cmake", ".cpp", ".def", ".h", ".hpp", ".in", ".inl"}


def is_light(name: str) -> bool:
    path = PurePosixPath(name)
    if path.suffix in CPP_SUFFIXES or path.name == "CMakeLists.txt":
        return False
    if any(path.is_relative_to(d) for d in CPP_DIRS):
        return False
    if len(path.parts) == 1 and path.suffix == ".md":
        return True
    return name in LIGHT_FILES or path.parts[0] in LIGHT_DIRS


def changed_files() -> list[str]:
    def git(*args: str) -> str:
        return subprocess.run(["git", *args], check=True, capture_output=True, text=True).stdout

    git("rev-parse", "--verify", "HEAD^2")  # fails when HEAD is not a merge
    # --no-renames: a file moved out of the C++ tree counts at both paths.
    names = git("diff", "--name-only", "--no-renames", "-z", "HEAD^1", "HEAD")
    return [n for n in names.split("\0") if n]


def decide() -> tuple[bool, str]:
    event = os.environ.get("GITHUB_EVENT_NAME", "")
    if event != "pull_request":
        return True, f"the event is {event or 'unknown'}, not a pull request"
    try:
        files = changed_files()
    except (OSError, subprocess.CalledProcessError) as e:
        return True, f"cannot list the changed files: {e}"
    heavy = [f for f in files if not is_light(f)]
    if heavy:
        return True, f"{len(heavy)} of {len(files)} changed files can matter, such as {heavy[0]}"
    if not files:
        return True, "no changed files"
    return False, f"none of the {len(files)} changed files matters to the C++ jobs"


def main() -> int:
    cpp, why = decide()
    print(f"cpp={str(cpp).lower()}")
    print(f"C++ jobs {'run' if cpp else 'are skipped'}: {why}", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
