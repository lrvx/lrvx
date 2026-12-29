'use strict';
/**
 * node/test/test_runner_drain.js -- Runner.drain(): the promise resolves once
 * the callbacks have run for everything published before the call and the
 * signals those callbacks emitted have reached onSignal. A stop() after it
 * loses nothing, and onStop is each strategy's last callback.
 *
 * Callbacks of a threaded runner run on the JS thread, so none can run before
 * a test gives the event loop a turn: what was published until then is queued
 * for certain.
 *
 * Run from repo root:
 *   cd node && node test/test_runner_drain.js
 */

const path = require('path');
const { spawnSync } = require('child_process');
const ADDON = path.join(__dirname, '..');
const lrvx = require(ADDON);

// How long a wait may last before the test fails.
const LIMIT_MS = 20000;
// kTsfnMaxQueueSize in node/src/tsfn_util.h.
const QUEUE_SIZE = 65536;
const EXPECTED_ERROR = 'thrown by the test';

let passed = 0;
let failed = 0;
function check(cond, msg) {
  if (cond) { passed++; console.log(`  ok  ${msg}`); }
  else { failed++; console.error(`  FAIL  ${msg}`); }
}

// Until finish() has run, an exit of the process is a failure.
process.exitCode = 1;
process.on('uncaughtException', (err) => {
  if (err && err.message === EXPECTED_ERROR) { return; }
  console.error(err);
  process.exit(1);
});

// Whether `promise` resolves within the limit.
async function resolves(promise) {
  let timer;
  const limit = new Promise((resolve) => {
    timer = setTimeout(() => resolve(false), LIMIT_MS);
  });
  const inTime = await Promise.race([promise.then(() => true), limit]);
  clearTimeout(timer);
  return inTime;
}

// Lets the event loop run whatever is ready.
async function turns(n = 3) {
  for (let i = 0; i < n; i++) { await new Promise((resolve) => setImmediate(resolve)); }
}

const count = (list, what) => list.filter((x) => x === what).length;
const same = (a, b) => a.length === b.length && a.every((x, i) => x === b[i]);

// A runner whose strategies note every callback in heard[i] and send an order
// from each. `also` runs in every onTrade, after the order.
function build({ strategies = 2, threaded = true, also = () => {}, onSignal = () => {} } = {}) {
  const reg = new lrvx.SymbolRegistry();
  const sym = Number(reg.addSymbol('test', 'BTCUSDT', 0.01));
  const t = { sym, heard: [], sent: [], received: [], stopped: [] };
  t.runner = new lrvx.Runner(reg, (sig) => {
    t.received.push(sig.orderId);
    onSignal(sig, t);
  }, threaded);
  for (let i = 0; i < strategies; i++) {
    const heard = [];
    t.heard.push(heard);
    const hear = (kind, emit) => {
      heard.push(kind);
      t.sent.push(emit.marketBuy(1));
    };
    t.stopped.push(new Promise((resolve) => {
      t.runner.addStrategy({
        symbols: [sym],
        onTrade(_ctx, trade, emit) { hear('trade', emit); also(emit, heard, t, trade); },
        onBookUpdate(_ctx, emit) { hear('book', emit); },
        onBar(_ctx, _bar, emit) { hear('bar', emit); },
        onFill(_ctx, _ev, emit) { hear('fill', emit); },
        onStop() { heard.push('stop'); resolve(); },
      });
    }));
  }
  return t;
}

function trades(t, n) {
  for (let i = 0; i < n; i++) { t.runner.onTrade(t.sym, 100, 1, true, 1000 + i); }
}

const KINDS = ['trade', 'book', 'bar', 'fill'];
const [BID, ASK, QTY] = [100, 101, 1].map((x) => Float64Array.of(x));
function everyKind(t, n) {
  for (let i = 0; i < n; i++) {
    t.runner.onTrade(t.sym, 100, 1, true, 1000 + i);
    t.runner.onBookSnapshot(t.sym, BID, QTY, ASK, QTY, 1000 + i);
    t.runner.onBar(t.sym, { open: 100, high: 101, low: 99, close: 100, volume: 1 });
    // An order nobody issued: every strategy hears of it.
    t.runner.onOrderEvent({ orderId: 77, symbol: t.sym, side: 'buy', status: 'PARTIALLY_FILLED',
                            fillQty: 0.01, fillPrice: 100 });
  }
}

