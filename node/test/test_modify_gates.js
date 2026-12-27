'use strict';
/**
 * node/test/test_modify_gates.js -- emit.modify and the pre-trade gates.
 *
 * A modify that keeps the price and asks for no more than is left of the order
 * passes unasked. Every other one is shown to the gates as the order it would
 * become, and a refusal leaves the order as it was. The executor is an
 * in-process object: nothing leaves the process.
 *
 * Run from repo root:
 *   cd node && node test/test_modify_gates.js
 */

const path = require('path');
const lrvx = require(path.join(__dirname, '..'));

let passed = 0;
let failed = 0;
function check(cond, msg) {
  if (cond) { passed++; console.log(`  ok  ${msg}`); }
  else { failed++; console.error(`  FAIL  ${msg}`); }
}

const refused = {killSwitch: false, orderValidator: false, riskManager: false};
const asked = [];
function answer(gate) {
  return (signal) => {
    asked.push({gate, signal});
    return !refused[gate];
  };
}

const reg = new lrvx.SymbolRegistry();
const sym = reg.addSymbol('test', 'BTCUSDT', 0.01);
const replaced = [];
const runner = new lrvx.Runner(reg, () => {}, false);
runner.setExecutor({
  submit() {},
  replace(oldId, order) { replaced.push([oldId, order.price, order.quantity]); },
});
runner.setKillSwitch({check: answer('killSwitch')});
runner.setOrderValidator({validate: answer('orderValidator')});
runner.setRiskManager({allow: answer('riskManager')});

let step = null;
runner.addStrategy({
  symbols: [sym],
  onTrade(_ctx, _trade, emit) { step(emit); },
});
runner.start();

// One emit per trade: what it returned, what it left in lastError(), which
// gates it was shown to and what the executor was told to replace.
let at = 1000n;
function emitted(fn) {
  asked.length = 0;
  replaced.length = 0;
  const out = {};
  step = (emit) => {
    out.id = fn(emit);
    out.error = lrvx.lastError();
  };
  runner.onTrade(Number(sym), 100, 1, true, at);
  at += 1n;
  out.gates = asked.map((a) => a.gate).join(',');
  out.signals = asked.map((a) => a.signal);
  out.replaced = JSON.stringify(replaced);
  return out;
}

const ALL = 'killSwitch,orderValidator,riskManager';
const order = emitted((emit) => emit.limitBuy(90, 3));
check(order.gates === ALL && order.error === '', `the order passed all three (${order.gates})`);
const id = order.id;

console.log('=== a growth is refused by each gate ===');
for (const [gate, name, token, upTo] of [
  ['riskManager', 'risk manager', 'risk_manager', ALL],
  ['orderValidator', 'order validator', 'order_validator', 'killSwitch,orderValidator'],
  ['killSwitch', 'kill switch', 'kill_switch', 'killSwitch'],
]) {
  refused[gate] = true;
  const r = emitted((emit) => emit.modify(id, 90, 100));
  check(r.gates === upTo, `${name}: asked in order, up to the one that refused (${r.gates})`);
  check(r.replaced === '[]', `${name}: nothing reached the executor (${r.replaced})`);
  const want = `emit: modify signal for order ${id} on symbol ${Number(sym)} was dropped by the ` +
      `${name}; it reached neither on_signal nor the executor [${token}]`;
  check(r.error === want, `${name}: lastError() says why ('${r.error}')`);
  for (const s of r.signals) {
    check(s.orderId === id && s.symbol === Number(sym) && s.side === 'buy' &&
          s.orderType === 'limit' && s.price === 90 && s.quantity === 100,
          `${name}: shown the order it would become (${JSON.stringify(s)})`);
  }
}

console.log('=== a shrink at the same price passes with all three refusing ===');
{
  const r = emitted((emit) => emit.modify(id, 90, 1));
  check(r.gates === '', `no gate was asked (${r.gates})`);
  check(r.replaced === JSON.stringify([[id, 90, 1]]), `it reached the executor (${r.replaced})`);
  check(r.error === '', `and left no error ('${r.error}')`);
}

console.log('=== a new price is asked about even with a smaller quantity ===');
{
  const r = emitted((emit) => emit.modify(id, 91, 0.5));
  check(r.gates === 'killSwitch', `the kill switch was asked (${r.gates})`);
  check(r.replaced === '[]', `and nothing reached the executor (${r.replaced})`);
  check(r.error.endsWith('[kill_switch]'), `lastError() says why ('${r.error}')`);
}

console.log('=== a growth the gates allow goes through ===');
{
  refused.killSwitch = refused.orderValidator = refused.riskManager = false;
  const r = emitted((emit) => emit.modify(id, 90, 2));
  check(r.gates === ALL, `all three were asked (${r.gates})`);
  check(r.replaced === JSON.stringify([[id, 90, 2]]), `it reached the executor (${r.replaced})`);
  check(r.error === '', `and left no error ('${r.error}')`);
}

runner.stop();
check(runner.hookErrors().length === 0, 'no hook failed');

console.log(`\n${passed} passed, ${failed} failed`);
process.exit(failed === 0 ? 0 : 1);
