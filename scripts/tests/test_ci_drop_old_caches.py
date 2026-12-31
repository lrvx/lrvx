"""ci_drop_old_caches.py deletes only what no job can restore any more.

A cache kept too long costs space. The newest one deleted makes the next build
of its job start from nothing, 25 minutes instead of 3.
"""
from __future__ import annotations

import itertools
import json
import os
import re
import subprocess
import sys
from pathlib import Path

import pytest
import yaml

REPO = Path(__file__).resolve().parents[2]
SCRIPT = REPO / "scripts" / "ci_drop_old_caches.py"
WORKFLOWS = REPO / ".github" / "workflows"
sys.path.insert(0, str(REPO / "scripts"))

import ci_drop_old_caches  # noqa: E402

GCC = "ccache-Linux-gcc14-linux-gcc-"
CLANG = "ccache-Linux-clang18-"


def _cache(number: int, prefix: str, minute: int, *, build: str = "a", ref: str = "refs/heads/main",
           version: str = "v1") -> dict:
    return {"id": number, "key": f"{prefix}{build * 64}-{52000000000 + number}", "ref": ref,
            "version": version, "created_at": f"2026-12-30T16:{minute:02}:00.123456Z",
            "size_in_bytes": 100_000_000}


def _ids(caches: list[dict]) -> list[int]:
    return [c["id"] for c in ci_drop_old_caches.replaced(caches)]


def test_the_newest_of_each_job_stays():
    assert _ids([_cache(1, GCC, 10), _cache(2, CLANG, 11), _cache(3, GCC, 30), _cache(4, GCC, 20),
                 _cache(5, CLANG, 5)]) == [4, 1, 5]


def test_a_change_of_the_build_files_does_not_start_a_new_line():
    assert _ids([_cache(1, GCC, 10, build="a"), _cache(2, GCC, 20, build="b")]) == [1]


def test_a_cache_that_another_branch_or_version_restores_stays():
    assert _ids([_cache(1, GCC, 10), _cache(2, GCC, 20, ref="refs/pull/7/merge"),
                 _cache(3, GCC, 30, version="v2")]) == []


def test_a_key_without_a_run_id_stays():
    fixed = [dict(_cache(n, GCC, n), key=key) for n, key in enumerate(
        ["vcpkg-msvc-c76c0664-lz4-x64-windows", "vcpkg-msvc-c76c0664-gtest-x64-windows",
         "setup-python-3.11", "setup-python-3.12"], start=1)]
    assert _ids(fixed) == []


def test_a_cache_listed_twice_does_not_replace_itself():
    assert _ids([_cache(1, GCC, 10), _cache(1, GCC, 10)]) == []


# The whole script, against a `gh` that answers from files.

FAKE_GH = """#!{python}
import json, pathlib, sys
here = pathlib.Path(__file__).parent
answers = json.loads((here / "answers.json").read_text())
with open(here / "calls", "a") as f:
    f.write(json.dumps(sys.argv[1:]) + "\\n")
name = sys.argv[4].rsplit("/", 1)[1] if "DELETE" in sys.argv else "list"
code, out, err = answers.get(name, [0, "", ""])
sys.stdout.write(out); sys.stderr.write(err); sys.exit(code)
"""


@pytest.fixture
def run(tmp_path):
    def go(caches: list[dict] | None, refused: dict[int, str] | None = None, *flags: str):
        answers = {str(n): [1, "", f"gh: {why}\n"] for n, why in (refused or {}).items()}
        answers["list"] = ([1, "", "gh: Bad credentials (HTTP 401)\n"] if caches is None else
                           [0, "".join(json.dumps(c) + "\n" for c in caches), ""])
        (tmp_path / "answers.json").write_text(json.dumps(answers))
        gh = tmp_path / "gh"
        gh.write_text(FAKE_GH.format(python=sys.executable))
        gh.chmod(0o755)
        r = subprocess.run([sys.executable, str(SCRIPT), "o/r", *flags],
                           env={**os.environ, "PATH": f"{tmp_path}{os.pathsep}{os.environ['PATH']}"},
                           capture_output=True, text=True)
        calls = [json.loads(line) for line in (tmp_path / "calls").read_text().splitlines()]
        assert "--paginate" in calls[0]
        assert all(c[:3] == ["api", "-X", "DELETE"] for c in calls[1:])
        return r.returncode, r.stdout, [c[3] for c in calls[1:]]
    return go


