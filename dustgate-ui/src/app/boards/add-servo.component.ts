// Add a servo — or replace one — for a gate on a bus board (2026-11-01; docs/mockups/bus-chain.html, "Add a servo").
//
// You pick the gate; the board lists every servo that answers, and any whose number no gate in the shop holds is a
// candidate (bus-servos.ts looseServos) - new or not. Each is turned a little in turn until the person says which one
// moved the gate. A servo another gate has can be taken from it, once the person says so. One still at the factory number (1, topology.js BUS_ID_UNASSIGNED) is then given the next number free in
// the SHOP (shop.js nextBusId) or, replacing, the old servo's; one that already has a number keeps it. The number is written
// into the gate in the layout, so it stays tied wherever the servo is plugged in. Numbers are shown only in developer mode
// (jeff: "obscure the numbering, tie them to a valve").
//
// Only gates already on the shop layout and wired to this board are offered: a gate is drawn before it is driven.
import { Component, OnDestroy, OnInit } from '@angular/core';
import { CommonModule } from '@angular/common';
import { ActivatedRoute, Router } from '@angular/router';
import { Subscription } from 'rxjs';
import { ApiService } from '../services/api.service';
import { ConfirmService } from '../services/confirm';
import { DevModeService } from '../services/dev-mode';
import { failureReason, reportFailure } from '../services/failure';
import type { Topology } from '@topology';
import { nextBusId } from '@shop';
import { setServoNumber, takeServo } from '@shop-edit';
import { configurableSelectorsOf, selectorsOnController, type ConfigurableSelector } from '../gates/selector-types';
import { busNumberOf, looseServos, type UsedServo } from './bus-servos';

/** A servo nobody has numbered (topology.js BUS_ID_UNASSIGNED). */
const BUS_ID_UNASSIGNED = 1;
const GONE = "That servo stopped answering. Check its cable and the board's 12 V supply.";

type Step = 'pick' | 'plug' | 'looking' | 'ask' | 'none' | 'notit' | 'garbled' | 'saving' | 'done' | 'failed';

/** Tie servo `n` to a gate in a layout document (mutated). Its positions are cleared and must be set again: a new servo
 *  sits on the shaft its own way, and a gate that had a PWM servo had angles on a different scale. A bus valve turns a
 *  whole circle, so its range is opened to 359°. */
export function tieServo(gate: ConfigurableSelector, n: number): void {
  if (gate.kind === 'linear') {
    gate.linear = { ...(gate.linear ?? {}), bus: n };
    delete gate.linear.channel;
    return;
  }
  gate.servo = { ...gate.servo, bus: n };
  delete gate.servo.channel;
  if (gate.servo.maxAngle === undefined || gate.servo.maxAngle < 359) gate.servo.maxAngle = 359;
  delete gate.servo.referenceAngle;
  delete gate.servo.centre;   // the old servo's own middle, not this one's
}

