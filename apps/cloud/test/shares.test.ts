// Share links and download grants: what the public may see, redeem rules (expiry,
// revocation, limits, scope, login, publisher offline or unreachable), grant checks by
// the publisher agent, collection source status, and the share page's safety headers.
import assert from 'node:assert/strict';
import { after, before, describe, test } from 'node:test';
import { newId } from '../src/ids.ts';
import { addDevice, call, signUp, startApp } from './helpers.ts';
import type { App } from './helpers.ts';

let app: App;
before(async () => { app = await startApp(); });
after(async () => { await app.close(); });

// A publisher whose online device published one collection and advertises an address.
const FINGERPRINT = 'ab'.repeat(32);

async function publisher(email: string, opts: { endpoint?: string | null; fingerprint?: string | null } = {}) {
  const user = await signUp(app, email);
  const dev = await addDevice(app, user.access, 'studio-pc');
  const endpoint = opts.endpoint === undefined ? '203.0.113.7:9080' : opts.endpoint;
  const fingerprint = opts.fingerprint === undefined ? FINGERPRINT : opts.fingerprint;
  const hb = await call(app, 'POST', '/api/v1/agent/heartbeat', {
    token: dev.credential,
    body: { ...(endpoint ? { data_endpoint: endpoint } : {}), ...(fingerprint ? { data_fingerprint: fingerprint } : {}) } });
  assert.equal(hb.status, 200);
  const collectionId = newId('collection');
  const manifestId = newId('manifest');
  const pub = await call(app, 'POST', '/api/v1/agent/collections', {
    token: dev.credential,
    body: { id: collectionId, name: 'Holiday photos', manifest: { id: manifestId, version: 3, file_count: 12, total_bytes: 5000 } } });
  assert.equal(pub.status, 201);
  return { user, dev, collectionId, manifestId };
}

async function share(access: string, collectionId: string, body: Record<string, unknown> = {}) {
  const res = await call(app, 'POST', `/api/v1/collections/${collectionId}/shares`, { token: access, body });
  assert.equal(res.status, 201, JSON.stringify(res.body));
  return { id: res.body.share.id as string, token: res.body.token as string };
}

const lookup = (token: string) => call(app, 'POST', '/api/v1/public/shares/lookup', { body: { token } });
const redeem = (token: string, credential?: string) =>
  call(app, 'POST', '/api/v1/public/shares/redeem', { token: credential, body: { token } });
const verify = (credential: string, token: string) =>
  call(app, 'POST', '/api/v1/agent/grants/verify', { token: credential, body: { token } });

