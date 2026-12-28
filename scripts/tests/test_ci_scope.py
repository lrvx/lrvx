"""ci_scope.py skips the C++ jobs only for changes that they cannot see.

A wrong `cpp=true` costs machine time; a wrong `cpp=false` merges C++ that no
sanitizer and no other compiler has seen. So the default is true, and these
tests cover what must not fall out of it.
"""
from __future__ import annotations

import os
import subprocess
import sys
from pathlib import Path

import pytest
import yaml

REPO = Path(__file__).resolve().parents[2]
SCRIPT = REPO / "scripts" / "ci_scope.py"
sys.path.insert(0, str(REPO / "scripts"))

import ci_scope  # noqa: E402


def _git(repo: Path, *args: str) -> None:
    subprocess.run(["git", "-c", "user.name=t", "-c", "user.email=t@example.com",
                    "-c", "commit.gpgsign=false", *args],
                   cwd=repo, check=True, capture_output=True)


def _write(repo: Path, name: str, text: str) -> None:
    path = repo / name
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text)


@pytest.fixture
def repo(tmp_path: Path) -> Path:
    _git(tmp_path, "init", "-q", "-b", "main")
    for name in ("src/a.cpp", "docs/a.md", "python/lrvx/a.py"):
        _write(tmp_path, name, "one\n" * 20)
    _git(tmp_path, "add", "-A")
    _git(tmp_path, "commit", "-qm", "base")
    return tmp_path


def _merge(repo: Path, change) -> None:
    """Leaves the repository where actions/checkout does for a pull request."""
    _git(repo, "checkout", "-q", "-b", "topic")
    change()
    _git(repo, "add", "-A")
    _git(repo, "commit", "-qm", "change")
    _git(repo, "checkout", "-q", "main")
    _write(repo, "include/other.h", "merged to main in the meantime\n")
    _git(repo, "add", "-A")
    _git(repo, "commit", "-qm", "main goes on")
    _git(repo, "merge", "-q", "--no-ff", "-m", "merge", "topic")


def _decide(repo: Path, event: str | None = "pull_request") -> tuple[str, str]:
    env = {k: v for k, v in os.environ.items() if k != "GITHUB_EVENT_NAME"}
    if event is not None:
        env["GITHUB_EVENT_NAME"] = event
    r = subprocess.run([sys.executable, str(SCRIPT)], cwd=repo, env=env,
                       capture_output=True, text=True, check=True)
    return r.stdout, r.stderr


def test_a_pull_request_without_cpp(repo):
    def change():
        _write(repo, "docs/a.md", "two\n")
        _write(repo, "python/lrvx/new.py", "two\n")

    _merge(repo, change)
    out, why = _decide(repo)
    assert out == "cpp=false\n", why


def test_one_cpp_file_among_others(repo):
    def change():
        _write(repo, "docs/a.md", "two\n")
        _write(repo, "src/a.cpp", "two\n")

    _merge(repo, change)
    out, why = _decide(repo)
    assert out == "cpp=true\n"
    assert "1 of 2" in why and "src/a.cpp" in why


def test_a_deleted_cpp_file(repo):
    _merge(repo, lambda: (repo / "src/a.cpp").unlink())
    assert _decide(repo)[0] == "cpp=true\n"


def test_a_file_moved_out_of_the_cpp_tree(repo):
    _merge(repo, lambda: (repo / "src/a.cpp").rename(repo / "docs/a.txt"))
    assert _decide(repo)[0] == "cpp=true\n"


@pytest.mark.parametrize("event", ["push", "schedule", "workflow_dispatch", None])
def test_every_other_event_runs_everything(repo, event):
    _merge(repo, lambda: _write(repo, "docs/a.md", "two\n"))
    assert _decide(repo, event)[0] == "cpp=true\n"


def test_a_checkout_without_the_parents(repo, tmp_path_factory):
    _merge(repo, lambda: _write(repo, "docs/a.md", "two\n"))
    shallow = tmp_path_factory.mktemp("shallow") / "clone"
    subprocess.run(["git", "clone", "-q", "--depth", "1", repo.as_uri(), str(shallow)], check=True)
    out, why = _decide(shallow)
    assert out == "cpp=true\n" and "cannot list" in why


def test_a_commit_that_is_not_a_merge(repo):
    _write(repo, "docs/a.md", "two\n")
    _git(repo, "commit", "-qam", "docs")
    assert _decide(repo)[0] == "cpp=true\n"


def test_outside_a_repository(tmp_path):
    assert _decide(tmp_path)[0] == "cpp=true\n"


