'use strict';
/**
 * node/test/test_trade_id_exact.js -- a trade id is an unsigned 64-bit
 * number, and every one of them survives a write and a read.
 *
 * A JS Number is exact up to 2^53 only, so the readers return `tradeId` as a
 * bigint. Covers DataWriter.writeTrade, DataReader.readTrades /
 * readTradesFrom and MergedTapeReader.readTrades.
 *
 * Run from repo root:
 *   cd node && node test/test_trade_id_exact.js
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

const IDS = [1n, 2n ** 53n + 1n, 2n ** 63n, 2n ** 64n - 1n];
const root = fs.mkdtempSync(path.join(os.tmpdir(), 'lrvx-trade-id-'));

function writeTape(name, ids) {
  const dir = path.join(root, name);
  fs.mkdirSync(dir);
  const w = new lrvx.DataWriter(dir);
  ids.forEach((id, i) => {
    try {
      w.writeTrade(BigInt(i + 1), BigInt(i + 1), 100, 1, id, 1, 'buy');
    } catch (e) {
      check(false, `writeTrade takes the id ${id} (${e.message})`);
    }
  });
  w.close();
  // MergedTapeReader keys symbols by the manifest, which DataWriter does not
  // write.
  fs.writeFileSync(path.join(dir, 'metadata.json'), JSON.stringify({
    exchange: 'test',
    instrument_type: 'spot',
    symbols: [{ symbol_id: 1, name: 'AAA' }],
  }));
  return dir;
}

function checkIds(label, trades) {
  const got = trades.map((t) => t.tradeId);
  check(got.length === IDS.length && got.every((id, i) => id === IDS[i]),
        `${label}: the ids come back as written (${got.join(', ')})`);
}

const tape = writeTape('bigint', IDS);
const trades = new lrvx.DataReader(tape).readTrades();
checkIds('DataReader.readTrades', trades);
checkIds('DataReader.readTradesFrom', new lrvx.DataReader(tape).readTradesFrom(1n));
checkIds('MergedTapeReader.readTrades', new lrvx.MergedTapeReader([tape]).readTrades());

const copy = writeTape('copy', trades.map((t) => t.tradeId));
checkIds('read and written again', new lrvx.DataReader(copy).readTrades());

const numbers = new lrvx.DataReader(writeTape('number', [0, 7, 2 ** 53])).readTrades();
check(numbers.map((t) => t.tradeId).join() === `0,7,${2n ** 53n}`,
      'writeTrade takes a number too');

const w = new lrvx.DataWriter(path.join(root, 'refused'));
for (const id of [-1, -1n, 1.5, NaN, 2 ** 53 + 2, 2n ** 64n, '7', undefined]) {
  let message = '';
  try {
    w.writeTrade(1n, 1n, 100, 1, id, 1, 'buy');
  } catch (e) {
    message = e.message;
  }
  check(message.startsWith('writeTrade: tradeId'),
        `writeTrade refuses the id ${typeof id} ${String(id)}`);
}
w.close();

fs.rmSync(root, { recursive: true, force: true });
console.log(`\n${passed} passed, ${failed} failed`);
process.exit(failed ? 1 : 0);
