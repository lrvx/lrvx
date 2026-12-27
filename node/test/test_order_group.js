// Multi-leg order group state machine, NAPI parity test.

const lrvx = require('..');
const { OrderGroupPolicy, OrderGroupState } = lrvx;

function check(label, ok) {
  if (!ok) { console.error('FAIL: ' + label); process.exit(1); }
  console.log('ok: ' + label);
}

check('OrderGroupPolicy exposes named constants',
      OrderGroupPolicy.BestEffort === 'BestEffort'
      && OrderGroupPolicy.AllOrNothing === 'AllOrNothing'
      && OrderGroupPolicy.OneSided === 'OneSided');

// --- BestEffort: nothing reverts; leg state reflects events as-is.
{
  const g = new lrvx.OrderGroup({ parentSignalId: 1, policy: OrderGroupPolicy.BestEffort });
  const a = g.addMarketLeg(1, 0, 0.1);  // BTC buy
  const b = g.addMarketLeg(2, 1, 2.0);  // ETH sell
  check('legCount = 2', g.legCount() === 2);
  check('initial state Pending', g.state() === OrderGroupState.Pending);
  g.recordSubmit(a, 100);
  g.recordSubmit(b, 101);
  check('post-submit state Submitted', g.state() === OrderGroupState.Submitted);
  g.recordFill(a, 0.1);
  g.recordFailure(b);
  check('partial fill + failure → PartiallyFilled', g.state() === OrderGroupState.PartiallyFilled);
  check('BestEffort recommends nothing', g.recommendedActions().length === 0);
  check('legState returns string', g.legState(0) === 'Filled' && g.legState(1) === 'Failed');
}

// --- OneSided via string policy.
{
  const g = new lrvx.OrderGroup({ parentSignalId: 2, policy: 'OneSided' });
  g.addLimitLeg(1, 0, 50000.0, 0.1);
  g.addLimitLeg(2, 1, 3000.0, 1.5);
  g.recordSubmit(0, 200);
  g.recordSubmit(1, 201);
  g.recordFill(0, 0.1);
  const acts = g.recommendedActions();
  check('OneSided: 1 cancel for unfilled leg', acts.length === 1);
  check('OneSided: cancel kind', acts[0].kind === 'cancel');
  check('OneSided: cancel leg index 1', acts[0].legIndex === 1);
  check('OneSided: cancel order id 201', acts[0].orderId === 201);
}

// --- AllOrNothing using the constant.
{
  const g = new lrvx.OrderGroup({ parentSignalId: 3, policy: OrderGroupPolicy.AllOrNothing });
  g.addMarketLeg(1, 0, 0.1);
  g.addMarketLeg(2, 1, 2.0);
  g.recordSubmit(0, 300);
  g.recordSubmit(1, 301);
  g.recordFill(0, 0.1);
  g.recordFailure(1);
  check('AllOrNothing: state Reverting', g.state() === OrderGroupState.Reverting);
  const acts = g.recommendedActions();
  check('AllOrNothing: 1 revert action for filled leg', acts.length === 1);
  check('AllOrNothing: revert kind', acts[0].kind === 'revert');
  check('AllOrNothing: revert opposite side', acts[0].side === 1);
  check('AllOrNothing: revert symbol matches', acts[0].symbol === 1);
  check('AllOrNothing: revert qty matches fill', Math.abs(acts[0].qty - 0.1) < 1e-9);
}

// --- Bad policy string throws.
{
  let threw = false;
  try {
    new lrvx.OrderGroup({ policy: 'Garbage' });
  } catch (e) { threw = true; }
  check('unknown policy string throws', threw);
}

// --- Group risk gate: basket over concentration cap is denied.
{
  const g = new lrvx.OrderGroup();
  g.addMarketLeg(1, 0, 0.1);
  g.addMarketLeg(2, 1, 2.0);
  g.setRiskLimits({ maxConcentrationPct: 0.05 });
  const breach = g.precheckSubmission({ equity: 100000, marketRefPrices: [50000, 3000] });
  check('risk gate denies oversized basket', breach.denied === true);
  check('risk gate names the rule', breach.rule === 'maxConcentrationPct');

  // Tiny basket OK.
  const g2 = new lrvx.OrderGroup();
  g2.addMarketLeg(1, 0, 0.001);
  g2.setRiskLimits({ maxConcentrationPct: 0.05 });
  check('risk gate allows small basket',
        g2.precheckSubmission({ equity: 100000, marketRefPrices: [50000] }).denied === false);
}

