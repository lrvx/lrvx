'use strict';

// FeeSchedule.currentTierIndex answers for a time, not for the last fill.

const assert = require('assert');
const lrvx = require('..');

const DAY = 86400n * 10n ** 9n;
const start = 1766000000n * 10n ** 9n;

const fees = new lrvx.FeeSchedule();
fees.loadProfile('binance_um_futures');
fees.recordFill(start, 60000000);
const high = fees.currentTierIndex();
assert.ok(high > 0);
assert.strictEqual(fees.currentTierIndex(start + 29n * DAY), high);
assert.strictEqual(fees.currentTierIndex(start + 31n * DAY), 0);
assert.strictEqual(fees.currentTierIndex(start - DAY), high);
assert.strictEqual(fees.currentTierIndex(), high);
assert.ok(Math.abs(fees.feeFor(start + 31n * DAY, 1000000, false) - 400) < 1e-9);
assert.strictEqual(fees.currentTierIndex(), 0);

console.log('test_fee_tier_index_time: OK');
