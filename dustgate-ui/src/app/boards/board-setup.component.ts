import { Component, OnDestroy, OnInit } from '@angular/core';
import { QuietPoll } from '../services/failure';
import { ConfirmService } from '../services/confirm';
import { failureReason, reportFailure } from '../services/failure';
import { CommonModule } from '@angular/common';
import { FormsModule } from '@angular/forms';
import { Router } from '@angular/router';
import { Subscription } from 'rxjs';
import { ApiService, DiscoveredNode, NodeLinkState, SenseReport, clampsOn } from '../services/api.service';
import type { Topology } from '@topology';
import { systemsOf } from '@shop';
import { bareHost } from '@device-model';
import { clampUsers, gateName, machineOfPort, type ShopDoc } from '../services/shop-doc';
import { isOptionalBoard } from '@shop';
import { MAX_BUS_SERVOS_PER_HOST } from '@topology';
import { DevModeService } from '../services/dev-mode';
import { busServoLines, type BusServoLine } from './bus-servos';
import {
  type Drives, DEFAULT_DRIVES, applyDrivesCache, boardRoomText, drivesFromCaps, drivesFromHasLinear, resolveDrives,
  unpairBody,
  boardUses,
  boardInUse,
} from './board-drives';
import {
  Controller, SERVO_CHANNELS_PER_BOARD,
  controllersOf, selectorsOnController,
} from '../gates/selector-types';

// ── Board setup pass ─────────────────────────────────────────────────────────
// A shop bigger than one board's worth of gates needs somewhere to say "there's
// another ESP32 on the back wall". This is that place — the first surface in the
// app that can ADD a controller; until now `controllers[]` was a hardcoded
// single primary and the per-gate board picker had exactly one option.
//
// STANDS ALONE. This screen needs no topology and never creates one: pairing
// lives on the device (control/NodeRegistry.h, NVS), including each board's
// friendly name. Set up every board before drawing a duct, or draw first and add
// boards later — neither order is privileged, and a layout wipe doesn't cost you
// your boards. The layout's `controllers[]` is kept in step when a layout exists,
// but it is a consequence of pairing, never a prerequisite for it.
//
// TWO-STEP BY DESIGN — discovery only POPULATES this list; adding a board writes
// an explicit `link.host` into the topology. A board is never adopted just
// because it answered an mDNS sweep: a spare on the bench, or a neighbour's
// system on the same LAN, would otherwise wander into a live layout. The mDNS
// hostname (not the IP) is what gets saved, so DHCP moving a board doesn't break
// the binding.

/** A board as this screen sees it. Built from the device's PAIRING list, not from
 *  the topology — `gates` is the only field a layout contributes, and it's 0 when
 *  there isn't one. */
interface BoardRow {
  id: string;                   // controllerId: 'primary', or the node's host
  name: string;
  host: string;
  board: string;
  primary: boolean;
  link: NodeLinkState | null;   // null for the primary (it's local) or before the first poll
  gates: number;
  /** What the board is FLASHED to drive. Not a preference — the PWM bank and the
   *  serial bus use the same pads, so a board is one or the other from the
   *  moment it is flashed (`dev.sh flash --slider`). This screen is where you
   *  tell the app which one you flashed. */
  drives: Drives;
}

