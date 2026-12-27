// Multi-leg order group state machine for QuickJS strategies.
// Thin wrapper over the C ABI lrvx_order_group_* exports — same as
// the pybind11 / NAPI / Codon bindings. The state machine lives in
// the C++ engine; this class is a shim, not a reimplementation.
//
// Policy + state are exposed as string-named constants (BestEffort /
// AllOrNothing / OneSided; Pending / Submitted / Filled / ...).
// Numeric values are an implementation detail — never hand-write them.

var OrderGroupPolicy = Object.freeze({
    BestEffort: 'BestEffort',
    AllOrNothing: 'AllOrNothing',
    OneSided: 'OneSided',
});

var OrderGroupState = Object.freeze({
    Pending: 'Pending',
    Submitted: 'Submitted',
    PartiallyFilled: 'PartiallyFilled',
    Filled: 'Filled',
    Cancelled: 'Cancelled',
    Reverting: 'Reverting',
    Failed: 'Failed',
});

var LegState = Object.freeze({
    Pending: 'Pending',
    Submitted: 'Submitted',
    PartiallyFilled: 'PartiallyFilled',
    Filled: 'Filled',
    Cancelled: 'Cancelled',
    Failed: 'Failed',
});

var _POLICY_TO_INT = { 'BestEffort': 0, 'AllOrNothing': 1, 'OneSided': 2 };
var _GROUP_STATE_NAMES = [
    'Pending', 'Submitted', 'PartiallyFilled', 'Filled',
    'Cancelled', 'Reverting', 'Failed',
];
var _LEG_STATE_NAMES = [
    'Pending', 'Submitted', 'PartiallyFilled', 'Filled', 'Cancelled', 'Failed',
];

function _resolvePolicy(p) {
    if (typeof p === 'string') {
        var v = _POLICY_TO_INT[p];
        if (v === undefined) throw new Error("Unknown OrderGroup policy: '" + p + "'. Use 'BestEffort' / 'AllOrNothing' / 'OneSided'.");
        return v;
    }
    if (typeof p === 'number') return p;
    return 0;
}

class OrderGroup {
    constructor(opts) {
        opts = opts || {};
        this._parent = opts.parentSignalId || 0;
        this._policy = _resolvePolicy(opts.policy);
        this._h = __lrvx_order_group_create(this._parent, this._policy);
        this._dispatching = false;
    }

    destroy() {
        if (this._h) { __lrvx_order_group_destroy(this._h); this._h = null; }
    }

    parentSignalId() { return this._parent; }
    policy() {
        var keys = Object.keys(_POLICY_TO_INT);
        for (var i = 0; i < keys.length; i++) {
            if (_POLICY_TO_INT[keys[i]] === this._policy) return keys[i];
        }
        return 'BestEffort';
    }

    addMarketLeg(symbol, side, qty) {
        return __lrvx_order_group_add_market_leg(this._h, symbol, side, qty);
    }

    addLimitLeg(symbol, side, price, qty) {
        return __lrvx_order_group_add_limit_leg(this._h, symbol, side, price, qty);
    }

    legCount() { return __lrvx_order_group_leg_count(this._h); }
    legState(i) { return _LEG_STATE_NAMES[__lrvx_order_group_leg_state(this._h, i)]; }
    legFilled(i) { return __lrvx_order_group_leg_filled(this._h, i); }

    // Order ids, here and in a cancel action, are Numbers up to 2^53 and
    // BigInts above.
    legOrderId(i) { return __lrvx_order_group_leg_order_id(this._h, i); }

    recordSubmit(i, orderId) {
        __lrvx_order_group_record_submit(this._h, i, orderId);
    }

    recordFill(i, cumulativeQty) {
        __lrvx_order_group_record_fill(this._h, i, cumulativeQty);
    }

    recordCancel(i) { __lrvx_order_group_record_cancel(this._h, i); }
    recordFailure(i) { __lrvx_order_group_record_failure(this._h, i); }

    recordReplaceAccepted(i, newOrderId) {
        __lrvx_order_group_record_replace_accepted(this._h, i, newOrderId);
    }

    recordReplaceRejected(i) {
        __lrvx_order_group_record_replace_rejected(this._h, i);
    }

    // Leg index, or null if no leg has this order id.
    findLegByOrderId(orderId) {
        return __lrvx_order_group_find_leg_by_order_id(this._h, orderId);
    }

    markActionDispatched(legIndex, kind) {
        if (kind !== 'cancel' && kind !== 'revert') {
            throw new TypeError("markActionDispatched: kind must be 'cancel' or 'revert', got '" + kind + "'");
        }
        var k = (kind === 'cancel') ? 0 : 1;
        __lrvx_order_group_mark_action_dispatched(this._h, legIndex, k);
    }

    setPairLatencyBudgetNs(budgetNs) {
        __lrvx_order_group_set_pair_latency_budget_ns(this._h, budgetNs);
    }

    pairLatencyDecision(opts) {
        opts = opts || {};
        return __lrvx_order_group_pair_latency_decision(
            this._h,
            opts.leaderSubmitTsNs || 0,
            opts.leaderAckTsNs || 0,
            opts.ackReceived === true ? 1 : 0);
    }

    setRiskLimits(opts) {
        opts = opts || {};
        __lrvx_order_group_set_risk_limits(
            this._h,
            opts.maxGrossNotional || 0,
            opts.maxConcentrationPct || 0,
            opts.maxLegQty || 0);
    }

    precheckSubmission(opts) {
        opts = opts || {};
        return __lrvx_order_group_precheck_submission(
            this._h,
            opts.equity || 0,
            opts.marketRefPrices || []);
    }

    // Sends every recommended action through strategy.cancel / marketBuy /
    // marketSell, each exactly once, until nothing is recommended; returns
    // the number sent. A call from inside an emit returns 0 and leaves the
    // work to the outer call. If an emit throws, its action stays
    // recommended.
    autoDispatch(strategy) {
        if (this._dispatching) return 0;
        this._dispatching = true;
        var fired = 0;
        try {
            // An emit can record events, so the list is read again after
            // each. It is read whole: what an emit marks by leg and kind has
            // to be on it.
            var a;
            while ((a = __lrvx_order_group_recommended_actions(this._h)[0])) {
                if (a.kind === 'cancel') {
                    strategy.cancel(a.orderId);
                } else if (a.side === 0) {
                    strategy.marketBuy({ symbol: a.symbol, qty: a.qty });
                } else {
                    strategy.marketSell({ symbol: a.symbol, qty: a.qty });
                }
                __lrvx_order_group_mark_dispatched(this._h, a);
                fired++;
            }
        } finally {
            this._dispatching = false;
        }
        return fired;
    }

    state() { return _GROUP_STATE_NAMES[__lrvx_order_group_state(this._h)]; }

    recommendedActions() {
        return __lrvx_order_group_recommended_actions(this._h);
    }
}
