"""Tests for ``lrvx-mcp init`` — the .mcp.json bootstrap path."""
from __future__ import annotations

import argparse
import contextlib
import io
import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "mcp"))

from lrvx_mcp import cli  # noqa: E402


def _ns(**kwargs) -> argparse.Namespace:
    """Build the argparse Namespace cli.cmd_init expects."""
    defaults = dict(
        global_=False, overwrite=False, print=False,
        engine_url=None, token=None,
    )
    defaults.update(kwargs)
    return argparse.Namespace(**defaults)


class CliInitTests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.mkdtemp(prefix="lrvx-mcp-init-")
        self.cwd_before = os.getcwd()
        os.chdir(self.tmp)

    def tearDown(self) -> None:
        os.chdir(self.cwd_before)
        # Best-effort cleanup; tmp dirs from mkdtemp are not auto-removed.
        for child in Path(self.tmp).rglob("*"):
            if child.is_file():
                child.unlink()
        for child in sorted(Path(self.tmp).rglob("*"), reverse=True):
            if child.is_dir():
                child.rmdir()
        Path(self.tmp).rmdir()

    def test_writes_local_mcp_json(self) -> None:
        rc = cli.cmd_init(_ns())
        self.assertEqual(rc, 0)

        path = Path(self.tmp) / ".mcp.json"
        self.assertTrue(path.exists())
        cfg = json.loads(path.read_text())
        self.assertIn("lrvx", cfg["mcpServers"])
        lrvx = cfg["mcpServers"]["lrvx"]
        self.assertIn("command", lrvx)
        self.assertIn("args", lrvx)
        # Default env var so tier-4 read tools find a snapshot path.
        self.assertEqual(
            lrvx["env"]["LRVX_RUNTIME_STATE"],
            "$HOME/.lrvx/runtime.json",
        )
        # No engine wiring unless explicitly requested.
        self.assertNotIn("LRVX_CONTROL_URL", lrvx["env"])
        self.assertNotIn("LRVX_CONTROL_TOKEN", lrvx["env"])

    def test_engine_url_and_token_wire_tier56(self) -> None:
        rc = cli.cmd_init(_ns(
            engine_url="http://127.0.0.1:8765", token="secret"))
        self.assertEqual(rc, 0)
        lrvx = json.loads(
            (Path(self.tmp) / ".mcp.json").read_text())["mcpServers"]["lrvx"]
        self.assertEqual(lrvx["env"]["LRVX_CONTROL_URL"],
                         "http://127.0.0.1:8765")
        self.assertEqual(lrvx["env"]["LRVX_CONTROL_TOKEN"], "secret")

    def test_merges_into_existing_other_servers(self) -> None:
        existing = {
            "mcpServers": {
                "other": {"command": "/usr/bin/other", "args": []},
            },
        }
        target = Path(self.tmp) / ".mcp.json"
        target.write_text(json.dumps(existing))

        rc = cli.cmd_init(_ns())
        self.assertEqual(rc, 0)
        merged = json.loads(target.read_text())["mcpServers"]
        # Existing entry preserved untouched.
        self.assertEqual(merged["other"], existing["mcpServers"]["other"])
        # New lrvx entry added.
        self.assertIn("lrvx", merged)

    def test_refuses_to_overwrite_existing_lrvx_entry(self) -> None:
        existing = {"mcpServers": {"lrvx": {"command": "old", "args": []}}}
        target = Path(self.tmp) / ".mcp.json"
        target.write_text(json.dumps(existing))

        rc = cli.cmd_init(_ns())
        self.assertEqual(rc, 2)
        # File untouched.
        self.assertEqual(json.loads(target.read_text()), existing)

    def test_overwrite_flag_replaces_existing_entry(self) -> None:
        existing = {"mcpServers": {"lrvx": {"command": "old", "args": []}}}
        target = Path(self.tmp) / ".mcp.json"
        target.write_text(json.dumps(existing))

        rc = cli.cmd_init(_ns(overwrite=True))
        self.assertEqual(rc, 0)
        cfg = json.loads(target.read_text())
        self.assertNotEqual(cfg["mcpServers"]["lrvx"]["command"], "old")

    def test_replaces_flox_entry_that_launches_flox_mcp(self) -> None:
        other = {"command": "/usr/bin/other", "args": []}
        existing = {
            "mcpServers": {
                "flox": {
                    "command": "/usr/local/bin/flox-mcp",
                    "args": ["serve"],
                    "env": {
                        "FLOX_RUNTIME_STATE": "$HOME/.flox/runtime.json",
                        "FLOX_CONTROL_URL": "http://127.0.0.1:1111",
                        "FLOX_CONTROL_TOKEN": "old-token",
                    },
                },
                "other": other,
            },
        }
        target = Path(self.tmp) / ".mcp.json"
        target.write_text(json.dumps(existing))

        rc = cli.cmd_init(_ns(engine_url="http://127.0.0.1:8765"))
        self.assertEqual(rc, 0)
        servers = json.loads(target.read_text())["mcpServers"]
        self.assertEqual(sorted(servers), ["lrvx", "other"])
        self.assertEqual(servers["other"], other)
        env = servers["lrvx"]["env"]
        # The command line wins; what it does not set moves over.
        self.assertEqual(env["LRVX_CONTROL_URL"], "http://127.0.0.1:8765")
        self.assertEqual(env["LRVX_CONTROL_TOKEN"], "old-token")
        self.assertEqual(env["LRVX_RUNTIME_STATE"], "$HOME/.lrvx/runtime.json")
        self.assertFalse(any(k.startswith("FLOX_") for k in env))

    def test_replaces_flox_entry_that_runs_the_flox_mcp_module(self) -> None:
        existing = {"mcpServers": {"flox": {
            "command": "/usr/bin/python3", "args": ["-m", "flox_mcp.server"]}}}
        target = Path(self.tmp) / ".mcp.json"
        target.write_text(json.dumps(existing))

        rc = cli.cmd_init(_ns())
        self.assertEqual(rc, 0)
        servers = json.loads(target.read_text())["mcpServers"]
        self.assertEqual(sorted(servers), ["lrvx"])

    def test_keeps_a_flox_entry_for_another_server(self) -> None:
        unrelated = {"command": "/opt/flox/bin/flox", "args": ["mcp"]}
        target = Path(self.tmp) / ".mcp.json"
        target.write_text(json.dumps({"mcpServers": {"flox": unrelated}}))

        rc = cli.cmd_init(_ns())
        self.assertEqual(rc, 0)
        servers = json.loads(target.read_text())["mcpServers"]
        self.assertEqual(servers["flox"], unrelated)
        self.assertIn("lrvx", servers)

    def test_print_does_not_write(self) -> None:
        target = Path(self.tmp) / ".mcp.json"
        # Capture stdout.
        from io import StringIO
        buf = StringIO()
        with patch.object(sys, "stdout", buf):
            rc = cli.cmd_init(_ns(print=True))
        self.assertEqual(rc, 0)
        self.assertFalse(target.exists())
        cfg = json.loads(buf.getvalue())
        self.assertIn("lrvx", cfg["mcpServers"])

    def test_corrupt_existing_file_is_a_clear_error(self) -> None:
        target = Path(self.tmp) / ".mcp.json"
        target.write_text("{ this is not valid json }")
        with self.assertRaises(SystemExit) as ctx:
            cli.cmd_init(_ns())
        self.assertIn("not valid JSON", str(ctx.exception))

    def _run_init(self) -> subprocess.CompletedProcess:
        return subprocess.run(
            [sys.executable, "-m", "lrvx_mcp", "init"],
            capture_output=True, encoding="utf-8",
            env=dict(os.environ, PYTHONPATH=str(REPO_ROOT / "mcp"),
                     PYTHONIOENCODING="utf-8"))

    def test_merges_utf8_bom_config_and_writes_plain_utf8(self) -> None:
        target = Path.cwd() / ".mcp.json"
        target.write_text('{"mcpServers": {"café": {"command": "x"}}}',
                          encoding="utf-8-sig")

        result = self._run_init()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertFalse(target.read_bytes().startswith(b"\xef\xbb\xbf"))
        servers = json.loads(target.read_text(encoding="utf-8"))["mcpServers"]
        self.assertEqual(servers["café"], {"command": "x"})
        self.assertIn("lrvx", servers)

    def test_non_utf8_config_is_a_clear_error_and_keeps_the_file(self) -> None:
        target = Path.cwd() / ".mcp.json"
        config = '{"mcpServers": {"café": {"command": "x"}}}'
        for encoding in ("latin-1", "utf-16"):
            with self.subTest(encoding=encoding):
                before = config.encode(encoding)
                target.write_bytes(before)
                result = self._run_init()
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertNotIn("Traceback", result.stderr)
                self.assertIn(str(target), result.stderr)
                self.assertIn("not UTF-8", result.stderr)
                self.assertIn("fix or remove", result.stderr.lower())
                self.assertEqual(target.read_bytes(), before)

    def _print(self, **kwargs) -> str:
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(cli.cmd_init(_ns(print=True, **kwargs)), 0)
        return out.getvalue()

    def test_print_shows_exactly_what_init_writes(self) -> None:
        target = Path(self.tmp) / ".mcp.json"
        other = {"command": "x"}
        flox = {"command": "flox-mcp", "env": {"FLOX_CONTROL_TOKEN": "old"}}
        cases = (
            ("no file", None, {}),
            ("another server", {"other": other}, {}),
            ("a flox entry", {"other": other, "flox": flox}, {}),
            ("an lrvx entry", {"lrvx": other}, {"overwrite": True}),
        )
        for name, servers, flags in cases:
            with self.subTest(name):
                target.unlink(missing_ok=True)
                if servers is not None:
                    target.write_text(json.dumps({"mcpServers": servers}))
                before = target.read_text() if servers is not None else None
                printed = self._print(**flags)
                after = target.read_text() if target.exists() else None
                self.assertEqual(after, before)
                self.assertEqual(cli.cmd_init(_ns(**flags)), 0)
                self.assertEqual(printed, target.read_text())

    def test_print_refuses_what_init_refuses(self) -> None:
        target = Path(self.tmp) / ".mcp.json"
        target.write_text(json.dumps({"mcpServers": {"lrvx": {}}}))
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(cli.cmd_init(_ns(print=True)), 2)
        self.assertEqual(out.getvalue(), "")

    def test_wrong_shape_is_a_clear_error_and_keeps_the_file(self) -> None:
        target = Path(self.tmp) / ".mcp.json"
        for text in (
            "null",
            "[]",
            '{"mcpServers": null}',
            '{"mcpServers": []}',
            '{"mcpServers": {"flox": {"command": "flox-mcp", "env": "x"}}}',
        ):
            for flags in ({}, {"print": True}):
                with self.subTest(text=text, **flags):
                    target.write_text(text)
                    with self.assertRaises(SystemExit) as ctx:
                        cli.cmd_init(_ns(**flags))
                    # Not the bare name: the path has to say which file.
                    self.assertIn(str(Path.cwd() / ".mcp.json"),
                                  str(ctx.exception))
                    self.assertEqual(target.read_text(), text)

    def test_keeps_a_flox_entry_with_args_that_are_no_list(self) -> None:
        odd = {"command": "flox-mcp", "args": 5}
        target = Path(self.tmp) / ".mcp.json"
        target.write_text(json.dumps({"mcpServers": {"flox": odd}}))
        self.assertEqual(cli.cmd_init(_ns()), 0)
        self.assertEqual(
            json.loads(target.read_text())["mcpServers"]["flox"], odd)


