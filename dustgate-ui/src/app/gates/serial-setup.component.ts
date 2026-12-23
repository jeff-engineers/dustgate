// Setting up a gate on a SERIAL servo (docs/mockups/archived/servo-dial.html, D-89). PWM gates keep servo-calibration.component.ts.
//
// Two steps, one question each. LINE UP: does the real pointer look like the picture? The app cannot see the gate, so no
// moving pointer is drawn until the person says it matches. CHECK: does it go to the right place? The other positions
// come from the gate's shape (serial-setup.ts), and each can be nudged.
//
// The servo cannot cross the ends of its turn, so it is told that where it stands is the middle before the first nudge
// (room for half a turn either way, from wherever it was) and again when the pointer matches. From then until Save the
// layout holds the old middle, and the board refuses to move the gate for a tool rather than send it somewhere wrong.
import { Component, EventEmitter, Input, OnInit, Output, inject } from '@angular/core';
import { CommonModule } from '@angular/common';
import type { Topology } from '@topology';
import { ApiService, type BusServoState } from '../services/api.service';
import { failureReason, reportFailure } from '../services/failure';
import { gateName, type ShopDoc } from '../services/shop-doc';
import { POINTER, SHAPES } from './gate-shapes';
import { LINED_UP_DEG, TURN_MAX_DEG, isLinedUp, positionsFromShape, sideOf, withMiddle } from './serial-setup';
import { ServoSelector, ServoState, absoluteAngles, applyAbsoluteAngles, positionLabels } from './selector-types';

const BIG_DEG = 15;
const SMALL_DEG = 2;
/** How fast the picture's pointer turns: BusBank kMoveSpeed (600 counts/s), so it arrives about when the gate does. */
const DEG_PER_S = 52;
/** Within this of where it was sent is there. Wider than the board's own arrival window (kArriveCounts, 2.6°). */
const ARRIVED_DEG = 4;

interface Sign { x: number; y: number; w: number; text: string; here: boolean }

