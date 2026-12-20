import type { Collection, Device, Share, Transfer } from './api';
import { useApi } from './auth';
import { useLoad } from './hooks';
import { percent, shortId } from './format';
import type { Tone } from './components';

/** Device and collection names for tables, from the account's own lists. */
export function useNames() {
  const api = useApi();
  const devices = useLoad(() => api.allDevices(), [api], 30_000);
  const collections = useLoad(() => api.allCollections(), [api], 30_000);
  const deviceById = new Map((devices.data ?? []).map((d) => [d.id, d]));
  const collectionById = new Map((collections.data ?? []).map((c) => [c.id, c]));
  const ready = collections.data !== null;
  return {
    devices: devices.data ?? [],
    device: (id: string | null): Device | undefined => (id ? deviceById.get(id) : undefined),
    deviceName: (id: string) => deviceById.get(id)?.name ?? shortId(id),
    collectionName: (id: string) => collectionById.get(id)?.name ?? (ready ? `Shared with you (${shortId(id)})` : shortId(id)),
    /** The sending device. Agents do not report it, but it is the publisher of the collection. */
    sourceId: (t: Transfer): string | null =>
      t.source_device_id ?? collectionById.get(t.collection_id)?.publisher_device_id ?? null,
    sourceName: (t: Transfer): string => {
      const collection = collectionById.get(t.collection_id);
      const id = t.source_device_id ?? collection?.publisher_device_id;
      if (!id) return ready ? 'Another account' : '…';
      return deviceById.get(id)?.name ?? collection?.source.device_name ?? shortId(id);
    },
  };
}

export type Direction = 'incoming' | 'outgoing' | 'local';

/** Incoming: one of my devices receives it. Outgoing: one of my devices sends it. */
export function direction(destination: string, source: string | null, myDevices: Set<string>): Direction {
  const receive = myDevices.has(destination);
  const send = source !== null && myDevices.has(source);
  if (receive && send) return 'local';
  return receive ? 'incoming' : 'outgoing';
}

/** Bytes safely on the receiving disk, and the share of the total they are. */
export function progress(t: Transfer): { stored: number; percent: number } {
  if (t.state === 'completed') return { stored: t.bytes_total, percent: 100 };
  const stored = Math.max(t.bytes_verified, t.bytes_durable ?? 0);
  return { stored, percent: percent(stored, t.bytes_total) };
}

export function shareStatus(s: Share, now = Date.now()): { label: string; tone: Tone; active: boolean } {
  if (s.revoked_at) return { label: 'Revoked', tone: 'muted', active: false };
  if (s.expires_at && new Date(s.expires_at).getTime() <= now) return { label: 'Expired', tone: 'muted', active: false };
  if (s.max_downloads !== null && s.download_count >= s.max_downloads) {
    return { label: 'Limit reached', tone: 'warn', active: false };
  }
  return { label: 'Active', tone: 'ok', active: true };
}

/** What a receiver will see about the source of a collection. */
export function sourceState(c: Collection): { label: string; tone: Tone; detail: string } {
  if (!c.published) return { label: 'Unpublished', tone: 'muted', detail: 'Share links for it no longer work.' };
  if (c.source.online && c.source.reachable) {
    return { label: 'Available', tone: 'ok', detail: 'The publishing device is online and has an address for receivers.' };
  }
  if (c.source.online) {
    return {
      label: 'No address',
      tone: 'warn',
      detail: 'The device is online but has no advertise_endpoint, so receivers cannot connect. Run: dibyt config set advertise_endpoint <host>:<port>',
    };
  }
  if (c.source.stale) {
    return { label: 'Stale', tone: 'bad', detail: 'The publishing device has not been seen for over a day. Files are unavailable.' };
  }
  return { label: 'Offline', tone: 'warn', detail: 'The publishing device is offline. Files are unavailable until it is back.' };
}

export const TRANSFER_TONE: Record<string, Tone> = {
  queued: 'info',
  connecting: 'info',
  transferring: 'info',
  verifying: 'info',
  paused: 'warn',
  completed: 'ok',
  failed: 'bad',
  canceled: 'muted',
};