// Every callback sent its order and onSignal got them all.
function allSignalsArrived(t) {
  const callbacks = t.heard.flat().filter((kind) => kind !== 'stop').length;
  return callbacks > 0 && t.sent.length === callbacks && same(t.sent, t.received);
}

// Ends a case: stops the runner and checks that onStop comes and comes last.
async function stop(t) {
  t.runner.stop();
  const came = await resolves(Promise.all(t.stopped));
  await turns();
  check(came && t.heard.every((h) => h[h.length - 1] === 'stop' && count(h, 'stop') === 1),
        'onStop came once and last');
}

const cases = [];
const test = (name, body) => cases.push([name, body]);

test('every callback and every signal has arrived', async () => {
  const N = 1000;
  const t = build();
  t.runner.start();
  everyKind(t, N);
  const drained = t.runner.drain();
  check(drained instanceof Promise, 'drain() returns a promise');
  check(t.heard.every((h) => h.length === 0), 'the callbacks are still queued');
  check(await resolves(drained), 'the promise resolved');
  for (const kind of KINDS) {
    check(t.heard.every((h) => count(h, kind) === N), `each strategy heard every ${kind}`);
  }
  check(allSignalsArrived(t),
        `onSignal got the ${t.sent.length} orders sent (${t.received.length})`);
  await stop(t);
  check(t.heard.every((h) => h.length === 4 * N + 1), 'stop() after it lost nothing');
});

test('it waits for each strategy, however unequal their queues', async () => {
  const N = 5000;
  for (const busy of [0, 1]) {
    const reg = new lrvx.SymbolRegistry();
    const syms = ['BTCUSDT', 'ETHUSDT'].map((s) => Number(reg.addSymbol('test', s, 0.01)));
    let received = 0;
    const heard = [0, 0];
    const runner = new lrvx.Runner(reg, () => { received++; }, true);
    syms.forEach((sym, i) => runner.addStrategy({
      symbols: [sym],
      onTrade(_ctx, _trade, emit) { heard[i]++; emit.marketBuy(1); },
    }));
    runner.start();
    runner.onTrade(syms[1 - busy], 100, 1, true, 1000);
    for (let i = 0; i < N; i++) { runner.onTrade(syms[busy], 100, 1, true, 1000 + i); }
    const inTime = await resolves(runner.drain());
    check(inTime && heard[busy] === N && heard[1 - busy] === 1 && received === N + 1,
          `strategy ${busy} is the busy one: ${heard} callbacks, ${received} signals`);
    runner.stop();
  }
});

test('a callback that throws is counted', async () => {
  const N = 1000;
  let thrown = 0;
  const t = build({
    also(_emit, heard) {
      if (heard.length === N / 2 || heard.length === N) {
        thrown++;
        throw new Error(EXPECTED_ERROR);
      }
    },
  });
  t.runner.start();
  trades(t, N);
  check(await resolves(t.runner.drain()), 'the promise resolved');
  check(thrown === 4, `one in the middle and the last one of each strategy threw (${thrown})`);
  check(t.heard.every((h) => h.length === N), 'the others ran');
  check(allSignalsArrived(t), 'every signal arrived');
  await stop(t);
});

test('an onSignal that throws is counted', async () => {
  const N = 1000;
  let thrown = 0;
  const t = build({
    onSignal(_sig, { received }) {
      if (received.length === N || received.length === 2 * N) {
        thrown++;
        throw new Error(EXPECTED_ERROR);
      }
    },
  });
  t.runner.start();
  trades(t, N);
  check(await resolves(t.runner.drain()), 'the promise resolved');
  check(thrown === 2, `one in the middle and the last one threw (${thrown})`);
  check(t.sent.length === 2 * N && allSignalsArrived(t), 'every signal arrived');
  await stop(t);
});

