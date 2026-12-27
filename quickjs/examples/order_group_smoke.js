// Smoke test for the OrderGroup state machine in QuickJS strategies.
// Mirrors python/tests/test_order_group.py and node/test/test_order_group.js.

let passed = 0;
let failed = 0;
function check(cond, msg) {
    if (cond) { passed++; console.log('  ok  ' + msg); }
    else { failed++; console.log('  FAIL  ' + msg); }
}

// --- OneSided cancels remaining legs after first fill.
{
    var g = new OrderGroup({ parentSignalId: 1, policy: OrderGroupPolicy.OneSided });
    g.addLimitLeg(1, 0, 50000.0, 0.1);
    g.addLimitLeg(2, 1, 3000.0, 1.5);
    g.recordSubmit(0, 200);
    g.recordSubmit(1, 201);
    g.recordFill(0, 0.1);
    var acts = g.recommendedActions();
    check(acts.length === 1, 'OneSided: 1 cancel for unfilled leg');
    check(acts[0].kind === 'cancel', 'OneSided: cancel kind');
    check(acts[0].legIndex === 1, 'OneSided: cancel leg index 1');
    check(acts[0].orderId === 201, 'OneSided: cancel order id 201');
}

// --- AllOrNothing reverts filled legs on failure.
{
    var g = new OrderGroup({ policy: OrderGroupPolicy.AllOrNothing });
    g.addMarketLeg(1, 0, 0.1);
    g.addMarketLeg(2, 1, 2.0);
    g.recordSubmit(0, 300);
    g.recordSubmit(1, 301);
    g.recordFill(0, 0.1);
    g.recordFailure(1);
    check(g.state() === OrderGroupState.Reverting, 'AllOrNothing: state Reverting');
    var acts = g.recommendedActions();
    check(acts.length === 1 && acts[0].kind === 'revert',
          'AllOrNothing: 1 revert action');
    check(acts[0].symbol === 1 && acts[0].side === 1,
          'AllOrNothing: revert opposite side, same symbol');
    check(Math.abs(acts[0].qty - 0.1) < 1e-9,
          'AllOrNothing: revert qty matches fill');
}

// --- Pair-latency budget (OneSided helper).
{
    var g = new OrderGroup({ policy: OrderGroupPolicy.OneSided });
    g.addLimitLeg(1, 0, 50000.0, 0.1);
    g.addLimitLeg(2, 1, 3000.0, 1.5);

    check(g.pairLatencyDecision({ leaderSubmitTsNs: 0, leaderAckTsNs: 0,
                                   ackReceived: false }) === 'wait',
          'budget unset → wait');

    g.setPairLatencyBudgetNs(50_000_000);
    var submit = 1_000_000_000;

    check(g.pairLatencyDecision({ leaderSubmitTsNs: submit,
                                   leaderAckTsNs: submit + 30_000_000,
                                   ackReceived: true }) === 'submit_follower',
          'ack within budget → submit_follower');
    check(g.pairLatencyDecision({ leaderSubmitTsNs: submit,
                                   leaderAckTsNs: submit + 60_000_000,
                                   ackReceived: true }) === 'cancel_leader',
          'ack over budget → cancel_leader');
    check(g.pairLatencyDecision({ leaderSubmitTsNs: submit,
                                   leaderAckTsNs: submit + 10_000_000,
                                   ackReceived: false }) === 'wait',
          'no ack, still inside budget → wait');
    check(g.pairLatencyDecision({ leaderSubmitTsNs: submit,
                                   leaderAckTsNs: submit + 80_000_000,
                                   ackReceived: false }) === 'cancel_leader',
          'no ack, past budget → cancel_leader (timeout)');
}

