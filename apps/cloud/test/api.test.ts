// Cloud API over real HTTP and PostgreSQL: accounts and sessions, devices and
// credentials, metadata registration by agents, shares, transfers, events, audit,
// cross-account access (IDOR), idempotency, validation and rate limits.
import assert from 'node:assert/strict';
import { after, before, describe, test } from 'node:test';
import { newId } from '../src/ids.ts';
import { RateLimiter } from '../src/http.ts';
import { addDevice, call, signUp, startApp } from './helpers.ts';
import type { App } from './helpers.ts';

let app: App;
before(async () => { app = await startApp(); });
after(async () => { await app.close(); });

const manifest = (version: number) => ({ id: newId('manifest'), version, file_count: 3, total_bytes: 4096 });

describe('accounts and sessions', () => {
  test('register validates input and refuses duplicates', async () => {
    const weak = await call(app, 'POST', '/api/v1/auth/register', { body: { email: 'a@example.com', password: 'short' } });
    assert.equal(weak.status, 400);
    assert.equal(weak.body.error.code, 'invalid_argument');
    assert.match(weak.body.error.request_id, /^req_/);
    const extra = await call(app, 'POST', '/api/v1/auth/register',
                             { body: { email: 'a@example.com', password: 'long enough password', admin: true } });
    assert.equal(extra.status, 400, 'unknown fields are rejected');
    await signUp(app, 'Case@Example.com');
    const dup = await call(app, 'POST', '/api/v1/auth/register',
                           { body: { email: 'case@example.com', password: 'another long password' } });
    assert.equal(dup.status, 409, 'emails are compared case-insensitively');
  });

  test('wrong password and unknown email give the same answer', async () => {
    await signUp(app, 'login@example.com');
    const wrong = await call(app, 'POST', '/api/v1/auth/login', { body: { email: 'login@example.com', password: 'nope nope nope' } });
    const unknown = await call(app, 'POST', '/api/v1/auth/login', { body: { email: 'ghost@example.com', password: 'nope nope nope' } });
    assert.equal(wrong.status, 401);
    assert.equal(unknown.status, 401);
    assert.equal(wrong.body.error.message, unknown.body.error.message);
  });

  test('refresh rotates tokens; reusing an old refresh token revokes the session', async () => {
    const user = await signUp(app, 'refresh@example.com');
    assert.equal((await call(app, 'GET', '/api/v1/me', { token: user.access })).status, 200);
    const rotated = await call(app, 'POST', '/api/v1/auth/refresh', { body: { refresh_token: user.refresh } });
    assert.equal(rotated.status, 200);
    assert.notEqual(rotated.body.refresh_token, user.refresh);
    assert.equal((await call(app, 'GET', '/api/v1/me', { token: user.access })).status, 401, 'old access token is replaced');
    assert.equal((await call(app, 'GET', '/api/v1/me', { token: rotated.body.access_token })).status, 200);

    const replay = await call(app, 'POST', '/api/v1/auth/refresh', { body: { refresh_token: user.refresh } });
    assert.equal(replay.status, 401);
    assert.equal((await call(app, 'GET', '/api/v1/me', { token: rotated.body.access_token })).status, 401,
                 'reuse detection ends the whole session');
    const after = await call(app, 'POST', '/api/v1/auth/refresh', { body: { refresh_token: rotated.body.refresh_token } });
    assert.equal(after.status, 401);
  });

  test('logout revokes the session', async () => {
    const user = await signUp(app, 'logout@example.com');
    assert.equal((await call(app, 'POST', '/api/v1/auth/logout', { token: user.access })).status, 204);
    assert.equal((await call(app, 'GET', '/api/v1/me', { token: user.access })).status, 401);
  });
});

