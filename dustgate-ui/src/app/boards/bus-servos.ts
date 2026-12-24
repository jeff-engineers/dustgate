/**
 * A bus board's servos as the Boards page lists them (2026-11-01): by the GATE each one drives, never by number — the
 * number is the board's business, shown only in developer mode (jeff: "obscure the numbering, tie them to a valve").
 *
 * Built from two halves that can disagree, and the list says which: the layout (which gates are on this board, and which
 * servo number each holds) and the board's own BUS report (which numbers answer, and how hard each worked). A gate with no
 * number yet has no servo; a number that answers but no gate holds is a servo nobody has tied to a gate.
 *
 * Pure, so the spec drives it without Angular.
 */
import type { BusServoState } from '../services/bus-types';
import type { ConfigurableSelector } from '../gates/selector-types';

export interface BusServoLine {
  /** The gate it drives; absent for a servo no gate holds. */
  gateId?: string;
  name: string;
  /** 'valve' | 'manifold' | 'slider', in a woodworker's words. */
  kind: string;
  /** Its servo number; absent while the gate has none. */
  bus?: number;
  /** What the board last said about it; absent when it has not reported this number. */
  state?: BusServoState;
  /** The peak load of its last move, percent; null with no move reported. */
  last: number | null;
  /** What it usually needs, percent: the median of its earlier moves. null until there are enough to say. */
  usual: number | null;
}

/** Moves before a "usual" is worth showing: fewer, and one odd move is half the median. */
export const USUAL_AFTER_MOVES = 3;

/** The median of every move but the last — so the last is compared against what came before it, not against itself. */
export function usualLoad(history: number[]): number | null {
  const before = history.slice(0, -1);
  if (before.length < USUAL_AFTER_MOVES) return null;
  const s = [...before].sort((a, b) => a - b);
  const m = Math.floor(s.length / 2);
  return s.length % 2 ? s[m] : Math.round((s[m - 1] + s[m]) / 2);
}

export function busNumberOf(sel: ConfigurableSelector): number | undefined {
  return sel.kind === 'linear' ? sel.linear?.bus : sel.servo?.bus;
}

/** Which of the servos answering on a board are free to tie: every one whose number no gate in the SHOP holds, whatever
 *  that number is (Jeff, 2026-12-23: in use is what matters, not new). A servo that took its number while the reply went
 *  missing, or that served another gate once, is as free as one out of the box. `used` is the rest, each with the gate that
 *  has it: a person may still take one. `forGate`'s own servo is neither. */
export function looseServos(ids: number[], shopGates: ConfigurableSelector[], forGate: string): { loose: number[]; used: UsedServo[] } {
  const holder = new Map<number, ConfigurableSelector>();
  for (const g of shopGates) { const n = busNumberOf(g); if (n !== undefined) holder.set(n, g); }
  const used: UsedServo[] = [];
  for (const n of ids) { const g = holder.get(n); if (g && g.id !== forGate) used.push({ bus: n, gate: g }); }
  return { loose: ids.filter((n) => !holder.has(n)), used };
}
export interface UsedServo { bus: number; gate: ConfigurableSelector }

const kindWord = (sel: ConfigurableSelector) =>
  sel.kind === 'linear' ? 'slider' : sel.kind === 'servoManifold' ? 'manifold' : 'ball valve';

/** The gates on this board, each with its servo's report, then any reported servo no gate holds. Chain order first when
 *  the board has chains (as wired), then the rest in layout order. */
export function busServoLines(gates: ConfigurableSelector[], reported: BusServoState[] = [], chains: string[][] = []): BusServoLine[] {
  const order = new Map<string, number>();
  chains.flat().forEach((id, i) => order.set(id, i));
  const sorted = [...gates].sort((a, b) => (order.get(a.id) ?? 1e6) - (order.get(b.id) ?? 1e6));
  const byNumber = new Map(reported.map((r) => [r.id, r]));
  const held = new Set<number>();
  const out: BusServoLine[] = sorted.map((g) => {
    const bus = busNumberOf(g);
    if (bus !== undefined) held.add(bus);
    const state = bus !== undefined ? byNumber.get(bus) : undefined;
    return {
      gateId: g.id, name: g.name || g.id, kind: kindWord(g), bus, state,
      last: state && state.moves > 0 ? state.peak : null,
      usual: state ? usualLoad(state.history) : null,
    };
  });
  for (const r of reported) {
    if (held.has(r.id)) continue;
    out.push({ name: 'A servo not tied to a gate', kind: 'servo', bus: r.id, state: r,
               last: r.moves > 0 ? r.peak : null, usual: usualLoad(r.history) });
  }
  return out;
}

/** The bus gates a machine's ports hang from — each port's IMMEDIATE parent, when that is a selector with a servo number
 *  (the plug-owner rule in shop.js). The Live page shows their load in developer mode. Pure: takes the shop document. */
export function busGatesOfMachine(
  shop: { systems?: { elements?: Record<string, unknown>[]; ducts?: { child: string; parent: string }[] }[] },
  machineId: string,
): { controllerId: string; bus: number; name: string }[] {
  const out: { controllerId: string; bus: number; name: string }[] = [];
  for (const sys of shop.systems ?? []) {
    const els = new Map((sys.elements ?? []).map((e) => [e['id'] as string, e]));
    for (const e of sys.elements ?? []) {
      if (e['type'] !== 'tool' || e['machineId'] !== machineId) continue;
      const parent = els.get((sys.ducts ?? []).find((d) => d.child === e['id'])?.parent ?? '');
      if (!parent || parent['type'] !== 'selector') continue;
      const block = (parent['kind'] === 'linear' ? parent['linear'] : parent['servo']) as { bus?: number } | undefined;
      if (block?.bus !== undefined)
        out.push({ controllerId: parent['controllerId'] as string, bus: block.bus, name: (parent['name'] as string) || (parent['id'] as string) });
    }
  }
  return out;
}
