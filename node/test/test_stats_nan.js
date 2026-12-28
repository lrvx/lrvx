// node/test/test_stats_nan.js
//
// permutationTest, bootstrapCI, profitFactor and winRate with a NaN, an
// infinity, an empty group and no resamples (#888). One NaN made permutationTest report p = 0,
// the strongest possible result, and bootstrapCI crashed the process with
// samples = 0. The same data and p-value are checked in C++
// (tests/test_optimization_stats.cpp) and Python
// (python/tests/test_stats_nan.py), so the three agree.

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

const clean = new Float64Array([0.1, -0.2, 0.3, 0.05, -0.1]);
const withNaN = new Float64Array([0.1, -0.2, NaN, 0.05, -0.1]);
const empty = new Float64Array(0);

check('permutationTest: a NaN in either group gives NaN', () => {
  assert.ok(Number.isNaN(lrvx.permutationTest(withNaN, clean, 1000)));
  assert.ok(Number.isNaN(lrvx.permutationTest(clean, withNaN, 1000)));
});

check('permutationTest: an infinity in either group gives NaN', () => {
  for (const value of [Infinity, -Infinity]) {
    const withInf = new Float64Array([0.1, -0.2, value, 0.05, -0.1]);
    assert.ok(Number.isNaN(lrvx.permutationTest(withInf, clean, 1000)));
    assert.ok(Number.isNaN(lrvx.permutationTest(clean, withInf, 1000)));
  }
});

check('permutationTest: an empty group gives NaN', () => {
  assert.ok(Number.isNaN(lrvx.permutationTest(empty, clean, 1000)));
  assert.ok(Number.isNaN(lrvx.permutationTest(clean, empty, 1000)));
});

check('permutationTest: 0 permutations gives NaN', () => {
  assert.ok(Number.isNaN(lrvx.permutationTest(clean, clean, 0)));
});

check('permutationTest: far apart groups give 1 / (n + 1)', () => {
  const a = new Float64Array(50);
  const b = new Float64Array(50);
  for (let i = 0; i < 50; i++) {
    a[i] = 0.01 * i;
    b[i] = 100 + 0.01 * i;
  }
  assert.strictEqual(lrvx.permutationTest(a, b, 1000), 1 / 1001);
});

check('permutationTest: same p-value as C++ and Python', () => {
  const g1 = new Float64Array([0.3, -0.1, 0.2, 0.5, -0.4, 0.1, 0.0, 0.25]);
  const g2 = new Float64Array([0.35, 0.2, -0.05, 0.6, 0.1, 0.15, 0.4, 0.05]);
  assert.strictEqual(lrvx.permutationTest(g1, g2, 2000), 686 / 2001);
});

check('bootstrapCI: a NaN gives NaN for every bound', () => {
  const ci = lrvx.bootstrapCI(withNaN, 0.95, 1000);
  assert.ok(Number.isNaN(ci.lower) && Number.isNaN(ci.median) && Number.isNaN(ci.upper));
});

check('bootstrapCI: an infinity or a NaN level gives NaN for every bound', () => {
  const withInf = new Float64Array([0.1, Infinity, 0.3, -Infinity, -0.1]);
  for (const ci of [lrvx.bootstrapCI(withInf, 0.95, 1000), lrvx.bootstrapCI(clean, NaN, 1000)]) {
    assert.ok(Number.isNaN(ci.lower) && Number.isNaN(ci.median) && Number.isNaN(ci.upper));
  }
});

check('bootstrapCI: 0 samples or no data gives NaN instead of crashing', () => {
  for (const ci of [lrvx.bootstrapCI(clean, 0.95, 0), lrvx.bootstrapCI(empty, 0.95, 1000)]) {
    assert.ok(Number.isNaN(ci.lower) && Number.isNaN(ci.median) && Number.isNaN(ci.upper));
  }
});

check('profitFactor and winRate: a NaN gives NaN', () => {
  const pnl = new Float64Array([1, NaN, 2, -2, 3]);
  assert.ok(Number.isNaN(lrvx.profitFactor(pnl)));
  assert.ok(Number.isNaN(lrvx.winRate(pnl)));
});

console.log(`\n${passed} passed`);
