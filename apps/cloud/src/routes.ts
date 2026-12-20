// API v1 handlers. Every query is scoped to the caller's account (and, for agent
// routes, to the calling device), so an ID owned by someone else always reads as
// "not found". Bodies are validated field by field; unknown fields are rejected, which
// also keeps file contents and file lists out of the cloud.
import { randomBytes, randomUUID } from 'node:crypto';
import { readFileSync } from 'node:fs';
import type pg from 'pg';
import type { Db, Queryable } from './db.ts';
import { withTransaction } from './db.ts';
import { ApiError, badRequest, conflict, notFound, Router } from './http.ts';
import type { Context, Principal, Reply } from './http.ts';
import { isId, newId } from './ids.ts';
import type { IdKind } from './ids.ts';
import { DUMMY_PASSWORD_HASH, hashPassword, newToken, tokenHash, verifyPassword } from './secrets.ts';

const ACCESS_TTL_MS = 15 * 60 * 1000;
const REFRESH_TTL_MS = 30 * 24 * 60 * 60 * 1000;
const ONLINE_WINDOW_MS = 90 * 1000;
const STALE_AFTER_MS = 24 * 60 * 60 * 1000; // a source not seen for a day is shown as stale
const GRANT_TTL_MS = 24 * 60 * 60 * 1000;
const CONTRACT_VERSION = 1;

const TRANSFER_STATES = ['queued', 'connecting', 'transferring', 'verifying', 'paused', 'completed', 'failed',
                         'canceled'] as const;
const TERMINAL_TRANSFER_STATES = ['completed', 'canceled'];

// Commands (contract v1): which transfer states each type applies to, and the command lifecycle.
const COMMAND_TTL_MS = 600 * 1000;
const COMMAND_APPLIES_TO: Record<string, readonly string[]> = {
  pause: ['queued', 'connecting', 'transferring'],
  resume: ['paused'],
  cancel: ['queued', 'connecting', 'transferring', 'verifying', 'paused', 'failed'],
  retry: ['failed'],
};
const COMMAND_TRANSITIONS: Record<string, readonly string[]> = {
  pending: ['delivered', 'expired'],
  delivered: ['acknowledged', 'rejected', 'expired'],
  acknowledged: ['completed', 'failed'],
  completed: [], failed: [], rejected: [], expired: [],
};
const REDELIVER_AFTER_MS = 30 * 1000; // a delivered command not answered by then is sent again
const EXPIRE_DELIVERED_GRACE_MS = 60 * 1000;
const MAX_POLL_WAIT_SECONDS = 25;
const MAX_WAITERS_PER_DEVICE = 4;
const EVENT_TYPES = ['device.online', 'device.offline', 'collection.published', 'collection.unpublished',
                     'transfer.created', 'transfer.state_changed', 'transfer.progress', 'command.state_changed'];

// ---------- validation ----------

function only(body: Record<string, unknown>, allowed: string[]): void {
  for (const key of Object.keys(body)) {
    if (!allowed.includes(key)) throw badRequest(`unknown field '${key}'`);
  }
}

function text(body: Record<string, unknown>, key: string, min: number, max: number): string {
  const v = body[key];
  if (typeof v !== 'string' || v.length < min || v.length > max || /[\u0000-\u001f]/.test(v)) {
    throw badRequest(`${key} must be text of ${min}-${max} characters`);
  }
  return v;
}

function optionalText(body: Record<string, unknown>, key: string, max: number): string | null {
  return body[key] === undefined || body[key] === null ? null : text(body, key, 1, max);
}

function int(body: Record<string, unknown>, key: string, min: number, max = Number.MAX_SAFE_INTEGER): number {
  const v = body[key];
  if (typeof v !== 'number' || !Number.isSafeInteger(v) || v < min || v > max) {
    throw badRequest(`${key} must be an integer between ${min} and ${max}`);
  }
  return v;
}

function id(kind: IdKind, value: unknown, what: string): string {
  if (!isId(kind, value)) throw badRequest(`${what} is not a valid ${kind} id`);
  return value;
}

function object(body: Record<string, unknown>, key: string): Record<string, unknown> {
  const v = body[key];
  if (typeof v !== 'object' || v === null || Array.isArray(v)) throw badRequest(`${key} must be an object`);
  return v as Record<string, unknown>;
}

function timestamp(body: Record<string, unknown>, key: string): Date {
  const v = body[key];
  const d = typeof v === 'string' && /^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}(\.\d{1,3})?Z$/.test(v) ? new Date(v) : null;
  if (!d || Number.isNaN(d.getTime())) throw badRequest(`${key} must be an RFC 3339 UTC timestamp`);
  return d;
}

function normaliseEmail(value: string): string {
  const email = value.trim().toLowerCase();
  if (!/^[^\s@]+@[^\s@]+\.[^\s@]+$/.test(email) || email.length > 254) throw badRequest('email is not valid');
  return email;
}

function account(ctx: Context): Extract<Principal, { kind: 'account' }> {
  if (ctx.principal?.kind !== 'account') throw new ApiError(401, 'unauthorized', 'account token required');
  return ctx.principal;
}

function device(ctx: Context): Extract<Principal, { kind: 'device' }> {
  if (ctx.principal?.kind !== 'device') throw new ApiError(401, 'unauthorized', 'device credential required');
  return ctx.principal;
}

// ---------- pagination (newest first, cursor = last ID seen) ----------

function page(ctx: Context, kind: IdKind): { limit: number; cursor: string | null } {
  const limitText = ctx.query.get('limit');
  const limit = limitText === null ? 50 : Number(limitText);
  if (!Number.isInteger(limit) || limit < 1 || limit > 200) throw badRequest('limit must be between 1 and 200');
  const cursor = ctx.query.get('cursor');
  if (cursor !== null && !isId(kind, cursor)) throw badRequest('cursor is not valid');
  return { limit, cursor };
}

async function listPage(db: Queryable, sql: string, args: unknown[], p: { limit: number; cursor: string | null },
                        map: (row: Record<string, unknown>) => unknown): Promise<Reply> {
  // sql must select from a table aliased "t", already filtered, without ORDER/LIMIT.
  const n = args.length;
  const { rows } = await db.query(
    `${sql} AND ($${n + 1}::text IS NULL OR t.id < $${n + 1}) ORDER BY t.id DESC LIMIT $${n + 2}`,
    [...args, p.cursor, p.limit + 1]);
  const more = rows.length > p.limit;
  const items = rows.slice(0, p.limit);
  return { status: 200, body: { items: items.map(map), next_cursor: more ? items[items.length - 1].id : null } };
}

// ---------- serialisers (contract v1 resource schemas) ----------

const iso = (d: unknown) => (d instanceof Date ? d.toISOString() : null);
const num = (v: unknown) => Number(v);

