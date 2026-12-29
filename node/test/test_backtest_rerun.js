'use strict';
/**
 * node/test/test_backtest_rerun.js -- a strategy object that has a run behind
 * it plays the next one like a new one: the quotes, the last trade, the
 * position facts and the closed bars of the first run are not there when the
 * second one starts.
 *
 * Run from repo root:
 *   cd node && node test/test_backtest_rerun.js
 */

const fs = require('fs');
const os = require('os');
const path = require('path');
const { isDeepStrictEqual } = require('util');
const lrvx = require(path.join(__dirname, '..'));

let passed = 0;
let failed = 0;
function check(cond, msg) {
  if (cond) { passed++; console.log(`  ok  ${msg}`); }
  else { failed++; console.error(`  FAIL  ${msg}`); }
}

const SEC = 1000000000n;
const MIN = 60n * SEC;
const TIME_BAR = 0;

const root = fs.mkdtempSync(path.join(os.tmpdir(), 'lrvx-rerun-'));
process.on('exit', () => fs.rmSync(root, { recursive: true, force: true }));

const registry = new lrvx.SymbolRegistry();
const symbol = registry.addSymbol('test', 'AAA', 0.01);

// A trade and then a book in every minute.
function tape(name, prices) {
  const dir = path.join(root, name);
  fs.mkdirSync(dir);
  const level = (px) => BigInt64Array.from([BigInt(Math.round(px * 1e8)), 500000000n]);
  const w = new lrvx.DataWriter(dir);
  prices.forEach((px, i) => {
    const ts = BigInt(i) * MIN + 10n * SEC;
    w.writeTrade(ts, ts, px, 1, BigInt(i + 1), symbol.id, 0);
    const later = ts + 10n * SEC;
    w.writeBook(later, later, BigInt(i + 1), symbol.id, true, level(px - 1), level(px + 1));
  });
  w.close();
  return dir;
}

// Notes what it can read, and buys and sells in turn: three buys to one sell,
// so a run ends with a position open.
function notes() {
  const seen = [];
  const note = (ctx, emit) => {
    seen.push([ctx.bestBid, ctx.bestAsk, ctx.lastTradePrice, ctx.position, ctx.entryPrice,
               ctx.barsInPosition, emit.lastNClosedBars(symbol.id, TIME_BAR, MIN, 10).length]);
    if (seen.length % 4 === 3) emit.marketSell(1);
    else emit.marketBuy(1);
  };
  return {
    seen,
    symbols: [symbol],
    onStart() { seen.length = 0; },
    onTrade(ctx, trade, emit) { note(ctx, emit); },
    onBar(ctx, bar, emit) { note(ctx, emit); },
  };
}

function runner(strategy) {
  const r = new lrvx.BacktestRunner(registry, 0, 10000);
  r.setStrategy(strategy);
  return r;
}

const first = tape('first', [500, 480, 520, 470, 460]);
const second = tape('second', [100, 98, 97, 103, 101, 95, 104, 94]);

const RUNS = {
  runTape: (r, dir) => r.runTape(dir),
  runTapeBars: (r, dir) => r.runTapeBars(dir, 60),
  runTapeBarsOnTicks: (r, dir) => r.runTapeBarsOnTicks(dir, 60),
};

for (const [name, play] of Object.entries(RUNS)) {
  const fresh = notes();
  const expected = play(runner(fresh), second);

  const used = notes();
  const r = runner(used);
  play(r, first);
  const last = used.seen[used.seen.length - 1];
  check(last[2] > 400 && last[3] > 0, `${name}: the first run ends with quotes and a position`);
  const result = play(r, second);

  check(isDeepStrictEqual(used.seen[0], [null, null, 100, 0, null, 0, name === 'runTape' ? 0 : 1]),
        `${name}: the second run starts with nothing seen (${JSON.stringify(used.seen[0])})`);
  check(isDeepStrictEqual(used.seen, fresh.seen), `${name}: then sees what a new strategy sees`);
  check(isDeepStrictEqual(result, expected), `${name}: and reports what a new strategy reports`);
}

console.log(`\n${passed} passed, ${failed} failed`);
process.exit(failed > 0 ? 1 : 0);
