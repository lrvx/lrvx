// test_dex.js -- the lrvx/dex comfort layer, the Node mirror of
// python/tests/test_dex*.py. Verifies every quote matches the raw ammCurve* binding to
// the wei, that the silent-wrong-answer footgun raises, that CLMM state reads back, and
// that the router / arb / tape produce the same figures as the Python suite.

'use strict';

const lrvx = require('..');
const dex = lrvx.dex;

let failed = false;
function check(label, ok) {
  if (!ok) { console.error('FAIL: ' + label); failed = true; }
  else console.log('ok: ' + label);
}
function throws(label, fn) {
  let threw = false;
  try { fn(); } catch (_) { threw = true; }
  check(label, threw);
}

const WETH = new dex.Token('WETH', 18);
const USDC = new dex.Token('USDC', 6);

// -- units --
(function testAmountAndToken() {
  const a = dex.Amount.parse('50000 USDC', { USDC, WETH });
  check('amount parse wei', a.wei === 50000n * 10n ** 6n && a.token === USDC);
  check('toWei fraction', WETH.toWei('1.5') === 15n * 10n ** 17n);
  check('amount toString', WETH.amount('2.5').toString() === '2.5 WETH');
  check('toHuman exact', USDC.toHuman(50000n * 10n ** 6n) === '50000');
})();

// -- constant product, exact vs raw curve --
(function testConstantProduct() {
  const p = new dex.UniswapV2(WETH, USDC, { reserves: ['1000 WETH', '2000000 USDC'], fee: '0.30%' });
  check('spot price', p.spotPrice === 2000);
  const q = p.quote('10 WETH');
  const raw = lrvx.ammCurveConstantProduct(1000n * 10n ** 18n, 2000000n * 10n ** 6n, 997, 1000);
  check('quote matches raw to the wei',
    q.exactWei === lrvx.ammCurveAmountOut(raw, 0, 1, 10n * 10n ** 18n));
  check('quote out token + impact', q.out.token === USDC && q.priceImpact > 0);
  // PancakeSwap 0.25%.
  const pc = new dex.UniswapV2(WETH, USDC,
    { reserves: ['1000 WETH', '2000000 USDC'], fee: '0.25%', feeDen: 10000 });
  const rawPc = lrvx.ammCurveConstantProduct(1000n * 10n ** 18n, 2000000n * 10n ** 6n, 9975, 10000);
  check('pancake fee maps',
    pc.quote('10 WETH').exactWei === lrvx.ammCurveAmountOut(rawPc, 0, 1, 10n * 10n ** 18n));
})();

// -- V2 fee without feeDen: exact, and the same amounts as Python (#757) --
(function testV2FeeExact() {
  const A = new dex.Token('AAA', 6), B = new dex.Token('BBB', 6);
  const reserves = ['1000000 AAA', '1000000 BBB'];
  // fee, fee in wei on 1000 AAA, keep num/den, amount out in wei:
  // python/tests/test_dex.py has the same table.
  const table = [
    ['0.30%', 3000000n, 997, 1000, 996006981n],
    ['0.25%', 2500000n, 9975, 10000, 996505985n],
    ['0.05%', 500000n, 9995, 10000, 998501997n],
    ['0.01%', 100000n, 9999, 10000, 998901198n],
  ];
  for (const [fee, feeWei, num, den, outWei] of table) {
    const q = new dex.UniswapV2(A, B, { reserves, fee }).quote('1000 AAA');
    check(`${fee} fee to the wei`, q.fee.wei === feeWei);
    check(`${fee} amount out to the wei`, q.exactWei === outWei);
    const raw = lrvx.ammCurveConstantProduct(10n ** 12n, 10n ** 12n, num, den);
    check(`${fee} matches the raw curve`, q.exactWei === lrvx.ammCurveAmountOut(raw, 0, 1, 10n ** 9n));
  }
  check('float fee read the same way',
    new dex.UniswapV2(A, B, { reserves, fee: 0.0025 }).quote('1000 AAA').fee.wei === 2500000n);
  const thrown = (opts) => { try { new dex.UniswapV2(A, B, { reserves, ...opts }); } catch (e) { return e; } return null; };
  const e1 = thrown({ fee: '0.25%', feeDen: 1000 });
  check('fee that feeDen cannot write throws a RangeError',
    e1 instanceof RangeError && e1.message.includes('0.25%') && e1.message.includes('feeDen=1000'));
  const e2 = thrown({ fee: '0.005%' });
  check('fee finer than 0.01% without feeDen throws', e2 instanceof RangeError && e2.message.includes('0.005%'));
  check('a feeDen that writes the fee still works',
    new dex.UniswapV2(A, B, { reserves, fee: '0.005%', feeDen: 100000 }).quote('1000 AAA').fee.wei === 50000n);
})();

