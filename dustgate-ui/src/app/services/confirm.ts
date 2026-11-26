/**
 * ONE way to confirm something you can't take back (review §3.2, 2026-11-26).
 *
 * The app asked in four ways: the browser's own dialog (which on a phone is titled with the page's address), an
 * in-app sheet on the canvas, an inline panel on Plugs and "tap again" in Settings. Now every screen asks here and the
 * one sheet in the app shell (ConfirmSheetComponent) shows it: a title, one sentence of what happens, the verb on the
 * button (red when it destroys something), and a way out.
 *
 *     if (!await this.confirm.ask({ title: 'Unpair Serial 1?', body: '…', verb: 'Unpair', danger: true })) return;
 */
import { Injectable } from '@angular/core';
import { BehaviorSubject } from 'rxjs';

export interface ConfirmAsk {
  title: string;
  /** What happens, in a sentence or two. Line breaks are kept. */
  body?: string;
  /** The button that goes ahead: the action's own verb ("Unpair"), never "OK". */
  verb: string;
  /** The way out; defaults to "Cancel". */
  cancel?: string;
  /** Red: it removes or overwrites something. */
  danger?: boolean;
}

@Injectable({ providedIn: 'root' })
export class ConfirmService {
  /** The question on screen now, if any. */
  readonly current$ = new BehaviorSubject<ConfirmAsk | null>(null);
  private resolve: ((yes: boolean) => void) | null = null;

  /** Ask, and wait for the answer. A second question while one is open answers the first "no". */
  ask(q: ConfirmAsk): Promise<boolean> {
    this.answer(false);
    this.current$.next(q);
    return new Promise<boolean>((r) => { this.resolve = r; });
  }

  answer(yes: boolean): void {
    const r = this.resolve;
    this.resolve = null;
    this.current$.next(null);
    if (r) r(yes);
  }
}
