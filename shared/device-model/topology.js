// topology.js — DustGate topology contract: types, helpers, and validation.
//
// This is the single source of truth for the SHAPE of an install (the schema
// in docs/archive/topology-schema.md, as code). Firmware, mock, demo, and the
// configurator all consume it. PURE — no HTTP/timers/state; just data + checks.
//
// Vocabulary (resolve the "node" overload):
//   controller — an ESP32 board (primary owns GUI + routing; secondaries are
//                dumb actuator banks).
//   element    — a vertex in the airflow graph: collector | selector | tool | junction.
//   branch     — one selectable outlet of a selector, opened by exactly one state,
//                carrying a role (tool | unassigned | blocked | feed).
//   duct       — a directed edge child → parent, pointing toward the collector.
//
// See routing.js for the engine that turns "these tools are on" into
// "each selector should be in this state," and topology.test.js for fixtures.

'use strict';

const { MAX_BUS_ANGLE } = require('./nodelink.js');

/** A servo's top angle when the layout names none: a serial (bus) servo turns a whole circle, a PWM servo 180°. One rule,
 *  read by both resolvers below, the C++ servoCommandAngle (TopologyRouter.h) and the Set positions screen. A bus valve
 *  tied without its range opened was clamped to 180 and could not reach open (2026-11-25). */
function defaultMaxAngle(sv) { return sv && sv.bus !== undefined ? MAX_BUS_ANGLE : 180; }

// ── Enums (mirror the schema doc) ───────────────────────────────────────────
const CONTROLLER_ROLES = ['primary', 'secondary'];
const ELEMENT_TYPES    = ['collector', 'selector', 'tool', 'junction'];
const SELECTOR_KINDS   = ['linear', 'servoGate', 'servoManifold'];
const BRANCH_ROLES     = ['tool', 'unassigned', 'blocked', 'feed'];
// What a board is flashed to drive. Absent = 'servo', because every board that
// existed before this field was a PWM board. 'bus' is the serial-bus board: a chain
// of ST3215-style servos driving valves, manifolds and at most one slider (it was
// 'linear' while the only thing on the bus was a slider).
const CONTROLLER_DRIVES = ['servo', 'bus'];

const LINK_TRANSPORTS  = ['wifi-ws', 'esp-now'];

// Per-host (per-controller) actuator budget, and these are ALTERNATIVES rather
// than a sum. One ESP32 drives EITHER the four-channel PWM servo bank OR a single
// serial-bus slider — never both, because the two personalities contend for the
// same pads and firmware/config.h #errors on a pin map that claims both. A board
// is flashed as one or the other (xiao_c5 vs xiao_c5_bus).
//
// Reading these as 4+1 is what put a fifth port on every board in the
// configurator (corrected 2026-08-28). More than the budget on one host is a
// hardware impossibility; spread selectors across secondary controllers.
// TWO since 2026-09-17, matching SERVO_COUNT in firmware/config.h — see the pair
// table in CLAUDE.md, where this is a FIVE-sided constant. It was three for a
// day: the unified pin map put the transmitter on D10, leaving D7/D8/D9, and
// channels 1 and 2 were an arm per fob button. The OFF arm was never built, so
// D9 was given up for a second BUTTON — manual control at the machine, which had
// no gesture left on the wake button. A board drives one selector (channel 0) and
// may also press a fob (channel 1).
const MAX_SERVOS_PER_HOST = 2;
const MAX_LINEAR_PER_HOST = 1;
// A bus board: how many servos its chains carry, and how many chains leave it. Six
// is jeff's ceiling (2026-11-01), not the bus's (it addresses 253); it keeps one
// board's 12 V brick and its one-move-at-a-time queue in reason. Two chains, one each
// side of the board: the bus is parallel, so a second chain shortens the farthest run.
const MAX_BUS_SERVOS_PER_HOST = 6;
const MAX_BUS_CHAINS = 2;
// Bus servo numbers. Shop-wide, so a servo moved to another board is still known
// (jeff, 2026-11-01). 1 is every servo's factory number and so means "not yet
// assigned"; 254 is the bus's broadcast address, and 0 is left alone.
const BUS_ID_UNASSIGNED = 1;
const MIN_BUS_ID = 2;
const MAX_BUS_ID = 253;

// How many outlets ONE sliding gate may serve.
//
// The ceiling is DUCTING: a slide manifold is a STAR, so every outlet is its own
// flexible run radiating from one point, and past about eight the flex cost and
// the clutter dominate. The right answer then stops being a longer rack and
// becomes ball valves distributed along a trunk.
//
// It is also a length: 8 gates at the 4" pitch is a rack over 890mm long.
//
// AND IT IS NOW THE FIRMWARE LIMIT TOO (2026-09-05). This note used to open
// "not a firmware limit — NUM_STOPS is 16", which was true and was the problem:
// the array bound was double the real ceiling, so a document could be accepted
// by one layer and impossible for the other. NUM_STOPS is 8 on both sides now,
// and this is the number it agrees with.
//
// EIGHT IS ALREADY PUSHING IT. Six is the comfortable number.
const MAX_SLIDE_BRANCHES = 8;