import { PageHeaderComponent } from '../page-header.component';
@Component({
  selector: 'app-add-servo',
  standalone: true,
  imports: [CommonModule, PageHeaderComponent],
  styles: [`
    :host { display: block; max-width: 460px; margin: 0 auto; padding: 16px 14px 40px; }
    .back { background: none; border: 0; color: var(--accent); font: inherit; padding: 0; cursor: pointer; margin-bottom: 10px; }
    .head { display: flex; justify-content: space-between; align-items: baseline; gap: 8px; margin-bottom: 10px; }
    .title { font-size: 16px; font-weight: 600; }
    .where { font-size: 12px; color: var(--muted); }
    .steps { display: flex; gap: 5px; margin-bottom: 12px; }
    .steps i { flex: 1; height: 3px; border-radius: 2px; background: var(--border); }
    .steps i.on { background: var(--accent); }
    .card { background: var(--surface); border: 1px solid var(--border); border-radius: 14px; padding: 12px;
            display: flex; flex-direction: column; gap: 10px; }
    .big { font-size: 15px; font-weight: 600; }
    .sub { font-size: 12.5px; color: var(--muted); line-height: 1.5; }
    .gate { display: flex; justify-content: space-between; align-items: center; gap: 10px; text-align: left; width: 100%;
            background: none; border: 0; border-top: 1px solid var(--border); color: inherit; font: inherit; padding: 9px 0; cursor: pointer; }
    .gate .mark { color: var(--accent); }
    .btns { display: flex; flex-wrap: wrap; gap: 8px; }
    .btn { background: #262626; border: 1px solid var(--border); color: var(--text); border-radius: 10px; padding: 10px 12px;
           font: inherit; font-size: 13.5px; cursor: pointer; }
    .btn.primary { background: var(--accent); border-color: var(--accent); color: #1a1200; font-weight: 600; }
    .btn:disabled { opacity: .5; cursor: default; }
    .callout { font-size: 13px; border-radius: 10px; padding: 9px 10px; line-height: 1.5; }
    .callout.ok { background: #12261a; } .callout.warn { background: #2a2209; } .callout.bad { background: #2a1414; }
  `],
  template: `
    <app-page-header [title]="replacing ? 'Replace the ' + (gate?.name || 'gate') + '\\'s servo' : 'Add a servo'"><span class="where">{{ boardName }}</span></app-page-header>
    <div class="steps"><i [class.on]="true"></i><i [class.on]="step !== 'pick'"></i><i [class.on]="step === 'done'"></i></div>

    <div class="card" *ngIf="step === 'pick'">
      <div class="big">Which gate is it for?</div>
      <ng-container *ngIf="candidates.length; else noGates">
        <button type="button" class="gate" *ngFor="let g of candidates" (click)="gate = g" [attr.aria-pressed]="gate === g">
          <span>{{ g.name || g.id }}<br><span class="sub">{{ kindWord(g) }} on this board, no servo yet</span></span>
          <span class="mark">{{ gate === g ? '●' : '○' }}</span>
        </button>
        <p class="sub" *ngIf="gate?.kind === 'linear'">A slider also needs its two endstops plugged into this board's endstop sockets.</p>
        <div class="btns"><button class="btn primary" type="button" [disabled]="!gate" (click)="step = 'plug'">Next</button></div>
      </ng-container>
      <ng-template #noGates>
        <p class="sub">Every gate wired to this board already has a servo. To add another, put the gate on the shop layout
          and wire it to this board first.</p>
        <div class="btns"><button class="btn" type="button" (click)="goLayout()">Open the shop layout</button></div>
      </ng-template>
    </div>

    <div class="card" *ngIf="step === 'plug' || step === 'looking'">
      <div class="big">{{ replacing ? 'Unplug the old servo and plug the new one into its cable' : 'Plug in its servo' }}</div>
      <p class="sub">{{ replacing ? 'Leave every other servo plugged in.' : 'Leave the servos already working where they are. If you have several new ones, plug them in one at a time.' }}</p>
      <div class="btns"><button class="btn primary" type="button" [disabled]="step === 'looking'" (click)="look()">
        {{ step === 'looking' ? 'Looking…' : 'It\\'s plugged in: find it' }}</button></div>
    </div>

    <div class="card" *ngIf="step === 'ask'">
      <div class="big">Did the {{ gate?.name || gate?.id }} just move?</div>
      <p class="sub">{{ taking ? 'The ' + (taking.gate.name || taking.gate.id) + '\\'s servo' : 'A servo that no gate is using' }} turned a little and back.</p>
      <div class="btns">
        <button class="btn primary" type="button" (click)="yes()" [disabled]="turning">Yes, that's its servo</button>
        <button class="btn" type="button" (click)="next()" [disabled]="turning">No{{ queue.length ? ', try the next' : '' }}</button>
        <button class="btn" type="button" (click)="again()" [disabled]="turning">Show me again</button>
      </div>
    </div>

    <div class="card" *ngIf="step === 'none' || step === 'notit' || step === 'garbled' || step === 'failed'">
      <div class="callout bad" *ngIf="step === 'garbled'"><b>Two new servos are plugged in.</b> Only one can be added at a
        time. Unplug all but one and look again.</div>
      <div class="callout warn" *ngIf="step === 'none'"><b>No spare servo answered.</b>
        {{ used.length ? 'Every servo that answered on this board already has a gate.' : 'Nothing on this board answered.' }}
        Check this one is plugged into this board's chain, that the board's 12 V is on, and that the board is pushed fully
        into its servo driver.</div>
      <div class="callout warn" *ngIf="step === 'notit'"><b>That was every spare servo on this board.</b> Check the
        {{ gate?.name || gate?.id }}'s servo is plugged into this board's chain, then look again.</div>
      <ng-container *ngIf="(step === 'none' || step === 'notit') && used.length">
        <p class="sub">Or use one that another gate has now:</p>
        <div class="btns"><button class="btn" type="button" *ngFor="let u of used" (click)="take(u)">The {{ u.gate.name || u.gate.id }}'s servo</button></div>
      </ng-container>
      <div class="callout bad" *ngIf="step === 'failed'">{{ error }}</div>
      <div class="btns"><button class="btn primary" type="button" (click)="look()">Look again</button>
        <button class="btn" type="button" (click)="restart()">Back</button></div>
    </div>

    <div class="card" *ngIf="step === 'saving'"><div class="sub">Tying it to the gate…</div></div>

    <div class="card" *ngIf="step === 'done'">
      <div class="callout ok"><b>Done.</b> It now drives the <b>{{ gate?.name || gate?.id }}</b>, and remembers that if it
        is unplugged.</div>
      <p class="sub">Next, set its positions{{ replacing ? ' again: a different servo sits on its shaft a little differently' : '' }}.</p>
      <div class="dev-box" *ngIf="dev"><span class="dev-tag">Developer</span><span class="sub">It is servo number {{ given }}.</span></div>
      <div class="btns">
        <button class="btn primary" type="button" (click)="setPositions()">Set its positions</button>
        <button class="btn" type="button" *ngIf="!replacing && candidates.length" (click)="restart()">Add another</button>
        <button class="btn" type="button" (click)="back()">Done</button>
      </div>
    </div>
  `,
})
export class AddServoComponent implements OnInit, OnDestroy {
  board = '';
  boardName = '';
  candidates: ConfigurableSelector[] = [];
  gate: ConfigurableSelector | null = null;
  replacing = false;
  step: Step = 'pick';
  given = 0;
  /** The servo being asked about, and the spare ones still to show. */
  shown = 0;
  queue: number[] = [];
  turning = false;
  /** Servos that answered but another gate has, and the one being taken from it. */
  used: UsedServo[] = [];
  taking: UsedServo | null = null;
  error = '';
  dev = false;
  private topo: Topology | null = null;
  private devSub: Subscription | null = null;