describe('devices', () => {
  test('register, heartbeat/online, rotate and revoke', async () => {
    const user = await signUp(app, 'devices@example.com');
    const dev = await addDevice(app, user.access);
    let got = await call(app, 'GET', `/api/v1/devices/${dev.id}`, { token: user.access });
    assert.equal(got.status, 200);
    assert.equal(got.body.online, false);

    const hb = await call(app, 'POST', '/api/v1/agent/heartbeat',
                          { token: dev.credential, body: { data_endpoint: '192.168.1.20:9080', agent_version: '0.2.0' } });
    assert.equal(hb.status, 200);
    got = await call(app, 'GET', `/api/v1/devices/${dev.id}`, { token: user.access });
    assert.equal(got.body.online, true);
    assert.equal(got.body.data_endpoint, '192.168.1.20:9080');
    const bad = await call(app, 'POST', '/api/v1/agent/heartbeat', { token: dev.credential, body: { data_endpoint: 'not an endpoint' } });
    assert.equal(bad.status, 400);
    const fp = 'c0'.repeat(32);
    assert.equal((await call(app, 'POST', '/api/v1/agent/heartbeat', { token: dev.credential, body: { data_fingerprint: fp } })).status, 200);
    got = await call(app, 'GET', `/api/v1/devices/${dev.id}`, { token: user.access });
    assert.equal(got.body.data_fingerprint, fp);
    assert.equal(got.body.data_endpoint, '192.168.1.20:9080', 'fields left out keep their value');
    for (const wrong of ['C0'.repeat(32), 'c0'.repeat(31), 'zz'.repeat(32)]) {
      const res = await call(app, 'POST', '/api/v1/agent/heartbeat', { token: dev.credential, body: { data_fingerprint: wrong } });
      assert.equal(res.status, 400, wrong);
    }

    const rotated = await call(app, 'POST', `/api/v1/devices/${dev.id}/credentials`, { token: user.access });
    assert.equal(rotated.status, 200);
    assert.equal((await call(app, 'POST', '/api/v1/agent/heartbeat', { token: dev.credential })).status, 401,
                 'old credential stops working');
    assert.equal((await call(app, 'POST', '/api/v1/agent/heartbeat', { token: rotated.body.credential })).status, 200);

    const revoked = await call(app, 'POST', `/api/v1/devices/${dev.id}/revoke`, { token: user.access });
    assert.equal(revoked.status, 200);
    assert.ok(revoked.body.revoked_at);
    assert.equal((await call(app, 'POST', '/api/v1/agent/heartbeat', { token: rotated.body.credential })).status, 401);
    assert.equal((await call(app, 'POST', `/api/v1/devices/${dev.id}/revoke`, { token: user.access })).status, 200,
                 'revoking twice is harmless');
    assert.equal((await call(app, 'POST', `/api/v1/devices/${dev.id}/credentials`, { token: user.access })).status, 409);
  });

  test('Idempotency-Key replays the first response', async () => {
    const user = await signUp(app, 'idem@example.com');
    const body = { name: 'nas', platform: 'linux', agent_version: '0.1.0' };
    const headers = { 'Idempotency-Key': 'create-nas-1' };
    const first = await call(app, 'POST', '/api/v1/devices', { token: user.access, body, headers });
    const second = await call(app, 'POST', '/api/v1/devices', { token: user.access, body, headers });
    assert.equal(first.status, 201);
    assert.equal(second.status, 201);
    assert.equal(second.headers.get('idempotent-replayed'), 'true');
    assert.equal(second.body.device.id, first.body.device.id);
    const list = await call(app, 'GET', '/api/v1/devices', { token: user.access });
    assert.equal(list.body.items.length, 1, 'only one device was created');
    const other = await call(app, 'POST', `/api/v1/devices/${first.body.device.id}/credentials`, { token: user.access, headers });
    assert.equal(other.status, 409, 'same key on a different request');
  });

  test('pagination returns newest first with a cursor', async () => {
    const user = await signUp(app, 'pages@example.com');
    const ids = [];
    for (let i = 0; i < 3; i++) ids.push((await addDevice(app, user.access, `d${i}`)).id);
    const first = await call(app, 'GET', '/api/v1/devices?limit=2', { token: user.access });
    assert.deepEqual(first.body.items.map((d: { id: string }) => d.id), [ids[2], ids[1]]);
    const second = await call(app, 'GET', `/api/v1/devices?limit=2&cursor=${first.body.next_cursor}`, { token: user.access });
    assert.deepEqual(second.body.items.map((d: { id: string }) => d.id), [ids[0]]);
    assert.equal(second.body.next_cursor, null);
    assert.equal((await call(app, 'GET', '/api/v1/devices?limit=500', { token: user.access })).status, 400);
    assert.equal((await call(app, 'GET', '/api/v1/devices?cursor=xyz', { token: user.access })).status, 400);
  });
});

