'use strict';
/**
 * node/test/test_graph_indicators.js -- addIndicator() of IndicatorGraph and
 * StreamingIndicatorGraph.
 *
 * The node runs a copy of the indicator, from its initial state, over one
 * series of the bars. Its values are those of the indicator fed with the same
 * numbers; an indicator reads null where a node holds NaN.
 *
 * Run from repo root:
 *   cd node && node test/test_graph_indicators.js
 */

const path = require('path');
const { Worker } = require('worker_threads');
const lrvx = require(path.join(__dirname, '..'));

let passed = 0;
let failed = 0;
function check(cond, msg) {
  if (cond) { passed++; console.log(`  ok  ${msg}`); }
  else { failed++; console.error(`  FAIL  ${msg}`); }
}
function section(name, body) {
  console.log(`=== ${name} ===`);
  try {
    body();
  } catch (e) {
    check(false, `${name}: threw ${e && e.name}: ${e && e.message}`);
  }
}

// Constructor arguments of every indicator that reads one series.
const ONE_SERIES = {
  EMA: [14], SMA: [20], RMA: [14], RSI: [14], KAMA: [10, 2, 30], DEMA: [10], TEMA: [10],
  Slope: [12], Skewness: [20], Kurtosis: [20], RollingZScore: [30], ShannonEntropy: [20, 8],
  AutoCorrelation: [20, 3], MACD: [12, 26, 9], Bollinger: [20, 2], Highest: [14], Lowest: [14],
};
const SEVERAL_SERIES = {
  ATR: [14], CCI: [20], CHOP: [14], Stochastic: [14, 3], ParkinsonVol: [20],
  RogersSatchellVol: [20], Correlation: [20],
};
const make = (name) => new lrvx[name](...(ONE_SERIES[name] || SEVERAL_SERIES[name]));

// Multiples of 0.25, which the graph's fixed-point prices hold exactly.
const N = 120;
const close = Float64Array.from({ length: N }, (_, i) => 100 + 0.25 * ((7 * i * i + 3 * i) % 41));
const S = {
  close,
  high: close.map((c, i) => c + 0.25 * (1 + i % 5)),
  low: close.map((c, i) => c - 0.25 * (1 + i % 3)),
  volume: close.map((_, i) => 10 + 0.25 * (5 * i % 23)),
};
const setBars = (g, sym) => g.setBars(sym, S.close, S.high, S.low, S.volume);
const step = (sg, sym, i) => sg.step(sym, S.close[i], S.high[i], S.low[i], S.volume[i]);

const valueOf = (ind) => (ind.value === null ? NaN : ind.value);
const valuesOver = (ind, input) => Array.from(input, (x) => {
  ind.update(x);
  return valueOf(ind);
});

function checkSeries(got, want, msg) {
  const at = want.findIndex((w, i) => !Object.is(got[i], w));
  const where = at < 0 ? '' : `: [${at}] is ${got[at]}, want ${want[at]}`;
  check(got.length === want.length && at < 0, msg + where);
}

section('the tables hold every indicator', () => {
  const listed = [...Object.keys(ONE_SERIES), ...Object.keys(SEVERAL_SERIES)].sort();
  check(listed.join() === lrvx.list_indicators().sort().join(), `list_indicators(): ${listed}`);
});

section('every indicator over every source', () => {
  for (const name of Object.keys(ONE_SERIES)) {
    const g = new lrvx.IndicatorGraph();
    const sg = new lrvx.StreamingIndicatorGraph();
    const want = {};
    for (const source of Object.keys(S)) {
      g.addIndicator(source, make(name), source);
      sg.addIndicator(source, make(name), source);
      want[source] = valuesOver(make(name), S[source]);
      check(want[source].filter(Number.isFinite).length > 60, `${name} of ${source} has values`);
    }
    g.addIndicator('default', make(name));
    sg.addIndicator('default', make(name));
    want.default = want.close;

    setBars(g, 0);
    const nodes = Object.keys(want);
    const stepped = nodes.map(() => []);
    for (let i = 0; i < N; i++) {
      step(sg, 0, i);
      nodes.forEach((node, k) => stepped[k].push(sg.current(0, node)));
    }
    nodes.forEach((node, k) => {
      checkSeries(g.require(0, node), want[node], `${name} of ${node}, batch`);
      checkSeries(stepped[k], want[node], `${name} of ${node}, stepped`);
    });
  }
});