// ── Typedefs (JSDoc — gives TS consumers types without a build step) ─────────
/**
 * @typedef {Object} Outlet
 * @property {'shelly'|'tasmota'} [kind]  Which protocol the plug speaks.
 *                                  ABSENT MEANS 'shelly' — every layout written
 *                                  before 2026-09-09 has one and no field to say
 *                                  so. A 'tasmota' plug is SENSE-ONLY: it has no
 *                                  relay, which is the whole reason it exists
 *                                  (docs/archive/tool-sensing-rfc.md §2), so it may only
 *                                  ever appear under a tool's `sensor`, never a
 *                                  collector's `control`.
 * @property {2} [gen]               Shelly generation (always 2; Gen1 dropped).
 *                                  Meaningless on a Tasmota, which has none.
 * @property {string} ip
 * @property {string} [host]         mDNS hostname (device id), for DHCP re-resolve
 * @property {string} [name]         Shelly-app name, CACHED. The plug itself holds
 *                                  the real one and a live scan overrides this —
 *                                  it exists so a plug that is switched off, or
 *                                  paired before the last sweep, still shows a
 *                                  human name instead of an IP.
 * @property {number} [thresholdW]   tool sensor: watts above which the tool is "on"
 *
 * @typedef {Object} SelectorState
 * @property {string} id
 * @property {boolean} isClosed      exactly one state per selector is the all-closed rest
 * @property {number} [positionMm]   realization for kind:"linear"
 * @property {number} [offsetDeg]    realization for servo kinds — degrees from the
 *                                   calibrated servo.referenceAngle (see servoCommandAngle)
 *
 * @typedef {Object} Branch
 * @property {string} id
 * @property {string} opensState     id of the (non-closed) state that opens this branch
 * @property {'tool'|'unassigned'|'blocked'|'feed'} role
 *
 * @typedef {Object} Link            optional — how the primary reaches a controller
 *                                   board over the network. Absent for a purely
 *                                   local board; present for a secondary "dumb"
 *                                   ESP32 that hosts remote gates.
 * @property {'wifi-ws'|'esp-now'} transport
 * @property {string} [host]         mDNS hostname (device id) — the STABLE key
 * @property {string} [ip]           last-known IP cache (re-resolved via host)
 * @property {string} [name]
 *
 * @typedef {Object} Controller
 * @property {string} id
 * @property {'primary'|'secondary'} role
 * @property {string} [name]
 * @property {string} [board]
 * @property {'servo'|'bus'} [drives]  what this board is FLASHED to drive:
 *                                   'servo' = the PWM bank,
 *                                   'bus' = a chain of serial-bus servos.
 *                                   Absent means 'servo' — every board that
 *                                   existed before this field was one.
 *
 *                                   REPORTED BY THE BOARD, NOT CHOSEN. It is
 *                                   HAS_LINEAR in the firmware, derived from the
 *                                   pin map, so it cannot disagree with the
 *                                   hardware: a node sends it as caps.linear in
 *                                   its WELCOME and the primary sends it as
 *                                   hasLinear in its status. This field is a
 *                                   CACHE of that, so a layout can be drawn with
 *                                   a board asleep; the live report always wins.
 *                                   The two builds use the same pads and
 *                                   config.h #errors on a pin map claiming both.
 * @property {Link} [link]
 * @property {string[][]} [chains]   (bus board) the selectors on each chain, in the
 *                                   order the wire reaches them: up to MAX_BUS_CHAINS
 *                                   lists. Drawn as wired on the shop layout. A gate
 *                                   is on at most one; on none = its cable isn't drawn.
 *
 * @typedef {Object} Duct
 * @property {string} child
 * @property {string} parent
 * @property {string} [parentBranch] required iff parent is a selector
 *
 * @typedef {Object} Element        (discriminated by .type — see the schema doc)
 * @property {string} id
 * @property {'collector'|'selector'|'tool'|'junction'} type
 * @property {string} [name]
 * @property {string} [controllerId]      (selector)
 * @property {'linear'|'servoGate'|'servoManifold'} [kind]  (selector)
 * @property {SelectorState[]} [states]   (selector)
 * @property {Branch[]} [branches]        (selector)
 * @property {Object} [linear]            (selector kind:linear) { channel?, bus?, calibration }
 *                                        channel = which stepper driver (default 0);
 *                                        parallels servo.channel so >1 linear selector
 *                                        is a wiring question, not a model limit
 * @property {Object} [servo]             (selector servo kinds) { channel, moveMs, holdAtRest, ... }
 *                                        On a bus board, `bus` (MIN_BUS_ID..MAX_BUS_ID) names
 *                                        the servo in place of `channel`; absent until a servo
 *                                        has been added for this gate.
 * @property {Object} [sensor]            (tool) { outlet } | { ct }
 * @property {Object} [control]           (collector) { outlet | rf, offDelayMs } — how we
 *                                   SWITCH it. `rf` transmits the remote's own
 *                                   frame; `outlet` commands a plug. Never both. Absent when the collector is
 *                                   commanded some other way: a servo pressing
 *                                   its remote, or RF. See tool-sensing-rfc §4.2.
 * @property {Object} [sensor]            (collector) { outlet } | { ct } — how we SENSE it.
 *                                   Independent of `control`, because a collector
 *                                   switched by a stateless press still has to be
 *                                   watched to know whether the press landed.
 * @property {Object} [bin]               (collector) { sensor: { kind, invert } }
 * @property {string} [controllerId]      (collector) THE board at the collector (2026-10-10): its clamp, bin beam and
 *                                   transmitter are all on it. Absent = this board. See collectorBoard().
 *
 * @typedef {Object} Topology
 * @property {string} [name]
 * @property {Controller[]} controllers
 * @property {Element[]} elements
 * @property {Duct[]} ducts
 */

// ── Helpers (shared by routing + consumers) ─────────────────────────────────

/** id → element */
function elementIndex(t) {
  const m = new Map();
  for (const e of t.elements || []) m.set(e.id, e);
  return m;
}
/** childId → its (single) parent duct */
function parentDuctIndex(t) {
  const m = new Map();
  for (const d of t.ducts || []) if (!m.has(d.child)) m.set(d.child, d);
  return m;
}
const collectorOf  = (t) => (t.elements || []).find((e) => e.type === 'collector') || null;
const selectorsOf  = (t) => (t.elements || []).filter((e) => e.type === 'selector');
const toolsOf      = (t) => (t.elements || []).filter((e) => e.type === 'tool');
/** the all-closed rest state of a selector (or null) */
const closedState  = (sel) => (sel.states || []).find((s) => s.isClosed) || null;

/**
 * Commanded servo angle for a state on a servo selector:
 *   angle = referenceAngle + state.offsetDeg, clamped to [minAngle, maxAngle].
 * referenceAngle is the per-build calibrated angle of the reference position
 * (gate OPEN / manifold LEFT); offsetDeg is a fixed valve-design constant. The
 * firmware servo state-driver mirrors this (like manifoldProfile is mirrored).
 * Returns null for a non-servo selector or an unknown state.
 */
function servoCommandAngle(sel, stateId) {
  if (!sel || (sel.kind !== 'servoGate' && sel.kind !== 'servoManifold')) return null;
  const st = (sel.states || []).find((s) => s.id === stateId);
  if (!st || typeof st.offsetDeg !== 'number') return null;
  const sv = sel.servo || {};
  const ref = typeof sv.referenceAngle === 'number' ? sv.referenceAngle : 0;
  const lo  = typeof sv.minAngle === 'number' ? sv.minAngle : 0;
  const hi  = typeof sv.maxAngle === 'number' ? sv.maxAngle : defaultMaxAngle(sv);
  return Math.min(hi, Math.max(lo, ref + st.offsetDeg));
}

/**
 * stateId → commanded angle, for every state on a servo selector.
 * The inverse direction of applyAbsoluteAngles: what the configurator seeds its
 * jog control with when re-opening an already-calibrated gate.
 * @returns {Object<string, number>|null}
 */
function absoluteAngles(sel) {
  if (!sel || (sel.kind !== 'servoGate' && sel.kind !== 'servoManifold')) return null;
  const out = {};
  for (const s of sel.states || []) {
    const a = servoCommandAngle(sel, s.id);
    if (a !== null) out[s.id] = a;
  }
  return out;
}