@unittest.skipUnless(os.name == "posix", "file modes are a POSIX feature")
class ConfigFileModeTests(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory(prefix="lrvx-mcp-mode-")
        self.addCleanup(tmp.cleanup)
        self.addCleanup(os.chdir, os.getcwd())
        self.addCleanup(os.umask, os.umask(0o022))
        os.chdir(tmp.name)
        self.target = Path(tmp.name) / ".mcp.json"

    def _mode(self) -> int:
        return self.target.stat().st_mode & 0o777

    def test_new_file_with_a_token_is_private(self) -> None:
        self.assertEqual(cli.cmd_init(_ns(token="secret")), 0)
        self.assertEqual(self._mode(), 0o600)

    def test_new_file_is_private_from_the_moment_it_is_created(self) -> None:
        modes = []
        real_open = os.open

        def spy(*args, **kwargs) -> int:
            fd = real_open(*args, **kwargs)
            modes.append(os.fstat(fd).st_mode & 0o777)
            return fd

        with patch.object(cli.os, "open", spy):
            cli.cmd_init(_ns(token="secret"))
        self.assertEqual(modes, [0o600])

    def test_existing_file_becomes_private_with_a_token(self) -> None:
        self.target.write_text('{"mcpServers": {}}')
        self.target.chmod(0o644)
        self.assertEqual(cli.cmd_init(_ns(token="secret")), 0)
        self.assertEqual(self._mode(), 0o600)

    def test_token_of_a_replaced_flox_entry_makes_the_file_private(
            self) -> None:
        self.target.write_text(json.dumps({"mcpServers": {"flox": {
            "command": "flox-mcp", "env": {"FLOX_CONTROL_TOKEN": "old"}}}}))
        self.target.chmod(0o644)
        self.assertEqual(cli.cmd_init(_ns()), 0)
        self.assertEqual(self._mode(), 0o600)

    def test_file_without_a_token_keeps_the_usual_mode(self) -> None:
        self.assertEqual(cli.cmd_init(_ns()), 0)
        self.assertEqual(self._mode(), 0o644)


class DispatcherTests(unittest.TestCase):
    """The `lrvx-mcp` entry point preserves back-compat: bare invocation
    must still launch the server, because that's what every MCP-client
    config in the wild calls.

    These tests stub out the real ``lrvx_mcp.server`` module so they
    don't require the optional ``mcp`` dependency to be installed.
    """

    def setUp(self) -> None:
        import types
        self._real_server = sys.modules.get("lrvx_mcp.server")
        stub = types.ModuleType("lrvx_mcp.server")
        stub.main = lambda: 0  # type: ignore[attr-defined]
        sys.modules["lrvx_mcp.server"] = stub

    def tearDown(self) -> None:
        if self._real_server is None:
            sys.modules.pop("lrvx_mcp.server", None)
        else:
            sys.modules["lrvx_mcp.server"] = self._real_server

    def test_no_args_calls_server_main(self) -> None:
        with patch.object(
                sys.modules["lrvx_mcp.server"], "main",
                return_value=0) as mock_serve:
            rc = cli.main([])
        self.assertEqual(rc, 0)
        mock_serve.assert_called_once()

    def test_serve_subcommand_calls_server_main(self) -> None:
        with patch.object(
                sys.modules["lrvx_mcp.server"], "main",
                return_value=0) as mock_serve:
            rc = cli.main(["serve"])
        self.assertEqual(rc, 0)
        mock_serve.assert_called_once()

    def test_unknown_command_is_an_error_and_does_not_start_the_server(
            self) -> None:
        for command in ("int", "--serve"):
            with self.subTest(command=command), patch.object(
                    sys.modules["lrvx_mcp.server"], "main",
                    return_value=0) as mock_serve:
                err = io.StringIO()
                with contextlib.redirect_stderr(err), \
                        self.assertRaises(SystemExit) as ctx:
                    cli.main([command])
                self.assertEqual(ctx.exception.code, 2)
                self.assertIn("lrvx-mcp", err.getvalue())
                mock_serve.assert_not_called()

    def test_python_dash_m_runs_the_cli(self) -> None:
        # `init --print` needs no MCP SDK and writes nothing.
        out = subprocess.run(
            [sys.executable, "-m", "lrvx_mcp", "init", "--print"],
            capture_output=True, text=True, cwd=tempfile.gettempdir(),
            env=dict(os.environ, PYTHONPATH=str(REPO_ROOT / "mcp")))
        self.assertEqual(out.returncode, 0, out.stderr)
        self.assertIn("lrvx", json.loads(out.stdout)["mcpServers"])


class CliHelpTests(unittest.TestCase):
    def test_help_prints_usage_and_does_not_start_the_server(self) -> None:
        import contextlib
        import io

        for flag in ("--help", "-h", "help"):
            with self.subTest(flag=flag):
                out = io.StringIO()
                with contextlib.redirect_stdout(out):
                    rc = cli.main([flag])
                self.assertEqual(rc, 0)
                self.assertIn("usage: lrvx-mcp", out.getvalue())
                self.assertIn("init", out.getvalue())
                self.assertIn("serve", out.getvalue())

    def test_version_prints_version_and_does_not_start_the_server(
            self) -> None:
        import contextlib
        import io
        from lrvx_mcp import __version__

        for flag in ("--version", "-V"):
            with self.subTest(flag=flag):
                out = io.StringIO()
                with contextlib.redirect_stdout(out):
                    rc = cli.main([flag])
                self.assertEqual(rc, 0)
                self.assertEqual(out.getvalue().strip(), f"lrvx-mcp {__version__}")


if __name__ == "__main__":  # pragma: no cover
    unittest.main()
