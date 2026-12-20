// An in-memory stand-in for the cloud API, used by page tests through a fetch stub.
// Replies follow the cloud's real shapes (see apps/cloud/src/routes.ts); the real
// client is also tested against the real cloud in cloud.it.test.ts.
import type { Collection, Command, Device, Share, Transfer } from '../api';
import { COMMAND_APPLIES_TO, type CommandType } from '../contracts';

const NOW = new Date().toISOString();

export function device(over: Partial<Device> = {}): Device {
  return {
    id: 'dev_01PUBLISHER0000000000000000',
    name: 'build-server',
    platform: 'linux',
    agent_version: '0.1.0',
    last_seen_at: NOW,
    online: true,
    created_at: NOW,
    revoked_at: null,
    data_endpoint: '203.0.113.7:9080',
    data_fingerprint: 'ab'.repeat(32),
    ...over,
  };
}

export function collection(over: Partial<Collection> = {}): Collection {
  return {
    id: 'col_01DATASET00000000000000000',
    name: 'dataset',
    publisher_device_id: 'dev_01PUBLISHER0000000000000000',
    version: 2,
    file_count: 12,
    total_bytes: 5 * 1024 * 1024,
    published: true,
    published_at: NOW,
    updated_at: NOW,
    unpublished_at: null,
    source: {
      device_id: 'dev_01PUBLISHER0000000000000000',
      device_name: 'build-server',
      online: true,
      last_seen_at: NOW,
      stale: false,
      reachable: true,
    },
    ...over,
  };
}

export function transfer(over: Partial<Transfer> = {}): Transfer {
  return {
    id: 'trf_01DOWNLOAD00000000000000000',
    collection_id: 'col_01DATASET00000000000000000',
    source_device_id: 'dev_01PUBLISHER0000000000000000',
    destination_device_id: 'dev_01RECEIVER00000000000000000',
    share_id: null,
    state: 'transferring',
    bytes_total: 1000,
    bytes_verified: 250,
    bytes_durable: 400,
    files_total: 4,
    files_verified: 1,
    created_at: NOW,
    updated_at: NOW,
    reported_at: NOW,
    error: null,
    ...over,
  };
}

export interface FakeState {
  devices: Device[];
  collections: Collection[];
  shares: Share[];
  transfers: Transfer[];
  commands: Command[];
  requests: { method: string; path: string; body: unknown; headers: Record<string, string> }[];
  /** Paths that answer with a 500 error. */
  failing: Set<string>;
}

function json(status: number, body: unknown): Response {
  return new Response(status === 204 ? null : JSON.stringify(body), {
    status,
    headers: { 'Content-Type': 'application/json' },
  });
}

const error = (status: number, code: string, message: string) => json(status, { error: { code, message, request_id: 'req_test' } });
const page = <T>(items: T[]) => json(200, { items, next_cursor: null });

