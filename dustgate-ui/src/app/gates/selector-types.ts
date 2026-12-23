// selector-types.ts — a typed slice of the topology, for the gate configurator.
//
// shared/device-model/topology.d.ts declares a Topology as Record<string, unknown>,
// so every consumer hand-rolls string-keyed casts. Rather than type the whole graph
// speculatively, this narrows just the part the configurator actually edits: a servo
// selector and its states. topology.js remains the authority on what's VALID; these
// are only shapes.
//
// The angle math (absolute ⇄ referenceAngle+offsetDeg) lives in topology.js beside
// servoCommandAngle, so it is unit-tested by topology.test.js and stays in step with
// the firmware's copy. This file re-exports it typed.

import type { Topology } from '@topology';
import { absoluteAngles as absAngles, applyAbsoluteAngles as applyAngles, servoCommandAngle } from '@topology';

export type BranchRole = 'tool' | 'unassigned' | 'blocked' | 'feed';
export type ServoKind = 'servoGate' | 'servoManifold';

export interface ServoBlock {
  /** A PWM gate's channel. Absent on a bus gate, which names its servo by `bus` instead. */
  channel?: number;
  /** A bus gate's servo number (2-253, shop-wide; topology.js MIN_BUS_ID). Absent until a servo is added for it. */
  bus?: number;
  /** Absolute servo angle at which the reference state is exact. Absent = uncalibrated. */
  referenceAngle?: number;
  /** The middle a serial servo was given when its pointer was lined up, as the servo keeps it. The board checks it on every
   *  move, so a servo swapped or lined up again since is not driven on old numbers. Absent = never lined up. */
  centre?: number;
  /** UI hint: the servo sits behind this gate, so a "right" nudge turns the handle left.
   *  Captured by the direction check; firmware never reads it. */
  reversed?: boolean;
  moveMs?: number;
  holdAtRest?: boolean;
  detented?: boolean;
  minAngle?: number;
  maxAngle?: number;
}

export interface ServoState {
  id: string;
  isClosed: boolean;
  offsetDeg: number;
}

export interface Branch {
  id: string;
  opensState: string;
  role: BranchRole;
}

export interface ServoSelector {
  id: string;
  type: 'selector';
  name?: string;
  controllerId: string;
  kind: ServoKind;
  states: ServoState[];
  branches: Branch[];
  servo: ServoBlock;
}

/** What the reference sweep measured, plus which manifold it was measured against. */
export interface LinearCalibration {
  stepsPerMm: number;
  measuredSpanSteps: number;
  homeIsMaxEndstop: boolean;
  manifoldModel: string;
  /** 'node': set up on a slider that lives on a NODE (2026-10-07). The node homes itself and measures nothing the brain
   *  can read, so stepsPerMm/measuredSpanSteps are 0 ("not measured") and the outlets' captured positions ARE the setup. */
  setUpOn?: 'node';
}

export interface LinearState {
  id: string;
  isClosed: boolean;
  /** Millimetres from home. Absent on the closed (home) state. */
  positionMm?: number;
}

export interface LinearSelector {
  id: string;
  type: 'selector';
  name?: string;
  controllerId: string;
  kind: 'linear';
  states: LinearState[];
  branches: Branch[];
  linear?: { channel?: number; bus?: number; calibration?: LinearCalibration };
}

/** Either kind of selector the configurator can set up. */
export type ConfigurableSelector = ServoSelector | LinearSelector;

/** How the primary reaches a controller board. Absent on the primary — it IS
 *  the local board. Required (with a host) on every secondary; validateTopology
 *  rejects one without, since the primary would have no address to dial. */
export interface ControllerLink {
  transport: 'wifi-ws' | 'esp-now';
  /** mDNS hostname — the STABLE key. Survives DHCP; `ip` is only a cache. */
  host?: string;
  ip?: string;
  name?: string;
}

export interface Controller {
  id: string;
  role: 'primary' | 'secondary';
  name?: string;
  /** Build target, e.g. "devkitc" | "qtpy_s3". */
  board?: string;
  /** What this board is FLASHED to drive. Mirrors Controller.drives in
   *  shared/device-model/topology.js.
   *
   *  'servo'  the four-channel PWM bank
   *  'bus'    a chain of serial-bus servos: valves, manifolds and at most one slider
   *
   *  Never both, and not a runtime setting: the two builds use the same pads and
   *  firmware/config.h #errors on a pin map claiming both. Absent means 'servo',
   *  because every board that existed before this field was one. */
  drives?: 'servo' | 'bus';
  link?: ControllerLink;
  /** A bus board's chains: its gates in the order the wire reaches them (topology.js Controller.chains). */
  chains?: string[][];
}

/** Servo channels one board can drive — SERVO_COUNT in config.h,
 *  MAX_SERVOS_PER_HOST in topology.js. THREE since 2026-09-16. */
