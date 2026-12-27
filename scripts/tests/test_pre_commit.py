"""Regression tests for staging safety in the pre-commit formatter."""
from __future__ import annotations

import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

SCRIPTS = Path(__file__).resolve().parents[1]
FAKE_FORMAT = """#!/usr/bin/env python3
import pathlib
import sys

args = sys.argv[1:]
if args == ["--version"]:
    print("clang-format version 18.1.8")
elif "--dry-run" in args:
    original = sys.stdin.buffer.read()
    sys.exit(original != original.replace(b"int  ", b"int "))
else:
    path = pathlib.Path(args[-1])
    path.write_bytes(path.read_bytes().replace(b"int  ", b"int "))
"""


class PreCommitTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.env = os.environ.copy()
        for name in ("GIT_DIR", "GIT_WORK_TREE", "GIT_INDEX_FILE", "GIT_CONFIG_COUNT"):
            self.env.pop(name, None)
        self.env.update(GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL=os.devnull)
        self.git("init", "-q")
        self.git("config", "user.name", "Hook Test")
        self.git("config", "user.email", "hook-test@example.invalid")
        self.write("src/a.cpp", b"int a = 1;\n")
        self.git("add", "src/a.cpp")
        self.git("commit", "-qm", "fixture")
        (self.root / "scripts").mkdir()
        for name in ("pre-commit", "clang-format-version.sh"):
            shutil.copy2(SCRIPTS / name, self.root / "scripts" / name)
        (self.root / "scripts" / "pre-commit").chmod(0o755)
        self.git("config", "core.hooksPath", "scripts")
        formatter = self.root / "bin" / "clang-format"
        formatter.parent.mkdir()
        formatter.write_text(FAKE_FORMAT)
        formatter.chmod(0o755)
        self.env["PATH"] = str(formatter.parent) + os.pathsep + self.env["PATH"]

    def write(self, name, data):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)

    def git(self, *args, check=True):
        return subprocess.run(
            ["git", *args], cwd=self.root, env=self.env, check=check,
            capture_output=True,
        )

    def test_fully_staged_is_formatted(self):
        self.write("src/a.cpp", b"int  a = 2;\n")
        self.git("add", "src/a.cpp")
        self.git("commit", "-qm", "format")
        self.assertEqual(self.git("show", "HEAD:src/a.cpp").stdout, b"int a = 2;\n")
        self.assertEqual((self.root / "src/a.cpp").read_bytes(), b"int a = 2;\n")

    def test_partly_staged_formatted_content_excludes_unstaged_changes(self):
        staged = b"int a = 2;\n"
        working = staged + b"int  debug_only = 1;\n"
        self.write("src/a.cpp", staged)
        self.git("add", "src/a.cpp")
        self.write("src/a.cpp", working)
        self.git("commit", "-qm", "partial")
        self.assertEqual(self.git("show", "HEAD:src/a.cpp").stdout, staged)
        self.assertEqual((self.root / "src/a.cpp").read_bytes(), working)

    def test_partly_staged_unformatted_content_stops_without_changing_either(self):
        staged = b"int  a = 2;\n"
        working = staged + b"int debug_only = 1;\n"
        self.write("src/a.cpp", staged)
        self.git("add", "src/a.cpp")
        self.write("src/a.cpp", working)
        result = self.git("commit", "-qm", "partial", check=False)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(b"src/a.cpp", result.stderr)
        self.assertIn(b"git stash push --keep-index", result.stderr)
        self.assertEqual(self.git("show", ":src/a.cpp").stdout, staged)
        self.assertEqual((self.root / "src/a.cpp").read_bytes(), working)

    def test_deleted_file_is_not_formatted(self):
        self.git("rm", "src/a.cpp")
        self.git("commit", "-qm", "delete")
        self.assertEqual(self.git("ls-tree", "HEAD", "src/a.cpp").stdout, b"")

    def test_filename_with_space_is_formatted(self):
        name = "src/has space.cpp"
        self.write(name, b"int  a = 2;\n")
        self.git("add", "--", name)
        self.git("commit", "-qm", "space")
        self.assertEqual(self.git("show", "HEAD:" + name).stdout, b"int a = 2;\n")


if __name__ == "__main__":
    unittest.main()
