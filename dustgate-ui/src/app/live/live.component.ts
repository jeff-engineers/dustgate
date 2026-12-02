import { Component, OnInit, OnDestroy } from '@angular/core';
import { failureReason, reportFailure, reportNote, QuietPoll } from '../services/failure';
import { layoutWarning } from '../services/layout-warning';
import { CommonModule } from '@angular/common';
import { RouterLink } from '@angular/router';
import { ApiService, Topology, TopologyStatus } from '../services/api.service';
import { problemRows, whyFailed, type ProblemRow } from './problems';
import { airflowIssues } from '@topology';
import { collectorPlugState } from '@topology-device';
import { validateShop } from '@shop';
import { configurableSelectorsOf, isCalibrated } from '../gates/selector-types';
import { DevModeService } from '../services/dev-mode';
import { busGatesOfMachine, usualLoad } from '../boards/bus-servos';
import type { BusServoState } from '../services/bus-types';
import { Subscription } from 'rxjs';
import { type ShopDoc, machinesOf, portsOf, primaryPortOf, systemViews,
         systemsInLayoutOrder, toShop } from '../services/shop-doc';

/** What a tool row's chip says. One axis: is air reaching this tool? */
type ToolChip = 'collecting' | 'nosuction' | 'waiting' | 'nogate' | 'idle';

// One tool row's static identity (from the topology) merged with its live state
// (from /api/status). `collecting` is the routing winner — the single tool
// with a clear open path to the collector right now — as opposed to `on`, which
// only means it's drawing / requesting power (it may have been out-voted by a
// more-recently-started tool sharing the same gate).
interface ToolRow {
  id: string;
  name: string;
  /** Something senses this machine's power, so it starts collection on its own.
   *
   *  A PLUG **OR** A CLAMP. Both answer the same question — is this motor
   *  drawing — and the model treats them as alternatives on one machine
   *  (`sensor.outlet` xor `sensor.ct`; topology.js refuses both). Keying this on
   *  the plug alone told every clamped tool it was manual and offered to pair an
   *  outlet it must not have. */
  auto: boolean;
  on: boolean;            // drawing / requested power
  collecting: boolean;    // won a clear path — the green one
  /** The device says a person threw this on, rather than a plug noticing it.
   *  Firmware-only; the mock drives a hand-run through synthetic watts and
   *  cannot tell, so absent means "don't know", never "no". */
  manual: boolean;
  /** This machine has no port in any system — no gate stands between it and the
   *  trunk. A layout fault, not a runtime one. */
  orphan: boolean;
  /** A supplemental port lost its path while the primary kept one: the overarm
   *  guard is shut but the cabinet is collecting. Still one row and one chip (a
   *  machine is ONE box) — this rides the subtitle instead. */
  partial: boolean;
}

/**
 * One airflow system: its blower, and the tools that breathe through it.
 *
 * The view used to be one collector card over one flat list, which had nothing to
 * say about a two-system shop — the card read "2 dust collectors" and the switch
 * on it stopped every tool in the building. A blower is per system and so is the
 * decision to shut one down, so the page is per system too.
 *
 * `id` is '' for the orphan group: machines with no port in any system. They are
 * a layout fault the readiness check already reports, but they must still be
 * LISTED — they were visible in the flat list, and quietly dropping a tool from
 * the page is a worse answer than showing it can't collect.
 */
interface SystemGroup {
  id: string;
  /** The collector ELEMENT's id — its subtitle links to its pairing panel.
   *  Empty for the orphan group, and for a system drawn without a collector. */
  collectorId: string;
  name: string;
  tools: ToolRow[];
  on: boolean;
  coasting: boolean;
  /** Running because a person switched it on, not because a tool is drawing. */
  manual: boolean;
  /** The tool currently winning this system's air, for the subtitle. */
  activeName: string;
  /** Running with nothing open. The firmware publishes this per system; the mock
   *  has no analogue, so it is simply never true in demo. It is the one hard rule
   *  this project has, and a card showing green through it would be a lie. */
  deadHead: boolean;
  /** No switchable plug named for this blower — a legitimate shop ("I start that
   *  one by hand"), but the card must not offer a switch that cannot work. */
  noPlug: boolean;
  /**
   * What the plug reported back, judged against what we commanded.
   *
   *   'running'      commanded on, current flowing — the only green we've earned
   *   'notStarting'  commanded on, past spin-up, drawing nothing
   *   'unknown'      no plug reading at all, or the plug isn't answering
   *
   * A device that doesn't poll its collector plug answers 'unknown' for
   * everything, which is exactly what this page knew before it did.
   */
  plug: ReturnType<typeof collectorPlugState>;
  /** Last plug reading, for the subtitle — showing the number is what lets
   *  someone judge the claim instead of taking it on faith. */
  plugWatts: number;
}

/** What a collector card's chip says. Same axis: is this thing moving air? */
type CollectorChip = 'collecting' | 'byhand' | 'coasting' | 'deadhead'
                   | 'notstarting' | 'plugoffline'
                   | 'blocked' | 'noplug' | 'idle';

const POLL_MS = 2000;

/**
 * The "Live view" — the daily driver. A plain list of tools: what's
 * collecting reads at a glance, everything else is one tap away. Auto tools
 * sense their own power; every tool (auto included) is manually overridable,
 * because sometimes you just need to run the collector to clear a clog.
 *
 * In demo mode DemoApiService seeds a topology so it has something to show.
 * Drives tools through `simTool` (simulated power draw), which is the same
 * lever the real firmware's /api/sim/tool exposes.
 */
