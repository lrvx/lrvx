'use strict';
/**
 * node/test/test_segment_ops_in_place.js -- a segment operation may write
 * over its own input, and does not take a damaged segment for a whole one.
 *
 * Run from repo root:
 *   cd node && node test/test_segment_ops_in_place.js
 */

const fs = require('fs');
const os = require('os');
const path = require('path');
const lrvx = require(path.join(__dirname, '..'));

let passed = 0;
let failed = 0;
function check(cond, msg) {
  if (cond) { passed++; console.log(`  ok  ${msg}`); }
  else { failed++; console.error(`  FAIL  ${msg}`); }
}

const root = fs.mkdtempSync(path.join(os.tmpdir(), 'lrvx-segment-ops-'));
const SEC = 1000000000n;
const N = 6000;  // more than one read of the file
let dirs = 0;

function freshDir() {
  const dir = path.join(root, `case${dirs++}`);
  fs.mkdirSync(dir);
  return dir;
}

// N trades one second apart, odd ids of symbol 1 and even ones of symbol 2.
function segment(dir, name) {
  const spool = path.join(dir, 'spool');
  const w = new lrvx.DataWriter(spool, 16, 1);
  for (let i = 1; i <= N; i++) {
    const ts = BigInt(i) * SEC;
    w.writeTrade(ts, ts, 100 + i % 50, 1, i, 2 - i % 2, 'buy');
  }
  w.close();
  const file = path.join(dir, name);
  fs.renameSync(path.join(spool, fs.readdirSync(spool).find((f) => f.endsWith('.lrvx'))), file);
  fs.rmSync(spool, {recursive: true, force: true});
  return file;
}

function ids(file) {
  const alone = freshDir();
  fs.copyFileSync(file, path.join(alone, 'segment.lrvx'));
  return new lrvx.DataReader(alone).readTrades().map((t) => Number(t.tradeId)).join();
}

function range(first, last, step = 1) {
  const out = [];
  for (let i = first; i <= last; i += step) out.push(i);
  return out.join();
}

const both = new Uint32Array([1, 2]);

console.log('=== over its own input ===');
{
  const operations = [
    ['recompress to lz4', (f) => lrvx.recompress(f, f, 'lz4') === true, range(1, N)],
    ['recompress to none', (f) => lrvx.recompress(f, f, 'none') === true, range(1, N)],
    ['extractSymbols', (f) => lrvx.extractSymbols(f, f, new Uint32Array([1])) === N / 2,
     range(1, N, 2)],
    ['extractTimeRange', (f) => lrvx.extractTimeRange(f, f, 1001n * SEC, 5000n * SEC) === 4000,
     range(1001, 5000)],
    ['exportData binary', (f) => {
      const r = lrvx.exportData(f, f, 'binary', 0, 0);
      return r.success === true && r.eventsExported === N;
    }, range(1, N)],
  ];
  for (const [name, call, expected] of operations) {
    const dir = freshDir();
    const file = segment(dir, 'tape.lrvx');
    check(call(file), `${name} counts every event ('${lrvx.lastError()}')`);
    check(ids(file) === expected, `${name} keeps every event`);
    check(fs.readdirSync(dir).join() === 'tape.lrvx', `${name} leaves nothing else behind`);
  }

  for (const format of ['json', 'jsonlines']) {
    const file = segment(freshDir(), 'tape.lrvx');
    const before = fs.readFileSync(file);
    check(lrvx.exportData(file, file, format, 0, 0).success === false,
          `a ${format} export over its input is refused`);
    check(lrvx.lastError().includes(file), `and lastError() names it: ${lrvx.lastError()}`);
    check(fs.readFileSync(file).equals(before), 'and the segment is as it was');
  }
}

console.log('=== a damaged input ===');
{
  const dir = freshDir();
  const file = segment(dir, 'tape.lrvx');
  const damaged = fs.readFileSync(file);
  damaged[damaged.length >> 1] ^= 0xff;

  const operations = [
    ['recompress', (o) => lrvx.recompress(file, o, 'lz4') === false],
    ['extractSymbols', (o) => lrvx.extractSymbols(file, o, both) === 0],
    ['extractTimeRange', (o) => lrvx.extractTimeRange(file, o, SEC, BigInt(N) * SEC) === 0],
    ['exportData', (o) => {
      const r = lrvx.exportData(file, o, 'binary', 0, 0);
      return r.success === false && r.eventsExported === 0;
    }],
  ];
  for (const [name, call] of operations) {
    for (const output of ['tape.lrvx', 'free.lrvx']) {
      fs.writeFileSync(file, damaged);
      fs.rmSync(path.join(dir, 'free.lrvx'), {force: true});
      check(call(path.join(dir, output)), `${name} to ${output} is a failure`);
      check(lrvx.lastError().includes(file), `and lastError() names the input: ${lrvx.lastError()}`);
      check(fs.readFileSync(file).equals(damaged) && fs.readdirSync(dir).join() === 'tape.lrvx',
            'and nothing is written');
    }
  }

  fs.writeFileSync(file, damaged);
  fs.rmSync(path.join(dir, 'free.lrvx'), {force: true});
  const parts = path.join(root, 'parts');
  const split = lrvx.split(file, parts, 'event_count', 1000);
  check(split.success === false && split.segmentsCreated === 0 && split.eventsWritten === 0,
        'split is a failure');
  check(lrvx.lastError().includes(file), `and lastError() names the input: ${lrvx.lastError()}`);
  check(!fs.existsSync(parts) || fs.readdirSync(parts).length === 0, 'and there are no parts');

  const merged = lrvx.mergeDir(dir, path.join(root, 'merged'));
  check(merged.success === false && merged.errors.some((e) => e.includes(file)),
        `mergeDir is not a success and names the input: ${merged.errors}`);
}

fs.rmSync(root, {recursive: true, force: true});

console.log(`\n${passed} passed, ${failed} failed`);
process.exit(failed > 0 ? 1 : 0);
