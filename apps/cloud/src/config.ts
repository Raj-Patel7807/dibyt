// Reads and checks the cloud's settings from the environment before anything starts.
// Every problem is reported at once, so a bad deployment fails with one clear message.
//
// Secrets can come from files (Docker/Compose secrets): DATABASE_URL_FILE instead of
// DATABASE_URL, and DATABASE_PASSWORD_FILE for a password kept out of the URL.
import { existsSync, readFileSync } from 'node:fs';

export interface Config {
  databaseUrl: string;
  databasePassword?: string;
  host: string;
  port: number;
  allowedOrigins: string[];
  trustProxy: boolean;
  authLimitPerMinute: number;
  defaultLimitPerMinute: number;
  eventDays: number;
  auditDays: number;
  dashboardDir?: string;
}

type Env = Record<string, string | undefined>;

export function loadConfig(env: Env): Config {
  const problems: string[] = [];
  const set = (name: string) => env[name] !== undefined && env[name] !== '';

  const secret = (name: string): string | undefined => {
    const file = env[`${name}_FILE`];
    if (set(`${name}_FILE`) && set(name)) problems.push(`set ${name} or ${name}_FILE, not both`);
    if (!file) return set(name) ? env[name] : undefined;
    try {
      const value = readFileSync(file, 'utf8').trim();
      if (!value) problems.push(`${name}_FILE ${file} is empty`);
      return value;
    } catch {
      problems.push(`${name}_FILE ${file} cannot be read`);
      return undefined;
    }
  };

  const int = (name: string, fallback: number, min: number, max: number): number => {
    if (!set(name)) return fallback;
    const value = Number(env[name]);
    if (!Number.isInteger(value) || value < min || value > max) {
      problems.push(`${name} must be an integer between ${min} and ${max}`);
    }
    return value;
  };

  const databaseUrl = secret('DATABASE_URL') ?? '';
  if (!databaseUrl) {
    problems.push('DATABASE_URL (or DATABASE_URL_FILE) is required');
  } else if (!/^postgres(ql)?:\/\//.test(databaseUrl)) {
    problems.push('DATABASE_URL must start with postgres:// or postgresql://');
  }

  const allowedOrigins = (env.ALLOWED_ORIGINS ?? '').split(',').map((o) => o.trim()).filter(Boolean);
  for (const origin of allowedOrigins) {
    let ok = false;
    try {
      const url = new URL(origin);
      ok = (url.protocol === 'https:' || url.protocol === 'http:') && url.origin === origin;
    } catch {
      // reported below
    }
    if (!ok) problems.push(`ALLOWED_ORIGINS entry "${origin}" must be an origin like https://app.example.com`);
  }

  const trust = env.TRUST_PROXY ?? '';
  if (!['', '0', '1'].includes(trust)) problems.push('TRUST_PROXY must be 0 or 1');

  const dashboardDir = set('DASHBOARD_DIR') ? env.DASHBOARD_DIR : undefined;
  if (dashboardDir && !existsSync(dashboardDir)) problems.push(`DASHBOARD_DIR ${dashboardDir} does not exist`);

  const config: Config = {
    databaseUrl,
    databasePassword: secret('DATABASE_PASSWORD'),
    host: set('HOST') ? env.HOST! : '127.0.0.1',
    port: int('PORT', 8080, 1, 65535),
    allowedOrigins,
    trustProxy: trust === '1',
    authLimitPerMinute: int('AUTH_RATE_LIMIT', 20, 1, 100000),
    defaultLimitPerMinute: int('RATE_LIMIT', 600, 1, 1000000),
    eventDays: int('EVENT_RETENTION_DAYS', 90, 1, 3650),
    auditDays: int('AUDIT_RETENTION_DAYS', 365, 1, 3650),
    dashboardDir,
  };
  if (problems.length) throw new Error(`invalid configuration:\n  - ${problems.join('\n  - ')}`);
  return config;
}
