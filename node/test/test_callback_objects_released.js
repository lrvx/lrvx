'use strict';
/**
 * node/test/test_callback_objects_released.js — how long the objects a
 * BacktestRunner run hands to its callbacks live.
 *
 * A run is one native call that makes thousands of JS calls. The objects of a
 * finished callback (ctx, trade, bar, event, order, and whatever the callback
 * returned) must be collectable while the run goes on, not only once it
 * returns. What a callback keeps must stay as it was, and exceptions and
 * nested callbacks must not be affected by either.
 *
 * WeakRef and FinalizationRegistry cannot observe this: both wait for the
 * current job to end, and the whole run is one job. Instead every object gets
 * a 64 KiB ArrayBuffer attached, so after a full gc
 * process.memoryUsage().arrayBuffers says exactly how many are still alive.
 */

const fs = require('fs');
const os = require('os');
const path = require('path');
const v8 = require('v8');
const vm = require('vm');
const lrvx = require(path.join(__dirname, '..'));

v8.setFlagsFromString('--expose-gc');
const gc = vm.runInNewContext('gc');

let passed = 0;
let failed = 0;
function check(cond, msg) {
  if (cond) { passed++; console.log(`  ok  ${msg}`); }
  else { failed++; console.error(`  FAIL  ${msg}`); }
}

const ROWS = 120;
// The call of the callback under test at which a scenario measures or throws.
// Even: where one emit makes two such calls, this is the second of them.
const AT = 40;
const TAG_BYTES = 65536;
const SEC = 1000000000n;
const T0 = 1767225600n * SEC;  // 2026-01-01T00:00:00Z

const reg = new lrvx.SymbolRegistry();
const sym = Number(reg.addSymbol('test', 'BTC', 0.01));

// ── Data ────────────────────────────────────────────────────────────────

const barStart = new BigInt64Array(ROWS);
const barEnd = new BigInt64Array(ROWS);
const barPx = new Float64Array(ROWS);
const barHigh = new Float64Array(ROWS);
const barLow = new Float64Array(ROWS);
const barVolume = new Float64Array(ROWS).fill(5);
for (let i = 0; i < ROWS; i++) {
  barStart[i] = T0 + BigInt(i) * 60n * SEC;
  barEnd[i] = barStart[i] + 60n * SEC;
  barPx[i] = 100 + (i % 3);
  barHigh[i] = barPx[i] + 1;
  barLow[i] = barPx[i] - 1;
}

// A runner keeps the last quote of a run for the next one. The first price
// occurs once, so the first onTouch of a run never depends on the run before.
const tradeCents = (i) => (i === 0 ? 10005 : 10000 + (i % 4));
const tradePx = (i) => tradeCents(i) / 100;
const tradeTs = (i) => T0 + BigInt(i) * SEC + 1000n;

// One book snapshot and one trade a second; the touch moves every time.
function writeTape(dir) {
  const raw = (cents, qty) => BigInt64Array.from([BigInt(cents) * 1000000n, BigInt(qty) * 100000000n]);
  const w = new lrvx.DataWriter(dir);
  for (let i = 0; i < ROWS; i++) {
    const cents = tradeCents(i);
    const t = T0 + BigInt(i) * SEC;
    w.writeBook(t, t, BigInt(i + 1), sym, true, raw(cents - 1, 2), raw(cents + 1, 3));
    w.writeTrade(tradeTs(i), tradeTs(i), tradePx(i), 1, i + 1, sym, i % 2);
  }
  w.close();
}

const tape = fs.mkdtempSync(path.join(os.tmpdir(), 'lrvx-callback-objects-'));
writeTape(tape);

const runBars = (r) => r.runBars(barStart, barEnd, barPx, barHigh, barLow, barPx, barVolume, 'BTC');
const runTape = (r) => r.runTape(tape);

// ── Scenarios ───────────────────────────────────────────────────────────

const idle = () => ({});
const barMarketOrders = () => ({ onBar(ctx, bar, emit) { emit.marketBuy(1); } });
const barOffTickOrders = () => ({ onBar(ctx, bar, emit) { emit.limitBuy(50.005, 1); } });
const tradeMarketOrders = () => ({ onTrade(ctx, trade, emit) { emit.marketBuy(1); } });
const oneRestingOrder = () => {
  let id = null;
  return {
    onStart() { id = null; },
    onTrade(ctx, trade, emit) { if (id === null) id = emit.limitBuy(99.99, 1); },
  };
};
const cancelAndReplaceOrder = () => {
  let id = null;
  return {
    onStart() { id = null; },
    onTrade(ctx, trade, emit) {
      if (id !== null) emit.cancel(id);
      id = emit.limitBuy(50, 1);
    },
  };
};
const modifyOneOrder = () => {
  let id = null;
  let n = 0;
  return {
    onStart() { id = null; n = 0; },
    onTrade(ctx, trade, emit) {
      if (id === null) id = emit.limitBuy(50, 1);
      else emit.modify(id, 50 + (++n % 5), 1);
    },
  };
};

