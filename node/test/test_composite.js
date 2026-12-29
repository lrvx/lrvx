// Composite-condition DSL parity test for the Node binding.
// The DSL is pure JavaScript sugar built on top of `lastNClosedBars`,
// so we drive it with a fake strategy holding a synthetic bar ring.
// End-to-end engine integration is exercised by the QuickJS suite in
// tests/test_quickjs.cpp and by the pybind11 tests under
// python/tests/test_composite_conditions.py — same DSL shape, same
// inputs.

const { when, BAR_TYPE_TIME } = require('../lib/composite');

function check(label, ok) {
  if (!ok) { console.error('FAIL: ' + label); process.exit(1); }
  console.log('ok: ' + label);
}

function makeBar(close) { return { close, open: close, high: close, low: close, volume: 0 }; }

function fakeStrat(bars) {
  return {
    lastNClosedBars(_sym, _bt, _param, n) {
      return bars.slice(Math.max(0, bars.length - n));
    },
  };
}

const M1 = 60 * 1000000000;

// Climbing series: 100, 101.5, 103, ..., 110.5
const climbing = [];
for (let i = 0; i < 8; i++) climbing.push(makeBar(100 + i * 1.5));
const climbStrat = fakeStrat(climbing);

const fast = when(climbStrat, 1, BAR_TYPE_TIME, M1).ema(3);
const slow = when(climbStrat, 1, BAR_TYPE_TIME, M1).ema(6);
check('fast EMA ready', fast.isReady());
check('slow EMA ready', slow.isReady());
check('fast > slow on uptrend', fast.gt(slow).value());
check('fast < slow inverts', !fast.lt(slow).value());

const rsi = when(climbStrat, 1, BAR_TYPE_TIME, M1).rsi(3);
check('rsi ready', rsi.isReady());
check('rsi above 80 on monotone climb', rsi.value() > 80);

// Logical composition.
const aboveHundred = when(climbStrat, 1, BAR_TYPE_TIME, M1).close().gt(99);
check('and: cross && above', fast.gt(slow).and(aboveHundred).value());
check('or: cross || above', fast.gt(slow).or(aboveHundred).value());
check('not: !(cross down)', !fast.lt(slow).not().value() === false);

// Warmup short-circuits before there are enough bars.
const emptyStrat = fakeStrat([]);
const emptyFast = when(emptyStrat, 1, BAR_TYPE_TIME, M1).ema(3);
check('empty ring not ready', !emptyFast.isReady());

// Warm-up contract: value() of a condition is false until every indicator in
// its tree is ready. `ready` has one leaf, `waiting` needs a second bar.
function conditions(strat) {
  const close = when(strat, 1, BAR_TYPE_TIME, M1).close();
  const sma = when(strat, 1, BAR_TYPE_TIME, M1).sma(2);
  const ready = close.gt(0);
  const waiting = close.gt(sma);
  return {
    lt: close.lt(sma),
    le: close.le(sma),
    gt: waiting,
    ge: close.ge(sma),
    eq: close.eq(sma),
    ne: close.ne(sma),
    'not': waiting.not(),
    'not not': waiting.not().not(),
    'a.and(b)': ready.and(waiting),
    'a.or(b)': ready.or(waiting),
    'b.or(a)': waiting.or(ready),
    'a.and(b).not()': ready.and(waiting).not(),
    'a.or(b).not()': ready.or(waiting).not(),
    'a.and(b.not())': ready.and(waiting.not()),
    'a.or(b.not())': ready.or(waiting.not()),
  };
}

const oneBar = conditions(fakeStrat([makeBar(100)]));
for (const [name, cond] of Object.entries(oneBar)) {
  check(`one bar: ${name} not ready`, cond.isReady() === false);
  check(`one bar: ${name} is false`, cond.value() === false);
}

// Two bars, close 102 and sma(2) 101.
const twoBars = conditions(fakeStrat([makeBar(100), makeBar(102)]));
const expected = {
  lt: false, le: false, gt: true, ge: true, eq: false, ne: true,
  'not': false, 'not not': true,
  'a.and(b)': true, 'a.or(b)': true, 'b.or(a)': true,
  'a.and(b).not()': false, 'a.or(b).not()': false,
  'a.and(b.not())': false, 'a.or(b.not())': true,
};
for (const [name, cond] of Object.entries(twoBars)) {
  check(`two bars: ${name} ready`, cond.isReady() === true);
  check(`two bars: ${name} is ${expected[name]}`, cond.value() === expected[name]);
}

// Indicator-grid sugar.
const { grid } = require('../lib/composite');
const H1 = 3600 * 1000000000;
const g = grid(climbStrat, [1, 2], [M1, [BAR_TYPE_TIME, H1]]).ema(3);
check('grid size 2x2 = 4', g.size() === 4);
const btcM1 = g.get(1, BAR_TYPE_TIME, M1);
check('grid[(1, M1)] resolves', !!btcM1);
check('grid cell ready (uses fake ring)', btcM1.isReady());
const keys = g.keys();
check('grid keys length', keys.length === 4);
check('grid first key has symbol+param', keys[0].symbol === 1 && keys[0].param === M1);

