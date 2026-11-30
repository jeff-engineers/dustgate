/**
 * Where the app goes, in one list (review §3.3, 2026-11-30). Live's nav, the canvas ⋯ menu and Settings all offer
 * these, in this order, with these words — they used to offer different sets (Live had no Plugs, the canvas no Tools,
 * Settings almost nothing).
 */
export interface Destination { path: string; label: string; /** One line of what you go there for. */ hint: string }

export const DESTINATIONS: readonly Destination[] = [
  { path: '/shop', label: 'The shop', hint: 'What is running; switch a tool or the collector on by hand' },
  { path: '/build', label: 'Shop layout', hint: 'Lay out the collector, ducts, gates and tools' },
  { path: '/tools', label: 'Tools', hint: 'Which plug or clamp tells DustGate each tool is running' },
  { path: '/gates', label: 'Gates', hint: 'Set and test each gate\'s positions' },
  { path: '/boards', label: 'Boards', hint: 'Pair, update and check the boards and their servos' },
  { path: '/plugs', label: 'Plugs', hint: 'Find smart plugs and pair them to tools' },
  { path: '/settings', label: 'Settings', hint: 'Shop-wide settings, and starting over' },
];
