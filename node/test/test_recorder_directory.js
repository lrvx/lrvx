'use strict';
/**
 * node/test/test_recorder_directory.js
 *
 * A recorder in a directory that already holds a recording adds to its
 * metadata.json and throws on what cannot stand in one file. Events that were
 * accepted and did not reach the disk are reported by DataWriter's flush() and
 * close(), which throw, and by `errors` in the stats() of the recorder.
 *
 * Run from repo root:
 *   cd node && node test/test_recorder_directory.js
 */

const fs = require('fs');
const os = require('os');
const path = require('path');
const { spawnSync } = require('child_process');
const lrvx = require(path.join(__dirname, '..'));

const SEC = 1_000_000_000n;
const START = 1_700_000_000n * SEC;

function makeHook(dir, exchange = 'bybit', instrument = 'perpetual') {
  return new lrvx.BinaryLogRecorderHook(dir, 4, 0, 'none', exchange, instrument);
}

function makeRunner(hook) {
  const runner = new lrvx.Runner(new lrvx.SymbolRegistry(), () => {}, false);
  runner.setMarketDataRecorder(hook);
  return runner;
}

function trades(runner, symbol, prices, second = 0) {
  prices.forEach((price, i) =>
    runner.onTrade(symbol, price, 1.0, true, START + BigInt(second + i) * SEC));
}

function books(runner, symbol, count, second = 0) {
  const one = Float64Array.of(1.0);
  for (let i = 0; i < count; ++i) {
    runner.onBookSnapshot(symbol, Float64Array.of(99.0), one, Float64Array.of(101.0), one,
                          START + BigInt(second + i) * SEC);
  }
}

// What the two processes started below do.
if (process.argv[2] === 'killed') {
  const hook = makeHook(process.argv[3]);
  hook.addSymbol(1, 'BTCUSDT');
  const runner = makeRunner(hook);
  runner.start();
  trades(runner, 1, [100, 101, 102]);
  hook.flush();
  process.kill(process.pid, 'SIGKILL');
  return;
}
if (process.argv[2] === 'full disk') {
  const attempt = (call) => {
    try { call(); return null; } catch (e) { return [e instanceof Error, e.message]; }
  };
  const answer = {};
  for (const first of ['flush', 'close']) {
    const dir = path.join(process.argv[3], first);
    const writer = new lrvx.DataWriter(dir, 4, 0);
    let accepted = 0;
    for (let i = 0; i < 150; ++i) {
      const ts = START + BigInt(i);
      if (writer.writeTrade(ts, ts, 100.0, 1.0, i, 1, 0)) ++accepted;
    }
    answer[first] = {
      dir, accepted, said: [first, 'close', 'flush'].map((name) => attempt(() => writer[name]())),
      trades: writer.stats().tradesWritten,
    };
  }
  const hook = makeHook(path.join(process.argv[3], 'recorder'));
  hook.addSymbol(1, 'BTCUSDT');
  const runner = makeRunner(hook);
  runner.start();
  trades(runner, 1, new Array(150).fill(100));
  runner.stop();
  answer.errors = String(hook.stats().errors);
  console.log(JSON.stringify(answer));
  return;
}

let passed = 0;
let failed = 0;
function check(cond, msg) {
  if (cond) { passed++; console.log(`  ok  ${msg}`); }
  else { failed++; console.error(`  FAIL  ${msg}`); }
}

function same(got, expected, msg) {
  const [a, b] = [JSON.stringify(got), JSON.stringify(expected)];
  check(a === b, a === b ? msg : `${msg}: got ${a}, expected ${b}`);
}

const root = fs.mkdtempSync(path.join(os.tmpdir(), 'lrvx-recorder-directory-'));
let used = 0;
const newDir = () => path.join(root, String(++used));

const get = (dir) => JSON.parse(fs.readFileSync(path.join(dir, 'metadata.json'), 'utf8'));
const change = (dir, fields) =>
  fs.writeFileSync(path.join(dir, 'metadata.json'), JSON.stringify({ ...get(dir), ...fields }));
const names = (dir) =>
  get(dir).symbols.map((s) => [s.symbol_id, s.name]).sort((a, b) => a[0] - b[0]);