function deviceJson(r: Record<string, unknown>) {
  const lastSeen = r.last_seen_at instanceof Date ? r.last_seen_at : null;
  return {
    id: r.id, account_id: r.account_id, name: r.name, platform: r.platform, agent_version: r.agent_version,
    contract_version: r.contract_version, last_seen_at: iso(lastSeen), data_endpoint: r.data_endpoint ?? null,
    data_fingerprint: r.data_fingerprint ?? null,
    online: lastSeen !== null && r.revoked_at === null && Date.now() - lastSeen.getTime() <= ONLINE_WINDOW_MS,
    created_at: iso(r.created_at), revoked_at: iso(r.revoked_at),
  };
}

// Collections joined with their publishing device and current manifest version.
const COLLECTION_SELECT = `SELECT t.*, d.name AS source_name, d.last_seen_at AS source_last_seen,
    d.revoked_at AS source_revoked_at, d.data_endpoint AS source_endpoint, m.version AS current_version
  FROM collections t JOIN devices d ON d.id = t.publisher_device_id
  LEFT JOIN manifests m ON m.id = t.current_manifest_id`;

// Where the files live and whether they can be fetched now. Never includes the address.
function sourceStatus(r: Record<string, unknown>) {
  const seen = r.source_last_seen instanceof Date ? r.source_last_seen.getTime() : null;
  const revoked = r.source_revoked_at instanceof Date;
  return {
    device_id: r.publisher_device_id, device_name: r.source_name,
    online: !revoked && seen !== null && Date.now() - seen <= ONLINE_WINDOW_MS,
    last_seen_at: iso(r.source_last_seen),
    stale: revoked || seen === null || Date.now() - seen > STALE_AFTER_MS,
    reachable: !revoked && typeof r.source_endpoint === 'string' && r.source_endpoint.length > 0,
  };
}

function collectionJson(r: Record<string, unknown>) {
  return {
    id: r.id, name: r.name, owner_account_id: r.account_id, publisher_device_id: r.publisher_device_id,
    current_manifest_id: r.current_manifest_id, version: r.current_version == null ? null : num(r.current_version),
    file_count: num(r.file_count), total_bytes: num(r.total_bytes), published: r.unpublished_at === null,
    published_at: iso(r.published_at), updated_at: iso(r.updated_at), unpublished_at: iso(r.unpublished_at),
    source: sourceStatus(r),
  };
}

function shareJson(r: Record<string, unknown>) {
  return {
    id: r.id, collection_id: r.collection_id, created_by: r.account_id, created_at: iso(r.created_at),
    expires_at: iso(r.expires_at), max_downloads: r.max_downloads ?? null, download_count: r.download_count,
    scope: r.scope, require_login: r.require_login, revoked_at: iso(r.revoked_at),
  };
}

function transferJson(r: Record<string, unknown>) {
  return {
    id: r.id, collection_id: r.collection_id, manifest_id: r.manifest_id, source_device_id: r.source_device_id,
    destination_device_id: r.destination_device_id, share_id: r.share_id, state: r.state,
    bytes_total: num(r.bytes_total), bytes_verified: num(r.bytes_verified),
    bytes_durable: r.bytes_durable == null ? null : num(r.bytes_durable), files_total: num(r.files_total),
    files_verified: num(r.files_verified), created_at: iso(r.created_at), updated_at: iso(r.updated_at),
    reported_at: iso(r.reported_at), error: r.error_code ? { code: r.error_code } : null,
  };
}

function eventJson(r: Record<string, unknown>) {
  return {
    id: r.id, type: r.type, device_id: r.device_id, sequence: num(r.sequence), occurred_at: iso(r.occurred_at),
    transfer_id: r.transfer_id, command_id: r.command_id, collection_id: r.collection_id, data: r.data,
  };
}

async function audit(db: Queryable, ctx: Context, action: string, targetId: string | null,
                     accountId: string | null = ctx.principal?.accountId ?? null): Promise<void> {
  const deviceId = ctx.principal?.kind === 'device' ? ctx.principal.deviceId : null;
  await db.query('INSERT INTO audit_log (account_id, device_id, action, target_id, ip) VALUES ($1, $2, $3, $4, $5)',
                 [accountId, deviceId, action, targetId, ctx.ip]);
}

// ---------- auth ----------

async function issueSession(db: Queryable, accountId: string, sessionId: string | null) {
  const access = newToken('dat');
  const refresh = newToken('drt');
  const accessExpires = new Date(Date.now() + ACCESS_TTL_MS);
  const refreshExpires = new Date(Date.now() + REFRESH_TTL_MS);
  if (sessionId === null) {
    sessionId = `ses_${randomUUID()}`;
    await db.query(
      `INSERT INTO sessions (id, account_id, access_hash, access_expires_at, refresh_hash, refresh_expires_at)
       VALUES ($1, $2, $3, $4, $5, $6)`,
      [sessionId, accountId, tokenHash(access), accessExpires, tokenHash(refresh), refreshExpires]);
  } else {
    await db.query(
      `UPDATE sessions SET access_hash = $2, access_expires_at = $3, refresh_hash = $4, refresh_expires_at = $5
       WHERE id = $1`,
      [sessionId, tokenHash(access), accessExpires, tokenHash(refresh), refreshExpires]);
  }
  return { access_token: access, access_expires_at: accessExpires.toISOString(), refresh_token: refresh,
           refresh_expires_at: refreshExpires.toISOString(), token_type: 'Bearer' };
}

async function register(ctx: Context): Promise<Reply> {
  only(ctx.body, ['email', 'password']);
  const email = normaliseEmail(text(ctx.body, 'email', 3, 254));
  const password = text(ctx.body, 'password', 12, 256);
  const accountId = newId('account');
  const hash = await hashPassword(password);
  try {
    await ctx.db.query('INSERT INTO accounts (id, email, password_hash) VALUES ($1, $2, $3)', [accountId, email, hash]);
  } catch (err) {
    if ((err as { code?: string }).code === '23505') throw conflict('an account with this email already exists');
    throw err;
  }
  await audit(ctx.db, ctx, 'account.registered', accountId, accountId);
  return { status: 201, body: { account: { id: accountId, email } } };
}

async function login(ctx: Context): Promise<Reply> {
  only(ctx.body, ['email', 'password']);
  const email = normaliseEmail(text(ctx.body, 'email', 3, 254));
  const password = text(ctx.body, 'password', 1, 256);
  const { rows } = await ctx.db.query('SELECT id, password_hash FROM accounts WHERE email = $1 AND disabled_at IS NULL',
                                      [email]);
  const ok = await verifyPassword(password, rows[0]?.password_hash ?? DUMMY_PASSWORD_HASH);
  if (!ok || rows.length === 0) {
    await audit(ctx.db, ctx, 'auth.login_failed', null, rows[0]?.id ?? null);
    throw new ApiError(401, 'unauthorized', 'wrong email or password');
  }
  const tokens = await issueSession(ctx.db, rows[0].id, null);
  await audit(ctx.db, ctx, 'auth.login', null, rows[0].id);
  return { status: 200, body: tokens };
}

