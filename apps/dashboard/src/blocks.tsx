import type { Transfer } from './api';
import { formatBytes, formatDuration } from './format';
import { progress } from './lookups';
import { speeds } from './speed';

/** How many of `cells` squares show checked and stored data. Unfinished work never looks finished. */
export function fillCells(cells: number, verified: number, stored: number, total: number): { verified: number; stored: number } {
  if (total <= 0) return { verified: 0, stored: 0 };
  const done = Math.min(cells, Math.floor((cells * verified) / total));
  const some = stored >= total ? cells : Math.min(cells - 1, Math.ceil((cells * stored) / total));
  return { verified: done, stored: Math.max(done, some) };
}

/**
 * Transfer progress as squares, the product's main visual: filled squares are checked
 * files, lighter ones are stored blocks of files still in progress, outlines are missing.
 */
export function TransferBlocks({ transfer: t, cells = 24, label }: { transfer: Transfer; cells?: number; label: string }) {
  const { stored, percent } = progress(t);
  const fill =
    t.state === 'completed' ? { verified: cells, stored: cells } : fillCells(cells, t.bytes_verified, stored, t.bytes_total);
  return (
    <div
      className={`blocks ${cells > 60 ? 'map' : 'strip'} is-${t.state}`}
      role="progressbar"
      aria-label={label}
      aria-valuemin={0}
      aria-valuemax={100}
      aria-valuenow={percent}
    >
      {Array.from({ length: cells }, (_, i) => (
        <i key={i} className={i < fill.verified ? 'v' : i < fill.stored ? 's' : undefined} />
      ))}
    </div>
  );
}

/** "42% · 1.2 GB of 3 GB, 48 MB/s, 40 s left": speed only while the agent reports progress. */
export function ProgressText({ transfer: t, brief = false }: { transfer: Transfer; brief?: boolean }) {
  const { stored, percent } = progress(t);
  const speed = speeds.measure(t);
  return (
    <span className="progress-text">
      <strong>{percent}%</strong>
      {!brief && (
        <span>
          {formatBytes(stored)} of {formatBytes(t.bytes_total)}
        </span>
      )}
      {speed !== null && <span>{formatBytes(Math.round(speed))}/s</span>}
      {speed !== null && speed > 0 && !brief && <span>{formatDuration((t.bytes_total - stored) / speed)} left</span>}
    </span>
  );
}