// --- autoDispatch fires emit calls and is idempotent.
{
  function fakeStrat() {
    return {
      cancels: [],
      buys: [],
      sells: [],
      emitCancel(oid) { this.cancels.push(oid); },
      emitMarketBuy(sym, qty) { this.buys.push([sym, qty]); },
      emitMarketSell(sym, qty) { this.sells.push([sym, qty]); },
    };
  }
  const s = fakeStrat();
  const g = new lrvx.OrderGroup({ policy: OrderGroupPolicy.AllOrNothing });
  g.addMarketLeg(1, 0, 0.1);
  g.addMarketLeg(2, 1, 2.0);
  g.recordSubmit(0, 100); g.recordSubmit(1, 101);
  g.recordFill(0, 0.1); g.recordFailure(1);
  const fired = g.autoDispatch(s);
  check('autoDispatch fires 1 action', fired === 1);
  check('autoDispatch emitted market sell to revert filled BTC',
        s.sells.length === 1 && s.sells[0][0] === 1
        && Math.abs(s.sells[0][1] - 0.1) < 1e-9);
  check('autoDispatch idempotent on re-call', g.autoDispatch(s) === 0);
}

// Records what autoDispatch sends; onEmit runs inside every emit.
function recorder(onEmit = () => {}) {
  const sent = [];
  const emit = (...action) => {
    // A dispatch that repeats itself must end as a failed check.
    if (sent.length >= 100) throw new Error('still sending ' + action.join(' '));
    sent.push(action.join(' '));
    onEmit();
  };
  return {
    sent,
    emitCancel(oid) { emit('cancel', oid); },
    emitMarketBuy(sym, qty) { emit('buy', sym, qty); },
    emitMarketSell(sym, qty) { emit('sell', sym, qty); },
  };
}

function pairWithoutIds() {
  const g = new lrvx.OrderGroup({ policy: OrderGroupPolicy.AllOrNothing });
  g.addMarketLeg(1, 0, 1.0);
  g.addMarketLeg(2, 1, 10.0);
  return g;
}

function brokenPair() {
  const g = new lrvx.OrderGroup({ policy: OrderGroupPolicy.AllOrNothing });
  g.addMarketLeg(1, 0, 1.0);
  g.addMarketLeg(2, 1, 10.0);
  g.recordSubmit(0, 300); g.recordSubmit(1, 301);
  g.recordFill(0, 0.5);
  g.recordFailure(1);
  return g;
}

// --- A leg filled in part and still resting is cancelled and reverted.
{
  const g = brokenPair();
  const s = recorder();
  check('resting part fill: two actions', g.autoDispatch(s) === 2);
  check('resting part fill: cancel, then revert',
        s.sent.join(', ') === 'cancel 300, sell 1 0.5');
  g.recordFill(0, 1.0);
  check('resting part fill: the rest is reverted once it fills',
        g.autoDispatch(s) === 1 && s.sent[s.sent.length - 1] === 'sell 1 0.5');
  check('resting part fill: nothing left', g.autoDispatch(s) === 0);
}

// --- autoDispatch called from inside an emit leaves the work to the outer call.
{
  const g = brokenPair();
  const nested = [];
  const s = recorder(() => nested.push(g.autoDispatch(s)));
  check('nested autoDispatch: the outer call sends two actions', g.autoDispatch(s) === 2);
  check('nested autoDispatch: each action is sent once',
        s.sent.join(', ') === 'cancel 300, sell 1 0.5');
  check('nested autoDispatch: the inner calls return 0', nested.join(', ') === '0, 0');
}

// --- A list read inside an emit does not count as sent.
{
  const g = brokenPair();
  g.recordCancel(0);
  const s = recorder(() => { g.recordFill(0, 0.75); g.recommendedActions(); });
  check('list read inside an emit: two reverts', g.autoDispatch(s) === 2);
  check('list read inside an emit: the later fill is reverted next',
        s.sent.join(', ') === 'sell 1 0.5, sell 1 0.25');
}

