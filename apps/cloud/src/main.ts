// Dibyt cloud control plane. Metadata only: accounts, devices, collections (totals),
// shares, transfer snapshots, events, commands and audit. File bytes never pass here.
//
// Environment:
//   DATABASE_URL          PostgreSQL connection string (required)
//   HOST, PORT            listen address, default 127.0.0.1:8080 (put TLS in front)
//   ALLOWED_ORIGINS       comma-separated browser origins for CORS (exact match)
//   TRUST_PROXY=1         take the client IP from X-Forwarded-For (only behind a proxy)
//   AUTH_RATE_LIMIT       login/register/refresh attempts per IP per minute, default 20
//   RATE_LIMIT            requests per caller per minute, default 600
//   EVENT_RETENTION_DAYS  default 90;  AUDIT_RETENTION_DAYS default 365
//   DASHBOARD_DIR         built web dashboard to serve (apps/dashboard/dist); unset = API only
import { createPool, migrate } from './db.ts';
import { createServer } from './http.ts';
import { runRetention } from './retention.ts';
import { buildRouter } from './routes.ts';
import { loadDashboard } from './static.ts';

function envInt(name: string, fallback: number, min: number, max: number): number {
  const raw = process.env[name];
  if (raw === undefined || raw === '') return fallback;
  const value = Number(raw);
  if (!Number.isInteger(value) || value < min || value > max) {
    throw new Error(`${name} must be an integer between ${min} and ${max}`);
  }
  return value;
}

async function main(): Promise<void> {
  const url = process.env.DATABASE_URL;
  if (!url) throw new Error('DATABASE_URL is required');
  const db = createPool(url);
  const applied = await migrate(db);
  console.log(applied.length ? `applied migrations: ${applied.join(', ')}` : 'schema up to date');
  if (process.argv.includes('--migrate-only')) {
    await db.end();
    return;
  }

  const policy = { eventDays: envInt('EVENT_RETENTION_DAYS', 90, 1, 3650),
                   auditDays: envInt('AUDIT_RETENTION_DAYS', 365, 1, 3650) };
  const server = createServer(buildRouter(), {
    db,
    allowedOrigins: (process.env.ALLOWED_ORIGINS ?? '').split(',').map((o) => o.trim()).filter(Boolean),
    trustProxy: process.env.TRUST_PROXY === '1',
    authLimitPerMinute: envInt('AUTH_RATE_LIMIT', 20, 1, 100000),
    defaultLimitPerMinute: envInt('RATE_LIMIT', 600, 1, 1000000),
    dashboard: process.env.DASHBOARD_DIR ? loadDashboard(process.env.DASHBOARD_DIR) : undefined,
  });
  const host = process.env.HOST ?? '127.0.0.1';
  const port = envInt('PORT', 8080, 1, 65535);
  server.listen(port, host, () => console.log(`dibyt-cloud listening on http://${host}:${port}`));

  const cleanup = setInterval(() => {
    runRetention(db, policy).catch((err) => console.error('retention failed:', err));
  }, 60 * 60 * 1000);

  const stop = () => {
    clearInterval(cleanup);
    server.close(() => void db.end().then(() => process.exit(0)));
  };
  process.on('SIGTERM', stop);
  process.on('SIGINT', stop);
}

main().catch((err) => {
  console.error(err instanceof Error ? err.message : err);
  process.exit(1);
});
