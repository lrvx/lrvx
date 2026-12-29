#!/usr/bin/env bash
# Rehearse, by hand, the install-and-import gate that python-wheels.yml runs
# before publishing. Takes an already-built Python wheel and/or an
# already-built Python sdist; this script builds neither -- it only proves
# that what would go to the registry actually installs and loads on this
# machine.
#
# --sdist is the slow one: it runs a real source build (cmake configures the
# whole project and compiles the core plus the extension), which is the only
# thing that can tell a self-contained sdist from one that merely looks
# populated.
#
# Usage:
#   scripts/check_published_package.sh --wheel PATH [--sdist PATH]
#   scripts/check_published_package.sh --sdist PATH
#
# At least one of --wheel / --sdist is required. Exit status is nonzero if any
# requested check fails.
set -euo pipefail

wheel_path=""
sdist_path=""

usage() {
  echo "usage: $0 [--wheel PATH] [--sdist PATH]" >&2
  exit 2
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --wheel)
      wheel_path="$2"
      shift 2
      ;;
    --sdist)
      sdist_path="$2"
      shift 2
      ;;
    -h|--help)
      usage
      ;;
    *)
      echo "unknown argument: $1" >&2
      usage
      ;;
  esac
done

if [[ -z "$wheel_path" && -z "$sdist_path" ]]; then
  usage
fi

fail=0

# The import smoke both Python checks run, kept in one place so the sdist
# path cannot drift into proving something weaker than the wheel path.
LRVX_PY_SMOKE='
import sys
import importlib.metadata
import lrvx
installed = importlib.metadata.version("lrvx")
assert getattr(lrvx, "__version__", None) == installed, (
    f"lrvx.__version__ is {getattr(lrvx, '__version__', None)!r}, "
    f"the installed distribution is {installed!r}")
reg = lrvx.SymbolRegistry()
sid = reg.add_symbol("bybit", "BTCUSDT", 0.01)
assert lrvx.SLIPPAGE_NONE == 0
assert sid is not None
print(sys.argv[1], "OK: import + SymbolRegistry.add_symbol() ->", sid)
'

check_wheel() {
  local wheel="$1"
  if [[ ! -f "$wheel" ]]; then
    echo "::error::wheel not found: $wheel" >&2
    return 1
  fi
  wheel="$(cd -- "$(dirname -- "$wheel")" && pwd)/$(basename -- "$wheel")"

  local work
  work=$(mktemp -d)
  trap 'rm -rf "$work"' RETURN

  local py="${PYTHON:-python3}"
  echo "[wheel-check] installing $(basename "$wheel") into a clean venv..."
  "$py" -m venv "$work/venv"
  "$work/venv/bin/pip" install --quiet "$wheel"

  echo "[wheel-check] importing lrvx and calling into the native extension..."
  # Run from a directory with no python/lrvx/ nearby so cwd resolution
  # cannot shadow the installed wheel with the source tree.
  if ! (cd /tmp && "$work/venv/bin/python" -c "$LRVX_PY_SMOKE" "[wheel-check]"); then
    echo "::error::wheel failed to import or call the native extension" >&2
    return 1
  fi
}

check_sdist() {
  local sdist="$1"
  if [[ ! -f "$sdist" ]]; then
    echo "::error::sdist not found: $sdist" >&2
    return 1
  fi
  sdist="$(cd -- "$(dirname -- "$sdist")" && pwd)/$(basename -- "$sdist")"

  local work
  work=$(mktemp -d)
  trap 'rm -rf "$work"' RETURN

  # Cheap structural check first. An sdist rooted below the C++ sources --
  # what a pyproject.toml under python/ produces -- looks like a normal
  # archive and only fails minutes later, deep inside a cmake configure
  # step, with nothing saying the archive was the problem. Name the missing
  # path instead.
  local members
  members=$(tar tzf "$sdist" | cut -d/ -f2- | sort -u)
  local missing=()
  local required
  for required in CMakeLists.txt cmake/ include/ src/ venue/ python/lrvx/; do
    if ! grep -q "^${required}" <<<"$members"; then
      missing+=("$required")
    fi
  done
  if [[ ${#missing[@]} -gt 0 ]]; then
    echo "::error::sdist does not carry the sources its own build configures: ${missing[*]}" >&2
    echo "the sdist root is the directory holding pyproject.toml; everything cmake reads has to live under it" >&2
    return 1
  fi

  local py="${PYTHON:-python3}"
  echo "[sdist-check] building and installing $(basename "$sdist") in a clean venv (this compiles the core; minutes)..."
  "$py" -m venv "$work/venv"
  if ! "$work/venv/bin/pip" install "$sdist"; then
    echo "::error::sdist failed to build or install from source" >&2
    return 1
  fi

  echo "[sdist-check] importing lrvx and calling into the native extension..."
  # Same reason as the wheel check: run from elsewhere so the source tree
  # cannot shadow what was installed.
  if ! (cd /tmp && "$work/venv/bin/python" -c "$LRVX_PY_SMOKE" "[sdist-check]"); then
    echo "::error::sdist installed but lrvx failed to import or call the native extension" >&2
    return 1
  fi
}

if [[ -n "$wheel_path" ]]; then
  if ! check_wheel "$wheel_path"; then
    fail=1
  fi
fi

if [[ -n "$sdist_path" ]]; then
  if ! check_sdist "$sdist_path"; then
    fail=1
  fi
fi

if [[ "$fail" -ne 0 ]]; then
  echo "::error::check_published_package.sh: one or more checks failed" >&2
  exit 1
fi

echo "check_published_package.sh: all requested checks passed"