// Callbacks the run makes directly from its replay loop.
const FROM_LOOP = [
  { host: 'strategy', callback: 'onTrade', run: runTape, drive: idle },
  { host: 'strategy', callback: 'onBookUpdate', run: runTape, drive: idle },
  { host: 'strategy', callback: 'onTouch', run: runTape, drive: idle },
  { host: 'strategy', callback: 'onBar', run: runBars, drive: idle },
  { host: 'strategy', callback: 'onFill', run: runBars, drive: barMarketOrders },
  { host: 'strategy', callback: 'onOrderUpdate', run: runBars, drive: barMarketOrders },
  { host: 'strategy', callback: 'onMarketPositionChange', run: runTape, drive: oneRestingOrder },
  { host: 'listener', callback: 'onSubmitted', run: runBars, drive: barMarketOrders },
  { host: 'listener', callback: 'onAccepted', run: runBars, drive: barMarketOrders },
  { host: 'listener', callback: 'onFilled', run: runBars, drive: barMarketOrders },
  { host: 'listener', callback: 'onRejected', run: runBars, drive: barOffTickOrders },
  { host: 'listener', callback: 'onCanceled', run: runTape, drive: cancelAndReplaceOrder,
    options: { cancelAckLatencyNs: 1000 } },
  { host: 'listener', callback: 'onReplaced', run: runTape, drive: modifyOneOrder,
    options: { replaceAckLatencyNs: 1000 } },
];

// Callbacks made while the strategy is inside an emit call.
const FROM_EMIT = [
  { host: 'strategy', callback: 'onFill', run: runTape, drive: tradeMarketOrders },
  { host: 'strategy', callback: 'onOrderUpdate', run: runTape, drive: tradeMarketOrders },
  { host: 'listener', callback: 'onSubmitted', run: runTape, drive: tradeMarketOrders },
  { host: 'listener', callback: 'onAccepted', run: runTape, drive: tradeMarketOrders },
  { host: 'listener', callback: 'onFilled', run: runTape, drive: tradeMarketOrders },
  { host: 'listener', callback: 'onPendingCancel', run: runTape, drive: cancelAndReplaceOrder,
    options: { cancelAckLatencyNs: 1000 } },
  { host: 'executor', callback: 'submit', run: runTape, drive: tradeMarketOrders },
  { host: 'executor', callback: 'cancel', run: runTape, drive: cancelAndReplaceOrder },
  { host: 'executor', callback: 'replace', run: runTape, drive: modifyOneOrder },
].map((s) => ({ ...s, insideEmit: true }));

const nameOf = (s) => `${s.host} ${s.callback}${s.insideEmit ? ' inside emit' : ''}`;

const STRATEGY_CALLBACKS = ['onTrade', 'onBookUpdate', 'onTouch', 'onBar', 'onFill',
  'onOrderUpdate', 'onMarketPositionChange', 'onStop'];
const LISTENER_CALLBACKS = ['onSubmitted', 'onAccepted', 'onPartiallyFilled', 'onFilled',
  'onPendingCancel', 'onCanceled', 'onRejected', 'onReplaced'];
const EXECUTOR_CALLBACKS = ['submit', 'cancel', 'replace'];

// A runner whose callback under test is `body`. `observe`, when given, sees
// the name of every callback the runner makes.
function makeRunner(s, body, observe) {
  const strategy = s.drive();
  const listener = {};
  const executor = {};
  ({ strategy, listener, executor })[s.host][s.callback] = body;
  if (observe) {
    const watch = (obj, names) => {
      for (const name of names) {
        const inner = obj[name];
        obj[name] = (...args) => {
          observe(name);
          return inner ? inner(...args) : undefined;
        };
      }
    };
    watch(strategy, STRATEGY_CALLBACKS);
    watch(listener, LISTENER_CALLBACKS);
    if (s.host === 'executor') watch(executor, EXECUTOR_CALLBACKS);
  }
  const runner = s.options
    ? new lrvx.BacktestRunner(reg, 0, 100000, s.options)
    : new lrvx.BacktestRunner(reg, 0, 100000);
  runner.setStrategy({ symbols: [sym], ...strategy });
  for (let i = 0; i < (s.listeners || 1); i++) runner.addExecutionListener(listener);
  if (s.host === 'executor') runner.setExecutor(executor);
  return runner;
}

// The emitter is one object shared by all callbacks of a strategy.
const isOwnObject = (v) => v !== null && typeof v === 'object' && typeof v.marketBuy !== 'function';