/**
 * Fold captured ABSOLUTE angles back into the schema's reference+offset form.
 *
 * Calibration is empirical — you jog the valve until it's physically right and
 * capture where it landed — so the configurator thinks in absolute angles. The
 * schema stores one calibrated referenceAngle plus fixed offsets, so the reference
 * state (a gate's OPEN, a manifold's LEFT) anchors the set and everything else
 * becomes a signed offset from it.
 *
 * Rejects a set that lands outside the servo's travel: that means the horn is
 * clocked wrong on its spline, and no amount of arithmetic fixes it (see the
 * mechanical notes in docs/archive/topology-schema.md).
 *
 * @param {Object} sel                       servo selector
 * @param {Object<string, number>} captured  stateId → absolute angle
 * @returns {{ ok: boolean, selector?: Object, error?: string }}
 */
function applyAbsoluteAngles(sel, captured) {
  if (!sel || (sel.kind !== 'servoGate' && sel.kind !== 'servoManifold'))
    return { ok: false, error: 'not a servo selector' };

  const ref = (sel.states || []).find((s) => !s.isClosed);
  if (!ref) return { ok: false, error: 'selector has no open position to calibrate against' };

  const refAngle = captured[ref.id];
  if (typeof refAngle !== 'number')
    return { ok: false, error: `capture "${ref.id}" first — the other positions are measured from it` };

  const sv = sel.servo || {};
  const lo = typeof sv.minAngle === 'number' ? sv.minAngle : 0;
  const hi = typeof sv.maxAngle === 'number' ? sv.maxAngle : defaultMaxAngle(sv);

  const states = [];
  for (const s of sel.states) {
    const abs = captured[s.id];
    if (typeof abs !== 'number') return { ok: false, error: `position "${s.id}" hasn't been captured yet` };
    if (abs < lo || abs > hi)
      return { ok: false, error: `"${s.id}" lands outside the servo's travel — re-seat the horn and start over` };
    states.push(Object.assign({}, s, { offsetDeg: Math.round(abs - refAngle) }));
  }

  return {
    ok: true,
    selector: Object.assign({}, sel, {
      states,
      servo: Object.assign({}, sv, { referenceAngle: Math.round(refAngle) }),
    }),
  };
}

// ── Validation ──────────────────────────────────────────────────────────────

/**
 * Validate a topology against the schema's structural rules.
 * @param {Topology} t
 * @returns {{ ok: boolean, errors: {code:string,message:string,ref?:string}[] }}
 */
// A collector's clamp, bin and transmitter live on the collector's own board; none names one of its own.
const COLLECTOR_BOARD_RULE = (what) =>
  `${what} names no board on a collector: its jobs are on the collector's own board — set the collector's controllerId`;

/** The board a collector's clamp, bin and transmitter are on: its controllerId, '' = this board. */
function collectorBoard(collector) { return (collector && collector.controllerId) || ''; }