// --- What the strategy sends and marks by hand inside a cancel is not sent again.
for (const [kind, filled, expected] of [
  ['revert', 10.0, 'cancel 300, sell 1 0.5'],
  ['revert', 4.0, 'cancel 300, cancel 301, sell 1 0.5'],
  ['cancel', 4.0, 'cancel 300, sell 1 0.5, buy 2 4'],
]) {
  const g = pairWithoutIds();
  g.addMarketLeg(3, 0, 4.0);
  g.recordSubmit(0, 300); g.recordSubmit(1, 301); g.recordSubmit(2, 302);
  g.recordFill(0, 0.5); g.recordFill(1, filled);
  g.recordFailure(2);
  const position = { 1: 0.5, 2: -filled };
  const sent = [];
  const fired = g.autoDispatch({
    emitCancel(orderId) {
      sent.push(`cancel ${orderId}`);
      if (orderId !== 300) return;
      if (kind === 'revert') position[2] += filled;
      g.markActionDispatched(1, kind);
    },
    emitMarketBuy(symbol, qty) { sent.push(`buy ${symbol} ${qty}`); position[symbol] += qty; },
    emitMarketSell(symbol, qty) { sent.push(`sell ${symbol} ${qty}`); position[symbol] -= qty; },
  });
  const label = `${kind} of ${filled} marked inside a cancel`;
  check(`${label}: goes out once`,
        sent.join(', ') === expected && fired === sent.length);
  check(`${label}: no position left`,
        position[1] === 0 && position[2] === 0);
  check(`${label}: nothing left`, g.recommendedActions().length === 0);
}

// --- An order id is a Number up to 2^53 and a BigInt above, everywhere.
for (const [given, expected] of [
  [0, 0], [2 ** 53, 2 ** 53], [2n ** 53n, 2 ** 53], [2n ** 53n + 1n, 2n ** 53n + 1n],
  [2n ** 63n, 2n ** 63n], [2n ** 64n - 1n, 2n ** 64n - 1n],
]) {
  const g = pairWithoutIds();
  const label = `order id ${typeof given} ${given}`;
  g.recordSubmit(0, given);
  check(`${label}: legOrderId`, g.legOrderId(0) === expected);
  g.recordSubmit(0, 300);
  g.recordReplaceAccepted(0, given);
  check(`${label}: legOrderId after a replace`, g.legOrderId(0) === expected);
  check(`${label}: findLegByOrderId`,
        g.findLegByOrderId(given) === (expected === 0 ? null : 0));
  g.recordFailure(1);
  check(`${label}: listed`, g.recommendedActions()[0].orderId === expected);
  const ids = [];
  check(`${label}: one cancel`, g.autoDispatch({ emitCancel: (id) => ids.push(id) }) === 1);
  check(`${label}: sent`, ids.length === 1 && ids[0] === expected);
  check(`${label}: nothing left`, g.recommendedActions().length === 0);
}

// --- Anything else is refused and changes nothing.
{
  const g = pairWithoutIds();
  g.recordSubmit(0, 300);
  for (const bad of [NaN, Infinity, 300.5, -1, 2 ** 53 + 2, '300', undefined, null, true, -1n,
                     2n ** 64n]) {
    for (const [method, args] of [['recordSubmit', [0, bad]], ['recordReplaceAccepted', [0, bad]],
                                  ['findLegByOrderId', [bad]]]) {
      let error = null;
      try { g[method](...args); } catch (e) { error = e; }
      check(`${method}: ${typeof bad} ${bad} is refused`,
            error instanceof TypeError && /rderId must be/.test(error.message)
            && g.legOrderId(0) === 300 && g.legState(0) === 'Submitted');
    }
  }
}

// --- A replaced order keeps the leg; a rejected replace changes nothing.
{
  const g = brokenPair();
  check('findLegByOrderId: null for an unknown id', g.findLegByOrderId(302) === null);
  g.recordReplaceRejected(0);
  check('recordReplaceRejected keeps the order',
        g.legOrderId(0) === 300 && g.legState(0) === 'PartiallyFilled');
  g.recordReplaceAccepted(0, 302);
  check('recordReplaceAccepted: the new id, the same state',
        g.legOrderId(0) === 302 && g.legState(0) === 'PartiallyFilled');
  check('findLegByOrderId follows the replace',
        g.findLegByOrderId(302) === 0 && g.findLegByOrderId(300) === null);
  const s = recorder();
  g.autoDispatch(s);
  check('the new order is cancelled', s.sent.join(', ') === 'cancel 302, sell 1 0.5');
}

// --- An id that follows a fill leaves the leg as filled as it is.
{
  const g = pairWithoutIds();
  g.recordFill(0, 0.5);
  g.recordFill(1, 10.0);
  for (const [first, second] of [[300, 301], [302, 303]]) {
    g.recordSubmit(0, first);
    g.recordSubmit(1, second);
    check(`id ${first} after a fill: the states stay`,
          g.legState(0) === 'PartiallyFilled' && g.legState(1) === 'Filled');
    check(`id ${first} after a fill: the ids are recorded`,
          g.legOrderId(0) === first && g.legOrderId(1) === second);
  }
}