@Component({
  selector: 'app-board-setup',
  standalone: true,
  imports: [CommonModule, FormsModule],
  styles: [`
    :host { display: block; max-width: 460px; margin: 0 auto; padding: 16px 14px 40px; }
    .head { display: flex; align-items: center; justify-content: space-between; margin-bottom: 16px; }
    .head .step { font-size: 12.5px; color: var(--muted); }

    /* A clamp's live line. Muted by default because "idle" is the resting state
       of a healthy shop; it earns colour only when it is reporting current, or
       when it is silent and should not be. */
    .clamp { display: flex; align-items: baseline; gap: 6px; margin-top: 3px;
             font-size: 12px; color: var(--muted); line-height: 1.35; }
    .clamp .cdot { width: 6px; height: 6px; border-radius: 50%; flex: none;
                   background: var(--muted); opacity: .55; transform: translateY(-1px); }
    .clamp.on { color: var(--text); }
    .clamp.on .cdot { background: #3fb950; opacity: 1; }
    .clamp.warn { color: var(--warn, #d29922); }
    .clamp.warn .cdot { background: var(--warn, #d29922); opacity: 1; }

    /* The network name. It used to be captioned in the board rail above the
       canvas; the rail is gone, and this is the screen where the answer to
       "same WiFi as what?" actually matters. */
    .net { display: flex; align-items: center; gap: 7px; margin: -8px 0 16px 2px;
           font-size: 12.5px; color: var(--muted); }
    .net svg { width: 14px; height: 14px; flex: none; }
    .binfull { display: flex; gap: 8px; align-items: baseline; margin: 0 0 14px; padding: 10px 12px;
               border-radius: 10px; font-size: 13px; color: var(--text);
               background: color-mix(in srgb, var(--danger) 12%, transparent);
               border: 1px solid color-mix(in srgb, var(--danger) 45%, transparent); }
    .binfull .cdot { width: 8px; height: 8px; border-radius: 50%; flex: none; background: var(--danger);
                     animation: binblink 0.5s steps(1) infinite; }
    @keyframes binblink { 50% { opacity: 0; } }
    @media (prefers-reduced-motion: reduce) { .binfull .cdot { animation: none; } }
    .net b { color: var(--text); font-weight: 600; }

    /* A bus board's servos (2026-11-01): full width under the board's own line. */
    .bus { flex: 1 1 100%; display: flex; flex-direction: column; gap: 2px; padding: 2px 0 6px; }
    .svo { display: grid; grid-template-columns: 30px 1fr 78px; gap: 8px; align-items: center; text-align: left;
           background: none; border: 0; border-top: 1px solid var(--border); color: inherit; font: inherit;
           padding: 7px 0; cursor: pointer; width: 100%; }
    .svo .sid { font-family: ui-monospace, Menlo, monospace; font-size: 12px; color: var(--dev); }
    .svo .sdot { width: 7px; height: 7px; border-radius: 50%; background: var(--muted); margin-left: 8px; }
    .svo .sdot.on { background: var(--success); } .svo .sdot.warn { background: var(--danger); }
    .svo .what { min-width: 0; display: flex; flex-direction: column; }
    .svo .sname { font-size: 13px; }
    .meter { display: flex; flex-direction: column; gap: 3px; grid-column: 3; }
    .meter .track { position: relative; height: 6px; border-radius: 3px; background: #262626; overflow: visible; }
    .meter .fill { position: absolute; inset: 0 auto 0 0; background: var(--success); border-radius: 3px; max-width: 100%; }
    .meter .usual { position: absolute; top: -2px; bottom: -2px; width: 2px; background: var(--text); opacity: .6; }
    .meter .lbl { font-size: 10.5px; color: var(--muted); text-align: right; font-variant-numeric: tabular-nums; }
    .add-servo { align-self: flex-start; margin-top: 6px; }
    .dev-box.link { flex: 1 1 100%; margin-bottom: 8px; }
    .card { background: var(--surface); border: 1px solid var(--border); border-radius: 16px; padding: 6px 16px; margin-bottom: 14px; }
    .sec-title { font-size: 12.5px; color: var(--muted); margin: 0 0 6px 2px; }

    /* Wraps to two lines on a narrow phone rather than crushing the subtitle into
       a one-word column — a board name plus two buttons doesn't fit at 375px. */
    .row { display: flex; flex-wrap: wrap; align-items: center; gap: 8px 10px;
           padding: 12px 0; border-bottom: 1px solid var(--border); }
    .row:last-child { border-bottom: none; }
    .info { flex: 1 1 190px; min-width: 0; }
    .actions { display: flex; gap: 8px; margin-left: auto; flex-shrink: 0; }
    .nm { font-size: 14px; display: flex; align-items: center; gap: 7px; flex-wrap: wrap; }
    .sub { font-size: 11.5px; color: var(--muted); margin-top: 2px; line-height: 1.45; }

    .dot { width: 8px; height: 8px; border-radius: 50%; background: var(--muted); flex-shrink: 0; }
    .dot.on  { background: var(--success); }
    .dot.off { background: var(--danger); }

    .badge { font-size: 11.5px; padding: 3px 10px; border-radius: 20px; flex-shrink: 0; }
    .badge.ok   { color: var(--success); background: rgba(60,190,110,0.12); }
    .badge.warn { color: var(--danger);  background: rgba(220,70,70,0.12); }
    .badge.idle { color: var(--muted);   background: var(--border); }

    button.act { border-radius: 8px; padding: 7px 12px; font-size: 12.5px; flex-shrink: 0;
                 background: var(--bg); border: 1px solid var(--border); color: var(--text); }
    button.act.add { background: var(--accent); border: none; color: #1a1200; font-weight: 600; }
    /* Deliberately NOT the accent fill "Add" gets. Taking a board off another
       shop is a real consequence, so it reads as the secondary action it is —
       outlined, in the warning colour, never the thing your thumb lands on by
       default. */
    button.act.take { border-color: var(--danger); color: var(--danger); background: transparent; }
    button.act:disabled { opacity: 0.45; }

    /* Sits under the board's own line, in the row, so the claim travels with the
       board it describes rather than becoming a legend somewhere else. */
    .claimed { font-size: 12px; color: var(--danger); line-height: 1.5; margin-top: 4px; }
    .claimed b { font-weight: 600; }

    input.rename { background: var(--bg); border: 1px solid var(--border); color: var(--text);
                   border-radius: 8px; padding: 7px 9px; font-size: 13.5px; width: 100%; }

    .scan-btn { width: 100%; border-radius: 8px; padding: 11px 14px; font-size: 13.5px; margin-top: 4px;
                background: var(--bg); border: 1px solid var(--border); color: var(--text); }
    .scan-btn:disabled { opacity: 0.6; }
    .hint  { font-size: 12px; color: var(--muted); line-height: 1.6; margin: 0 0 10px; }
    .empty { text-align: center; color: var(--muted); font-size: 13px; padding: 18px 10px; line-height: 1.6; }
    .err   { font-size: 12.5px; color: var(--danger); margin-top: 12px; }
    .note  { font-size: 12px; color: var(--muted); margin-top: 10px; line-height: 1.55; }

    .update-all { display: flex; align-items: center; gap: 10px; margin: 0 0 10px; padding: 10px 12px;
                  border: 1px solid var(--border); border-radius: var(--radius); background: var(--surface); font-size: 13px; }
    .update-all .ua-text { flex: 1; min-width: 0; }

    .nav { display: flex; gap: 10px; margin-top: 18px; }
    .nav button { border-radius: var(--radius); padding: 12px 16px; font-size: 14px; }
    .nav .back { flex: 0 0 auto; background: var(--surface); border: 1px solid var(--border); color: var(--text); }
    .nav .next { flex: 1; background: var(--accent); border: none; color: #1a1200; font-weight: 600; }
  `],
  template: `
    <div class="head">
      <span class="step">Your boards</span>
      <span class="step">{{ rows.length }} {{ rows.length === 1 ? 'board' : 'boards' }}</span>
    </div>

    <!-- Absent while the device is running its own setup AP, and on firmware old
         enough not to report it — in both cases saying nothing beats guessing. -->
    <div class="net" *ngIf="ssid">
      <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.9"
           stroke-linecap="round" stroke-linejoin="round">
        <path d="M2.5 8.5a15 15 0 0 1 19 0"/><path d="M5.5 12a10.5 10.5 0 0 1 13 0"/>
        <path d="M8.5 15.5a6 6 0 0 1 7 0"/><circle cx="12" cy="19" r="1" fill="currentColor" stroke="none"/>
      </svg>
      <span>Everything here is on <b>{{ ssid }}</b></span>
    </div>

    <!-- A FULL BIN (2026-10-10). Every board on that collector's system is blinking red for it, so this is the screen a
         person opens to ask why — it says so in words, and names the boards. Red, because the beam knows: it is not an
         inference. -->
    <div class="binfull" *ngFor="let b of fullBins" role="alert">
      <span class="cdot"></span>
      <span><b>Dust bin full — {{ b.name }}.</b> Empty it before the next cut. Boards on this system blink red until
        it is emptied.</span>
    </div>

    <!-- UPDATE ALL (2026-10-22): every board running older firmware than the brain has staged, one at a time — the same
         update as each row's button, waiting for each board to come back on the new firmware before the next starts, so
         the shop never has more than one board away. Hidden when nothing is out of date. -->
    <div class="update-all" *ngIf="bulk || outdated().length">
      <span class="ua-text">{{ bulkText() }}</span>
      <button class="act" *ngIf="!bulk" (click)="updateAll()"
              title="Each out-of-date board pulls the new firmware from the brain and restarts, one after another. Do it with the shop quiet.">Update all</button>
      <button class="act" *ngIf="bulk && !bulk.stopping" (click)="bulk.stopping = true"
              title="Finish the board that is updating now, then stop">Stop after this one</button>
    </div>
    <p class="note" *ngIf="bulkNote">{{ bulkNote }}</p>

    <!-- THE BRAIN IS NOT ANSWERING (review §2.2): the screen a person opens to ask "is it connected?" kept every green dot
         from its last good reading. After two missed refreshes the dots go grey and this says why. -->
    <p class="err" *ngIf="brainAway">Can't reach the brain. These boards are shown as they were last seen; the dots come
      back when it answers.</p>

    <!-- Boards already in the layout -->
    <div class="card" *ngIf="rows.length">
      <div class="row" *ngFor="let r of rows; trackBy: rowKey">
        <div class="info">
          <ng-container *ngIf="renaming !== r.id; else renameBox">
            <div class="nm">
              <span class="dot" [class.on]="isOnline(r)" [class.off]="isOffline(r) && !isOptional(r)"></span>
              {{ r.name }}
              <!-- Inside the name line, not a flex sibling: as a sibling it stole
                   width and wrapped the subtitle one word per line at 375px. -->
              <span class="badge warn" *ngIf="isOffline(r) && !isOptional(r)">Not answering</span>
              <!-- An OPTIONAL board that is off is not a fault (docs/archive/optional-nodes-plan.md): it only senses, so the shop
                   loses a reading, never a gate or the blower. Grey, and says so, rather than red. -->
              <span class="badge idle" *ngIf="isOffline(r) && isOptional(r)"
                    title="Nothing in the shop depends on this board: it only senses. While it is off, its tools read as off.">Off · optional</span>
            </div>
            <div class="sub">{{ subtitle(r) }}</div>
            <!-- Shown at rest, never behind a tap: "is the clamp talking?" is
                 the question this screen is opened to answer on a bench. -->
            <div class="clamp" *ngFor="let c of clampLines(r)" [class.on]="c.state === 'ok'"
                 [class.warn]="c.state === 'warn'">
              <span class="cdot"></span>{{ c.text }}
            </div>
            <!-- An EMPTY JACK, as the board reports it (CLAMP, 2026-10-09). It replaced the per-board clamp switch: the board
                 says whether a clamp is plugged in, so nobody has to. Plugged in, the clamp lines above say the rest. -->
            <div class="clamp" *ngIf="jackLine(r) as j" [class.warn]="j.state === 'warn'"
                 [attr.title]="j.state === 'warn' ? 'The jack on this board reads empty. Plug the clamp back in; nothing else needs doing.' : 'Plug a current clamp into the jack on this board and it appears here, ready to give to a tool.'">
              <span class="cdot"></span>{{ j.text }}
            </div>
            <!-- An update is a state of the board, so it is shown at rest like the
                 clamp is, and it names what will happen before anyone taps. -->
            <div class="clamp" *ngIf="updateLine(r) as u" [class.on]="u.state === 'ok'"
                 [class.warn]="u.state === 'warn'">
              <span class="cdot"></span>{{ u.text }}
            </div>
          </ng-container>
          <ng-template #renameBox>
            <input class="rename" [(ngModel)]="renameText" (keyup.enter)="commitRename()"
                   placeholder="e.g. Back wall" autofocus/>
          </ng-template>
        </div>

        <div class="actions">
          <ng-container *ngIf="renaming !== r.id; else renameActions">
            <button class="act" (click)="startRename(r)">Rename</button>
            <!-- The brain only: it serves its own serial output. A node's would
                 have to come through the brain over NodeLink, which isn't built. -->
            <button class="act" *ngIf="r.primary" (click)="openLog()"
                    title="What the brain is printing right now, as the USB serial monitor would show it">Log</button>
            <!-- UNPAIR, not "Remove". The word is the guard: removing a board means
                 forgetting hardware, and next to a Rename it reads like tidying a
                 list. Same word as the canvas board menu. -->
            <button class="act" *ngIf="!r.primary && r.link?.update && !updating(r)"
                    (click)="update(r)"
                    [disabled]="!!bulk"
                    title="The board pulls the new firmware from the brain and restarts. It is away for a few seconds; its gates close if that runs past the fail-closed delay">Update</button>
            <button class="act" *ngIf="!r.primary" (click)="remove(r)">Unpair</button>
          </ng-container>
          <ng-template #renameActions>
            <button class="act add" (click)="commitRename()">Save</button>
            <button class="act" (click)="renaming = null">Cancel</button>
          </ng-template>
        </div>

        <!-- A BUS BOARD'S SERVOS (2026-11-01), by the gate each drives. The bar is the peak load of its last move; the
             white tick is what it usually needs. Logged, not judged: nothing turns amber until real numbers say where the
             line is (jeff). Numbers only in developer mode. -->
        <div class="bus" *ngIf="r.drives === 'bus' && !r.primary">
          <button type="button" class="svo" *ngFor="let l of busLines(r); trackBy: lineKey" (click)="openServo(r, l)"
                  [title]="l.last === null ? 'No move reported yet' : 'Peak load of its last move: ' + l.last + '%' + (l.usual !== null ? ', usually ' + l.usual + '%' : '')">
            <span class="sid" *ngIf="dev">{{ l.bus !== undefined ? '#' + l.bus : '—' }}</span>
            <span class="sdot" *ngIf="!dev" [class.on]="l.state?.ok" [class.warn]="l.state && !l.state.ok"></span>
            <span class="what"><span class="sname">{{ l.name }}</span><span class="sub">{{ servoSub(l) }}</span></span>
            <span class="meter" *ngIf="l.last !== null">
              <span class="track"><span class="fill" [style.width.%]="l.last"></span>
                <span class="usual" *ngIf="l.usual !== null" [style.left.%]="l.usual"></span></span>
              <span class="lbl">{{ l.last }}%<ng-container *ngIf="dev && l.usual !== null"> · usual {{ l.usual }}</ng-container></span>
            </span>
          </button>
          <button type="button" class="act add-servo" (click)="addServo(r)"
                  title="Plug in one new servo and give it to a gate">Add a servo</button>
        </div>

        <!-- Developer mode: what the link has lost — the board's own count of drops, its signal, and the link checks the
             brain sent that never came back. -->
        <div class="dev-box link" *ngIf="dev && r.link?.link as k">
          <span class="dev-tag">Developer · communication</span>
          <div class="dev-kv">
            <span>Link drops (board's count)</span><span>{{ k.drops ?? '—' }}</span>
            <span>Link checks unanswered</span><span>{{ k.lost }}</span>
            <span>WiFi signal</span><span>{{ k.rssi !== undefined ? k.rssi + ' dBm' : '—' }}</span>
            <ng-container *ngIf="r.link?.bus?.length">
              <span>Servo reads missed</span><span>{{ missedReads(r) }}</span>
            </ng-container>
          </div>
        </div>
      </div>
    </div>

    <!-- Discovery -->
    <p class="sec-title">Add another board</p>
    <div class="card">
      <!-- "the same WiFi" is only useful if you know which one that is, and the
           person holding the new board is usually not the person who set it up. -->
      <p class="hint">
        Power up the board and put it on
        <ng-container *ngIf="ssid; else sameWifi"><b>{{ ssid }}</b></ng-container>
        <ng-template #sameWifi>the same WiFi</ng-template>.
        It announces itself on the network — tap Scan and it'll show up here.
      </p>

      <div class="row" *ngFor="let n of unadded()">
        <div style="flex:1; min-width:0">
          <div class="nm">{{ n.host }}</div>
          <!-- What a board will hold is known once it is paired (its handshake says): before that, only that it is here.
               The chip and the address are a developer's (review §1.4, §3.1). -->
          <div class="sub">{{ dev ? n.board + ' · ' + n.ip : 'ready to pair' }}</div>
          <!-- Shown, not hidden: a board that is powered and answering but absent
               from this list looks exactly like one that never announced itself,
               and those two have opposite fixes. Naming the owner is what turns
               "why isn't it here" into a decision. -->
          <div class="claimed" *ngIf="n.claimedBy">
            Already claimed by <b>{{ n.claimedBy }}</b> — taking it over will stop
            that shop driving this board.
          </div>
        </div>
        <button class="act add" *ngIf="!n.claimedBy" (click)="add(n)">Add</button>
        <button class="act take" *ngIf="n.claimedBy" (click)="add(n)">Take over</button>
      </div>

      <div class="empty" *ngIf="scanned && !unadded().length">
        {{ scanning ? 'Scanning…'
                    : (found.length ? 'Every board found is already paired.'
                                    : 'No boards found. Check it\\'s powered on and on the same WiFi.') }}
      </div>

      <button class="scan-btn" [disabled]="scanning" (click)="scan()">
        {{ scanning ? 'Scanning…' : (scanned ? '↻ Scan again' : 'Scan for boards') }}
      </button>
    </div>

    <p class="err" *ngIf="error">{{ error }}</p>

    <div class="nav">
      <button class="next" (click)="backToWiring()">Shop layout →</button>
    </div>
  `,
})
export class BoardSetupComponent implements OnInit, OnDestroy {
  rows: BoardRow[] = [];
  found: DiscoveredNode[] = [];
  links: NodeLinkState[] = [];
  self: NodeLinkState | null = null;
  scanning = false;
  scanned = false;
  error = '';
  renaming: string | null = null;
  renameText = '';
  /** The WiFi network the controller is joined to. Empty while it's running its
   *  own setup AP, or on firmware too old to report it. */
  ssid = '';
  /** Systems whose bin the beam says is full, by name (from /api/status, polled with the links). */
  fullBins: { id: string; name: string }[] = [];

