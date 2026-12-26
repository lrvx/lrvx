'use strict';
/**
 * node/test/test_unknown_names_refused.js
 *
 * A string that names a venue, an outage kind, an outage policy or a mode is
 * matched exactly. A misspelled name, or one in the wrong case, used to take
 * the default (another venue, another kind of outage, another mode) without
 * a word. Now it throws a TypeError that gives the name that was passed and
 * every allowed name. Every allowed name is still accepted.
 *
 * Run from repo root:
 *   cd node && node test/test_unknown_names_refused.js
 */

const os = require('os');
const path = require('path');
const lrvx = require(path.join(__dirname, '..'));

let passed = 0;
let failed = 0;
function check(cond, msg) {
  if (cond) { passed++; console.log(`  ok  ${msg}`); }
  else { failed++; console.error(`  FAIL  ${msg}`); }
}
// fn must throw a TypeError whose message has the given name and every allowed name.
function refuses(fn, msg, given, allowed) {
  try {
    fn();
    check(false, `${msg}: nothing was thrown`);
  } catch (e) {
    const text = String(e.message);
    const ok = e instanceof TypeError && text.includes(`"${given}"`) &&
      allowed.every((a) => text.includes(a));
    check(ok, `${msg} (${e.constructor.name}: ${text})`);
  }
}
function takes(fn, msg) {
  try {
    fn();
    check(true, msg);
  } catch (e) {
    check(false, `${msg} (${e.constructor.name}: ${e.message})`);
  }
}

const VENUES = ['binance_um_futures', 'bybit_linear', 'okx_swap'];
const OUTAGE_KINDS = ['total', 'submit_only_down', 'submit_only', 'cancel_only_down',
  'cancel_only', 'slow_degradation', 'stale_book', 'wrong_side_recovery'];
const ON_OUTAGE = ['cancel_all', 'hold', 'expire_gtc_after'];
const STP_MODES = ['none', 'cancel_newest', 'cancel_oldest', 'cancel_both', 'decrement'];
const FOK_MODES = ['any_price', 'single_price'];
const BRACKET_MODES = ['on_full_fill', 'on_partial_fill'];
const ICEBERG_MODES = ['back', 'retain'];
const EXPORT_FORMATS = ['binary', 'json', 'jsonlines'];
const SPLIT_MODES = ['time', 'event_count', 'size', 'symbol'];

const tmp = os.tmpdir();
const inPath = path.join(tmp, 'lrvx_no_such_input.bin');
const outPath = path.join(tmp, 'lrvx_no_such_output');

console.log('=== LiquidationEngine.loadProfile ===');
for (const name of VENUES) {
  takes(() => new lrvx.LiquidationEngine().loadProfile(name), `a known profile: ${name}`);
}
for (const name of ['okx_swp', 'OKX_SWAP', 'deribit']) {
  refuses(() => new lrvx.LiquidationEngine().loadProfile(name),
          `loadProfile: ${name}`, name, VENUES);
}

