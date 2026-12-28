"""`lrvx bundle pack` packs the slippage it is given, and refuses one it
cannot pack."""
from __future__ import annotations

import contextlib
import io
import json
import shutil
import sys
import tarfile
import tempfile
import unittest
import warnings
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
for cand in ("build/python", "build-py312/python"):
    p = REPO_ROOT / cand
    if p.is_dir():
        sys.path.insert(0, str(p))
        break

import lrvx  # noqa: E402

from lrvx import bundle, cli, tape  # noqa: E402


_STRATEGY_SOURCE = '''
"""Fires one market BUY on the first trade."""
import lrvx


class FirstTradeBuy(lrvx.Strategy):
    def __init__(self, symbols, qty=1.0):
        super().__init__(symbols)
        self.qty = qty
        self._fired = False

    def on_trade(self, ctx, trade):
        if self._fired:
            return
        self._fired = True
        self.market_buy(self.qty)
'''

# Every trade is at this price, so the market price of the fill is known.
MARKET = 100.0


def _write_tape(dir_: Path) -> Path:
    out = dir_ / "tape"
    out.mkdir()
    registry = lrvx.SymbolRegistry()
    sym = int(registry.add_symbol("bundle", "BTCUSDT", tick_size=0.5))
    recorder = tape.make_recorder_hook(out)
    runner = lrvx.Runner(registry, on_signal=lambda _: None)
    runner.set_market_data_recorder(recorder)
    runner.start()
    for i in range(3):
        runner.on_trade(sym, MARKET, 1.0, True, (i + 1) * 1_000_000_000)
    runner.stop()
    recorder.close()
    return out


def _rewrite_manifest(bundle_path: Path, dest: Path, edit) -> None:
    with tarfile.open(bundle_path, "r") as src, tarfile.open(dest, "w") as dst:
        for member in src.getmembers():
            data = src.extractfile(member) if member.isfile() else None
            if member.name == "manifest.json":
                manifest = json.loads(data.read())
                edit(manifest)
                raw = json.dumps(manifest, indent=2, sort_keys=True).encode("utf-8")
                member = tarfile.TarInfo(member.name)
                member.size = len(raw)
                data = io.BytesIO(raw)
            dst.addfile(member, fileobj=data)


