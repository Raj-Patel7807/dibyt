// Test harness: a fresh PostgreSQL database per test file (from TEST_DATABASE_URL,
// which must allow CREATE DATABASE), migrated, with the real HTTP server on a free port.
import { randomBytes } from 'node:crypto';
import type { AddressInfo } from 'node:net';
import pg from 'pg';
import { createPool, migrate } from '../src/db.ts';
import type { Db } from '../src/db.ts';
import { createServer } from '../src/http.ts';
import { buildRouter } from '../src/routes.ts';
import type { StaticFile } from '../src/static.ts';

export interface App {
  base: string;
  db: Db;
  close: () => Promise<void>;
}

export async function startApp(opts: { authLimit?: number; trustProxy?: boolean;
                                       dashboard?: (pathname: string) => StaticFile | null } = {}): Promise<App> {
  const adminUrl = process.env.TEST_DATABASE_URL;
  if (!adminUrl) throw new Error('set TEST_DATABASE_URL (see test/run-with-postgres.sh)');
  const name = `dibyt_test_${randomBytes(6).toString('hex')}`;
  const admin = new pg.Client({ connectionString: adminUrl });
  await admin.connect();
  await admin.query(`CREATE DATABASE ${name}`);
  await admin.end();

  const url = new URL(adminUrl);
  url.pathname = `/${name}`;
  const db = createPool(url.toString());
  await migrate(db);
  const server = createServer(buildRouter(), {
    db,
    allowedOrigins: ['https://app.dibyt.test'],
    trustProxy: opts.trustProxy ?? false,
    authLimitPerMinute: opts.authLimit ?? 1000,
    defaultLimitPerMinute: 100000,
    dashboard: opts.dashboard,
  });
  await new Promise<void>((resolve) => server.listen(0, '127.0.0.1', resolve));
  const port = (server.address() as AddressInfo).port;
  return {
    base: `http://127.0.0.1:${port}`,
    db,
    close: async () => {
      await new Promise<void>((resolve) => server.close(() => resolve()));
      await db.end();
      const cleanup = new pg.Client({ connectionString: adminUrl });
      await cleanup.connect();
      await cleanup.query(`DROP DATABASE IF EXISTS ${name} WITH (FORCE)`);
      await cleanup.end();
    },
  };
}

export interface Res {
  status: number;
  body: any; // parsed JSON; tests check the shape
  headers: Headers;
}

export async function call(app: App, method: string, path: string,
                           opts: { token?: string; body?: unknown; headers?: Record<string, string> } = {}): Promise<Res> {
  const headers: Record<string, string> = { ...(opts.headers ?? {}) };
  if (opts.token) headers.Authorization = `Bearer ${opts.token}`;
  let body: string | undefined;
  if (opts.body !== undefined) {
    headers['Content-Type'] ??= 'application/json';
    body = typeof opts.body === 'string' ? opts.body : JSON.stringify(opts.body);
  }
  const res = await fetch(app.base + path, { method, headers, body });
  const text = await res.text();
  return { status: res.status, body: text ? JSON.parse(text) : null, headers: res.headers };
}

export async function signUp(app: App, email: string): Promise<{ accountId: string; access: string; refresh: string }> {
  const password = 'correct horse battery staple';
  const reg = await call(app, 'POST', '/api/v1/auth/register', { body: { email, password } });
  if (reg.status !== 201) throw new Error(`register failed: ${JSON.stringify(reg.body)}`);
  const login = await call(app, 'POST', '/api/v1/auth/login', { body: { email, password } });
  if (login.status !== 200) throw new Error(`login failed: ${JSON.stringify(login.body)}`);
  return { accountId: reg.body.account.id, access: login.body.access_token, refresh: login.body.refresh_token };
}

export async function addDevice(app: App, access: string, name = 'laptop'): Promise<{ id: string; credential: string }> {
  const res = await call(app, 'POST', '/api/v1/devices', {
    token: access, body: { name, platform: 'linux', agent_version: '0.1.0' } });
  if (res.status !== 201) throw new Error(`device failed: ${JSON.stringify(res.body)}`);
  return { id: res.body.device.id, credential: res.body.credential };
}