const contents = (dir) =>
  fs.readdirSync(dir).sort().map((f) => [f, fs.readFileSync(path.join(dir, f), 'base64')]);

// The prices of the trades the merged reader gives, by symbol name.
function merged(dir) {
  const reader = new lrvx.MergedTapeReader([dir]);
  const byId = new Map(reader.symbolTable().map((s) => [s.globalId, s.name]));
  const prices = {};
  for (const name of [...byId.values()].sort()) prices[name] = [];
  for (const t of reader.readTrades()) prices[byId.get(t.symbolId)].push(t.price);
  return prices;
}

// A failure leaves the other sections to run: a section that throws counts as one.
function section(title, body) {
  console.log(`=== ${title} ===`);
  try { body(); } catch (e) { check(false, `${title}: ${e.message}`); }
}

function refused(call, words, msg) {
  let text = null;
  try { call(); } catch (e) { text = e.message; }
  check(text !== null && words.every((w) => text.includes(w)), `${msg}: ${text}`);
}

// Three trades and one book of 1 = BTCUSDT, bybit perpetual.
function firstTape() {
  const dir = newDir();
  const hook = makeHook(dir);
  hook.addSymbol(1, 'BTCUSDT');
  const runner = makeRunner(hook);
  runner.start();
  trades(runner, 1, [100, 101, 102]);
  books(runner, 1, 1, 3);
  runner.stop();
  return dir;
}

section('a recording adds to the file', () => {
  const dir = firstTape();
  const hook = makeHook(dir);
  hook.addSymbol(2, 'ETHUSDT');
  const runner = makeRunner(hook);
  runner.start();
  trades(runner, 2, [200, 201], 10);
  runner.stop();
  same(names(dir), [[1, 'BTCUSDT'], [2, 'ETHUSDT']], 'the file names the symbols of both');
  same(merged(dir), { BTCUSDT: [100, 101, 102], ETHUSDT: [200, 201] },
       'and the merged reader gives the trades of both');
  same([get(dir).total_trades, get(dir).total_book_updates], [5, 1], 'the counts add up');
  check(get(dir).has_book_snapshots === true, 'the books of the first are still told');
});

section('counts that are known, and that are not', () => {
  for (const [total, expected] of [[100, [105, 3]], [0, [0, 0]]]) {
    const dir = firstTape();
    change(dir, { total_trades: total, total_book_updates: 0, has_book_snapshots: false });
    const hook = makeHook(dir);
    hook.addSymbol(1, 'BTCUSDT');
    const runner = makeRunner(hook);
    runner.start();
    trades(runner, 1, [1, 2, 3, 4, 5], 10);
    books(runner, 1, 3, 20);
    runner.stop();
    same([get(dir).total_trades, get(dir).total_book_updates], expected,
         `${total} trades and 0 books, then 5 and 3`);
  }
});

section('what cannot be one file is refused', () => {
  const dir = firstTape();
  const file = path.join(dir, 'metadata.json');
  const before = contents(dir);
  refused(() => makeHook(dir, 'binance'), [file, 'bybit', 'binance'],
          'the constructor throws on another exchange');
  refused(() => makeHook(dir, 'bybit', 'spot'), [file, 'perpetual', 'spot'],
          'and on another type of instrument');

  const hook = makeHook(dir);
  refused(() => hook.addSymbol(1, 'ETHUSDT'), [file, 'BTCUSDT', 'ETHUSDT'],
          'addSymbol throws on an id that has another name');
  same(contents(dir), before, 'nothing in the directory has changed');

  hook.addSymbol(2, 'ETHUSDT');
  const runner = makeRunner(hook);
  runner.start();
  trades(runner, 2, [200], 10);
  refused(() => hook.addSymbol(1, 'SOLUSDT'), [file, 'BTCUSDT', 'SOLUSDT'],
          'and while the recording runs');
  refused(() => hook.addSymbol(2, 'SOLUSDT'), ['ETHUSDT', 'SOLUSDT'],
          'and on an id this recording has named');
  trades(runner, 2, [201], 11);
  runner.stop();
  same(names(dir), [[1, 'BTCUSDT'], [2, 'ETHUSDT']], 'the names are as they were');
  same(merged(dir), { BTCUSDT: [100, 101, 102], ETHUSDT: [200, 201] },
       'and the recording went on');
});