function validateTopology(t, opts = {}) {
  /** @type {{code:string,message:string,ref?:string}[]} */
  const errors = [];
  const err = (code, message, ref) => errors.push(ref ? { code, message, ref } : { code, message });

  // ── top-level shape ──
  if (!t || typeof t !== 'object') { err('shape', 'topology must be an object'); return { ok: false, errors }; }
  for (const k of ['controllers', 'elements', 'ducts']) {
    if (!Array.isArray(t[k])) err('shape', `${k} must be an array`);
  }
  if (errors.length) return { ok: false, errors };

  // ── controllers ──
  const ctrlIds = new Set();
  let primaries = 0;
  for (const c of t.controllers) {
    if (typeof c.id !== 'string' || !c.id) { err('controller', 'controller missing id'); continue; }
    if (ctrlIds.has(c.id)) err('controller', `duplicate controller id: ${c.id}`, c.id);
    ctrlIds.add(c.id);
    if (!CONTROLLER_ROLES.includes(c.role)) err('controller', `bad role "${c.role}"`, c.id);
    if (c.drives !== undefined && !CONTROLLER_DRIVES.includes(c.drives))
      err('controller', `bad drives "${c.drives}" (servo|bus)`, c.id);

    if (c.role === 'primary') primaries++;
    if (c.link !== undefined) {
      if (typeof c.link !== 'object' || c.link === null) err('controller', 'link must be an object', c.id);
      else {
        if (!LINK_TRANSPORTS.includes(c.link.transport))
          err('controller', `link bad transport "${c.link.transport}"`, c.id);
        if (c.link.host !== undefined && typeof c.link.host !== 'string')
          err('controller', 'link.host must be a string', c.id);
        if (c.link.ip !== undefined && typeof c.link.ip !== 'string')
          err('controller', 'link.ip must be a string', c.id);
      }
    }
    // A SECONDARY is only reachable through its link. Without a host the primary
    // has no address to dial, so every gate on that board would be silently
    // un-driveable at run time — the firmware leaves it unregistered and reports
    // its moves as failed (see NodeBus). Catch it here, at config time, where the
    // user can still fix it. The primary needs no link: it IS the local board.
    if (c.role === 'secondary') {
      if (!c.link || typeof c.link !== 'object') {
        err('controller', `secondary board "${c.name || c.id}" has no link — the primary can't reach it`, c.id);
      } else if (typeof c.link.host !== 'string' || !c.link.host.trim()) {
        err('controller', `secondary board "${c.name || c.id}" has no link.host — the primary can't reach it`, c.id);
      }
    }
  }
  if (primaries !== 1) err('controller', `exactly one primary controller required (found ${primaries})`);

  // ── elements: ids, types, one collector ──
  const byId = elementIndex(t);
  const elemIds = new Set();
  let collectors = 0;
  for (const e of t.elements) {
    if (typeof e.id !== 'string' || !e.id) { err('element', 'element missing id'); continue; }
    if (elemIds.has(e.id)) err('element', `duplicate element id: ${e.id}`, e.id);
    elemIds.add(e.id);
    if (!ELEMENT_TYPES.includes(e.type)) err('element', `bad type "${e.type}"`, e.id);
    if (e.type === 'collector') collectors++;
  }
  if (collectors !== 1) err('element', `exactly one collector required (found ${collectors})`);

  // ── plugs: one physical outlet, one machine ──
  // A tool's plug is a SENSOR (sensor.outlet — we watch its draw) and the
  // collector's is a SWITCH (control.outlet — we command it), but both name the
  // same scarce thing: a Shelly on the network. Sharing one makes the router
  // believe two machines started at once, and sharing the collector's would have
  // the blower's own draw hold itself on. Firmware's machineForOutlet() maps by
  // ip/host and can only answer with one id, so this has to be unique here.
  //
  // A COLLECTOR MAY HAVE BOTH, and that is the interesting case (2026-09-10).
  // It used to be read as switch-or-nothing, which quietly made feedback
  // impossible for the collectors most likely to need it: one switched by a
  // servo pressing its remote, or by RF, has NO control.outlet at all and so
  // could carry no reading whatsoever. Its `sensor.outlet` is how a sense-only
  // Tasmota watches a blower DustGate commands by some other means — which is
  // the whole closed loop, since every way we press that button is stateless.
  //
  // The two must still be different plugs. A collector sensing itself through
  // the plug that switches it is fine and needs no second device; naming the
  // same ip twice is a layout that thinks it has two.
  //
  // A TOOL carries no sensor of its own: a tool element is a PORT, and its plug or clamp belongs to its MACHINE
  // (shop.js), because a machine is one box however many ports it has. Refused rather than ignored — a sensor written
  // here would read as configured and sense nothing.
  const plugOwner = new Map();     // ip → element id
  for (const e of t.elements) {
    if (e.type === 'tool' && e.sensor !== undefined)
      err('element', `tool "${e.name || e.id}" carries a sensor — a tool's plug or clamp belongs to its machine`, e.id);
    if (e.type !== 'collector') continue;
    const outlets = [(e.control || {}).outlet, (e.sensor || {}).outlet];
    for (const outlet of outlets) {
      const ip = outlet && outlet.ip;
      if (!ip) continue;
      if (plugOwner.has(ip))
        err('element', `smart outlet ${ip} is on two elements ("${plugOwner.get(ip)}" and "${e.id}")`, e.id);
      else plugOwner.set(ip, e.id);
    }
  }

  // ── selectors: kind, states, branches, refs ──
  // Per-host actuator tally — enforced against the hardware budget after the loop.
  const hostServos = new Map();   // controllerId → servo-selector count
  const hostLinear = new Map();   // controllerId → linear-selector count
  const servoChannelOwner = new Map(); // "controllerId channel" → selector id holding it
  const busIdOwner = new Map();        // bus servo number → selector id (shop-wide)
  for (const sel of selectorsOf(t)) {
    const ref = sel.id;
    if (!SELECTOR_KINDS.includes(sel.kind)) err('selector', `bad kind "${sel.kind}"`, ref);
    if (sel.controllerId && !ctrlIds.has(sel.controllerId))
      err('selector', `controllerId "${sel.controllerId}" does not resolve`, ref);
    // No controllerId is legal (2026-11-23): a gate NOT WIRED to a board yet (shop-edit.js unwireGate). It routes as
    // closed and the brain says so; refusing the layout is what left Jeff unable to unplug a gate from a reflashed board.

    if (sel.controllerId) {
      if (sel.kind === 'linear') hostLinear.set(sel.controllerId, (hostLinear.get(sel.controllerId) || 0) + 1);
      else if (sel.kind === 'servoGate' || sel.kind === 'servoManifold')
        hostServos.set(sel.controllerId, (hostServos.get(sel.controllerId) || 0) + 1);
    }

    const states = sel.states || [];
    const stateIds = new Set();
    let closed = 0;
    for (const s of states) {
      if (typeof s.id !== 'string' || !s.id) { err('selector', 'state missing id', ref); continue; }
      if (stateIds.has(s.id)) err('selector', `duplicate state id "${s.id}"`, ref);
      stateIds.add(s.id);
      if (s.isClosed) closed++;
      // Realization per kind. Linear: non-home states carry positionMm. Servo:
      // every state carries offsetDeg (angular offset from the calibrated
      // servo.referenceAngle; commanded angle = referenceAngle + offsetDeg).
      if (sel.kind === 'linear') {
        if (!s.isClosed && typeof s.positionMm !== 'number')
          err('selector', `linear state "${s.id}" needs positionMm`, ref);
      } else { // servoGate | servoManifold
        if (typeof s.offsetDeg !== 'number')
          err('selector', `servo state "${s.id}" needs offsetDeg`, ref);
      }
    }
    if (closed !== 1) err('selector', `exactly one isClosed state required (found ${closed})`, ref);

    // Servo block: light checks (referenceAngle is populated at calibration, so
    // optional; validate the shape of what's present).
    if (sel.kind === 'servoGate' || sel.kind === 'servoManifold') {
      const sv = sel.servo || {};
      if (sv.referenceAngle !== undefined && typeof sv.referenceAngle !== 'number')
        err('selector', 'servo.referenceAngle must be a number', ref);
      // centre: the middle its serial servo was given when it was lined up (nodelink.js servo() 'centre'), in the servo's own
      // counts. Every move carries it, and the board refuses if the servo no longer has it.
      if (sv.centre !== undefined && (!Number.isInteger(sv.centre) || Math.abs(sv.centre) > 2047))
        err('selector', 'servo.centre must be a whole number, -2047..2047', ref);
      if (sv.detented !== undefined && typeof sv.detented !== 'boolean')
        err('selector', 'servo.detented must be a boolean', ref);
      // reversed: a UI-only hint captured during calibration — the servo sits behind
      // some gates, so the jog arrows have to point the way the HANDLE moves. Firmware
      // never reads it; the captured angles are already correct either way.
      if (sv.reversed !== undefined && typeof sv.reversed !== 'boolean')
        err('selector', 'servo.reversed must be a boolean', ref);
      // Two servo selectors on one board sharing a PWM channel would move together.
      if (sel.controllerId && typeof sv.channel === 'number' && sv.bus === undefined) {
        const key = `${sel.controllerId}\u0000${sv.channel}`;
        if (servoChannelOwner.has(key))
          err('selector', `servo channel ${sv.channel} on host "${sel.controllerId}" `
            + `is already used by "${servoChannelOwner.get(key)}"`, ref);
        else servoChannelOwner.set(key, sel.id);
      }
    }

    // A bus servo's number: in range, and once in the shop.
    const busId = (sel.kind === 'linear' ? sel.linear : sel.servo || {})?.bus;
    if (busId !== undefined) {
      if (!Number.isInteger(busId) || busId < MIN_BUS_ID || busId > MAX_BUS_ID)
        err('selector', `bus servo number ${busId} out of range (${MIN_BUS_ID}..${MAX_BUS_ID})`, ref);
      else if (busIdOwner.has(busId))
        err('selector', `bus servo ${busId} is already "${busIdOwner.get(busId)}"`, ref);
      else busIdOwner.set(busId, sel.id);
    }

    // branches ↔ non-closed states must be a bijection
    const branches = sel.branches || [];
    const branchIds = new Set();
    const openedStates = new Set();
    for (const b of branches) {
      if (typeof b.id !== 'string' || !b.id) { err('selector', 'branch missing id', ref); continue; }
      if (branchIds.has(b.id)) err('selector', `duplicate branch id "${b.id}"`, ref);
      branchIds.add(b.id);
      if (!BRANCH_ROLES.includes(b.role)) err('selector', `branch "${b.id}" bad role "${b.role}"`, ref);
      if (!stateIds.has(b.opensState)) err('selector', `branch "${b.id}" opensState "${b.opensState}" missing`, ref);
      else if (openedStates.has(b.opensState)) err('selector', `state "${b.opensState}" opened by >1 branch`, ref);
      else openedStates.add(b.opensState);
    }
    const nonClosed = states.filter((s) => !s.isClosed).length;
    if (branches.length !== nonClosed)
      err('selector', `branches (${branches.length}) must equal non-closed states (${nonClosed})`, ref);
  }

  // ── per-host actuator budget ──
  //
  // A PWM board drives MAX_SERVOS_PER_HOST channels and no slider: its bus pads are
  // PWM pads, and firmware/config.h #errors on a pin map that claims both. A bus
  // board drives up to MAX_BUS_SERVOS_PER_HOST servos, at most MAX_LINEAR_PER_HOST of
  // them a slider (its endstops are the board's two inputs). Checked per board below.
  const drivesOf = new Map(t.controllers.map((c) => [c.id, c.drives || 'servo']));
  for (const [cid, n] of hostServos)
    if (drivesOf.get(cid) !== 'bus' && n > MAX_SERVOS_PER_HOST)
      err('controller', `host "${cid}" has ${n} servo selectors (max ${MAX_SERVOS_PER_HOST} per host)`, cid);
  for (const [cid, n] of hostLinear)
    if (n > MAX_LINEAR_PER_HOST)
      err('controller', `host "${cid}" has ${n} linear selectors (max ${MAX_LINEAR_PER_HOST} per host)`, cid);
  // ── a sliding gate serves at most MAX_SLIDE_BRANCHES outlets ──
  // Counted in BRANCHES (outlets served), not states: the closed state is not an
  // outlet, and it is the duct runs that this ceiling is about.
  for (const el of selectorsOf(t)) {
    if (el.kind !== 'linear') continue;
    const n = (el.branches || []).length;
    if (n > MAX_SLIDE_BRANCHES)
      err('selector',
          `sliding gate "${el.name || el.id}" serves ${n} outlets (max ${MAX_SLIDE_BRANCHES}) — past that, a trunk with ball valves beats a longer rack`,
          el.id);
  }

  // ...and the gates on a board have to match what it was FLASHED to drive.
  // A slider board with a servo gate on it is not a configuration mistake the
  // firmware can work around: those pads are the serial bus.
  // A bus board carries valves, manifolds and a slider on one chain set; a PWM board
  // carries servo gates on channels and no slider.
  const selIndex = new Map(selectorsOf(t).map((s) => [s.id, s]));
  for (const c of t.controllers) {
    const drives = c.drives || 'servo';
    const servos = hostServos.get(c.id) || 0;
    const linear = hostLinear.get(c.id) || 0;
    const name = c.name || c.id;
    if (drives === 'servo' && linear > 0)
      err('controller', `board "${name}" is set up as a servo board but has a sliding gate on it`, c.id);
    if (drives !== 'bus') {
      if (c.chains !== undefined) err('controller', `board "${name}" has chains but is not a bus board`, c.id);
      for (const sel of selectorsOf(t))
        if (sel.controllerId === c.id && (sel.servo || {}).bus !== undefined)
          err('selector', `"${sel.name || sel.id}" names a bus servo but its board is not a bus board`, sel.id);
      continue;
    }
    if (servos + linear > MAX_BUS_SERVOS_PER_HOST)
      err('controller', `board "${name}" drives ${servos + linear} servos (max ${MAX_BUS_SERVOS_PER_HOST} per bus board)`, c.id);
    // Chains: what's on them is this board's and appears once. A gate on none is one whose cable
    // isn't drawn yet, which is an unfinished layout, not a wrong one.
    const chains = c.chains === undefined ? [] : c.chains;
    if (!Array.isArray(chains) || chains.some((ch) => !Array.isArray(ch))) {
      err('controller', `board "${name}" chains must be a list of lists`, c.id);
      continue;
    }
    if (chains.length > MAX_BUS_CHAINS)
      err('controller', `board "${name}" has ${chains.length} chains (max ${MAX_BUS_CHAINS})`, c.id);
    const onChain = new Set();
    for (const ch of chains) for (const id of ch) {
      const sel = selIndex.get(id);
      // Validated as one system of a shop, a chain may name a gate in another system: the shop checks those (shop.js).
      if (!sel) { if (!opts.partOfShop) err('controller', `board "${name}" chain names "${id}", which is not a gate`, c.id); continue; }
      else if (sel.controllerId !== c.id) err('controller', `board "${name}" chain names "${id}", which is on another board`, c.id);
      else if (onChain.has(id)) err('controller', `board "${name}" has "${id}" on its chains twice`, c.id);
      onChain.add(id);
    }
  }

  // ── outlets: a sense-only plug cannot be a collector's switch ──
  //
  // A Tasmota no-relay plug has no contacts — that is the point of it — so a
  // document that names one under a collector's `control.outlet` describes a
  // collector that can never be started. The firmware would build the driver and
  // every setSwitch() would quietly return false, which reads as a dead blower
  // rather than a bad layout. Catch it here, where there is somewhere to say so.
  for (const e of t.elements) {
    const control = (e.control || {}).outlet;
    if (control && control.kind && control.kind !== 'shelly')
      err('element',
          `collector "${e.name || e.id}" is switched by a ${control.kind} plug, ` +
          `which has no relay — a collector needs a plug that can switch`, e.id);

    for (const [where, o] of [['sensor', (e.sensor || {}).outlet],
                              ['control', control]]) {
      if (!o || o.kind === undefined) continue;
      if (o.kind !== 'shelly' && o.kind !== 'tasmota')
        err('element', `unknown outlet kind "${o.kind}" on ${where}`, e.id);
    }
  }

  // ── a collector sensed by a CT instead of a plug (RFC §5.6) ─────────────
  // (A tool's clamp is on its machine and is checked in shop.js, by the same rules.)
  //
  // `sensor.outlet` is a plug the primary POLLS over HTTP, addressed by IP.
  // `sensor.ct` is a clamp on a board, addressed by controllerId — a different
  // shape for a different thing, which is why it is a sibling rather than a
  // field on the outlet. It exists because a 240V tool has no plug to meter:
  // a NEMA 6-20 has no neutral, and consumer metering plugs for it barely exist.
  //
  // THERE IS NO THRESHOLD HERE, and the absence is the point. `thresholdW` lives
  // on `sensor.outlet`, so a CT-sensed tool has nowhere to put one — the shape
  // enforces RFC §5.4b structurally rather than by a rule someone has to
  // remember. A CT measures current, watts need a voltage and a power factor it
  // cannot give, and a woodworking tool's standby sits under the noise floor, so
  // the trip is "current, above this board's own floor" and the node decides it.
  for (const e of t.elements) {
    const ct = (e.sensor || {}).ct;
    if (!ct) continue;
    // A TOOL or a COLLECTOR. Both are sensed by the same question — "is this
    // motor drawing current" — and both hit the same wall when they are 240 V
    // or hardwired, so offering a clamp on one and not the other would be an
    // arbitrary split that the two setup sheets would then have to explain.
    // Opened up 2026-09-15; it was tool-only for the day the shape existed.
    //
    // For a collector the clamp answers a sharper question than for a tool.
    // Every way DustGate commands a blower is STATELESS — a servo pressing a
    // fob, an RF frame — so what we sent proves nothing, and `sensor.*` is the
    // only thing that can say whether it actually started (CollectorPlugState).
    // A clamp does that for a blower with no plug to meter.
    if (e.type === 'tool') continue;   // refused above: a tool's clamp is on its machine
    if (e.type !== 'collector') {
      err('element', `only a tool or the collector can be sensed by a CT (${e.type})`, e.id);
      continue;
    }
    // Two answers to one question. Which one wins would be an implementation
    // detail, and a tool that is on according to one and off according to the
    // other is a gate that opens or doesn't depending on which was read last.
    if ((e.sensor || {}).outlet)
      err('element', `"${e.name || e.id}" is sensed by BOTH a plug and a CT — pick one`, e.id);
    if (typeof ct !== 'object')
      err('element', 'sensor.ct must be an object', e.id);
    // A COLLECTOR'S clamp is on the collector's board (e.controllerId, 2026-10-10) and names none of its own.
    if (ct.controllerId !== undefined)
      err('element', COLLECTOR_BOARD_RULE('sensor.ct'), e.id);
    // The pad the clamp is wired to. A board fact, like a servo channel — but
    // unlike a servo channel there is nothing to derive it from, so it must be
    // present rather than defaulted: channel 0 is a real pad on every board, and
    // silently sensing the wrong one reads as a tool that never runs.
    if (typeof ct.channel !== 'number' || Number.isNaN(ct.channel))
      err('element', 'sensor.ct.channel must be a number', e.id);
    else if (ct.channel < 0 || ct.channel > 15)
      err('element', `sensor.ct.channel ${ct.channel} out of range (0..15)`, e.id);
  }

  // ── collector RF press: the transmitter that replaces a switchable plug ──
  //
  // A collector commanded by transmitting its remote's frame (docs/
  // docs/archive/tool-sensing-rfc.md §4.2) has no `control.outlet` — there is no plug to
  // switch. `control.rf` says which board keys the transmitter, on which pin,
  // and with which address. The ADDRESS is per-fob: a different remote has a
  // different DIP setting, which is the whole reason it lives in the document
  // rather than in firmware.
  //
  // A press is an EDGE against a TOGGLE, so this only ever means "change" — the
  // collector's `sensor.outlet` is what says whether it worked, and a layout
  // with rf and no sensor is open-loop by construction. That is allowed (a shop
  // may not have bought a plug yet) but it is the configuration where a missed
  // press stays wrong, so it warns rather than passing silently.
  for (const e of t.elements) {
    const rf = (e.control || {}).rf;
    if (!rf) continue;
    if (e.type !== 'collector')
      err('element', `only a collector can be pressed by RF`, e.id);
    // `pin` is OPTIONAL since 2026-09-16 — absent means "the board's own pad",
    // which the firmware fills in from PIN_RF_TX.
    //
    // It used to be required, and requiring it was a mistake with a long tail:
    // which GPIO keys a transmitter is a fact about how the BOARD is built, no
    // screen has any business asking for it, and yet the rule forced the UI to
    // write a number into every document. Moving the pad then stranded every
    // layout ever saved on the old GPIO. Optional here, defaulted in firmware,
    // and the number stops travelling in documents at all.
    if (rf.pin !== undefined &&
        (!Number.isInteger(rf.pin) || rf.pin < 0))
      err('element', `control.rf.pin, when given, must be a non-negative integer`, e.id);
    if (rf.address !== undefined &&
        (!Number.isInteger(rf.address) || rf.address < 0 || rf.address > 255))
      err('element', `control.rf.address must be 0-255 (8 address bits)`, e.id);
    if (rf.data !== undefined &&
        (!Number.isInteger(rf.data) || rf.data < 0 || rf.data > 15))
      err('element', `control.rf.data must be 0-15 (4 data bits)`, e.id);
    // WHICH BOARD KEYS THE TRANSMITTER: the collector's own (e.controllerId, 2026-10-10). It named its own board
    // from 2026-10-04 until then, as the bin and the clamp did, and the three could disagree.
    if (rf.controllerId !== undefined) err('element', COLLECTOR_BOARD_RULE('control.rf'), e.id);
    if ((e.control || {}).outlet)
      err('element',
          `collector "${e.name || e.id}" has both a switchable plug and an RF ` +
          `presser — two ways to command one blower will fight each other`, e.id);
  }

  // ── the collector's board (2026-10-10) ──
  //
  // ONE BOARD PER COLLECTOR: its clamp, its bin beam and its transmitter are all at the collector, so they are all on
  // one board, named once on the collector. Each named its own board before, and a bin pointed at one board with a
  // transmitter on another was a shop whose bin nobody watched (jeff, 2026-10-10). Absent means this board, as for
  // every selector; a named one must resolve.
  for (const e of t.elements) {
    if (e.type !== 'collector' || e.controllerId === undefined) continue;
    if (typeof e.controllerId !== 'string' || !e.controllerId)
      err('element', 'a collector\'s controllerId must be a non-empty string', e.id);
    else if (!ctrlIds.has(e.controllerId))
      err('element', `collector controllerId "${e.controllerId}" does not resolve`, e.id);
  }

  // ── collector bin sensor: kind ──
  //
  // `kind` is 'threshold' for the diffuse beam actually in hand — it answers
  // "dust at this height, y/n", NOT a distance, so it does not carry the
  // emptyMm/fullMm/warnPct a rangefinder would (docs/archive/shop-schema-rfc.md §7.5).
  //
  // controllerId is OPTIONAL and means "this board" when absent, matching every
  // selector and NodeBus's own rule. A named one must resolve, for the same
  // reason a selector's must: a typo that silently means "local" is a shop where
  // the wrong board is watching and nothing says so.
  for (const e of t.elements) {
    if (e.type !== 'collector' || !e.bin) continue;
    const sensor = e.bin.sensor;
    if (!sensor) { err('bin', 'bin requires a sensor', e.id); continue; }
    if (sensor.kind !== 'threshold')
      err('bin', `unknown bin sensor kind "${sensor.kind}"`, e.id);
    if (sensor.controllerId !== undefined) err('bin', COLLECTOR_BOARD_RULE('bin.sensor'), e.id);
    if (sensor.invert !== undefined && typeof sensor.invert !== 'boolean')
      err('bin', 'invert must be a boolean', e.id);
  }

  // ── ducts: refs, collector-is-root, parentBranch rules ──
  const parentCount = new Map(); // childId → number of parent ducts
  for (const d of t.ducts) {
    const c = byId.get(d.child), p = byId.get(d.parent);
    if (!c) err('duct', `duct child "${d.child}" does not resolve`);
    if (!p) err('duct', `duct parent "${d.parent}" does not resolve`);
    if (c && c.type === 'collector') err('duct', 'collector cannot be a child (it is the root)', d.child);
    parentCount.set(d.child, (parentCount.get(d.child) || 0) + 1);

    if (p && p.type === 'selector') {
      if (!d.parentBranch) err('duct', `duct to selector "${d.parent}" needs parentBranch`, d.child);
      else if (!(p.branches || []).some((b) => b.id === d.parentBranch))
        err('duct', `parentBranch "${d.parentBranch}" not on selector "${d.parent}"`, d.child);
    } else if (p && d.parentBranch) {
      err('duct', `parentBranch set but parent "${d.parent}" is not a selector`, d.child);
    }
  }

  // ── tree: every non-collector has exactly one parent; collector has none ──
  for (const e of t.elements) {
    const n = parentCount.get(e.id) || 0;
    if (e.type === 'collector') { if (n !== 0) err('tree', 'collector must have no parent duct', e.id); }
    else if (n !== 1) err('tree', `element "${e.id}" must have exactly one parent duct (has ${n})`, e.id);
  }

  // ── branch role ↔ child consistency ──
  // Map (selectorId, branchId) → child element via ducts.
  const childOfBranch = new Map();
  for (const d of t.ducts) {
    const p = byId.get(d.parent);
    if (p && p.type === 'selector' && d.parentBranch) childOfBranch.set(`${p.id}:${d.parentBranch}`, byId.get(d.child));
  }
  for (const sel of selectorsOf(t)) {
    for (const b of sel.branches || []) {
      const child = childOfBranch.get(`${sel.id}:${b.id}`);
      if (b.role === 'tool') {
        if (!child) err('role', `branch "${b.id}" role tool but nothing wired to it`, sel.id);
        else if (child.type !== 'tool') err('role', `branch "${b.id}" role tool but child is ${child.type}`, sel.id);
      } else if (b.role === 'feed') {
        // A feed branch feeds a downstream sub-network: another selector, or a
        // junction (a passive tee where the pipe branches). Routing passes through
        // junctions transparently, so the gate above still governs the whole group.
        if (!child) err('role', `branch "${b.id}" role feed but nothing wired to it`, sel.id);
        else if (child.type !== 'selector' && child.type !== 'junction') err('role', `branch "${b.id}" role feed but child is ${child.type}`, sel.id);
      } else { // unassigned | blocked
        if (child) err('role', `branch "${b.id}" role ${b.role} must have no child (has "${child.id}")`, sel.id);
      }
    }
  }

  // ── no cycles: every element must reach the collector via parent ducts ──
  const parentDuct = parentDuctIndex(t);
  const collector = collectorOf(t);
  if (collector) {
    for (const e of t.elements) {
      if (e.type === 'collector') continue;
      let cur = e.id;
      const seen = new Set();
      let reached = false;
      while (true) {
        if (seen.has(cur)) break;         // cycle
        seen.add(cur);
        const d = parentDuct.get(cur);
        if (!d) break;                    // dead end (already flagged by tree/ref checks)
        if (d.parent === collector.id) { reached = true; break; }
        cur = d.parent;
      }
      if (!reached && (parentCount.get(e.id) || 0) === 1) {
        // only complain about cycles for otherwise-well-formed single-parent elements
        err('tree', `element "${e.id}" does not reach the collector (cycle or broken chain)`, e.id);
      }
    }
  }

  return { ok: errors.length === 0, errors };
}

