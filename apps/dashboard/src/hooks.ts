import { useCallback, useEffect, useRef, useState } from 'react';
import type { Page } from './contracts';

export interface Load<T> {
  data: T | null;
  error: Error | null;
  loading: boolean;
  reload: () => void;
}

/**
 * Loads data and, if refreshMs is set, loads it again on a timer while the tab is
 * visible. Old data stays on screen while a reload runs or fails.
 */
export function useLoad<T>(load: () => Promise<T>, deps: unknown[], refreshMs = 0): Load<T> {
  const [data, setData] = useState<T | null>(null);
  const [error, setError] = useState<Error | null>(null);
  const [loading, setLoading] = useState(true);
  const [tick, setTick] = useState(0);
  const loadRef = useRef(load);
  loadRef.current = load;

  useEffect(() => {
    let live = true;
    setLoading(true);
    loadRef.current()
      .then((value) => {
        if (!live) return;
        setData(value);
        setError(null);
      })
      .catch((err: unknown) => live && setError(err instanceof Error ? err : new Error(String(err))))
      .finally(() => live && setLoading(false));
    return () => {
      live = false;
    };
  }, [...deps, tick]);

  useEffect(() => {
    if (refreshMs <= 0) return;
    const timer = setInterval(() => {
      if (document.visibilityState === 'visible') setTick((n) => n + 1);
    }, refreshMs);
    return () => clearInterval(timer);
  }, [refreshMs]);

  const reload = useCallback(() => setTick((n) => n + 1), []);
  return { data, error, loading, reload };
}

export interface Paged<T> extends Load<T[]> {
  more: boolean;
  loadMore: () => void;
  loadingMore: boolean;
}

/** A cursor-paged list: the first page reloads on a timer, "load more" adds pages. */
export function usePaged<T>(load: (cursor?: string) => Promise<Page<T>>, refreshMs = 0): Paged<T> {
  const first = useLoad(() => load(), [], refreshMs);
  const [extra, setExtra] = useState<{ items: T[]; cursor: string | null } | null>(null);
  const [loadingMore, setLoadingMore] = useState(false);
  const [moreError, setMoreError] = useState<Error | null>(null);

  const cursor = extra ? extra.cursor : (first.data?.next_cursor ?? null);
  const loadMore = useCallback(() => {
    if (!cursor) return;
    setLoadingMore(true);
    load(cursor)
      .then((next) => {
        // Keep the first page too: its last rows drop out of it when new rows arrive.
        setExtra((old) => ({
          items: [...(old?.items ?? first.data?.items ?? []), ...next.items],
          cursor: next.next_cursor,
        }));
        setMoreError(null);
      })
      .catch((err: unknown) => setMoreError(err instanceof Error ? err : new Error(String(err))))
      .finally(() => setLoadingMore(false));
  }, [cursor, load, first.data]);

  const items = first.data ? [...first.data.items, ...(extra?.items ?? [])] : null;
  // Rows can appear in both the refreshed first page and an extra page; keep the first copy.
  const seen = new Set<unknown>();
  const unique = items?.filter((item) => {
    const key = (item as { id?: unknown }).id ?? item;
    if (seen.has(key)) return false;
    seen.add(key);
    return true;
  });
  return {
    data: unique ?? null,
    error: first.error ?? moreError,
    loading: first.loading,
    reload: () => {
      setExtra(null);
      first.reload();
    },
    more: cursor !== null,
    loadMore,
    loadingMore,
  };
}

/** Follows the browser's online/offline state. */
export function useOnline(): boolean {
  const [online, setOnline] = useState(() => navigator.onLine);
  useEffect(() => {
    const update = () => setOnline(navigator.onLine);
    window.addEventListener('online', update);
    window.addEventListener('offline', update);
    return () => {
      window.removeEventListener('online', update);
      window.removeEventListener('offline', update);
    };
  }, []);
  return online;
}
