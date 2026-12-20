import type { Transfer } from './api';
import { progress } from './lookups';

interface Sample {
  /** When the cloud received the report. */
  reported: number;
  bytes: number;
  /** When this page first saw the report. */
  seen: number;
}

const WINDOW_MS = 30_000;
const STALE_MS = 25_000;

/**
 * Measures transfer speed from the progress the agent reports: stored bytes over the
 * time between reports. The agent does not send a speed itself.
 */
export class SpeedMeter {
  private readonly samples = new Map<string, Sample[]>();

  /** Bytes per second, or null when there are not enough recent reports to tell. */
  measure(t: Transfer, now = Date.now()): number | null {
    if (t.state !== 'transferring' || !t.reported_at) {
      this.samples.delete(t.id);
      return null;
    }
    const reported = new Date(t.reported_at).getTime();
    const bytes = progress(t).stored;
    let list = this.samples.get(t.id) ?? [];
    const last = list.at(-1);
    if (last && bytes < last.bytes) list = [];
    if (!last || reported > last.reported) list.push({ reported, bytes, seen: now });
    list = list.filter((s) => s.reported >= reported - WINDOW_MS);
    this.samples.set(t.id, list);

    const newest = list.at(-1);
    if (!newest || list.length < 2 || now - newest.seen > STALE_MS) return null;
    const seconds = (newest.reported - list[0].reported) / 1000;
    return seconds > 0 ? (newest.bytes - list[0].bytes) / seconds : null;
  }
}

export const speeds = new SpeedMeter();