// ── Airflow integrity ─────────────────────────────────────────────────────────
// A structurally valid topology can still be a BAD airflow design. Two ways a
// tool ends up leaking, both of which mean "you can't actually select this tool":
//
//   always-open — its path to the collector crosses NO actuated selector, so the
//                 collector bleeds through it no matter what is running.
//   co-open     — routing TO this tool unavoidably leaves another tool open too.
//                 The common shape: two tools teed off ONE outlet of a sliding
//                 gate or manifold (or one hung on the run that feeds another).
//                 Every gate on the path is open for both, so running either one
//                 sucks air through the other.
//
// The old check only asked "is there a selector somewhere above me", which the
// co-open case passes — the shared gate is above both tools. So the real test is
// the routed one: set the selectors the way this tool needs them (everything else
// at its closed state, exactly what routing.js commands) and see what else is
// still reachable from the collector.
//
// Advisory (a valid document, a bad config), and a HARD BLOCK on running in the
// Live view: leaky is never a valid state to drive, though it's fine transiently
// while editing. Reused by the configurator, firmware, and conformance so they
// all agree on "leaky".
function airflowIssues(topology) {
  const byId = new Map((topology.elements || []).map((e) => [e.id, e]));
  const parentDuct = parentDuctIndex(topology);
  const collector = collectorOf(topology);
  const tools = toolsOf(topology);

  // parent → its ducts, for walking back DOWN from the collector
  const kids = new Map();
  for (const d of topology.ducts || []) {
    if (!kids.has(d.parent)) kids.set(d.parent, []);
    kids.get(d.parent).push(d);
  }

  const issues = [];
  const alwaysOpen = new Set();

  // ── 1. always-open: nothing actuated between the tool and the collector ──
  // Except when it is the system's ONLY tool. "Always open" is a leak because
  // suction bleeds away from whatever you meant to run; with one tool there is
  // nothing else to run and nowhere else for the air to go, so the ungated shape
  // is the correct one — a sander on a shopvac, which the user wants switched on
  // automatically and never wants a gate in front of. Flagging it blocked the
  // Live view on a shop that routes perfectly (routeShop already reports the tool
  // `routed` with no states to command).
  if (tools.length > 1) for (const tool of tools) {
    let cur = tool.id, gated = false;
    for (;;) {
      const d = parentDuct.get(cur);
      if (!d) break;
      const parent = byId.get(d.parent);
      if (!parent) break;
      if (parent.type === 'selector') { gated = true; break; }
      cur = parent.id;
    }
    if (!gated) {
      alwaysOpen.add(tool.id);
      issues.push({ id: tool.id, name: tool.name || tool.id, kind: 'always-open' });
    }
  }

  /** selectorId → stateId this tool needs, or null if its path is broken/blocked. */
  function requiredStates(toolId) {
    const need = {};
    const seen = new Set();
    let cur = toolId;
    for (;;) {
      if (seen.has(cur)) return null;                 // cycle
      seen.add(cur);
      if (cur === (collector && collector.id)) return need;
      const d = parentDuct.get(cur);
      if (!d) return null;
      const parent = byId.get(d.parent);
      if (!parent) return null;
      if (parent.type === 'selector') {
        const b = (parent.branches || []).find((x) => x.id === d.parentBranch);
        if (!b || b.role === 'blocked') return null;  // can't be opened at all
        need[parent.id] = b.opensState;
      }
      cur = parent.id;
    }
  }

  /** Tools the collector can still see with the selectors set that way. */
  function toolsReachable(need) {
    const found = [];
    const stack = collector ? [collector.id] : [];
    const seen = new Set(stack);
    while (stack.length) {
      const id = stack.pop();
      const el = byId.get(id);
      if (el && el.type === 'tool') found.push(id);
      for (const d of kids.get(id) || []) {
        if (el && el.type === 'selector') {
          // only the branch the commanded state opens lets air through
          const b = (el.branches || []).find((x) => x.id === d.parentBranch);
          if (!b || b.role === 'blocked' || b.opensState !== need[el.id]) continue;
        }
        if (!seen.has(d.child)) { seen.add(d.child); stack.push(d.child); }
      }
    }
    return found;
  }

  // ── 2. co-open: routing to this tool leaves some OTHER tool open as well ──
  // Tools already flagged always-open are skipped on both sides: they're reported
  // once as the root cause instead of again beside every tool they leak past.
  if (collector) {
    for (const tool of tools) {
      if (alwaysOpen.has(tool.id)) continue;
      const need = requiredStates(tool.id);
      if (!need) continue;                             // unreachable — a validation error, not a leak
      const others = toolsReachable(need)
        .filter((id) => id !== tool.id && !alwaysOpen.has(id))
        .map((id) => byId.get(id));
      if (others.length) {
        issues.push({
          id: tool.id,
          name: tool.name || tool.id,
          kind: 'co-open',
          with: others.map((e) => ({ id: e.id, name: e.name || e.id })),
        });
      }
    }
  }

  return issues;
}