@pytest.mark.parametrize("name", [
    "README.md", "mkdocs.yml", "docs/how-to/ci.md", "docs/llms-full.txt",
    "docs/examples/live.py", "python/lrvx/ccxt.py", "python/lrvx/_lrvx/__init__.pyi",
    "python/tests/test_cli.py", "node/index.d.ts", "node/test/test_types.ts",
    "node/lib/runner.js", "codon/lrvx/tools.codon", "quickjs/examples/sma_crossover.js",
    "quickjs/types/lrvx.d.ts", "mcp/lrvx_mcp/server.py", "tools/codegen/binding_parity.yaml",
])
def test_light(name):
    assert ci_scope.is_light(name)


@pytest.mark.parametrize("name", [
    "src/replay/mmap_reader.cpp", "include/lrvx/common.h", "tests/test_price.cpp",
    "tests/README.md", "venue/README.md", "connectors/README.md", "demo/README.md",
    "python/lrvx_py.cpp", "python/replay_bindings.h", "node/src/data_ops.h",
    "codon/CMakeLists.txt", "python/CMakeLists.txt", "docs/examples/hello.cpp",
    "quickjs/lrvx/indicators.js", "docs/venue/matching.md",
    "scripts/ci_scope.py", "scripts/ci-apt-install.sh", ".github/workflows/ci.yml",
    ".github/workflows/README.md", "CMakePresets.json", "pyproject.toml", ".clang-format",
    "tools/codegen/emit.py", "a_new_directory/file.md",
])
def test_not_light(name):
    assert not ci_scope.is_light(name)


def test_no_file_of_the_venue_mirror_is_light():
    r = subprocess.run([sys.executable, str(REPO / "scripts" / "mirror_paths.py")],
                       cwd=REPO, capture_output=True, text=True, check=True)
    names = r.stdout.split()
    assert len(names) > 100
    assert [n for n in names if ci_scope.is_light(n)] == []


def test_no_light_file_is_in_a_directory_of_the_cpp_tree():
    files = subprocess.run(["git", "ls-files"], cwd=REPO, capture_output=True, text=True,
                           check=True).stdout.split("\n")
    roots = {"src", "include", "tests", "connectors", "venue", "cmake", "demo", "benchmarks",
             "third_party", "scripts", ".github"}
    assert [f for f in files if f.split("/")[0] in roots and ci_scope.is_light(f)] == []


# The wiring: which jobs ask for the answer, and that they ask for it right.

SKIPPED = {"linux-clang", "windows-msvc", "windows-clang-cl", "connectors-build",
           "venue-gate-reachability", "venue-optional", "venue-lite", "venue-lite-standalone"}
IN_CI = "needs.format-check.outputs.cpp != 'false'"
IN_MATRIX = "steps.scope.outputs.cpp != 'false'"
ON_MAIN = "github.ref == 'refs/heads/main'"  # where the answer is always true


def _jobs(workflow: str) -> dict:
    return yaml.safe_load((REPO / ".github" / "workflows" / workflow).read_text())["jobs"]


def test_which_jobs_of_ci_are_skipped():
    jobs = _jobs("ci.yml")
    assert {n for n, j in jobs.items() if IN_CI in str(j.get("if", ""))} == SKIPPED
    assert jobs["format-check"]["outputs"] == {"cpp": "${{ steps.scope.outputs.cpp }}"}
    for name in SKIPPED:
        assert "format-check" in jobs[name]["needs"]
        # Skipped, a matrix job reports one check under another name, and the
        # required checks of its rows never arrive.
        assert "strategy" not in jobs[name], name
    assert "if" not in jobs["linux-gcc"] and "if" not in jobs["verify-docs-current"]


def test_every_step_of_the_sanitizers_asks():
    job = _jobs("ci.yml")["sanitizers"]
    assert "if" not in job
    for step in job["steps"]:
        assert IN_CI in step.get("if", "") or ON_MAIN in step.get("if", ""), step


def test_the_rows_of_the_build_matrix():
    job = _jobs("build-matrix.yml")["matrix"]
    assert "if" not in job
    checkout, scope, *rest = job["steps"]
    assert checkout["with"]["fetch-depth"] == 2
    assert scope["id"] == "scope" and scope["if"] == "${{ !matrix.needs_pybind }}"
    python_only = {"matrix.needs_pybind", "matrix.name == 'python-only'",
                   "matrix.name == 'python-only' || matrix.name == 'production-typical'"}
    for step in rest:
        cond = step.get("if", "")
        assert IN_MATRIX in cond or ON_MAIN in cond or cond in python_only, step
    pybind = {r["name"] for r in job["strategy"]["matrix"]["include"] if r["needs_pybind"]}
    assert pybind == {"python-only", "production-typical"}


def test_the_checkout_that_the_decision_reads():
    steps = _jobs("ci.yml")["format-check"]["steps"]
    assert steps[0]["with"]["fetch-depth"] == 2
    scope = next(s for s in steps if s.get("id") == "scope")
    assert scope["run"] == 'python3 scripts/ci_scope.py >> "$GITHUB_OUTPUT"'
