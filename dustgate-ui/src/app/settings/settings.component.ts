import { Component, OnInit, ChangeDetectionStrategy, ChangeDetectorRef } from '@angular/core';
import { failureReason, reportFailure } from '../services/failure';
import { ConfirmService } from '../services/confirm';
import { CommonModule } from '@angular/common';
import { FormsModule } from '@angular/forms';
import { Router } from '@angular/router';
import { ApiService, Topology } from '../services/api.service';
import { DevModeService, devModeOf } from '../services/dev-mode';
import { FAILSAFE_BOUNDS, SERVO_PULSE_BOUNDS, failsafeCloseMs, servoPulseRange } from '@shop';

/**
 * SettingsComponent — device configuration hub, reached via the gear icon.
 * Consolidates everything that isn't part of laying out the shop: port sizes,
 * motor direction, idle timeout, WiFi, and the destructive resets.
 */
@Component({
  selector: 'app-settings',
  standalone: true,
  imports: [CommonModule, FormsModule],
  changeDetection: ChangeDetectionStrategy.OnPush,
  styles: [`
    :host {
      display: flex;
      flex-direction: column;
      height: 100vh;
      height: 100dvh;
      overflow: hidden;
      background: var(--bg);
      /* The same cap /shop, /boards and /tools set for themselves. Settings had
         been riding the app column's width, which was fine while that was 960 and
         stopped being fine when it went to 1440: a settings form stretched that
         wide is a row of labels at one edge and their controls at the other. */
      max-width: 460px;
      margin: 0 auto;
      width: 100%;
    }

    .header {
      display: flex;
      align-items: center;
      gap: 12px;
      padding: 14px 16px 10px;
      flex-shrink: 0;
    }
    .back-btn {
      background: var(--surface);
      border: 1px solid var(--border);
      border-radius: 50%;
      width: 40px; height: 40px;
      display: flex; align-items: center; justify-content: center;
      color: var(--text);
      flex-shrink: 0;
    }
    .back-btn:active { opacity: 0.6; }
    .title { font-size: 18px; font-weight: 700; color: var(--text); }

    .scroll {
      flex: 1;
      overflow-y: auto;
      padding: 8px 16px 32px;
      display: flex;
      flex-direction: column;
      gap: 16px;
    }

    .section {
      background: var(--surface);
      border: 1px solid var(--border);
      border-radius: 16px;
      padding: 16px;
      display: flex;
      flex-direction: column;
      gap: 14px;
    }
    .section-title {
      font-size: 13px;
      font-weight: 700;
      text-transform: uppercase;
      letter-spacing: 0.04em;
      color: var(--muted);
    }
    .section.danger { border-color: var(--danger); }
    .section.dev { border: 1px dashed var(--dev); background: var(--dev-bg); }
    .section.dev .section-title { color: var(--dev); }
    .dev-check { width: 22px; height: 22px; accent-color: var(--dev); flex: none; }
    .section.danger .section-title { color: var(--danger); }

    .row {
      display: flex;
      align-items: center;
      justify-content: space-between;
      gap: 12px;
    }
    .row-label { font-size: 14px; font-weight: 500; color: var(--text); }
    .row-hint { font-size: 12px; color: var(--muted); margin-top: 2px; }

    .setup-link {
      display: flex;
      flex-direction: column;
      gap: 2px;
      background: var(--bg);
      border: 1px solid var(--border);
      border-radius: 10px;
      padding: 12px 14px;
      text-align: left;
    }
    .setup-link:active { opacity: 0.6; }
    .setup-link .name { font-size: 14px; font-weight: 600; color: var(--text); }
    .setup-link .desc { font-size: 12px; color: var(--muted); }

    .toggle-group {
      display: flex;
      gap: 8px;
    }
    .toggle-btn {
      flex: 1;
      border: 1px solid var(--border);
      border-radius: 10px;
      padding: 10px;
      font-size: 13px;
      font-weight: 600;
      background: var(--bg);
      color: var(--muted);
    }
    .toggle-btn.selected {
      background: var(--accent);
      color: #111;
      border-color: var(--accent);
    }
    .toggle-btn:disabled { opacity: 0.4; }

    input[type="number"], select {
      background: var(--bg);
      border: 1px solid var(--border);
      border-radius: 10px;
      padding: 8px 12px;
      font-size: 14px;
      color: var(--text);
      font-family: inherit;
      width: 90px;
      box-sizing: border-box;
    }
    input:focus, select:focus { outline: none; border-color: var(--accent); }

    input[type="password"] {
      background: var(--bg);
      border: 1px solid var(--border);
      border-radius: 10px;
      padding: 10px 14px;
      font-size: 14px;
      color: var(--text);
      font-family: inherit;
      box-sizing: border-box;
      width: 100%;
    }

    .save-btn {
      background: var(--accent);
      color: #111;
      font-size: 14px;
      font-weight: 700;
      border: none;
      border-radius: 10px;
      padding: 10px 16px;
      flex-shrink: 0;
    }
    .save-btn:disabled { background: var(--border); color: var(--muted); }
    .save-btn:active:not(:disabled) { opacity: 0.8; }

    .danger-btn {
      background: none;
      border: 1px solid var(--danger);
      color: var(--danger);
      border-radius: 10px;
      padding: 10px 14px;
      font-size: 14px;
      font-weight: 600;
    }
    .danger-btn:active { opacity: 0.6; }


    .status-msg {
      font-size: 13px;
      color: var(--success, #22c55e);
    }
    .error-msg {
      font-size: 13px;
      color: var(--danger);
    }
  `],
  template: `
    <div class="header">
      <button class="back-btn" (click)="back()" aria-label="Back">
        <svg width="18" height="18" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M19 12H5M12 19l-7-7 7-7"/></svg>
      </button>
      <span class="title">Settings</span>
    </div>

    <div class="scroll">

      <!-- Setup -->
      <div class="section">
        <span class="section-title">Setup</span>
        <button type="button" class="setup-link" (click)="goSetup()">
          <span class="name">Shop Layout →</span>
          <span class="desc">Lay out the collector, ducts, gates and tools</span>
        </button>
        <button type="button" class="setup-link" (click)="goLog()">
          <span class="name">Brain log →</span>
          <span class="desc">What the brain is doing right now: tools switching on, gate moves, collector presses</span>
        </button>
      </div>

      <!-- NO "Hardware" SECTION ANY MORE (2026-09-14). It held one control,
           "Port size", and that control was wrong twice over: the size is a
           property of each RACK — the calibration screen asks for the manifold
           by name before anything else, and a shop can hold a 2½" rack and a 4"
           one — and the dropdown could not be changed regardless, because its
           4" option was disabled. Its one consumer, the overlap guard in
           ApiService.checkStopConflict(), now takes the pitch from the rack
           being calibrated. Coast-down left with it: it lives on each collector,
           edited where that collector is set up. -->

      <!-- DEVELOPER MODE (2026-11-01): a shop setting, so every phone sees the same. It reveals the numbers and controls
           below and on the Boards and Live pages; nothing it shows is needed to run a shop. -->
      <div class="section">
        <span class="section-title">Developer mode</span>
        <div class="row">
          <label class="row-label" for="devmode">Show servo load, raw readings and settings most shops never need</label>
          <input id="devmode" type="checkbox" class="dev-check" [ngModel]="devMode" (ngModelChange)="saveDevMode($event)"
                 [disabled]="busy || !servoLoaded">
        </div>
        <div class="row-hint">For every phone in the shop.</div>
      </div>

      <!-- SERVOS (2026-10-07): the pulse range every PWM gate is driven over. One number pair for the shop, because a
           shop buys its servos as one multipack (jeff). Kept in the layout, so it reaches every board on the next move.
           In developer mode only since 2026-11-01: with gates inside 180° it should rarely be needed, and out of sight
           it is not changed by accident. -->
      <div class="section dev" *ngIf="devMode">
        <span class="section-title">PWM servo pulse range</span>
        <div class="row-hint">
          The pulse each gate servo gets at the two ends of its swing. Wider lets a servo turn further; too wide drives it
          into its own stop at the ends. Recalibrate your gates after changing it — the same angle lands somewhere new.
        </div>
        <div class="row">
          <label class="row-label" for="servo-min">Pulse at 0°</label>
          <span><input id="servo-min" type="number" [min]="bounds.min" [max]="bounds.max" step="10" [(ngModel)]="servoMin"> µs</span>
        </div>
        <div class="row">
          <label class="row-label" for="servo-max">Pulse at 180°</label>
          <span><input id="servo-max" type="number" [min]="bounds.min" [max]="bounds.max" step="10" [(ngModel)]="servoMax"> µs</span>
        </div>
        <div class="row">
          <div class="row-hint">{{ servoNote() }}</div>
          <button class="save-btn" (click)="saveServo()" [disabled]="busy || !servoLoaded || !servoValid() || !servoChanged()">Save</button>
        </div>
      </div>

      <!-- FAIL CLOSED (D-85, 2026-10-19): how long a board waits without hearing the brain before it closes its gates.
           One number for the shop, kept in the layout and sent to every board. -->
      <div class="section">
        <span class="section-title">If a board loses the brain</span>
        <div class="row-hint">
          A board that can't reach the brain closes its gates after this long, so the rest of the shop keeps its suction.
          Shorter closes sooner; too short and a WiFi hiccup closes a gate in the middle of a cut.
        </div>
        <div class="row">
          <label class="row-label" for="failsafe-s">Close its gates after</label>
          <span><input id="failsafe-s" type="number" [min]="fsBounds.min / 1000" [max]="fsBounds.max / 1000" step="5" [(ngModel)]="failsafeSec"> seconds</span>
        </div>
        <div class="row">
          <div class="row-hint">{{ failsafeNote() }}</div>
          <button class="save-btn" (click)="saveFailsafe()" [disabled]="busy || !servoLoaded || !failsafeValid() || !failsafeChanged()">Save</button>
        </div>
      </div>

      <div class="status-msg" *ngIf="statusMsg">{{ statusMsg }}</div>
      <div class="error-msg" *ngIf="errorMsg">⚠ {{ errorMsg }}</div>

      <!-- Danger zone -->
      <div class="section danger">
        <span class="section-title">Danger zone</span>

        <div class="row">
          <div>
            <div class="row-label">Reset gate calibration</div>
            <div class="row-hint">Clears the gates’ trained positions. Re-run setup afterward.</div>
          </div>
          <button class="danger-btn" (click)="confirmReset()">
            Start over
          </button>
        </div>

        <div class="row">
          <div>
            <div class="row-label">Reset shop layout</div>
            <div class="row-hint">Erases the saved layout — ducts, gates, tools, plugs. Boards stay paired. Save a copy first if you want it back.</div>
          </div>
          <button class="danger-btn" (click)="confirmLayoutReset()">
            Reset layout
          </button>
        </div>

        <div class="row">
          <div>
            <div class="row-label">Reset everything</div>
            <div class="row-hint">Erases the layout, <b>forgets every paired board and every plug</b> (tools, collector), and starts the shop from scratch. Keeps WiFi, the app key and gate calibration. Boards will need pairing again.</div>
          </div>
          <button class="danger-btn" (click)="confirmEverything()">
            Reset everything
          </button>
        </div>

        <div class="row">
          <div>
            <div class="row-label">Forget WiFi</div>
            <div class="row-hint">Erases saved network credentials and reboots into the setup portal.</div>
          </div>
          <button class="danger-btn" (click)="confirmWifiReset()">
            Forget network
          </button>
        </div>
      </div>

    </div>
  `
})
export class SettingsComponent implements OnInit {