// --- An emit that throws leaves its action for the next call.
{
  const g = brokenPair();
  const error = new Error('no connection');
  let caught = null;
  try { g.autoDispatch(recorder(() => { throw error; })); } catch (e) { caught = e; }
  check('throwing emit: the error reaches the caller', caught === error);
  const s = recorder();
  check('throwing emit: the next call sends both actions',
        g.autoDispatch(s) === 2 && s.sent.join(', ') === 'cancel 300, sell 1 0.5');
}

// --- markActionDispatched marks the action of its kind; a wrong kind marks nothing.
{
  const list = (g) => g.recommendedActions()
      .map((a) => `${a.kind} ${a.kind === 'cancel' ? a.orderId : a.qty}`).join(', ');
  const g = brokenPair();
  check('mark by hand: a cancel and a revert to send', list(g) === 'cancel 300, revert 0.5');
  for (const args of [[0, 'Cancel'], [0, 'REVERT'], [0, ''], [0, undefined], [0]]) {
    let error = null;
    try { g.markActionDispatched(...args); } catch (e) { error = e; }
    check(`mark by hand: (${args.map(String).join(', ')}) is refused`,
          error instanceof TypeError && error.message.includes('kind must be'));
  }
  check('mark by hand: a refused kind marks nothing', list(g) === 'cancel 300, revert 0.5');
  g.markActionDispatched(0, 'cancel');
  check('mark by hand: "cancel" marks the cancel', list(g) === 'revert 0.5');
  g.recordFill(0, 0.75);
  g.markActionDispatched(0, 'revert');
  check('mark by hand: "revert" marks the quantity of the last list', list(g) === 'revert 0.25');

  const h = brokenPair();
  h.markActionDispatched(0, 'revert');
  check('mark by hand: "revert" leaves the cancel', list(h) === 'cancel 300');
}

// --- 40 legs, each filled in part: 39 cancels and 40 reverts.
{
  const g = new lrvx.OrderGroup({ policy: OrderGroupPolicy.AllOrNothing });
  const cancels = [];
  const reverts = [];
  for (let i = 0; i < 40; i++) {
    g.addMarketLeg(1 + i, 0, 1.0);
    g.recordSubmit(i, 100 + i);
    g.recordFill(i, 0.5);
    if (i > 0) cancels.push(`cancel ${100 + i}`);
    reverts.push(`sell ${1 + i} 0.5`);
  }
  g.recordFailure(0);
  check('40 legs: 79 recommended actions', g.recommendedActions().length === 79);
  const s = recorder();
  check('40 legs: 79 actions in one call', g.autoDispatch(s) === 79);
  check('40 legs: every leg, cancels first',
        s.sent.join(', ') === [...cancels, ...reverts].join(', '));
}

// --- OneSided pair-latency budget: SubmitFollower / Wait / CancelLeader.
{
  const g = new lrvx.OrderGroup({ policy: OrderGroupPolicy.OneSided });
  g.addLimitLeg(1, 0, 50000.0, 0.1);
  g.addLimitLeg(2, 1, 3000.0, 1.5);
  check('budget unset → wait',
        g.pairLatencyDecision({ leaderSubmitTsNs: 0, leaderAckTsNs: 0,
                                 ackReceived: false }) === 'wait');

  g.setPairLatencyBudgetNs(50_000_000);  // 50 ms
  const submitTs = 1_000_000_000;
  check('ack within budget → submit_follower',
        g.pairLatencyDecision({ leaderSubmitTsNs: submitTs,
                                 leaderAckTsNs: submitTs + 30_000_000,
                                 ackReceived: true }) === 'submit_follower');
  check('ack over budget → cancel_leader',
        g.pairLatencyDecision({ leaderSubmitTsNs: submitTs,
                                 leaderAckTsNs: submitTs + 60_000_000,
                                 ackReceived: true }) === 'cancel_leader');
  check('no ack, still inside budget → wait',
        g.pairLatencyDecision({ leaderSubmitTsNs: submitTs,
                                 leaderAckTsNs: submitTs + 10_000_000,
                                 ackReceived: false }) === 'wait');
  check('no ack, past budget → cancel_leader (timeout)',
        g.pairLatencyDecision({ leaderSubmitTsNs: submitTs,
                                 leaderAckTsNs: submitTs + 80_000_000,
                                 ackReceived: false }) === 'cancel_leader');
}

console.log('node order_group test ok');
