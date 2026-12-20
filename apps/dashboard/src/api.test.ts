import { beforeEach, describe, expect, it } from 'vitest';
import { Api, ApiError } from './api';
import { installFakeCloud, memoryStorage, type FakeState } from './test/fakeCloud';

const PASSWORD = 'correct horse battery staple';
let cloud: FakeState;
let storage: Storage;

beforeEach(() => {
  cloud = installFakeCloud();
  storage = memoryStorage();
});

describe('Api client', () => {
  it('keeps the refresh token in session storage and the access token in memory only', async () => {
    const api = new Api('', storage);
    expect(api.hasSession()).toBe(false);
    await api.login('me@example.com', PASSWORD);
    expect(storage.getItem('dibyt.refresh_token')).toMatch(/^drt_/);
    for (let i = 0; i < storage.length; i++) expect(storage.getItem(storage.key(i) ?? '')).not.toMatch(/^dat_/);
    const me = await api.me();
    expect(me.email).toBe('me@example.com');
    expect(cloud.requests.at(-1)?.headers.Authorization).toMatch(/^Bearer dat_/);
  });

  it('restores a session from the saved refresh token with one refresh for many calls', async () => {
    await new Api('', storage).login('me@example.com', PASSWORD);
    const fresh = new Api('', storage); // a page reload: no access token in memory
    await Promise.all([fresh.me(), fresh.devices(), fresh.collections()]);
    expect(cloud.requests.filter((r) => r.path === '/auth/refresh')).toHaveLength(1);
  });

  it('refreshes once on 401 and signs out when the refresh is refused', async () => {
    const api = new Api('', storage);
    await api.login('me@example.com', PASSWORD);
    let signedOut = false;
    api.onSignedOut = () => {
      signedOut = true;
    };
    const realFetch = globalThis.fetch;
    globalThis.fetch = (async (input: RequestInfo | URL, init?: RequestInit) => {
      const path = String(input);
      if (path.endsWith('/auth/refresh')) {
        return new Response(JSON.stringify({ error: { code: 'unauthorized', message: 'invalid or expired refresh token' } }), {
          status: 401,
        });
      }
      if (path.endsWith('/me')) return new Response(JSON.stringify({ error: { code: 'unauthorized', message: 'expired' } }), { status: 401 });
      return realFetch(input, init);
    }) as typeof fetch;
    await expect(api.me()).rejects.toMatchObject({ status: 401 });
    expect(signedOut).toBe(true);
    expect(storage.getItem('dibyt.refresh_token')).toBeNull();
    expect(api.hasSession()).toBe(false);
  });

  it('can refresh again after a call that was made while signed out', async () => {
    const api = new Api('', storage);
    await expect(api.me()).rejects.toMatchObject({ status: 401 }); // no session, so no refresh request
    await api.login('me@example.com', PASSWORD);
    const realFetch = globalThis.fetch;
    let expired = true; // the access token ran out: one 401, then the refreshed token works
    globalThis.fetch = (async (input: RequestInfo | URL, init?: RequestInit) => {
      if (String(input).endsWith('/me') && expired) {
        expired = false;
        return new Response(JSON.stringify({ error: { code: 'unauthorized', message: 'expired' } }), { status: 401 });
      }
      return realFetch(input, init);
    }) as typeof fetch;
    expect((await api.me()).email).toBe('me@example.com');
  });

  it('sends an Idempotency-Key with every POST and reports the cloud error message', async () => {
    cloud.transfers.push((await import('./test/fakeCloud')).transfer({ state: 'completed' }));
    const api = new Api('', storage);
    await api.login('me@example.com', PASSWORD);
    const err = await api.sendCommand('trf_01DOWNLOAD00000000000000000', 'pause').catch((e: unknown) => e);
    expect(err).toBeInstanceOf(ApiError);
    expect((err as ApiError).status).toBe(409);
    expect((err as ApiError).message).toBe('cannot pause a completed transfer');
    const post = cloud.requests.find((r) => r.path.endsWith('/commands'));
    expect(post?.headers['Idempotency-Key']).toMatch(/^[0-9a-f-]{36}$/);
  });

  it('turns a failed connection into a "network" error', async () => {
    globalThis.fetch = (async () => {
      throw new TypeError('Failed to fetch');
    }) as typeof fetch;
    const err = await new Api('', storage).login('me@example.com', PASSWORD).catch((e: unknown) => e);
    expect(err).toMatchObject({ code: 'network', status: 0 });
  });
});
