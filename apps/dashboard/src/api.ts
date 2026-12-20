// Client for the Dibyt cloud API (contract v1). The dashboard is served by the cloud
// itself, so every call goes to the same origin and no address needs to be set.
import { API_BASE_PATH, type CommandState, type CommandType, type Page, type TransferState } from './contracts';

export interface Account {
  id: string;
  email: string;
  created_at: string;
}

export interface Device {
  id: string;
  name: string;
  platform: string;
  agent_version: string;
  last_seen_at: string | null;
  online: boolean;
  created_at: string;
  revoked_at: string | null;
  data_endpoint: string | null;
  // SHA-256 of the agent's data-plane TLS certificate; receivers pin it.
  data_fingerprint: string | null;
}

export interface SourceStatus {
  device_id: string;
  device_name: string;
  online: boolean;
  last_seen_at: string | null;
  stale: boolean;
  reachable: boolean;
}

export interface Collection {
  id: string;
  name: string;
  publisher_device_id: string;
  version: number | null;
  file_count: number;
  total_bytes: number;
  published: boolean;
  published_at: string | null;
  updated_at: string | null;
  unpublished_at: string | null;
  source: SourceStatus;
}

export interface Manifest {
  id: string;
  version: number;
  created_at: string;
  file_count: number;
  total_bytes: number;
}

export interface Share {
  id: string;
  collection_id: string;
  created_at: string;
  expires_at: string | null;
  max_downloads: number | null;
  download_count: number;
  scope: 'download' | 'view';
  require_login: boolean;
  revoked_at: string | null;
}

export interface Transfer {
  id: string;
  collection_id: string;
  /** Null when the receiving agent does not report it (the usual case). */
  source_device_id: string | null;
  destination_device_id: string;
  share_id: string | null;
  state: TransferState;
  bytes_total: number;
  /** Bytes of complete files whose SHA-256 was checked. */
  bytes_verified: number;
  /** Also counts bytes stored for files still in progress. Null from agents that do not report it. */
  bytes_durable: number | null;
  files_total: number;
  files_verified: number;
  created_at: string;
  updated_at: string;
  reported_at: string | null;
  error: { code: string } | null;
}

export interface Command {
  id: string;
  type: CommandType;
  transfer_id: string;
  state: CommandState;
  created_at: string;
  expires_at: string;
  delivered_at: string | null;
  acknowledged_at: string | null;
  finished_at: string | null;
  result: { code: string | null; message: string | null } | null;
}

export interface ActivityEvent {
  id: string;
  type: string;
  device_id: string;
  occurred_at: string;
  transfer_id: string | null;
  command_id: string | null;
  collection_id: string | null;
  data: { state?: string; version?: number };
}

export interface AuditEntry {
  action: string;
  target_id: string | null;
  device_id: string | null;
  created_at: string;
}

export interface NewShare {
  expires_at?: string;
  max_downloads?: number;
  scope: 'download' | 'view';
  require_login: boolean;
}

/** An API error, or code "network" when the cloud could not be reached. */
export class ApiError extends Error {
  readonly status: number;
  readonly code: string;
  constructor(status: number, code: string, message: string) {
    super(message);
    this.status = status;
    this.code = code;
  }
}

interface Tokens {
  access_token: string;
  refresh_token: string;
}

// The refresh token lives in sessionStorage, so it ends when the tab is closed.
// The access token (15 minutes) stays in memory only.
const REFRESH_KEY = 'dibyt.refresh_token';

export class Api {
  private access: string | null = null;
  private refreshing: Promise<boolean> | null = null;
  private readonly base: string;
  private readonly storage: Storage;
  onSignedOut: () => void = () => {};

  constructor(base = '', storage: Storage = sessionStorage) {
    this.base = base;
    this.storage = storage;
  }

  hasSession(): boolean {
    return this.access !== null || this.storage.getItem(REFRESH_KEY) !== null;
  }

  async login(email: string, password: string): Promise<void> {
    this.keep(await this.send<Tokens>('POST', '/auth/login', { email, password }, false));
  }

  async register(email: string, password: string): Promise<void> {
    await this.send('POST', '/auth/register', { email, password }, false);
    await this.login(email, password);
  }

  async logout(): Promise<void> {
    try {
      if (this.hasSession()) await this.call('POST', '/auth/logout');
    } finally {
      this.forget();
    }
  }