section('the node is a copy in the initial state', () => {
  for (const name of Object.keys(ONE_SERIES)) {
    const want = valuesOver(make(name), S.close);
    const g = new lrvx.IndicatorGraph();
    const sg = new lrvx.StreamingIndicatorGraph();
    const ind = make(name);
    valuesOver(ind, S.volume);
    const value = ind.value;
    g.addIndicator('x', ind);
    sg.addIndicator('x', ind);
    const stepped = [];
    for (let i = 0; i < N; i++) {
      if (i === 40) {
        check(Object.is(ind.value, value) && ind.count === N, `${name}: the original is unchanged`);
        ind.update(1e6);
      }
      if (i === 60) ind.reset();
      step(sg, 0, i);
      stepped.push(sg.current(0, 'x'));
    }
    setBars(g, 0);
    checkSeries(g.require(0, 'x'), want, `${name} fed before, batch`);
    checkSeries(stepped, want, `${name} fed before, stepped`);
  }
});

section('a refused call throws and leaves the graph as it was', () => {
  const notOneSeries = /indicator must be an indicator that reads one series/;
  const ema = new lrvx.EMA(3);
  // Arguments after the name, the type of the error and its message.
  const refused = [
    ...Object.keys(SEVERAL_SERIES).map((name) => [[make(name)], TypeError, notOneSeries]),
    ...[undefined, null, 5, 'EMA', {}, lrvx.EMA, new lrvx.IndicatorGraph(),
        new lrvx.PositionTracker(lrvx.POSITION_FIFO)].map((v) => [[v], TypeError, notOneSeries]),
    [[ema, 'open'], TypeError, /source/],
    [[ema, 'CLOSE'], TypeError, /source/],
    [[ema, ''], TypeError, /source/],
    [[ema, null], TypeError, /source/],
    [[ema, {}], TypeError, /source/],
    [[ema, 4], RangeError, /source/],
  ];
  const checkThrows = (fn, Type, text, msg) => {
    let error = null;
    try { fn(); } catch (e) { error = e; }
    check(error instanceof Type && text.test(error.message), `${msg}: ${error}`);
  };
  const kept = valuesOver(new lrvx.SMA(2), S.high)[N - 1];
  const added = valuesOver(new lrvx.EMA(3), S.close)[N - 1];
  for (const Graph of [lrvx.IndicatorGraph, lrvx.StreamingIndicatorGraph]) {
    const g = new Graph();
    g.addIndicator('kept', new lrvx.SMA(2), 'high');
    const batch = Graph === lrvx.IndicatorGraph;
    if (batch) setBars(g, 0);
    else for (let i = 0; i < N; i++) step(g, 0, i);
    const last = (name) => (batch ? g.require(0, name)[N - 1] : g.current(0, name));

    refused.forEach(([args, Type, text], k) => {
      const what = `${Graph.name}, refused call ${k}`;
      for (const name of ['new', 'kept']) {
        checkThrows(() => g.addIndicator(name, ...args), Type, text, `${what}, '${name}'`);
      }
      checkThrows(() => last('new'), Error, /new/, `${what}: no node`);
      if (batch) g.invalidateAll();
      check(last('kept') === kept, `${what}: the other node keeps its values`);
    });
    for (const name of [undefined, null, 5, {}]) {
      const what = `${Graph.name}, name ${name}`;
      checkThrows(() => g.addIndicator(name, ema), TypeError, /name/, what);
    }
    checkThrows(() => g.addIndicator(), TypeError, /name/, `${Graph.name}, no arguments`);
    g.addIndicator('new', ema);
    check(last('new') === added, `${Graph.name} works after the refused calls`);
  }
});

section('a source is also taken as its code', () => {
  const g = new lrvx.IndicatorGraph();
  const sources = ['close', 'high', 'low', 'volume'];
  sources.forEach((source, code) => g.addIndicator(source, new lrvx.EMA(3), code));
  setBars(g, 0);
  for (const source of sources) {
    checkSeries(g.require(0, source), valuesOver(new lrvx.EMA(3), S[source]), `code of ${source}`);
  }
});

section('a taken name replaces the node', () => {
  const g = new lrvx.IndicatorGraph();
  g.addIndicator('x', new lrvx.SMA(2), 'high');
  g.addIndicator('x', new lrvx.EMA(3));
  setBars(g, 0);
  checkSeries(g.require(0, 'x'), valuesOver(new lrvx.EMA(3), S.close), 'the second indicator');
});

