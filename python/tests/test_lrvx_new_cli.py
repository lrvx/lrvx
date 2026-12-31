"""Smoke tests for the ``lrvx new`` CLI scaffolder.

These tests exercise lrvx.cli end-to-end without the compiled
extension: the CLI is pure-Python and just walks bundled template
files. We assert that:

  * `lrvx templates` lists at least the `research` template.
  * `lrvx new <name>` creates a directory with main.py + requirements.txt.
  * Placeholder substitution actually replaces __PROJECT_NAME__.
  * Re-running into a non-empty destination errors out cleanly.
"""
from __future__ import annotations

import compileall
import io
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from contextlib import redirect_stdout, redirect_stderr
from pathlib import Path
from unittest import mock

# Allow `python -m unittest python.tests.test_lrvx_new_cli` from repo root
# whether or not the build artefact is on PYTHONPATH. The source package goes
# last: it has no compiled extension, and ahead of a built one it would hide it
# from every other test in the same run.
HERE = Path(__file__).resolve().parent
PY_PKG = HERE.parent
sys.path.append(str(PY_PKG))

from lrvx import cli  # noqa: E402


def _tree(root: Path) -> dict:
    """Every path under ``root``: the bytes of a file, None for a folder."""
    return {p.relative_to(root).as_posix(): p.read_bytes() if p.is_file() else None
            for p in root.rglob("*")}


def _find_ruff() -> list[str] | None:
    for command in (["ruff"], [sys.executable, "-m", "ruff"]):
        try:
            probe = subprocess.run([*command, "--version"], capture_output=True)
        except OSError:
            continue
        if probe.returncode == 0:
            return command
    return None


