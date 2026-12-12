import type { Collection, Device, Share, Transfer } from './api';
import { useApi } from './auth';
import { useLoad } from './hooks';
import { shortId } from './format';
import type { Tone } from './components';

/** Device and collection names for tables, from the account's own lists. */
export function useNames() {
  const api = useApi();
  const devices = useLoad(() => api.devices(), [api], 30_000);
  const collections = useLoad(() => api.collections(), [api], 30_000);
  const deviceById = new Map((devices.data?.items ?? []).map((d) => [d.id, d]));
  const collectionById = new Map((collections.data?.items ?? []).map((c) => [c.id, c]));
  return {
    devices: devices.data?.items ?? [],
    device: (id: string): Device | undefined => deviceById.get(id),
    deviceName: (id: string) => deviceById.get(id)?.name ?? shortId(id),
    collection: (id: string): Collection | undefined => collectionById.get(id),
    collectionName: (id: string) => collectionById.get(id)?.name ?? shortId(id),
  };
}

export type Direction = 'incoming' | 'outgoing' | 'local';

/** Incoming: one of my devices receives it. Outgoing: one of my devices sends it. */
export function direction(t: Transfer, myDevices: Set<string>): Direction {
  const receive = myDevices.has(t.destination_device_id);
  const send = myDevices.has(t.source_device_id);
  if (receive && send) return 'local';
  return receive ? 'incoming' : 'outgoing';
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
