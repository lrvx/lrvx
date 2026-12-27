'use strict';
/**
 * node/test/test_bar_threshold_param.js -- barTypeParam of volume, Renko and
 * range bars.
 *
 *   - For these three kinds barTypeParam is the threshold as a raw
 *     fixed-point value (1e-8 units): a volume threshold of 0.5 is 50000000
 *     and 0.2 is 20000000, and the two rings are read back separately.
 *   - Past 2^53 a Number cannot hold every raw value. A volume threshold of
 *     100 million is 10^16: the bar's barTypeParam arrives as a Number,
 *     lastClosedBar refuses a Number that large, and BigInt(bar.barTypeParam)
 *     reads the ring, through lastClosedBar, lastNClosedBars and grid().
 *
 * Run from repo root:
 *   cd node && node test/test_bar_threshold_param.js
 */

const path = require('path');
const lrvx = require(path.join(__dirname, '..'));

let passed = 0;
let failed = 0;
function check(cond, msg) {
  if (cond) { passed++; console.log(`  ok  ${msg}`); }
  else { failed++; console.error(`  FAIL  ${msg}`); }
}

const VOLUME = 2;
const MIN = 60000000000n;
const RAW = 100000000;  // 1e8: one unit of threshold as a raw value

function rig() {
  const reg = new lrvx.SymbolRegistry();
  const sym = reg.addSymbol('test', 'VOL', 0.01);
  const runner = new lrvx.Runner(reg, () => {});
  const r = {emit: null, sym, seen: []};
  runner.addStrategy({
    symbols: [sym],
    onBar(_ctx, bar, emit) { r.emit = emit; r.seen.push(bar.barTypeParam); },
  });
  runner.start();
  r.push = (i, close, barTypeParam) => {
    runner.onBar(sym, {open: close, high: close, low: close, close, volume: 1,
                       barType: VOLUME, barTypeParam,
                       startTimeNs: BigInt(i) * MIN, endTimeNs: BigInt(i + 1) * MIN});
  };
  r.stop = () => runner.stop();
  return r;
}

console.log('=== thresholds 0.5 and 0.2 are two rings ===');
{
  const r = rig();
  const half = 0.5 * RAW;
  const fifth = 0.2 * RAW;
  r.push(0, 101, half);
  r.push(1, 102, fifth);
  r.push(2, 103, fifth);
  check(r.seen[0] === 50000000 && r.seen[1] === 20000000,
        `the strategy sees barTypeParam 50000000 and 20000000 (${r.seen})`);
  const a = r.emit.lastNClosedBars(r.sym, VOLUME, half, 10).map((b) => b.close);
  const b = r.emit.lastNClosedBars(r.sym, VOLUME, fifth, 10).map((b) => b.close);
  check(a.length === 1 && a[0] === 101, `the 0.5 ring holds only its bar (${a})`);
  check(b.length === 2 && b[0] === 102 && b[1] === 103, `the 0.2 ring holds only its bars (${b})`);
  r.stop();
}

console.log('=== a volume threshold of 100 million passes 2^53 ===');
{
  const r = rig();
  const raw = 100000000n * 100000000n;  // 10^16
  r.push(0, 104, raw);
  const seen = r.seen[0];
  check(typeof seen === 'number', `barTypeParam arrives as a number (${typeof seen})`);
  check(BigInt(seen) === raw, `BigInt(bar.barTypeParam) is the raw threshold (${BigInt(seen)})`);
  let refused = null;
  try { r.emit.lastClosedBar(r.sym, VOLUME, seen); } catch (e) { refused = e; }
  check(refused instanceof TypeError,
        `lastClosedBar refuses a Number past 2^53 (${refused && refused.message})`);
  const bar = r.emit.lastClosedBar(r.sym, VOLUME, BigInt(seen));
  check(bar !== null && bar.close === 104, 'lastClosedBar with BigInt(bar.barTypeParam) reads the bar');
  const n = r.emit.lastNClosedBars(r.sym, VOLUME, raw, 5);
  check(n.length === 1 && n[0].close === 104, 'lastNClosedBars takes the BigInt too');
  const g = lrvx.composite.grid(r.emit, [r.sym], [[VOLUME, raw]]).close();
  const cell = g.get(r.sym, VOLUME, raw);
  check(cell !== undefined && cell.value() === 104, 'grid() keeps the BigInt and reads the bar');
  check(g.keys()[0].param === raw, `the grid key holds the BigInt as given (${g.keys()[0].param})`);
  r.stop();
}

console.log(`\n${passed} passed, ${failed} failed`);
if (failed > 0) process.exit(1);