  private topo: Topology | null = null;
  private poll: ReturnType<typeof setInterval> | null = null;
  private statusSub: Subscription | null = null;

  constructor(private api: ApiService, private router: Router, private devMode: DevModeService, private confirm: ConfirmService) {}

  // ── bus servos (2026-11-01) ───────────────────────────────────────────────
  /** Developer mode: numbers, the usual load in figures, and each board's communication losses. */
  dev = false;
  busLines(r: BoardRow): BusServoLine[] {
    const gates = this.topo ? selectorsOnController(this.topo, r.id) : [];
    const c = this.topo ? controllersOf(this.topo).find((x) => x.id === r.id) : undefined;
    // Each servo row by its gate's name, which falls back to the tools the gate feeds (gateName, review §3.4).
    const named = gates.map((g) => ({ ...g, name: gateName(this.topo as unknown as ShopDoc, g as never) }));
    return busServoLines(named, r.link?.bus ?? [], c?.chains ?? []);
  }
  /** Rows keep their DOM across the 3 s refresh (busLines builds new objects each time), so a tap is never lost. */
  lineKey = (_: number, l: BusServoLine) => l.gateId ?? `bus-${l.bus}`;
  rowKey = (_: number, r: BoardRow) => r.id;
  servoSub(l: BusServoLine): string {
    if (l.bus === undefined) return `${l.kind} · no servo yet`;
    if (!l.state) return `${l.kind} · waiting for the board to report it`;
    if (!l.state.ok) return `${l.kind} · not answering`;
    return `${l.kind} · at ${Math.round(l.state.deg ?? 0)}°`;
  }
  openServo(r: BoardRow, l: BusServoLine): void {
    if (l.gateId) void this.router.navigate(['/boards/servo', r.id, l.gateId]);
    else if (l.bus !== undefined) void this.router.navigate(['/boards/servo', r.id, `bus-${l.bus}`]);
  }
  addServo(r: BoardRow): void { void this.router.navigate(['/boards/add-servo', r.id]); }
  missedReads(r: BoardRow): string {
    const bus = r.link?.bus ?? [];
    const missed = bus.reduce((n, b) => n + b.missed, 0), reads = bus.reduce((n, b) => n + b.reads, 0);
    const worst = [...bus].sort((a, b) => b.missed - a.missed)[0];
    return `${missed} of ${reads}` + (worst && worst.missed ? ` · most on #${worst.id}` : '');
  }