describe('metadata from agents, shares, transfers, events', () => {
  test('full flow with ownership checks against another account', async () => {
    const alice = await signUp(app, 'alice@example.com');
    const bob = await signUp(app, 'bob@example.com');
    const aliceDev = await addDevice(app, alice.access, 'alice-laptop');
    const bobDev = await addDevice(app, bob.access, 'bob-laptop');
    const collectionId = newId('collection');

    // Publish metadata only: a file list or file contents are refused.
    const withFiles = await call(app, 'POST', '/api/v1/agent/collections', {
      token: aliceDev.credential, body: { id: collectionId, name: 'data', manifest: manifest(1), files: [{ path: 'a' }] } });
    assert.equal(withFiles.status, 400);
    const withContent = await call(app, 'POST', '/api/v1/agent/collections', {
      token: aliceDev.credential, body: { id: collectionId, name: 'data', manifest: { ...manifest(1), content: 'AAAA' } } });
    assert.equal(withContent.status, 400);

    const published = await call(app, 'POST', '/api/v1/agent/collections',
                                 { token: aliceDev.credential, body: { id: collectionId, name: 'data', manifest: manifest(1) } });
    assert.equal(published.status, 201);
    const v2 = manifest(2);
    const updated = await call(app, 'POST', '/api/v1/agent/collections',
                               { token: aliceDev.credential, body: { id: collectionId, name: 'data v2', manifest: v2 } });
    assert.equal(updated.status, 200);
    assert.equal(updated.body.current_manifest_id, v2.id);
    const older = await call(app, 'POST', '/api/v1/agent/collections',
                             { token: aliceDev.credential, body: { id: collectionId, name: 'x', manifest: manifest(1) } });
    assert.equal(older.status, 409, 'versions only go up');
    const hijack = await call(app, 'POST', '/api/v1/agent/collections',
                              { token: bobDev.credential, body: { id: collectionId, name: 'mine', manifest: manifest(3) } });
    assert.equal(hijack.status, 409, "another account's device cannot take over the collection");

    const detail = await call(app, 'GET', `/api/v1/collections/${collectionId}`, { token: alice.access });
    assert.equal(detail.status, 200);
    assert.equal(detail.body.manifests.length, 2);

    // Bob can see none of Alice's data and change none of it.
    assert.equal((await call(app, 'GET', `/api/v1/collections/${collectionId}`, { token: bob.access })).status, 404);
    assert.equal((await call(app, 'GET', `/api/v1/devices/${aliceDev.id}`, { token: bob.access })).status, 404);
    assert.equal((await call(app, 'POST', `/api/v1/devices/${aliceDev.id}/revoke`, { token: bob.access })).status, 404);
    assert.equal((await call(app, 'POST', `/api/v1/devices/${aliceDev.id}/credentials`, { token: bob.access })).status, 404);
    assert.equal((await call(app, 'POST', `/api/v1/collections/${collectionId}/shares`, { token: bob.access })).status, 404);
    assert.equal((await call(app, 'POST', `/api/v1/collections/${collectionId}/unpublish`, { token: bob.access })).status, 404);
    assert.equal((await call(app, 'POST', `/api/v1/agent/collections/${collectionId}/unpublish`, { token: bobDev.credential })).status, 404);
    assert.equal((await call(app, 'GET', '/api/v1/collections', { token: bob.access })).body.items.length, 0);

    // Shares: token shown once, stored hashed.
    const share = await call(app, 'POST', `/api/v1/collections/${collectionId}/shares`,
                             { token: alice.access, body: { max_downloads: 5 } });
    assert.equal(share.status, 201);
    assert.match(share.body.token, /^dsh_/);
    const shareId = share.body.share.id;
    const stored = await app.db.query('SELECT token_hash FROM shares WHERE id = $1', [shareId]);
    assert.ok(!stored.rows[0].token_hash.toString('utf8').includes(share.body.token));
    assert.equal((await call(app, 'GET', `/api/v1/shares/${shareId}`, { token: bob.access })).status, 404);
    assert.equal((await call(app, 'POST', `/api/v1/shares/${shareId}/revoke`, { token: bob.access })).status, 404);
    const pastExpiry = await call(app, 'POST', `/api/v1/collections/${collectionId}/shares`,
                                  { token: alice.access, body: { expires_at: '2001-01-01T00:00:00Z' } });
    assert.equal(pastExpiry.status, 400);

    // Transfers reported by the receiving device.
    const transferId = newId('transfer');
    const report = (state: string, verified: number, version: number, durable?: number) => call(app, 'POST', '/api/v1/agent/transfers', {
      token: aliceDev.credential,
      body: { id: transferId, collection_id: collectionId, manifest_id: v2.id, state, version, bytes_total: 4096,
              bytes_verified: verified, bytes_durable: durable, files_total: 3, files_verified: 0 } });
    assert.equal((await report('queued', 0, 1)).status, 201);
    assert.equal((await report('connecting', 0, 2)).status, 200);
    assert.equal((await report('transferring', 9999, 3)).status, 400, 'verified bytes cannot exceed the total');
    assert.equal((await report('transferring', 1024, 3, 512)).status, 400, 'durable bytes include the verified ones');
    assert.equal((await report('transferring', 1024, 3, 9999)).status, 400, 'durable bytes cannot exceed the total');
    const started = await report('transferring', 1024, 3);
    assert.equal(started.status, 200);
    assert.equal(started.body.bytes_durable, null, 'an agent may leave out bytes_durable');
    assert.equal((await report('transferring', 1024, 4, 2048)).body.bytes_durable, 2048);
    const late = await report('queued', 0, 2);
    assert.equal(late.status, 200, 'an older snapshot that arrives late is accepted but ignored');
    assert.equal(late.body.state, 'transferring');
    const t = await call(app, 'GET', `/api/v1/transfers/${transferId}`, { token: alice.access });
    assert.equal(t.body.state, 'transferring');
    assert.equal(t.body.bytes_verified, 1024);
    assert.equal((await call(app, 'GET', `/api/v1/transfers/${transferId}`, { token: bob.access })).status, 404);
    const stolen = await call(app, 'POST', '/api/v1/agent/transfers', {
      token: bobDev.credential,
      body: { id: transferId, collection_id: collectionId, manifest_id: v2.id, state: 'canceled', version: 9, bytes_total: 1,
              bytes_verified: 0, files_total: 1, files_verified: 0 } });
    assert.equal(stolen.status, 409, "a device cannot update another device's transfer");

    // Events: duplicates are counted, not stored twice.
    const event = { id: newId('event'), type: 'transfer.progress', sequence: 1, occurred_at: new Date().toISOString(),
                    transfer_id: transferId, data: { bytes_verified: 1024 } };
    const posted = await call(app, 'POST', '/api/v1/agent/events', { token: aliceDev.credential, body: { events: [event] } });
    assert.deepEqual(posted.body, { accepted: 1, duplicates: 0 });
    const again = await call(app, 'POST', '/api/v1/agent/events', { token: aliceDev.credential, body: { events: [event] } });
    assert.deepEqual(again.body, { accepted: 0, duplicates: 1 });
    const badType = await call(app, 'POST', '/api/v1/agent/events', {
      token: aliceDev.credential, body: { events: [{ ...event, id: newId('event'), sequence: 2, type: 'file.uploaded' }] } });
    assert.equal(badType.status, 400);
    assert.equal((await call(app, 'GET', '/api/v1/events', { token: alice.access })).body.items.length, 1);
    assert.equal((await call(app, 'GET', '/api/v1/events', { token: bob.access })).body.items.length, 0);

    // Unpublishing revokes its shares; new shares are refused.
    const unpub = await call(app, 'POST', `/api/v1/agent/collections/${collectionId}/unpublish`, { token: aliceDev.credential });
    assert.equal(unpub.status, 200);
    assert.ok(unpub.body.unpublished_at);
    const shareAfter = await call(app, 'GET', `/api/v1/shares/${shareId}`, { token: alice.access });
    assert.ok(shareAfter.body.revoked_at);
    assert.equal((await call(app, 'POST', `/api/v1/collections/${collectionId}/shares`, { token: alice.access })).status, 409);

    // The audit log records security-relevant actions for the owner only.
    const auditLog = await call(app, 'GET', '/api/v1/audit', { token: alice.access });
    const actions = auditLog.body.items.map((i: { action: string }) => i.action);
    for (const a of ['device.registered', 'collection.published', 'share.created', 'collection.unpublished']) {
      assert.ok(actions.includes(a), `audit has ${a}`);
    }
  });
});

