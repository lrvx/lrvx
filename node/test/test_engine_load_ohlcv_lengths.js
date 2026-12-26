'use strict';
/**
 * node/test/test_engine_load_ohlcv_lengths.js -- Engine.loadOhlcv refuses
 * columns whose length differs from ts (#768).
 *
 * loadOhlcv (node/src/engine.h) took the bar count from ts alone and read
 * the other five columns over [0, ts.length). A shorter column was read
 * past its end, and the engine kept bars made from memory that was not in
 * the array. Now each column is compared with ts first: a mismatch throws
 * a RangeError naming the column and both lengths, and the engine keeps
 * the data it had before the call.
 *
 * Run from repo root:
 *   cd node && node test/test_engine_load_ohlcv_lengths.js
 */

const path = require('path');
const lrvx = require(path.join(__dirname, '..'));

let passed = 0;
let failed = 0;
function check(cond, msg) {
  if (cond) { passed++; console.log(`  ok  ${msg}`); }
  else { failed++; console.error(`  FAIL  ${msg}`); }
}

const N = 20;
const COLUMNS = ['open', 'high', 'low', 'close', 'volume'];

function bars(n, price) {
  return {
    ts: Float64Array.from({ length: n }, (_, i) => 1767225600 + i * 60),
    open: new Float64Array(n).fill(price),
    high: new Float64Array(n).fill(price + 1),
    low: new Float64Array(n).fill(price - 1),
    close: new Float64Array(n).fill(price),
    volume: new Float64Array(n).fill(10),
  };
}

function thrown(fn) {
  try { fn(); } catch (e) { return e; }
  return null;
}

// Each column, shorter and longer than ts, on an engine with no data.
for (const column of COLUMNS) {
  for (const length of [N - 5, N + 5]) {
    const engine = new lrvx.Engine(1000, 0);
    const input = bars(N, 100);
    input[column] = new Float64Array(length).fill(100);
    const err = thrown(() => engine.loadOhlcv(input, 'BTC'));
    const what = `${column} with ${length} values against ts with ${N}`;
    check(err instanceof RangeError, `${what}: throws a RangeError`);
    check(err !== null && err.message.includes(column), `${what}: the message names ${column}`);
    check(err !== null && err.message.includes(String(length)) && err.message.includes(String(N)),
          `${what}: the message gives both lengths`);
    check(engine.symbols.length === 0, `${what}: no symbol is added`);
  }
}

// A refused call keeps the bars that were loaded before it.
{
  const engine = new lrvx.Engine(1000, 0);
  engine.loadOhlcv(bars(N, 100), 'BTC');
  const input = bars(2 * N, 200);
  input.close = new Float64Array(N).fill(200);
  const err = thrown(() => engine.loadOhlcv(input, 'BTC'));
  check(err instanceof RangeError, 'reloading with a short close throws a RangeError');
  check(engine.barCount('BTC') === N, 'the symbol keeps its earlier bar count');
  check(engine.close('BTC').every((c) => c === 100), 'the symbol keeps its earlier closes');
  check(engine.symbols.length === 1, 'no other symbol is added');
}

// Columns of the same length still load.
{
  const engine = new lrvx.Engine(1000, 0);
  engine.loadOhlcv(bars(N, 100), 'BTC');
  check(engine.barCount('BTC') === N, 'matching columns load every bar');
  check(engine.close('BTC').length === N && engine.close('BTC')[N - 1] === 100,
        'matching columns keep their closes');
}

console.log(`\n${passed} check(s) passed, ${failed} failed`);
process.exit(failed === 0 ? 0 : 1);