// ── redundant gates ───────────────────────────────────────────────────────────
//
// A gate earns its place by isolating something the gate above it doesn't already
// isolate. Two gates sitting inline on the same run, with no branch taking off
// between them, are doing one job twice — the second is a part to buy, wire,
// calibrate and eventually have fail, for nothing.
//
// That inline pair is the ONLY thing flagged. An earlier version asked the broader
// behavioural question ("does the shop behave identically without it?") and that
// caught real cases but also fired on gates that were merely unfinished — a valve
// with nothing but an open end below it isolates nothing YET, and telling someone
// their half-built run is redundant is just noise. Branching is what makes a gate
// earn its keep, so branching is what the test looks for.
//
// Advisory only, and deliberately NOT part of airflowIssues: a redundant gate is a
// valid, working shop, and nothing should refuse to run over it.

/** Ducts hanging off each element, for spotting a branch. */
function childDuctIndex(t) {
  const m = new Map();
  for (const d of t.ducts || []) {
    if (!m.has(d.parent)) m.set(d.parent, []);
    m.get(d.parent).push(d);
  }
  return m;
}

/** Branches that can actually carry air — a capped one isn't a fork in the run. */
function liveBranchCount(sel) {
  return (sel.branches || []).filter((b) => b.role !== 'blocked').length;
}

