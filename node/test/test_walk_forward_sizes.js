'use strict';

// WalkForwardRunner sizes are whole numbers above zero.

const assert = require('assert');
const path = require('path');
const lrvx = require(path.join(__dirname, '..'));

const reg = new lrvx.SymbolRegistry();
const good = { mode: 'sliding', trainSize: 50, testSize: 25, step: 25 };
const make = (cfg) => new lrvx.WalkForwardRunner(reg, 0, 10000, cfg);

for (const name of ['trainSize', 'testSize', 'step']) {
  for (const bad of [0, -5, 2.5, NaN, Infinity, 0n, -5n]) {
    assert.throws(() => make({ ...good, [name]: bad }),
                  (e) => e instanceof RangeError && e.message.includes(name) &&
                         e.message.endsWith(`got ${bad}`),
                  `${name}: ${bad}`);
  }
}
assert.throws(() => make({ ...good, minTrainSize: -1 }), RangeError);
make(good);
make({ testSize: 25n, minTrainSize: 0 });

console.log('test_walk_forward_sizes: OK');