  /** One action at a time on this page. It was called `savingNumGates` and was
   *  already the flag for every call by the time that field was removed — a
   *  name that outlived the only thing it described. */
  busy = false;


  statusMsg = '';
  errorMsg  = '';

  constructor(
    public api: ApiService,
    private router: Router,
    private cd: ChangeDetectorRef,
    private dev: DevModeService,
    private confirm: ConfirmService,
  ) {}

  // ── developer mode ─────────────────────────────────────────────────────
  devMode = false;
  async saveDevMode(on: boolean): Promise<void> {
    await this.run(() => this.dev.set(on), 'busy', on ? 'Developer mode is on, for every phone in the shop.' : 'Developer mode is off.');
    this.devMode = this.dev.on$.value;
    this.cd.markForCheck();
  }

  // ── servo pulse range ──────────────────────────────────────────────────
  readonly bounds = SERVO_PULSE_BOUNDS;
  servoMin = 400; servoMax = 2600;
  /** The layout's range has been read. Until then the inputs hold defaults, and saving them would overwrite the shop's. */
  servoLoaded = false;
  /** Why the layout's settings could not be read; '' while reading or once read. */
  unread = '';
  private savedServo = { minUs: 400, maxUs: 2600 };
  servoValid(): boolean {
    const a = Number(this.servoMin), b = Number(this.servoMax);
    return Number.isInteger(a) && Number.isInteger(b) && a >= this.bounds.min && b <= this.bounds.max && b - a >= this.bounds.span;
  }
  servoChanged(): boolean { return Number(this.servoMin) !== this.savedServo.minUs || Number(this.servoMax) !== this.savedServo.maxUs; }
  servoNote(): string {
    if (!this.servoLoaded) return this.unread || 'Reading the shop\'s range…';
    return this.servoValid()
      ? `${this.savedServo.minUs}–${this.savedServo.maxUs} µs now`
      : `Whole µs, ${this.bounds.min}–${this.bounds.max}, at least ${this.bounds.span} apart`;
  }
  async saveServo(): Promise<void> {
    if (!this.servoValid()) return;
    const minUs = Number(this.servoMin), maxUs = Number(this.servoMax);
    await this.run(async () => {
      // Read the layout NOW rather than when the page opened: whatever else changed since is kept.
      const doc = JSON.parse(JSON.stringify(await this.api.getTopology())) as Topology & { servo?: unknown };
      doc.servo = { minUs, maxUs };
      await this.api.putTopology(doc as Topology);
      this.savedServo = { minUs, maxUs };
    }, 'busy', `Servos now run ${minUs}–${maxUs} µs. Recalibrate your gates.`);
  }

