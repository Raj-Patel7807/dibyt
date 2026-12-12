// The cloud serves the built web dashboard from memory, on the same origin as the API.
import assert from 'node:assert/strict';
import { mkdirSync, mkdtempSync, rmSync, symlinkSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import path from 'node:path';
import { after, before, test } from 'node:test';
import { loadDashboard } from '../src/static.ts';
import { call, signUp, startApp, type App } from './helpers.ts';

let app: App;
let dir: string;
let outside: string;

before(async () => {
  dir = mkdtempSync(path.join(tmpdir(), 'dibyt-dash-'));
  outside = mkdtempSync(path.join(tmpdir(), 'dibyt-outside-'));
  mkdirSync(path.join(dir, 'assets'));
  writeFileSync(path.join(dir, 'index.html'), '<!DOCTYPE html><div id="root"></div>');
  writeFileSync(path.join(dir, 'assets', 'index-abc123.js'), 'console.log(1)');
  writeFileSync(path.join(dir, 'notes.md'), 'not a served type');
  writeFileSync(path.join(outside, 'secret.txt'), 'outside the dashboard');
  try {
    symlinkSync(path.join(outside, 'secret.txt'), path.join(dir, 'link.txt'));
  } catch {
    // Creating links can need extra rights on Windows; the check below still runs.
  }
  app = await startApp({ dashboard: loadDashboard(dir) });
});

after(async () => {
  await app.close();
  rmSync(dir, { recursive: true, force: true });
  rmSync(outside, { recursive: true, force: true });
});

async function get(p: string) {
  const res = await fetch(app.base + p);
  return { status: res.status, text: await res.text(), headers: res.headers };
}

test('app routes get index.html with a strict CSP; assets are cached', async () => {
  for (const p of ['/', '/devices', '/transfers/trf_01ABC', '/shares']) {
    const page = await get(p);
    assert.equal(page.status, 200, p);
    assert.match(page.text, /id="root"/);
    assert.match(page.headers.get('content-type') ?? '', /^text\/html/);
    const csp = page.headers.get('content-security-policy') ?? '';
    assert.match(csp, /script-src 'self'/);
    assert.match(csp, /frame-ancestors 'none'/);
    assert.doesNotMatch(csp, /unsafe-inline|unsafe-eval/);
    assert.equal(page.headers.get('cache-control'), 'no-cache');
  }
  const js = await get('/assets/index-abc123.js');
  assert.equal(js.status, 200);
  assert.match(js.headers.get('content-type') ?? '', /^text\/javascript/);
  assert.match(js.headers.get('cache-control') ?? '', /immutable/);
});

test('only loaded files are served: no traversal, links, unknown types or API fallthrough', async () => {
  for (const p of ['/notes.md', '/link.txt', '/assets/missing.js', '/../outside/secret.txt', '/%2e%2e/secret.txt',
                   '/assets/..%2f..%2fsecret.txt']) {
    const res = await get(p);
    assert.equal(res.status, 404, p);
    assert.doesNotMatch(res.text, /outside the dashboard/);
  }
  const api = await get('/api/v1/nope');
  assert.equal(api.status, 404);
  assert.equal(JSON.parse(api.text).error.code, 'not_found');
  // API routes and the share page still win over the dashboard.
  assert.equal((await get('/health')).status, 200);
  assert.match((await get('/share')).text, /share\.js/);
  const post = await fetch(`${app.base}/devices`, { method: 'POST' });
  assert.equal(post.status, 404);
});

test('a same-origin browser POST is allowed; other origins still need to be listed', async () => {
  const email = `dash-${Date.now()}@example.com`;
  await signUp(app, email);
  const same = await call(app, 'POST', '/api/v1/auth/login', {
    headers: { Origin: app.base }, body: { email, password: 'correct horse battery staple' } });
  assert.equal(same.status, 200);
  assert.equal(same.headers.get('access-control-allow-origin'), null);
  const evil = await call(app, 'POST', '/api/v1/auth/login', {
    headers: { Origin: 'https://evil.example' }, body: { email, password: 'correct horse battery staple' } });
  assert.equal(evil.status, 403);
  const listed = await call(app, 'POST', '/api/v1/auth/login', {
    headers: { Origin: 'https://app.dibyt.test' }, body: { email, password: 'correct horse battery staple' } });
  assert.equal(listed.status, 200);
  assert.equal(listed.headers.get('access-control-allow-origin'), 'https://app.dibyt.test');
});

test('a dashboard folder without index.html is refused at start', () => {
  const empty = mkdtempSync(path.join(tmpdir(), 'dibyt-empty-'));
  try {
    assert.throws(() => loadDashboard(empty), /no index\.html/);
  } finally {
    rmSync(empty, { recursive: true, force: true });
  }
});
