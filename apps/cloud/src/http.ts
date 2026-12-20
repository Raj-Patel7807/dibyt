// Small HTTP layer on node:http: routing, JSON bodies, bearer authentication for
// accounts and devices, the v1 error envelope, rate limits and idempotent POSTs.
import { randomUUID } from 'node:crypto';
import http from 'node:http';
import type { Db } from './db.ts';
import { tokenHash } from './secrets.ts';
import type { StaticFile } from './static.ts';

export const MAX_BODY_BYTES = 64 * 1024;

// Pages may run only scripts from this origin and talk only to this origin and to a
// local agent; they cannot be framed by other sites.
const PAGE_HEADERS = {
  'Content-Security-Policy':
    "default-src 'none'; script-src 'self'; style-src 'self'; img-src 'self'; font-src 'self'; " +
    "connect-src 'self' http://127.0.0.1:9081; frame-ancestors 'none'; base-uri 'none'; form-action 'none'",
  'Referrer-Policy': 'no-referrer',
};

export class ApiError extends Error {
  readonly status: number;
  readonly code: string;
  constructor(status: number, code: string, message: string) {
    super(message);
    this.status = status;
    this.code = code;
  }
}

export const badRequest = (message: string) => new ApiError(400, 'invalid_argument', message);
export const notFound = (what = 'resource') => new ApiError(404, 'not_found', `${what} not found`);
export const conflict = (message: string) => new ApiError(409, 'conflict', message);

export type Principal =
  | { kind: 'account'; accountId: string; sessionId: string }
  | { kind: 'device'; accountId: string; deviceId: string };

export interface Context {
  db: Db;
  ip: string;
  params: string[];
  query: URLSearchParams;
  body: Record<string, unknown>;
  principal: Principal | null;
  headers: http.IncomingHttpHeaders;
}

export interface Reply {
  status: number;
  body: unknown;
  contentType?: string; // set for pages and scripts: body is sent as text, not JSON
}

// 'device-optional': a device credential is used when sent, but not required.
type Auth = 'none' | 'account' | 'device' | 'device-optional';
type Handler = (ctx: Context) => Promise<Reply>;

interface Route {
  method: string;
  pattern: RegExp;
  auth: Auth;
  handler: Handler;
  idempotent: boolean; // honours Idempotency-Key
  limit: 'auth' | 'default';
}

export interface ServerOptions {
  db: Db;
  allowedOrigins: string[];
  trustProxy: boolean;
  authLimitPerMinute: number;
  defaultLimitPerMinute: number;
  // Built web dashboard, served for GET paths no API route matches (see static.ts).
  dashboard?: (pathname: string) => StaticFile | null;
}

// Fixed one-minute windows per key. In memory: limits are per instance.
export class RateLimiter {
  static readonly MAX_KEYS = 100_000;
  private readonly windows = new Map<string, { start: number; count: number }>();
  allow(key: string, perMinute: number, now = Date.now()): boolean {
    const w = this.windows.get(key);
    if (!w || now - w.start >= 60_000) {
      if (this.windows.size >= RateLimiter.MAX_KEYS) {
        for (const [k, v] of this.windows) {
          if (now - v.start >= 60_000) this.windows.delete(k); // drop finished windows first
        }
        if (this.windows.size >= RateLimiter.MAX_KEYS) this.windows.clear(); // bounded memory
      }
      this.windows.set(key, { start: now, count: 1 });
      return true;
    }
    w.count += 1;
    return w.count <= perMinute;
  }
}

export class Router {
  private readonly routes: Route[] = [];

  add(method: string, path: string, auth: Auth, handler: Handler,
      opts: { idempotent?: boolean; limit?: 'auth' | 'default' } = {}): void {
    // ":id" segments match one path segment of ID characters.
    const pattern = new RegExp('^' + path.replace(/:[a-z]+/g, '([A-Za-z0-9_]{1,64})') + '$');
    this.routes.push({ method, pattern, auth, handler, idempotent: opts.idempotent ?? false,
                       limit: opts.limit ?? 'default' });
  }

  match(method: string, path: string): { route: Route; params: string[] } | 'method' | null {
    let pathMatched = false;
    for (const route of this.routes) {
      const m = route.pattern.exec(path);
      if (!m) continue;
      pathMatched = true;
      if (route.method === method) return { route, params: m.slice(1) };
    }
    return pathMatched ? 'method' : null;
  }
}