@Component({
  selector: 'app-live',
  standalone: true,
  imports: [CommonModule, RouterLink],
  styles: [`
    :host {
      display: block;
      max-width: 460px;
      margin: 0 auto;
      padding: 14px 12px 28px;
      min-height: 100vh;
      min-height: 100dvh;
    }
    .top {
      display: flex; align-items: center; justify-content: space-between;
      padding: 4px 8px 14px;
    }
    .shop { font-size: 14px; color: var(--muted); }
    .dot  { width: 8px; height: 8px; border-radius: 50%; background: var(--muted); }
    .dot.live { background: var(--success); }

    /* collector card */
    .collector {
      position: relative;
      display: flex; align-items: center; gap: 12px;
      background: var(--surface); border: 1px solid var(--border);
      border-radius: var(--radius); padding: 16px; margin-bottom: 18px;
    }
    .collector.running { border-color: var(--success); }
    /* The card is a button, the way a tool row is: a transparent hit area under the text. Drawn only when the brain can
       actually switch this blower (docs/mockups/collector-manual.html, approved 2026-10-06). */
    .collector .chit {
      position: absolute; inset: 0; width: 100%; height: 100%;
      background: none; border: 0; border-radius: var(--radius); padding: 0; cursor: pointer;
    }
    .collector .chit:focus-visible { outline: 2px solid var(--accent); outline-offset: -3px; }
    .collector.locked .chit { pointer-events: none; }
    .collector a.c-sub { position: relative; z-index: 1; }
    .collector.warn { border-color: rgba(240,165,0,0.55); }
    .collector.warn .cyc { color: var(--accent); }
    .collector.warn .c-sub { color: var(--accent); }
    .collector.bad { border-color: rgba(217,68,68,0.55); }
    .collector.bad .cyc { color: var(--danger); }
    .collector.bad .c-sub { color: var(--danger); }
    .cyc {
      width: 44px; height: 44px; border-radius: 50%; flex-shrink: 0;
      display: flex; align-items: center; justify-content: center;
      background: var(--bg); color: var(--muted);
    }
    .collector.running .cyc { color: var(--success); }
    .cyc svg { width: 24px; height: 24px; }
    .c-body { flex: 1; min-width: 0; }
    .c-name { font-size: 16px; font-weight: 600; }
    .c-sub  { font-size: 13px; color: var(--muted); margin-top: 2px; display: block; }
    .collector.running .c-sub { color: var(--success); }
    /* ── the setup line IS the way to fix it ──────────────────────────────
       When the only thing wrong is that no outlet is paired, that line says so
       and goes there. It used to be two lines — the fact, then "Pair an outlet
       →" under it — which is one thought spending two lines on a page whose
       whole argument is that a row gets one. Underlined, because underline is
       the only "this is a link" signal that survives a thumb: there is no hover
       on the phone this page is read on. */
    a.c-sub, .r-src a {
      text-decoration: underline; text-underline-offset: 2px; text-decoration-thickness: 1px;
    }
    /* Accent, the same colour the standalone "Pair an outlet →" link wore: the
       one thing on an otherwise quiet row worth reaching for. The collector's
       line already inherits it from the card's warn state; a tool row has no
       such state, so it is set here. */
    .r-src a { color: var(--accent); }
    a.c-sub:active, .r-src a:active { opacity: 0.65; }

    .label {
      font-size: 12px; color: var(--muted); letter-spacing: 0.06em;
      text-transform: uppercase; padding: 0 8px 8px;
    }

    /* Systems are separated by space, not by a rule: the collector card already
       reads as a header, and a divider on top of it is one boundary too many. */
    .sys + .sys { margin-top: 26px; }
    .orphan {
      font-size: 13.5px; color: var(--accent); background: rgba(240,165,0,0.10);
      border-radius: var(--radius); padding: 12px 14px; margin-bottom: 18px;
      line-height: 1.45;
    }
    .rows-empty { font-size: 13px; color: var(--muted); padding: 6px 8px; }

    /* tool rows */
    .rows { display: flex; flex-direction: column; gap: 10px; }
    /* THE WRAPPER CARRIES THE CARD, and the row's TEXT sits outside its button.
       Tapping the row hand-runs the tool, and one line of that row is a link to
       the pairing screen — a link cannot be nested in a button. So the button is
       a transparent hit area stretched over the row, drawn under the text, and
       the link lifts itself back above it. Everything that draws the card
       (surface, border, radius, the state washes) lives on the wrapper. */
    .rowwrap {
      background: var(--surface); border: 1px solid var(--border);
      border-radius: var(--radius); transition: border-color 0.12s;
    }
    .row {
      position: relative;
      display: flex; align-items: center; gap: 12px;
      border-radius: var(--radius); padding: 14px 16px;
      text-align: left; width: 100%; color: inherit;
    }
    .hit {
      position: absolute; inset: 0; width: 100%;
      background: none; border: 0; border-radius: var(--radius); padding: 0;
    }
    .hit:focus-visible { outline: 2px solid var(--accent); outline-offset: -3px; }
    /* Above the hit area, and only this. Everything else on the row is text the
       button is meant to swallow the tap for. */
    .r-src a { position: relative; z-index: 1; }
    .rowwrap.collecting { background: rgba(60,190,110,0.10); border-color: var(--success); }
    /* Orange gets a border only, no wash: green has to stay the loudest thing on
       the page, and a shop mid-transition can have several rows waiting at once. */
    .rowwrap.waiting { border-color: rgba(240,165,0,0.55); }
    .r-body { flex: 1; min-width: 0; }
    .r-name { font-size: 16px; font-weight: 500; }
    .r-src { font-size: 12.5px; color: var(--muted); margin-top: 2px; }
    .r-load { display: flex; align-items: center; gap: 8px; margin-top: 4px; position: relative; z-index: 1; pointer-events: none; }
    .r-load .track { position: relative; width: 70px; height: 6px; border-radius: 3px; background: #262626; flex: none; }
    .r-load .fill { position: absolute; inset: 0 auto 0 0; background: var(--success); border-radius: 3px; max-width: 100%; }
    .r-load .usual { position: absolute; top: -2px; bottom: -2px; width: 2px; background: var(--text); opacity: .6; }
    .r-load .lbl { font-size: 11px; color: var(--dev); font-variant-numeric: tabular-nums; }
    .rowwrap.collecting .r-name { color: var(--success); }
    /* A tool with no gate can't be hand-run — the row is inert, and reads that
       way rather than looking like a control that ignores you. The dimming is on
       the wrapper, the deadening on the button: an inert row may still carry a
       link, and a link is not a control this page has any reason to refuse. */
    .rowwrap.inert { opacity: 0.62; }
    .rowwrap.inert .hit { pointer-events: none; }
    /* An unfinished layout locks the row's CONTROL. It cannot lock the row
       wholesale any more: the greying is opacity, opacity applies to children,
       and the one child that must stay lit is the link to the screen that
       finishes the layout. So the name and the chip grey; a line that is a link
       does not. */
    .rowwrap.locked .hit { pointer-events: none; }
    .rowwrap.locked .r-name,
    .rowwrap.locked .chip { opacity: 0.45; filter: grayscale(1); }
    .rowwrap.locked .r-src { opacity: 0.45; }
    .rowwrap.locked .r-src.pair { opacity: 1; }

    /* ── the chip ────────────────────────────────────────────────────────
       This replaces the switch that used to sit here. That switch was a SPAN
       mirroring "on" while the whole row carried the tap — an indicator drawn as
       a control, and drawn as the same control the collector card uses for real.
       Worse, it could only say two things, and the state worth saying is the
       third: a tool drawing power that lost the gate to something more recent.

       Colour is the severity axis, the words carry the specific. It is checked
       against the board LEDs (firmware/utils/StatusLed.h): green = working and
       red = broken agree across the pixel, this page and the bin light on the
       cyclone. Orange deliberately diverges — motion on a pixel, "no air here"
       on a chip — which is safe only because this page renders no transients, so
       the two can never describe the same moment. Every chip carries text and a
       dot as well as colour: a dim shop and a colour-blind woodworker both break
       a colour-only encoding. See docs/mockups/archived/shop-status-chips.html. */
    .chip {
      font-size: 12px; font-weight: 600; padding: 5px 12px; border-radius: 999px;
      flex-shrink: 0; white-space: nowrap;
      display: inline-flex; align-items: center; gap: 6px;
    }
    .chip::before {
      content: ''; width: 7px; height: 7px; border-radius: 50%;
      background: currentColor; flex: none;
    }
    .chip.go   { color: var(--success); background: rgba(60,190,110,0.16); }
    .chip.wait { color: var(--accent);  background: rgba(240,165,0,0.15); }
    .chip.bad  { color: var(--danger);  background: rgba(217,68,68,0.15); }
    /* Idle is the absence of a story: hollow, so a shelf of sleeping tools stays
       quiet and the row that matters carries all the colour on the page. */
    .chip.off  { color: var(--muted); background: transparent; border: 1px solid var(--border); }
    .chip.off::before { background: transparent; border: 1px solid var(--muted); }

    /* The card has no switch any more (2026-10-03); the chip sits alone. Was: it was a real button that did
       what it looked like, so the chip stacked above it. */
    .ccol { display: flex; flex-direction: column; align-items: flex-end; gap: 7px; flex-shrink: 0; }

    /* toggle */

    .setup {
      display: flex; align-items: center; justify-content: center; gap: 6px;
      color: var(--muted); font-size: 13px; text-decoration: none;
      padding: 22px 0 4px;
    }
    .setup svg { width: 15px; height: 15px; }

    .attn { margin: 0 0 12px; border: 1px solid var(--danger); border-radius: 12px; overflow: hidden;
            background: var(--surface); }
    .attn.warnonly { border-color: var(--accent); }
    .attn-h { display: flex; justify-content: space-between; padding: 8px 12px; font-size: 11px;
              font-weight: 700; letter-spacing: .06em; text-transform: uppercase;
              background: rgba(217,68,68,.14); color: #ff8a8a; }
    .attn.warnonly .attn-h { background: rgba(240,165,0,.12); color: var(--accent); }
    .prob { display: grid; grid-template-columns: 10px 1fr; gap: 10px; padding: 10px 12px;
            border-top: 1px solid var(--border, #333); }
    .sev { width: 10px; height: 10px; border-radius: 50%; background: var(--danger); margin-top: 5px; }
    .prob.warn .sev { background: var(--accent); }
    .p-what { font-weight: 600; }
    .p-why { color: var(--muted); font-size: 13px; margin-top: 2px; line-height: 1.4; }
    .p-meta { display: flex; gap: 12px; margin-top: 6px; font-size: 12px; color: var(--muted); }
    .p-meta a { color: var(--accent); text-decoration: none; }
    .conn { margin: 0 0 12px; padding: 10px 12px; border: 1px solid var(--danger); border-radius: 12px;
            background: rgba(217,68,68,.1); font-size: 13px; line-height: 1.45; }
    .conn b { color: #ff8a8a; }
    .ctlerr {
      font-size: 13px; color: var(--danger); margin: 0 8px 10px; line-height: 1.5;
    }
    /* Three across, not two. At 375px a 14px label plus an 18px icon no longer
       fits, and "Shop layout" wrapped to two lines while its neighbours stayed on
       one — a ragged row. Everything here is a notch smaller so all three labels
       stay single-line on the narrowest phone we target. */
    /* A GRID, not a flex row: four destinations at 13px with an icon each are
       wider than a phone, and flex:1 on a nowrap label cannot shrink below its
       own text — so the last one hung off the right edge of a 375px screen (found
       2026-08-22, once /gates made it four).
       auto-fit rather than a fixed 2x2: this column is capped at 460px, so four
       entries land two-by-two at every width, but the fifth entry — or the fourth
       going away again — re-flows on its own instead of needing this rule edited
       to match. */
    .nav { display: grid; grid-template-columns: repeat(auto-fit, minmax(150px, 1fr));
           gap: 8px; margin-top: 18px; }
    .nav a { display: flex; align-items: center; justify-content: center; gap: 7px;
             padding: 12px 6px; border: 1px solid var(--border); border-radius: var(--radius);
             color: var(--muted); text-decoration: none; font-size: 13px; white-space: nowrap; }
    .nav a svg { width: 17px; height: 17px; flex: none; }
    .empty {
      text-align: center; color: var(--muted); padding: 48px 20px;
    }
    .empty a { color: var(--accent); }

    /* Layout isn't finished — nothing here may drive a gate or the collector. */
    .incomplete {
      display: flex; flex-direction: column; gap: 10px;
      background: color-mix(in srgb, var(--danger) 12%, var(--surface));
      border: 1px solid var(--danger); color: var(--danger);
      border-radius: var(--radius); padding: 14px 16px; margin-bottom: 18px;
      font-size: 13.5px; line-height: 1.45;
    }
    .incomplete a {
      align-self: flex-start; color: #fff; background: var(--danger);
      border-radius: 8px; padding: 6px 12px; font-size: 13px;
      text-decoration: none; font-weight: 600;
    }
    /* Applied to the CONTROLS, not to the cards around them.
       It used to grey out the whole collector card and the whole tool list, which
       was fine while everything in there drove hardware. It no longer is: those
       cards now carry links to the setup screens, and an unfinished layout is
       precisely when someone needs them. A link switches nothing on. */
    .locked { opacity: 0.45; pointer-events: none; filter: grayscale(1); }
  `],
  template: `
    <div class="top">
      <span class="shop">{{ shopName }}</span>
      <span class="dot" [class.live]="collectorOn"></span>
    </div>

    <ng-container *ngIf="tools.length; else noShop">
      <!-- An unfinished shop must not drive hardware: everything below is inert
           until the layout is whole (see the ready check). -->
      <div class="incomplete" *ngIf="!ready">
        <span>Shop layout incomplete — {{ notReadyReason }} Nothing can be switched on until it’s sorted out.</span>
        <a [routerLink]="fixLink">Finish setup →</a>
      </div>
      <!-- Saved with problems (D-88): the shop runs, and this says what may not. -->
      <div class="incomplete" *ngIf="ready && layoutWarn">
        <span>{{ layoutWarn }}</span>
        <a routerLink="/build">Fix the layout →</a>
      </div>

      <p class="ctlerr" *ngIf="error" role="alert">{{ error }}</p>

      <!-- The brain itself not answering is the first problem, and the only one
           that can be shown when it is the cause: everything below is then the
           last thing seen, not the current state. -->
      <div class="conn" *ngIf="unreachable" role="alert">
        <b>Can't reach the controller.</b> What's below is the last thing it said
        ({{ lastSeenAgo }}) and may be wrong. Tools run on their own if it has
        power; check its power and WiFi.
      </div>

      <!-- Anything asked for that is not happening, worded by the device. Never
           dismissible: it leaves when its cause does (docs/mockups/archived/problems.html). -->
      <div class="attn" *ngIf="problems.length" [class.warnonly]="!hasBad" role="alert">
        <div class="attn-h"><span>Needs attention</span><span>{{ problems.length }}</span></div>
        <div class="prob" *ngFor="let p of problems" [class.warn]="p.severity === 'warn'">
          <span class="sev"></span>
          <div>
            <div class="p-what">{{ p.what }}</div>
            <div class="p-why">{{ p.why }}</div>
            <div class="p-meta">
              <span *ngIf="p.duration">{{ p.duration }}</span>
              <a routerLink="/boards/log">Brain log →</a>
              <a *ngIf="p.code === 'plug-unreachable' || p.code === 'plug-replaced'" routerLink="/plugs">Plugs →</a>
              <a *ngIf="p.code === 'board-offline'" routerLink="/boards">Boards →</a>
            </div>
          </div>
        </div>
      </div>

      <!-- One block per airflow system, in the order the shop layout draws them
           top to bottom. A blower and the tools that breathe through it belong
           together: which collector a tool runs is the single most useful thing
           this page knows about it, and a flat list threw it away. -->
      <div class="sys" *ngFor="let g of groups">
        <div class="collector" *ngIf="g.id"
             [class.locked]="!ready"
             [class.running]="collectorChipTone(g) === 'go'"
             [class.warn]="collectorChipTone(g) === 'wait'"
             [class.bad]="collectorChipTone(g) === 'bad'">
          <button class="chit" type="button" *ngIf="canSwitch(g)"
                  (click)="toggleCollector(g)"
                  [attr.aria-pressed]="g.manual"
                  [attr.aria-label]="collectorTapLabel(g)"></button>
          <span class="cyc">
            <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.7"
                 stroke-linecap="round" stroke-linejoin="round">
              <path d="M13 5a7 7 0 1 0 6 7"/><path d="M12 8a4 4 0 1 1-4 4"/>
              <circle cx="12" cy="12" r="1.2" fill="currentColor" stroke="none"/>
            </svg>
          </span>
          <div class="c-body">
            <div class="c-name">{{ g.name }}</div>
            <!-- The same line, twice: as a link when the fix is a screen away,
                 as plain text otherwise. A collector's outlet could be paired
                 nowhere but the build canvas until 2026-08-25 — so the one thing
                 this card cannot do anything about was also the one thing it
                 wouldn't tell you how to fix. -->
            <a class="c-sub" *ngIf="g.noPlug && g.collectorId"
               [routerLink]="['/tools']" [queryParams]="{ el: g.collectorId }"
               [title]="'Pair a smart outlet with ' + g.name + ', so DustGate can start it'"
               >{{ collectorSub(g) }}</a>
            <div class="c-sub" *ngIf="!(g.noPlug && g.collectorId)">{{ collectorSub(g) }}</div>
          </div>
          <div class="ccol">
            <!-- State, on the same axis as the tool rows: is this thing moving
                 air? Note there is no "Waiting" here — a blower is never
                 out-voted, it runs or it doesn't, so orange goes to Blocked. -->
            <span class="chip" [class]="'chip ' + collectorChipTone(g)">{{ collectorChipText(g) }}</span>
            <!-- No SWITCH here: the card is a button like a tool row (the whole card is the tap), with this chip for state.
                 (jeff, 2026-10-03 removed a switch because a hand-run blower and a tool each had their own idea of what "off"
                 meant. Since then a hand-started blower stays on until a person stops it, and using another tool releases
                 a hand-switched one, so a hand run has one owner and a clear end. Approved 2026-10-06,
                 docs/mockups/collector-manual.html.) -->
          </div>
        </div>

        <!-- No card, because there is no collector to card. Named rather than
             silently mixed in: these tools cannot collect, and the readiness
             banner above says why. -->
        <div class="orphan" *ngIf="!g.id">{{ g.name }}</div>

        <div class="label">Tools</div>
        <div class="rows">
          <!-- The ROW is a button — tapping it hand-runs the tool — but its text
               is no longer INSIDE that button, because one line of the text is a
               link and a button cannot contain one. The button is a transparent
               hit area under the text instead; it carries its own label, since it
               no longer has any of its own. -->
          <div class="rowwrap" *ngFor="let t of g.tools"
               [class.collecting]="toolChipTone(t, g) === 'go'"
               [class.waiting]="toolChipTone(t, g) === 'wait'"
               [class.locked]="!ready"
               [class.inert]="t.orphan">
            <div class="row">
              <button class="hit"
                      [disabled]="t.orphan"
                      (click)="toggle(t)"
                      [attr.aria-pressed]="t.on"
                      [attr.aria-label]="(t.on ? 'Stop ' : 'Run ') + t.name"></button>
              <div class="r-body">
                <div class="r-name">{{ t.name }}</div>
                <!-- Not shown as a link on an orphan — its subtitle is about the
                     LAYOUT, and an outlet would not help it. -->
                <div class="r-src" *ngIf="!pairable(t)">{{ sourceLine(t, g) }}</div>
                <div class="r-src pair" *ngIf="pairable(t)">{{ sourceLead(t)
                  }}<a [routerLink]="['/tools']" [queryParams]="{ el: t.id }"
                       [title]="'Pair a smart outlet with ' + t.name + ', so it starts collection on its own'"
                       >{{ pairHint }}</a>{{ sourceTail(t, g) }}</div>
                <!-- Developer mode: the load of this tool's bus gate on its last move. Logged, not judged (jeff,
                     2026-11-01), so it never turns amber. -->
                <div class="r-load" *ngIf="loadOf(t) as l" [title]="l.name + ': peak load of its last move'">
                  <span class="track"><span class="fill" [style.width.%]="l.last"></span>
                    <span class="usual" *ngIf="l.usual !== null" [style.left.%]="l.usual"></span></span>
                  <span class="lbl">{{ l.name }} · {{ l.last }}%<ng-container *ngIf="l.usual !== null"> · usual {{ l.usual }}</ng-container></span>
                </div>
              </div>
              <span class="chip" [class]="'chip ' + toolChipTone(t, g)">{{ toolChipText(t, g) }}</span>
            </div>
          </div>
          <div class="rows-empty" *ngIf="!g.tools.length">Nothing plumbed into this one yet.</div>
        </div>
      </div>

      <!-- The way out of the Live view. Since / forwards straight here, the
           switcher has to live on the page it leaves — and that includes
           Settings, which had a route and a back button but nothing anywhere in
           the app pointing at it. -->
      <div class="nav">
        <a routerLink="/build">
          <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.7"
               stroke-linecap="round" stroke-linejoin="round">
            <path d="M4 8h9M17 8h3"/><circle cx="15" cy="8" r="2"/>
            <path d="M4 16h4M12 16h8"/><circle cx="10" cy="16" r="2"/>
          </svg>
          Shop layout
        </a>
        <a routerLink="/tools">
          <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.7"
               stroke-linecap="round" stroke-linejoin="round">
            <rect x="4" y="4" width="16" height="16" rx="3"/>
            <circle cx="9.5" cy="11" r="1.1" fill="currentColor" stroke="none"/>
            <circle cx="14.5" cy="11" r="1.1" fill="currentColor" stroke="none"/>
            <path d="M9 16h6"/>
          </svg>
          Tools
        </a>
        <!-- Gate calibration used to be reachable only by finding the gate on the
             build canvas and tapping it — a layout tool, opened with a wrench in
             your other hand. Recalibrating a knocked valve is a shop-floor errand,
             so it gets an entry where the app already puts "go somewhere else". -->
        <a routerLink="/gates">
          <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.7"
               stroke-linecap="round" stroke-linejoin="round">
            <!-- A butterfly valve seen edge-on: a duct, and a disc across it at an
                 angle. The gate glyph the canvas uses is a dot on a line, which at
                 17px in a nav bar is indistinguishable from the layout icon. -->
            <path d="M4 7h16M4 17h16"/>
            <path d="M8 16.5L16 7.5"/>
            <circle cx="12" cy="12" r="1.5" fill="currentColor" stroke="none"/>
          </svg>
          Gates
        </a>
        <!-- Boards had a route and a screen and nothing pointing at it: the only way
             in was the build canvas (right-click a board → Board setup…) or typing
             the URL. That is the wrong shape for the errands it carries — pairing a
             new board, checking which one is not answering, unpairing one that has
             gone — none of which are layout work. -->
        <a routerLink="/boards">
          <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.7"
               stroke-linecap="round" stroke-linejoin="round">
            <!-- The board as the canvas draws it: a module with a strip of ports on
                 its underside. The ports are the whole identity — a plain rounded
                 rect at 17px is every other icon in the app. -->
            <rect x="3.5" y="5" width="17" height="10" rx="2.5"/>
            <path d="M7 15v2.5M12 15v2.5M17 15v2.5"/>
          </svg>
          Boards
        </a>
        <!-- Plugs, which this nav lacked (review §3.3): the same destinations as the canvas menu and Settings (nav.ts). -->
        <a routerLink="/plugs">
          <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.7"
               stroke-linecap="round" stroke-linejoin="round">
            <rect x="5" y="4" width="14" height="16" rx="4"/>
            <path d="M10 9v3M14 9v3"/><circle cx="12" cy="15.5" r="1" fill="currentColor" stroke="none"/>
          </svg>
          Plugs
        </a>
        <a routerLink="/settings">
          <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.7"
               stroke-linecap="round" stroke-linejoin="round">
            <!-- A cog, not a sunburst: the first draft was a hub plus eight
                 detached rays, which at 17px read as a sun. The outer ring is what
                 makes it a gear — the ticks are teeth crossing a rim, not rays. -->
            <circle cx="12" cy="12" r="7.4"/>
            <circle cx="12" cy="12" r="2.9"/>
            <path d="M12 2.8v2.3M12 18.9v2.3M2.8 12h2.3M18.9 12h2.3
                     M5.5 5.5l1.6 1.6M16.9 16.9l1.6 1.6M5.5 18.5l1.6-1.6M16.9 7.1l1.6-1.6"/>
          </svg>
          Settings
        </a>
      </div>
    </ng-container>

    <ng-template #noShop>
      <div class="empty">
        <!-- Before the first answer, no tools is not "no shop": it offered to set the shop up over one that exists
             (review §2.5). "No shop configured yet" is said only after the brain answered that it has none. -->
        <p *ngIf="reading && !loadFailed">Reading your shop…</p>
        <ng-container *ngIf="loadFailed; else noLayout">
          <p>Can't read your shop's layout — {{ loadFailed }}. Trying again…</p>
        </ng-container>
        <ng-template #noLayout>
          <ng-container *ngIf="!reading">
            <p>No shop configured yet.</p>
            <p><a routerLink="/build">Set up your shop →</a></p>
          </ng-container>
        </ng-template>
        <!-- The nav above is inside the has-tools branch, so without this a device
             with no layout — the one most likely to need Forget WiFi — has no way
             to reach Settings at all. -->
        <p><a routerLink="/settings">Settings</a></p>
      </div>
    </ng-template>
  `,
})
export class LiveViewComponent implements OnInit, OnDestroy {
  shopName = 'The Shop';
  /** One block per airflow system, in shop-layout order. */
  groups: SystemGroup[] = [];
  /** Every tool across every system, flat. Kept because the shop-wide questions —
   *  is anything running, is the layout ready — are still shop-wide. */
  tools: ToolRow[] = [];
  collectorOn = false;
  /** The blower is still on, but only to finish clearing the ducts — every tool is
   *  already off. Firmware has always published this (TopologyRuntime::writeStatus);
   *  until now the view ignored it and showed "Collecting · " with nothing after the
   *  separator, since there's no active tool left to name. */
  collectorCoasting = false;
  activeName = '';
  /** False while the saved layout is unfinished — the build canvas lets you save a
   *  work-in-progress shop, so this view is where that gets enforced: no gate and
   *  no collector moves until it's whole. */
  ready = true;
  notReadyReason = '';
  /** The saved layout's problems, when it has any: the tools, gates, plugs, clamps and boards that may not work (D-88). Not a reason to stop the shop. */
  layoutWarn = '';
  /** Last control failure, shown inline. A tap that silently does nothing is the
   *  exact failure mode this view just had. */
  error = '';
  /** The device's own list of what is wrong, as rows. */
  problems: ProblemRow[] = [];
  hasBad = false;
  /** Two polls in a row failed — the brain isn't answering. */
  unreachable = false;
  private readonly statusPoll = new QuietPoll('Live · status refresh');
  /** The layout could not be read, and why — distinct from "no shop yet" (a 404). */
  loadFailed = '';
  lastSeenAgo = '';
  private failedPolls = 0;
  private lastOkMs = 0;
  /** Where "Finish setup" goes — the gate pass when that's what's missing, the canvas
   *  otherwise. Sending someone to the layout to fix a calibration would just confuse. */
  fixLink = '/build';