  async ngOnInit(): Promise<void> {
    // No whenReady() here: every request waits for the API key itself, and gives up as "didn't answer" (api.service).
    // A missing layout is NORMAL here, not an error. This is often the first
    // screen someone opens: boards exist as soon as they're on the WiFi, long
    // before anyone has decided what the ductwork looks like.
    try {
      this.topo = JSON.parse(JSON.stringify(await this.api.getTopology())) as Topology;
    } catch {
      this.topo = null;
    }
    await this.refreshLinks();
    // On LOAD as well as on add/rename: a board paired in an earlier session (or
    // before this layout existed) has no controllers[] entry, and without one the
    // per-gate "Driven by" picker never offers it.
    this.syncLayoutControllers();
    this.syncDrivesFromHardware();
    this.rebuild();
    // Link state is the point of this screen, so keep it live rather than
    // showing a snapshot that goes stale while someone walks to the shop.
    //
    // syncLayoutControllers() runs on EVERY tick, not just on load and add():
    // POST /api/nodes/pair returns before the device has done the pairing (the
    // registry write and the dial happen on the main loop, and /api/nodes is
    // served from a cache the loop republishes on its own schedule). So the
    // refreshLinks() inside add() usually reads a list that does NOT yet contain
    // the board just paired — nothing gets added to controllers[], and the board
    // shows up in this list a few seconds later, on a tick that used to only
    // rebuild rows. That is the bug where a board pairs fine, appears here, and
    // never appears on the build canvas: the canvas draws controllers[]. The
    // call is additive and only writes when something actually changed, so
    // running it repeatedly costs nothing.
    this.poll = setInterval(
      () => { void this.refreshLinks().then(() => { this.syncLayoutControllers(); this.syncDrivesFromHardware(); this.rebuild(); });
               void this.refreshBins(); },
      3000,
    );

    // The network name rides the ordinary status push rather than a fetch of its
    // own: it can change under us (the device rejoining a different AP) and this
    // screen is already long-lived.
    this.statusSub = this.api.status$.subscribe(s => { this.ssid = s?.ssid ?? ''; });
    this.devMode.load();
    this.devSub = this.devMode.on$.subscribe((on) => { this.dev = on; });
  }
  private devSub: Subscription | null = null;