  // ── fail closed (D-85) ─────────────────────────────────────────────────
  readonly fsBounds = FAILSAFE_BOUNDS;
  failsafeSec = 30;
  private savedFailsafeMs = 30000;
  failsafeValid(): boolean {
    const ms = Math.round(Number(this.failsafeSec) * 1000);
    return Number.isFinite(ms) && ms >= this.fsBounds.min && ms <= this.fsBounds.max;
  }
  failsafeChanged(): boolean { return Math.round(Number(this.failsafeSec) * 1000) !== this.savedFailsafeMs; }
  failsafeNote(): string {
    if (!this.servoLoaded) return this.unread || 'Reading the shop\'s setting…';
    return this.failsafeValid()
      ? `${this.savedFailsafeMs / 1000} s now${this.savedFailsafeMs === this.fsBounds.dflt ? ' (the default)' : ''}`
      : `${this.fsBounds.min / 1000} to ${this.fsBounds.max / 1000} seconds`;
  }
  async saveFailsafe(): Promise<void> {
    if (!this.failsafeValid()) return;
    const closeAfterMs = Math.round(Number(this.failsafeSec) * 1000);
    await this.run(async () => {
      // Read the layout NOW rather than when the page opened: whatever else changed since is kept.
      const doc = JSON.parse(JSON.stringify(await this.api.getTopology())) as Topology & { failsafe?: unknown };
      doc.failsafe = { closeAfterMs };
      await this.api.putTopology(doc as Topology);
      this.savedFailsafeMs = closeAfterMs;
    }, 'busy', `A board that loses the brain now closes its gates after ${closeAfterMs / 1000} seconds.`);
  }