export const SERVO_CHANNELS_PER_BOARD = 2;

/** Outlets ONE sliding gate may serve — MAX_SLIDE_BRANCHES in topology.js.
 *
 *  The ceiling is DUCTING. A slide manifold is a star, so every outlet is its
 *  own flexible run radiating from one point, and past about eight the flex cost
 *  and the clutter dominate; the right answer then becomes ball valves along a
 *  trunk, not a longer rack. It is a length too — 8 gates at the 4" pitch is a
 *  rack over 890mm long.
 *
 *  It is the FIRMWARE limit as well since 2026-09-05: NUM_STOPS was 16 (an array
 *  bound, not a target) and is now 8, so all three numbers agree.
 *
 *  Eight is already pushing it. Six is comfortable. */
export const SLIDE_MAX_OUTLETS = 8;

/** Selectors driven by a given board. */
export function selectorsOnController(t: Topology, controllerId: string): ConfigurableSelector[] {
  return configurableSelectorsOf(t).filter((s) => s.controllerId === controllerId);
}

/**
 * The first free servo channel on a board, or null if all four are taken.
 *
 * Channels are per-BOARD, not global: two gates on different boards can both sit
 * on channel 0. Counting servo gates across the whole shop (as the canvas used
 * to) hands out channel 4+ as soon as a second board exists, which the schema
 * rejects.
 */
export function firstFreeChannel(t: Topology, controllerId: string, ignoreId?: string): number | null {
  const taken = new Set(
    servoSelectorsOf(t)
      .filter((s) => s.controllerId === controllerId && s.id !== ignoreId)
      .map((s) => s.servo?.channel)
      .filter((c): c is number => typeof c === 'number'),
  );
  for (let ch = 0; ch < SERVO_CHANNELS_PER_BOARD; ch++) if (!taken.has(ch)) return ch;
  return null;
}

export interface Duct {
  child: string;
  parent: string;
  parentBranch?: string;
}

/** Loose view of any element, for the walks that don't care what kind it is. */
export interface AnyElement {
  id: string;
  type: string;
  name?: string;
  [k: string]: unknown;
}

// ── Reading a topology without asserting the whole graph ─────────────────────

// A shop keeps elements and ducts inside `systems[]`. These readers FLATTEN across systems, because
// every one of their callers is asking a shop-wide question — "every gate that
// needs calibrating", "every tool to list", "is this id taken". Element ids are
// unique shop-wide (validateShop enforces it) precisely so that flattening is
// unambiguous.
//
// Code that needs to know WHICH system something is in — the canvas, which can
// only draw one duct tree at a time — goes through the shop helpers instead.
// Nothing here should grow a systemId parameter; that is the signal to use the
// other seam.
function systemsOfDoc(t: Topology): { elements?: unknown; ducts?: unknown }[] {
  const systems = (t as { systems?: unknown }).systems;
  return Array.isArray(systems) ? systems as { elements?: unknown; ducts?: unknown }[] : [];
}

export function elementsOf(t: Topology): AnyElement[] {
  if (!t) return [];
  return systemsOfDoc(t).flatMap(s => (s.elements as AnyElement[]) ?? []);
}

/** Controllers are shop-level — a board isn't owned by a system. */
export function controllersOf(t: Topology): Controller[] {
  return ((t as { controllers?: unknown }).controllers as Controller[]) ?? [];
}

export function ductsOf(t: Topology): Duct[] {
  if (!t) return [];
  return systemsOfDoc(t).flatMap(s => (s.ducts as Duct[]) ?? []);
}

export function isServoSelector(e: AnyElement | null | undefined): e is AnyElement & ServoSelector {
  const el = e as Partial<ServoSelector> | null | undefined;
  return !!el && el.type === 'selector'
    && (el.kind === 'servoGate' || el.kind === 'servoManifold')
    && Array.isArray(el.states);
}

export function servoSelectorsOf(t: Topology): ServoSelector[] {
  return elementsOf(t).filter(isServoSelector);
}

export function isLinearSelector(e: AnyElement | null | undefined): e is AnyElement & LinearSelector {
  const el = e as Partial<LinearSelector> | null | undefined;
  return !!el && el.type === 'selector' && el.kind === 'linear' && Array.isArray(el.states);
}

/** Every selector that has something to set up — both kinds. */
export function configurableSelectorsOf(t: Topology): ConfigurableSelector[] {
  return elementsOf(t).filter(isConfigurableSelector);
}

export function isConfigurableSelector(
  e: AnyElement | null | undefined,
): e is AnyElement & ConfigurableSelector {
  return isServoSelector(e) || isLinearSelector(e);
}

/**
 * Has anyone actually measured this gate on the real hardware?
 *
 * Both kinds hinge on one field that only a calibration run can produce — a servo's
 * `referenceAngle`, a slider's swept `measuredSpanSteps`. Absent means nobody has
 * taught it where its positions are, and the Live view won't drive it.
 */