  private async refreshBins(): Promise<void> {
    try {
      const st = await this.api.getStatus();
      const systems = (st.systems ?? {}) as Record<string, { bin?: { full?: boolean } }>;
      const names = new Map<string, string>();
      if (this.topo)
        for (const sys of systemsOf(this.topo as unknown as Parameters<typeof systemsOf>[0]))
          names.set(sys.id as string, ((sys as { name?: string }).name) || (sys.id as string));
      this.fullBins = Object.entries(systems).filter(([, v]) => v?.bin?.full)
        .map(([id]) => ({ id, name: names.get(id) ?? id }));
    } catch (e) { this.statusPoll.fail(e); return; }   // a missed poll says nothing new; the next one will
    this.statusPoll.ok();
  }

  openLog(): void { void this.router.navigate(['/boards/log']); }

  ngOnDestroy(): void {
    if (this.poll) clearInterval(this.poll);
    this.statusSub?.unsubscribe();
    this.devSub?.unsubscribe();
  }

  // ── discovery ─────────────────────────────────────────────────────────────
  async scan(): Promise<void> {
    if (this.scanning) return;
    this.scanning = true;
    this.error = '';
    try {
      this.found = await this.api.discoverNodes();
    } catch (e) {
      this.found = [];
      this.error = reportFailure('Boards · scan', e, `Couldn't look for boards — ${failureReason(e)}.`);
    } finally {
      this.scanning = false;
      this.scanned = true;
    }
  }

  /** Discovered boards not already PAIRED, matched by host. Compared against the
   *  pairing list rather than the layout — a board can be paired with no layout at
   *  all, and offering to add it again would just be confusing. */
  unadded(): DiscoveredNode[] {
    const paired = new Set(this.links.map((l) => bareHost(l.host)));
    return this.found.filter((n) => !paired.has(bareHost(n.host)));
  }

  /** Bind a discovered board into the layout by its STABLE mDNS host.
   *
   *  PAIRS FIRST, then binds. Pairing is what actually opens the link and it's
   *  persisted on the device independently of the layout, so it has to happen even
   *  if the topology write below fails — and it means the board goes green at the
   *  node before any gate has been assigned to it. Binding just tells the layout
   *  which board drives what. */
  async add(n: DiscoveredNode): Promise<void> {
    // Taking a board off another shop is not an undo-able mistake to make by
    // mistap: the previous owner simply stops being able to drive those gates,
    // with no error on its side. So the claim gets a confirmation, and the label
    // says what actually happens rather than "are you sure?".
    if (n.claimedBy && !await this.confirm.ask({
      title: `Take over ${n.host}?`, verb: 'Take it over', danger: true,
      body: `It belongs to ${n.claimedBy}. Taking it over stops that shop driving this board.`,
    })) return;
    try {
      await this.api.pairNode(n.host, undefined, !!n.claimedBy);
    } catch (e: unknown) {
      this.error = this.message(e);
      return;
    }
    await this.refreshLinks();
    this.syncLayoutControllers();   // no-op when there's no layout yet
    this.rebuild();
  }

  /** Unpair a board, whatever its state. The brain forgets it; the layout keeps its entry while anything still points
   *  at it (boardUses()), so its gates are not left naming a board that doesn't exist. */
  async remove(r: BoardRow): Promise<void> {
    // What the layout points at, recomputed on the click rather than read off the render-time row.
    const uses = boardUses(this.topo, r.id);
    // Confirmed here as well as on the canvas: a row of boards with Rename beside Unpair is the easier of the two to
    // hit by accident, and neither is undoable.
    if (!await this.confirm.ask({ title: `Unpair ${r.name}?`, body: unpairBody(r.name, r.host, uses), verb: 'Unpair', danger: true })) return;
    try {
      await this.api.unpairNode(r.host);
    } catch (e: unknown) {
      this.error = this.message(e);
      return;
    }
    await this.refreshLinks();
    // A board the layout still uses keeps its entry (shown as not paired on the canvas); boardUses() says why.
    if (this.topo && !boardInUse(uses)) {
      const controllers = controllersOf(this.topo);
      const i = controllers.findIndex((c) => c.id === r.id);
      if (i >= 0) { controllers.splice(i, 1); await this.persist(); }
    }
    this.rebuild();
  }

  // ── rename ────────────────────────────────────────────────────────────────
  startRename(r: BoardRow): void { this.renaming = r.id; this.renameText = r.name; }

  /** Names live on the DEVICE, beside the pairing — so a board keeps its name
   *  through a layout wipe, and can be named before any layout exists. */
  async commitRename(): Promise<void> {
    const id = this.renaming;
    this.renaming = null;
    if (!id) return;
    const row = this.rows.find((r) => r.id === id);
    const next = this.renameText.trim();
    if (!row || !next || next === row.name) return;

    if (row.primary) {
      // The primary isn't in the pairing registry — it's this board. Its name is
      // only ever a layout label, so it needs one to be renamed at all.
      if (!this.topo) { this.error = 'Draw a layout first to name the primary.'; return; }
      const c = controllersOf(this.topo).find((x) => x.id === id);
      if (c) { c.name = next; await this.persist(); }
      return;
    }

    try { await this.api.pairNode(row.host, next); }
    catch (e: unknown) { this.error = this.message(e); return; }
    await this.refreshLinks();
    this.syncLayoutControllers();
    this.rebuild();
  }

  // ── the clamp jack ────────────────────────────────────────────────────────
  /** The board CAN have a clamp (its pin map says so). */
  canClamp(r: BoardRow): boolean { return !!r.link && clampsOn(r.link) > 0; }
  /** Said only for an EMPTY jack: plugged in, clampLines() speaks; not said yet (old firmware), nothing is claimed. */
  jackLine(r: BoardRow): { text: string; state: 'warn' | 'idle' } | null {
    if (!this.canClamp(r) || r.link?.clampIn !== false) return null;
    const users = clampUsers(this.topo as unknown as ShopDoc, r.id);
    if (!users.length) return { state: 'idle', text: 'No clamp plugged in.' };
    const who = users.length === 1 ? `The ${users[0]}` : users.join(', ');
    return { state: 'warn', text: `Clamp unplugged — ${who} can't start collection until it's back in.` };
  }