// Records what autoDispatch sends; onEmit runs inside every emit.
function recorder(onEmit) {
    var sent = [];
    function emit(line) {
        // A dispatch that repeats itself must end as a failed check.
        if (sent.length >= 100) throw new Error('still sending ' + line);
        sent.push(line);
        if (onEmit) onEmit(line);
    }
    return {
        sent: sent,
        cancel: function (orderId) { emit('cancel ' + orderId); },
        marketBuy: function (o) { emit('buy ' + o.symbol + ' ' + o.qty); },
        marketSell: function (o) { emit('sell ' + o.symbol + ' ' + o.qty); },
    };
}

function pairWithoutIds() {
    var g = new OrderGroup({ policy: OrderGroupPolicy.AllOrNothing });
    g.addMarketLeg(1, 0, 1.0);
    g.addMarketLeg(2, 1, 10.0);
    return g;
}

function brokenPair() {
    var g = pairWithoutIds();
    g.recordSubmit(0, 300);
    g.recordSubmit(1, 301);
    g.recordFill(0, 0.5);
    g.recordFailure(1);
    return g;
}

// --- A leg filled in part and still resting is cancelled and reverted.
{
    var g = brokenPair();
    var s = recorder();
    check(g.autoDispatch(s) === 2, 'resting part fill: two actions');
    check(s.sent.join(', ') === 'cancel 300, sell 1 0.5',
          'resting part fill: cancel, then revert');
    g.recordFill(0, 1.0);
    check(g.autoDispatch(s) === 1 && s.sent[s.sent.length - 1] === 'sell 1 0.5',
          'resting part fill: the rest is reverted once it fills');
    check(g.autoDispatch(s) === 0, 'resting part fill: nothing left');
    g.destroy();
}

// --- autoDispatch called from inside an emit leaves the work to the outer call.
{
    var g = brokenPair();
    var nested = [];
    var s = recorder(function () { nested.push(g.autoDispatch(s)); });
    var fired = -1;
    try { fired = g.autoDispatch(s); } catch (e) { console.log('  ' + e.message); }
    check(fired === 2, 'nested autoDispatch: the outer call sends two actions');
    check(s.sent.join(', ') === 'cancel 300, sell 1 0.5',
          'nested autoDispatch: each action is sent once');
    check(nested.join(', ') === '0, 0', 'nested autoDispatch: the inner calls return 0');
    g.destroy();
}

// --- A list read inside an emit does not count as sent.
{
    var g = brokenPair();
    g.recordCancel(0);
    var s = recorder(function () { g.recordFill(0, 0.75); g.recommendedActions(); });
    check(g.autoDispatch(s) === 2, 'list read inside an emit: two reverts');
    check(s.sent.join(', ') === 'sell 1 0.5, sell 1 0.25',
          'list read inside an emit: the later fill is reverted next');
    g.destroy();
}

// --- What the strategy sends and marks by hand inside a cancel is not sent again.
[['revert', 10.0, 'cancel 300, sell 1 0.5'],
 ['revert', 4.0, 'cancel 300, cancel 301, sell 1 0.5'],
 ['cancel', 4.0, 'cancel 300, sell 1 0.5, buy 2 4']].forEach(function (row) {
    var kind = row[0], filled = row[1];
    var label = kind + ' of ' + filled + ' marked inside a cancel';
    var g = pairWithoutIds();
    g.addMarketLeg(3, 0, 4.0);
    g.recordSubmit(0, 300);
    g.recordSubmit(1, 301);
    g.recordSubmit(2, 302);
    g.recordFill(0, 0.5);
    g.recordFill(1, filled);
    g.recordFailure(2);
    var position = { 1: 0.5, 2: -filled };
    var sent = [];
    var fired = g.autoDispatch({
        cancel: function (orderId) {
            sent.push('cancel ' + orderId);
            if (orderId !== 300) return;
            if (kind === 'revert') position[2] += filled;
            g.markActionDispatched(1, kind);
        },
        marketBuy: function (o) {
            sent.push('buy ' + o.symbol + ' ' + o.qty);
            position[o.symbol] += o.qty;
        },
        marketSell: function (o) {
            sent.push('sell ' + o.symbol + ' ' + o.qty);
            position[o.symbol] -= o.qty;
        },
    });
    check(sent.join(', ') === row[2] && fired === sent.length,
          label + ': goes out once');
    check(position[1] === 0 && position[2] === 0, label + ': no position left');
    check(g.recommendedActions().length === 0, label + ': nothing left');
    g.destroy();
});