  ngOnInit() {
    // Opened cold (a reload, or a bookmark straight to Settings) this used to ask before /api/info had answered, get a
    // 401, and leave the 400–2600 defaults on screen over a shop running 300–2800 — one tap of Save from writing them
    // back (2026-10-16). The request now waits for the API key itself (api.service), and Save stays off until it reads.
    void this.api.getTopology().then((t) => {
      this.savedServo = servoPulseRange(t);
      this.servoMin = this.savedServo.minUs; this.servoMax = this.savedServo.maxUs;
      this.savedFailsafeMs = failsafeCloseMs(t);
      this.failsafeSec = this.savedFailsafeMs / 1000;
      this.devMode = devModeOf(t);
      this.dev.on$.next(this.devMode);
      this.servoLoaded = true;
      this.cd.markForCheck();
    }).catch((e) => {
      // Save stays off either way; the notes say why instead of "Reading…" for ever (review §2.3).
      this.unread = (e as { status?: number })?.status === 404
        ? 'There is no shop layout yet — draw one first.'
        : reportFailure('Settings · read the layout', e, `Can't read it — ${failureReason(e)}. Open Settings again once it answers.`);
      this.cd.markForCheck();
    });
  }

  /** A missing layout is normal, not an error — someone can open Settings on a
   *  device they have not drawn a shop on yet. */
  back()            { this.router.navigate(['/']); }
  goSetup()         { this.router.navigate(['/build']); }
  goLog()           { this.router.navigate(['/boards/log']); }