section('an instance of a subclass is an indicator', () => {
  class MyEma extends lrvx.EMA {}
  const g = new lrvx.IndicatorGraph();
  g.addIndicator('x', new MyEma(3));
  setBars(g, 0);
  checkSeries(g.require(0, 'x'), valuesOver(new lrvx.EMA(3), S.close), 'subclass of EMA');
});

section('symbols are separate and reset starts over', () => {
  const sg = new lrvx.StreamingIndicatorGraph();
  sg.addIndicator('ema', new lrvx.EMA(4));
  let fed = [[], []];
  const got = [[], []];
  const want = [[], []];
  for (let i = 0; i < N; i++) {
    if (i === 60) { sg.reset(0); fed[0] = []; }
    if (i === 90) { sg.resetAll(); fed = [[], []]; }
    if (i === 60 || i === 90) {
      check(Number.isNaN(sg.current(0, 'ema')), `no value after reset, bar ${i}`);
    }
    const sym = i % 3 === 0 ? 1 : 0;
    step(sg, sym, i);
    fed[sym].push(S.close[i]);
    for (const s of [0, 1]) {
      got[s].push(sg.current(s, 'ema'));
      want[s].push(fed[s].length ? valuesOver(new lrvx.EMA(4), fed[s]).pop() : NaN);
    }
  }
  for (const s of [0, 1]) checkSeries(got[s], want[s], `symbol ${s}`);
});

section('a dependent node reads its values', () => {
  const want = valuesOver(new lrvx.SMA(5), S.high).map((v, i) => S.close[i] + v);
  const g = new lrvx.IndicatorGraph();
  g.addIndicator('sma', new lrvx.SMA(5), 'high');
  g.addNode('sum', ['sma'], (graph, sym) => {
    const sma = graph.get(sym, 'sma');
    return graph.close(sym).map((c, i) => c + sma[i]);
  });
  setBars(g, 0);
  checkSeries(g.require(0, 'sum'), want, 'batch');

  // This class has no get(): a node reads the last value of another one.
  const sg = new lrvx.StreamingIndicatorGraph();
  sg.addIndicator('sma', new lrvx.SMA(5), 'high');
  sg.addNode('sum', ['sma'], (graph, sym) => {
    const sma = graph.current(sym, 'sma');
    return graph.close(sym).map((c) => c + sma);
  });
  const stepped = [];
  for (let i = 0; i < N; i++) { step(sg, 0, i); stepped.push(sg.current(0, 'sum')); }
  checkSeries(stepped, want, 'stepped');
});

// The graph holds a copy, so nothing keeps the caller's indicators.
require('v8').setFlagsFromString('--expose_gc');
const gc = require('vm').runInNewContext('gc');
const kept = new lrvx.IndicatorGraph();
const refs = Array.from({ length: 20 }, (_, i) => {
  const ind = new lrvx.EMA(3);
  kept.addIndicator(`x${i}`, ind);
  return new WeakRef(ind);
});
setTimeout(() => {
  gc();
  const alive = refs.filter((ref) => ref.deref() !== undefined).length;
  check(alive <= 1, `the graph keeps no indicator alive: ${alive} of ${refs.length}`);
}, 0);

// Each thread has its own indicator classes; the graph tells an indicator by
// the class of the calling thread.
const lastEma = (lib) => {
  const sg = new lib.StreamingIndicatorGraph();
  sg.addIndicator('ema', new lib.EMA(3));
  for (const c of [1, 2, 3, 4]) sg.step(0, c);
  return sg.current(0, 'ema');
};
console.log('=== a worker thread ===');
const worker = new Worker(
  `const lrvx = require(${JSON.stringify(path.join(__dirname, '..'))});
   require('worker_threads').parentPort.postMessage((${lastEma})(lrvx));`, { eval: true });
worker.on('message', (value) => check(value === 3, `in the worker: ${value}`));
worker.on('error', (e) => check(false, `the worker threw ${e}`));
worker.on('exit', () => {
  check(lastEma(lrvx) === 3, 'in the main thread after the worker');
  console.log(`\n${passed} passed, ${failed} failed`);
  process.exit(failed > 0 ? 1 : 0);
});
