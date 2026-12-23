import assert from 'node:assert/strict';
import { LINED_UP_DEG, isLinedUp, positionsFromShape, withMiddle } from './serial-setup';
import { absoluteAngles, applyAbsoluteAngles, type ServoSelector } from './selector-types';

const valve = (servo = {}): ServoSelector => ({
  id: 'v', type: 'selector', controllerId: 'b', kind: 'servoGate', branches: [], servo: { bus: 2, ...servo },
  states: [{ id: 'closed', isClosed: true, offsetDeg: 90 }, { id: 'open', isClosed: false, offsetDeg: 0 }],
});
const manifold = (): ServoSelector => ({
  id: 'm', type: 'selector', controllerId: 'b', kind: 'servoManifold', branches: [], servo: { bus: 3 },
  states: [{ id: 'left', isClosed: false, offsetDeg: 0 }, { id: 'closed', isClosed: true, offsetDeg: 80 }, { id: 'right', isClosed: false, offsetDeg: 161 }],
});

const v = positionsFromShape(valve());
assert.equal(v.get('open'), LINED_UP_DEG, 'a valve is lined up open');
assert.equal(v.get('closed'), 270, 'and shuts a quarter turn clockwise');

const m = positionsFromShape(manifold());
assert.deepEqual([m.get('left'), m.get('closed'), m.get('right')], [108, 180, 252], 'a manifold is lined up closed, a tool either side');

const saved = applyAbsoluteAngles(withMiddle(manifold(), -1045), m);
assert.ok(saved.ok && saved.selector);
assert.equal(saved.selector.servo.centre, -1045, 'the middle is saved with the positions');
assert.deepEqual([...absoluteAngles(saved.selector)], [...m], 'and they come back the same');
assert.ok(isLinedUp(saved.selector));

const old = valve({ referenceAngle: 90, maxAngle: 180, reversed: true });
assert.ok(!isLinedUp(old), 'positions with no middle are not lined up');
const fresh = applyAbsoluteAngles(withMiddle(old, 0), v);
assert.ok(fresh.ok, 'a limit left from a PWM servo does not refuse the new positions');
assert.equal(fresh.selector?.servo.reversed, undefined);
console.log('serial-setup: ok');