async function refresh(ctx: Context): Promise<Reply> {
  only(ctx.body, ['refresh_token']);
  const token = text(ctx.body, 'refresh_token', 10, 200);
  const hash = tokenHash(token);
  // The revocation must be committed before we answer 401, so it is not done
  // inside the transaction below (an error there rolls everything back).
  const revoked = await withTransaction(ctx.db, async (client) => {
    const reused = await client.query('SELECT session_id FROM used_refresh_tokens WHERE refresh_hash = $1', [hash]);
    if (reused.rows.length === 0) return false;
    // A rotated-away token came back: someone else has a copy. End the session.
    await client.query('UPDATE sessions SET revoked_at = now() WHERE id = $1 AND revoked_at IS NULL',
                       [reused.rows[0].session_id]);
    await audit(client, ctx, 'auth.refresh_reuse_detected', reused.rows[0].session_id, null);
    return true;
  });
  if (revoked) throw new ApiError(401, 'unauthorized', 'refresh token already used; session revoked');
  return withTransaction(ctx.db, async (client) => {
    const { rows } = await client.query(
      `SELECT s.id, s.account_id FROM sessions s JOIN accounts a ON a.id = s.account_id
       WHERE s.refresh_hash = $1 AND s.revoked_at IS NULL AND s.refresh_expires_at > now() AND a.disabled_at IS NULL
       FOR UPDATE OF s`,
      [hash]);
    if (rows.length === 0) throw new ApiError(401, 'unauthorized', 'invalid or expired refresh token');
    await client.query('INSERT INTO used_refresh_tokens (refresh_hash, session_id) VALUES ($1, $2)', [hash, rows[0].id]);
    return { status: 200, body: await issueSession(client, rows[0].account_id, rows[0].id) };
  });
}

async function logout(ctx: Context): Promise<Reply> {
  const p = account(ctx);
  await ctx.db.query('UPDATE sessions SET revoked_at = now() WHERE id = $1', [p.sessionId]);
  await audit(ctx.db, ctx, 'auth.logout', p.sessionId);
  return { status: 204, body: null };
}

async function me(ctx: Context): Promise<Reply> {
  const p = account(ctx);
  const { rows } = await ctx.db.query('SELECT id, email, created_at FROM accounts WHERE id = $1', [p.accountId]);
  return { status: 200, body: { id: rows[0].id, email: rows[0].email, created_at: iso(rows[0].created_at) } };
}

// ---------- devices ----------

async function ownedDevice(db: Queryable, accountId: string, deviceId: string): Promise<Record<string, unknown>> {
  const { rows } = await db.query('SELECT * FROM devices WHERE id = $1 AND account_id = $2', [deviceId, accountId]);
  if (rows.length === 0) throw notFound('device');
  return rows[0];
}

async function registerDevice(ctx: Context): Promise<Reply> {
  const p = account(ctx);
  only(ctx.body, ['name', 'platform', 'agent_version']);
  const name = text(ctx.body, 'name', 1, 100);
  const platform = text(ctx.body, 'platform', 1, 16);
  if (!['linux', 'windows', 'macos', 'other'].includes(platform)) throw badRequest('platform must be linux, windows, macos or other');
  const agentVersion = text(ctx.body, 'agent_version', 1, 32);
  const deviceId = newId('device');
  const credential = newToken('ddc');
  const row = await withTransaction(ctx.db, async (client) => {
    const { rows } = await client.query(
      `INSERT INTO devices (id, account_id, name, platform, agent_version, contract_version)
       VALUES ($1, $2, $3, $4, $5, $6) RETURNING *`,
      [deviceId, p.accountId, name, platform, agentVersion, CONTRACT_VERSION]);
    await client.query('INSERT INTO device_credentials (device_id, secret_hash) VALUES ($1, $2)',
                       [deviceId, tokenHash(credential)]);
    await audit(client, ctx, 'device.registered', deviceId);
    return rows[0];
  });
  // The credential is shown once; only its hash is stored.
  return { status: 201, body: { device: deviceJson(row), credential } };
}

async function listDevices(ctx: Context): Promise<Reply> {
  const p = account(ctx);
  return listPage(ctx.db, 'SELECT t.* FROM devices t WHERE t.account_id = $1', [p.accountId], page(ctx, 'device'),
                  deviceJson);
}

async function getDevice(ctx: Context): Promise<Reply> {
  const p = account(ctx);
  return { status: 200, body: deviceJson(await ownedDevice(ctx.db, p.accountId, id('device', ctx.params[0], 'device id'))) };
}

async function rotateCredential(ctx: Context): Promise<Reply> {
  const p = account(ctx);
  const deviceId = id('device', ctx.params[0], 'device id');
  const credential = newToken('ddc');
  await withTransaction(ctx.db, async (client) => {
    const d = await ownedDevice(client, p.accountId, deviceId);
    if (d.revoked_at !== null) throw conflict('device is revoked');
    await client.query('UPDATE device_credentials SET revoked_at = now() WHERE device_id = $1 AND revoked_at IS NULL',
                       [deviceId]);
    await client.query('INSERT INTO device_credentials (device_id, secret_hash) VALUES ($1, $2)',
                       [deviceId, tokenHash(credential)]);
    await audit(client, ctx, 'device.credential_rotated', deviceId);
  });
  return { status: 200, body: { device_id: deviceId, credential } };
}

async function revokeDevice(ctx: Context): Promise<Reply> {
  const p = account(ctx);
  const deviceId = id('device', ctx.params[0], 'device id');
  const row = await withTransaction(ctx.db, async (client) => {
    await ownedDevice(client, p.accountId, deviceId);
    const { rows } = await client.query(
      'UPDATE devices SET revoked_at = COALESCE(revoked_at, now()) WHERE id = $1 RETURNING *', [deviceId]);
    await client.query('UPDATE device_credentials SET revoked_at = now() WHERE device_id = $1 AND revoked_at IS NULL',
                       [deviceId]);
    // A revoked device can never fetch its open commands, so they end now.
    await client.query(
      `UPDATE commands SET state = 'expired', finished_at = now(), result_code = 'device_revoked'
       WHERE target_device_id = $1 AND state IN ('pending', 'delivered')`, [deviceId]);
    await audit(client, ctx, 'device.revoked', deviceId);
    return rows[0];
  });
  return { status: 200, body: deviceJson(row) };
}

// ---------- agent (device credential) ----------

async function heartbeat(ctx: Context): Promise<Reply> {
  const d = device(ctx);
  only(ctx.body, ['agent_version', 'data_endpoint', 'data_fingerprint']);
  const version = optionalText(ctx.body, 'agent_version', 32);
  const endpoint = optionalText(ctx.body, 'data_endpoint', 255);
  if (endpoint !== null && !/^[A-Za-z0-9.\-:[\]]+:\d{1,5}$/.test(endpoint)) throw badRequest('data_endpoint must be host:port');
  const fingerprint = optionalText(ctx.body, 'data_fingerprint', 64);
  if (fingerprint !== null && !/^[0-9a-f]{64}$/.test(fingerprint)) throw badRequest('data_fingerprint must be 64 lowercase hex digits');
  const { rows } = await ctx.db.query(
    `UPDATE devices SET last_seen_at = now(), agent_version = COALESCE($2, agent_version),
       data_endpoint = COALESCE($3, data_endpoint), data_fingerprint = COALESCE($4, data_fingerprint)
     WHERE id = $1 RETURNING *`,
    [d.deviceId, version, endpoint, fingerprint]);
  return { status: 200, body: { device: deviceJson(rows[0]), server_time: new Date().toISOString() } };
}