test('events a full queue rejected are not waited for', async () => {
  const N = QUEUE_SIZE + 20000;
  const reg = new lrvx.SymbolRegistry();
  const sym = Number(reg.addSymbol('test', 'BTCUSDT', 0.01));
  const heard = [0, 0];
  const runner = new lrvx.Runner(reg, () => {}, true);
  for (const i of [0, 1]) { runner.addStrategy({ symbols: [sym], onTrade() { heard[i]++; } }); }
  runner.start();
  for (let i = 0; i < N; i++) { runner.onTrade(sym, 100, 1, true, 1000 + i); }
  check(await resolves(runner.drain()), 'the promise resolved');
  const atResolve = [...heard];
  check(heard.every((n) => n >= QUEUE_SIZE && n < N), `the queues overflowed: ${heard} of ${N}`);
  await turns();
  check(same(heard, atResolve), 'nothing was left in the queues');

  for (let i = 0; i < 10; i++) { runner.onTrade(sym, 100, 1, true, 1000 + i); }
  check(await resolves(runner.drain()), 'the next drain() resolved');
  check(heard.every((n, i) => n === atResolve[i] + 10), 'and waited for what came after');
  runner.stop();
});

test('signals a full queue rejected are not waited for', async () => {
  const N = QUEUE_SIZE + 5000;
  const t = build({
    strategies: 1,
    also(emit) { for (let i = 1; i < N; i++) { emit.marketBuy(1); } },
  });
  t.runner.start();
  trades(t, 1);
  check(await resolves(t.runner.drain()), 'the promise resolved');
  const atResolve = t.received.length;
  check(atResolve >= QUEUE_SIZE && atResolve < N, `the queue overflowed: ${atResolve} of ${N}`);
  await turns();
  check(t.received.length === atResolve, 'nothing was left in the queue');
  await stop(t);
});

test('several calls at once', async () => {
  const N = 1000;
  const t = build();
  const heardAt = [];
  const drain = (published) => t.runner.drain().then(() => {
    heardAt.push(t.heard.every((h) => h.length >= published));
  });
  t.runner.start();
  trades(t, N);
  const calls = [drain(N), drain(N)];
  trades(t, N);
  calls.push(drain(2 * N), drain(2 * N));
  check(await resolves(Promise.all(calls)), 'every promise resolved');
  check(heardAt.length === 4 && heardAt.every(Boolean), 'each after what was published before it');
  check(allSignalsArrived(t), 'every signal arrived');
  await stop(t);
});

test('a feed that keeps publishing does not hold it up', async () => {
  // More than the engine's ring holds (4096): as every callback publishes the
  // next trade, some are waiting for the JS thread at any moment.
  const N = 5000;
  let feeding = true;
  const t = build({
    strategies: 1,
    also(_emit, _heard, self) { if (feeding) { trades(self, 1); } },
  });
  t.runner.start();
  trades(t, N);
  check(await resolves(t.runner.drain()), 'the promise resolved');
  check(t.heard[0].length >= N, 'after what was published before it');
  feeding = false;
  check(await resolves(t.runner.drain()), 'and again once the feed ended');
  check(allSignalsArrived(t), 'every signal arrived');
  await stop(t);
});

test('called from a callback', async () => {
  const N = 1000;
  let inner;
  const t = build({
    strategies: 1,
    also(_emit, heard, self) { if (heard.length === 1) { inner = self.runner.drain(); } },
  });
  t.runner.start();
  trades(t, N);
  check(await resolves(t.runner.drain()), 'the promise resolved');
  check(inner !== undefined && await resolves(inner), 'the one from the callback too');
  check(t.heard[0].length === N && allSignalsArrived(t), 'nothing is missing');
  await stop(t);
});