function errorBody(code: string, message: string, requestId: string) {
  return { error: { code, message, request_id: requestId } };
}

async function readBody(req: http.IncomingMessage): Promise<Record<string, unknown>> {
  const chunks: Buffer[] = [];
  let size = 0;
  for await (const chunk of req) {
    size += (chunk as Buffer).length;
    if (size > MAX_BODY_BYTES) {
      throw new ApiError(413, 'invalid_argument', 'body too large');
    }
    chunks.push(chunk as Buffer);
  }
  if (size === 0) return {};
  if (!String(req.headers['content-type'] ?? '').startsWith('application/json')) {
    throw badRequest('Content-Type must be application/json');
  }
  let parsed: unknown;
  try {
    parsed = JSON.parse(Buffer.concat(chunks).toString('utf8'));
  } catch {
    throw badRequest('body is not valid JSON');
  }
  if (typeof parsed !== 'object' || parsed === null || Array.isArray(parsed)) {
    throw badRequest('body must be a JSON object');
  }
  return parsed as Record<string, unknown>;
}

async function authenticate(db: Db, header: string | undefined, auth: Auth): Promise<Principal> {
  const token = header?.startsWith('Bearer ') ? header.slice(7).trim() : '';
  const unauthorized = new ApiError(401, 'unauthorized', 'missing or invalid bearer token');
  if (!token) throw unauthorized;
  const hash = tokenHash(token);
  if (auth === 'account') {
    if (!token.startsWith('dat_')) throw unauthorized;
    const { rows } = await db.query(
      `SELECT s.id, s.account_id FROM sessions s JOIN accounts a ON a.id = s.account_id
       WHERE s.access_hash = $1 AND s.revoked_at IS NULL AND s.access_expires_at > now() AND a.disabled_at IS NULL`,
      [hash]);
    if (rows.length === 0) throw unauthorized;
    return { kind: 'account', accountId: rows[0].account_id, sessionId: rows[0].id };
  }
  if (!token.startsWith('ddc_')) throw unauthorized;
  const { rows } = await db.query(
    `SELECT d.id, d.account_id FROM device_credentials c JOIN devices d ON d.id = c.device_id
     WHERE c.secret_hash = $1 AND c.revoked_at IS NULL AND d.revoked_at IS NULL`,
    [hash]);
  if (rows.length === 0) throw unauthorized;
  return { kind: 'device', accountId: rows[0].account_id, deviceId: rows[0].id };
}

function sameOrigin(origin: string, host: string | undefined): boolean {
  try {
    return host !== undefined && new URL(origin).host === host;
  } catch {
    return false;
  }
}

function principalKey(p: Principal): string {
  return p.kind === 'account' ? p.accountId : p.deviceId;
}