THREE = [_cache(1, GCC, 10), _cache(2, GCC, 20), _cache(3, GCC, 30)]
FIRST_TWO = ["repos/o/r/actions/caches/2", "repos/o/r/actions/caches/1"]


def test_it_deletes_by_id(run):
    code, out, deleted = run(THREE)
    assert (code, deleted) == (0, FIRST_TWO)
    assert out.splitlines()[-1] == "0.2 of 0.3 GB"


def test_dry_run_deletes_nothing(run):
    code, out, deleted = run(THREE, None, "--dry-run")
    assert (code, deleted) == (0, [])
    assert out.count("would delete") == 2


def test_one_that_github_evicted_meanwhile(run):
    assert run(THREE, {2: "Not Found (HTTP 404)"})[::2] == (0, FIRST_TWO)


def test_a_refusal_is_red_and_the_others_still_go(run):
    code, out, deleted = run(THREE, {2: "Resource not accessible by integration (HTTP 403)"})
    assert (code, deleted) == (1, FIRST_TWO)
    assert "::error::cannot delete" in out and "HTTP 403" in out


def test_without_the_list_it_deletes_nothing(run):
    code, out, deleted = run(None)
    assert (code, deleted) == (1, [])
    assert "::error::cannot list" in out


# The wiring: what the script takes for granted about the workflows.


def _workflows() -> dict[str, dict]:
    return {p.name: yaml.safe_load(p.read_text()) for p in sorted(WORKFLOWS.glob("*.yml"))}


def _rows(job: dict) -> list[dict]:
    matrix = dict(job.get("strategy", {}).get("matrix", {}))
    if "include" in matrix:
        return matrix["include"]
    return [dict(zip(matrix, row)) for row in itertools.product(*matrix.values())]


def _restores() -> dict[str, tuple[str, str]]:
    """Per job, or row of a matrix: the key and the prefix that it restores by."""
    found = {}
    for name, workflow in _workflows().items():
        for job_id, job in workflow["jobs"].items():
            for step in job.get("steps", []):
                prefix = step.get("with", {}).get("restore-keys", "").strip()
                if not prefix:
                    continue
                for row in _rows(job):
                    def fill(text: str) -> str:
                        return re.sub(r"\$\{\{ matrix\.(\w+) \}\}", lambda m: str(row[m[1]]), text)
                    where = " ".join([name, job_id, *map(str, row.values())])
                    assert where not in found, "one job, one cache with a prefix"
                    found[where] = fill(step["with"]["key"]), fill(prefix)
    return found


def test_every_key_is_a_prefix_a_hash_and_a_run_id():
    restores = _restores()
    assert len(restores) > 10
    for where, (key, prefix) in restores.items():
        tail = r"\$\{\{ hashFiles\([^)]*\) \}\}-\$\{\{ github\.run_id \}\}"
        assert re.fullmatch(re.escape(prefix) + tail, key), where


def test_no_job_restores_the_cache_of_another():
    restores = _restores()
    for (one, (_, prefix)), (other, (key, _)) in itertools.permutations(restores.items(), 2):
        assert not key.startswith(prefix), f"{one} also restores what {other} saves"


def test_it_runs_after_every_workflow_that_saves_a_compiler_cache():
    saving = set()
    for workflow in _workflows().values():
        for job in workflow["jobs"].values():
            keys = [s["with"]["key"] for s in job.get("steps", [])
                    if s.get("uses", "").startswith("actions/cache/save@")]
            if any("ccache-restore" in k for k in keys):
                saving.add(workflow["name"])
    # YAML 1.1 reads the key `on` as true.
    after = _workflows()["drop-old-caches.yml"][True]["workflow_run"]
    assert set(after["workflows"]) == saving
    assert after["branches"] == ["main"] and after["types"] == ["completed"]


def test_only_the_job_that_deletes_may_delete():
    for name, workflow in _workflows().items():
        scopes = [workflow.get("permissions"), *(j.get("permissions") for j in workflow["jobs"].values())]
        allowed = any(isinstance(s, dict) and s.get("actions") == "write" for s in scopes)
        assert allowed == (name == "drop-old-caches.yml"), name