  private poll: ReturnType<typeof setInterval> | null = null;
  private busy = false;

  constructor(private api: ApiService, private devMode: DevModeService) {}

  // ── developer mode: each tool's bus gate, with its last move's load (2026-11-01) ──
  dev = false;
  private devSub: Subscription | null = null;
  private shopDoc: Topology | null = null;
  private busByGate = new Map<string, BusServoState>();   // "controllerId:number" → its report
  /** The load meter for a tool's bus gate, in developer mode only: its last move's peak against its usual. */
  loadOf(t: ToolRow): { name: string; last: number; usual: number | null } | null {
    if (!this.dev || !this.shopDoc) return null;
    const g = busGatesOfMachine(this.shopDoc as never, t.id)[0];
    const st = g ? this.busByGate.get(`${g.controllerId}:${g.bus}`) : undefined;
    return g && st && st.moves ? { name: g.name, last: st.peak, usual: usualLoad(st.history) } : null;
  }
  private async refreshBus(): Promise<void> {
    if (!this.dev) return;
    try {
      const nodes = await this.api.getNodes();
      this.busByGate = new Map(nodes.flatMap((n) => (n.bus ?? []).map((b) => [`${n.id}:${b.id}`, b] as [string, BusServoState])));
    } catch { /* a missed read leaves the last meters; the next poll tries again */ }
  }

