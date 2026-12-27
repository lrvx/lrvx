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
import os
import pathlib
import sys

args = sys.argv[1:]
if args == ["--version"]:
    print("clang-format version 18.1.8")
else:
    path = pathlib.Path(args[-1]) if "-i" in args else None
    original = path.read_bytes() if path else sys.stdin.buffer.read()
    if b"FORMAT_FAIL" in original:
        # A formatter can write partial output before returning failure.
        if not path:
            sys.stdout.buffer.write(b"partial output")
        sys.exit(1)
    if os.environ.get("LRVX_TEST_EDIT_DURING_FORMAT") and b"int  z = 3;" in original:
        pathlib.Path("src/a.cpp").write_bytes(b"int  a = 2;\\nint debug_only = 1;\\n")
    actual = os.environ.get("LRVX_TEST_CLANG_FORMAT")
    if actual:
        import subprocess
        sys.exit(subprocess.run([actual, *args], input=None if path else original).returncode)
    formatted = original.replace(b"int  ", b"int ")
    if "--dry-run" in args:
        sys.exit(original != formatted)
    elif path:
        path.write_bytes(formatted)
    else:
        sys.stdout.buffer.write(formatted)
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

    def test_fully_staged_is_formatted_in_index_and_worktree(self):
        self.git("branch", "other")
        self.write("src/a.cpp", b"int  a = 2;\n")
        self.git("add", "src/a.cpp")
        self.git("commit", "-qm", "format")
        self.assertEqual(self.git("show", "HEAD:src/a.cpp").stdout, b"int a = 2;\n")
        self.assertEqual((self.root / "src/a.cpp").read_bytes(), b"int a = 2;\n")
        self.assertEqual(self.git("status", "--short", "--", "src/a.cpp").stdout, b"")
        self.git("checkout", "-q", "other")
        self.assertEqual((self.root / "src/a.cpp").read_bytes(), b"int a = 1;\n")

    def test_partly_staged_formatted_content_excludes_unstaged_changes(self):
        staged = b"int a = 2;\n"
        working = staged + b"int  debug_only = 1;\n"
        self.write("src/a.cpp", staged)
        self.git("add", "src/a.cpp")
        self.write("src/a.cpp", working)
        self.git("commit", "-qm", "partial")
        self.assertEqual(self.git("show", "HEAD:src/a.cpp").stdout, staged)
        self.assertEqual((self.root / "src/a.cpp").read_bytes(), working)

    def test_partly_staged_unformatted_content_is_formatted_in_index(self):
        staged = b"int  a = 2;\n"
        working = staged + b"int debug_only = 1;\n"
        self.write("src/a.cpp", staged)
        self.git("add", "src/a.cpp")
        self.write("src/a.cpp", working)
        self.git("commit", "-qm", "partial")
        self.assertEqual(self.git("show", "HEAD:src/a.cpp").stdout, b"int a = 2;\n")
        self.assertEqual((self.root / "src/a.cpp").read_bytes(), working)

    def test_partial_staging_preserves_index_mode_and_literal_paths(self):
        for name in ("src/with spaces.cpp", "src/tab\tand\ncomma, [literal]*.cpp", "-leading.cpp", ":(literal)name.cpp"):
            with self.subTest(name=name):
                staged = b"int  a = 2;\n"
                working = staged + b"int debug_only = 1;\n"
                self.write(name, staged)
                (self.root / name).chmod(0o755)
                self.git("--literal-pathspecs", "add", "--", name)
                self.write(name, working)
                self.git("commit", "-qm", "literal path")
                self.assertEqual(self.git("show", "HEAD:" + name).stdout, b"int a = 2;\n")
                self.assertTrue(self.git("--literal-pathspecs", "ls-tree", "HEAD", "--", name).stdout.startswith(b"100755 "))
                self.assertEqual((self.root / name).read_bytes(), working)
                self.assertTrue((self.root / name).stat().st_mode & 0o100)

    def test_formatter_failure_keeps_every_index_and_worktree_version(self):
        self.write("src/a.cpp", b"int  a = 2;\n")
        self.write("src/z.cpp", b"int  z = FORMAT_FAIL;\n")
        self.git("add", "src/a.cpp", "src/z.cpp")
        self.write("src/z.cpp", b"int  z = FORMAT_FAIL;\nint debug_only = 1;\n")
        index = self.git("ls-files", "-s", "-z").stdout
        head = self.git("rev-parse", "HEAD").stdout
        result = self.git("commit", "-qm", "must fail", check=False)
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(self.git("rev-parse", "HEAD").stdout, head)
        self.assertEqual(self.git("ls-files", "-s", "-z").stdout, index)
        self.assertEqual((self.root / "src/a.cpp").read_bytes(), b"int  a = 2;\n")
        self.assertEqual((self.root / "src/z.cpp").read_bytes(), b"int  z = FORMAT_FAIL;\nint debug_only = 1;\n")

    def test_assume_unchanged_does_not_hide_unstaged_content(self):
        staged = b"int  a = 2;\n"
        working = staged + b"int debug_only = 1;\n"
        self.write("src/a.cpp", staged)
        self.git("add", "src/a.cpp")
        self.git("update-index", "--assume-unchanged", "src/a.cpp")
        self.write("src/a.cpp", working)
        self.git("commit", "-qm", "partial")
        self.assertEqual(self.git("show", "HEAD:src/a.cpp").stdout, b"int a = 2;\n")
        self.assertEqual((self.root / "src/a.cpp").read_bytes(), working)

    def test_assume_unchanged_does_not_hide_unstaged_mode(self):
        self.write("src/a.cpp", b"int  a = 2;\n")
        (self.root / "src/a.cpp").chmod(0o644)
        self.git("add", "src/a.cpp")
        self.git("update-index", "--assume-unchanged", "src/a.cpp")
        (self.root / "src/a.cpp").chmod(0o755)
        self.git("commit", "-qm", "mode")
        self.assertEqual(self.git("show", "HEAD:src/a.cpp").stdout, b"int a = 2;\n")
        self.assertTrue(self.git("ls-tree", "HEAD", "src/a.cpp").stdout.startswith(b"100644 "))
        self.assertTrue((self.root / "src/a.cpp").stat().st_mode & 0o100)
        self.assertEqual((self.root / "src/a.cpp").read_bytes(), b"int  a = 2;\n")

    def test_clean_filter_does_not_hide_local_only_content(self):
        self.git("config", "filter.notes.clean", "sed '/^.. local-note:/d'")
        self.write(".gitattributes", b"*.cpp filter=notes\n")
        self.git("add", ".gitattributes")
        self.git("commit", "-qm", "filter")
        staged = b"int  a = 2;\n"
        working = staged + b"// local-note: do not lose this\n"
        self.write("src/a.cpp", staged)
        self.git("add", "src/a.cpp")
        self.write("src/a.cpp", working)
        self.assertEqual(self.git("diff", "--", "src/a.cpp").stdout, b"")
        self.git("commit", "-qm", "filtered")
        self.assertEqual(self.git("show", "HEAD:src/a.cpp").stdout, b"int a = 2;\n")
        self.assertEqual((self.root / "src/a.cpp").read_bytes(), working)

    def test_symlink_is_not_formatted_or_followed(self):
        self.write("payload.txt", b"int  untouched = 1;\n")
        (self.root / "src/link.cpp").symlink_to("../payload.txt")
        self.git("add", "src/link.cpp")
        self.git("commit", "-qm", "symlink")
        self.assertEqual(self.git("show", "HEAD:src/link.cpp").stdout, b"../payload.txt")
        self.assertEqual((self.root / "payload.txt").read_bytes(), b"int  untouched = 1;\n")
        self.assertTrue((self.root / "src/link.cpp").is_symlink())

    def test_worktree_symlink_replacing_staged_regular_file_is_not_followed(self):
        staged = b"int  a = 2;\n"
        self.write("src/a.cpp", staged)
        self.git("add", "src/a.cpp")
        self.write("payload.txt", staged)
        (self.root / "src/a.cpp").unlink()
        (self.root / "src/a.cpp").symlink_to("../payload.txt")
        self.git("commit", "-qm", "symlink replacement")
        self.assertEqual(self.git("show", "HEAD:src/a.cpp").stdout, b"int a = 2;\n")
        self.assertTrue((self.root / "src/a.cpp").is_symlink())
        self.assertEqual((self.root / "payload.txt").read_bytes(), staged)

    def test_hardlink_worktree_is_not_rewritten(self):
        staged = b"int  a = 2;\n"
        self.write("payload.txt", staged)
        (self.root / "src/a.cpp").unlink()
        os.link(self.root / "payload.txt", self.root / "src/a.cpp")
        self.git("add", "src/a.cpp")
        self.git("commit", "-qm", "hardlink")
        self.assertEqual(self.git("show", "HEAD:src/a.cpp").stdout, b"int a = 2;\n")
        self.assertEqual((self.root / "payload.txt").read_bytes(), staged)
        self.assertEqual((self.root / "src/a.cpp").read_bytes(), staged)

    def test_rechecks_worktree_after_all_formatter_runs(self):
        self.write("src/a.cpp", b"int  a = 2;\n")
        self.write("src/z.cpp", b"int  z = 3;\n")
        self.git("add", "src/a.cpp", "src/z.cpp")
        self.env["LRVX_TEST_EDIT_DURING_FORMAT"] = "1"
        self.git("commit", "-qm", "edit during format")
        self.assertEqual(self.git("show", "HEAD:src/a.cpp").stdout, b"int a = 2;\n")
        self.assertEqual((self.root / "src/a.cpp").read_bytes(), b"int  a = 2;\nint debug_only = 1;\n")
        self.assertEqual((self.root / "src/z.cpp").read_bytes(), b"int z = 3;\n")
        self.assertEqual(self.git("status", "--short", "--", "src/z.cpp").stdout, b"")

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
        self.assertEqual((self.root / name).read_bytes(), b"int a = 2;\n")
        self.assertEqual(self.git("status", "--short", "--", name).stdout, b"")


if __name__ == "__main__":
    unittest.main()