section('the file is there while the recording runs', () => {
  const dir = newDir();
  const hook = makeHook(dir);
  hook.addSymbol(1, 'BTCUSDT');
  const runner = makeRunner(hook);
  runner.start();
  trades(runner, 1, [100, 101]);
  const running = get(dir);
  same(running.symbols.map((s) => s.name), ['BTCUSDT'], 'after the first event it has the name');
  same([running.has_trades, running.has_book_snapshots, running.total_trades,
        running.recording_end], [true, false, 0, ''], 'no counts and no end');
  books(runner, 1, 1, 2);
  check(get(dir).has_book_snapshots === true, 'the first book is told');
  hook.addSymbol(2, 'ETHUSDT');
  trades(runner, 2, [200], 3);
  same(names(dir), [[1, 'BTCUSDT'], [2, 'ETHUSDT']], 'and a symbol added meanwhile');
  runner.stop();
  same([get(dir).total_trades, get(dir).total_book_updates], [3, 1], 'stop() writes the counts');
});

section('a killed recording leaves a tape with names', () => {
  const dir = newDir();
  const child = spawnSync(process.execPath, [__filename, 'killed', dir], { encoding: 'utf8' });
  check(child.status !== 0, `the process was killed: ${child.signal} ${child.stderr}`);
  same(merged(dir), { BTCUSDT: [100, 101, 102] }, 'the merged reader gives its trades');
});

section('a recorder started again goes on', () => {
  const dir = newDir();
  const hook = makeHook(dir);
  hook.addSymbol(1, 'BTCUSDT');
  const runner = makeRunner(hook);
  runner.start();
  trades(runner, 1, [100, 101]);
  books(runner, 1, 1, 2);
  runner.stop();
  const first = hook.stats();
  hook.addSymbol(2, 'ETHUSDT');
  runner.start();
  trades(runner, 2, [200, 201, 202], 10);
  hook.addSymbol(3, 'SOLUSDT');
  trades(runner, 3, [300], 20);
  runner.stop();
  const stats = hook.stats();
  same([stats.tradesWritten, stats.bookUpdatesWritten, stats.segmentsCreated, stats.errors]
         .map(String), ['6', '1', '2', '0'], 'stats() counts over both runs');
  check(first.bytesWritten > 0n && stats.bytesWritten > first.bytesWritten,
        `the bytes too: ${first.bytesWritten}, then ${stats.bytesWritten}`);
  same(merged(dir), { BTCUSDT: [100, 101], ETHUSDT: [200, 201, 202], SOLUSDT: [300] },
       'the tape has the trades and the names of both runs');
  same([get(dir).total_trades, get(dir).total_book_updates], [6, 1], 'and the counts');
});

section('a writer that lost nothing does not throw', () => {
  const dir = newDir();
  const writer = new lrvx.DataWriter(dir, 4, 0);
  writer.flush();
  writer.writeTrade(START, START, 100.0, 1.0, 1, 1, 0);
  writer.flush();
  writer.close();
  writer.close();
  check(new lrvx.DataReader(dir).readTrades().length === 1, 'and its trade is there');
  check(!fs.existsSync(path.join(dir, 'metadata.json')), 'it names nothing, so it writes no file');
});

