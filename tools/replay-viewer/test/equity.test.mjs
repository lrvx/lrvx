// Each symbol is valued at the price of its own last fill.
import { test } from 'node:test';
import assert from 'node:assert/strict';
import { loadModule } from './load-module.mjs';

const { equityCurve } = await loadModule('equity.ts');

const fill = (ts, symbol_id, side, qty, price, fee = 0) => ({
  run_ts_ns: BigInt(ts), symbol_id, side, qty, price, fee,
});

test('two symbols: a fill of one does not move the value of the other', () => {
  const points = equityCurve([fill(1, 1, 0, 1, 100_000), fill(2, 2, 0, 1, 3_000)]);
  assert.deepEqual(points, [{ ts: 1n, equity: 0 }, { ts: 2n, equity: 0 }]);
});

test('profit, loss, fees and a short position', () => {
  const points = equityCurve([
    fill(1, 1, 0, 2, 100, 1), // buy 2 at 100, fee 1
    fill(2, 2, 1, 1, 50), // sell 1 short at 50
    fill(3, 1, 1, 1, 110), // symbol 1 is now at 110: +10 closed, +10 open
    fill(4, 2, 0, 1, 45), // short closed: +5
  ]);
  assert.deepEqual(points.map((p) => p.equity), [-1, -1, 19, 24]);
});

test('a run with 300,000 fills', () => {
  const fills = Array.from({ length: 300_000 }, (_, i) => fill(i, i % 2, i % 4 < 2 ? 0 : 1, 1, 100));
  assert.equal(equityCurve(fills).length, 300_000);
});