@Component({
  selector: 'app-serial-setup',
  standalone: true,
  imports: [CommonModule],
  styles: [`
    :host { display: block; }
    .card { background: var(--surface); border: 1px solid var(--border); border-radius: 16px; padding: 18px 16px;
            display: flex; flex-direction: column; gap: 10px; align-items: center; }
    .stepno { font-size: 12.5px; color: var(--accent); font-weight: 600; margin: 0; }
    h3 { margin: 0; font-size: 19px; font-weight: 600; text-align: center; }
    .sub { margin: 0; color: var(--muted); font-size: 13.5px; line-height: 1.5; text-align: center; max-width: 36ch; }
    svg.dial { width: 341px; max-width: 100%; height: auto; display: block; }
    .far path { fill: #191919; }
    .shell path { fill: #242424; stroke: #4a4a46; stroke-width: 0.9; }
    .bracket { fill: none; stroke: #5c5c57; stroke-width: 0.9; }
    .bracket.solid { fill: #2b2b2a; stroke: #6d6d68; }
    .servo { fill: #0e0e0e; fill-opacity: 0.6; stroke: #8f8f8a; stroke-width: 0.9; }
    .pointer { fill: var(--accent); transition-property: transform; transition-timing-function: linear; }
    .ghost { fill: var(--accent); fill-opacity: 0.18; stroke: var(--accent); stroke-width: 1.4; stroke-dasharray: 4 2.6; }
    .compass path { fill: none; stroke: #6fb3d9; stroke-width: 1.6; stroke-linecap: round; stroke-linejoin: round; }
    .compass text { fill: #a9a9a4; font-size: 5.4px; }
    .lab { fill: #d2d2cd; font-size: 9px; text-anchor: middle; }
    .sign rect { fill: #111; stroke: #6d6d68; stroke-width: 0.8; }
    .sign text { fill: var(--text); font-size: 8.6px; text-anchor: middle; }
    .sign.here rect { fill: var(--success); stroke: var(--success); }
    .sign.here text { fill: #06210f; font-weight: 600; }
    .air { fill: none; stroke: #2f6f96; stroke-width: 72; stroke-linejoin: round; }
    .airtip { fill: none; stroke: #cfe8f6; stroke-width: 3.2; stroke-linecap: round; stroke-linejoin: round; }

    button { font: inherit; color: var(--text); background: var(--bg); border: 1px solid var(--border); border-radius: 12px; }
    button:disabled { opacity: 0.45; }
    .link { background: none; border: 0; color: var(--muted); font-size: 13.5px; text-decoration: underline;
            text-underline-offset: 3px; padding: 10px; min-height: 44px; }
    .turns { align-self: stretch; display: grid; grid-template-columns: repeat(4, 1fr); gap: 8px; }
    .turns button { height: 64px; padding: 0; display: grid; place-items: center; }
    .turns path { fill: none; stroke: var(--text); stroke-width: 3; stroke-linecap: round; stroke-linejoin: round; }
    .pos { align-self: stretch; display: flex; flex-direction: column; gap: 8px; }
    .pos button { min-height: 50px; padding: 9px 14px; font-size: 14px; text-align: left; display: flex; gap: 10px;
                  justify-content: space-between; align-items: center; }
    .pos button.at { border-color: var(--success); }
    .pos .st { color: var(--muted); font-size: 12.5px; white-space: nowrap; }
    .pos button.at .st { color: var(--success); }
    .actions { align-self: stretch; display: flex; gap: 8px; }
    .actions button { flex: 1; min-height: 50px; font-size: 14px; }
    .actions .primary { background: var(--accent); border-color: var(--accent); color: #1a1200; font-weight: 600; }
    .err { margin: 0; color: var(--danger); font-size: 13px; line-height: 1.5; }
    @media (prefers-reduced-motion: reduce) { .pointer { transition: none !important; } }
  `],
  template: `
    <ng-template #turns>
      <div class="turns">
        <button type="button" *ngFor="let t of arrows" (click)="turn(t.deg)" [attr.aria-label]="t.label" [title]="t.label">
          <svg width="46" height="46" viewBox="-23 -23 46 46" aria-hidden="true">
            <g [attr.transform]="t.deg < 0 ? 'scale(-1 1)' : null"><path [attr.d]="t.arc"/><path [attr.d]="t.tip"/></g>
          </svg>
        </button>
      </div>
    </ng-template>

    <div class="card" *ngIf="!hasServo">
      <h3>{{ name }}</h3>
      <p class="sub">This gate has no servo yet. Open Boards, choose its board, and add the gate's servo. Then come back here.</p>
    </div>

    <div class="card" *ngIf="hasServo && step === 'line'">
      <p class="stepno">Step 1 of 2: line it up</p>
      <p class="sub">Look at your gate from behind its servo. Tap the arrows until its pointer looks like this.</p>
      <svg class="dial" viewBox="-64 -64 128 128" role="img"
           aria-label="The servo in its bracket, with an outline where the pointer should be: straight at the collector">
        <g [attr.transform]="'rotate(' + turned + ')'">
          <g class="far"><path *ngFor="let d of outline" [attr.d]="d"/></g>
          <path class="bracket solid" [attr.d]="shape.bracket"/><path class="servo" [attr.d]="shape.servo"/>
          <path class="ghost" [attr.d]="pointer"/>
        </g>
        <g class="compass"><path [attr.transform]="'translate(-57 -56) rotate(' + turned + ')'" d="M0,5 V-4 M-3,-1 L0,-4.5 L3,-1"/>
          <text x="-50" y="-54">To collector</text></g>
      </svg>
      <button type="button" class="link" (click)="turnPicture()">My gate is mounted sideways: turn the picture</button>
      <ng-container *ngTemplateOutlet="turns"></ng-container>
      <p class="err" *ngIf="error" role="alert">{{ error }}</p>
      <div class="actions"><button type="button" class="primary" (click)="matches()" [disabled]="moving">{{ moving ? 'Turning…' : 'It matches' }}</button></div>
    </div>

    <div class="card" *ngIf="hasServo && step === 'check'">
      <p class="stepno">Step 2 of 2: check it</p>
      <p class="sub">Tap each position and watch your gate go there. If it stops a little off, nudge it.</p>
      <svg class="dial" viewBox="-112 -112 224 224" role="img" [attr.aria-label]="'The gate' + (here ? ', ' + word(here) : '')">
        <defs><clipPath id="serial-setup-gate"><path *ngFor="let d of outline" [attr.d]="d"/></clipPath></defs>
        <g [attr.transform]="'rotate(' + turned + ')'">
          <g class="shell"><path *ngFor="let d of outline" [attr.d]="d"/></g>
          <ng-container *ngIf="air as d">
            <g clip-path="url(#serial-setup-gate)"><path class="air" [attr.d]="d"/></g><path class="airtip" d="M-9,-78 L0,-88 L9,-78"/>
          </ng-container>
          <path class="bracket" [attr.d]="shape.bracket"/>
          <path class="pointer" *ngIf="angle !== null" [attr.d]="pointer" [style.transform]="'rotate(' + (angle - linedUp) + 'deg)'"
                [style.transition-duration.s]="sweepS"/>
          <path class="servo" [attr.d]="shape.servo"/>
        </g>
        <text class="lab" *ngFor="let l of ductNames" [attr.x]="l.x" [attr.y]="l.y">{{ l.text }}</text>
        <g class="sign" *ngFor="let s of signs" [class.here]="s.here" [attr.transform]="'translate(' + s.x + ' ' + s.y + ')'">
          <rect [attr.x]="-s.w / 2" y="-7" [attr.width]="s.w" height="14" rx="7"/><text dy="3">{{ s.text }}</text>
        </g>
      </svg>
      <div class="pos">
        <button type="button" *ngFor="let s of sel.states" [class.at]="chosen === s" (click)="goTo(s)">
          <span>{{ longWord(s) }}</span><span class="st">{{ chosen !== s ? 'Go there' : moving ? 'Moving' : error ? 'Try again' : 'Here' }}</span>
        </button>
      </div>
      <ng-container *ngIf="chosen"><ng-container *ngTemplateOutlet="turns"></ng-container></ng-container>
      <p class="err" *ngIf="error" role="alert">{{ error }}</p>
      <div class="actions">
        <button type="button" (click)="lineUpAgain()" [disabled]="moving">Line it up again</button>
        <button type="button" class="primary" (click)="save()" [disabled]="moving">Save</button>
      </div>
    </div>
  `,
})
export class SerialSetupComponent implements OnInit {
  @Input({ required: true }) sel!: ServoSelector;
  @Input({ required: true }) topo!: Topology;
  /** Emits a COPY of the gate, with its positions and the middle its servo kept. */
  @Output() saved = new EventEmitter<ServoSelector>();

