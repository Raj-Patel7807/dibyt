// @vitest-environment node
// The dashboard's API client and display rules against the real cloud service.
// Runs only when DIBYT_CLOUD_TEST_URL is set (see test/run-with-cloud.sh); agents are
// played by plain HTTP calls with device credentials, exactly as the C++ agent makes them.
import { beforeAll, describe, expect, it } from 'vitest';
import { Api } from './api';
import { availableCommands, isCommandConfirmed } from './contracts';
import { direction, shareStatus, sourceState } from './lookups';
import { memoryStorage } from './test/fakeCloud';

const BASE = process.env.DIBYT_CLOUD_TEST_URL ?? '';
const CROCKFORD = '0123456789ABCDEFGHJKMNPQRSTVWXYZ';
const newId = (prefix: string) =>
  `${prefix}_${Array.from({ length: 26 }, (_, i) => CROCKFORD[i === 0 ? 1 : Math.floor(Math.random() * 32)]).join('')}`;

async function agent(credential: string, path: string, body: unknown) {
  const res = await fetch(`${BASE}/api/v1${path}`, {
    method: 'POST',
    headers: { Authorization: `Bearer ${credential}`, 'Content-Type': 'application/json' },
    body: JSON.stringify(body),
  });
  const data = await res.json();
  if (!res.ok) throw new Error(`${path}: ${res.status} ${JSON.stringify(data)}`);
  return data;
}

describe.skipIf(!BASE)('dashboard client against the real cloud', () => {
  const api = new Api(BASE, memoryStorage());
  let publisher: { id: string; credential: string };
  let receiver: { id: string; credential: string };
  const collectionId = newId('col');
  const transferId = newId('trf');

  beforeAll(async () => {
    await api.register(`dash-${Date.now()}@example.com`, 'correct horse battery staple');
    const p = await api.createDevice('build-server', 'linux');
    const r = await api.createDevice('laptop', 'windows');
    publisher = { id: p.device.id, credential: p.credential };
    receiver = { id: r.device.id, credential: r.credential };
  });

  it('shows devices offline until they send a heartbeat, then online', async () => {
    let devices = (await api.devices()).items;
    expect(devices.map((d) => d.online)).toEqual([false, false]);
    await agent(publisher.credential, '/agent/heartbeat', { agent_version: '0.1.0', data_endpoint: '192.0.2.10:9080' });
    devices = (await api.devices()).items;
    expect(devices.find((d) => d.id === publisher.id)?.online).toBe(true);
    expect(devices.find((d) => d.id === receiver.id)?.online).toBe(false);
  });

  it('shows a collection published by the agent with its source availability', async () => {
    await agent(publisher.credential, '/agent/collections', {
      id: collectionId,
      name: 'dataset',
      manifest: { id: newId('man'), version: 1, file_count: 3, total_bytes: 4096 },
    });
    const [c] = (await api.collections()).items;
    expect(c).toMatchObject({ id: collectionId, name: 'dataset', version: 1, file_count: 3, total_bytes: 4096, published: true });
    expect(sourceState(c).label).toBe('Available');
    const detail = await api.collection(collectionId);
    expect(detail.manifests).toHaveLength(1);
  });

  it('sends a command that stays unconfirmed until the agent acknowledges it', async () => {
    await agent(receiver.credential, '/agent/transfers', {
      id: transferId,
      collection_id: collectionId,
      manifest_id: (await api.collection(collectionId)).manifests[0].id,
      source_device_id: publisher.id,
      state: 'paused',
      version: 1,
      bytes_total: 4096,
      bytes_verified: 1024,
      files_total: 3,
      files_verified: 1,
    });
    const t = await api.transfer(transferId);
    const mine = new Set([publisher.id, receiver.id]);
    expect(direction(t.destination_device_id, t.source_device_id, mine)).toBe('local');
    expect(direction(t.destination_device_id, t.source_device_id, new Set([receiver.id]))).toBe('incoming');
    expect(availableCommands(t.state)).toEqual(['resume', 'cancel']);

    const sent = await api.sendCommand(transferId, 'resume');
    expect(sent.state).toBe('pending');
    expect(isCommandConfirmed(sent.state)).toBe(false);
    await expect(api.sendCommand(transferId, 'pause')).rejects.toMatchObject({ status: 409 });

    const polled = await agent(receiver.credential, '/agent/commands/poll', { wait_seconds: 0 });
    expect(polled.items.map((c: { id: string }) => c.id)).toEqual([sent.id]);
    expect((await api.command(sent.id)).state).toBe('delivered');
    await agent(receiver.credential, `/agent/commands/${sent.id}/state`, { state: 'acknowledged' });
    const [latest] = (await api.commands(transferId)).items;
    expect(latest.state).toBe('acknowledged');
    expect(isCommandConfirmed(latest.state)).toBe(true);
  });

  it('creates, shows and revokes a share link', async () => {
    const { share, token } = await api.createShare(collectionId, { scope: 'download', require_login: false, max_downloads: 2 });
    expect(token).toMatch(/^dsh_/);
    expect(shareStatus(share)).toMatchObject({ label: 'Active', active: true });
    const lookup = await fetch(`${BASE}/api/v1/public/shares/lookup`, {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ token }),
    });
    expect(lookup.status).toBe(200);
    const revoked = await api.revokeShare(share.id);
    expect(shareStatus(revoked).label).toBe('Revoked');
    expect((await api.shares()).items[0].revoked_at).not.toBeNull();
  });

  it('loads activity and the security log, and revokes a device', async () => {
    expect((await api.audit()).items.some((a) => a.action === 'share.revoked')).toBe(true);
    await api.events();
    const revoked = await api.revokeDevice(receiver.id);
    expect(revoked.revoked_at).not.toBeNull();
    await expect(api.sendCommand(transferId, 'cancel')).rejects.toMatchObject({ status: 409 });
  });

  it('unpublishing shows the collection as unpublished', async () => {
    const c = await api.unpublish(collectionId);
    expect(sourceState(c).label).toBe('Unpublished');
  });

  it('signing out ends the session for good', async () => {
    await api.logout();
    expect(api.hasSession()).toBe(false);
    await expect(api.me()).rejects.toMatchObject({ status: 401 });
  });
});