class LrvxNewCliTests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = Path(tempfile.mkdtemp(prefix="lrvx-new-"))
        self.cwd = Path.cwd()
        os.chdir(self.tmp)

    def tearDown(self) -> None:
        os.chdir(self.cwd)
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_templates_lists_research(self) -> None:
        names = cli._list_templates()
        self.assertIn("research", names,
                      f"expected 'research' in templates, got {names!r}")

    def test_new_creates_project(self) -> None:
        out = io.StringIO()
        with redirect_stdout(out):
            rc = cli.main(["new", "alpha"])
        self.assertEqual(rc, 0, out.getvalue())
        proj = self.tmp / "alpha"
        self.assertTrue((proj / "main.py").exists())
        self.assertTrue((proj / "main.ipynb").exists())
        self.assertTrue((proj / "requirements.txt").exists())
        self.assertTrue((proj / "README.md").exists())
        # Bundled sample CSV must come along — the template's main.py
        # reads it as the default DATA_CSV path.
        sample = proj / "data" / "btcusdt_sample.csv"
        self.assertTrue(sample.exists(),
                        f"expected bundled sample CSV at {sample}")
        with sample.open() as f:
            header = f.readline().strip()
        self.assertEqual(header, "timestamp,open,high,low,close,volume")

    def test_notebook_parses_and_is_substituted(self) -> None:
        import json
        rc = cli.main(["new", "Hedge-Bot"])
        self.assertEqual(rc, 0)
        nb_path = self.tmp / "Hedge-Bot" / "main.ipynb"
        with nb_path.open() as f:
            nb = json.load(f)
        self.assertEqual(nb.get("nbformat"), 4)
        self.assertGreater(len(nb.get("cells", [])), 0)
        joined = "".join("".join(c.get("source", []))
                         for c in nb["cells"])
        self.assertIn("Hedge-Bot", joined)
        self.assertIn("hedge_bot_strategy", joined)
        self.assertIn("HEDGE_BOT_DATA", joined)
        self.assertNotIn("__PROJECT_NAME__", joined)
        self.assertNotIn("__PROJECT_SLUG__", joined)
        self.assertNotIn("__PROJECT_ENV__", joined)

    def _refused(self, name: str, suggestion: str, reason: str) -> None:
        for template in cli._list_templates():
            err = io.StringIO()
            with redirect_stderr(err), redirect_stdout(io.StringIO()):
                rc = cli.main(["new", name, f"--template={template}"])
            self.assertEqual(rc, 1)
            self.assertEqual(len(err.getvalue().splitlines()), 1)
            self.assertIn(f"'{name}'", err.getvalue())
            self.assertIn(reason, err.getvalue())
            self.assertIn(f"'{suggestion}'", err.getvalue())
            self.assertEqual(list(self.tmp.iterdir()), [])
        with redirect_stdout(io.StringIO()):
            self.assertEqual(cli.main(["new", suggestion]), 0)
        shutil.rmtree(self.tmp / suggestion)

    def test_new_refuses_a_name_python_cannot_import(self) -> None:
        self._refused("class", "my-class", "Python keyword")
        self._refused("Class", "my-class", "Python keyword")
        self._refused("9lives", "my-9lives", "not a valid Python name")
        self._refused("lrvx", "my-lrvx", "hide the lrvx library")
        self._refused("LRVX", "my-lrvx", "hide the lrvx library")

    def test_new_refuses_a_bad_name_with_here(self) -> None:
        with redirect_stderr(io.StringIO()):
            self.assertEqual(cli.main(["new", "class", "--here"]), 1)
        self.assertEqual(list(self.tmp.iterdir()), [])

    def test_new_still_takes_names_with_spaces_and_dashes(self) -> None:
        for name, package in (("my bot", "my_bot"), ("My-Bot2", "my_bot2")):
            with redirect_stdout(io.StringIO()):
                rc = cli.main(["new", name, "--template=indicator-library"])
            self.assertEqual(rc, 0)
            self.assertTrue((self.tmp / name / package).is_dir())

    def test_placeholder_substitution(self) -> None:
        rc = cli.main(["new", "Hedge-Bot"])
        self.assertEqual(rc, 0)
        main_py = (self.tmp / "Hedge-Bot" / "main.py").read_text()
        self.assertIn("Hedge-Bot", main_py)
        self.assertIn("hedge_bot_strategy", main_py,
                      "slug substitution should produce hedge_bot_strategy")
        self.assertIn("HEDGE_BOT_DATA", main_py,
                      "env placeholder should produce HEDGE_BOT_DATA")
        self.assertNotIn("__PROJECT_NAME__", main_py)
        self.assertNotIn("__PROJECT_SLUG__", main_py)
        self.assertNotIn("__PROJECT_ENV__", main_py)

    def test_unknown_template_errors(self) -> None:
        err = io.StringIO()
        with redirect_stderr(err):
            rc = cli.main(["new", "x", "--template", "does-not-exist"])
        self.assertNotEqual(rc, 0)
        self.assertIn("unknown template", err.getvalue())

    def test_destination_must_be_empty(self) -> None:
        (self.tmp / "occupied").mkdir()
        (self.tmp / "occupied" / "stale.txt").write_text("hi")
        err = io.StringIO()
        with redirect_stderr(err):
            rc = cli.main(["new", "occupied"])
        self.assertNotEqual(rc, 0)
        self.assertIn("not empty", err.getvalue())

    def test_slug_helper(self) -> None:
        self.assertEqual(cli._slug("Hedge-Bot"), "hedge_bot")
        self.assertEqual(cli._slug("a strategy 2"), "a_strategy_2")
        self.assertEqual(cli._slug("___"), "project")

    def test_new_copies_the_template_without_compiled_files(self) -> None:
        templates = self.tmp / "installed"
        shutil.copytree(cli._templates_root(), templates,
                        ignore=shutil.ignore_patterns("__pycache__", "*.pyc"))
        names = cli._list_templates()
        self.assertTrue(names)
        for name in names:
            (templates / name / ".assets").mkdir()
            (templates / name / ".assets" / "logo.bin").write_bytes(b"\xff\x00\r\n")
        shipped = {name: _tree(templates / name) for name in names}

        # pip compiles every .py file it installs, templates included. The
        # second call also puts .pyc files outside of __pycache__.
        compileall.compile_dir(templates, quiet=1)
        compileall.compile_dir(templates, quiet=1, legacy=True)

        for name in names:
            with self.subTest(template=name):
                compiled = _tree(templates / name).keys() - shipped[name].keys()
                self.assertTrue(any(p.endswith("__pycache__") for p in compiled))

                project = f"New-{name}"
                slug = project.lower().replace("-", "_")

                def fill(text: str) -> str:
                    return (text.replace("__PROJECT_NAME__", project)
                                .replace("__PROJECT_SLUG__", slug)
                                .replace("__PROJECT_PREFIX__", slug.upper())
                                .replace("__PROJECT_ENV__", slug.upper() + "_DATA"))

                # latin-1 maps every byte to one character and back.
                expected = {
                    fill(path): None if data is None
                    else fill(data.decode("latin-1")).encode("latin-1")
                    for path, data in shipped[name].items()}

                with mock.patch.object(cli, "_templates_root",
                                       return_value=templates):
                    self.assertEqual(
                        cli.main(["new", project, "--template", name]), 0)
                created = _tree(self.tmp / project)
                self.assertEqual(sorted(created.keys() - expected.keys()), [],
                                 "not part of the template")
                self.assertEqual(sorted(expected.keys() - created.keys()), [],
                                 "missing from the project")
                self.assertEqual(
                    [p for p in sorted(expected) if created[p] != expected[p]],
                    [], "content differs from the template")

    def test_templates_lists_live(self) -> None:
        names = cli._list_templates()
        self.assertIn("live", names,
                      f"expected 'live' template, got {names!r}")

    def test_live_template_layout(self) -> None:
        rc = cli.main(["new", "MyBot", "--template", "live"])
        self.assertEqual(rc, 0)
        proj = self.tmp / "MyBot"
        for f in ("main.py", "config.py", "config.toml.example",
                  "requirements.txt", "README.md", ".gitignore"):
            self.assertTrue((proj / f).exists(),
                            f"live template should ship {f}")
        # Ensure the example config does NOT carry secrets and that
        # the scaffolded project's actual config.toml is absent (only
        # the example is in git; the runtime file is created by the
        # user from the example).
        self.assertFalse((proj / "config.toml").exists())

    def test_live_template_substitutes_prefix_without_data_suffix(self) -> None:
        rc = cli.main(["new", "Live-Bot", "--template", "live"])
        self.assertEqual(rc, 0)
        cfg = (self.tmp / "Live-Bot" / "config.py").read_text()
        # Prefix is upper-cased slug WITHOUT the "_DATA" suffix.
        self.assertIn("LIVE_BOT", cfg)
        self.assertNotIn("LIVE_BOT_DATA", cfg)
        self.assertNotIn("__PROJECT_NAME__", cfg)
        self.assertNotIn("__PROJECT_PREFIX__", cfg)
        self.assertNotIn("__PROJECT_ENV__", cfg)
        self.assertNotIn("__PROJECT_SLUG__", cfg)

    # ── AGENTS.md ─────────────────────────────────────────────────

    def test_every_template_ships_agent_notes(self) -> None:
        names = cli._list_templates()
        self.assertTrue(names)
        for name in names:
            with self.subTest(template=name):
                rc = cli.main(["new", f"Agent-{name}", "--template", name])
                self.assertEqual(rc, 0)
                proj = self.tmp / f"Agent-{name}"
                notes = (proj / "AGENTS.md").read_text(encoding="utf-8")
                self.assertIn(f"Agent-{name}", notes)
                self.assertNotIn("__PROJECT_", notes)
                self.assertIn("https://docs.lrvx.dev/llms.txt", notes)

    def test_live_agent_notes_name_every_switch_to_real_orders(self) -> None:
        self.assertEqual(cli.main(["new", "Live-Bot", "--template", "live"]), 0)
        proj = self.tmp / "Live-Bot"
        notes = (proj / "AGENTS.md").read_text(encoding="utf-8")
        code = (proj / "config.py").read_text(encoding="utf-8")
        for in_code, in_notes in (
            ("LRVX_LIVE", "LRVX_LIVE=1"),
            ("dry_run", "dry_run = false"),
            ("sandbox", "sandbox = false"),
            ("order_qty", "order_qty"),
        ):
            self.assertIn(in_code, code)
            self.assertIn(in_notes, notes)
        self.assertIn("LIVE_BOT_API_KEY", notes)

    # ── indicator-library template ────────────────────────────────

    def test_templates_lists_indicator_library(self) -> None:
        names = cli._list_templates()
        self.assertIn("indicator-library", names,
                      f"expected 'indicator-library', got {names!r}")

    def test_indicator_library_layout(self) -> None:
        rc = cli.main(["new", "my-indicators",
                       "--template", "indicator-library"])
        self.assertEqual(rc, 0)
        proj = self.tmp / "my-indicators"
        for f in ("pyproject.toml", "README.md", ".gitignore"):
            self.assertTrue((proj / f).exists(),
                            f"indicator-library should ship {f}")
        # Package directory was named __PROJECT_SLUG__ in the template;
        # path substitution must rename it to my_indicators/.
        pkg = proj / "my_indicators"
        self.assertTrue(pkg.is_dir(),
                        f"package dir should be {pkg}, listing: "
                        f"{sorted(p.name for p in proj.iterdir())}")
        self.assertTrue((pkg / "__init__.py").exists())
        self.assertTrue((pkg / "zlema.py").exists())
        # tests with bundled CSV.
        sample = proj / "tests" / "data" / "btcusdt_sample.csv"
        self.assertTrue(sample.exists())
        with sample.open() as f:
            self.assertEqual(f.readline().strip(),
                             "timestamp,open,high,low,close,volume")
        self.assertTrue((proj / "tests" / "test_zlema.py").exists())
        self.assertTrue((proj / "examples" / "use_in_strategy.py").exists())
        self.assertTrue(
            (proj / ".github" / "workflows" / "ci.yml").exists())

    def test_indicator_library_substitutions_in_paths_and_content(self) -> None:
        rc = cli.main(["new", "Hedge-Indicators",
                       "--template", "indicator-library"])
        self.assertEqual(rc, 0)
        proj = self.tmp / "Hedge-Indicators"
        # Path substitution: package directory uses the snake-case slug.
        self.assertTrue((proj / "hedge_indicators" / "__init__.py").exists())
        # No leftover placeholders anywhere.
        for p in proj.rglob("*"):
            if p.is_file():
                self.assertNotIn("__PROJECT_NAME__", p.name)
                self.assertNotIn("__PROJECT_SLUG__", p.name)
                try:
                    txt = p.read_text()
                except UnicodeDecodeError:
                    continue
                self.assertNotIn("__PROJECT_NAME__", txt,
                                 f"unsubstituted name in {p}")
                self.assertNotIn("__PROJECT_SLUG__", txt,
                                 f"unsubstituted slug in {p}")
                self.assertNotIn("__PROJECT_PREFIX__", txt,
                                 f"unsubstituted prefix in {p}")
                self.assertNotIn("__PROJECT_ENV__", txt,
                                 f"unsubstituted env in {p}")
        # pyproject.toml carries the slug as the package name and as
        # an entry-point target.
        toml = (proj / "pyproject.toml").read_text()
        self.assertIn('name = "hedge_indicators"', toml)
        self.assertIn("hedge_indicators.zlema:ZLEMA", toml)
        # README mentions the project & slug forms.
        readme = (proj / "README.md").read_text()
        self.assertIn("Hedge-Indicators", readme)
        self.assertIn("hedge_indicators", readme)

    def test_indicator_library_zlema_module_imports_and_runs(self) -> None:
        """Scaffolded ZLEMA must be import-and-run-able as standalone code."""
        import importlib.util

        rc = cli.main(["new", "my-indicators",
                       "--template", "indicator-library"])
        self.assertEqual(rc, 0)
        zlema_path = self.tmp / "my-indicators" / "my_indicators" / "zlema.py"
        spec = importlib.util.spec_from_file_location(
            "_scaffolded_zlema", zlema_path)
        assert spec is not None and spec.loader is not None
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        z = mod.ZLEMA(period=10)
        self.assertFalse(z.ready)
        # Feed enough samples to clear warmup (period + lag).
        for price in [100.0 + i * 0.5 for i in range(40)]:
            z.update(price)
        self.assertTrue(z.ready)
        self.assertIsNotNone(z.value)

    def test_indicator_library_passes_its_own_lint(self) -> None:
        ruff = _find_ruff()
        if ruff is None:
            self.skipTest("needs ruff: pip install ruff")
        # --config keeps out any ruff configuration from outside the project.
        check = [*ruff, "check", "--no-cache", "--config", "pyproject.toml", "."]
        # Import order can depend on whether the name sorts before or after "lrvx".
        for name in ("alpha-indicators", "zeta-indicators"):
            with self.subTest(project=name):
                self.assertEqual(
                    cli.main(["new", name, "--template", "indicator-library"]), 0)
                proj = (self.tmp / name).resolve()

                # ruff also succeeds when it is told to skip the files.
                listed = subprocess.run([*check, "--show-files"], cwd=proj,
                                        capture_output=True, text=True)
                seen = {Path(line) for line in listed.stdout.splitlines()}
                self.assertEqual(sorted(set(proj.rglob("*.py")) - seen), [],
                                 "ruff does not check these files")

                result = subprocess.run(check, cwd=proj,
                                        capture_output=True, text=True)
                self.assertEqual(result.returncode, 0,
                                 "\n" + result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