  // ── display ───────────────────────────────────────────────────────────────
  // With the brain not answering, no board is known to be on or off: every dot goes grey (neither class).
  isOnline(r: BoardRow): boolean { return !this.brainAway && (r.primary || !!r.link?.online); }
  isOffline(r: BoardRow): boolean { return !this.brainAway && !r.primary && !r.link?.online; }
  /** Can the shop lose this board without losing a gate or a collector's job? The rule is the model's (shop.js). */
  isOptional(r: BoardRow): boolean { return !r.primary && !!this.topo && isOptionalBoard(this.topo, r.id); }

  /** The clamp lines under a board row — the answer to "is this node talking
   *  back?", which is otherwise only visible on a serial cable.
   *
   *  FOUR STATES, and three of them look identical if you only render `on`:
   *
   *    no clamp declared      → nothing at all (the common case)
   *    declared, unassigned   → the layout has not put a tool on it yet. This is
   *                             where a bench test lands after pairing a board
   *                             and before drawing anything, and saying nothing
   *                             here reads as "broken".
   *    assigned, never heard  → CONFIG went out and no SENSE came back. The
   *                             chain is broken between the primary and the ADC.
   *    reporting              → the only state that proves the link works, and
   *                             it proves it whether the tool is on or off. */
  clampLines(r: BoardRow): { text: string; state: 'ok' | 'warn' | 'idle' }[] {
    const link = r.link;
    if (!link) return [];
    // The BIN BEAM rides the same sense list (its id is "bin:<system>", SensorPlan.h) but it is not a clamp: it has no
    // amps and no trip, and "Clamp on bin:system-1" was what this said about it until 2026-10-10. Its own line, first,
    // and shown whether or not a clamp is plugged in.
    const all = (link.sense ?? []) as SenseReport[];
    const bins = all.filter(x => x.id.startsWith('bin:')).map(b => ({
      state: (b.reported && b.on ? 'warn' : 'idle') as 'warn' | 'idle',
      text: !b.reported ? 'Bin beam — configured, but this board has never reported.'
                        : `Bin beam — ${b.on ? 'FULL' : 'clear'}, ${this.ago(b.ageMs)}`,
    }));
    // An empty jack is jackLine()'s to say; a board that has not said whether one is in claims nothing unless it reports.
    if (!clampsOn(link) || link.clampIn === false) return bins;
    const sense = all.filter(x => !x.id.startsWith('bin:'));
    if (!sense.length) {
      if (link.clampIn !== true) return bins;
      return [...bins, { state: 'idle',
                text: 'Current clamp fitted — no tool assigned to it yet.' }];
    }
    const out: { text: string; state: 'ok' | 'warn' | 'idle' }[] = [...bins];
    for (const s of sense) {
      const name = this.watches(s.id);
      if (!s.reported) {
        out.push({ state: 'warn',
                   text: `${name} — configured, but this board has never reported.` });
        continue;
      }
      // A FIFTH STATE, added with the floor guard: the board refused to learn a
      // baseline because the clamp reads far too much at rest. That is a wiring
      // fault, not a high threshold, and it is worth saying in those words —
      // "idle" would be a lie and "never reported" would be the wrong lie.
      if (s.fault) {
        const reads = typeof s.amps === 'number' ? ` It reads ${this.amp(s.amps)}` : '';
        out.push({ state: 'warn',
                   text: `${name} — CLAMP FAULT: no baseline could be measured.${reads}` +
                         ' with nothing running. Check the clamp, its plug and its lead.' });
        continue;
      }
      const bits: string[] = [];
      // Lead with the AMPS, because that is the number a person can act on.
      if (typeof s.amps === 'number') {
        bits.push(s.on ? `drawing ${this.amp(s.amps)}` : `idle at ${this.amp(s.amps)}`);
        // An ESTIMATE, and it says so: a clamp measures current, not power. Watts here is amps × 120 V, which assumes a
        // 120 V circuit (a 240 V tool reads half its real power) and a power factor of 1 (a motor's is lower, so a running
        // motor reads high). Good for "is that the planer or the shop vac", not for a bill.
        bits.push(`≈ ${Math.round(s.amps * 120)} W at 120 V`);
      } else {
        bits.push(s.on ? 'drawing current' : 'idle');
      }
      // The level is what makes a quiet clamp readable: 0.1x trip is a clamp
      // watching a motionless tool, 0.9x is one about to chatter.
      if (typeof s.level === 'number' && s.level >= 0) bits.push(`${s.level.toFixed(1)}x trip`);
      bits.push(this.ago(s.ageMs));
      out.push({ state: (s.on ? 'ok' : 'idle') as 'ok' | 'idle',
                 text: `${name} — ${bits.join(', ')}` });

      // The calibration, on its own muted line. It changes only at boot, so
      // putting it beside a number that moves four times a second would make the
      // live reading harder to find rather than easier.
      const cal: string[] = [];
      if (typeof s.floorA === 'number') cal.push(`baseline ${this.amp(s.floorA)}`);
      if (typeof s.tripA  === 'number') cal.push(`trips above ${this.amp(s.tripA)}`);
      // A BASELINE FAR ABOVE THE RESTING READING (2026-10-11): the board learnt it while something was drawing (or its
      // jack was misreading), so the trip sits several times too high and a small motor never reads as running — the
      // collector's clamp learnt 0.51 A, read 0.09 A at rest, and never saw the blower. Relearnt at the board's boot.
      const badFloor = !s.on && typeof s.floorA === 'number' && typeof s.amps === 'number' &&
                       s.floorA >= 0.2 && s.amps < s.floorA / 3;
      if (badFloor) out.push({ state: 'warn', text: `The baseline (${this.amp(s.floorA!)}) is far above what it reads at rest ` +
        `(${this.amp(s.amps!)}), so it trips too late to see a small motor. Restart this board with everything off to relearn it.` });
      else if (cal.length) out.push({ state: 'idle', text: cal.join(' · ') });
    }
    return out;
  }

  /** Amps for a person: two decimals below 10 A, one above.
   *
   *  A 30 A clamp resolves about 0.03 A, so a third decimal is noise dressed up
   *  as precision — and at 10 A nobody cares about hundredths. */
  private amp(a: number): string {
    return a < 10 ? `${a.toFixed(2)} A` : `${a.toFixed(1)} A`;
  }

