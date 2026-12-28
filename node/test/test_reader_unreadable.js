// node/test/test_reader_unreadable.js
//
// DataReader on a missing directory throws; a segment file without a valid
// header (damaged, or 0 bytes) is left out and counted in
// stats().segmentsUnreadable while the other segments are read.

'use strict';

const fs = require('fs');
const os = require('os');
const path = require('path');
const lrvx = require('..');

let _failed = 0;
let _passed = 0;
function check(cond, msg)
{
  if (cond)
  {
    _passed++;
    console.log(`  ok  - ${msg}`);
  }
  else
  {
    _failed++;
    console.log(`  FAIL - ${msg}`);
  }
}

const MS = 1_000_000n;
const BASE = 1_700_000_000_000_000_000n;

function writeSegment(dir, first, n)
{
  const w = new lrvx.DataWriter(dir, 64, 0);
  for (let i = 0; i < n; ++i) {
    const ts = first + BigInt(i) * MS;
    w.writeTrade(ts, ts, 100.0 + i, 1.0, i, 1, 0);
  }
  w.close();
}

function main()
{
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'lrvx-unreadable-'));
  try {
    const missing = path.join(dir, 'no_such_tape');
    let error = null;
    try { new lrvx.DataReader(missing); } catch (e) { error = e; }
    check(error !== null, 'a missing directory throws');
    check(error !== null && error.code === 'E_IO_001', `error.code === 'E_IO_001' (got ${error && error.code})`);
    check(error !== null && error.message.includes(missing), 'the message names the directory');
    check(lrvx.inspect(missing).segmentCount === 0, 'inspect of a missing directory stays empty');

    {
      const r = new lrvx.DataReader(dir);
      check(r.readTrades().length === 0, 'an empty directory is an empty tape');
      check(r.stats().segmentsUnreadable === 0, 'empty directory: segmentsUnreadable === 0');
    }

    writeSegment(dir, BASE, 100);
    writeSegment(dir, BASE + 1000n * MS, 100);
    writeSegment(dir, BASE + 2000n * MS, 100);
    const segments = fs.readdirSync(dir).filter((f) => f.endsWith('.lrvx')).sort();
    check(segments.length === 3, 'three segments');
    const fd = fs.openSync(path.join(dir, segments[1]), 'r+');
    fs.writeSync(fd, Buffer.from('XXXX'), 0, 4, 0);
    fs.closeSync(fd);
    fs.writeFileSync(path.join(dir, 'empty.lrvx'), '');

    {
      const r = new lrvx.DataReader(dir);
      const trades = r.readTrades();
      check(trades.length === 200, `the two good segments are read (got ${trades.length} trades)`);
      const s = r.stats();
      check(s.segmentsUnreadable === 2, `segmentsUnreadable === 2 (got ${s.segmentsUnreadable})`);
      check(s.filesRead === 2, `filesRead === 2 (got ${s.filesRead})`);
    }
  } finally {
    fs.rmSync(dir, {recursive: true, force: true});
  }

  console.log(`\n${_passed} passed, ${_failed} failed`);
  process.exit(_failed === 0 ? 0 : 1);
}

main();
