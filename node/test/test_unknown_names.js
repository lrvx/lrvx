'use strict';
/**
 * node/test/test_unknown_names.js
 *
 * A misspelled venue, outage kind or mode name used to fall through to
 * another setting with no error: loadProfile('OKX_SWAP') took the Binance
 * rules, scheduleOutageEx(..., 'submit_down', ...) took a total outage.
 * Every allowed name still works, and an unknown or wrong-case name
 * throws a TypeError naming what was given and the allowed names (#811).
 *
 * Run from repo root:
 *   cd node && node test/test_unknown_names.js
 */

const path = require('path');
const lrvx = require(path.join(__dirname, '..'));

let passed = 0;
let failed = 0;
function check(cond, msg) {
  if (cond) { passed++; console.log(`  ok  ${msg}`); }
  else { failed++; console.error(`  FAIL  ${msg}`); }
}
function ok(fn, label) {
  try { fn(); check(true, label); }
  catch (e) { check(false, `${label}: threw ${e.message}`); }
}
function throwsNaming(fn, given, allowed, label) {
  try {
    fn();
    check(false, `${label}: nothing was thrown`);
  } catch (e) {
    const m = String(e.message);
    check(e instanceof TypeError && m.includes(`'${given}'`) &&
          allowed.every((name) => m.includes(`'${name}'`)),
          `${label}: "${m}"`);
  }
}

const engine = new lrvx.LiquidationEngine();
for (const name of ['binance_um_futures', 'bybit_linear', 'okx_swap']) {
  ok(() => engine.loadProfile(name), `loadProfile('${name}')`);
}
for (const bad of ['OKX_SWAP', 'deribit', 'binance']) {
  throwsNaming(() => engine.loadProfile(bad), bad,
               ['binance_um_futures', 'bybit_linear', 'okx_swap'],
               `loadProfile('${bad}') throws`);
}

const venue = new lrvx.VenueAvailability();
for (const kind of ['total', 'submit_only_down', 'submit_only',
                    'cancel_only_down', 'cancel_only', 'slow_degradation',
                    'stale_book', 'wrong_side_recovery']) {
  ok(() => venue.scheduleOutageEx(0, 1000, kind, 'hold'),
     `scheduleOutageEx kind '${kind}'`);
}
for (const policy of ['cancel_all', 'hold', 'expire_gtc_after']) {
  ok(() => venue.scheduleOutage(0, 1000, policy),
     `scheduleOutage policy '${policy}'`);
  ok(() => venue.autoRandomOutages(1, 1000, policy),
     `autoRandomOutages policy '${policy}'`);
}
throwsNaming(() => venue.scheduleOutageEx(0, 1000, 'submit_down', 'hold'),
             'submit_down', ['total', 'submit_only_down'],
             "scheduleOutageEx kind 'submit_down' throws");
throwsNaming(() => venue.scheduleOutageEx(0, 1000, 'total', 'HOLD'),
             'HOLD', ['cancel_all', 'hold'],
             "scheduleOutageEx policy 'HOLD' throws");
throwsNaming(() => venue.scheduleOutage(0, 1000, 'keep'),
             'keep', ['cancel_all', 'hold', 'expire_gtc_after'],
             "scheduleOutage policy 'keep' throws");

const executor = new lrvx.SimulatedExecutor();
for (const mode of ['none', 'cancel_newest', 'cancel_oldest',
                    'cancel_both', 'decrement']) {
  ok(() => executor.setSTPMode(mode), `setSTPMode('${mode}')`);
}
throwsNaming(() => executor.setSTPMode('CANCEL_NEWEST'), 'CANCEL_NEWEST',
             ['none', 'cancel_newest'], "setSTPMode('CANCEL_NEWEST') throws");
for (const mode of ['any_price', 'single_price']) {
  ok(() => executor.setFokMode(mode), `setFokMode('${mode}')`);
  check(executor.fokMode() === mode, `fokMode() is '${mode}'`);
}
throwsNaming(() => executor.setFokMode('single'), 'single',
             ['any_price', 'single_price'], "setFokMode('single') throws");
for (const mode of ['on_full_fill', 'on_partial_fill']) {
  ok(() => executor.setBracketChildArmMode(mode),
     `setBracketChildArmMode('${mode}')`);
}
throwsNaming(() => executor.setBracketChildArmMode('partial'), 'partial',
             ['on_full_fill', 'on_partial_fill'],
             "setBracketChildArmMode('partial') throws");
for (const mode of ['back', 'retain']) {
  ok(() => executor.setIcebergPriorityMode(mode),
     `setIcebergPriorityMode('${mode}')`);
}
throwsNaming(() => executor.setIcebergPriorityMode('RETAIN'), 'RETAIN',
             ['back', 'retain'], "setIcebergPriorityMode('RETAIN') throws");

// The name is checked before any file is touched.
for (const mode of ['time', 'event_count', 'size', 'symbol']) {
  ok(() => lrvx.split('/nonexistent/in', '/nonexistent/out', mode),
     `split mode '${mode}' is accepted`);
}
throwsNaming(() => lrvx.split('/nonexistent/in', '/nonexistent/out', 'TIME'),
             'TIME', ['time', 'event_count', 'size', 'symbol'],
             "split mode 'TIME' throws");
for (const format of ['csv', 'json', 'jsonlines', 'binary']) {
  ok(() => lrvx.exportData('/nonexistent/in', '/nonexistent/out', format),
     `exportData format '${format}' is accepted`);
}
throwsNaming(
    () => lrvx.exportData('/nonexistent/in', '/nonexistent/out', 'JSON'),
    'JSON', ['csv', 'json', 'jsonlines', 'binary'],
    "exportData format 'JSON' throws");

console.log(`\n${passed} passed, ${failed} failed`);
process.exit(failed === 0 ? 0 : 1);