  private readonly api = inject(ApiService);

  step: 'line' | 'check' = 'line';
  readonly pointer = POINTER;
  readonly linedUp = LINED_UP_DEG;
  readonly arrows = [
    { deg: -BIG_DEG, label: 'Turn left a lot', ...arrow(16) }, { deg: -SMALL_DEG, label: 'Turn left a little', ...arrow(8) },
    { deg: SMALL_DEG, label: 'Turn right a little', ...arrow(8) }, { deg: BIG_DEG, label: 'Turn right a lot', ...arrow(16) },
  ];
  name = '';
  /** How far the picture is turned, for a gate mounted sideways. */
  turned = 0;
  /** Where the servo was last sent. Null = not known yet, so no pointer is drawn. */
  angle: number | null = null;
  sweepS = 0;
  moving = false;
  error = '';
  chosen: ServoState | null = null;
  private positions = new Map<string, number>();
  private labels = new Map<string, string>();
  private centre: number | null = null;
  /** Taps not sent yet. One move at a time, as in servo-calibration: a tap made mid-move adds to where it goes next. */
  private nudge = 0;
  private target: number | null = null;

  get hasServo(): boolean { return this.sel.servo?.bus !== undefined; }
  get shape() { return SHAPES[this.sel.kind]; }
  get outline(): string[] { return [...this.shape.ports, this.shape.case]; }

  ngOnInit(): void {
    this.labels = positionLabels(this.topo, this.sel);
    this.name = this.sel.name || gateName(this.topo as unknown as ShopDoc, this.sel as never);
    if (!isLinedUp(this.sel)) return;
    this.step = 'check';
    this.centre = this.sel.servo.centre ?? null;
    this.positions = absoluteAngles(this.sel);
    // The board reports where its servos are; until it has, the picture draws no pointer rather than guess one.
    void this.reported().then((at) => {
      if (this.angle === null && at?.ok && typeof at.deg === 'number') this.angle = at.deg;
    }).catch((e) => reportFailure('Gate setup · where the servo is', e, '(no pointer drawn yet)'));
  }