  /** "Clamp on the Planer", not "Clamp on tool6".
   *
   *  `sensorId` is an ELEMENT id and is deliberately opaque on the wire — the
   *  node never parses it, it only echoes it back (nodelink.js). That makes it
   *  the right thing to send and the wrong thing to show: nobody standing in a
   *  shop knows which box `tool6` is. Resolved through the layout, which is the
   *  only place the name lives, and falls back to the id when there is no layout
   *  at all — a board can be paired before any ductwork is drawn.
   *
   *  A TOOL's name is on its MACHINE, not on the port element, the same rule
   *  that puts its plug and its clamp there. A collector carries its own. */
  private watches(sensorId: string): string {
    const doc = this.topo as unknown as Parameters<typeof machineOfPort>[0];
    for (const sys of systemsOf(this.topo as unknown as Parameters<typeof systemsOf>[0])) {
      for (const el of (sys.elements ?? []) as unknown as Array<Record<string, unknown>>) {
        if (String(el['id'] ?? '') !== sensorId) continue;
        const name = machineOfPort(doc, el as Parameters<typeof machineOfPort>[1])?.name
                  ?? (el['name'] as string | undefined);
        return name ? `Clamp on the ${name}` : `Clamp on ${sensorId}`;
      }
    }
    return `Clamp on ${sensorId}`;
  }

  /** Age in the words a person uses. The device sends ms since its own boot-
   *  relative clock, which means nothing here except as a duration. */
  private ago(ms: number | undefined): string {
    if (typeof ms !== 'number') return 'just now';
    if (ms < 1500) return 'just now';
    if (ms < 60000) return `${Math.round(ms / 1000)}s ago`;
    return `${Math.round(ms / 60000)}m ago`;
  }

  /** Is this board part-way through taking an update? The buttons hide for it. */
  updating(r: BoardRow): boolean {
    return r.link?.ota === 'start' || r.link?.ota === 'progress';
  }

  /** The line under a board's name about its firmware, or null when there is
   *  nothing to say. Only ever about a board that is up to be updated or has
   *  just been; an out-of-date board that is OFF says nothing here, because
   *  "Not answering" already is the problem. */
  updateLine(r: BoardRow): { text: string; state: 'ok' | 'warn' | '' } | null {
    const l = r.link;
    if (!l || r.primary) return null;
    if (l.ota === 'start') return { text: 'Updating — asking the board to fetch it…', state: '' };
    if (l.ota === 'progress') return { text: `Updating — ${l.otaPct ?? 0}%. Its gates hold unless it is away longer than the fail-closed delay.`, state: '' };
    if (l.ota === 'done') return { text: 'Updated — restarting…', state: 'ok' };
    if (l.ota === 'fail') return { text: `Update did not run: ${l.otaErr || 'the board gave no reason'}`, state: 'warn' };
    if (l.update) return { text: `Update available (${l.fw || 'unknown'} → ${l.image})`, state: '' };
    return null;
  }

  // ── update all (2026-10-22) ────────────────────────────────────────────────
  /** Boards that are linked and running older firmware than the brain has staged. An offline one is left out: it cannot
   *  fetch anything, and "Not answering" already says so on its row. */
  outdated(): BoardRow[] {
    return this.rows.filter((r) => !r.primary && r.link?.online && r.link?.update && !this.updating(r));
  }
  bulk: { total: number; done: number; current: string; stopping: boolean; failed: string[] } | null = null;
  bulkNote = '';
  bulkText(): string {
    if (!this.bulk) {
      const n = this.outdated().length;
      return `${n} ${n === 1 ? 'board is' : 'boards are'} running older firmware.`;
    }
    const b = this.bulk;
    const row = this.rows.find((r) => r.name === b.current);
    const pct = row?.link?.ota === 'progress' ? ` — ${row.link.otaPct ?? 0}%` : '';
    return `Updating ${b.done + 1} of ${b.total}: ${b.current}${pct}${b.stopping ? ' (stopping after this one)' : ''}`;
  }
  async updateAll(): Promise<void> {
    const list = this.outdated();
    if (!list.length) return;
    if (!await this.confirm.ask({ title: `Update ${list.length} ${list.length === 1 ? 'board' : 'boards'}?`, verb: 'Update',
      body: 'One at a time. Each restarts and is away for a few seconds. Do it with the shop quiet.' })) return;
    this.error = ''; this.bulkNote = '';
    this.bulk = { total: list.length, done: 0, current: '', stopping: false, failed: [] };
    for (const r of list) {
      if (this.bulk.stopping) break;
      this.bulk.current = r.name;
      try {
        await this.api.updateNode(r.id);
      } catch (e: unknown) {
        this.bulk.failed.push(`${r.name} (${failureReason(e)})`);
        reportFailure('Boards · update all', e, `Couldn't start ${r.name}'s update`, { board: r.id });
        this.bulk.done++;
        continue;
      }
      const why = await this.waitForUpdate(r.id);
      if (why) { this.bulk.failed.push(`${r.name} (${why})`); reportFailure('Boards · update all', null, why, { board: r.id }); }
      this.bulk.done++;
    }
    const b = this.bulk;
    const ok = b.done - b.failed.length;
    this.bulkNote = b.failed.length
      ? `Updated ${ok} of ${b.total}. Not updated: ${b.failed.join('; ')}.`
      : b.done < b.total ? `Updated ${ok} of ${b.total}, then stopped as asked.`
      : b.total === 1 ? `${list[0].name} is updated.` : `All ${b.total} boards are updated.`;
    this.bulk = null;
    await this.refreshLinks();
    this.rebuild();
  }
  /** Wait for one board to come back on the new firmware: "" when it has, or why not. */
  private async waitForUpdate(id: string, timeoutMs = 240000): Promise<string> {
    const start = Date.now();
    let started = false;
    while (Date.now() - start < timeoutMs) {
      await new Promise((res) => setTimeout(res, 2000));
      await this.refreshLinks();
      this.rebuild();
      const l = this.links.find((x) => x.id === id);
      if (!l) continue;
      if (l.ota === 'fail') return l.otaErr || 'the board gave no reason';
      if (l.ota === 'start' || l.ota === 'progress' || l.ota === 'done') started = true;
      // Back, linked, and no longer offered an update: it is on the new firmware.
      if (l.online && !l.update && l.ota !== 'start' && l.ota !== 'progress') return '';
      if (!l.online) started = true;
    }
    return started ? 'it did not come back on the new firmware within 4 minutes' : 'it never started';
  }

  async update(r: BoardRow): Promise<void> {
    if (!await this.confirm.ask({ title: `Update ${r.name}?`, verb: 'Update',
      body: 'It restarts and is away for a few seconds. Do it with the shop quiet.' })) return;
    try {
      await this.api.updateNode(r.id);
    } catch (e: unknown) {
      this.error = this.message(e);
      return;
    }
    await this.refreshLinks();
    this.rebuild();
  }

  /** What a board drives and how full it is — boardRoomText(), the same words and numbers the canvas uses (review §3.1).
   *  The host and the firmware are a developer's details (review §1.4): shown in developer mode, or the host when the
   *  board has been renamed away from it and someone may still need to match the two. */
  subtitle(r: BoardRow): string {
    const bits = [boardRoomText(r.drives, r.gates, this.noPins(r))];
    if (r.primary) bits.push('runs the app');
    if (!r.primary && (this.dev || (r.host && r.name !== r.host))) bits.push(r.host || 'no address');
    if (this.dev && r.link?.fw) bits.push(`fw ${r.link.fw}`);
    return bits.join(' · ');
  }
  /** A brain with no servo pins of its own: the Pi. It drives nothing, whatever its cached `drives` says. */
  noPins(r: BoardRow): boolean { return r.primary && this.api.deviceInfo?.role === 'native'; }

