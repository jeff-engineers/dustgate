// Every page's header but the canvas's (review §3.3): ← and the page's title. ← goes back to where you came from
// (NavHistory), unless the page binds (back) to step out of something of its own first — an open editor, say.
import { Component, EventEmitter, Input, Output } from '@angular/core';
import { NavHistory } from './services/nav-history';

@Component({
  selector: 'app-page-header',
  standalone: true,
  styles: [`
    :host { display: flex; align-items: center; gap: 10px; margin-bottom: 14px; }
    .back-btn { background: var(--surface); border: 1px solid var(--border); border-radius: 50%;
                width: 40px; height: 40px; flex-shrink: 0; display: flex; align-items: center;
                justify-content: center; color: var(--muted); cursor: pointer; }
    .back-btn:active { opacity: 0.6; }
    .title { font-size: 17px; font-weight: 600; min-width: 0; overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
    .end { margin-left: auto; display: flex; gap: 8px; align-items: center; }
  `],
  template: `
    <button class="back-btn" type="button" (click)="goBack()" aria-label="Back">
      <svg width="16" height="16" viewBox="0 0 24 24" fill="none" stroke="currentColor"
           stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M19 12H5M12 19l-7-7 7-7"/></svg>
    </button>
    <span class="title">{{ title }}</span>
    <span class="end"><ng-content /></span>
  `,
})
export class PageHeaderComponent {
  @Input() title = '';
  /** Bound by a page with something of its own to close first; it calls history itself when done. */
  @Output() back = new EventEmitter<void>();
  constructor(private history: NavHistory) {}
  goBack(): void {
    if (this.back.observed) this.back.emit();
    else this.history.back();
  }
}