  // ── what the picture says ─────────────────────────────────────────────────
  /** The tool a position opens to, or which side it is when nothing is on that port yet. */
  word(s: ServoState): string {
    if (s.isClosed) return 'Closed';
    if (this.sel.kind === 'servoGate') return 'Open';
    const tool = this.labels.get(s.id);
    return tool && tool !== 'capped' ? tool : sideOf(this.sel, s) === 'left' ? 'Left side' : 'Right side';
  }
  longWord(s: ServoState): string {
    if (s.isClosed) return 'Closed';
    const to = this.sel.kind === 'servoGate' ? this.labels.get(s.id) : this.word(s);
    return to && to !== 'capped' ? `Open to ${to}` : 'Open';
  }
  /** The position the gate is standing at, once it has got there. */
  get here(): ServoState | null {
    if (this.moving || this.angle === null) return null;
    return this.sel.states.find((s) => Math.abs((this.positions.get(s.id) ?? -99) - (this.angle as number)) < 2) ?? null;
  }
  get air(): string | null {
    const s = this.here;
    if (!s || s.isClosed) return null;
    if (this.sel.kind === 'servoGate') return 'M0,125 V-125';
    const x = sideOf(this.sel, s) === 'left' ? -1 : 1;
    return `M${92 * x},125 L${30 * x},41 Q0,0 0,-50 V-125`;
  }
  /** Duct names stay level and inside the picture however it is turned; sideways, Collector sits above the arrow. */
  get ductNames(): { x: number; y: number; text: string }[] {
    const open = this.sel.states.filter((s) => !s.isClosed);
    const ducts: [string, number, number][] = [['Collector', 0, -101], ...open.map((s): [string, number, number] =>
      this.sel.kind === 'servoGate' ? [this.labels.get(s.id) || '', 0, 101] : [this.word(s), sideOf(this.sel, s) === 'left' ? -66 : 66, 90])];
    return ducts.map(([full, x, y], i) => {
      const text = short(full, this.sel.kind === 'servoGate' ? 26 : 18);
      const c = Math.round(Math.cos(this.turned * Math.PI / 180)), n = Math.round(Math.sin(this.turned * Math.PI / 180));
      const sx = x * c - y * n, sy = x * n + y * c, room = 109 - text.length * 2.5;
      return { text, x: Math.max(-room, Math.min(room, sx)), y: sy + (i === 0 && sx ? -17 : 3) };
    });
  }
  get signs(): Sign[] {
    const here = this.here;
    return this.sel.states.map((s) => {
      const text = short(this.word(s), 14), w = text.length * 4.6 + 9;
      const a = ((this.positions.get(s.id) ?? LINED_UP_DEG) - LINED_UP_DEG + this.turned) * Math.PI / 180;
      const far = 43 + (w / 2 - 7) * Math.abs(Math.sin(a));
      return { text, w, x: far * Math.sin(a), y: -far * Math.cos(a), here: here === s };
    });
  }
  turnPicture(): void { this.turned = (this.turned + 90) % 360; }

  // ── what the person does ──────────────────────────────────────────────────
  turn(deg: number): void {
    if (this.step === 'line') this.nudge += deg;
    else if (this.chosen) {
      const to = clamp((this.positions.get(this.chosen.id) ?? LINED_UP_DEG) + deg);
      this.positions.set(this.chosen.id, to);
      this.target = to;
    }
    void this.run(async () => this.moves());
  }
  goTo(s: ServoState): void {
    this.chosen = s;
    this.target = this.positions.get(s.id) ?? null;
    void this.run(async () => this.moves());
  }
  matches(): void {
    void this.run(async () => {
      await this.setMiddle();
      this.positions = positionsFromShape(this.sel);
      this.chosen = null;
      this.step = 'check';
    });
  }
  lineUpAgain(): void { this.step = 'line'; this.chosen = null; this.error = ''; this.centre = null; this.angle = null; }

  save(): void {
    if (this.centre === null) return;
    const res = applyAbsoluteAngles(withMiddle(this.sel, this.centre), this.positions);
    if (!res.ok || !res.selector) {
      this.error = "These positions can't be saved. Line the gate up again and try once more.";
      reportFailure('Gate setup · save', new Error(res.error ?? 'no reason given'), this.error);
      return;
    }
    this.saved.emit(res.selector);
  }

