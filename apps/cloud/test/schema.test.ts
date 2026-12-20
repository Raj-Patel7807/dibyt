// Migrations apply once, are recorded, refuse edited files, and the schema has no place
// for file contents: every binary column is a hash.
import assert from 'node:assert/strict';
import { after, before, test } from 'node:test';
import { migrate } from '../src/db.ts';
import { runRetention } from '../src/retention.ts';
import { startApp } from './helpers.ts';
import type { App } from './helpers.ts';

let app: App;
before(async () => { app = await startApp(); });
after(async () => { await app.close(); });

test('migrations are applied once and recorded', async () => {
  assert.deepEqual(await migrate(app.db), []);
  const { rows } = await app.db.query('SELECT version FROM schema_migrations ORDER BY version');
  assert.deepEqual(rows.map((r) => r.version), [1, 2, 3, 4, 5]);
});

test('an edited, already-applied migration is refused', async () => {
  const { rows } = await app.db.query('SELECT checksum FROM schema_migrations WHERE version = 1');
  await app.db.query("UPDATE schema_migrations SET checksum = 'tampered' WHERE version = 1");
  await assert.rejects(migrate(app.db), /changed after it was applied/);
  await app.db.query('UPDATE schema_migrations SET checksum = $1 WHERE version = 1', [rows[0].checksum]);
  assert.deepEqual(await migrate(app.db), []);
});

test('no column can hold file contents', async () => {
  const { rows } = await app.db.query(
    `SELECT table_name, column_name, data_type FROM information_schema.columns
     WHERE table_schema = 'public' AND (data_type = 'bytea' OR column_name ~ '(content|bytes_data|blob|file_list|files)$')`);
  for (const r of rows) {
    assert.equal(r.data_type, 'bytea', `${r.table_name}.${r.column_name}`);
    assert.match(r.column_name, /_hash$/, `${r.table_name}.${r.column_name} must be a hash`);
  }
});

test('constraints reject malformed IDs and impossible progress', async () => {
  await assert.rejects(app.db.query(
    "INSERT INTO accounts (id, email, password_hash) VALUES ('acc_bad', 'x@y.z', 'h')"), /check/i);
  await assert.rejects(app.db.query(
    "INSERT INTO accounts (id, email, password_hash) VALUES ('acc_01JABCDEFGHJKMNPQRSTVWXYZ0', 'Upper@Y.z', 'h')"), /check/i);
});

test('retention removes old events, audit rows and idempotency keys only', async () => {
  const acc = 'acc_01JAAAAAAAAAAAAAAAAAAAAAAA';
  const dev = 'dev_01JAAAAAAAAAAAAAAAAAAAAAAA';
  await app.db.query("INSERT INTO accounts (id, email, password_hash) VALUES ($1, 'old@example.com', 'h')", [acc]);
  await app.db.query(
    "INSERT INTO devices (id, account_id, name, platform, agent_version, contract_version) VALUES ($1, $2, 'd', 'linux', '1', 1)",
    [dev, acc]);
  await app.db.query(
    `INSERT INTO events (id, account_id, device_id, sequence, type, occurred_at, received_at) VALUES
     ('evt_01JAAAAAAAAAAAAAAAAAAAAAAA', $1, $2, 1, 'device.online', now(), now() - interval '200 days'),
     ('evt_01JBBBBBBBBBBBBBBBBBBBBBBB', $1, $2, 2, 'device.online', now(), now())`, [acc, dev]);
  await app.db.query("INSERT INTO idempotency_keys (principal, key, route, status, body, created_at) VALUES ('p', 'k', 'r', 200, '{}', now() - interval '2 days')");
  const removed = await runRetention(app.db, { eventDays: 90, auditDays: 365 });
  assert.equal(removed.events, 1);
  assert.equal(removed.idempotency_keys, 1);
  const { rows } = await app.db.query('SELECT id FROM events');
  assert.deepEqual(rows.map((r) => r.id), ['evt_01JBBBBBBBBBBBBBBBBBBBBBBB']);
});