class BundlePackSlippageTests(unittest.TestCase):
    def setUp(self) -> None:
        self.work = Path(tempfile.mkdtemp(prefix="lrvx_bundle_slip_"))
        self.strategy = self.work / "strategy.py"
        self.strategy.write_text(_STRATEGY_SOURCE)
        self.tape_dir = _write_tape(self.work)
        self.n = 0

    def tearDown(self) -> None:
        shutil.rmtree(self.work, ignore_errors=True)

    def _pack(self, *options: str):
        """Run `lrvx bundle pack` with these options; returns the exit code,
        stderr and the bundle's path."""
        self.n += 1
        out = self.work / f"b{self.n}.tar"
        argv = ["bundle", "pack", "--strategy", str(self.strategy),
                "--tape", str(self.tape_dir), "--output", str(out), *options]
        err = io.StringIO()
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(err):
            code = cli.main(argv)
        return code, err.getvalue(), out

    def _manifest(self, path: Path) -> dict:
        with tarfile.open(path, "r") as tf:
            member = next(m for m in tf.getmembers() if m.name.endswith("manifest.json"))
            return json.loads(tf.extractfile(member).read())

    def _fill_price(self, path: Path) -> float:
        with warnings.catch_warnings():
            warnings.simplefilter("ignore", bundle.BundleTrustWarning)
            res = bundle.validate_bundle(path)
        self.assertTrue(res.matches, res.diff)
        self.assertEqual(res.expected["fill_count"], 1)
        return res.expected["fills"][0]["price"]

    def test_no_slippage_fills_at_the_market(self) -> None:
        code, err, out = self._pack()
        self.assertEqual(code, 0, err)
        self.assertEqual(self._manifest(out)["slippage_params"], {})
        self.assertAlmostEqual(self._fill_price(out), MARKET)

    def test_fixed_ticks_moves_the_fill_by_its_ticks(self) -> None:
        code, err, out = self._pack("--slippage-model", "fixed_ticks",
                                    "--slippage-ticks", "3", "--tick-size", "0.5")
        self.assertEqual(code, 0, err)
        self.assertEqual(self._manifest(out)["slippage_params"],
                         {"ticks": 3, "tick_size": 0.5})
        self.assertAlmostEqual(self._fill_price(out), MARKET + 3 * 0.5)

    def test_fixed_bps_moves_the_fill_by_its_bps(self) -> None:
        code, err, out = self._pack("--slippage-model", "fixed_bps", "--slippage-bps", "25")
        self.assertEqual(code, 0, err)
        self.assertEqual(self._manifest(out)["slippage_params"], {"bps": 25.0})
        self.assertAlmostEqual(self._fill_price(out), MARKET * (1 + 25e-4))

    def test_pack_bundle_refuses_volume_impact(self) -> None:
        out = self.work / "direct.tar"
        with self.assertRaisesRegex(ValueError, "no order book"):
            bundle.pack_bundle(
                strategy=self.strategy, tape=self.tape_dir, output=out,
                config={"slippage_model": "volume_impact",
                        "slippage_params": {"impact_coeff": 0.2}})
        self.assertFalse(out.exists(), "a refused pack writes no bundle")

    def test_a_bundle_packed_with_volume_impact_still_replays(self) -> None:
        # Packed before pack refused the model: the manifest names it with
        # its coefficient, and the run it recorded has no slippage.
        code, err, packed = self._pack()
        self.assertEqual(code, 0, err)
        old = self.work / "old.tar"

        def edit(manifest: dict) -> None:
            manifest["slippage_model"] = "volume_impact"
            manifest["slippage_params"] = {"impact_coeff": 0.2}

        _rewrite_manifest(packed, old, edit)
        self.assertEqual(self._manifest(old)["slippage_model"], "volume_impact")
        self.assertAlmostEqual(self._fill_price(old), MARKET)

    def test_refused_combinations(self) -> None:
        cases = [
            # The model's size is missing.
            (["--slippage-model", "fixed_ticks", "--tick-size", "0.5"], "needs --slippage-ticks"),
            (["--slippage-model", "fixed_bps"], "needs --slippage-bps"),
            # volume_impact, which a bundle has no order book for.
            (["--slippage-model", "volume_impact"], "no order book"),
            # fixed_ticks has no price for a tick.
            (["--slippage-model", "fixed_ticks", "--slippage-ticks", "2"], "needs --tick-size"),
            # The size is zero or negative.
            (["--slippage-model", "fixed_ticks", "--slippage-ticks", "0", "--tick-size", "0.5"],
             "--slippage-ticks must be positive"),
            (["--slippage-model", "fixed_ticks", "--slippage-ticks", "-1", "--tick-size", "0.5"],
             "--slippage-ticks must be positive"),
            (["--slippage-model", "fixed_bps", "--slippage-bps", "0"],
             "--slippage-bps must be positive"),
            (["--slippage-model", "fixed_bps", "--slippage-bps", "nan"],
             "--slippage-bps must be positive"),
            # An option of another model.
            (["--slippage-bps", "5"], "--slippage-bps has no effect with --slippage-model none"),
            (["--slippage-model", "fixed_bps", "--slippage-bps", "5", "--slippage-ticks", "1"],
             "--slippage-ticks has no effect with --slippage-model fixed_bps"),
            (["--slippage-model", "fixed_ticks", "--slippage-ticks", "1", "--tick-size", "0.5",
              "--slippage-bps", "5"],
             "--slippage-bps has no effect with --slippage-model fixed_ticks"),
            (["--slippage-model", "volume_impact", "--slippage-bps", "5"],
             "--slippage-bps has no effect with --slippage-model volume_impact"),
        ]
        for options, message in cases:
            with self.subTest(options=options):
                code, err, out = self._pack(*options)
                self.assertEqual(code, 2)
                self.assertIn(message, err)
                self.assertFalse(out.exists(), "a refused pack writes no bundle")


if __name__ == "__main__":
    unittest.main()