// Ring capacity sizing (#952).
function makeCapacityStrat(opts = {}) {
  let capacity = opts.capacity !== undefined ? opts.capacity : 64;
  const maxCapacity = opts.maxCapacity !== undefined ? opts.maxCapacity : null;
  const rejectRaise = Boolean(opts.rejectRaise);
  const bars = [];
  const setCalls = [];
  return {
    setCalls,
    push(close) {
      bars.push(makeBar(close));
      while (bars.length > capacity) bars.shift();
    },
    barRingCapacity() { return capacity; },
    setBarRingCapacity(n) {
      setCalls.push(n);
      if (rejectRaise && n > capacity) throw new Error('bars have already arrived');
      let target = Math.max(1, n);
      if (maxCapacity !== null) target = Math.min(target, maxCapacity);
      capacity = target;
      while (bars.length > capacity) bars.shift();
    },
    lastNClosedBars(_sym, _bt, _param, n) {
      return bars.slice(Math.max(0, bars.length - n));
    },
  };
}

for (const [kind, period, expectedCap] of [
  ['sma', 64, 64],
  ['ema', 64, 64],
  ['rsi', 64, 65],
  ['sma', 65, 65],
  ['ema', 65, 65],
  ['rsi', 65, 66],
  ['sma', 200, 200],
  ['ema', 200, 200],
  ['rsi', 200, 201],
]) {
  const rs = makeCapacityStrat();
  const ind = when(rs, 1, BAR_TYPE_TIME, M1)[kind](period);
  check(`${kind}(${period}) raises capacity to ${expectedCap}`, rs.barRingCapacity() === expectedCap);
  if (expectedCap === 64) {
    check(`${kind}(${period}) does not call setter`, rs.setCalls.length === 0);
  }
  for (let i = 0; i < expectedCap - 1; i++) rs.push(100 + i);
  check(`${kind}(${period}) not ready at ${expectedCap - 1} bars`, !ind.isReady());
  rs.push(100 + expectedCap - 1);
  check(`${kind}(${period}) ready at ${expectedCap} bars`, ind.isReady());
  check(`${kind}(${period}) produces finite value`, Number.isFinite(ind.value()));
}

// Rule 1: never shrinks.
{
  const rs = makeCapacityStrat();
  when(rs, 1, BAR_TYPE_TIME, M1).ema(200);
  check('ema(200) sets capacity to 200', rs.barRingCapacity() === 200);
  const callsAfter = rs.setCalls.length;
  when(rs, 1, BAR_TYPE_TIME, M1).ema(50);
  when(rs, 1, BAR_TYPE_TIME, M1).sma(10);
  when(rs, 1, BAR_TYPE_TIME, M1).close();
  check('smaller indicators keep capacity 200 without calling setter',
        rs.barRingCapacity() === 200 && rs.setCalls.length === callsAfter);
}

// Rule 4: user-set larger capacity is kept.
{
  const rs = makeCapacityStrat({ capacity: 500 });
  when(rs, 1, BAR_TYPE_TIME, M1).ema(200);
  when(rs, 1, BAR_TYPE_TIME, M1).rsi(200);
  check('user capacity 500 preserved without calling setter',
        rs.barRingCapacity() === 500 && rs.setCalls.length === 0);
}

// Grid raises capacity.
{
  const rs = makeCapacityStrat();
  grid(rs, [1, 2], [M1, [BAR_TYPE_TIME, H1]]).ema(200);
  check('grid ema(200) raises capacity to 200 once',
        rs.barRingCapacity() === 200 && rs.setCalls.length === 1);
  const rsRsi = makeCapacityStrat();
  grid(rsRsi, [1], [M1]).rsi(64);
  check('grid rsi(64) raises capacity to 65', rsRsi.barRingCapacity() === 65);
}

// Rule 3: error names period and needed capacity when raising fails.
{
  const rejecting = makeCapacityStrat({ rejectRaise: true });
  let err = null;
  try { when(rejecting, 1, BAR_TYPE_TIME, M1).rsi(64); } catch (e) { err = e; }
  check('rejecting strategy throws naming period 64 and capacity 65',
        err !== null && err.message.includes('64') && err.message.includes('65') && !!err.cause);

  const capped = makeCapacityStrat({ maxCapacity: 64 });
  let capErr = null;
  try { when(capped, 1, BAR_TYPE_TIME, M1).ema(200); } catch (e) { capErr = e; }
  check('silently capped strategy throws naming period 200 and capacity 200',
        capErr !== null && capErr.message.includes('ema(200)') && capErr.message.includes('to 200'));

  const cappedRsi = makeCapacityStrat({ maxCapacity: 64 });
  let capRsiErr = null;
  try { when(cappedRsi, 1, BAR_TYPE_TIME, M1).rsi(64); } catch (e) { capRsiErr = e; }
  check('silently capped strategy throws for rsi(64) naming 64 and 65',
        capRsiErr !== null && capRsiErr.message.includes('rsi(64)') && capRsiErr.message.includes('to 65'));
}

console.log('node composite DSL test ok');