/**
 * Selectors that duplicate the gate immediately above them.
 *
 * For each gate, walk up the run looking for another gate. Anything passed on the
 * way must be a plain pass-through — a junction with a single child. The moment a
 * fork appears, the two gates are isolating different things and both are earning
 * their keep, so the walk stops.
 *
 * Of a duplicated pair, the one flagged is the newest (element order is insertion
 * order) so the message lands on the piece someone just placed rather than on a
 * gate that's been in the shop from the start. A gate with several live branches is
 * never flagged, whichever end of the pair it sits at: pulling it would take its
 * other legs with it.
 */
function redundantSelectors(topology) {
  const byId = new Map((topology.elements || []).map((e) => [e.id, e]));
  const order = new Map((topology.elements || []).map((e, i) => [e.id, i]));
  const parentDuct = parentDuctIndex(topology);
  const kids = childDuctIndex(topology);
  const flagged = new Map();

  for (const el of topology.elements || []) {
    if (el.type !== 'selector') continue;

    // Walk up to the nearest gate, refusing to pass a fork.
    let cur = el.id, above = null;
    const seen = new Set();
    for (;;) {
      if (seen.has(cur)) break;                       // cycle guard
      seen.add(cur);
      const d = parentDuct.get(cur);
      if (!d) break;
      const parent = byId.get(d.parent);
      if (!parent) break;
      if (parent.type === 'selector') { above = parent; break; }
      if (parent.type === 'collector') break;         // reached the top, no pair
      if ((kids.get(parent.id) || []).length !== 1) break;   // a branch takes off here
      cur = parent.id;
    }
    if (!above) continue;

    // Either end may be the removable one, but only if pulling it wouldn't strand
    // other legs. Between the two, the newer piece is the one worth mentioning.
    const pair = [above, el].filter((g) => liveBranchCount(g) <= 1);
    if (!pair.length) continue;
    const pick = pair.reduce((a, b) => ((order.get(b.id) ?? 0) > (order.get(a.id) ?? 0) ? b : a));
    flagged.set(pick.id, { id: pick.id, name: pick.name || pick.id });
  }

  return [...flagged.values()];
}

module.exports = {
  MAX_SLIDE_BRANCHES,
  MAX_SERVOS_PER_HOST, MAX_LINEAR_PER_HOST, MAX_BUS_SERVOS_PER_HOST, MAX_BUS_CHAINS,
  BUS_ID_UNASSIGNED, MIN_BUS_ID, MAX_BUS_ID, CONTROLLER_DRIVES,
  CONTROLLER_ROLES, ELEMENT_TYPES, SELECTOR_KINDS, BRANCH_ROLES,
  elementIndex, parentDuctIndex,
  collectorOf, collectorBoard, selectorsOf, toolsOf, closedState, servoCommandAngle,
  absoluteAngles, applyAbsoluteAngles,
  validateTopology, airflowIssues, redundantSelectors,
  defaultMaxAngle,
};
