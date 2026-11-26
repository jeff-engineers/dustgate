// The app's one confirm sheet (services/confirm.ts): mounted once in the app shell, shown over whatever screen asked.
import { Component } from '@angular/core';
import { AsyncPipe, NgIf } from '@angular/common';
import { ConfirmService } from './services/confirm';

@Component({
  selector: 'app-confirm-sheet',
  standalone: true,
  imports: [NgIf, AsyncPipe],
  styles: [`
    .bg { position: fixed; inset: 0; background: rgba(0,0,0,.55); z-index: 1000; }
    .sheet { position: fixed; left: 50%; top: 50%; transform: translate(-50%, -50%); z-index: 1001;
             width: min(420px, calc(100vw - 32px)); background: var(--surface); border: 1px solid var(--border);
             border-radius: 16px; padding: 18px 16px 14px; box-shadow: 0 16px 48px rgba(0,0,0,.5); }
    .t { font-size: 16px; font-weight: 600; margin: 0 0 8px; }
    .b { font-size: 13.5px; color: var(--muted); line-height: 1.5; margin: 0 0 16px; white-space: pre-line; }
    .acts { display: flex; gap: 8px; justify-content: flex-end; flex-wrap: wrap; }
    button { min-height: 44px; padding: 0 16px; border-radius: 10px; font: inherit; font-size: 14px; cursor: pointer;
             background: #262626; border: 1px solid var(--border); color: var(--text); }
    button.go { background: var(--accent); border-color: var(--accent); color: #1a1200; font-weight: 600; }
    button.go.danger { background: var(--danger); border-color: var(--danger); color: #fff; }
  `],
  template: `
    <ng-container *ngIf="confirm.current$ | async as q">
      <!-- A tap outside is "no": nothing is lost by not doing something. -->
      <div class="bg" (pointerdown)="confirm.answer(false)"></div>
      <div class="sheet" role="alertdialog" aria-modal="true" aria-labelledby="confirm-title">
        <p class="t" id="confirm-title">{{ q.title }}</p>
        <p class="b" *ngIf="q.body">{{ q.body }}</p>
        <div class="acts">
          <button type="button" (click)="confirm.answer(false)">{{ q.cancel || 'Cancel' }}</button>
          <button type="button" class="go" [class.danger]="q.danger" (click)="confirm.answer(true)">{{ q.verb }}</button>
        </div>
      </div>
    </ng-container>
  `,
})
export class ConfirmSheetComponent {
  constructor(public confirm: ConfirmService) {}
}