// --- An order id is a Number up to 2^53 and a BigInt above, everywhere.
[[0, 0], [9007199254740992, 9007199254740992], [9007199254740992n, 9007199254740992],
 [9007199254740993n, 9007199254740993n], [9223372036854775808n, 9223372036854775808n],
 [18446744073709551615n, 18446744073709551615n]].forEach(function (row) {
    var given = row[0], expected = row[1];
    var g = pairWithoutIds();
    var label = 'order id ' + typeof given + ' ' + given;
    g.recordSubmit(0, given);
    check(g.legOrderId(0) === expected, label + ': legOrderId');
    g.recordSubmit(0, 300);
    g.recordReplaceAccepted(0, given);
    check(g.legOrderId(0) === expected, label + ': legOrderId after a replace');
    check(g.findLegByOrderId(given) === (expected === 0 ? null : 0),
          label + ': findLegByOrderId');
    g.recordFailure(1);
    check(g.recommendedActions()[0].orderId === expected, label + ': listed');
    var ids = [];
    check(g.autoDispatch({ cancel: function (id) { ids.push(id); } }) === 1,
          label + ': one cancel');
    check(ids.length === 1 && ids[0] === expected, label + ': sent');
    check(g.recommendedActions().length === 0, label + ': nothing left');
    g.destroy();
});

// --- Anything else is refused and changes nothing.
{
    var g = pairWithoutIds();
    g.recordSubmit(0, 300);
    [NaN, Infinity, 300.5, -1, 9007199254740994, '300', undefined, null, true, -1n,
     18446744073709551616n].forEach(function (bad) {
        [['recordSubmit', [0, bad]], ['recordReplaceAccepted', [0, bad]],
         ['findLegByOrderId', [bad]]].forEach(function (call) {
            var error = null;
            try { g[call[0]].apply(g, call[1]); } catch (e) { error = e; }
            check(error instanceof TypeError && /rderId must be/.test(error.message)
                      && g.legOrderId(0) === 300 && g.legState(0) === 'Submitted',
                  call[0] + ': ' + typeof bad + ' ' + bad + ' is refused');
        });
    });
    g.destroy();
}

// --- A replaced order keeps the leg; a rejected replace changes nothing.
{
    var g = brokenPair();
    check(g.findLegByOrderId(302) === null, 'findLegByOrderId: null for an unknown id');
    g.recordReplaceRejected(0);
    check(g.legOrderId(0) === 300 && g.legState(0) === 'PartiallyFilled',
          'recordReplaceRejected keeps the order');
    g.recordReplaceAccepted(0, 302);
    check(g.legOrderId(0) === 302 && g.legState(0) === 'PartiallyFilled',
          'recordReplaceAccepted: the new id, the same state');
    check(g.findLegByOrderId(302) === 0 && g.findLegByOrderId(300) === null,
          'findLegByOrderId follows the replace');
    var s = recorder();
    g.autoDispatch(s);
    check(s.sent.join(', ') === 'cancel 302, sell 1 0.5', 'the new order is cancelled');
    g.destroy();
}

// --- An id that follows a fill leaves the leg as filled as it is.
{
    var g = pairWithoutIds();
    g.recordFill(0, 0.5);
    g.recordFill(1, 10.0);
    [[300, 301], [302, 303]].forEach(function (ids) {
        g.recordSubmit(0, ids[0]);
        g.recordSubmit(1, ids[1]);
        check(g.legState(0) === 'PartiallyFilled' && g.legState(1) === 'Filled',
              'id ' + ids[0] + ' after a fill: the states stay');
        check(g.legOrderId(0) === ids[0] && g.legOrderId(1) === ids[1],
              'id ' + ids[0] + ' after a fill: the ids are recorded');
    });
    g.destroy();
}