  constructor(private api: ApiService, private route: ActivatedRoute, private router: Router, private devMode: DevModeService, private confirm: ConfirmService) {}

  async ngOnInit(): Promise<void> {
    this.board = this.route.snapshot.paramMap.get('board') ?? '';
    const q = this.route.snapshot.queryParamMap;
    this.replacing = q.get('replace') === '1';
    this.devMode.load();
    this.devSub = this.devMode.on$.subscribe((on) => { this.dev = on; });
    try { this.topo = await this.api.getTopology(); } catch { this.topo = null; }
    try { const n = (await this.api.getNodes()).find((x) => x.id === this.board); this.boardName = n?.name || this.board; }
    catch { this.boardName = this.board; }
    this.loadCandidates();
    const want = q.get('gate');
    const g = want && this.topo ? selectorsOnController(this.topo, this.board).find((s) => s.id === want) : undefined;
    if (g) { this.gate = g; this.step = 'plug'; }
  }
  ngOnDestroy(): void { this.devSub?.unsubscribe(); }

  private loadCandidates(): void {
    this.candidates = this.topo ? selectorsOnController(this.topo, this.board).filter((s) => busNumberOf(s) === undefined) : [];
  }
  kindWord(g: ConfigurableSelector): string {
    return g.kind === 'linear' ? 'Slider' : g.kind === 'servoManifold' ? 'Manifold' : 'Ball valve';
  }

