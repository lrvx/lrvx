// Equity after each fill: cash plus every position at its mark. The mark
// of a symbol is the price of its own last fill.

import type { Fill } from './parsers/lrvxrun.ts';

export interface EquityPoint {
  ts: bigint;
  equity: number;
}

export function equityCurve(fills: Fill[]): EquityPoint[] {
  type SymState = { pos: number; cash: number; mark: number };
  const states = new Map<number, SymState>();
  const points: EquityPoint[] = [];
  for (const f of fills) {
    let st = states.get(f.symbol_id);
    if (!st) { st = { pos: 0, cash: 0, mark: 0 }; states.set(f.symbol_id, st); }
    const signedQty = f.side === 0 ? f.qty : -f.qty;
    st.pos += signedQty;
    st.cash -= signedQty * f.price + f.fee;
    st.mark = f.price;
    let total = 0;
    for (const s of states.values()) total += s.cash + s.pos * s.mark;
    points.push({ ts: f.run_ts_ns, equity: total });
  }
  return points;
}