console.log('=== VenueAvailability outages ===');
for (const kind of OUTAGE_KINDS) {
  takes(() => new lrvx.VenueAvailability().scheduleOutageEx(0, 1000, kind, 'hold'),
        `a known outage kind: ${kind}`);
}
for (const policy of ON_OUTAGE) {
  takes(() => new lrvx.VenueAvailability().scheduleOutage(0, 1000, policy),
        `a known onOpenOrders policy: ${policy}`);
  takes(() => new lrvx.VenueAvailability().scheduleOutageEx(0, 1000, 'total', policy),
        `a known onOpenOrders policy for scheduleOutageEx: ${policy}`);
}
for (const bad of ['submit_down', 'Total', 'slow-degradation']) {
  refuses(() => new lrvx.VenueAvailability().scheduleOutageEx(0, 1000, bad, 'hold'),
          `scheduleOutageEx: outage kind ${bad}`, bad, OUTAGE_KINDS);
}
for (const bad of ['holdd', 'HOLD', 'expire_gtc']) {
  refuses(() => new lrvx.VenueAvailability().scheduleOutageEx(0, 1000, 'total', bad),
          `scheduleOutageEx: cancel policy ${bad}`, bad, ON_OUTAGE);
  refuses(() => new lrvx.VenueAvailability().scheduleOutage(0, 1000, bad),
          `scheduleOutage: cancel policy ${bad}`, bad, ON_OUTAGE);
  refuses(() => new lrvx.VenueAvailability().autoRandomOutages(1, 1000, bad),
          `autoRandomOutages: cancel policy ${bad}`, bad, ON_OUTAGE);
}
{
  // The outage from the issue: a kind that is misspelled no longer becomes 'total'.
  const venue = new lrvx.VenueAvailability();
  refuses(() => venue.scheduleOutageEx(0, 1000, 'submit_down', 'hold'),
          'the issue example with a misspelled kind', 'submit_down', OUTAGE_KINDS);
  const fresh = new lrvx.VenueAvailability();
  takes(() => fresh.scheduleOutageEx(0, 1000, 'submit_only_down', 'hold'),
        'the issue example with the correct kind');
  check(fresh.cancelsAllowed(10) === true, 'submit_only_down leaves cancels allowed');
}

console.log('=== SimulatedExecutor setters ===');
for (const mode of STP_MODES) {
  takes(() => new lrvx.SimulatedExecutor().setSTPMode(mode), `a known STP mode: ${mode}`);
}
for (const bad of ['cancel-newest', 'Decrement', 'cancel']) {
  refuses(() => new lrvx.SimulatedExecutor().setSTPMode(bad),
          `setSTPMode: ${bad}`, bad, STP_MODES);
}
for (const mode of FOK_MODES) {
  takes(() => new lrvx.SimulatedExecutor().setFokMode(mode), `a known FOK mode: ${mode}`);
}
for (const bad of ['single-price', 'Single_Price', 'any']) {
  refuses(() => new lrvx.SimulatedExecutor().setFokMode(bad),
          `setFokMode: ${bad}`, bad, FOK_MODES);
}
for (const mode of BRACKET_MODES) {
  takes(() => new lrvx.SimulatedExecutor().setBracketChildArmMode(mode),
        `a known bracket child arm mode: ${mode}`);
}
for (const bad of ['on_partial', 'ON_FULL_FILL', 'on_fill']) {
  refuses(() => new lrvx.SimulatedExecutor().setBracketChildArmMode(bad),
          `setBracketChildArmMode: ${bad}`, bad, BRACKET_MODES);
}
for (const mode of ICEBERG_MODES) {
  takes(() => new lrvx.SimulatedExecutor().setIcebergPriorityMode(mode),
        `a known iceberg priority mode: ${mode}`);
}
for (const bad of ['retian', 'Back', 'front']) {
  refuses(() => new lrvx.SimulatedExecutor().setIcebergPriorityMode(bad),
          `setIcebergPriorityMode: ${bad}`, bad, ICEBERG_MODES);
}

console.log('=== exportData and split ===');
for (const fmt of EXPORT_FORMATS) {
  takes(() => lrvx.exportData(inPath, outPath, fmt), `a known export format: ${fmt}`);
}
takes(() => lrvx.exportData(inPath, outPath), 'exportData with the format left out');
for (const bad of ['jsonl', 'JSON', 'csv']) {
  refuses(() => lrvx.exportData(inPath, outPath, bad),
          `exportData: format ${bad}`, bad, EXPORT_FORMATS);
}
for (const mode of SPLIT_MODES) {
  takes(() => lrvx.split(inPath, outPath, mode), `a known split mode: ${mode}`);
}
takes(() => lrvx.split(inPath, outPath), 'split with the mode left out');
for (const bad of ['event-count', 'Time', 'bytes']) {
  refuses(() => lrvx.split(inPath, outPath, bad),
          `split: mode ${bad}`, bad, SPLIT_MODES);
}

console.log(`\n${passed} passed, ${failed} failed`);
process.exit(failed === 0 ? 0 : 1);