// Registers a collection published on this device, or records a new manifest version.
async function registerCollection(ctx: Context): Promise<Reply> {
  const d = device(ctx);
  only(ctx.body, ['id', 'name', 'manifest']);
  const collectionId = id('collection', ctx.body.id, 'id');
  const name = text(ctx.body, 'name', 1, 128);
  const manifest = object(ctx.body, 'manifest');
  only(manifest, ['id', 'version', 'file_count', 'total_bytes']);
  const manifestId = id('manifest', manifest.id, 'manifest.id');
  const version = int(manifest, 'version', 1, 1_000_000);
  const fileCount = int(manifest, 'file_count', 0);
  const totalBytes = int(manifest, 'total_bytes', 0);

  return withTransaction(ctx.db, async (client) => {
    const existing = await client.query('SELECT * FROM collections WHERE id = $1 FOR UPDATE', [collectionId]);
    let created = false;
    if (existing.rows.length === 0) {
      await client.query(
        `INSERT INTO collections (id, account_id, publisher_device_id, name, file_count, total_bytes)
         VALUES ($1, $2, $3, $4, $5, $6)`,
        [collectionId, d.accountId, d.deviceId, name, fileCount, totalBytes]);
      created = true;
    } else if (existing.rows[0].publisher_device_id !== d.deviceId) {
      // Another device (or account) owns this ID; do not reveal anything about it.
      throw conflict('collection id is not available');
    }
    const prior = await client.query('SELECT id, version FROM manifests WHERE id = $1 OR (collection_id = $2 AND version = $3)',
                                     [manifestId, collectionId, version]);
    if (prior.rows.length > 0) {
      const same = prior.rows.some((r) => r.id === manifestId && r.version === version);
      if (!same) throw conflict('manifest id or version already used');
    } else {
      const latest = await client.query('SELECT max(version) AS v FROM manifests WHERE collection_id = $1', [collectionId]);
      if (latest.rows[0].v !== null && version <= latest.rows[0].v) throw conflict('manifest version must increase');
      await client.query(
        'INSERT INTO manifests (id, collection_id, version, file_count, total_bytes) VALUES ($1, $2, $3, $4, $5)',
        [manifestId, collectionId, version, fileCount, totalBytes]);
      await client.query(
        `UPDATE collections SET name = $2, current_manifest_id = $3, file_count = $4, total_bytes = $5,
           updated_at = now(), unpublished_at = NULL WHERE id = $1`,
        [collectionId, name, manifestId, fileCount, totalBytes]);
    }
    await audit(client, ctx, created ? 'collection.published' : 'collection.updated', collectionId);
    const { rows } = await client.query(`${COLLECTION_SELECT} WHERE t.id = $1`, [collectionId]);
    return { status: created ? 201 : 200, body: collectionJson(rows[0]) };
  });
}

async function unpublish(ctx: Context, where: string, args: unknown[]): Promise<Reply> {
  const { rows } = await ctx.db.query(
    `UPDATE collections SET unpublished_at = COALESCE(unpublished_at, now()), updated_at = now()
     WHERE ${where} RETURNING *`, args);
  if (rows.length === 0) throw notFound('collection');
  await ctx.db.query('UPDATE shares SET revoked_at = now() WHERE collection_id = $1 AND revoked_at IS NULL', [rows[0].id]);
  await audit(ctx.db, ctx, 'collection.unpublished', rows[0].id);
  const full = await ctx.db.query(`${COLLECTION_SELECT} WHERE t.id = $1`, [rows[0].id]);
  return { status: 200, body: collectionJson(full.rows[0]) };
}

async function agentUnpublish(ctx: Context): Promise<Reply> {
  const d = device(ctx);
  return unpublish(ctx, 'id = $1 AND publisher_device_id = $2', [id('collection', ctx.params[0], 'collection id'), d.deviceId]);
}

async function reportTransfer(ctx: Context): Promise<Reply> {
  const d = device(ctx);
  only(ctx.body, ['id', 'collection_id', 'manifest_id', 'source_device_id', 'share_id', 'state', 'version',
                  'bytes_total', 'bytes_verified', 'bytes_durable', 'files_total', 'files_verified', 'error_code']);
  const transferId = id('transfer', ctx.body.id, 'id');
  const version = int(ctx.body, 'version', 1);
  const state = text(ctx.body, 'state', 1, 16);
  if (!(TRANSFER_STATES as readonly string[]).includes(state)) throw badRequest('state is not a transfer state');
  const values = {
    collection: id('collection', ctx.body.collection_id, 'collection_id'),
    manifest: id('manifest', ctx.body.manifest_id, 'manifest_id'),
    source: ctx.body.source_device_id == null ? null : id('device', ctx.body.source_device_id, 'source_device_id'),
    share: ctx.body.share_id == null ? null : id('share', ctx.body.share_id, 'share_id'),
    bytesTotal: int(ctx.body, 'bytes_total', 0),
    bytesVerified: int(ctx.body, 'bytes_verified', 0),
    bytesDurable: ctx.body.bytes_durable == null ? null : int(ctx.body, 'bytes_durable', 0),
    filesTotal: int(ctx.body, 'files_total', 0),
    filesVerified: int(ctx.body, 'files_verified', 0),
    error: optionalText(ctx.body, 'error_code', 32),
  };
  if (values.bytesVerified > values.bytesTotal || values.filesVerified > values.filesTotal) {
    throw badRequest('verified counts cannot exceed totals');
  }
  if (values.bytesDurable !== null && (values.bytesDurable < values.bytesVerified || values.bytesDurable > values.bytesTotal)) {
    throw badRequest('bytes_durable must be between bytes_verified and bytes_total');
  }
  return withTransaction(ctx.db, async (client) => {
    const { rows } = await client.query('SELECT * FROM transfers WHERE id = $1 FOR UPDATE', [transferId]);
    if (rows.length === 0) {
      const created = await client.query(
        `INSERT INTO transfers (id, account_id, collection_id, manifest_id, source_device_id, destination_device_id,
           share_id, state, bytes_total, bytes_verified, files_total, files_verified, error_code, report_version,
           bytes_durable)
         VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12, $13, $14, $15) RETURNING *`,
        [transferId, d.accountId, values.collection, values.manifest, values.source, d.deviceId, values.share, state,
         values.bytesTotal, values.bytesVerified, values.filesTotal, values.filesVerified, values.error, version,
         values.bytesDurable]);
      return { status: 201, body: transferJson(created.rows[0]) };
    }
    const row = rows[0];
    if (row.destination_device_id !== d.deviceId) throw conflict('transfer id is not available');
    // A late or repeated report (same or older version) changes nothing.
    if (version <= num(row.report_version)) return { status: 200, body: transferJson(row) };
    // The receiving agent owns the state and may skip states it passed while offline,
    // but a finished transfer never changes again.
    if (row.state !== state && TERMINAL_TRANSFER_STATES.includes(row.state as string)) {
      throw conflict(`transfer is already ${row.state}`);
    }
    const updated = await client.query(
      `UPDATE transfers SET state = $2, bytes_total = $3, bytes_verified = $4, files_total = $5, files_verified = $6,
         error_code = $7, report_version = $8, bytes_durable = $9, updated_at = CASE WHEN state <> $2 THEN now() ELSE updated_at END,
         reported_at = now()
       WHERE id = $1 RETURNING *`,
      [transferId, state, values.bytesTotal, values.bytesVerified, values.filesTotal, values.filesVerified, values.error,
       version, values.bytesDurable]);
    return { status: 200, body: transferJson(updated.rows[0]) };
  });
}