test('before start() and after stop()', async () => {
  const N = 1000;
  const t = build();
  check(await resolves(t.runner.drain()), 'the promise resolved before start()');
  t.runner.start();
  trades(t, N);
  check(await resolves(t.runner.drain()), 'the promise resolved while running');
  check(t.heard.every((h) => h.length === N) && allSignalsArrived(t), 'nothing is missing');
  await stop(t);
  check(await resolves(t.runner.drain()), 'the promise resolved after stop()');
});

test('a second run', async () => {
  const N = 1000;
  const t = build();
  const expected = [];
  for (let run = 0; run < 2; run++) {
    t.runner.start();
    trades(t, N);
    expected.push(...Array(N).fill('trade'));
    check(await resolves(t.runner.drain()), 'the promise resolved');
    check(t.heard.every((h) => same(h, expected)) && allSignalsArrived(t), 'nothing is missing');
    t.runner.stop();
    expected.push('stop');
    check(await resolves(t.runner.drain()), 'and after stop()');
    check(t.heard.every((h) => same(h, expected)), 'onStop came once and last');
  }
});

// Restarts. A run's callbacks keep a queue of their own that outlives stop(),
// and Node serves the queues of two runs in turns.

// The number of a trade published after the drain() under test.
const LATER = 99;

// A runner whose strategies note the number of each trade, carried as its
// price. A trade marked as a buy is answered with an order. `also` runs in
// every onTrade.
function buildNumbered(also = () => {}) {
  const reg = new lrvx.SymbolRegistry();
  const sym = Number(reg.addSymbol('test', 'BTCUSDT', 0.01));
  const t = { sym, heard: [[], []], sent: [], received: new Set() };
  t.runner = new lrvx.Runner(reg, (sig) => { t.received.add(sig.orderId); }, true);
  t.heard.forEach((heard, i) => t.runner.addStrategy({
    symbols: [sym],
    onTrade(_ctx, { price: number, isBuy }, emit) {
      heard.push(number);
      const order = () => t.sent.push({ number, id: emit.marketBuy(1) });
      if (isBuy) { order(); }
      also(number, i, order, t);
    },
    onStop() { heard.push('stop'); },
  }));
  return t;
}

// Only the last trade sends an order, unless told otherwise.
function numbered(t, number, n, { ordering = 1 } = {}) {
  for (let i = 0; i < n; i++) { t.runner.onTrade(t.sym, number, 1, i >= n - ordering, 1000 + i); }
}

// Publishes what the drain() before it must not wait for. The second drain()
// has these events queued for the JS thread before the event loop turns.
function publishLater(t, n, options) {
  numbered(t, LATER, n, options);
  t.runner.drain();
}

// Whether these have arrived by the moment `promise` resolves: sizes[i] trades
// number i + 1 and `stops` calls of onStop in each strategy, and the order of
// every such trade in onSignal.
function arrived(t, promise, sizes, stops) {
  let all = false;
  return resolves(promise.then(() => {
    const due = t.sent.filter(({ number }) => number <= sizes.length);
    all = t.heard.every((h) => sizes.every((n, i) => count(h, i + 1) === n)
                               && count(h, 'stop') >= stops)
      && sizes.every((_, i) => count(due.map(({ number }) => number), i + 1) >= t.heard.length)
      && due.every(({ id }) => t.received.has(id));
  })).then((inTime) => inTime && all);
}

test('a restart in one tick', async () => {
  const N = 5000;
  const t = buildNumbered();
  t.runner.start();
  numbered(t, 1, N);
  const before = arrived(t, t.runner.drain(), [N], 0);
  t.runner.stop();
  const between = arrived(t, t.runner.drain(), [N], 1);
  t.runner.start();
  numbered(t, 2, 10);
  const drained = t.runner.drain();
  const after = arrived(t, drained, [N, 10], 1);
  const laterHeard = drained.then(() => t.heard.map((h) => count(h, LATER)));
  publishLater(t, 4 * N);
  check(t.heard.every((h) => h.length === 0), 'every callback of both runs is still queued');

  check(await before, 'drain() before stop(): the first run had arrived');
  check(await between, 'drain() between stop() and start(): with its onStop');
  check(await after, 'drain() after start(): with what the second run got before the call');
  const later = await laterHeard;
  check(later.every((n) => n < 4 * N),
        `later events were still queued (${later} of ${4 * N} heard)`);

  t.runner.stop();
  check(await arrived(t, t.runner.drain(), [N, 10], 2), 'the second run ended with onStop too');
  check(t.heard.every((h) => h[h.length - 1] === 'stop' && count(h, LATER) === 4 * N),
        'after its last callback');
});