  async ngOnInit(): Promise<void> {
    // No whenReady() here: every request waits for the API key itself, and gives up as "didn't answer" (api.service).
    this.devMode.load();
    this.devSub = this.devMode.on$.subscribe((on) => { this.dev = on; void this.refreshBus(); });
    await this.loadTopology();
    await this.refresh();
    // STARTED UNCONDITIONALLY, and that is the fix rather than a detail.
    //
    // This used to sit after a `return` in a catch, so ONE failed fetch — a
    // device still booting, a transient 404, a dropped request — left the
    // daily-driver screen empty with no retry and no poll. The only way back was
    // a manual page reload, on the screen someone is most likely to be looking
    // at with their hands full.
    this.poll = setInterval(() => { void this.tick(); }, POLL_MS);
  }

  /** Read the layout, or leave us in the empty state. Retried by tick() for as
   *  long as we have no tools, so a device that comes up late is picked up. */
  /** True until the brain has answered the first read, either way. */
  reading = true;
  private async loadTopology(): Promise<void> {
    let doc: Topology | null = null;
    try {
      doc = await this.api.getTopology();
      this.loadFailed = '';
      this.reading = false;
    } catch (e) {
      this.reading = false;
      this.tools = [];      // not configured yet, or not answering yet
      // Only a 404 is "no shop yet". Anything else used to show "No shop configured yet — Set up your shop" over a shop
      // that exists and a brain that just didn't answer (2026-10-17). Retried by tick() either way.
      const st = (e as { status?: number })?.status;
      if (st !== 404) {
        if (!this.loadFailed) reportFailure('Live · load the layout', e, failureReason(e));
        this.loadFailed = failureReason(e);
      } else this.loadFailed = '';
      return;
    }
    // Deliberately OUTSIDE the try. A parse failure here is a bug in our own
    // reader, not an absent shop, and swallowing it as "no topology configured"
    // is what would hide it — the empty state looks identical either way.
    const topo = toShop(doc);
    if (topo) { this.shopDoc = topo as unknown as Topology; this.parseTopology(topo as unknown as Topology); }
  }

