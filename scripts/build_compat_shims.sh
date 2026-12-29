#!/usr/bin/env bash
# Build the deprecated flox-py compatibility package, an sdist and a wheel,
# into <outdir>. Nothing is uploaded; publishing it is a separate, deliberate
# step.
#
# Usage: scripts/build_compat_shims.sh <outdir>
#
# The shim pins the exact lrvx version this tree builds, and the script
# refuses to build when the pin has drifted from the version in pyproject.toml.
#
# `python -m build` runs from a scratch directory: started from the
# repository root, the build/ tree there shadows the `build` module.
set -euo pipefail

if [[ $# -ne 1 ]]; then
  echo "usage: $0 <outdir>" >&2
  exit 2
fi

repo_root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
# Absolute, so a relative $PYTHON still resolves after the cd below.
py="$("${PYTHON:-python3}" -c 'import sys; print(sys.executable)')"
mkdir -p "$1"
outdir="$(cd -- "$1" && pwd)"

version_of() { sed -n 's/^version = "\(.*\)"$/\1/p' "$1" | head -1; }

shim="$repo_root/compat/flox-py"
version="$(version_of "$repo_root/pyproject.toml")"
if ! grep -q "\"lrvx==$version\"" "$shim/pyproject.toml"; then
  echo "::error::$shim/pyproject.toml must depend on lrvx==$version, the version this tree builds" >&2
  exit 1
fi

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"

if ! "$py" -c "import build" 2>/dev/null; then
  "$py" -m venv "$work/venv"
  "$work/venv/bin/python" -m pip install --quiet build
  py="$work/venv/bin/python"
fi

"$py" -m build --outdir "$outdir" "$shim"

ls -1 "$outdir"