test('several restarts in one tick', async () => {
  const N = 3000;
  const RUNS = 5;
  const t = buildNumbered();
  const waits = [];
  const sizes = [];
  for (let run = 1; run <= RUNS; run++) {
    if (run > 1) { t.runner.stop(); }
    t.runner.start();
    // The first run is the longest: its queue is the last to end.
    sizes.push(run === 1 ? 2 * N : N);
    numbered(t, run, sizes[run - 1]);
    waits.push(arrived(t, t.runner.drain(), [...sizes], run - 1));
  }
  publishLater(t, 4 * N);
  check(t.heard.every((h) => h.length === 0), 'every callback of every run is still queued');
  for (let run = 1; run <= RUNS; run++) {
    check(await waits[run - 1], `drain() of run ${run}: it and the runs before it had arrived`);
  }
  t.runner.stop();
  check(await arrived(t, t.runner.drain(), sizes, RUNS), 'each run ended with onStop');
});

test('a restart with signals still queued', async () => {
  const N = 5000;
  let inner;
  const t = buildNumbered((number, strategy, order, self) => {
    if (number !== 1 || strategy !== 0) { return; }
    // onSignal cannot run before this callback returns.
    for (let i = 0; i < N; i++) { order(); }
    self.runner.stop();
    self.runner.start();
    numbered(self, 2, 1);
    inner = arrived(self, self.runner.drain(), [1, 1], 1);
    publishLater(self, 4 * N, { ordering: 4 * N });
  });
  t.runner.start();
  numbered(t, 1, 1);
  check(await arrived(t, t.runner.drain(), [1], 0), 'drain() before the restart: its signals too');
  check(inner !== undefined && await inner, 'drain() after it: the signals of both runs');
  check(t.sent.filter(({ number }) => number === 1).length === N + 2,
        `the first run sent ${N + 2} orders`);
  t.runner.stop();
  check(await arrived(t, t.runner.drain(), [1, 1], 2), 'each run ended with onStop');
});

test('stop() while it waits', async () => {
  const N = 1000;
  const t = build();
  t.runner.start();
  trades(t, N);
  const drained = t.runner.drain();
  const stopping = stop(t);
  check(await resolves(drained), 'the promise resolved');
  check(t.heard.every((h) => count(h, 'trade') === N), 'every callback had run');
  await stopping;
});

test('stop() without it', async () => {
  for (let run = 0; run < 5; run++) {
    const t = build();
    t.runner.start();
    everyKind(t, 1000);
    await stop(t);
    check(t.heard.every((h) => count(h, 'fill') === 1000), 'no order event was dropped');
  }
});

test('a synchronous runner', async () => {
  const t = build({ threaded: false });
  t.runner.start();
  trades(t, 10);
  let resolved = false;
  t.runner.drain().then(() => { resolved = true; });
  await null;
  await null;
  check(resolved, 'the promise is resolved at once');
  check(t.heard.every((h) => h.length === 10) && allSignalsArrived(t), 'nothing is missing');
  await stop(t);
});

test('a runner without strategies', async () => {
  for (const threaded of [true, false]) {
    const t = build({ strategies: 0, threaded });
    t.runner.start();
    trades(t, 10);
    check(await resolves(t.runner.drain()), `the promise resolved (threaded: ${threaded})`);
    t.runner.stop();
  }
});

// These run in a child: whether a process exits is not observable from inside
// it, and Node raises an exception from a queued callback only under a flag. A
// sanitizer's runtime does not reach a child: see test_runner_lifetime.js.
const underSanitizer = /clang_rt\.(asan|ubsan|tsan)/i.test(process.env.DYLD_INSERT_LIBRARIES || '')
  || !!process.env.ASAN_OPTIONS || !!process.env.UBSAN_OPTIONS || !!process.env.TSAN_OPTIONS;