  /** One poll. Picks the layout up first if we still haven't got one. */
  private async tick(): Promise<void> {
    if (!this.tools.length) await this.loadTopology();
    await this.refresh();
    await this.refreshBus();
  }

  ngOnDestroy(): void {
    if (this.poll) clearInterval(this.poll);
    this.devSub?.unsubscribe();
  }

  /**
   * The line under the blower's name: ONLY what the chip beside it cannot carry.
   *
   * The chip says the state now, so repeating it here ("Collecting" over
   * "Collecting · Table Saw") spends the one line that could have said something
   * useful on saying the same word twice. What is left is the detail: which tool
   * has the air, why a blower is running with nothing on it, what to do about a
   * fault.
   */
  collectorSub(g: SystemGroup): string {
    // Not "no outlet paired" — that names the state and stops. The one line
    // this card has says the state AND the fix in the same breath, and IS the
    // way there (the template links it), which is what a second line of link
    // text used to be spent on.
    if (g.noPlug) return 'Manual · ' + this.pairHint;
    // The one hard rule this project has. Said plainly, because a blower running
    // into a sealed system is the thing you stop what you are doing to fix.
    if (g.deadHead) return 'Running with nothing open — stop it';
    // Show the reading. The number is what lets someone tell "the breaker went"
    // from "the app is confused", and it is the first thing they would ask for.
    if (this.collectorChip(g) === 'notstarting') {
      return 'Switched on, drawing ' + Math.round(g.plugWatts) + ' W — check its switch and breaker';
    }
    if (this.collectorChip(g) === 'plugoffline') return "Its outlet isn't answering — it may still be running";
    if (!this.ready && g.tools.some(t => t.on)) {
      const asking = g.tools.find(t => t.on)?.name ?? 'A tool';
      return asking + ' is asking — the layout isn\'t finished';
    }
    if (!g.on) return this.canSwitch(g) ? 'Tap to run it, or switch a tool on' : 'Nothing is asking for it';
    // Both of these are said out loud because a blower running with every tool
    // off otherwise reads as a stuck relay, and someone goes looking for a fault
    // instead of waiting the few seconds out.
    if (g.coasting) return 'Every tool is off — clearing the ducts';
    // A hand run says how it ends, because it is the one thing here that does NOT end on its own: the brain never
    // presses OFF for a blower it did not start, and a tool stopping does not stop it either.
    if (g.manual && !g.activeName) return 'Running by hand — stays on until you stop it';
    if (g.manual) return 'Running by hand · ' + g.activeName + ' has the air';
    if (this.canSwitch(g) && g.activeName) return g.activeName + ' has the air · tap to keep it on after';
    return g.activeName || 'Running';
  }

