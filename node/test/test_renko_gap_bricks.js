// node/test/test_renko_gap_bricks.js
//
// Node-side parity for the Renko gap-synthesis fix (see
// python/tests/test_renko_gap_bricks.py and the RenkoBarPolicyTest cases in
// tests/test_bar_aggregator.cpp): a trade that gaps past more than one brick
// width used to collapse into a single zero-range bar, silently dropping
// every brick in between. It also doubles as the regression test for
// agg_renko_bars() sizing its output buffer to the trade count -- a bug that
// gap synthesis exposed (Renko can now emit more bars than there were
// trades) and that a debug build under AddressSanitizer turns into a
// heap-buffer-overflow read; see node/src/aggregators.h.
//
// Node's aggregate*Bars functions go through the shared C ABI aggregator
// (lrvx_aggregate_renko_bars). Python's pybind11 batch path
// (python/aggregator_bindings.h) used to disagree with it: Python flushed
// the still-open trailing bar and Node never did, so Python's count ran
// one higher than Node's on identical input. That gap is closed -- neither
// path returns the trailing bar now. Bar carries no closed/open flag, so
// returning the still-forming bar would hand the caller something
// indistinguishable from a real closed one, even though its high/low/
// close can still change on the next trade; dropping it is the only
// choice that doesn't forge a close. See python/tests/test_renko_gap_bricks.py
// for the same counts asserted on the Python side.

const assert = require('assert');
const path = require('path');
const lrvx = require(path.join(__dirname, '..'));

let passed = 0;

function check(label, fn) {
  try {
    fn();
    console.log(`  ok  ${label}`);
    passed++;
  } catch (e) {
    console.error(`  FAIL  ${label}: ${e.message}`);
    process.exitCode = 1;
  }
}

check('aggregateRenkoBars synthesizes the bricks a 5.5-brick gap spans', () => {
  const ts = new Float64Array([0, 1e9]);
  const px = new Float64Array([100.0, 155.0]); // gaps 5.5 bricks past 100
  const qty = new Float64Array([1.0, 1.0]);
  const ib = new Uint8Array([1, 1]);

  const bars = lrvx.aggregateRenkoBars(ts, px, qty, ib, 10.0);

  // The real bar (100 -> 110, closed at the first boundary the gapping
  // trade crossed) plus 4 synthesized bricks -- 5 bars. No bar for the new
  // brick the C ABI leaves open at 150; see the file comment.
  assert.strictEqual(bars.length, 5, '1 real + 4 synthesized bricks');

  assert.strictEqual(bars[0].open, 100);
  assert.strictEqual(bars[0].close, 110);

  const expectedOpens = [110, 120, 130, 140];
  const expectedCloses = [120, 130, 140, 150];
  for (let i = 0; i < 4; i++) {
    assert.strictEqual(bars[i + 1].open, expectedOpens[i], `brick ${i} open`);
    assert.strictEqual(bars[i + 1].close, expectedCloses[i], `brick ${i} close`);
  }
});

check('aggregateRenkoBars leaves an ordinary single-brick close alone', () => {
  const ts = new Float64Array([0, 1e9]);
  const px = new Float64Array([100.0, 114.0]); // 1.4 bricks -- one whole brick
  const qty = new Float64Array([1.0, 1.0]);
  const ib = new Uint8Array([1, 1]);

  const bars = lrvx.aggregateRenkoBars(ts, px, qty, ib, 10.0);

  assert.strictEqual(bars.length, 1, 'one closed brick, no trailing bar for the open one at 110 -> 114');
  assert.strictEqual(bars[0].open, 100);
  assert.strictEqual(bars[0].close, 110, 'a brick closes at its boundary, not at the crossing trade');
});

// A brick size the C function refuses used to come back as [], the same
// value an empty input gives, because the wrapper never read the recorded
// error. Python raises ValueError for the same call (#711).
function renkoTape() {
  return [
    new Float64Array([1e9, 2e9, 3e9, 4e9]),
    new Float64Array([100.0, 101.0, 102.0, 103.0]),
    new Float64Array([1.0, 1.0, 1.0, 1.0]),
    new Uint8Array([1, 1, 1, 1]),
  ];
}

for (const [brick, printed] of [[0, '0'], [-10, '-10'], [4e-9, '4e-09']]) {
  check(`aggregateRenkoBars refuses a brick size of ${brick} with an Error`, () => {
    assert.throws(
      () => lrvx.aggregateRenkoBars(...renkoTape(), brick),
      (e) => e instanceof Error && e.message.includes('brick_size') && e.message.endsWith(`got ${printed}`),
    );
  });
}

check('aggregateRenkoBars returns its bars right after a refused call', () => {
  assert.throws(() => lrvx.aggregateRenkoBars(...renkoTape(), 0));
  const bars = lrvx.aggregateRenkoBars(...renkoTape(), 1.0);
  // 100 -> 101 -> 102 -> 103 closes three one-point bricks.
  assert.strictEqual(bars.length, 3);
  assert.strictEqual(bars[0].open, 100);
  assert.strictEqual(bars[2].close, 103);
});

check('aggregateRenkoBars still returns [] for an empty input', () => {
  const empty = [new Float64Array(0), new Float64Array(0), new Float64Array(0), new Uint8Array(0)];
  assert.deepStrictEqual(lrvx.aggregateRenkoBars(...empty, 1.0), []);
});

// The tick wrapper divided by the tick count to size its buffer before the
// C function could refuse it, so 0 killed the process with SIGFPE.
check('aggregateTickBars refuses a tick count of 0 instead of crashing', () => {
  assert.throws(
    () => lrvx.aggregateTickBars(...renkoTape(), 0),
    (e) => e instanceof RangeError && e.message.includes('tick_count'),
  );
});

// The other four refuse a size of 0 too, since #716, #717 and #718.
for (const [fn, arg] of [
  ['aggregateTimeBars', 'interval_seconds'],
  ['aggregateVolumeBars', 'volume_threshold'],
  ['aggregateRangeBars', 'range_size'],
  ['aggregateHeikinAshiBars', 'interval_seconds'],
]) {
  check(`${fn} refuses a size of 0 with a RangeError naming ${arg}`, () => {
    assert.throws(
      () => lrvx[fn](...renkoTape(), 0),
      (e) => e instanceof RangeError && e.message.includes(arg),
    );
  });
}

const TOTAL = 12;
if (passed === TOTAL && process.exitCode === undefined) {
  console.log(`${passed}/${TOTAL} passed`);
}