if (process.platform !== 'win32') {
  section('events lost to a full disk', () => {
    const dir = newDir();
    fs.mkdirSync(dir);
    // The shell counts the limit on the size of a file in blocks of 512 or
    // 1024 bytes; the 150 trades of the child take 9 KB.
    const child = spawnSync(
      'sh', ['-c', 'ulimit -S -f 2 && exec "$0" "$@"', process.execPath, __filename, 'full disk',
             dir], { encoding: 'utf8' });
    check(child.status === 0, `the process ends by itself: ${child.signal} ${child.stderr}`);
    const answer = JSON.parse(child.stdout);
    for (const first of ['flush', 'close']) {
      const { dir: tape, said, trades, accepted } = answer[first];
      check(said.every((e) => e !== null && e[0] && e[1].includes(tape) &&
                              e[1].includes('.lrvx') && /too large/i.test(e[1])),
            `${first}() and every later call throw an Error with the path and the reason: ` +
            JSON.stringify(said));
      // A C library with a small buffer meets the limit in between and refuses
      // the trade it happens at.
      check(accepted === trades && accepted * 48 > 2 * 2048,
            `stats() still answers: ${trades} of ${accepted}`);
    }
    check(BigInt(answer.errors) >= 1n, `the recorder has it in errors: ${answer.errors}`);
  });
}

if (process.platform !== 'win32' && process.getuid() !== 0) {
  section('events refused because no segment can be created', () => {
    const dir = newDir();
    fs.mkdirSync(dir, { mode: 0o500 });
    const hook = makeHook(dir);
    hook.addSymbol(1, 'BTCUSDT');
    const runner = makeRunner(hook);
    runner.start();
    trades(runner, 1, [100, 101, 102, 103, 104]);
    runner.stop();
    const { errors, tradesWritten } = hook.stats();
    check(typeof errors === 'bigint' && errors >= 5n, `errors counts the 5 trades: ${errors}`);
    check(tradesWritten === 0n, 'none of them was written');

    const writer = new lrvx.DataWriter(dir, 4, 0);
    check(!writer.writeTrade(START, START, 100.0, 1.0, 1, 1, 0), 'the writer refuses its trade');
    refused(() => writer.flush(), [dir], 'flush() throws with the path');
    refused(() => writer.close(), [dir], 'and so does close()');
    fs.chmodSync(dir, 0o700);
  });
}

// A line logged on purpose: a reader that drops an event past its reorder
// window says so. Lines arrive in the order they were logged, so when this one
// is here every line before it is here too.
const MARK = 'past reorder window';
function logTheMark() {
  const dir = newDir();
  const writer = new lrvx.DataWriter(dir, 4, 0);
  for (let i = 0; i < 10; ++i) {
    const ts = START + BigInt(i) * SEC;
    writer.writeTrade(ts, ts, 100.0, 1.0, i, 1, 0);
  }
  writer.writeTrade(START - 30n * SEC, START - 30n * SEC, 100.0, 1.0, 999, 2, 0);
  writer.close();
  new lrvx.DataReader(dir, undefined, undefined, { reorderWindowNs: SEC })
    .run([new lrvx.OHLCBinAggregator(60_000_000_000n, false)], 1);
}

async function warnings() {
  console.log('=== the merged reader warns of symbols without a name ===');
  const paths = [['AUSDT', [2, 3]], ['BUSDT', [2]]].map(([name, unnamed]) => {
    const dir = newDir();
    const hook = makeHook(dir);
    hook.addSymbol(1, name);
    const runner = makeRunner(hook);
    runner.start();
    for (const symbol of [1, ...unnamed]) {
      trades(runner, symbol, [100, 101]);
      books(runner, symbol, 2, 2);
    }
    runner.stop();
    return dir;
  });
  const lines = [];
  await new Promise((resolve) => {
    lrvx.setLogCallback((level, text) => {
      if (text.includes(MARK)) resolve();
      else if (level === 1) lines.push(text);
    });
    const reader = new lrvx.MergedTapeReader(paths);
    for (let i = 0; i < 2; ++i) {
      same([reader.readTrades().length, reader.readBooks().length], [4, 4],
           'the events of the named symbols');
    }
    logTheMark();
  });
  lrvx.setLogCallback(null);
  check(lines.length === 3 && new Set(lines).size === 3,
        `one warning for each tape and symbol, 3 in all: ${JSON.stringify(lines)}`);
}

let finished = false;
process.on('exit', () => { if (!finished) process.exitCode = 1; });

warnings().catch((e) => check(false, String(e))).then(() => {
  finished = true;
  fs.rmSync(root, { recursive: true, force: true });
  console.log(`\n${passed} passed, ${failed} failed`);
  process.exit(failed > 0 ? 1 : 0);
});