// -- uniswap v3 read-back + from_price --
(function testV3() {
  const v3 = new dex.UniswapV3(USDC, WETH,
    { sqrtPriceX96: 1959100328691929984878240664321702n, liquidity: 2580696918646962643n, fee: '0.05%' });
  check('v3 quote to the wei', v3.quote('1000 USDC').exactWei === 611128907033491490n);
  check('v3 sqrt read-back', v3.sqrtPrice === 1959100328691929984878240664321702n);
  check('v3 liquidity read-back', v3.liquidity === 2580696918646962643n);
  const built = dex.UniswapV3.fromPrice(USDC, WETH,
    { price: v3.spotPrice, liquidity: 2580696918646962643n, fee: '0.05%' });
  const rel = Number(built.sqrtPrice - v3.sqrtPrice) / Number(v3.sqrtPrice);
  check('fromPrice reconstructs sqrt', Math.abs(rel) < 1e-9);
})();

// -- guard-rail kills the footgun --
(function testGuardrail() {
  const v3 = new dex.UniswapV3(USDC, WETH,
    { sqrtPriceX96: 1959100328691929984878240664321702n, liquidity: 2580696918646962643n, fee: '0.05%' });
  throws('unknown token raises', () => v3.quote('1 DAI'));
  throws('vanishing output raises', () => v3.quote('0.000000000001 WETH'));
})();

// -- clone + depth monotone --
(function testCloneDepth() {
  const p = new dex.UniswapV2(WETH, USDC, { reserves: ['1000 WETH', '2000000 USDC'], fee: '0.30%' });
  const c = p.clone();
  p.swap('100 WETH');
  check('clone untouched', c.reserves[0].wei === 1000n * 10n ** 18n);
  check('original moved', p.reserves[0].wei === 1100n * 10n ** 18n);
  const rows = c.depth(['1 WETH', '50 WETH', '200 WETH']);
  const impacts = rows.map((r) => r.impactPct);
  check('slippage monotone',
    impacts[0] > 0 && impacts[0] <= impacts[1] && impacts[1] <= impacts[2]);
})();

// -- router best matches direct quote --
(function testRouter() {
  const uni = new dex.UniswapV2(WETH, USDC, { reserves: ['1000 WETH', '2000000 USDC'], fee: '0.30%' });
  const ray = new dex.RaydiumCp(WETH, USDC, { reserves: ['1000 WETH', '2000000 USDC'], tradeFee: '0.25%' });
  const r = new dex.Router([uni, ray]);
  const [pool, q] = r.best('50000 USDC', 'WETH');
  check('router picks lower-fee venue', pool === ray);
  check('router quote is that pool\'s own', q.out.wei === ray.quote('50000 USDC', 'WETH').out.wei);
  const tbl = r.table('50000 USDC', 'WETH');
  check('table sorted best-first', tbl[0].venue === 'RaydiumCp' && tbl[0].outHuman >= tbl[1].outHuman);
})();