// --- An action holds only the fields of its kind and can be logged as JSON.
{
    var g = brokenPair();
    var json = '';
    try { json = JSON.stringify(g.recommendedActions()); } catch (e) { json = e.message; }
    check(json === '[{"kind":"cancel","legIndex":0,"orderId":300},'
              + '{"kind":"revert","legIndex":0,"symbol":1,"side":1,"qty":0.5}]',
          'recommendedActions as JSON: ' + json);
    g.destroy();
}

// --- An emit that throws leaves its action for the next call.
{
    var g = brokenPair();
    var error = new Error('no connection');
    var caught = null;
    try { g.autoDispatch(recorder(function () { throw error; })); } catch (e) { caught = e; }
    check(caught === error, 'throwing emit: the error reaches the caller');
    var s = recorder();
    check(g.autoDispatch(s) === 2 && s.sent.join(', ') === 'cancel 300, sell 1 0.5',
          'throwing emit: the next call sends both actions');
    g.destroy();
}

// --- markActionDispatched marks the action of its kind; a wrong kind marks nothing.
{
    var list = function (g) {
        return g.recommendedActions().map(function (a) {
            return a.kind + ' ' + (a.kind === 'cancel' ? a.orderId : a.qty);
        }).join(', ');
    };
    var g = brokenPair();
    check(list(g) === 'cancel 300, revert 0.5', 'mark by hand: a cancel and a revert to send');
    [[0, 'Cancel'], [0, 'REVERT'], [0, ''], [0, undefined], [0]].forEach(function (args) {
        var error = null;
        try { g.markActionDispatched.apply(g, args); } catch (e) { error = e; }
        check(error instanceof TypeError && error.message.indexOf('kind must be') >= 0,
              'mark by hand: (' + args.map(String).join(', ') + ') is refused');
    });
    check(list(g) === 'cancel 300, revert 0.5', 'mark by hand: a refused kind marks nothing');
    g.markActionDispatched(0, 'cancel');
    check(list(g) === 'revert 0.5', 'mark by hand: "cancel" marks the cancel');
    g.recordFill(0, 0.75);
    g.markActionDispatched(0, 'revert');
    check(list(g) === 'revert 0.25', 'mark by hand: "revert" marks the quantity of the last list');
    g.destroy();

    var h = brokenPair();
    h.markActionDispatched(0, 'revert');
    check(list(h) === 'cancel 300', 'mark by hand: "revert" leaves the cancel');
    h.destroy();
}

// --- 40 legs, each filled in part: 39 cancels and 40 reverts.
{
    var g = new OrderGroup({ policy: OrderGroupPolicy.AllOrNothing });
    var expected = [];
    for (var i = 0; i < 40; i++) {
        g.addMarketLeg(1 + i, 0, 1.0);
        g.recordSubmit(i, 100 + i);
        g.recordFill(i, 0.5);
        if (i > 0) expected.push('cancel ' + (100 + i));
    }
    for (var i = 0; i < 40; i++) expected.push('sell ' + (1 + i) + ' 0.5');
    g.recordFailure(0);
    check(g.recommendedActions().length === 79, '40 legs: 79 recommended actions');
    var s = recorder();
    check(g.autoDispatch(s) === 79, '40 legs: 79 actions in one call');
    check(s.sent.join(', ') === expected.join(', '), '40 legs: every leg, cancels first');
    g.destroy();
}

if (failed > 0) {
    console.log('\n' + failed + ' check(s) failed');
    throw new Error('order_group smoke test failed');
}
console.log('\n' + passed + ' check(s) passed');