async function postEvents(ctx: Context): Promise<Reply> {
  const d = device(ctx);
  only(ctx.body, ['events']);
  const events = ctx.body.events;
  if (!Array.isArray(events) || events.length === 0 || events.length > 100) throw badRequest('events must hold 1-100 items');
  let accepted = 0;
  let duplicates = 0;
  await withTransaction(ctx.db, async (client: pg.PoolClient) => {
    for (const raw of events) {
      if (typeof raw !== 'object' || raw === null || Array.isArray(raw)) throw badRequest('each event must be an object');
      const e = raw as Record<string, unknown>;
      only(e, ['id', 'type', 'sequence', 'occurred_at', 'transfer_id', 'command_id', 'collection_id', 'data']);
      const eventId = id('event', e.id, 'event id');
      const type = text(e, 'type', 1, 32);
      if (!EVENT_TYPES.includes(type)) throw badRequest(`unknown event type '${type}'`);
      const data = e.data === undefined ? {} : object(e, 'data');
      const result = await client.query(
        `INSERT INTO events (id, account_id, device_id, sequence, type, occurred_at, transfer_id, command_id,
           collection_id, data) VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10) ON CONFLICT DO NOTHING`,
        [eventId, d.accountId, d.deviceId, int(e, 'sequence', 1), type, timestamp(e, 'occurred_at'),
         e.transfer_id == null ? null : id('transfer', e.transfer_id, 'transfer_id'),
         e.command_id == null ? null : id('command', e.command_id, 'command_id'),
         e.collection_id == null ? null : id('collection', e.collection_id, 'collection_id'),
         JSON.stringify(data)]);
      if (result.rowCount === 1) accepted += 1;
      else duplicates += 1;
    }
  });
  return { status: 200, body: { accepted, duplicates } };
}

// ---------- account views ----------

async function listCollections(ctx: Context): Promise<Reply> {
  const p = account(ctx);
  return listPage(ctx.db, `${COLLECTION_SELECT} WHERE t.account_id = $1`, [p.accountId],
                  page(ctx, 'collection'), collectionJson);
}

async function getCollection(ctx: Context): Promise<Reply> {
  const p = account(ctx);
  const collectionId = id('collection', ctx.params[0], 'collection id');
  const { rows } = await ctx.db.query(`${COLLECTION_SELECT} WHERE t.id = $1 AND t.account_id = $2`,
                                      [collectionId, p.accountId]);
  if (rows.length === 0) throw notFound('collection');
  const manifests = await ctx.db.query(
    'SELECT * FROM manifests WHERE collection_id = $1 ORDER BY version DESC LIMIT 50', [collectionId]);
  return {
    status: 200,
    body: {
      ...collectionJson(rows[0]),
      manifests: manifests.rows.map((m) => ({ id: m.id, collection_id: m.collection_id, version: m.version,
                                              created_at: iso(m.created_at), file_count: num(m.file_count),
                                              total_bytes: num(m.total_bytes) })),
    },
  };
}

async function accountUnpublish(ctx: Context): Promise<Reply> {
  const p = account(ctx);
  return unpublish(ctx, 'id = $1 AND account_id = $2', [id('collection', ctx.params[0], 'collection id'), p.accountId]);
}

async function createShare(ctx: Context): Promise<Reply> {
  const p = account(ctx);
  const collectionId = id('collection', ctx.params[0], 'collection id');
  only(ctx.body, ['expires_at', 'max_downloads', 'scope', 'require_login']);
  const scope = ctx.body.scope == null ? 'download' : text(ctx.body, 'scope', 1, 16);
  if (scope !== 'view' && scope !== 'download') throw badRequest("scope must be 'view' or 'download'");
  if (ctx.body.require_login != null && typeof ctx.body.require_login !== 'boolean') {
    throw badRequest('require_login must be true or false');
  }
  const requireLogin = ctx.body.require_login === true;
  const expires = ctx.body.expires_at == null ? null : timestamp(ctx.body, 'expires_at');
  if (expires !== null && expires.getTime() <= Date.now()) throw badRequest('expires_at must be in the future');
  const maxDownloads = ctx.body.max_downloads == null ? null : int(ctx.body, 'max_downloads', 1, 1_000_000);
  const { rows } = await ctx.db.query('SELECT unpublished_at FROM collections WHERE id = $1 AND account_id = $2',
                                      [collectionId, p.accountId]);
  if (rows.length === 0) throw notFound('collection');
  if (rows[0].unpublished_at !== null) throw conflict('collection is unpublished');
  const shareId = newId('share');
  const token = newToken('dsh');
  const created = await ctx.db.query(
    `INSERT INTO shares (id, collection_id, account_id, token_hash, expires_at, max_downloads, scope, require_login)
     VALUES ($1, $2, $3, $4, $5, $6, $7, $8) RETURNING *`,
    [shareId, collectionId, p.accountId, tokenHash(token), expires, maxDownloads, scope, requireLogin]);
  await audit(ctx.db, ctx, 'share.created', shareId);
  // The link token is shown once; only its hash is stored.
  return { status: 201, body: { share: shareJson(created.rows[0]), token } };
}

async function listShares(ctx: Context): Promise<Reply> {
  const p = account(ctx);
  return listPage(ctx.db, 'SELECT t.* FROM shares t WHERE t.account_id = $1', [p.accountId], page(ctx, 'share'), shareJson);
}

async function getShare(ctx: Context): Promise<Reply> {
  const p = account(ctx);
  const { rows } = await ctx.db.query('SELECT * FROM shares WHERE id = $1 AND account_id = $2',
                                      [id('share', ctx.params[0], 'share id'), p.accountId]);
  if (rows.length === 0) throw notFound('share');
  return { status: 200, body: shareJson(rows[0]) };
}

async function revokeShare(ctx: Context): Promise<Reply> {
  const p = account(ctx);
  const shareId = id('share', ctx.params[0], 'share id');
  const { rows } = await ctx.db.query(
    'UPDATE shares SET revoked_at = COALESCE(revoked_at, now()) WHERE id = $1 AND account_id = $2 RETURNING *',
    [shareId, p.accountId]);
  if (rows.length === 0) throw notFound('share');
  await audit(ctx.db, ctx, 'share.revoked', shareId);
  return { status: 200, body: shareJson(rows[0]) };
}

