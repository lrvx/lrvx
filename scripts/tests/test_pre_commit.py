"""Exercise the C++ autoformatter hook in a disposable Git repository."""

from pathlib import Path
import shutil
import subprocess

import pytest


SCRIPTS = Path(__file__).resolve().parents[1]


def git(repo, *args, check=True):
    return subprocess.run(
        ["git", *args], cwd=repo, capture_output=True, text=True, check=check
    )


@pytest.fixture
def repo(tmp_path):
    if not shutil.which("clang-format"):
        pytest.skip("requires the repository-pinned clang-format")
    scripts = tmp_path / "scripts"
    scripts.mkdir()
    for name in ("pre-commit", "clang-format-version.sh"):
        shutil.copy2(SCRIPTS / name, scripts)
    git(tmp_path, "init", "-q")
    git(tmp_path, "config", "user.name", "Test")
    git(tmp_path, "config", "user.email", "test@example.invalid")
    git(tmp_path, "config", "core.hooksPath", "scripts")
    git(tmp_path, "commit", "--allow-empty", "-m", "Initial")
    return tmp_path


@pytest.mark.parametrize("name", ["code.cpp", "code with space.cpp", "café.cpp"])
def test_fully_staged_file_is_formatted(repo, name):
    path = repo / name
    path.write_text("int x=1;\n")
    git(repo, "add", "--", name)
    git(repo, "commit", "-m", "Format")
    assert git(repo, "show", f"HEAD:{name}").stdout == "int x = 1;\n"
    assert path.read_text() == "int x = 1;\n"


def test_partially_staged_formatted_file_does_not_stage_debug_code(repo):
    name = "code.cpp"
    path = repo / name
    path.write_text("int x = 1;\n")
    git(repo, "add", name)
    unstaged = "int x = 1;\nint debug_only=42;\n"
    path.write_text(unstaged)

    git(repo, "commit", "-m", "Only staged code")
    assert git(repo, "show", f"HEAD:{name}").stdout == "int x = 1;\n"
    assert path.read_text() == unstaged


def test_partially_staged_unformatted_file_refuses_without_changes(repo):
    name = "code.cpp"
    path = repo / name
    path.write_text("int x=1;\n")
    git(repo, "add", name)
    unstaged = "int x=1;\nint debug_only=42;\n"
    path.write_text(unstaged)
    before = git(repo, "rev-parse", "HEAD").stdout

    result = git(repo, "commit", "-m", "Must not commit", check=False)
    assert result.returncode != 0
    assert name in result.stderr
    assert git(repo, "rev-parse", "HEAD").stdout == before
    assert git(repo, "show", f":{name}").stdout == "int x=1;\n"
    assert path.read_text() == unstaged


def test_deleted_file_is_ignored(repo):
    name = "code.cpp"
    (repo / name).write_text("int x = 1;\n")
    git(repo, "add", name)
    git(repo, "commit", "-m", "Add file")
    git(repo, "rm", name)
    git(repo, "commit", "-m", "Remove file")
    assert git(repo, "ls-tree", "--name-only", "HEAD").stdout == ""
