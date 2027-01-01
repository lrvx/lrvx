// Tests of the .lrvx parser: large segments, missing segments and segments
// that are cut off.
import { test } from 'node:test';
import assert from 'node:assert/strict';
import { loadModule } from './load-module.mjs';

const { parseLrvxDirectory } = await loadModule('parsers/lrvx.ts');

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

test('a segment that is missing is an error that names it', async () => {
  const manifest = new File(
    [JSON.stringify({ segments: [{ name: 'a.bin' }, { name: 'b.bin' }] })],
    'manifest.json',
  );
  const files = [manifest, new File([buildTradeSegment(3)], 'a.bin')];
  await assert.rejects(parseLrvxDirectory(files), /segment b\.bin .*missing/);
  files.push(new File([buildTradeSegment(2)], 'b.bin'));
  assert.equal((await parseLrvxDirectory(files)).events.length, 5);
});

const MAGIC_BLOCK = 0x4b4c4246; // "FBLK", little-endian u32

// LZ4 block that holds `data` as literals only.
function lz4Literals(data) {
  const head = [0xf0];
  let rest = data.length - 15;
  for (; rest >= 255; rest -= 255) head.push(255);
  head.push(rest);
  return Uint8Array.from([...head, ...data]);
}

// Compressed segment with `perBlock` trades in each block and 32 bytes of
// index at the end. Returns the bytes and the offset where each block starts.
function buildCompressedSegment(blocks, perBlock) {
  const plain = new Uint8Array(buildTradeSegment(blocks * perBlock));
  const header = plain.slice(0, 64);
  const parts = [header];
  const starts = [];
  let size = 64;
  for (let b = 0; b < blocks; b++) {
    const from = 64 + b * perBlock * TRADE_FRAME;
    const raw = plain.slice(from, from + perBlock * TRADE_FRAME);
    const packed = lz4Literals(raw);
    const head = new DataView(new ArrayBuffer(16));
    head.setUint32(0, MAGIC_BLOCK, true);
    head.setUint32(4, packed.length, true);
    head.setUint32(8, raw.length, true);
    starts.push(size);
    parts.push(new Uint8Array(head.buffer), packed);
    size += 16 + packed.length;
  }
  const view = new DataView(header.buffer);
  view.setUint8(6, 0x02); // flags: compressed
  view.setUint8(48, 1); // compression: LZ4
  view.setBigUint64(40, BigInt(size), true); // index offset
  parts.push(new Uint8Array(32));
  return { bytes: new Uint8Array(Buffer.concat(parts)), starts, indexOff: size };
}

test('a compressed segment that is cut off keeps the blocks before the cut', async () => {
  const { bytes, starts, indexOff } = buildCompressedSegment(3, 4);
  const count = async (length) =>
    (await parseLrvxDirectory([new File([bytes.slice(0, length)], 'tape.lrvx')])).events.length;
  assert.equal(await count(bytes.length), 12);
  assert.equal(await count(indexOff), 12); // only the index is gone
  assert.equal(await count(indexOff - 1), 8); // the last block lacks one byte
  assert.equal(await count(starts[2] + 16), 8); // block header without its data
  assert.equal(await count(starts[2] + 7), 8); // inside the block header
  assert.equal(await count(starts[2]), 8); // between two blocks
});

test('an uncompressed segment that is cut off before its index keeps whole frames', async () => {
  const bytes = new Uint8Array(buildTradeSegment(5));
  new DataView(bytes.buffer).setBigUint64(40, BigInt(bytes.length), true);
  const cut = bytes.slice(0, bytes.length - 1);
  const { events } = await parseLrvxDirectory([new File([cut], 'tape.lrvx')]);
  assert.equal(events.length, 4);
});