describe('share links', () => {
  test('the public sees names, totals and availability only', async () => {
    const p = await publisher('pub-view@example.com');
    const s = await share(p.user.access, p.collectionId, { max_downloads: 5 });
    const res = await lookup(s.token);
    assert.equal(res.status, 200);
    assert.equal(res.body.collection.name, 'Holiday photos');
    assert.equal(res.body.collection.version, 3);
    assert.equal(res.body.collection.total_bytes, 5000);
    assert.equal(res.body.source.online, true);
    assert.equal(res.body.source.reachable, true);
    assert.equal(res.body.share.downloads_left, 5);
    const text = JSON.stringify(res.body);
    for (const secret of ['203.0.113.7', FINGERPRINT, 'pub-view@example.com', p.dev.id, p.user.accountId, p.collectionId, s.token]) {
      assert.ok(!text.includes(secret), `public lookup must not reveal ${secret}`);
    }
    assert.equal((await lookup('dsh_' + 'x'.repeat(43))).status, 404, 'an unknown token is simply not found');
    assert.equal((await lookup('../../etc')).status, 400, 'too short to be a token');
    assert.equal((await lookup('../../etc/passwd/xx')).status, 404, 'not a token: not found');
  });

  test('redeem gives a grant; the publisher device checks it', async () => {
    const p = await publisher('pub-redeem@example.com');
    const s = await share(p.user.access, p.collectionId, { max_downloads: 2 });
    const res = await redeem(s.token);
    assert.equal(res.status, 201);
    assert.match(res.body.grant_token, /^dgr_/);
    assert.equal(res.body.source_endpoint, '203.0.113.7:9080', 'the address is given only to a redeemer');
    assert.equal(res.body.source_fingerprint, FINGERPRINT, 'the receiver pins the publisher TLS certificate');
    assert.equal(res.body.collection_id, p.collectionId);
    assert.equal(res.body.manifest_id, p.manifestId);

    const ok = await verify(p.dev.credential, res.body.grant_token);
    assert.equal(ok.status, 200);
    assert.equal(ok.body.collection_id, p.collectionId);
    const other = await addDevice(app, p.user.access, 'other-pc');
    assert.equal((await verify(other.credential, res.body.grant_token)).status, 404, 'only the source device can check it');
    assert.equal((await verify(p.dev.credential, s.token)).status, 404, 'a share token is not a grant');
    const stored = await app.db.query('SELECT token_hash FROM grants WHERE id = $1', [res.body.grant_id]);
    assert.ok(!stored.rows[0].token_hash.toString('utf8').includes(res.body.grant_token), 'only a hash is stored');

    // Download limit: the second redeem uses the last download.
    assert.equal((await redeem(s.token)).status, 201);
    const third = await redeem(s.token);
    assert.equal(third.status, 410);
    assert.match(third.body.error.message, /download limit/);
    assert.equal((await lookup(s.token)).status, 410);

    // Revoking the share ends grants already given out.
    await call(app, 'POST', `/api/v1/shares/${s.id}/revoke`, { token: p.user.access });
    assert.equal((await verify(p.dev.credential, res.body.grant_token)).status, 410);
    const gone = await lookup(s.token);
    assert.equal(gone.status, 410);
    assert.match(gone.body.error.message, /revoked/);
  });

  test('expired links, unpublished collections and expired grants are refused', async () => {
    const p = await publisher('pub-expire@example.com');
    const s = await share(p.user.access, p.collectionId);
    const g = await redeem(s.token);
    await app.db.query("UPDATE shares SET expires_at = now() - interval '1 second' WHERE id = $1", [s.id]);
    const res = await redeem(s.token);
    assert.equal(res.status, 410);
    assert.match(res.body.error.message, /expired/);

    const s2 = await share(p.user.access, p.collectionId);
    await app.db.query("UPDATE grants SET expires_at = now() - interval '1 second' WHERE id = $1", [g.body.grant_id]);
    assert.equal((await verify(p.dev.credential, g.body.grant_token)).status, 410, 'an expired grant is refused');
    const g2 = await redeem(s2.token);
    await call(app, 'POST', `/api/v1/collections/${p.collectionId}/unpublish`, { token: p.user.access });
    assert.equal((await verify(p.dev.credential, g2.body.grant_token)).status, 410, 'unpublishing ends grants');
    assert.equal((await lookup(s2.token)).status, 410);
  });

  test('scope and login options', async () => {
    const p = await publisher('pub-scope@example.com');
    const viewOnly = await share(p.user.access, p.collectionId, { scope: 'view' });
    assert.equal((await lookup(viewOnly.token)).body.share.scope, 'view');
    assert.equal((await redeem(viewOnly.token)).status, 403);
    assert.equal((await call(app, 'POST', `/api/v1/collections/${p.collectionId}/shares`,
                             { token: p.user.access, body: { scope: 'admin' } })).status, 400);

    const loginOnly = await share(p.user.access, p.collectionId, { require_login: true });
    assert.equal((await redeem(loginOnly.token)).status, 401, 'needs a linked receiver agent');
    const receiver = await signUp(app, 'receiver@example.com');
    const receiverDev = await addDevice(app, receiver.access, 'laptop');
    const res = await redeem(loginOnly.token, receiverDev.credential);
    assert.equal(res.status, 201);
    const row = await app.db.query('SELECT receiver_device_id FROM grants WHERE id = $1', [res.body.grant_id]);
    assert.equal(row.rows[0].receiver_device_id, receiverDev.id);
    assert.equal((await redeem(loginOnly.token, 'ddc_' + 'x'.repeat(43))).status, 401, 'a wrong credential is refused');
  });

  test('an offline or unreachable publisher cannot hand out grants', async () => {
    const noAddress = await publisher('pub-noaddr@example.com', { endpoint: null });
    const s1 = await share(noAddress.user.access, noAddress.collectionId);
    assert.equal((await lookup(s1.token)).body.source.reachable, false);
    const r1 = await redeem(s1.token);
    assert.equal(r1.status, 409);
    assert.match(r1.body.error.message, /advertise_endpoint/);

    const noTls = await publisher('pub-notls@example.com', { fingerprint: null });
    const s0 = await share(noTls.user.access, noTls.collectionId);
    const r0 = await redeem(s0.token);
    assert.equal(r0.status, 409, 'no TLS fingerprint: no grant, so a receiver never connects unencrypted');
    assert.match(r0.body.error.message, /fingerprint/);
    const used = await app.db.query('SELECT download_count FROM shares WHERE id = $1', [s0.id]);
    assert.equal(used.rows[0].download_count, 0);

    const offline = await publisher('pub-offline@example.com');
    const s2 = await share(offline.user.access, offline.collectionId);
    await app.db.query("UPDATE devices SET last_seen_at = now() - interval '2 days' WHERE id = $1", [offline.dev.id]);
    const info = await lookup(s2.token);
    assert.equal(info.body.source.online, false);
    assert.equal(info.body.source.stale, true, 'not seen for a day: stale');
    const r2 = await redeem(s2.token);
    assert.equal(r2.status, 409);
    assert.match(r2.body.error.message, /offline/);
    const before = await app.db.query('SELECT download_count FROM shares WHERE id = $1', [s2.id]);
    assert.equal(before.rows[0].download_count, 0, 'a refused redeem uses no download');

    await call(app, 'POST', `/api/v1/devices/${offline.dev.id}/revoke`, { token: offline.user.access });
    assert.equal((await lookup(s2.token)).status, 410, 'a removed device ends its links');
  });

  test('account view shows owner, source device, version and status', async () => {
    const p = await publisher('pub-account@example.com');
    const res = await call(app, 'GET', `/api/v1/collections/${p.collectionId}`, { token: p.user.access });
    assert.equal(res.body.owner_account_id, p.user.accountId);
    assert.equal(res.body.version, 3);
    assert.equal(res.body.published, true);
    assert.equal(res.body.source.device_name, 'studio-pc');
    assert.equal(res.body.source.online, true);
    assert.equal(res.body.source.stale, false);
  });

  test('share page is static, strict and keeps the token out of the URL path', async () => {
    const page = await fetch(`${app.base}/share`);
    assert.equal(page.status, 200);
    assert.match(page.headers.get('content-type') ?? '', /text\/html/);
    const csp = page.headers.get('content-security-policy') ?? '';
    assert.match(csp, /script-src 'self'/);
    assert.ok(!csp.includes('unsafe-inline'), 'no inline scripts allowed');
    assert.match(csp, /frame-ancestors 'none'/);
    assert.equal(page.headers.get('referrer-policy'), 'no-referrer');
    const html = await page.text();
    assert.ok(!/<script>[^<]/.test(html), 'no inline script in the page');
    const js = await (await fetch(`${app.base}/share.js`)).text();
    assert.match(js, /location\.hash/);
    assert.ok(!js.includes('innerHTML'), 'text is never inserted as HTML');
  });
});