  me = () => this.call<Account>('GET', '/me');
  devices = (cursor?: string) => this.call<Page<Device>>('GET', withCursor('/devices', cursor));
  createDevice = (name: string, platform: string) =>
    this.call<{ device: Device; credential: string }>('POST', '/devices', { name, platform, agent_version: 'unknown' });
  revokeDevice = (id: string) => this.call<Device>('POST', `/devices/${id}/revoke`);
  collections = (cursor?: string) => this.call<Page<Collection>>('GET', withCursor('/collections', cursor));
  collection = (id: string) => this.call<Collection & { manifests: Manifest[] }>('GET', `/collections/${id}`);
  unpublish = (id: string) => this.call<Collection>('POST', `/collections/${id}/unpublish`);
  shares = (cursor?: string) => this.call<Page<Share>>('GET', withCursor('/shares', cursor));
  createShare = (collectionId: string, share: NewShare) =>
    this.call<{ share: Share; token: string }>('POST', `/collections/${collectionId}/shares`, share);
  revokeShare = (id: string) => this.call<Share>('POST', `/shares/${id}/revoke`);
  transfers = (cursor?: string) => this.call<Page<Transfer>>('GET', withCursor('/transfers', cursor));
  transfer = (id: string) => this.call<Transfer>('GET', `/transfers/${id}`);
  commands = (transferId: string) => this.call<Page<Command>>('GET', `/transfers/${transferId}/commands?limit=20`);
  sendCommand = (transferId: string, type: CommandType) =>
    this.call<Command>('POST', `/transfers/${transferId}/commands`, { type });
  command = (id: string) => this.call<Command>('GET', `/commands/${id}`);
  events = (cursor?: string) => this.call<Page<ActivityEvent>>('GET', withCursor('/events', cursor));
  allDevices = () => this.all<Device>('/devices');
  allCollections = () => this.all<Collection>('/collections');
  allShares = () => this.all<Share>('/shares');
  audit = () => this.call<{ items: AuditEntry[] }>('GET', '/audit?limit=100');

  /** Every item of a list, up to 1000. */
  private async all<T>(path: string): Promise<T[]> {
    const items: T[] = [];
    let cursor: string | null = null;
    for (let pages = 0; pages < 5; pages++) {
      const page: Page<T> = await this.call('GET', `${path}?limit=200${cursor ? `&cursor=${encodeURIComponent(cursor)}` : ''}`);
      items.push(...page.items);
      cursor = page.next_cursor;
      if (!cursor) break;
    }
    return items;
  }

  /** An account call. On 401 it refreshes the session once and tries again. */
  private async call<T>(method: string, path: string, body?: unknown): Promise<T> {
    if (this.access === null && !(await this.refresh())) throw this.signedOut();
    try {
      return await this.send<T>(method, path, body, true);
    } catch (err) {
      if (!(err instanceof ApiError) || err.status !== 401) throw err;
      if (!(await this.refresh())) throw this.signedOut();
      return this.send<T>(method, path, body, true);
    }
  }

  // Several calls may hit 401 at once; they share one refresh request, because a
  // refresh token works only once (reuse ends the whole session).
  private refresh(): Promise<boolean> {
    this.refreshing ??= (async () => {
      const token = this.storage.getItem(REFRESH_KEY);
      if (token === null) return false;
      try {
        this.keep(await this.send<Tokens>('POST', '/auth/refresh', { refresh_token: token }, false));
        return true;
      } catch (err) {
        if (err instanceof ApiError && err.status === 401) this.forget();
        else throw err;
        return false;
      }
    })().finally(() => {
      this.refreshing = null;
    });
    return this.refreshing;
  }

  private keep(tokens: Tokens): void {
    this.access = tokens.access_token;
    this.storage.setItem(REFRESH_KEY, tokens.refresh_token);
  }

  private forget(): void {
    this.access = null;
    this.storage.removeItem(REFRESH_KEY);
  }

  private signedOut(): ApiError {
    this.forget();
    this.onSignedOut();
    return new ApiError(401, 'unauthorized', 'Your session has ended. Please sign in again.');
  }

  private async send<T>(method: string, path: string, body: unknown, auth: boolean): Promise<T> {
    const headers: Record<string, string> = {};
    if (auth && this.access) headers.Authorization = `Bearer ${this.access}`;
    if (method === 'POST') {
      headers['Content-Type'] = 'application/json';
      headers['Idempotency-Key'] = crypto.randomUUID();
    }
    let res: Response;
    try {
      res = await fetch(`${this.base}${API_BASE_PATH}${path}`, {
        method,
        headers,
        body: method === 'POST' ? JSON.stringify(body ?? {}) : undefined,
      });
    } catch {
      throw new ApiError(0, 'network', 'Cannot reach the Dibyt cloud. Check your connection.');
    }
    if (res.status === 204) return undefined as T;
    const data = await res.json().catch(() => null);
    if (!res.ok) {
      const error = data?.error;
      throw new ApiError(res.status, error?.code ?? 'internal', error?.message ?? `request failed (${res.status})`);
    }
    return data as T;
  }
}

function withCursor(path: string, cursor?: string): string {
  return cursor ? `${path}?cursor=${encodeURIComponent(cursor)}` : path;
}
