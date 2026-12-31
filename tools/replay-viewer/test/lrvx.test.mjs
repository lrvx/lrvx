// Regression test: a segment with 300,000 events must parse without
// spreading every event into one call (RangeError: Maximum call stack size).
import { test } from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import ts from 'typescript';

// Node 20 cannot import .ts files, so transpile the parser (it has no imports)
// and load the result as a data: module.
const source = readFileSync(new URL('../src/parsers/lrvx.ts', import.meta.url), 'utf8');
const js = ts.transpileModule(source, {
  compilerOptions: { target: ts.ScriptTarget.ES2022, module: ts.ModuleKind.ES2022 },
}).outputText;
const { parseLrvxDirectory } = await import(
  'data:text/javascript;base64,' + Buffer.from(js).toString('base64')
);

const MAGIC_SEGMENT = 0x584f4c46; // "FLOX", little-endian u32
const TRADE_FRAME = 12 + 48; // FrameHeader + trade payload

// Uncompressed segment: 64-byte header, then one trade frame per event.
function buildTradeSegment(n) {
  const buf = new ArrayBuffer(64 + n * TRADE_FRAME);
  const view = new DataView(buf);
  view.setUint32(0, MAGIC_SEGMENT, true);
  for (let i = 0; i < n; i++) {
    const off = 64 + i * TRADE_FRAME;
    view.setUint32(off, 48, true); // payload size
    view.setUint8(off + 8, 1); // type: trade
    view.setUint8(off + 9, 1); // rec_version
    const p = off + 12;
    view.setBigInt64(p, BigInt(1_700_000_000_000_000_000 + i * 1_000_000), true);
    view.setBigInt64(p + 8, BigInt(1_700_000_000_000_000_000 + i * 1_000_000), true);
    view.setBigInt64(p + 16, 100n * 100_000_000n, true); // price 100.0
    view.setBigInt64(p + 24, 100_000_000n, true); // qty 1.0
    view.setBigUint64(p + 32, BigInt(i), true);
    view.setUint32(p + 40, 0, true); // symbol_id
    view.setUint8(p + 44, 0); // side: buy
  }
  return buf;
}

test('parseLrvxDirectory loads a 300,000-event segment', async () => {
  const n = 300_000;
  const file = new File([buildTradeSegment(n)], 'tape.bin');
  const { events } = await parseLrvxDirectory([file]);
  assert.equal(events.length, n);
  assert.equal(events[0].type, 'trade');
  assert.equal(events[n - 1].type, 'trade');
});

test('parseLrvxDirectory loads a 300,000-event segment listed in manifest.json', async () => {
  const n = 300_000;
  const manifest = new File(
    [JSON.stringify({ segments: [{ name: 'tape.bin', type: 'segment' }] })],
    'manifest.json',
  );
  const segment = new File([buildTradeSegment(n)], 'tape.bin');
  const { events } = await parseLrvxDirectory([manifest, segment]);
  assert.equal(events.length, n);
  assert.equal(events[0].type, 'trade');
  assert.equal(events[n - 1].type, 'trade');
});
