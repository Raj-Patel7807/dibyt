// Small display helpers. Every value shown comes from the API; nothing here invents data.

export function formatBytes(bytes: number): string {
  if (!Number.isFinite(bytes) || bytes < 0) return '—';
  const units = ['B', 'KB', 'MB', 'GB', 'TB'];
  let value = bytes;
  let unit = 0;
  while (value >= 1024 && unit < units.length - 1) {
    value /= 1024;
    unit += 1;
  }
  return unit === 0 ? `${bytes} B` : `${value.toFixed(value < 10 ? 1 : 0)} ${units[unit]}`;
}

export function percent(done: number, total: number): number {
  if (total <= 0) return done > 0 ? 100 : 0;
  return Math.min(100, Math.floor((done / total) * 100));
}

/** "3 min ago", "in 2 h", or "never" for a missing time. */
export function relativeTime(iso: string | null, now = Date.now()): string {
  if (!iso) return 'never';
  const diff = new Date(iso).getTime() - now;
  const abs = Math.abs(diff);
  const steps: [number, string][] = [
    [60_000, 's'],
    [3_600_000, 'min'],
    [86_400_000, 'h'],
    [Infinity, 'd'],
  ];
  const sizes = [1000, 60_000, 3_600_000, 86_400_000];
  const index = steps.findIndex(([limit]) => abs < limit);
  if (index === 0 && abs < 10_000) return 'just now';
  const amount = Math.floor(abs / sizes[index]);
  const label = `${amount} ${steps[index][1]}`;
  return diff < 0 ? `${label} ago` : `in ${label}`;
}

export function dateTime(iso: string | null): string {
  return iso ? new Date(iso).toLocaleString() : '—';
}

/** Short form of an ID for tables: the prefix and the last 6 characters. */
export function shortId(id: string): string {
  const cut = id.indexOf('_');
  return cut < 0 || id.length < cut + 8 ? id : `${id.slice(0, cut)}…${id.slice(-6)}`;
}