export function createServer(router: Router, opts: ServerOptions): http.Server {
  const limiter = new RateLimiter();

  // Slow or idle clients cannot hold connections open for long.
  return http.createServer({ headersTimeout: 15_000, requestTimeout: 30_000, keepAliveTimeout: 5_000,
                             maxHeaderSize: 16 * 1024 }, async (req, res) => {
    const requestId = `req_${randomUUID()}`;
    const send = (status: number, body: unknown, extra: Record<string, string> = {}, contentType?: string) => {
      const text = status === 204 ? '' : Buffer.isBuffer(body) ? body : contentType ? String(body) : JSON.stringify(body);
      res.writeHead(status, {
        'Content-Type': contentType ?? 'application/json',
        'Cache-Control': 'no-store',
        'X-Content-Type-Options': 'nosniff',
        'X-Request-Id': requestId,
        // Always framed by length (never chunked), which keeps the agent's HTTP client small.
        'Content-Length': String(Buffer.byteLength(text)),
        ...cors,
        ...extra,
      });
      res.end(text);
    };

    // Browsers send Origin even for same-origin POSTs (the dashboard and the share page
    // are served from here). Those are allowed; other sites must be in allowedOrigins.
    const origin = req.headers.origin;
    const cors: Record<string, string> = {};
    if (origin && !sameOrigin(origin, req.headers.host)) {
      if (!opts.allowedOrigins.includes(origin)) {
        send(403, errorBody('forbidden', 'origin not allowed', requestId));
        return;
      }
      cors['Access-Control-Allow-Origin'] = origin;
      cors['Vary'] = 'Origin';
    }

    try {
      const url = new URL(req.url ?? '/', 'http://localhost');
      if (req.method === 'OPTIONS') {
        send(204, null, {
          'Access-Control-Allow-Methods': 'GET, POST, PATCH',
          'Access-Control-Allow-Headers': 'Authorization, Content-Type, Idempotency-Key',
          'Access-Control-Max-Age': '600',
        });
        return;
      }
      // The proxy appends the address it saw, so only the last entry is trustworthy;
      // earlier entries come from the client and could be anything.
      const forwarded = opts.trustProxy ? String(req.headers['x-forwarded-for'] ?? '').split(',').pop()!.trim() : '';
      const ip = forwarded || req.socket.remoteAddress || 'unknown';

      const found = router.match(req.method ?? '', url.pathname);
      const page = found === null && req.method === 'GET' ? opts.dashboard?.(url.pathname) : null;
      if (page) {
        send(200, page.body, { ...PAGE_HEADERS, 'Cache-Control': page.cacheControl }, page.contentType);
        return;
      }
      if (found === null) throw notFound('endpoint');
      if (found === 'method') throw new ApiError(405, 'invalid_argument', 'method not allowed');
      const { route, params } = found;

      if (route.limit === 'auth' && !limiter.allow(`auth:${ip}`, opts.authLimitPerMinute)) {
        throw new ApiError(429, 'rate_limited', 'too many attempts; wait a minute');
      }
      const principal =
        route.auth === 'none' || (route.auth === 'device-optional' && !req.headers.authorization)
          ? null
          : await authenticate(opts.db, req.headers.authorization, route.auth === 'account' ? 'account' : 'device');
      const limitKey = principal ? `p:${principalKey(principal)}` : `ip:${ip}`;
      if (!limiter.allow(limitKey, opts.defaultLimitPerMinute)) {
        throw new ApiError(429, 'rate_limited', 'too many requests; wait a minute');
      }
      const body = await readBody(req);

      // Idempotency: a retried POST with the same key gets the first response again.
      const idemKey = req.headers['idempotency-key'];
      const routeKey = `${req.method} ${url.pathname}`;
      if (route.idempotent && principal && typeof idemKey === 'string') {
        if (!/^[A-Za-z0-9_-]{1,128}$/.test(idemKey)) throw badRequest('Idempotency-Key must be 1-128 of A-Z a-z 0-9 _ -');
        const { rows } = await opts.db.query(
          `SELECT route, status, body FROM idempotency_keys
           WHERE principal = $1 AND key = $2 AND created_at > now() - interval '24 hours'`,
          [principalKey(principal), idemKey]);
        if (rows.length > 0) {
          if (rows[0].route !== routeKey) throw conflict('Idempotency-Key was used for a different request');
          send(rows[0].status, JSON.parse(rows[0].body), { 'Idempotent-Replayed': 'true' });
          return;
        }
      }

      const reply = await route.handler({ db: opts.db, ip, params, query: url.searchParams, body, principal,
                                          headers: req.headers });
      if (route.idempotent && principal && typeof idemKey === 'string' && reply.status < 500) {
        await opts.db.query(
          `INSERT INTO idempotency_keys (principal, key, route, status, body) VALUES ($1, $2, $3, $4, $5)
           ON CONFLICT (principal, key) DO NOTHING`,
          [principalKey(principal), idemKey, routeKey, reply.status, JSON.stringify(reply.body)]);
      }
      send(reply.status, reply.body, reply.contentType ? PAGE_HEADERS : {}, reply.contentType);
    } catch (err) {
      if (err instanceof ApiError) {
        send(err.status, errorBody(err.code, err.message, requestId));
        return;
      }
      const pgCode = (err as { code?: string }).code;
      if (pgCode === '23505') {
        send(409, errorBody('conflict', 'already exists', requestId));
        return;
      }
      if (pgCode === '23514' || pgCode === '22P02' || pgCode === '22003') {
        send(400, errorBody('invalid_argument', 'value out of range', requestId));
        return;
      }
      console.error(`${requestId} internal error:`, err);
      send(500, errorBody('internal_error', 'internal error', requestId));
    }
  });
}