describe('request handling', () => {
  test('tokens only work on their own kind of route', async () => {
    const user = await signUp(app, 'kinds@example.com');
    const dev = await addDevice(app, user.access);
    assert.equal((await call(app, 'GET', '/api/v1/devices', { token: dev.credential })).status, 401);
    assert.equal((await call(app, 'POST', '/api/v1/agent/heartbeat', { token: user.access })).status, 401);
    assert.equal((await call(app, 'GET', '/api/v1/devices')).status, 401);
  });

  test('IDs, methods, bodies and origins are validated', async () => {
    const user = await signUp(app, 'valid@example.com');
    assert.equal((await call(app, 'GET', '/api/v1/devices/dev_123', { token: user.access })).status, 400);
    assert.equal((await call(app, 'GET', `/api/v1/devices/${newId('device')}`, { token: user.access })).status, 404);
    assert.equal((await call(app, 'DELETE', '/api/v1/devices', { token: user.access })).status, 405);
    assert.equal((await call(app, 'GET', '/api/v1/nothing', { token: user.access })).status, 404);
    assert.equal((await call(app, 'POST', '/api/v1/auth/login', { body: '{not json' })).status, 400);
    assert.equal((await call(app, 'POST', '/api/v1/auth/login', { body: 'x'.repeat(70000) })).status, 413);
    assert.equal((await call(app, 'POST', '/api/v1/auth/login',
                             { body: '{}', headers: { 'Content-Type': 'text/plain' } })).status, 400);
    assert.deepEqual((await call(app, 'GET', '/health')).body, { status: 'ok', version: '0.1.0' });
    const foreign = await call(app, 'GET', '/health', { headers: { Origin: 'https://evil.example' } });
    assert.equal(foreign.status, 403);
    const allowed = await call(app, 'GET', '/health', { headers: { Origin: 'https://app.dibyt.test' } });
    assert.equal(allowed.headers.get('access-control-allow-origin'), 'https://app.dibyt.test');
  });
});

