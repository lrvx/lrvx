'use strict';
/**
 * node/test/test_segment_parts_and_metadata.js -- a split can be repeated and
 * writes over no other recording, mergeSegments takes a file or a directory,
 * and metadata.json goes with the events.
 *
 * Run from repo root:
 *   cd node && node test/test_segment_parts_and_metadata.js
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
function same(actual, expected, msg) {
  const a = JSON.stringify(actual), e = JSON.stringify(expected);
  check(a === e, a === e ? msg : `${msg}\n        expected ${e}\n        actual   ${a}`);
}

const root = fs.mkdtempSync(path.join(os.tmpdir(), 'lrvx-segment-parts-'));
const SEC = 1000000000n;
const START = 1700000000n * SEC;  // 2023-11-14 22:13:20 UTC
const STEP = 1200n * SEC;
let dirs = 0;

function freshDir() {
  const dir = path.join(root, `case${dirs++}`);
  fs.mkdirSync(dir);
  return dir;
}

// Trades twenty minutes apart, the first three before 23:00, odd ids of
// symbol 1 and even ones of symbol 2.
function segment(dir, name, {first = 1, count = 6, qty = 1} = {}) {
  const spool = path.join(freshDir(), 'spool');
  const w = new lrvx.DataWriter(spool, 16, 1);
  for (let i = 0; i < count; i++) {
    const ts = START + BigInt(i) * STEP;
    w.writeTrade(ts, ts, 100, qty, first + i, 2 - (first + i) % 2, 'buy');
  }
  w.close();
  fs.mkdirSync(dir, {recursive: true});
  const file = path.join(dir, name);
  fs.renameSync(path.join(spool, fs.readdirSync(spool).find((f) => f.endsWith('.lrvx'))), file);
  return file;
}

function ids(file) {
  const alone = freshDir();
  fs.copyFileSync(file, path.join(alone, 'segment.lrvx'));
  return new lrvx.DataReader(alone).readTrades().map((t) => Number(t.tradeId));
}

// Every file under `dir` with its bytes. The time a segment was created at
// (bytes 8 to 16) is left out when `created` is false.
function contents(dir, created = true) {
  const out = {};
  for (const name of fs.readdirSync(dir, {recursive: true}).sort()) {
    const file = path.join(dir, name);
    if (!fs.statSync(file).isFile()) continue;
    const bytes = fs.readFileSync(file);
    if (!created) bytes.fill(0, 8, 16);
    out[name] = bytes.toString('base64');
  }
  return out;
}

const parts = (dir) => fs.readdirSync(dir).sort();
const NOTHING = {success: false, segmentsCreated: 0, eventsWritten: 0};

console.log('=== the same split again ===');
const HOURS = ['20231114_220000.lrvx', '20231114_230000.lrvx'];
{
  const modes = [
    ['time', [], {[HOURS[0]]: [1, 2, 3], [HOURS[1]]: [4, 5, 6]}],
    ['time', [STEP * 6n], {[HOURS[0]]: [1, 2, 3, 4, 5, 6]}],
    ['event_count', [], {'segment_000000.lrvx': [1, 2, 3, 4, 5, 6]}],
    ['size', [], {'segment_000000.lrvx': [1, 2, 3, 4, 5, 6]}],
    ['symbol', [], {'symbol_1.lrvx': [1, 3, 5], 'symbol_2.lrvx': [2, 4, 6]}],
  ];
  for (const [mode, args, expected] of modes) {
    const label = `${mode}(${args.join()})`;
    const tape = segment(freshDir(), 'tape.lrvx');
    const out = path.join(freshDir(), 'parts');
    const result = {success: true, segmentsCreated: Object.keys(expected).length,
                    eventsWritten: 6};
    const first = lrvx.split(tape, out, mode, ...args);
    same(first, result, `${label} gives ${result.segmentsCreated} parts`);
    const before = contents(out, false);
    same(Object.fromEntries(parts(out).map((name) => [name, ids(path.join(out, name))])),
         expected, `${label} has the events in their parts`);
    same(lrvx.split(tape, out, mode, ...args), first, `${label} again gives the same result`);
    same(contents(out, false), before, `${label} again leaves the same parts`);

    const other = segment(freshDir(), 'tape.lrvx', {qty: 2});
    const kept = contents(out);
    same(lrvx.split(other, out, mode, ...args), NOTHING,
         `${label} of another recording is refused`);
    same(lrvx.lastError(), 'lrvx_segment_split: ' + Object.keys(expected).map((name) =>
      `Cannot write output file: ${path.join(out, name)}: there is another file of this name`)
      .join('; '), `${label} names every part in the way`);
    same(contents(out), kept, `${label} leaves the parts of the first`);
  }
}

console.log('=== arguments left out, zero, and out of range ===');
{
  const tape = segment(freshDir(), 'tape.lrvx');
  const count = (...args) => {
    const r = lrvx.split(tape, path.join(freshDir(), 'parts'), ...args);
    return r.success ? r.segmentsCreated : lrvx.lastError();
  };
  same(count(), 2, 'the mode left out is an hour a part');
  same(count('time', 0), 2, 'an interval of 0 is an hour');
  same(count('time', undefined), 2, 'so is one left out');
  same(count('event_count', 0, 0), 1, 'a count of 0 is the default');
  same(count('size', 0), 1, 'a size of 0 is the default');
  same(count('event_count', 4), 2, 'splitArg is the number of events of a part');
  check(count('size', 200) > 1, 'splitArg is the number of bytes of a part');
  same(count('time', -5), 'lrvx_segment_split: Split interval is negative: -5 ns',
       'a negative interval is an error');
  same(count('symbol', -5), 2, 'a mode that takes no argument does not look at it');

  same(count('event_count', undefined, 4), 2, 'the count is read from the argument after it');
  same(count('event_count', 0, 4), 2, 'also when splitArg is 0');
  same(count('event_count', 4, 1), 2, 'and not when splitArg gives it');
  same(count('size', undefined, 1), 1, 'nor for the bytes of a part');
  same(count('size', 1), 6, 'a part holds one event at least');
  const out = path.join(freshDir(), 'parts');
  for (const args of [['event_count', -4], ['event_count', 0, -4], ['size', -200], ['size', -1n]]) {
    let thrown = null;
    try { lrvx.split(tape, out, ...args); } catch (e) { thrown = e; }
    check(thrown instanceof RangeError && !fs.existsSync(out),
          `split(${args.map(String).join()}) is a RangeError and writes nothing: ${thrown}`);
  }

  lrvx.split(tape, out, 'time', -5);
  check(lrvx.lastError() !== '', 'a split that fails leaves the reason');
  lrvx.split(tape, out);
  same(lrvx.lastError(), '', 'which the next one clears');
  const csv = path.join(freshDir(), 'tape.csv');
  lrvx.split(tape, out, 'time', -5);
  same(lrvx.exportData(tape, csv).success, true, 'an export works');
  same(lrvx.lastError(), '', 'and clears it too');
}

console.log('=== mergeSegments to a file and to a directory ===');
function twoTapes() {
  const dir = freshDir();
  segment(dir, 'a.lrvx');
  segment(dir, 'b.lrvx', {first: 7});
  return dir;
}
const TWELVE = Array.from({length: 12}, (_, i) => i + 1);
const sorted = (list) => [...list].sort((a, b) => a - b);
{
  const input = twoTapes();
  for (const name of ['day.lrvx', 'day.floxlog']) {
    const out = path.join(freshDir(), 'new', 'parent');
    const file = path.join(out, name);
    same([lrvx.mergeSegments(input, file), lrvx.lastError()], [true, ''], `${name} is written`);
    check(fs.statSync(file).isFile(), `${name} is a file, not a directory`);
    same(parts(out), [name], `there is nothing beside ${name}`);
    same(sorted(ids(file)), TWELVE, `${name} holds the events of both`);
    same(lrvx.mergeSegments(input, file), true, `${name} is written over`);
    same(parts(out), [name], `and is still alone`);
  }

  for (const [name, exists] of [['out', false], ['out.bin', false], ['x.lrvx', true]]) {
    const out = path.join(freshDir(), name);
    if (exists) fs.mkdirSync(out);
    same([lrvx.mergeSegments(input, out), lrvx.lastError()], [true, ''],
         `a merge into the directory ${name}`);
    const written = parts(out);
    check(written.length === 1 && written[0].endsWith('.lrvx') && written[0] !== name,
          `gives one segment in it: ${written}`);
    same(sorted(ids(path.join(out, written[0]))), TWELVE, 'with the events of both');
  }

  const empty = freshDir();
  same(lrvx.mergeSegments(empty, path.join(freshDir(), 'day.lrvx')), false,
       'a merge of no segment is a failure');
  check(lrvx.lastError() !== '', `with a reason: ${lrvx.lastError()}`);
}

console.log('=== a partial merge ===');
{
  const input = twoTapes();
  const bad = path.join(input, 'bad.lrvx');
  fs.writeFileSync(bad, 'x'.repeat(256));
  const reason = `lrvx_segment_merge: merged 2 segment(s); errors: Cannot open: ${bad}`;

  const free = path.join(freshDir(), 'day.lrvx');
  same([lrvx.mergeSegments(input, free), lrvx.lastError()], [false, reason],
       'a file is written from what could be read');
  same(sorted(ids(free)), TWELVE, 'with the events of the two others');

  const dir = freshDir();
  same([lrvx.mergeSegments(input, dir), lrvx.lastError()], [false, reason],
       'a directory gets what could be read');
  same(parts(dir).length, 1, 'in one segment');

  const older = segment(freshDir(), 'day.lrvx', {first: 100});
  const before = fs.readFileSync(older);
  same(lrvx.mergeSegments(input, older), false, 'an older file at the output is not replaced');
  check(lrvx.lastError().startsWith(reason) && lrvx.lastError().includes(older),
        `and lastError() names it and the damaged input: ${lrvx.lastError()}`);
  check(fs.readFileSync(older).equals(before), 'it is as it was');
  same(parts(path.dirname(older)), ['day.lrvx'], 'and alone');

  const merged = lrvx.mergeDir(input, path.join(freshDir(), 'merged.lrvx'));
  same([merged.success, merged.segmentsMerged, merged.eventsWritten], [false, 2, 12],
       'mergeDir takes a directory whatever its extension');
  check(path.basename(path.dirname(merged.outputPath)) === 'merged.lrvx',
        `and writes into it: ${merged.outputPath}`);
}

console.log('=== metadata.json ===');
const BTC = {symbol_id: 1, name: 'BTCUSDT', base_asset: 'BTC', quote_asset: 'USDT',
             price_precision: 2, qty_precision: 5};
const ETH = {symbol_id: 2, name: 'ETHUSDT', base_asset: 'ETH', quote_asset: 'USDT',
             price_precision: 2, qty_precision: 4};
function metadata(symbols, fields = {}) {
  return {recording_id: 'morning', description: 'two hours', exchange: 'binance',
          exchange_type: 'cex', instrument_type: 'spot', connector_version: '1.2', symbols,
          has_trades: true, has_book_snapshots: false, has_book_deltas: false,
          has_book_tops: false, total_trades: 99, total_book_updates: 99, book_depth: 20,
          recording_start: '2020-01-01T00:00:00.000Z', recording_end: '2020-01-02T00:00:00.000Z',
          price_scale: 100000000, qty_scale: 100000000, hostname: 'tokyo-1', timezone: 'UTC',
          lrvx_version: '0.9', custom: {region: 'tokyo'}, ...fields};
}
const put = (dir, m) => fs.writeFileSync(path.join(dir, 'metadata.json'), JSON.stringify(m));
const get = (dir) => JSON.parse(fs.readFileSync(path.join(dir, 'metadata.json'), 'utf8'));
// The entries of an object by name, so that their order does not count.
const byName = (m) => Object.fromEntries(Object.entries(m).sort(([a], [b]) => (a < b ? -1 : 1)));
const written = (symbols, first, last, trades, fields = {}) =>
  byName(metadata(symbols, {total_trades: trades, total_book_updates: 0,
                            recording_start: `2023-11-14T${first}.000Z`,
                            recording_end: `2023-11-14T${last}.000Z`, ...fields}));
{
  const input = twoTapes();
  put(input, metadata([BTC, ETH], {custom: {region: 'tokyo', run: 3, note: null}}));
  const tape = path.join(input, 'a.lrvx');
  const custom = {region: 'tokyo', run: '3'};
  const operations = [
    ['mergeSegments', (o) => lrvx.mergeSegments(input, path.join(o, 'day.lrvx')),
     written([BTC, ETH], '22:13:20', '23:53:20', 12, {custom})],
    ['mergeDir', (o) => lrvx.mergeDir(input, o).success,
     written([BTC, ETH], '22:13:20', '23:53:20', 12, {custom})],
    ['split', (o) => lrvx.split(tape, o).success,
     written([BTC, ETH], '22:13:20', '23:53:20', 6, {custom})],
    ['recompress', (o) => lrvx.recompress(tape, path.join(o, 'x.lrvx'), 'lz4'),
     written([BTC, ETH], '22:13:20', '23:53:20', 6, {custom})],
    ['extractSymbols',
     (o) => lrvx.extractSymbols(tape, path.join(o, 'x.lrvx'), new Uint32Array([2])) === 3,
     written([ETH], '22:33:20', '23:53:20', 3, {custom})],
    ['extractTimeRange',
     (o) => lrvx.extractTimeRange(tape, path.join(o, 'x.lrvx'), START + STEP, START + STEP * 2n) === 2,
     written([BTC, ETH], '22:33:20', '22:53:20', 2, {custom})],
    ['exportData binary',
     (o) => lrvx.exportData(tape, path.join(o, 'x.lrvx'), 'binary', START, START).eventsExported === 1,
     written([BTC], '22:13:20', '22:13:20', 1, {custom})],
  ];
  for (const [name, call, expected] of operations) {
    const out = freshDir();
    check(call(out) === true, `${name} to another directory ('${lrvx.lastError()}')`);
    same(byName(get(out)), expected, `${name} writes the metadata.json of its events`);
    const reader = new lrvx.MergedTapeReader([out]);
    same([reader.readTrades().length, reader.symbolTable().map((s) => s.name)],
         [expected.total_trades, expected.symbols.map((s) => s.name)],
         `MergedTapeReader gives every event of ${name}`);
  }
}

{
  const a = path.dirname(segment(freshDir(), 'a.lrvx', {count: 1}));
  const out = freshDir();
  same(lrvx.mergeSegments(a, path.join(out, 'a.lrvx')), true, 'a merge without a metadata.json');
  same(parts(out), ['a.lrvx'], 'writes none');

  put(a, metadata([{...BTC, name: 'XBT'}]));
  const taken = freshDir();
  segment(taken, 'older.lrvx');
  put(taken, metadata([BTC, ETH]));
  const before = contents(taken);
  const target = path.join(taken, 'day.lrvx');
  same(lrvx.mergeSegments(a, target), false, 'an id of two instruments is a failure');
  same(lrvx.lastError(), `lrvx_segment_merge: Cannot write output file: ${target}: Symbol 1 is ` +
       `BTCUSDT (binance spot) in ${path.join(taken, 'metadata.json')} and ` +
       `XBT (binance spot) in ${path.join(a, 'metadata.json')}`, 'lastError() names both');
  same(contents(taken), before, 'and nothing changes');
  same(lrvx.mergeDir(a, taken).errors.length, 1, 'mergeDir has it in its errors');
}

console.log('=== ._* beside the segments ===');
{
  const dir = freshDir();
  const tape = segment(dir, 'tape.lrvx');
  const attributes = path.join(dir, '._tape.lrvx');
  fs.writeFileSync(attributes, Buffer.concat([Buffer.from([0, 5, 0x16, 7]), Buffer.alloc(200)]));

  const reader = new lrvx.DataReader(dir);
  same([Number(reader.count), reader.readTrades().length], [6, 6], 'DataReader');
  const data = lrvx.validateDataset(dir);
  same([data.valid, data.totalSegments, data.validSegments, data.corruptedSegments,
        data.totalEvents], [true, 1, 1, 0, 6], 'validateDataset');
  const merged = lrvx.mergeDir(dir, freshDir());
  same([merged.success, merged.segmentsMerged, merged.eventsWritten, merged.errors],
       [true, 1, 6, []], 'mergeDir');
  same([lrvx.mergeSegments(dir, path.join(freshDir(), 'day.lrvx')), lrvx.lastError()], [true, ''],
       'mergeSegments');
  same(lrvx.split(tape, dir, 'symbol'), {success: true, segmentsCreated: 2, eventsWritten: 6},
       'split beside it');
  same(parts(dir), ['._tape.lrvx', 'symbol_1.lrvx', 'symbol_2.lrvx', 'tape.lrvx'],
       'and the file stays');

  const own = freshDir();
  segment(own, '_tape.lrvx');
  segment(own, '.tape.lrvx', {first: 7});
  same(new lrvx.DataReader(own).readTrades().length, 12, 'a dot or an underscore alone is a name');
}

fs.rmSync(root, {recursive: true, force: true});

console.log(`\n${passed} passed, ${failed} failed`);
process.exit(failed > 0 ? 1 : 0);