async function listTransfers(ctx: Context): Promise<Reply> {
  const p = account(ctx);
  return listPage(ctx.db, 'SELECT t.* FROM transfers t WHERE t.account_id = $1', [p.accountId],
                  page(ctx, 'transfer'), transferJson);
}

async function getTransfer(ctx: Context): Promise<Reply> {
  const p = account(ctx);
  const { rows } = await ctx.db.query('SELECT * FROM transfers WHERE id = $1 AND account_id = $2',
                                      [id('transfer', ctx.params[0], 'transfer id'), p.accountId]);
  if (rows.length === 0) throw notFound('transfer');
  return { status: 200, body: transferJson(rows[0]) };
}

async function listEvents(ctx: Context): Promise<Reply> {
  const p = account(ctx);
  const deviceFilter = ctx.query.get('device_id');
  if (deviceFilter !== null) id('device', deviceFilter, 'device_id');
  return listPage(ctx.db, 'SELECT t.* FROM events t WHERE t.account_id = $1 AND ($2::text IS NULL OR t.device_id = $2)',
                  [p.accountId, deviceFilter], page(ctx, 'event'), eventJson);
}

async function listAudit(ctx: Context): Promise<Reply> {
  const p = account(ctx);
  const limitText = ctx.query.get('limit');
  const limit = limitText === null ? 50 : Number(limitText);
  if (!Number.isInteger(limit) || limit < 1 || limit > 200) throw badRequest('limit must be between 1 and 200');
  const { rows } = await ctx.db.query(
    'SELECT action, target_id, device_id, created_at FROM audit_log WHERE account_id = $1 ORDER BY id DESC LIMIT $2',
    [p.accountId, limit]);
  return {
    status: 200,
    body: { items: rows.map((r) => ({ action: r.action, target_id: r.target_id, device_id: r.device_id,
                                      created_at: iso(r.created_at) })) },
  };
}

// ---------- commands (website -> agent) ----------

function commandJson(r: Record<string, unknown>) {
  return {
    id: r.id, type: r.type, transfer_id: r.transfer_id, target_device_id: r.target_device_id, issued_by: r.issued_by,
    state: r.state, created_at: iso(r.created_at), expires_at: iso(r.expires_at), delivered_at: iso(r.delivered_at),
    acknowledged_at: iso(r.acknowledged_at), finished_at: iso(r.finished_at),
    result: r.result_code || r.result_message ? { code: r.result_code ?? null, message: r.result_message ?? null } : null,
  };
}

// Long-poll wake-ups inside this process. With several cloud instances, an agent
// polling another instance still gets the command at its next poll.
const waiters = new Map<string, Set<() => void>>();

function wakeDevice(deviceId: string): void {
  for (const wake of [...(waiters.get(deviceId) ?? [])]) wake();
}

function waitForCommand(deviceId: string, ms: number): Promise<void> {
  const set = waiters.get(deviceId) ?? new Set<() => void>();
  if (set.size >= MAX_WAITERS_PER_DEVICE) return Promise.resolve();
  waiters.set(deviceId, set);
  return new Promise((resolve) => {
    const done = () => {
      clearTimeout(timer);
      set.delete(done);
      if (set.size === 0) waiters.delete(deviceId);
      resolve();
    };
    const timer = setTimeout(done, ms);
    set.add(done);
  });
}

// Pending commands past their expiry, and delivered ones never answered, end as expired.
export async function expireCommands(db: Queryable): Promise<number> {
  const { rowCount } = await db.query(
    `UPDATE commands SET state = 'expired', finished_at = now(), result_code = 'expired'
     WHERE (state = 'pending' AND expires_at <= now())
        OR (state = 'delivered' AND expires_at <= now() - make_interval(secs => $1))`,
    [EXPIRE_DELIVERED_GRACE_MS / 1000]);
  return rowCount ?? 0;
}

async function createCommand(ctx: Context): Promise<Reply> {
  const p = account(ctx);
  only(ctx.body, ['type']);
  const transferId = id('transfer', ctx.params[0], 'transfer id');
  const type = text(ctx.body, 'type', 1, 16);
  if (!Object.hasOwn(COMMAND_APPLIES_TO, type)) throw badRequest('type must be pause, resume, cancel or retry');
  const row = await withTransaction(ctx.db, async (client) => {
    const { rows } = await client.query(
      `SELECT t.state, t.destination_device_id, d.revoked_at FROM transfers t
       JOIN devices d ON d.id = t.destination_device_id
       WHERE t.id = $1 AND t.account_id = $2 FOR UPDATE OF t`, [transferId, p.accountId]);
    if (rows.length === 0) throw notFound('transfer');
    const t = rows[0];
    if (t.revoked_at) throw conflict('the device that runs this transfer was revoked');
    // Checked against the last state the agent reported; the agent checks again before acting.
    if (!COMMAND_APPLIES_TO[type].includes(t.state)) throw conflict(`cannot ${type} a ${t.state} transfer`);
    const created = await client.query(
      `INSERT INTO commands (id, account_id, type, transfer_id, target_device_id, issued_by, state, expires_at)
       VALUES ($1, $2, $3, $4, $5, $2, 'pending', now() + make_interval(secs => $6)) RETURNING *`,
      [newId('command'), p.accountId, type, transferId, t.destination_device_id, COMMAND_TTL_MS / 1000]);
    await audit(client, ctx, `command.${type}`, created.rows[0].id);
    return created.rows[0];
  });
  wakeDevice(row.target_device_id);
  return { status: 201, body: commandJson(row) };
}

async function listTransferCommands(ctx: Context): Promise<Reply> {
  const p = account(ctx);
  const transferId = id('transfer', ctx.params[0], 'transfer id');
  await expireCommands(ctx.db);
  return listPage(ctx.db, 'SELECT t.* FROM commands t WHERE t.account_id = $1 AND t.transfer_id = $2',
                  [p.accountId, transferId], page(ctx, 'command'), commandJson);
}

async function getCommand(ctx: Context): Promise<Reply> {
  const p = account(ctx);
  await expireCommands(ctx.db);
  const { rows } = await ctx.db.query('SELECT * FROM commands WHERE id = $1 AND account_id = $2',
                                      [id('command', ctx.params[0], 'command id'), p.accountId]);
  if (rows.length === 0) throw notFound('command');
  return { status: 200, body: commandJson(rows[0]) };
}

// Hands this device its open commands: new ones become "delivered"; delivered ones
// not answered for a while are sent again (the agent ignores repeats by command ID).
async function claimCommands(db: Queryable, deviceId: string): Promise<Record<string, unknown>[]> {
  await expireCommands(db);
  const { rows } = await db.query(
    `UPDATE commands SET state = 'delivered', delivered_at = now()
     WHERE id IN (SELECT id FROM commands WHERE target_device_id = $1 AND expires_at > now()
                    AND (state = 'pending' OR (state = 'delivered' AND delivered_at < now() - make_interval(secs => $2)))
                  ORDER BY id LIMIT 20 FOR UPDATE SKIP LOCKED)
     RETURNING *`,
    [deviceId, REDELIVER_AFTER_MS / 1000]);
  return rows.sort((a, b) => String(a.id).localeCompare(String(b.id)));
}