function runChild(source, extraArgs = []) {
  return spawnSync(process.execPath, [...extraArgs, '-e', `
const lrvx = require(${JSON.stringify(ADDON)});
const reg = new lrvx.SymbolRegistry();
const sym = Number(reg.addSymbol('test', 'BTCUSDT', 0.01));
let heard = 0;
let received = 0;
function launch() {
  const runner = new lrvx.Runner(reg, () => { received++; }, true);
  runner.addStrategy({ symbols: [sym], onTrade(_c, _t, emit) { heard++; emit.marketBuy(1); } });
  runner.start();
  for (let i = 0; i < 20000; i++) { runner.onTrade(sym, 100, 1, true, 1000 + i); }
  return runner;
}
${source}`], { timeout: LIMIT_MS, encoding: 'utf8' });
}

test('the process exits by itself afterwards', async () => {
  if (underSanitizer) { console.log('  skip  sanitizer run'); return; }
  const r = runChild(`
const runner = launch();
runner.drain().then(() => { runner.stop(); console.log('drained', heard, received); });
`);
  check(r.signal === null && r.status === 0,
        `the child exited (status=${r.status}, signal=${r.signal}) ${r.stderr}`);
  check(r.stdout === 'drained 20000 20000\n', `after everything had arrived: ${r.stdout.trim()}`);
});

test('an exception still reaches Node', async () => {
  if (underSanitizer) { console.log('  skip  sanitizer run'); return; }
  const r = runChild(`
const thrown = [];
process.on('uncaughtException', (err) => thrown.push(err.message));
const runner = new lrvx.Runner(reg, () => { throw new Error('onSignal'); }, true);
runner.addStrategy({
  symbols: [sym],
  onTrade(_c, _t, emit) { emit.marketBuy(1); throw new Error('onTrade'); },
});
runner.start();
runner.onTrade(sym, 100, 1, true, 1000);
runner.drain().then(() => { runner.stop(); console.log(thrown.join()); });
`, ['--force-node-api-uncaught-exceptions-policy=true']);
  check(r.stdout === 'onTrade,onSignal\n',
        `from a callback and from onSignal: ${r.stdout.trim()} ${r.stderr}`);
});

test('nobody else holds the runner while it waits', async () => {
  if (underSanitizer) { console.log('  skip  sanitizer run'); return; }
  const r = runChild(`
let ref;
const drained = (() => {
  const runner = launch();
  ref = new WeakRef(runner);
  return runner.drain();
})();
const collect = setInterval(gc, 0);
setImmediate(gc);
drained.then(() => {
  console.log('drained', heard, received);
  // Collected now that nothing waits, and the event loop handed back with it.
  const gone = setInterval(() => {
    if (ref.deref() === undefined) {
      console.log('collected');
      clearInterval(collect);
      clearInterval(gone);
    }
  }, 1);
});
`, ['--expose-gc']);
  check(r.stdout.startsWith('drained 20000 20000\n'), `everything arrived: ${r.stdout.trim()}`);
  check(r.stdout.endsWith('collected\n'), 'the runner was collected afterwards');
  check(r.signal === null && r.status === 0,
        `the child exited (status=${r.status}, signal=${r.signal}) ${r.stderr}`);
});

function finish() {
  console.log(`\n${passed} passed, ${failed} failed`);
  process.exitCode = failed > 0 ? 1 : 0;

  // Fires only if something still holds the event loop open.
  setTimeout(() => {
    console.error('test_runner_drain: the event loop is still alive 10s after the last case');
    process.exit(3);
  }, 10000).unref();
}

(async () => {
  for (const [name, body] of cases) {
    console.log(`=== ${name} ===`);
    try {
      await body();
    } catch (err) {
      check(false, `${name}: ${err && err.stack}`);
    }
  }
  finish();
})();
