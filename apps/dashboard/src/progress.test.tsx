import { act, renderHook, waitFor } from '@testing-library/react';
import { describe, expect, it } from 'vitest';
import { fillCells } from './blocks';
import { formatDuration } from './format';
import { usePaged } from './hooks';
import { progress } from './lookups';
import { SpeedMeter } from './speed';
import { transfer } from './test/fakeCloud';

describe('transfer progress', () => {
  it('never shows unfinished work as finished, or finished work as unfinished', () => {
    expect(fillCells(10, 0, 999, 1000)).toEqual({ verified: 0, stored: 9 });
    expect(fillCells(10, 0, 1, 1000)).toEqual({ verified: 0, stored: 1 });
    expect(fillCells(10, 500, 700, 1000)).toEqual({ verified: 5, stored: 7 });
    expect(fillCells(10, 1000, 1000, 1000)).toEqual({ verified: 10, stored: 10 });
    expect(fillCells(10, 0, 0, 0)).toEqual({ verified: 0, stored: 0 });
    expect(progress(transfer({ state: 'completed', bytes_total: 0, bytes_verified: 0, bytes_durable: 0 })).percent).toBe(100);
  });

  it('measures speed from successive reports only', () => {
    const meter = new SpeedMeter();
    const t0 = Date.parse('2026-01-01T00:00:00Z');
    const at = (seconds: number, bytes: number, state: 'transferring' | 'paused' = 'transferring') =>
      transfer({ state, bytes_total: 10_000, bytes_verified: 0, bytes_durable: bytes, reported_at: new Date(t0 + seconds * 1000).toISOString() });
    expect(meter.measure(at(0, 0), t0)).toBeNull();
    expect(meter.measure(at(0, 0), t0 + 1000)).toBeNull(); // the same report again is not a second sample
    expect(meter.measure(at(2, 1000), t0 + 2000)).toBe(500);
    expect(meter.measure(at(2, 1000), t0 + 60_000)).toBeNull(); // no new report for a long time
    expect(meter.measure(at(62, 2000), t0 + 62_000)).toBeNull(); // the old samples are out of the window
    expect(meter.measure(at(64, 4000), t0 + 64_000)).toBe(1000);
    expect(meter.measure(at(65, 4000, 'paused'), t0 + 65_000)).toBeNull();
  });

  it('formats durations', () => {
    expect([0.2, 59, 90, 3700, 200_000].map(formatDuration)).toEqual(['1 s', '59 s', '2 min', '1 h 2 min', '2 d']);
  });
});

describe('usePaged', () => {
  it('keeps every loaded row when new rows push some off the first page', async () => {
    let newest = 4; // rows are newest first, two per page
    const load = async (cursor?: string) => {
      const from = cursor ? Number(cursor) - 1 : newest;
      const items = [from, from - 1].filter((n) => n > 0).map((n) => ({ id: String(n) }));
      const last = Number(items.at(-1)?.id);
      return { items, next_cursor: last > 1 ? String(last) : null };
    };
    const { result } = renderHook(() => usePaged(load, 50));
    const ids = () => result.current.data?.map((r) => r.id);
    await waitFor(() => expect(ids()).toEqual(['4', '3']));
    act(() => result.current.loadMore());
    await waitFor(() => expect(ids()).toEqual(['4', '3', '2', '1']));
    newest = 6;
    await waitFor(() => expect(ids()).toEqual(['6', '5', '4', '3', '2', '1']));
  });
});