async function pollCommands(ctx: Context): Promise<Reply> {
  const d = device(ctx);
  only(ctx.body, ['wait_seconds']);
  const wait = ctx.body.wait_seconds === undefined ? 0 : int(ctx.body, 'wait_seconds', 0, MAX_POLL_WAIT_SECONDS);
  await ctx.db.query('UPDATE devices SET last_seen_at = now() WHERE id = $1', [d.deviceId]);
  let rows = await claimCommands(ctx.db, d.deviceId);
  if (rows.length === 0 && wait > 0) {
    await waitForCommand(d.deviceId, wait * 1000);
    rows = await claimCommands(ctx.db, d.deviceId);
  }
  return { status: 200, body: { items: rows.map(commandJson), server_time: new Date().toISOString() } };
}

async function reportCommandState(ctx: Context): Promise<Reply> {
  const d = device(ctx);
  only(ctx.body, ['state', 'result_code', 'result_message']);
  const commandId = id('command', ctx.params[0], 'command id');
  const state = text(ctx.body, 'state', 1, 16);
  if (!['acknowledged', 'rejected', 'expired', 'completed', 'failed'].includes(state)) {
    throw badRequest('state must be acknowledged, rejected, expired, completed or failed');
  }
  const code = optionalText(ctx.body, 'result_code', 32);
  const message = optionalText(ctx.body, 'result_message', 500);
  const row = await withTransaction(ctx.db, async (client) => {
    const { rows } = await client.query('SELECT * FROM commands WHERE id = $1 AND target_device_id = $2 FOR UPDATE',
                                        [commandId, d.deviceId]);
    if (rows.length === 0) throw notFound('command');
    const current = rows[0];
    if (current.state === state) return current; // repeated report
    if (!COMMAND_TRANSITIONS[current.state].includes(state)) {
      throw conflict(`command is ${current.state} and cannot become ${state}`);
    }
    const final = COMMAND_TRANSITIONS[state].length === 0;
    const updated = await client.query(
      `UPDATE commands SET state = $2, result_code = COALESCE($3, result_code), result_message = COALESCE($4, result_message),
         acknowledged_at = CASE WHEN $2 = 'acknowledged' THEN now() ELSE acknowledged_at END,
         finished_at = CASE WHEN $5 THEN now() ELSE finished_at END
       WHERE id = $1 RETURNING *`,
      [commandId, state, code, message, final]);
    await audit(client, ctx, `command.${state}`, commandId);
    return updated.rows[0];
  });
  return { status: 200, body: commandJson(row) };
}

// ---------- share links (public) and download grants ----------

const TOKEN_PATTERN = /^d(sh|gr)_[A-Za-z0-9_-]{43}$/;

// Tokens travel in the body, never in the URL, so they do not end up in access logs.
function bodyToken(body: Record<string, unknown>, prefix: 'dsh' | 'dgr'): string {
  only(body, ['token']);
  const token = text(body, 'token', 10, 200);
  if (!TOKEN_PATTERN.test(token) || !token.startsWith(prefix)) throw notFound(prefix === 'dsh' ? 'share link' : 'grant');
  return token;
}

async function findShare(db: Queryable, token: string, lock: boolean): Promise<Record<string, unknown>> {
  const { rows } = await db.query(
    `SELECT s.*, c.name, c.file_count, c.total_bytes, c.current_manifest_id, c.unpublished_at, c.publisher_device_id,
            c.updated_at AS collection_updated_at, d.name AS source_name, d.last_seen_at AS source_last_seen,
            d.revoked_at AS source_revoked_at, d.data_endpoint AS source_endpoint, d.data_fingerprint AS source_fingerprint,
            m.version AS current_version
     FROM shares s JOIN collections c ON c.id = s.collection_id JOIN devices d ON d.id = c.publisher_device_id
     LEFT JOIN manifests m ON m.id = c.current_manifest_id
     WHERE s.token_hash = $1 ${lock ? 'FOR UPDATE OF s' : ''}`,
    [tokenHash(token)]);
  if (rows.length === 0) throw notFound('share link');
  return rows[0];
}

// Why a link can no longer be used, or null when it can.
function shareUnavailable(s: Record<string, unknown>): string | null {
  if (s.revoked_at) return 'this link was revoked';
  if (s.unpublished_at) return 'the collection is no longer published';
  if (s.source_revoked_at) return 'the publishing device was removed';
  if (s.expires_at instanceof Date && s.expires_at.getTime() <= Date.now()) return 'this link has expired';
  if (s.max_downloads != null && num(s.download_count) >= num(s.max_downloads)) return 'this link reached its download limit';
  return null;
}

// What anyone holding the link may see: names, totals and availability. Never paths,
// addresses, owner details or other secrets.
async function lookupShare(ctx: Context): Promise<Reply> {
  const s = await findShare(ctx.db, bodyToken(ctx.body, 'dsh'), false);
  const reason = shareUnavailable(s);
  if (reason) throw new ApiError(410, 'expired', reason);
  const source = sourceStatus(s);
  return {
    status: 200,
    body: {
      collection: { name: s.name, version: s.current_version == null ? null : num(s.current_version),
                    file_count: num(s.file_count), total_bytes: num(s.total_bytes),
                    updated_at: iso(s.collection_updated_at) },
      source: { device_name: source.device_name, online: source.online, last_seen_at: source.last_seen_at,
                stale: source.stale, reachable: source.reachable },
      share: { scope: s.scope, require_login: s.require_login, expires_at: iso(s.expires_at),
               downloads_left: s.max_downloads == null ? null : num(s.max_downloads) - num(s.download_count) },
    },
  };
}