  clearStatus() { this.statusMsg = ''; this.errorMsg = ''; }

  private async run(action: () => Promise<unknown>, busyFlag: 'busy', successMsg: string) {
    this[busyFlag] = true;
    this.statusMsg = '';
    this.errorMsg  = '';
    this.cd.markForCheck();
    try {
      await action();
      this.statusMsg = successMsg;
    } catch (e) {
      // Not "Could not save. Check connection": most of what runs here is not a save, and the brain usually answered.
      this.errorMsg = reportFailure('Settings', e, `That didn't go through — ${failureReason(e)}.`);
    } finally {
      this[busyFlag] = false;
      this.cd.markForCheck();
    }
  }

  async confirmReset() {
    // One confirm sheet for the whole app (services/confirm.ts); it was "tap again" here (review §3.2).
    if (!await this.confirm.ask({ title: 'Reset gate calibration?', body: 'Clears the gates’ trained positions. Run setup again afterwards.', verb: 'Reset calibration', danger: true })) return;
    this.run(() => this.api.resetSetup(), 'busy', 'Calibration reset. Run setup again when ready.');
  }

  async confirmLayoutReset() {
    // One confirm sheet for the whole app (services/confirm.ts); it was "tap again" here (review §3.2).
    if (!await this.confirm.ask({ title: 'Reset the shop layout?', body: 'Erases the saved layout: ducts, gates, tools and plugs. Boards stay paired. Export a copy first if you may want it back.', verb: 'Reset layout', danger: true })) return;
    this.run(() => this.api.deleteTopology(), 'busy', 'Layout erased. Draw a new one under Shop Layout.');
  }

  async confirmEverything() {
    // One confirm sheet for the whole app (services/confirm.ts); it was "tap again" here (review §3.2).
    if (!await this.confirm.ask({ title: 'Reset everything?', body: 'Erases the layout and forgets every paired board and plug. WiFi, the app key and gate calibration are kept. Boards will need pairing again.', verb: 'Reset everything', danger: true })) return;
    this.run(() => this.api.resetEverything(), 'busy', 'Everything erased. Pair your boards again from Boards.');
  }

  async confirmWifiReset() {
    // One confirm sheet for the whole app (services/confirm.ts); it was "tap again" here (review §3.2).
    if (!await this.confirm.ask({ title: 'Forget the WiFi?', body: 'Erases the saved network and restarts into the setup portal: join the \"DustGate-Setup\" network to set it up again.', verb: 'Forget network', danger: true })) return;
    this.statusMsg = 'Forgetting WiFi and rebooting — reconnect to the "DustGate-Setup" network to reconfigure.';
    this.errorMsg = '';
    this.cd.markForCheck();
    // Device disconnects almost immediately; ignore the (likely never-arriving) response.
    this.api.forgetWifi().catch(() => {});
  }
}
