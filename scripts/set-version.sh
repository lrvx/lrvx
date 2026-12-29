#!/usr/bin/env bash
# Synchronise the project version across every artifact that publishes a version:
#   - root CMakeLists.txt   (lrvx C++ core)
#   - pyproject.toml        (lrvx PyPI package; at the root so the sdist
#                            can carry the C++ sources -- see the layout rule there)
#   - mcp/pyproject.toml    (lrvx-mcp PyPI package — its bundled data and docs
#                            index must track the lrvx version users install)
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

# 3. mcp/pyproject.toml — lrvx-mcp ships bundled docs / examples / symbol
#    snapshots of the lrvx surface. Lockstep version means an installed
#    `lrvx-mcp x.y.z` was built off the same source tree as the matching
#    `lrvx`, so bundled data can never describe a surface the user doesn't
#    have.
perl -i -pe "s/^(version = \")[^\"]+(\")/\${1}${VERSION}\${2}/" "$ROOT/mcp/pyproject.toml"
# The compatibility shims pin the exact lrvx / lrvx-mcp version this tree
# builds; scripts/build_compat_shims.sh refuses to build when they drift.
perl -i -pe "s/(\"lrvx==)[^\"]+(\")/\${1}${VERSION}\${2}/" "$ROOT/compat/flox-py/pyproject.toml"
perl -i -pe "s/(\"lrvx-mcp==)[^\"]+(\")/\${1}${VERSION}\${2}/" "$ROOT/compat/flox-mcp/pyproject.toml"

echo "Set version to ${VERSION} in:"
echo "  CMakeLists.txt   ($(grep -E '^project\(lrvx VERSION' "$ROOT/CMakeLists.txt"))"
echo "  pyproject        ($(grep -E '^version = ' "$ROOT/pyproject.toml"))"
echo "  mcp/pyproject    ($(grep -E '^version = ' "$ROOT/mcp/pyproject.toml"))"
echo "  compat/flox-py   ($(grep -E 'lrvx==' "$ROOT/compat/flox-py/pyproject.toml"))"
echo "  compat/flox-mcp  ($(grep -E 'lrvx-mcp==' "$ROOT/compat/flox-mcp/pyproject.toml"))"