  // ── the servo ─────────────────────────────────────────────────────────────
  private async run(work: () => Promise<void>): Promise<void> {
    if (this.moving) return;   // what is under way picks up the new target
    this.moving = true; this.error = '';
    try { await work(); }
    catch (e) {
      this.nudge = 0; this.target = null;
      const why = failureReason(e).replace(/\.$/, '');
      this.error = `${why.charAt(0).toUpperCase()}${why.slice(1)}. Tap again to retry.`;
      reportFailure('Gate setup · move', e, this.error);
    } finally { this.moving = false; }
  }
  private async moves(): Promise<void> {
    while (this.nudge || this.target !== null) {
      let to = this.target;
      this.target = null;
      if (to === null) {
        // Lining up: turn from wherever it stands. With no middle set yet, or none left on this side, set it here first.
        const want = this.angle === null ? null : this.angle + this.nudge;
        if (want === null || want < 0 || want > TURN_MAX_DEG) await this.setMiddle();
        to = clamp((this.angle ?? LINED_UP_DEG) + this.nudge);
        this.nudge = 0;
      }
      await this.api.jogGate(this.sel, to);
      this.sweepS = this.angle === null ? 0 : Math.abs(to - this.angle) / DEG_PER_S;
      this.angle = to;
      await this.landed();
      await this.arrived(to);
    }
  }
  private async setMiddle(): Promise<void> {
    const r = await this.api.servoOp(this.sel.controllerId, 'centre', { bus: this.sel.servo.bus });
    if (!r.ok || typeof r.centre !== 'number') throw new Error(r.err || 'the board did not say what its servo kept');
    this.centre = r.centre;
    this.sweepS = 0;
    this.angle = LINED_UP_DEG;
  }
  private async landed(): Promise<void> {
    const pause = (ms: number) => new Promise((ok) => setTimeout(ok, ms));
    for (let i = 0; i < 60; i++) { await pause(i ? 150 : 100); if (!(await this.api.gateMoving())) return; }
  }
  /** This servo as its board last reported it. Undefined when there is no such report (the demo). */
  private async reported(): Promise<BusServoState | undefined> {
    return (await this.api.getNodes()).find((n) => n.id === this.sel.controllerId)?.bus?.find((b) => b.id === this.sel.servo.bus);
  }
  /** "Stopped moving" is not "got there": a jammed valve or a pulled plug ends a setup move too. The board reports where
   *  the servo really is as each move ends, so ask that before the page says Here. */
  private async arrived(to: number): Promise<void> {
    let at: BusServoState | undefined;
    // A servo that missed one read stays "not answering" until the board's next report, 10 s on: wait for that one too.
    for (let i = 0; i < (at && !at.ok ? 48 : 8); i++) {
      at = await this.reported();
      if (!at || (at.ok && typeof at.deg === 'number' && Math.abs(at.deg - to) <= ARRIVED_DEG)) return;
      await new Promise((ok) => setTimeout(ok, 250));
    }
    if (at?.ok && typeof at.deg === 'number') {
      this.angle = at.deg;
      throw new Error('it stopped before it got there. Check that nothing is blocking the valve');
    }
    this.angle = null;
    throw new Error("its servo isn't answering. Check its cable and the board's 12 V supply");
  }
}

function clamp(deg: number): number { return Math.min(TURN_MAX_DEG, Math.max(0, deg)); }
function short(s: string, n: number): string { return s.length > n ? `${s.slice(0, n - 1).trimEnd()}…` : s; }

/** One turning arrow, clockwise, `r` across: large for a big turn, small for a nudge. Left is the same one mirrored. */
function arrow(r: number): { arc: string; tip: string } {
  const at = (deg: number) => [r * Math.sin(deg * Math.PI / 180), -r * Math.cos(deg * Math.PI / 180)];
  const [x0, y0] = at(-135), [x, y] = at(105), h = r > 12 ? 7 : 5.5;
  return { arc: `M${x0},${y0} A${r},${r} 0 1 1 ${x},${y}`, tip: `M${x - h},${y - h * 0.75} L${x},${y + 1} L${x + h * 0.75},${y - h}` };
}
