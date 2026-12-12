// Settings are checked before the service starts, secrets can come from files, and the
// health check reports a lost database. These tests need no running database.
import assert from 'node:assert/strict';
import { mkdtempSync, writeFileSync } from 'node:fs';
import type { AddressInfo } from 'node:net';
import { tmpdir } from 'node:os';
import path from 'node:path';
import { test } from 'node:test';
import { loadConfig } from '../src/config.ts';
import { createPool } from '../src/db.ts';
import { createServer } from '../src/http.ts';
import { buildRouter } from '../src/routes.ts';

const URL_OK = 'postgres://dibyt@db:5432/dibyt';

test('defaults apply when only the database is set', () => {
  const config = loadConfig({ DATABASE_URL: URL_OK });
  assert.equal(config.host, '127.0.0.1');
  assert.equal(config.port, 8080);
  assert.equal(config.trustProxy, false);
  assert.deepEqual(config.allowedOrigins, []);
  assert.equal(config.databasePassword, undefined);
});

test('every bad setting is reported in one error', () => {
  assert.throws(() => loadConfig({
    PORT: '99999', TRUST_PROXY: 'yes', ALLOWED_ORIGINS: 'https://ok.example,app.example.com,https://x.example/path',
    RATE_LIMIT: '1.5', DASHBOARD_DIR: '/no/such/dir',
  }), (err: Error) => {
    for (const part of ['DATABASE_URL (or DATABASE_URL_FILE) is required', 'PORT must be', 'TRUST_PROXY must be 0 or 1',
                        '"app.example.com"', '"https://x.example/path"', 'RATE_LIMIT must be', 'DASHBOARD_DIR']) {
      assert.ok(err.message.includes(part), `missing "${part}" in: ${err.message}`);
    }
    assert.ok(!err.message.includes('https://ok.example"'));
    return true;
  });
  assert.throws(() => loadConfig({ DATABASE_URL: 'mysql://x' }), /must start with postgres/);
});

test('secrets are read from files', () => {
  const dir = mkdtempSync(path.join(tmpdir(), 'dibyt-config-'));
  writeFileSync(path.join(dir, 'url'), `${URL_OK}\n`);
  writeFileSync(path.join(dir, 'password'), 'correct horse battery\n');
  writeFileSync(path.join(dir, 'empty'), '\n');
  const config = loadConfig({ DATABASE_URL_FILE: path.join(dir, 'url'),
                              DATABASE_PASSWORD_FILE: path.join(dir, 'password') });
  assert.equal(config.databaseUrl, URL_OK);
  assert.equal(config.databasePassword, 'correct horse battery');

  assert.throws(() => loadConfig({ DATABASE_URL: URL_OK, DATABASE_URL_FILE: path.join(dir, 'url') }), /not both/);
  assert.throws(() => loadConfig({ DATABASE_URL_FILE: path.join(dir, 'missing') }), /cannot be read/);
  assert.throws(() => loadConfig({ DATABASE_URL: URL_OK, DATABASE_PASSWORD_FILE: path.join(dir, 'empty') }), /is empty/);
});

test('a password from a file is used for the connection', async () => {
  const db = createPool(URL_OK, 'p@ss/word');
  try {
    assert.equal(new URL(db.options.connectionString!).password, encodeURIComponent('p@ss/word'));
  } finally {
    await db.end();
  }
});

test('health reports 503 when the database does not answer', async () => {
  const db = createPool('postgres://nobody@127.0.0.1:1/none');
  const server = createServer(buildRouter(), { db, allowedOrigins: [], trustProxy: false,
                                               authLimitPerMinute: 20, defaultLimitPerMinute: 600 });
  await new Promise<void>((resolve) => server.listen(0, '127.0.0.1', resolve));
  try {
    const res = await fetch(`http://127.0.0.1:${(server.address() as AddressInfo).port}/health`);
    assert.equal(res.status, 503);
    assert.equal((await res.json()).status, 'unavailable');
  } finally {
    await new Promise((resolve) => server.close(resolve));
    await db.end();
  }
});