// -- router counts tokens, not wei, when the decimals differ --
(function testRouterDecimals() {
  const btc18 = new dex.Token('WBTC', 18), btc8 = new dex.Token('WBTC', 8);
  const low = new dex.UniswapV2(btc18, USDC, { reserves: ['100 WBTC', '10000000 USDC'], fee: '0.30%' });
  const high = new dex.RaydiumCp(btc8, USDC, { reserves: ['100 WBTC', '5000000 USDC'], tradeFee: '0.30%' });
  for (const pools of [[low, high], [high, low]]) {
    const r = new dex.Router(pools);
    check('router picks the pool that returns more tokens', r.best('10000 USDC', 'WBTC')[0] === high);
    check('table lists it first',
      r.table('10000 USDC', 'WBTC').map((x) => x.venue).join() === 'RaydiumCp,UniswapV2');
  }

  // Equal token amounts at 18 and 6 decimals keep the order of the pools.
  const usd18 = new dex.Token('USD', 18), usd6 = new dex.Token('USD', 6);
  const a = new dex.UniswapV2(usd18, WETH, { reserves: ['1000 USD', '1000 WETH'], fee: '0%' });
  const b = new dex.RaydiumCp(usd6, WETH, { reserves: ['1000 USD', '1000 WETH'], tradeFee: '0%' });
  for (const pools of [[a, b], [b, a]]) {
    const r = new dex.Router(pools);
    check('router tie keeps the first pool', r.best('1000 WETH', 'USD')[0] === pools[0]);
    check('table tie keeps the order of the pools',
      r.table('1000 WETH', 'USD').map((x) => x.venue).join() === pools.map((p) => p.venue).join());
  }
})();

// -- arb depth-aware, validated by clone execution --
(function testArb() {
  const cheap = new dex.UniswapV2(WETH, USDC, { reserves: ['1000 WETH', '2000000 USDC'], fee: '0.30%' });
  const dear = new dex.UniswapV2(WETH, USDC, { reserves: ['1000 WETH', '2100000 USDC'], fee: '0.30%' });
  const a = dex.arb(cheap, dear);
  check('arb profitable', a.profitable && a.profit.wei > 0n);
  check('arb interior', a.size.wei > 0n && a.size.wei < dear.reserves[1].wei);
  // Re-run on clones and confirm the realised profit is exactly a.profit.
  const buy = cheap.clone(), sell = dear.clone();
  const t0out = buy.swap(USDC.amount(USDC.toHuman(a.size.wei)), 'WETH').out;
  const t1back = sell.swap(WETH.amount(t0out.humanString), 'USDC').out;
  check('arb profit matches clone execution', t1back.wei - a.size.wei === a.profit.wei);
  const same = dex.arb(cheap.clone(), cheap.clone());
  check('no edge when equal', !same.profitable && same.route === null);
})();

// -- tape replay matches the raw curve to the wei --
(function testTape() {
  const pool = new dex.UniswapV2(WETH, USDC, { reserves: ['1000 WETH', '2000000 USDC'], fee: '0.30%' });
  const tape = new dex.Tape(pool).fromSwaps([[1, '50 WETH'], [2, '50 WETH'], [3, '100000 USDC']]);
  const rows = tape.replay();
  const c = lrvx.ammCurveConstantProduct(1000n * 10n ** 18n, 2000000n * 10n ** 6n, 997, 1000);
  lrvx.ammCurveApplySwap(c, 0, 1, 50n * 10n ** 18n);
  lrvx.ammCurveApplySwap(c, 0, 1, 50n * 10n ** 18n);
  lrvx.ammCurveApplySwap(c, 1, 0, 100000n * 10n ** 6n);
  check('tape final reserve0', rows[rows.length - 1].reserve0 === lrvx.ammCurveBalance(c, 0));
  check('tape final reserve1', rows[rows.length - 1].reserve1 === lrvx.ammCurveBalance(c, 1));
  check('source pool untouched', pool.reserves[0].wei === 1000n * 10n ** 18n);
})();

// -- IL zero at entry, negative after a move; checkpoint drift flagged --
(function testIlAndDrift() {
  const pool = new dex.UniswapV2(WETH, USDC, { reserves: ['1000 WETH', '2000000 USDC'], fee: '0.30%' });
  const pos = new dex.LpPosition(pool, '100000 USDC');
  check('IL zero at entry', pos.impermanentLoss() === 0);
  pool.swap('200 WETH');
  check('IL negative after move', pos.impermanentLoss() < 0);

  const t = new dex.Tape(pool.clone());
  t.swap(1, '50 WETH');
  t.checkpoint(2, '999 WETH', '2000000 USDC');
  const rows = t.replay();
  check('checkpoint drift flagged', rows.driftCount === 1);
})();

if (failed) { console.error('test_dex: FAIL'); process.exit(1); }
console.log('test_dex: OK');
