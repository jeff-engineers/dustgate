/** Bus servos on the Boards page, cases BS1–BS3. Plain TypeScript — run with `npm test`. */
import { busGatesOfMachine, busServoLines, looseServos, usualLoad } from './bus-servos';
import type { ConfigurableSelector } from '../gates/selector-types';
import type { BusServoState } from '../services/bus-types';

let failures = 0, checks = 0;
function ok(name: string, cond: boolean, detail?: string): void {
  checks++;
  if (cond) { console.log(`  ok   ${name}`); return; }
  failures++;
  console.log(`  FAIL ${name}${detail ? `\n       ${detail}` : ''}`);
}
function group(name: string): void { console.log(`\n${name}`); }

const valve = (id: string, bus?: number): ConfigurableSelector => ({
  id, type: 'selector', name: id, controllerId: 'wall', kind: 'servoGate', states: [], branches: [],
  servo: bus === undefined ? {} : { bus },
});
const slider = (id: string, bus: number): ConfigurableSelector => ({
  id, type: 'selector', name: id, controllerId: 'wall', kind: 'linear', states: [], branches: [], linear: { bus },
});
const rep = (id: number, history: number[], ok = true): BusServoState => ({
  id, ok, peak: history[history.length - 1] ?? 0, missed: 0, reads: 10, moves: history.length, history,
});

group('BS0 a servo is free when no gate uses it, not when it is new');
{
  const miter = valve('miter', 2), saw = valve('saw'), sander = valve('sander', 5);
  const on = (ids: number[]) => looseServos(ids, [miter, saw, sander], 'saw');
  const used = (ids: number[]) => on(ids).used.map((u) => `${u.bus}:${u.gate.id}`).join();
  ok('one out of the box is free', on([1, 2]).loose.join() === '1');
  ok('so is one with a number no gate holds', on([2, 4]).loose.join() === '4');
  ok('both are offered', on([1, 2, 4]).loose.join() === '1,4');
  ok('one a gate holds is not free, and the gate is named so it can be taken', on([2]).loose.length === 0 && used([2]) === '2:miter');
  ok("so is one whose gate is on another board", used([2, 5]) === '2:miter,5:sander');
  ok("the gate's own servo is neither", looseServos([2], [miter, saw], 'miter').used.length === 0);
}

group('BS1 what it usually needs');
ok('nothing to say before three earlier moves', usualLoad([15, 16, 30]) === null);
ok('the median of the moves before the last', usualLoad([14, 15, 16, 34]) === 15);
ok('an even count takes the middle two', usualLoad([14, 16, 15, 17, 40]) === 16);

group('BS2 listed by gate, never by number');
{
  const lines = busServoLines([valve('Drum sander valve', 4), slider('Slider', 2)], [rep(4, [12, 13, 14, 13]), rep(2, [17])]);
  ok('each gate is listed by its name', lines.map((l) => l.name).join(',') === 'Drum sander valve,Slider');
  ok('...with its own report', lines[0].state?.id === 4 && lines[0].last === 13 && lines[0].usual === 13);
  ok('a servo with one move has a last but no usual yet', lines[1].last === 17 && lines[1].usual === null);
  ok('kinds are a woodworker\'s words', lines[0].kind === 'ball valve' && lines[1].kind === 'slider');
}

group('BS3 the layout and the board disagree, and the list says how');
{
  const lines = busServoLines([valve('Bandsaw valve'), valve('Router', 5)], [rep(9, [20])]);
  ok('a gate with no servo yet has no number and no report', lines[0].bus === undefined && !lines[0].state);
  ok('a gate whose servo has not reported has its number but no report', lines[1].bus === 5 && !lines[1].state);
  ok('a servo no gate holds is listed, and says so', lines[2].name === 'A servo not tied to a gate' && lines[2].bus === 9);
  const wired = busServoLines([valve('a', 2), valve('b', 3), valve('c', 4)], [], [['c'], ['a']]);
  ok('chain order comes first, as wired', wired.map((l) => l.name).join('') === 'cab');
}

group('BS4 the bus gate a machine hangs from');
{
  const shop = { systems: [{
    elements: [
      { id: 'v', type: 'selector', kind: 'servoGate', controllerId: 'wall', name: 'Saw valve', servo: { bus: 7 } },
      { id: 'p', type: 'selector', kind: 'servoGate', controllerId: 'n1', name: 'PWM gate', servo: { channel: 0 } },
      { id: 't1', type: 'tool', machineId: 'saw' }, { id: 't2', type: 'tool', machineId: 'planer' },
    ],
    ducts: [{ child: 't1', parent: 'v' }, { child: 't2', parent: 'p' }],
  }] };
  const g = busGatesOfMachine(shop, 'saw');
  ok('a port under a bus gate names its board and number', g.length === 1 && g[0].bus === 7 && g[0].controllerId === 'wall');
  ok('a port under a PWM gate names none', busGatesOfMachine(shop, 'planer').length === 0);
}

console.log(`\n${checks - failures}/${checks} checks passed`);
if (failures) process.exitCode = 1;
