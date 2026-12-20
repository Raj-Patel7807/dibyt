// Website commands to agents: creation rules, routing to the right device only,
// long-poll wake-up, redelivery, the state machine, expiry, revoked devices,
// cross-account access, and versioned transfer snapshots.
import assert from 'node:assert/strict';
import { after, before, describe, test } from 'node:test';
import { newId } from '../src/ids.ts';
import { expireCommands } from '../src/routes.ts';
import { addDevice, call, signUp, startApp } from './helpers.ts';
import type { App } from './helpers.ts';

let app: App;
before(async () => { app = await startApp(); });
after(async () => { await app.close(); });

// A user with one device that reported one transfer in `state`.
async function setup(email: string, state = 'transferring') {
  const user = await signUp(app, email);
  const dev = await addDevice(app, user.access);
  const transferId = newId('transfer');
  const res = await call(app, 'POST', '/api/v1/agent/transfers', {
    token: dev.credential,
    body: { id: transferId, collection_id: newId('collection'), manifest_id: newId('manifest'), state, version: 1,
            bytes_total: 100, bytes_verified: 10, files_total: 1, files_verified: 0 } });
  assert.equal(res.status, 201);
  return { user, dev, transferId };
}

const poll = (credential: string, wait = 0) =>
  call(app, 'POST', '/api/v1/agent/commands/poll', { token: credential, body: { wait_seconds: wait } });
const answer = (credential: string, commandId: string, state: string, extra = {}) =>
  call(app, 'POST', `/api/v1/agent/commands/${commandId}/state`, { token: credential, body: { state, ...extra } });