  go(path: string): void { void this.router.navigate([path]); }
  /** Back to the canvas in its WIRING view. Boards only matter there, so landing in
   *  the duct view would put you one tap from where you just were, looking at a
   *  drawing that doesn't show the thing you came here to change. */
  backToWiring(): void { void this.router.navigate(['/build'], { queryParams: { layer: 'wiring' } }); }

  // ── internals ─────────────────────────────────────────────────────────────
  private readonly statusPoll = new QuietPoll('Boards · status refresh');
  private readonly linksPoll = new QuietPoll('Boards · board list refresh');
  /** Board-list refreshes missed in a row; two or more and the brain is called away (brainAway). */
  private missedLinks = 0;
  get brainAway(): boolean { return this.missedLinks >= 2; }
  private async refreshLinks(): Promise<void> {
    try { this.links = await this.api.getNodes(); this.linksPoll.ok(); this.missedLinks = 0; }
    catch (e) { this.linksPoll.fail(e); this.missedLinks++; }   // leave the last known state, but stop vouching for it
    // The primary is a board too, and it is NOT in `nodes` — a clamp at the
    // collector is the likeliest first one in a shop, and without this it is the
    // only one this screen could not show.
    try { this.self = await this.api.getSelfNode(); } catch (e) { this.linksPoll.fail(e); }   // keep the last
  }

  /** Rows come from the device's pairing list, plus the primary (which is always
   *  present — it's the board serving this page). The layout only supplies gate
   *  counts and the primary's label, and contributes nothing when absent. */
  /** LIVE REPORT FIRST, cache second — the same precedence drivesOf() uses on the
   *  canvas, and for the same reason: `drives` is only written when someone opens
   *  this screen, so reading it first shows a freshly paired slider node as a
   *  4-gate servo board until a poll tick happens to correct it. That is exactly
   *  what it did (2026-09-02): the canvas drew "0/1 SL" while this list, one tap
   *  away, said "0 of 4 gates" about the same board. */
  private rebuild(): void {
    const ctrls = this.topo ? controllersOf(this.topo) : [];
    const primary = ctrls.find((c) => c.role === 'primary');
    this.rows = [{
      id: primary?.id ?? 'primary',
      name: primary?.name || 'This board',
      host: '',
      board: primary?.board ?? '',
      primary: true,
      drives: resolveDrives(this.reportedDrives(primary?.id ?? 'primary'), primary?.drives),
      link: this.self,
      gates: this.gatesOn(primary?.id ?? 'primary'),
    }];
    for (const l of this.links) {
      this.rows.push({
        id: l.id,
        name: l.name || l.host || l.id,
        host: l.host,
        board: l.board,
        primary: false,
        drives: resolveDrives(this.reportedDrives(l.id), this.controllerDrives(l.id)),
        link: l,
        gates: this.gatesOn(l.id),
      });
    }
  }

  private gatesOn(controllerId: string): number {
    return this.topo ? selectorsOnController(this.topo, controllerId).length : 0;
  }

  private controllerDrives(id: string): Drives | null {
    if (!this.topo) return null;
    const c = controllersOf(this.topo).find((x) => x.id === id);
    return c?.drives ?? null;
  }

  /** Write down what each board REPORTED it drives.
   *
   *  NOT A USER CHOICE, and it was briefly built as one before the obvious
   *  objection landed: the board already knows. A node says so in its WELCOME
   *  caps (`caps.linear`) and the primary says so in its status (`hasLinear`),
   *  both straight from HAS_LINEAR in the firmware — which is derived from the
   *  pin map, so it cannot disagree with the hardware. Asking someone to restate
   *  which build they flashed is asking them to be wrong.
   *
   *  Controller.drives is therefore a CACHE of that fact, kept so the canvas can
   *  draw the right port strip on a board that is asleep or not yet paired. Same
   *  shape as `board` and the node's `owner` hint: the live report always wins.
   *  A board never heard from stays 'servo', which is the default and what every
   *  layout saved before this field meant. */
  private syncDrivesFromHardware(): void {
    if (!this.topo) return;
    let changed = false;
    for (const c of controllersOf(this.topo)) {
      const reported = this.reportedDrives(c.id);
      if (!reported) continue;                      // never heard from it — leave the cache alone
      if (reported === (c.drives ?? DEFAULT_DRIVES)) continue;
      applyDrivesCache(c as unknown as Record<string, unknown>, reported);
      changed = true;
    }
    if (changed) void this.persist();
  }

  /** What a board SAYS it drives, or null if it has not said. */
  private reportedDrives(id: string): Drives | null {
    if (!this.topo) return null;
    const primary = controllersOf(this.topo).find((c) => c.role === 'primary');
    if (primary && id === primary.id) return drivesFromHasLinear(this.api.status$.value?.hasLinear);
    return drivesFromCaps(this.links.find((l) => l.id === id)?.caps);
  }

  /** Keep the layout's controllers[] in step with what's paired — additively, and
   *  ONLY when a layout exists. The schema still wants a controllers entry behind
   *  every gate's controllerId; this makes that bookkeeping rather than a step the
   *  user has to know about. */
  private syncLayoutControllers(): void {
    if (!this.topo) return;
    const controllers = controllersOf(this.topo);
    let changed = false;
    for (const l of this.links) {
      const existing = controllers.find((c) => c.id === l.id);
      if (existing) {
        if (l.name && existing.name !== l.name) { existing.name = l.name; changed = true; }
        continue;
      }
      controllers.push({
        id: l.id,                  // the node's host IS its controllerId
        role: 'secondary',
        name: l.name || l.host,
        board: l.board,
        link: { transport: 'wifi-ws', host: l.host },
      });
      changed = true;
    }
    if (changed) void this.persist();
  }

  private async persist(): Promise<void> {
    if (!this.topo) return;
    try {
      await this.api.putTopology(this.topo);
      this.error = '';
      await this.refreshLinks();
    } catch (e: unknown) {
      this.error = this.message(e);
    }
    this.rebuild();
  }

  /** Why a Boards action failed — pair, rename, remove, update, save — in the brain's own words, or "didn't answer"
   *  only when it did not. The fallback used to be "Couldn't save — check the controller is reachable" for every one of
   *  them, saves or not (2026-10-17). */
  private message(e: unknown): string {
    return reportFailure('Boards', e, `That didn't go through — ${failureReason(e)}.`);
  }
}