const describe = (v) => JSON.stringify(v, (k, x) => (typeof x === 'bigint' ? `${x}n` : x));

function thrownBy(fn) {
  try { fn(); } catch (e) { return e; }
  return null;
}

// ── Released while the run goes on ──────────────────────────────────────

function arrayBufferBytes() {
  gc();
  gc();
  return process.memoryUsage().arrayBuffers;
}

// Tags the objects of the first AT - 1 calls and counts the ones still alive
// when call AT begins.
function countAlive(s, keep) {
  let calls = 0;
  let tagged = 0;
  let alive = -1;
  const tag = (o) => {
    o.tag = new ArrayBuffer(TAG_BYTES);
    tagged++;
    if (keep) keep.push(o);
    return o;
  };
  const runner = makeRunner(s, (...args) => {
    calls++;
    if (calls === AT) alive = Math.round((arrayBufferBytes() - before) / TAG_BYTES);
    if (calls >= AT) return undefined;
    args.filter(isOwnObject).forEach(tag);
    return tag({});
  });
  const before = arrayBufferBytes();
  s.run(runner);
  return { calls, tagged, alive };
}

function checkReleased(s) {
  const { calls, tagged, alive } = countAlive(s);
  check(calls > AT && tagged >= AT - 1 && alive === 0,
    `${nameOf(s)}: ${alive} of ${tagged} objects of finished callbacks alive during the run`);
}

console.log('=== the count sees objects that are kept ===');
{
  const keep = [];
  const { tagged, alive } = countAlive(FROM_LOOP[0], keep);
  check(tagged === 3 * (AT - 1) && alive === tagged,
    `strategy onTrade keeping everything: ${alive} of ${tagged} objects alive`);
}

console.log('=== released: callbacks made from the replay loop ===');
FROM_LOOP.forEach(checkReleased);

// V8 itself drops everything created inside emit when emit returns. Until then
// the objects of a finished callback are visible to the next one in the same
// emit: a second status update, or the same event at a second listener.
const seesEarlierOnes = (s) => s.host === 'listener' || s.callback === 'onOrderUpdate';

console.log('=== released: callbacks made one after another inside one emit ===');
FROM_EMIT.filter(seesEarlierOnes).forEach((s) => checkReleased({ ...s, listeners: 2 }));

console.log('=== released once emit has returned ===');
FROM_EMIT.filter((s) => !seesEarlierOnes(s)).forEach(checkReleased);

// ── Kept by the callback ────────────────────────────────────────────────

console.log('=== objects a callback keeps stay as they were ===');
for (const s of [...FROM_LOOP, ...FROM_EMIT]) {
  const kept = [];
  const intact = () => kept.every((k) => describe(k.args) === k.text);
  let calls = 0;
  let intactDuringRun = false;
  s.run(makeRunner(s, (...args) => {
    calls++;
    if (calls === AT) {
      gc();
      intactDuringRun = intact();
    }
    const own = args.filter((v) => typeof v !== 'object' || isOwnObject(v));
    kept.push({ args: own, text: describe(own) });
  }));
  gc();
  const objects = kept.flatMap((k) => k.args).filter(isOwnObject);
  check(calls > AT && intactDuringRun && intact() && new Set(objects).size === objects.length,
    `${nameOf(s)}: arguments of ${calls} calls unchanged during and after the run`);
}

{
  const trades = [];
  runTape(makeRunner(FROM_LOOP[0], (ctx, trade) => { trades.push({ ctx, trade }); }));
  gc();
  check(trades.length === ROWS && trades.every(({ ctx, trade }, i) =>
    trade.price === tradePx(i) && trade.qty === 1 && trade.timestampNs === tradeTs(i)
      && trade.symbol === sym && ctx.symbolId === sym && ctx.lastTradePrice === tradePx(i)),
    'kept ctx and trade hold the values of their own tape row');

  const bars = [];
  runBars(makeRunner(FROM_LOOP[3], (ctx, bar) => { bars.push(bar); }));
  gc();
  check(bars.length === ROWS && bars.every((bar, i) =>
    bar.open === barPx[i] && bar.high === barHigh[i] && bar.low === barLow[i]
      && bar.close === barPx[i] && bar.volume === 5),
    'kept bars hold the values of their own row');
}

// ── Exceptions ──────────────────────────────────────────────────────────

const reportsThrown = (e, thrown) => e instanceof Error && e.message === thrown.message;