  /**
   * The collector card's state, same axis rephrased for a blower: is it moving
   * air?
   *
   * There is deliberately no "Waiting" — a blower is never out-voted, it runs or
   * it doesn't. Orange goes to `blocked` instead, which carries the same feeling:
   * something wants air and isn't getting it.
   *
   * NOT here, because the device cannot know them yet: "not starting" (commanded
   * on, plug reporting no current) and "plug offline". Collector plugs are
   * switched, never polled — SmartOutletControl.h is explicit that they are
   * "switchable Shelly outlets… rather than power sensors" — so `collectorOn`
   * is what we COMMANDED, not what is happening. Until the plug is polled for
   * watts this card cannot tell a running blower from a tripped breaker, and it
   * must not pretend otherwise by inventing a chip for it.
   */
  collectorChip(g: SystemGroup): CollectorChip {
    if (g.noPlug)   return 'noplug';
    if (g.deadHead) return 'deadhead';
    // The plug disagreeing with the command outranks everything below: a blower
    // we think is collecting while nothing draws is the worst thing this page
    // can get wrong, and it looks identical to working unless we say so.
    if (g.plug === 'notStarting') return 'notstarting';
    // Unreachable is NOT an accusation — the blower may well be running. But it
    // is only worth mentioning while we are asking it to run; an idle plug we
    // can't reach is tomorrow's problem.
    if (g.plug === 'unknown' && g.on && !g.coasting) return 'plugoffline';
    // Asked for, and can't be given: a tool is drawing here while the layout is
    // unfinished. Only worth saying when something actually wants air — an idle
    // shop mid-setup is just idle.
    if (!this.ready && g.tools.some(t => t.on)) return 'blocked';
    if (g.coasting) return 'coasting';
    if (!g.on)      return 'idle';
    return g.manual ? 'byhand' : 'collecting';
  }

  collectorChipText(g: SystemGroup): string {
    switch (this.collectorChip(g)) {
      case 'notstarting':  return 'Not starting';
      case 'plugoffline':  return 'Outlet offline';
      case 'noplug':     return 'No outlet';
      case 'deadhead':   return 'Dead-headed';
      case 'blocked':    return 'Blocked';
      case 'coasting':   return 'Coasting';
      case 'byhand':     return 'Running by hand';
      case 'collecting': return 'Collecting';
      default:           return 'Idle';
    }
  }

  collectorChipTone(g: SystemGroup): string {
    switch (this.collectorChip(g)) {
      case 'deadhead':
      case 'notstarting':
      case 'plugoffline':       return 'bad';
      case 'blocked':
      case 'noplug':            return 'wait';
      case 'byhand':
      case 'collecting':        return 'go';
      default:                  return 'off';
    }
  }

  // ── chips ────────────────────────────────────────────────────────────────
  //
  // ONE question: is air reaching this tool? Auto-vs-manual is a settings fact
  // and lives in the subtitle — mixing it into this axis is exactly what made
  // the switch that used to sit here unreadable.

  /**
   * @returns the tool row's state on the air-reaching-it axis.
   *
   * Winning the routing vote is NOT the same as getting air. A tool can hold a
   * wide-open path to a blower that is not turning — and rendering that green
   * would be the same lie the collector card used to tell, just moved one row
   * down. So a confirmed dead blower strips every tool under it back to
   * "No suction".
   *
   * Only a CONFIRMED one. An unreachable plug leaves the blower's state unknown,
   * and a shop whose collector has no plug at all starts it by hand and has air
   * — neither is an accusation, and neither changes this row.
   */
  toolChip(t: ToolRow, g?: SystemGroup): ToolChip {
    if (t.orphan)      return 'nogate';
    if (!t.on)         return 'idle';
    if (!t.collecting) return 'waiting';
    return g?.plug === 'notStarting' ? 'nosuction' : 'collecting';
  }

  toolChipText(t: ToolRow, g?: SystemGroup): string {
    switch (this.toolChip(t, g)) {
      case 'nogate':     return 'No gate';
      case 'collecting': return 'Collecting';
      case 'nosuction':  return 'No suction';
      case 'waiting':    return 'Waiting';
      default:           return 'Idle';
    }
  }

  toolChipTone(t: ToolRow, g?: SystemGroup): string {
    switch (this.toolChip(t, g)) {
      case 'collecting': return 'go';
      case 'nosuction':
      case 'waiting':
      case 'nogate':     return 'wait';
      default:           return 'off';
    }
  }

  /**
   * The line under the name: how this tool is driven, and — when it is running
   * and getting nothing — WHY.
   *
   * Naming the winner is the point. "Waiting" alone leaves you hunting the list
   * for whatever took the gate; naming it makes the next action obvious, because
   * the answer is always "go and switch that one off".
   */
  sourceLine(t: ToolRow, g?: SystemGroup): string {
    return this.sourceHow(t) + this.sourceTail(t, g);
  }

  /**
   * Whether this row's line is a LINK — the unpaired case, where the whole
   * reason it says anything is that a screen elsewhere fixes it.
   *
   * Same condition the standalone "Pair an outlet →" link carried before the
   * two collapsed into one line: paired tools have nothing to fix, and an
   * orphan's problem is the layout, which an outlet would not help.
   */
  pairable(t: ToolRow): boolean { return !t.auto && !t.orphan; }