describe('rate limits', () => {
  test('login attempts per IP are limited', async () => {
    const limited = await startApp({ authLimit: 3 });
    try {
      const attempt = () => call(limited, 'POST', '/api/v1/auth/login',
                                 { body: { email: 'x@example.com', password: 'whatever whatever' } });
      for (let i = 0; i < 3; i++) assert.equal((await attempt()).status, 401);
      const blocked = await attempt();
      assert.equal(blocked.status, 429);
      assert.equal(blocked.body.error.code, 'rate_limited');
    } finally {
      await limited.close();
    }
  });

  test('behind a proxy, a client cannot dodge the limit with its own X-Forwarded-For', async () => {
    const limited = await startApp({ authLimit: 2, trustProxy: true });
    try {
      const attempt = (forwarded: string) => call(limited, 'POST', '/api/v1/auth/login', {
        body: { email: 'x@example.com', password: 'whatever whatever' }, headers: { 'X-Forwarded-For': forwarded } });
      // The proxy appends the real client (198.51.100.9); the first entries are made up.
      for (const fake of ['10.0.0.1', '10.0.0.2']) assert.equal((await attempt(`${fake}, 198.51.100.9`)).status, 401);
      assert.equal((await attempt('10.0.0.3, 198.51.100.9')).status, 429, 'same real client: limited');
      assert.equal((await attempt('198.51.100.10')).status, 401, 'another client has its own limit');
    } finally {
      await limited.close();
    }
  });

  test('the limiter keeps memory bounded and drops finished windows first', () => {
    const limiter = new RateLimiter();
    const t0 = 1_000_000;
    assert.equal(limiter.allow('busy', 1, t0), true);
    assert.equal(limiter.allow('busy', 1, t0 + 1), false);
    for (let i = 1; i < RateLimiter.MAX_KEYS; i++) limiter.allow(`old-${i}`, 5, t0 - 60_000);
    assert.equal(limiter.allow('new', 5, t0 + 2), true);
    assert.equal(limiter.allow('busy', 1, t0 + 3), false, 'an open window survives the clean-up');
  });
});