console.log('=== a throwing callback ends the run ===');
for (const s of [...FROM_LOOP, ...FROM_EMIT]) {
  if (s.callback === 'replace') continue;  // emit.modify returns even then
  const thrown = new RangeError(`thrown by ${s.callback}`);
  let armed = true;
  let calls = 0;
  let events = [];
  const throwing = makeRunner(s, () => {
    calls++;
    if (armed && calls === AT) {
      events = [];
      throw thrown;
    }
  }, (name) => events.push(name));

  const e = thrownBy(() => s.run(throwing));
  check(reportsThrown(e, thrown) && calls === AT && events.length === 0,
    `${nameOf(s)}: the run throws "${e && e.message}", no callback after it`);

  armed = false;
  const again = s.run(throwing);
  const cleanEvents = [];
  const clean = s.run(makeRunner(s, () => {}, (name) => cleanEvents.push(name)));
  check(events.length > AT && events.join() === cleanEvents.join() && describe(again) === describe(clean),
    `${nameOf(s)}: the next run on the same runner equals a run on a new one`);
}

console.log('=== exceptions and emit ===');
for (const s of FROM_EMIT.filter((x) => x.drive === tradeMarketOrders)) {
  const thrown = new RangeError(`thrown by ${s.callback}`);
  let calls = 0;
  let trades = 0;
  let caught = null;
  let usable = false;
  const drive = () => ({
    onTrade(ctx, trade, emit) {
      const before = describe([ctx, trade]);
      trades++;
      const e = thrownBy(() => emit.marketBuy(1));
      if (e === null) return;
      caught = e;
      gc();
      usable = describe([ctx, trade]) === before;
    },
  });
  const e = thrownBy(() => s.run(makeRunner({ ...s, drive }, () => {
    if (++calls === AT) throw thrown;
  })));
  check(e === null && caught === thrown && usable && trades === ROWS && calls >= ROWS,
    `${nameOf(s)}: onTrade catches the thrown object itself around emit, the run goes on`);
}

// ── Callbacks inside callbacks ──────────────────────────────────────────

console.log('=== callbacks inside callbacks ===');
{
  const SENT = ['onSubmitted', 'update SUBMITTED', 'onAccepted', 'update ACCEPTED'];
  const BUY = [...SENT, 'onFilled', 'onFill begins',
    ...SENT, 'onCanceled', 'update CANCELED', 'onFill ends'];
  let log = [];
  let outer = 0;
  let orderOk = true;
  let outerOk = true;
  let innerOk = true;
  const listen = (name) => (order) => {
    const before = describe(order);
    gc();
    log.push(name);
    if (describe(order) !== before) innerOk = false;
  };
  const runner = new lrvx.BacktestRunner(reg, 0, 100000);
  runner.addExecutionListener(Object.fromEntries(
    LISTENER_CALLBACKS.map((name) => [name, listen(name)])));
  runner.setStrategy({
    symbols: [sym],
    onTrade(ctx, trade, emit) {
      if (outer === 10) return;
      const before = describe([ctx, trade]);
      log = [];
      const buyId = emit.marketBuy(1);
      if (log.join() !== BUY.join()) orderOk = false;
      const sellId = emit.marketSell(1);
      if (describe([ctx, trade]) !== before || trade.price !== tradePx(outer) || sellId <= buyId) {
        outerOk = false;
      }
      outer++;
    },
    onOrderUpdate(ctx, ev) {
      gc();
      log.push(`update ${ev.status}`);
    },
    onFill(ctx, ev, emit) {
      if (ev.side !== 'buy') return;
      const before = describe([ctx, ev]);
      log.push('onFill begins');
      emit.cancel(emit.limitBuy(50, 1));
      log.push('onFill ends');
      if (describe([ctx, ev]) !== before) innerOk = false;
    },
  });
  runTape(runner);
  check(outer === 10 && orderOk, 'an order sent from onTrade makes all its callbacks before emit returns');
  check(outerOk, 'onTrade still has its own ctx, trade and emit after them');
  check(innerOk, 'onFill still has its own ctx and event after an order it sent and canceled');
}
{
  const cancels = [];
  let submits = 0;
  let ok = true;
  let emitter = null;
  const runner = new lrvx.BacktestRunner(reg, 0, 100000);
  runner.setExecutor({
    submit(order) {
      const before = describe(order);
      submits++;
      emitter.cancel(order.id);
      gc();
      if (describe(order) !== before || cancels[submits - 1] !== order.id) ok = false;
    },
    cancel(orderId) { cancels.push(orderId); gc(); },
  });
  runner.setStrategy({
    symbols: [sym],
    onTrade(ctx, trade, emit) {
      if (submits >= 10) return;
      emitter = emit;
      const before = describe([ctx, trade]);
      const id = emit.marketBuy(1);
      if (cancels[submits - 1] !== id || describe([ctx, trade]) !== before) ok = false;
    },
  });
  runTape(runner);
  check(submits === 10 && cancels.length === 10 && ok,
    'executor submit that cancels its own order: every callback still has its own objects');
}

fs.rmSync(tape, { recursive: true, force: true });

console.log(`\n${passed} passed, ${failed} failed`);
process.exit(failed === 0 ? 0 : 1);