  /** Every servo that answers and no gate holds, shown one at a time. */
  async look(): Promise<void> {
    if (!this.gate) return;
    this.step = 'looking'; this.error = '';
    try {
      this.topo = await this.api.getTopology();
      const ids = await this.scan();
      const old = this.replacing ? busNumberOf(this.gate) : undefined;
      if (old !== undefined && ids.includes(old)) throw new Error('The old servo is still plugged in. Unplug it, then look again.');
      const { loose, used } = looseServos(ids, configurableSelectorsOf(this.topo), this.gate.id);
      this.used = used; this.taking = null;
      this.queue = loose;
      if (!loose.length) { this.step = 'none'; return; }
      await this.next();
    } catch (e) { this.fail(e); }
  }
  private async scan(): Promise<number[]> {
    const r = await this.api.servoOp(this.board, 'scan');
    if (!r.ok) throw new Error(r.err || 'The board could not look for servos.');
    return r.ids ?? [];
  }
  private fail(e: unknown): void {
    this.error = reportFailure('Add a servo', e, failureReason(e));
    this.step = 'failed';
  }
  /** Use a servo another gate has. That gate is left with none, so it is asked first. */
  async take(u: UsedServo): Promise<void> {
    const from = u.gate.name || u.gate.id, to = this.gate?.name || this.gate?.id;
    if (!await this.confirm.ask({ title: `Take the ${from}'s servo?`, verb: 'Take it', danger: true,
      body: `The ${to} gets it. The ${from} won't open or close until you give it another servo.` })) return;
    this.taking = u; this.queue = []; this.shown = u.bus;
    this.step = 'looking';
    await this.again();
  }
  async next(): Promise<void> {
    this.taking = null;
    const n = this.queue.shift();
    if (n === undefined) { this.step = 'notit'; return; }
    this.shown = n;
    await this.again();
  }
  /** Turn the servo being asked about. `find` is how the one at the factory number is turned, and it hears two at once. */
  async again(): Promise<void> {
    this.turning = true;
    try {
      if (this.shown === BUS_ID_UNASSIGNED) {
        const r = await this.api.servoOp(this.board, 'find');
        if (r.found === 'garbled') { this.step = 'garbled'; return; }
        if (!r.ok || r.found !== 'one') throw new Error(r.err || GONE);
      } else {
        const r = await this.api.servoOp(this.board, 'wiggle', { bus: this.shown });
        if (!r.ok) throw new Error(GONE);
      }
      this.step = 'ask';
    } catch (e) { this.fail(e); } finally { this.turning = false; }
  }
  async yes(): Promise<void> {
    if (!this.gate) return;
    this.step = 'saving';
    try {
      const fresh = this.shown === BUS_ID_UNASSIGNED;
      const n = fresh ? await this.giveNumber() : this.shown;
      // Write it into the layout as read NOW, so whatever else changed since is kept.
      const doc = JSON.parse(JSON.stringify(await this.api.getTopology())) as Topology;
      const g = selectorsOnController(doc, this.board).find((s) => s.id === this.gate!.id);
      if (!g) throw new Error('That gate is no longer on this board.');
      // A servo that already had a number may be this gate's own, found again: any positions it has still hold.
      if (this.taking || this.replacing) takeServo(doc, g.id, n);
      if (fresh || this.replacing || this.taking) tieServo(g, n); else setServoNumber(doc, g.id, n);
      await this.api.putTopology(doc);
      this.topo = doc;
      this.gate = g;
      this.given = n;
      this.loadCandidates();
      this.step = 'done';
    } catch (e) { this.fail(e); }
  }
  /** The next number free in the shop and on this board or, replacing, the old servo's. */
  private async giveNumber(): Promise<number> {
    const old = this.replacing ? busNumberOf(this.gate!) : undefined;
    const n = old ?? nextBusId(this.topo as unknown as Parameters<typeof nextBusId>[0], await this.scan());
    if (n === null) throw new Error('This shop has used every servo number.');
    const r = await this.api.servoOp(this.board, 'assign', { to: n });
    // The servo can take its number and the reply that says so go missing, so look before calling it a failure.
    if (!r.ok && !(await this.scan()).includes(n)) throw new Error(r.err || 'The servo did not take its number.');
    return n;
  }
  restart(): void {
    this.error = '';
    if (this.replacing) { this.step = 'plug'; return; }
    this.gate = null; this.step = 'pick';
  }
  setPositions(): void { void this.router.navigate(['/gates'], { queryParams: { gate: this.gate?.id } }); }
  goLayout(): void { void this.router.navigate(['/build']); }
  back(): void { void this.router.navigate(['/boards']); }
}
