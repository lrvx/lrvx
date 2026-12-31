#!/usr/bin/env python3
"""Delete the compiler caches that a newer one has replaced.

A run on main saves a new cache for every job, under a key that ends in the
run id, and a job restores the newest cache with its prefix. The older ones are
never read again, but they count towards the limit of the repository: three
runs on main fill it, and GitHub then evicts what was used least recently,
which is what the nightly jobs saved.

Runs in .github/workflows/drop-old-caches.yml. With --dry-run it only prints
what it would delete.
"""
from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys

# <prefix><hashFiles(...)>-<run id>. A job restores by the prefix alone, so the
# hash does not matter. A key of another form is one that a job restores as it
# is, such as the vcpkg archives.
RUN_KEY = re.compile(r"(?P<prefix>.+-)[0-9a-f]{64}-[0-9]+")


def replaced(caches: list[dict]) -> list[dict]:
    """The caches that no job can restore any more, the newest first."""
    # A cache saved while the pages are being read can put one on two of them.
    by_id = {c["id"]: c for c in caches}
    seen = set()
    old = []
    for cache in sorted(by_id.values(), key=lambda c: c["created_at"], reverse=True):
        match = RUN_KEY.fullmatch(cache["key"])
        if match is None:
            continue
        # GitHub looks for a cache on one branch and among those of one version,
        # which is a hash of the cached path and the compression.
        slot = (cache["ref"], cache["version"], match["prefix"])
        if slot in seen:
            old.append(cache)
        seen.add(slot)
    return old


def gh(*args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(["gh", "api", *args], capture_output=True, text=True)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("repo", help="owner/name")
    parser.add_argument("--dry-run", action="store_true")
    args = parser.parse_args()

    api = f"repos/{args.repo}/actions/caches"
    listed = gh("--paginate", f"{api}?per_page=100", "--jq", ".actions_caches[]")
    if listed.returncode != 0:
        print(f"::error::cannot list the caches: {listed.stderr.strip()}")
        return 1
    caches = [json.loads(line) for line in listed.stdout.splitlines()]

    failed = 0
    freed = 0
    for cache in replaced(caches):
        what = f"{cache['key']} ({cache['size_in_bytes'] / 1e6:.0f} MB)"
        if not args.dry_run:
            deleted = gh("-X", "DELETE", f"{api}/{cache['id']}")
            # GitHub may have evicted it since the list was read.
            if deleted.returncode != 0 and "HTTP 404" not in deleted.stderr:
                print(f"::error::cannot delete {what}: {deleted.stderr.strip()}")
                failed += 1
                continue
        freed += cache["size_in_bytes"]
        print(f"{'would delete' if args.dry_run else 'deleted'} {what}")
    total = sum(c["size_in_bytes"] for c in caches)
    print(f"{freed / 1e9:.1f} of {total / 1e9:.1f} GB")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