/** Installs a fetch stub that answers like the cloud. Returns its state for checks. */
export function installFakeCloud(seed: Partial<FakeState> = {}): FakeState {
  const state: FakeState = {
    devices: [device(), device({ id: 'dev_01RECEIVER00000000000000000', name: 'laptop' })],
    collections: [collection()],
    shares: [],
    transfers: [],
    commands: [],
    requests: [],
    failing: new Set(),
    ...seed,
  };
  let counter = 0;
  const nextId = (prefix: string) => `${prefix}_01TEST${String(++counter).padStart(20, '0')}`;

  globalThis.fetch = (async (input: RequestInfo | URL, init: RequestInit = {}) => {
    const url = new URL(String(input), 'http://dibyt.test');
    const path = url.pathname.replace('/api/v1', '');
    const method = init.method ?? 'GET';
    const body = init.body ? JSON.parse(String(init.body)) : undefined;
    const headers = (init.headers ?? {}) as Record<string, string>;
    state.requests.push({ method, path, body, headers });
    if (state.failing.has(path)) return error(500, 'internal_error', 'internal error');

    if (path === '/auth/login' || path === '/auth/refresh') {
      if (path === '/auth/login' && body.password !== 'correct horse battery staple') {
        return error(401, 'unauthorized', 'wrong email or password');
      }
      return json(200, { access_token: `dat_${++counter}`, refresh_token: `drt_${++counter}`, token_type: 'Bearer' });
    }
    if (!headers.Authorization?.startsWith('Bearer dat_')) return error(401, 'unauthorized', 'missing or invalid bearer token');
    if (path === '/me') return json(200, { id: 'acc_01ME', email: 'me@example.com', created_at: NOW });
    if (path === '/auth/logout') return json(204, null);
    if (path === '/devices' && method === 'GET') return page(state.devices);
    if (path === '/collections') return page(state.collections);
    if (path === '/shares') return page(state.shares);
    if (path === '/transfers') return page(state.transfers);
    if (path === '/events') return page([]);
    if (path === '/audit') return json(200, { items: [] });

    let m = /^\/devices\/([\w]+)\/revoke$/.exec(path);
    if (m) {
      const d = state.devices.find((x) => x.id === m![1]);
      if (!d) return error(404, 'not_found', 'device not found');
      d.revoked_at = NOW;
      d.online = false;
      return json(200, d);
    }
    m = /^\/collections\/([\w]+)$/.exec(path);
    if (m) {
      const c = state.collections.find((x) => x.id === m![1]);
      if (!c) return error(404, 'not_found', 'collection not found');
      return json(200, { ...c, manifests: [{ id: 'man_01V2', version: c.version, created_at: NOW, file_count: c.file_count, total_bytes: c.total_bytes }] });
    }
    m = /^\/collections\/([\w]+)\/shares$/.exec(path);
    if (m) {
      const share: Share = {
        id: nextId('shr'),
        collection_id: m[1],
        created_at: NOW,
        expires_at: body.expires_at ?? null,
        max_downloads: body.max_downloads ?? null,
        download_count: 0,
        scope: body.scope ?? 'download',
        require_login: body.require_login ?? false,
        revoked_at: null,
      };
      state.shares.unshift(share);
      return json(201, { share, token: 'dsh_SECRETTOKEN' });
    }
    m = /^\/collections\/([\w]+)\/unpublish$/.exec(path);
    if (m) {
      const c = state.collections.find((x) => x.id === m![1])!;
      c.published = false;
      c.unpublished_at = NOW;
      return json(200, c);
    }
    m = /^\/shares\/([\w]+)\/revoke$/.exec(path);
    if (m) {
      const s = state.shares.find((x) => x.id === m![1])!;
      s.revoked_at = NOW;
      return json(200, s);
    }
    m = /^\/transfers\/([\w]+)$/.exec(path);
    if (m) {
      const t = state.transfers.find((x) => x.id === m![1]);
      return t ? json(200, t) : error(404, 'not_found', 'transfer not found');
    }
    m = /^\/transfers\/([\w]+)\/commands$/.exec(path);
    if (m && method === 'GET') return page(state.commands.filter((c) => c.transfer_id === m![1]));
    if (m && method === 'POST') {
      const t = state.transfers.find((x) => x.id === m![1])!;
      const type = body.type as CommandType;
      if (!COMMAND_APPLIES_TO[type].includes(t.state)) return error(409, 'conflict', `cannot ${type} a ${t.state} transfer`);
      const command: Command = {
        id: nextId('cmd'),
        type,
        transfer_id: t.id,
        state: 'pending',
        created_at: NOW,
        expires_at: NOW,
        delivered_at: null,
        acknowledged_at: null,
        finished_at: null,
        result: null,
      };
      state.commands.unshift(command);
      return json(201, command);
    }
    return error(404, 'not_found', 'endpoint not found');
  }) as typeof fetch;
  return state;
}

/** A Storage kept in memory, so tests do not share a session. */
export function memoryStorage(): Storage {
  const data = new Map<string, string>();
  return {
    get length() {
      return data.size;
    },
    clear: () => data.clear(),
    getItem: (k) => data.get(k) ?? null,
    key: (i) => [...data.keys()][i] ?? null,
    removeItem: (k) => void data.delete(k),
    setItem: (k, v) => void data.set(k, String(v)),
  };
}