export function isCalibrated(sel: ConfigurableSelector): boolean {
  if (isServoKind(sel)) return typeof sel.servo?.referenceAngle === 'number';
  const lin = sel as LinearSelector;
  const span = lin.linear?.calibration?.measuredSpanSteps;
  if (typeof span === 'number' && span > 0) return true;
  // A slider on a node: every outlet placed by hand, which is all a SET to a node carries.
  return lin.linear?.calibration?.setUpOn === 'node'
    && lin.states.filter((s) => !s.isClosed).every((s) => typeof s.positionMm === 'number');
}

/**
 * The closed → open → closed swing the gates screen's Test runs, as state ids.
 *
 * Returns null when there is nothing safe to drive: an UNCALIBRATED gate has no
 * known-reachable positions, and a gate without both an open and a closed state
 * has no pair to swing between. Refusing is the point — a clutchless servo driven
 * past its hard stop stalls and cooks, so the only values this feature may ever
 * send are ones the gate was taught, never an interpolated or assumed one.
 *
 * Ends CLOSED, and that is deliberate: a test that left a gate open would change
 * where the shop rests, and idle is supposed to leave gates where routing put
 * them, not where a diagnostic did.
 */
export function swingSequence(sel: ConfigurableSelector): string[] | null {
  if (!isCalibrated(sel)) return null;
  const closed = sel.states.find((s) => s.isClosed);
  const open   = sel.states.find((s) => !s.isClosed);
  if (!closed || !open) return null;
  return [closed.id, open.id, closed.id];
}

export function isServoKind(sel: ConfigurableSelector): sel is ServoSelector {
  return sel.kind === 'servoGate' || sel.kind === 'servoManifold';
}

/** Woodworker-facing name for a selector kind. */
export function kindLabel(sel: ConfigurableSelector): string {
  return sel.kind === 'servoGate' ? 'Ball valve'
    : sel.kind === 'servoManifold' ? 'Manifold'
    : 'Sliding gate';
}

/** The state every other angle is measured from: a gate's OPEN, a manifold's LEFT. */
export function referenceState(sel: ServoSelector): ServoState | null {
  return sel.states.find((s) => !s.isClosed) ?? null;
}

// ── Absolute ⇄ reference+offset (thin typed wrappers over topology.js) ───────

/** Commanded angle for one state, clamped to the servo's travel. */
export function commandAngle(sel: ServoSelector, stateId: string): number | null {
  return servoCommandAngle(sel, stateId);
}

/** stateId → absolute angle, for seeding the calibration widget. */
export function absoluteAngles(sel: ServoSelector): Map<string, number> {
  return new Map(Object.entries(absAngles(sel) ?? {}));
}

export interface ApplyResult {
  ok: boolean;
  /** Present when ok — a copy of the selector with referenceAngle + offsets rewritten. */
  selector?: ServoSelector;
  error?: string;
}

/** Fold captured absolute angles back into referenceAngle + per-state offsetDeg. */
export function applyAbsoluteAngles(sel: ServoSelector, captured: Map<string, number>): ApplyResult {
  return applyAngles<ServoSelector>(sel, Object.fromEntries(captured));
}

// ── Naming positions from the graph, so nothing needs a label field ──────────

/**
 * What each state actually selects, in the user's words: "Left → Drum sander",
 * "Right → capped", "Closed". Walks branch → duct → downstream element, so renaming
 * a tool renames the position for free.
 */
export function positionLabels(t: Topology, sel: ConfigurableSelector): Map<string, string> {
  const byId = new Map(elementsOf(t).map((e) => [e.id, e]));
  const childOfBranch = new Map<string, string>();
  for (const d of ductsOf(t)) if (d.parent === sel.id && d.parentBranch) childOfBranch.set(d.parentBranch, d.child);

  const labels = new Map<string, string>();
  for (const s of sel.states) {
    if (s.isClosed) {
      labels.set(s.id, sel.kind === 'servoGate' ? 'sealed'
        : sel.kind === 'servoManifold' ? 'both sealed'
        : 'parked at home');            // a slider's closed state is the home datum
      continue;
    }
    const branch = sel.branches.find((b) => b.opensState === s.id);
    const child = branch ? byId.get(childOfBranch.get(branch.id) ?? '') : undefined;
    // A junction downstream is bare pipe with an open end — naming it ("Open end")
    // would read like a destination when there's nothing there yet.
    if (child && child.type !== 'junction') labels.set(s.id, child.name || child.id);
    else if (branch?.role === 'blocked') labels.set(s.id, 'capped');
    else labels.set(s.id, '');
  }
  return labels;
}

/** Title case for a state id — "left" → "Left". State ids are the position names. */
export function positionName(stateId: string): string {
  return stateId.charAt(0).toUpperCase() + stateId.slice(1);
}
