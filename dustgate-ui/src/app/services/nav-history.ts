/**
 * Where you have been inside the app, so a page's ← goes back to where you came from (review §3.3) — and to the shop
 * list when there is nowhere in the app to go back to (a page opened from a bookmark or a link), rather than out of
 * the app. Started by the app shell.
 */
import { Injectable } from '@angular/core';
import { Location } from '@angular/common';
import { NavigationEnd, Router } from '@angular/router';
import { filter } from 'rxjs';

@Injectable({ providedIn: 'root' })
export class NavHistory {
  private visits = 0;
  constructor(private router: Router, private location: Location) {}

  start(): void {
    this.router.events.pipe(filter((e) => e instanceof NavigationEnd)).subscribe(() => { this.visits++; });
  }

  /** Back one page inside the app, or to the shop list. */
  back(fallback = '/shop'): void {
    if (this.visits > 1) { this.visits -= 2; this.location.back(); return; }
    void this.router.navigateByUrl(fallback);
  }
}
