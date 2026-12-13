// Dibyt cloud control plane. Metadata only: accounts, devices, collections (totals),
// shares, transfer snapshots, events, commands and audit. File bytes never pass here.
//
// Environment (checked at start by config.ts; a bad value stops the service):
//   DATABASE_URL          PostgreSQL connection string (required), or DATABASE_URL_FILE
//   DATABASE_PASSWORD_FILE  file with the database password, kept out of the URL (optional)
//   HOST, PORT            listen address, default 127.0.0.1:8080 (put TLS in front)
//   ALLOWED_ORIGINS       comma-separated browser origins for CORS (exact match)
//   TRUST_PROXY=1         take the client IP from X-Forwarded-For (only behind a proxy)
//   AUTH_RATE_LIMIT       login/register/refresh attempts per IP per minute, default 20
//   RATE_LIMIT            requests per caller per minute, default 600
//   EVENT_RETENTION_DAYS  default 90;  AUDIT_RETENTION_DAYS default 365
//   DASHBOARD_DIR         built web dashboard to serve (apps/dashboard/dist); unset = API only
//
// `--migrate-only` applies the database migrations and exits; `--check-config` only
// checks the settings above and exits.
import { loadConfig } from './config.ts';
import { createPool, migrate } from './db.ts';
import { createServer } from './http.ts';
import { runRetention } from './retention.ts';
import { buildRouter } from './routes.ts';
import { loadDashboard } from './static.ts';

async function main(): Promise<void> {
  const config = loadConfig(process.env);
  if (process.argv.includes('--check-config')) {
    console.log('configuration ok');
    return;
  }
  const dashboard = config.dashboardDir ? loadDashboard(config.dashboardDir) : undefined;
  const db = createPool(config.databaseUrl, config.databasePassword);
  const applied = await migrate(db);
  console.log(applied.length ? `applied migrations: ${applied.join(', ')}` : 'schema up to date');
  if (process.argv.includes('--migrate-only')) {
    await db.end();
    return;
  }

  const policy = { eventDays: config.eventDays, auditDays: config.auditDays };
  const server = createServer(buildRouter(), {
    db,
    allowedOrigins: config.allowedOrigins,
    trustProxy: config.trustProxy,
    authLimitPerMinute: config.authLimitPerMinute,
    defaultLimitPerMinute: config.defaultLimitPerMinute,
    dashboard,
  });
  const { host, port } = config;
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
