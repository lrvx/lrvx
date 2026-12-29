#!/usr/bin/env bash
# Synchronise the project version across every artifact that publishes a version:
#   - root CMakeLists.txt   (lrvx C++ core)
#   - pyproject.toml        (lrvx PyPI package; at the root so the sdist
#                            can carry the C++ sources -- see the layout rule there)
#   - compat/flox-py        (the renamed package, which pins the lrvx version)
#
# Usage: scripts/set-version.sh <version>
#        scripts/set-version.sh 0.5.3
set -euo pipefail

VERSION="${1:-}"
if [[ -z "$VERSION" ]]; then
  echo "usage: $0 <version>  (e.g. 0.5.3)" >&2
  exit 1
fi

if [[ ! "$VERSION" =~ ^[0-9]+\.[0-9]+\.[0-9]+([.-][A-Za-z0-9.]+)?$ ]]; then
  echo "error: version '$VERSION' does not look like a SemVer string" >&2
  exit 1
fi

ROOT="$(cd "$(dirname "$0")/.." && pwd)"

# 1. Root CMakeLists.txt — `project(lrvx VERSION X.Y.Z LANGUAGES CXX C)`
#    Use Perl for cross-platform in-place edit (BSD sed and GNU sed disagree on -i).
perl -i -pe "s/^(project\(lrvx VERSION )[^ )]+/\${1}${VERSION}/" "$ROOT/CMakeLists.txt"

# 2. pyproject.toml — `version = "X.Y.Z"`
perl -i -pe "s/^(version = \")[^\"]+(\")/\${1}${VERSION}\${2}/" "$ROOT/pyproject.toml"

# 3. compat/flox-py — the shim pins the exact lrvx version this tree builds;
#    scripts/build_compat_shims.sh refuses to build when it drifts.
perl -i -pe "s/(\"lrvx==)[^\"]+(\")/\${1}${VERSION}\${2}/" "$ROOT/compat/flox-py/pyproject.toml"

echo "Set version to ${VERSION} in:"
echo "  CMakeLists.txt   ($(grep -E '^project\(lrvx VERSION' "$ROOT/CMakeLists.txt"))"
echo "  pyproject        ($(grep -E '^version = ' "$ROOT/pyproject.toml"))"
echo "  compat/flox-py   ($(grep -E 'lrvx==' "$ROOT/compat/flox-py/pyproject.toml"))"