describe('commands', () => {
  test('a command reaches only its device and follows the lifecycle', async () => {
    const { user, dev, transferId } = await setup('cmd-flow@example.com');
    const other = await addDevice(app, user.access, 'other');
    const created = await call(app, 'POST', `/api/v1/transfers/${transferId}/commands`,
                               { token: user.access, body: { type: 'pause' } });
    assert.equal(created.status, 201);
    assert.equal(created.body.state, 'pending', 'the website shows it as requested, not done');
    assert.equal(created.body.target_device_id, dev.id);
    const cmdId = created.body.id;

    assert.equal((await poll(other.credential)).body.items.length, 0, 'another device of the same account gets nothing');
    const got = await poll(dev.credential);
    assert.deepEqual(got.body.items.map((c: { id: string }) => c.id), [cmdId]);
    assert.equal(got.body.items[0].state, 'delivered');
    assert.equal((await poll(dev.credential)).body.items.length, 0, 'not resent right away');

    assert.equal((await answer(other.credential, cmdId, 'acknowledged')).status, 404, 'other devices cannot answer');
    assert.equal((await answer(dev.credential, cmdId, 'completed')).status, 409, 'must be acknowledged first');
    assert.equal((await answer(dev.credential, cmdId, 'acknowledged')).status, 200);
    assert.equal((await answer(dev.credential, cmdId, 'acknowledged')).status, 200, 'repeating a state is harmless');
    const done = await answer(dev.credential, cmdId, 'completed', { result_message: 'paused' });
    assert.equal(done.status, 200);
    assert.ok(done.body.finished_at);
    assert.equal((await answer(dev.credential, cmdId, 'failed')).status, 409, 'a final state never changes');

    const seen = await call(app, 'GET', `/api/v1/commands/${cmdId}`, { token: user.access });
    assert.equal(seen.body.state, 'completed');
    assert.equal(seen.body.result.message, 'paused');
    const list = await call(app, 'GET', `/api/v1/transfers/${transferId}/commands`, { token: user.access });
    assert.deepEqual(list.body.items.map((c: { id: string }) => c.id), [cmdId]);
    const actions = (await call(app, 'GET', '/api/v1/audit', { token: user.access })).body.items
      .map((i: { action: string }) => i.action);
    for (const a of ['command.pause', 'command.acknowledged', 'command.completed']) assert.ok(actions.includes(a), a);
  });

  test('creation checks type, ownership and the last reported state', async () => {
    const { user, transferId } = await setup('cmd-rules@example.com', 'paused');
    const bob = await signUp(app, 'cmd-rules-bob@example.com');
    const create = (token: string, type: string, id = transferId) =>
      call(app, 'POST', `/api/v1/transfers/${id}/commands`, { token, body: { type } });
    assert.equal((await create(user.access, 'explode')).status, 400);
    assert.equal((await create(user.access, 'constructor')).status, 400, 'names every object has are not commands');
    assert.equal((await create(user.access, 'pause')).status, 409, 'a paused transfer cannot be paused');
    assert.equal((await create(user.access, 'retry')).status, 409, 'only a failed transfer can be retried');
    assert.equal((await create(bob.access, 'resume')).status, 404, "another account's transfer does not exist for you");
    assert.equal((await create(user.access, 'resume', newId('transfer'))).status, 404);
    const ok = await create(user.access, 'resume');
    assert.equal(ok.status, 201);
    assert.equal((await call(app, 'GET', `/api/v1/commands/${ok.body.id}`, { token: bob.access })).status, 404);
    assert.equal((await call(app, 'GET', `/api/v1/transfers/${transferId}/commands`, { token: bob.access })).body.items.length, 0);
  });

  test('a waiting poll wakes up when a command is created', async () => {
    const { user, dev, transferId } = await setup('cmd-wake@example.com');
    const started = Date.now();
    const waiting = poll(dev.credential, 10);
    await new Promise((r) => setTimeout(r, 200));
    const created = await call(app, 'POST', `/api/v1/transfers/${transferId}/commands`,
                               { token: user.access, body: { type: 'cancel' } });
    const got = await waiting;
    assert.equal(got.body.items[0]?.id, created.body.id);
    assert.ok(Date.now() - started < 5000, 'delivered without waiting for the poll timeout');
    const dev2 = await call(app, 'GET', `/api/v1/devices/${dev.id}`, { token: user.access });
    assert.equal(dev2.body.online, true, 'polling counts as being online');
  });

  test('unanswered commands are delivered again; old ones expire', async () => {
    const { user, dev, transferId } = await setup('cmd-expire@example.com');
    const created = await call(app, 'POST', `/api/v1/transfers/${transferId}/commands`,
                               { token: user.access, body: { type: 'pause' } });
    const cmdId = created.body.id;
    assert.equal((await poll(dev.credential)).body.items.length, 1);
    // Pretend the answer was lost 31 s ago: the next poll sends it again.
    await app.db.query("UPDATE commands SET delivered_at = now() - interval '31 seconds' WHERE id = $1", [cmdId]);
    assert.deepEqual((await poll(dev.credential)).body.items.map((c: { id: string }) => c.id), [cmdId]);

    // Past its expiry (plus grace), a delivered command expires and cannot be acknowledged.
    await app.db.query("UPDATE commands SET expires_at = now() - interval '2 minutes' WHERE id = $1", [cmdId]);
    assert.equal(await expireCommands(app.db), 1);
    assert.equal((await answer(dev.credential, cmdId, 'acknowledged')).status, 409);
    const seen = await call(app, 'GET', `/api/v1/commands/${cmdId}`, { token: user.access });
    assert.equal(seen.body.state, 'expired');

    // A pending command past expiry is never delivered.
    const late = await call(app, 'POST', `/api/v1/transfers/${transferId}/commands`,
                            { token: user.access, body: { type: 'pause' } });
    await app.db.query("UPDATE commands SET expires_at = now() - interval '1 second' WHERE id = $1", [late.body.id]);
    assert.equal((await poll(dev.credential)).body.items.length, 0);
    assert.equal((await call(app, 'GET', `/api/v1/commands/${late.body.id}`, { token: user.access })).body.state, 'expired');
  });

  test('revoking a device ends its open commands and blocks new ones', async () => {
    const { user, dev, transferId } = await setup('cmd-revoke@example.com');
    const created = await call(app, 'POST', `/api/v1/transfers/${transferId}/commands`,
                               { token: user.access, body: { type: 'pause' } });
    assert.equal((await call(app, 'POST', `/api/v1/devices/${dev.id}/revoke`, { token: user.access })).status, 200);
    const seen = await call(app, 'GET', `/api/v1/commands/${created.body.id}`, { token: user.access });
    assert.equal(seen.body.state, 'expired');
    assert.equal(seen.body.result.code, 'device_revoked');
    assert.equal((await poll(dev.credential)).status, 401, 'a revoked device cannot poll');
    assert.equal((await call(app, 'POST', `/api/v1/transfers/${transferId}/commands`,
                             { token: user.access, body: { type: 'cancel' } })).status, 409);
  });

  test('finished transfers do not change again', async () => {
    const { dev, transferId } = await setup('cmd-final@example.com', 'completed');
    const res = await call(app, 'POST', '/api/v1/agent/transfers', {
      token: dev.credential,
      body: { id: transferId, collection_id: newId('collection'), manifest_id: newId('manifest'), state: 'queued',
              version: 2, bytes_total: 100, bytes_verified: 0, files_total: 1, files_verified: 0 } });
    assert.equal(res.status, 409);
  });
});