  /** The words the link itself is made of, so the two renderings can't drift. */
  readonly pairHint = 'pair an outlet to automate';

  /** What comes before the link on a pairable row. */
  sourceLead(t: ToolRow): string {
    return (t.manual ? 'Switched on by hand' : 'Manual') + ' · ';
  }

  /**
   * How it came on. `manual` is the device's own account and beats our guess
   * from the layout; absent (the mock never sends it) falls back to whether a
   * plug exists at all, which is what this line has always said.
   *
   * "Manual" alone says what, never why — and the why is a setup fact the reader
   * can act on: nothing is paired, so nothing can sense this tool starting. Say
   * the FIX rather than the fact, in the line that's already there. Said on
   * every unpaired row, not just an unexpected one.
   */
  private sourceHow(t: ToolRow): string {
    if (t.orphan) return 'Not plumbed into a system yet';
    if (this.pairable(t)) return this.sourceLead(t) + this.pairHint;
    return t.manual ? 'Switched on by hand'
                    : (t.on ? 'Auto · sensing power' : 'Auto');
  }

  /**
   * What follows the "how", whether or not the how is a link — so the link can
   * be one element in the middle of the line and this can be the text after it.
   */
  sourceTail(t: ToolRow, g?: SystemGroup): string {
    if (t.orphan) return '';

    if (t.collecting) {
      // Its gate is open and the blower is not turning: the fault is upstairs,
      // so say so here rather than leaving someone to check this tool.
      // A blower DustGate cannot switch is run by hand: nobody commanded it, so "isn't running" reads as a fault.
      // Say what to do instead (the device raises the same ask as `collector-needs-start`).
      if (g?.plug === 'notStarting') return g.noPlug ? ' · turn on ' + g.name : ' · ' + g.name + " isn't running";
      // A machine is ONE box however many ports it has, so a lost overarm does
      // not get its own row or its own chip — but it is still worth saying.
      return t.partial ? ' · second port is shut' : '';
    }
    if (!t.on) return '';

    const winner = g?.activeName;
    if (winner && winner !== t.name) return ' · ' + winner + ' has the gate';
    // On, not collecting, and nothing else won either: the blower for this
    // system isn't running yet, or the layout won't let it.
    return ' · no clear path to the collector';
  }

  /** Can the brain switch this blower at all? An outlet or an RF remote (`noPlug` is the negation, worked out from the
   *  layout). Not every state of the card is a control: no controls where nothing could be pressed. */
  canSwitch(g: SystemGroup): boolean { return !!g.id && !g.noPlug; }

  collectorTapLabel(g: SystemGroup): string {
    return g.manual ? 'Stop ' + g.name : (g.on ? 'Keep ' + g.name + ' on after the tools stop' : 'Run ' + g.name);
  }

  /** Tap the card. A hand run is the person's: tapping again ends it. With only tools running the same tap hands the
   *  run to the person (keep it on after they stop). Stopping a hand run while a tool still asks leaves the blower
   *  on for that tool — the brain only drops the person's claim. */
  async toggleCollector(g: SystemGroup): Promise<void> {
    if (this.busy || !this.ready || !this.canSwitch(g)) return;
    this.busy = true;
    this.error = '';
    try {
      await this.api.setCollectorManual(!g.manual, g.id);
      g.manual = !g.manual;
      await this.refresh(true);
    } catch (e) {
      this.error = "Couldn't switch " + g.name + ' — ' + whyFailed(e) + '. Nothing was changed.';
    } finally {
      this.busy = false;
    }
  }

  async toggle(t: ToolRow): Promise<void> {
    // An orphan has no gate to open, so there is nothing to hand-run into. The
    // row is already inert in the template; this is the backstop.
    if (this.busy || !this.ready || t.orphan) return;
    this.busy = true;
    this.error = '';
    try {
      await this.api.setMachineManual(t.id, !t.on);
      // Optimistic, then confirmed: the device answers the POST before its main
      // loop has routed, so the authoritative state comes from the refresh.
      t.on = !t.on;
      await this.refresh(true);
    } catch (e) {
      this.error = "Couldn't run " + t.name + ' — ' + whyFailed(e) + '. Nothing was switched.';
    } finally {
      this.busy = false;
    }
  }

  private async refresh(force = false): Promise<void> {
    if (this.busy && !force) return;
    try {
      this.applyStatus(await this.api.getStatus());
      this.statusPoll.ok();
      this.failedPolls = 0;
      this.unreachable = false;
      this.lastOkMs = Date.now();
    } catch (e) {
      this.statusPoll.fail(e);
      // Keep the last known state on screen, but SAY it is the last known state
      // once it isn't a blip: a quiet board and a dead one look the same otherwise.
      if (++this.failedPolls >= 2) {
        this.unreachable = true;
        const s = Math.round((Date.now() - this.lastOkMs) / 1000);
        this.lastSeenAgo = this.lastOkMs ? (s < 90 ? s + 's ago' : Math.round(s / 60) + 'm ago') : 'never';
      }
    }
  }

  private applyStatus(status: TopologyStatus): void {
    const st = status.tools ?? {};
    // `machines`, not `reachable`. `reachable` is keyed by PORT id, so looking a
    // MACHINE up in it returns undefined for any tool whose port id differs from
    // its own — which is every shop-schema layout. Every row read as "not
    // collecting", forever. `machines` is the rolled-up per-machine verdict the
    // device has published all along, and it distinguishes a lost supplemental
    // port (partial) from a lost primary (stripped), which a boolean can't.
    const verdict = status.machines ?? {};
    const reach = status.reachable ?? {};
    for (const t of this.tools) {
      t.on = !!st[t.id]?.active;
      t.manual = st[t.id]?.manual === true;
      const v = verdict[t.id];
      if (v) {
        t.collecting = v.status !== 'stripped';
        t.partial    = v.status === 'partial';
      } else {
        // No verdict for this machine: it wasn't in the routing pass at all,
        // which for an active tool means it got nothing. Fall back to the port
        // map, which answers when the machine's id is its port's (the app's default).
        t.collecting = reach[t.id] === true;
        t.partial = false;
      }
    }
    this.collectorOn = !!status.collectorOn;
    this.problems = problemRows(status.problems, (type, id) =>
      type === 'system' ? (this.groups.find(g => g.id === id)?.name ?? id) : id);
    this.hasBad = this.problems.some(p => p.severity === 'bad');
    this.collectorCoasting = !!status.collectorCoasting;
    this.activeName = this.tools.find(t => t.collecting)?.name ?? '';

    // Per-blower truth if the device sends it — both the firmware and the model
    // always have. A device that doesn't falls back to the shop-wide pair, which
    // is exactly right for a one-system shop and the best available guess
    // anywhere else; the alternative is showing nothing.
    const per = status.systems;
    for (const g of this.groups) {
      const s = per?.[g.id];
      g.on = s ? !!s.collectorOn : this.collectorOn;
      g.coasting = s ? !!s.coasting : this.collectorCoasting;
      g.manual = !!s?.manual;
      // Firmware-only; the mock has no analogue, so this is simply never true in
      // demo rather than being faked into one.
      g.deadHead = s?.deadHeadRisk === true;
      // The verdict lives in the shared model, not here — the same function the
      // mock and the demo use, so all three agree by construction.
      g.plug = collectorPlugState(s?.plug, g.on);
      g.plugWatts = s?.plug?.watts ?? 0;
      g.activeName = g.tools.find(t => t.collecting)?.name ?? '';
    }
  }

