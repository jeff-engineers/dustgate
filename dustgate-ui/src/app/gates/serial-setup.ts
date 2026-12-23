// serial-setup.ts — the arithmetic of setting up a gate on a serial servo (docs/mockups/archived/servo-dial.html, D-89).
//
// The pointer is lined up once, straight up at the collector, and the servo is told that spot is the middle of its turn.
// So "lined up" is always the same angle, half a turn from the end the servo cannot cross, and every other position is a
// fixed turn from it that comes from the gate's shape. Angles grow clockwise, seen from behind the servo.
import type { ServoSelector, ServoState } from './selector-types';

/** The servo's middle, as the board counts degrees (BusBank.h, kMiddle). Where the pointer is once it is lined up. */
export const LINED_UP_DEG = 180;
/** A bus servo's travel, MAX_BUS_ANGLE in nodelink.js. */
export const TURN_MAX_DEG = 359;
/** A ball valve shuts a quarter turn clockwise from open. */
const VALVE_CLOSED_DEG = 90;
/** The manifold's ball opens a tool's duct this far either side of straight up, clockwise for the right-hand one.
 *  From the Fusion model (71.7°); each position can be nudged. */
const MANIFOLD_OPEN_DEG = 72;

/** Which way a manifold's open state turns: its left or its right. Named by its id; an odd name takes the free side. */
export function sideOf(sel: ServoSelector, s: ServoState): 'left' | 'right' {
  if (s.id === 'left' || s.id === 'right') return s.id;
  return sel.states.filter((x) => !x.isClosed).indexOf(s) === 0 ? 'left' : 'right';
}

/** Where each position is for a gate whose pointer was just lined up. */
export function positionsFromShape(sel: ServoSelector): Map<string, number> {
  return new Map(sel.states.map((s) => {
    if (sel.kind === 'servoGate') return [s.id, LINED_UP_DEG + (s.isClosed ? VALVE_CLOSED_DEG : 0)];
    if (s.isClosed) return [s.id, LINED_UP_DEG];
    return [s.id, LINED_UP_DEG + (sideOf(sel, s) === 'left' ? -MANIFOLD_OPEN_DEG : MANIFOLD_OPEN_DEG)];
  }));
}

/** The gate with the middle its servo kept, and without the limits and mirroring a PWM servo left behind. */
export function withMiddle(sel: ServoSelector, centre: number): ServoSelector {
  const { minAngle, maxAngle, reversed, ...servo } = sel.servo ?? {};
  return { ...sel, servo: { ...servo, centre } };
}

/** Was this gate lined up? One set up before 2026-12-23 has positions but no middle, and starts at step 1. */
export function isLinedUp(sel: ServoSelector): boolean {
  return typeof sel.servo?.centre === 'number' && typeof sel.servo?.referenceAngle === 'number';
}