// A receiver agent turns a link into a short-lived grant for a direct download from
// the publisher agent. The reply is the only place the publisher's address is given out.
async function redeemShare(ctx: Context): Promise<Reply> {
  const receiver = ctx.principal?.kind === 'device' ? ctx.principal : null;
  const token = bodyToken(ctx.body, 'dsh');
  return withTransaction(ctx.db, async (client) => {
    const s = await findShare(client, token, true);
    const reason = shareUnavailable(s);
    if (reason) throw new ApiError(410, 'expired', reason);
    if (s.scope !== 'download') throw new ApiError(403, 'forbidden', 'this link allows viewing only');
    if (s.require_login && !receiver) {
      throw new ApiError(401, 'unauthorized', 'this link needs a signed-in receiver; link your agent with dibyt cloud link');
    }
    const source = sourceStatus(s);
    if (!source.online) throw conflict('the publisher is offline; try again when its Dibyt agent is running');
    if (!source.reachable) throw conflict('the publisher has no reachable address (advertise_endpoint is not set)');
    if (!s.current_manifest_id) throw conflict('nothing has been published in this collection yet');
    if (!s.source_fingerprint) throw conflict('the publisher agent has not reported a TLS fingerprint; it must be updated');
    await client.query('UPDATE shares SET download_count = download_count + 1 WHERE id = $1', [s.id]);
    const grant = newToken('dgr');
    const grantId = `grt_${randomBytes(16).toString('hex')}`;
    const shareEnd = s.expires_at instanceof Date ? s.expires_at.getTime() : Infinity;
    const expires = new Date(Math.min(Date.now() + GRANT_TTL_MS, shareEnd));
    await client.query(
      `INSERT INTO grants (id, share_id, collection_id, manifest_id, source_device_id, receiver_device_id, token_hash,
         expires_at) VALUES ($1, $2, $3, $4, $5, $6, $7, $8)`,
      [grantId, s.id, s.collection_id, s.current_manifest_id, s.publisher_device_id, receiver?.deviceId ?? null,
       tokenHash(grant), expires]);
    await audit(client, ctx, 'share.redeemed', s.id as string, s.account_id as string);
    return {
      status: 201,
      body: { grant_id: grantId, grant_token: grant, expires_at: expires.toISOString(), collection_id: s.collection_id,
              manifest_id: s.current_manifest_id, collection_name: s.name, source_endpoint: s.source_endpoint,
              source_fingerprint: s.source_fingerprint },
    };
  });
}

// The publisher agent checks a token that a receiver presented on the data plane.
async function verifyGrant(ctx: Context): Promise<Reply> {
  const d = device(ctx);
  const token = bodyToken(ctx.body, 'dgr');
  const { rows } = await ctx.db.query(
    `SELECT g.*, s.revoked_at AS share_revoked_at, c.unpublished_at FROM grants g
     JOIN shares s ON s.id = g.share_id JOIN collections c ON c.id = g.collection_id
     WHERE g.token_hash = $1 AND g.source_device_id = $2`,
    [tokenHash(token), d.deviceId]);
  if (rows.length === 0) throw notFound('grant');
  const g = rows[0];
  if (g.share_revoked_at || g.unpublished_at || g.expires_at.getTime() <= Date.now()) {
    throw new ApiError(410, 'expired', 'this grant is no longer valid');
  }
  await ctx.db.query('UPDATE grants SET last_used_at = now() WHERE id = $1', [g.id]);
  return {
    status: 200,
    body: { grant_id: g.id, collection_id: g.collection_id, manifest_id: g.manifest_id, expires_at: iso(g.expires_at) },
  };
}

// The share page and its script, read once at start. The token stays in the URL
// fragment (#dsh_...), which browsers never send to the server.
const PUBLIC_DIR = new URL('../public/', import.meta.url);
const PAGES = {
  html: readFileSync(new URL('share.html', PUBLIC_DIR), 'utf8'),
  js: readFileSync(new URL('share.js', PUBLIC_DIR), 'utf8'),
  css: readFileSync(new URL('share.css', PUBLIC_DIR), 'utf8'),
};

// Health for load balancers and container checks: "ok" only when the database answers.
const VERSION = (JSON.parse(readFileSync(new URL('../package.json', import.meta.url), 'utf8')) as { version: string })
  .version;
async function health(ctx: Context): Promise<Reply> {
  try {
    await ctx.db.query('SELECT 1');
    return { status: 200, body: { status: 'ok', version: VERSION } };
  } catch {
    return { status: 503, body: { status: 'unavailable', version: VERSION } };
  }
}

export function buildRouter(): Router {
  const r = new Router();
  const v1 = '/api/v1';
  r.add('GET', '/health', 'none', health);

  r.add('POST', `${v1}/auth/register`, 'none', register, { limit: 'auth' });
  r.add('POST', `${v1}/auth/login`, 'none', login, { limit: 'auth' });
  r.add('POST', `${v1}/auth/refresh`, 'none', refresh, { limit: 'auth' });
  r.add('POST', `${v1}/auth/logout`, 'account', logout);
  r.add('GET', `${v1}/me`, 'account', me);

  r.add('POST', `${v1}/devices`, 'account', registerDevice, { idempotent: true });
  r.add('GET', `${v1}/devices`, 'account', listDevices);
  r.add('GET', `${v1}/devices/:id`, 'account', getDevice);
  r.add('POST', `${v1}/devices/:id/credentials`, 'account', rotateCredential, { idempotent: true });
  r.add('POST', `${v1}/devices/:id/revoke`, 'account', revokeDevice);

  r.add('POST', `${v1}/agent/heartbeat`, 'device', heartbeat);
  r.add('POST', `${v1}/agent/collections`, 'device', registerCollection, { idempotent: true });
  r.add('POST', `${v1}/agent/collections/:id/unpublish`, 'device', agentUnpublish);
  r.add('POST', `${v1}/agent/transfers`, 'device', reportTransfer, { idempotent: true });
  r.add('POST', `${v1}/agent/events`, 'device', postEvents);
  r.add('POST', `${v1}/agent/commands/poll`, 'device', pollCommands);
  r.add('POST', `${v1}/agent/grants/verify`, 'device', verifyGrant);

  r.add('POST', `${v1}/public/shares/lookup`, 'none', lookupShare, { limit: 'auth' });
  r.add('POST', `${v1}/public/shares/redeem`, 'device-optional', redeemShare, { limit: 'auth' });
  r.add('GET', '/share', 'none', async () => ({ status: 200, body: PAGES.html, contentType: 'text/html; charset=utf-8' }));
  r.add('GET', '/share.js', 'none', async () => ({ status: 200, body: PAGES.js, contentType: 'text/javascript; charset=utf-8' }));
  r.add('GET', '/share.css', 'none', async () => ({ status: 200, body: PAGES.css, contentType: 'text/css; charset=utf-8' }));
  r.add('POST', `${v1}/agent/commands/:id/state`, 'device', reportCommandState);

  r.add('GET', `${v1}/collections`, 'account', listCollections);
  r.add('GET', `${v1}/collections/:id`, 'account', getCollection);
  r.add('POST', `${v1}/collections/:id/unpublish`, 'account', accountUnpublish);
  r.add('POST', `${v1}/collections/:id/shares`, 'account', createShare, { idempotent: true });
  r.add('GET', `${v1}/shares`, 'account', listShares);
  r.add('GET', `${v1}/shares/:id`, 'account', getShare);
  r.add('POST', `${v1}/shares/:id/revoke`, 'account', revokeShare);
  r.add('GET', `${v1}/transfers`, 'account', listTransfers);
  r.add('GET', `${v1}/transfers/:id`, 'account', getTransfer);
  r.add('POST', `${v1}/transfers/:id/commands`, 'account', createCommand, { idempotent: true });
  r.add('GET', `${v1}/transfers/:id/commands`, 'account', listTransferCommands);
  r.add('GET', `${v1}/commands/:id`, 'account', getCommand);
  r.add('GET', `${v1}/events`, 'account', listEvents);
  r.add('GET', `${v1}/audit`, 'account', listAudit);
  return r;
}

export type { Db };