  /** The shop has to be free of always-open leaks AND have every servo gate calibrated
   *  before it may run: an uncalibrated gate is as unsafe as a leak — we'd be driving to
   *  positions nobody has checked. A layout saved with problems still runs (D-88): the
   *  brain leaves alone what it can't drive, and `layoutWarn` names what may not work. */
  private checkReady(topo: Topology): void {
    let reason = '';
    this.fixLink = '/build';
    try {
      const v = validateShop(topo);
      // In the shop's words, as the canvas says it (layout-warning.ts); the validator's own text goes to the console.
      // Logged once per new warning, not on every read: this runs each time the layout is read.
      const warn = v.ok ? '' : layoutWarning(topo as unknown as ShopDoc, v.errors);
      if (warn && warn !== this.layoutWarn) reportNote('Live · the saved layout has problems', warn, { issues: v.errors });
      this.layoutWarn = warn;
      {
        // Per system — a leak is a statement about one blower's ducts, and
        // airflowIssues handed a whole shop would find no elements at the root
        // and report all-clear. See systemViews().
        const leaks = systemViews(topo as unknown as ShopDoc).flatMap(view => airflowIssues(view));
        const unset = configurableSelectorsOf(topo).filter(s => !isCalibrated(s));
        const open = leaks.filter(l => l.kind === 'always-open');
        const shared = leaks.filter(l => l.kind === 'co-open');
        if (open.length) {
          const names = open.map(l => l.name).join(', ');
          reason = `${names} ${open.length === 1 ? 'has' : 'have'} no gate between ${open.length === 1 ? 'it' : 'them'} and the collector, so suction would leak there.`;
        } else if (shared.length) {
          const names = shared.map(l => l.name).join(', ');
          reason = shared.length === 1
            ? `${names} shares a port with ${(shared[0].with ?? []).map(w => w.name).join(', ')} with no gate in between, so running it would pull air through them too.`
            : `${names} share a port with no gate between them, so running one would pull air through the others.`;
        } else if (unset.length) {
          const names = unset.map(s => s.name || s.id).join(', ');
          reason = `${names} ${unset.length === 1 ? "hasn't" : "haven't"} been set up yet — no one has shown ${unset.length === 1 ? 'it' : 'them'} where the valve positions are.`;
          // The canvas, not a separate pass: each unset gate wears an orange dot
          // there, and tapping it opens the same configurator.
          this.fixLink = '/build';
        }
      }
    } catch (e) { reason = reportFailure('Live · readiness', e, `the layout could not be read — ${failureReason(e)}.`); }
    this.ready = !reason;
    this.notReadyReason = reason;
  }

  private parseTopology(topo: Topology): void {
    this.checkReady(topo);
    const doc = topo as unknown as ShopDoc;
    this.shopName = doc.name ?? 'The Shop';

    // The list is of MACHINES, not ports. This view answers "what is running",
    // and what runs is a machine — a table saw with a cabinet port and an overarm
    // secondary port is one row with one switch, not two. The status blob keys its `tools`
    // map by machine id for the same reason, so these ids line up with it.
    this.tools = machinesOf(doc).map(m => ({
      id: m.id,
      name: m.name || m.id,
      auto: !!(m.sensor?.outlet || m.sensor?.ct),
      on: false,
      collecting: false,
      manual: false,
      // Set in buildGroups, which is where "has a port in a system" is already
      // being decided in order to place the row.
      orphan: false,
      partial: false,
    }));

    this.groups = this.buildGroups(doc);
  }

  /**
   * Split the tools across their systems, in the order the build canvas draws
   * them.
   *
   * ORDER comes from `ui.layout` — the canvas stripes its systems by the topmost
   * row any of their pieces stands on (systemRowBands()), so reading the same
   * saved cells and sorting the same way is what makes this page and that one
   * agree. Document order is the fallback when a shop has never been laid out;
   * it is what the canvas would auto-layout from anyway.
   *
   * A machine belongs to the system of its PRIMARY port. A secondary port's run
   * may cross the seam — it is the one thing allowed to — but the tool itself
   * lives in one system, and that is the one whose blower it starts.
   */
  private buildGroups(doc: ShopDoc): SystemGroup[] {
    // The ordering lives in shop-doc now: /tools and /gates group by system too,
    // and three screens deriving canvas order from `ui.layout` separately is three
    // chances to disagree with the drawing they are all describing.
    const order = systemsInLayoutOrder(doc);

    const byId = new Map<string, SystemGroup>();
    for (const s of order) {
      const dc = (s.elements as Array<Record<string, unknown>>).find(e => e['type'] === 'collector');
      byId.set(s.id, {
        id: s.id,
        collectorId: (dc?.['id'] as string) ?? '',
        name: (dc?.['name'] as string) || (s.name as string) || 'Dust collector',
        tools: [], on: false, coasting: false, manual: false, activeName: '',
        deadHead: false, plug: 'noplug', plugWatts: 0,
        // A system we cannot COMMAND means "I start that collector by hand" — a
        // legitimate shop the firmware explicitly supports (see the collector
        // slot loop in firmware.ino). The card must say so rather than offer a
        // switch that cannot do anything.
        //
        // A PLUG **OR** AN RF PRESSER, and the second one is not an edge case —
        // it is the shipping answer. A collector keyed by its own remote has NO
        // `control.outlet` BY DESIGN: nothing in the control path may carry motor
        // current (tool-sensing-rfc §4.2, and the 1HP blower that tripped a
        // Shelly on 2026-09-03). Keying this on the plug alone therefore told
        // every RF-commanded collector "No outlet · pair an outlet to automate" —
        // advice for a part the design forbids it to have — and hid the switch
        // that would actually have worked.
        //
        // The servo-press case still reads as noPlug, and that is honest rather
        // than fixed: RFC §4.2c leaves a servo-pressed collector as a bare
        // `control` with no schema of its own, so there is nothing here to
        // detect. It becomes detectable the day that schema exists.
        noPlug: !(() => {
          const c = dc?.['control'] as Record<string, unknown> | undefined;
          return c?.['outlet'] || c?.['rf'];
        })(),
      });
    }

    // Machines with no port anywhere. A layout fault the readiness banner already
    // explains — but they were visible in the flat list this replaces, and a tool
    // that silently vanishes off the page is worse than one shown as unable to
    // collect.
    const orphans: SystemGroup = {
      id: '', collectorId: '',
      name: 'Not connected to a collector — finish the layout to run these.',
      tools: [], on: false, coasting: false, manual: false, activeName: '',
      deadHead: false, noPlug: true, plug: 'noplug', plugWatts: 0,
    };

    for (const t of this.tools) {
      const primary = primaryPortOf(doc, t.id);
      const sysId = primary
        ? portsOf(doc, t.id).find(p => p.port === primary)?.systemId
        : undefined;
      const group = byId.get(sysId ?? '');
      // No system owns it → no gate between it and the trunk. The row still gets
      // listed (a tool that silently vanishes is worse than one shown as unable
      // to collect) but it wears the chip that says so and can't be hand-run.
      t.orphan = !group;
      (group ?? orphans).tools.push(t);
    }

    const groups = order.map(s => byId.get(s.id) as SystemGroup);
    if (orphans.tools.length) groups.push(orphans);
    return groups;
  }
}
