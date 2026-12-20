# Cloud control plane

The cloud service (`apps/cloud`) keeps accounts, devices, collection metadata, share links, transfer
history and events. It never receives file contents, file names or file hashes: a collection is
stored as its name and its manifest totals (version, file count, total bytes). Files always travel
directly between agents.

You do not need the cloud to use Dibyt. Local mode ([LOCAL_MODE.md](LOCAL_MODE.md)) works without it.

## Requirements

- Node.js 24 (runs the TypeScript files directly, no build step)
- PostgreSQL 16
- A TLS reverse proxy in front of the service (for example Caddy or nginx). The service itself
  speaks plain HTTP and listens on `127.0.0.1` by default.

## Run it

```bash
cd apps/cloud
npm ci --omit=dev
export DATABASE_URL=postgres://dibyt:<password>@127.0.0.1:5432/dibyt
export ALLOWED_ORIGINS=https://app.example.com
node src/main.ts
```

On start the service applies any new migrations from `migrations/`, then listens. To only apply
migrations and exit: `node src/main.ts --migrate-only`. It stops cleanly on SIGTERM or SIGINT.

## Settings (environment variables)

| Variable | Default | Meaning |
|---|---|---|
| `DATABASE_URL` | required | PostgreSQL connection string. Or `DATABASE_URL_FILE`: a file that holds it (Docker secrets) |
| `DATABASE_PASSWORD_FILE` | empty | File with the database password, used instead of one in the URL |
| `HOST` / `PORT` | `127.0.0.1` / `8080` | Listen address |
| `ALLOWED_ORIGINS` | empty | Comma-separated other browser origins allowed by CORS. The cloud's own origin (dashboard, share page) is always allowed. Requests from any other origin get 403 |
| `DASHBOARD_DIR` | empty | Folder of the built dashboard (`apps/dashboard/dist`) to serve. Empty means API and share page only |
| `TRUST_PROXY` | off | Set to `1` only behind your own proxy (one proxy hop). The client IP is then the **last** `X-Forwarded-For` entry, the one your proxy added |
| `AUTH_RATE_LIMIT` | `20` | Login, register and refresh requests per IP per minute |
| `RATE_LIMIT` | `600` | Other requests per account or device per minute |
| `EVENT_RETENTION_DAYS` | `90` | Events older than this are deleted |
| `AUDIT_RETENTION_DAYS` | `365` | Audit rows older than this are deleted |

All settings are checked before the cloud connects; every problem is listed in one error.
`node src/main.ts --check-config` checks them and exits. `GET /health` answers 503 when the
database does not answer. For Docker Compose, TLS and backups see [DEPLOYMENT.md](DEPLOYMENT.md).

## Web dashboard

Build it once and let the cloud serve it on the same address as the API:

```bash
npm --prefix apps/dashboard ci && npm --prefix apps/dashboard run build
DASHBOARD_DIR=apps/dashboard/dist DATABASE_URL=... npm --prefix apps/cloud start
```

The files are read into memory at start (restart the cloud after a new build). Any path without a file
extension, such as `/transfers`, gets the dashboard page; `/api/...` never does. Pages are sent with a
strict Content-Security-Policy. The browser keeps the refresh token in `sessionStorage`, so closing the
tab signs out. Publishing and uploading are not possible from the dashboard: publishing stays in the CLI.

## API overview

All routes are under `/api/v1`. Errors use `{"error":{"code","message","request_id"}}`. Lists use
`{items, next_cursor}` with `?limit=1..200` (default 50) and `?cursor=`. Every `POST` accepts an
`Idempotency-Key` header; a repeat with the same key returns the first answer for 24 hours.

| Who calls | Routes |
|---|---|
| Anyone | `POST auth/register`, `auth/login`, `auth/refresh`, `public/shares/lookup`, `public/shares/redeem` (a device credential is optional; needed when the share requires login); `GET /health`, `GET /share` (share page) |
| Account (access token) | `auth/logout`, `me`, `devices` (create, list, get, rotate credentials, revoke), `collections` (list, get, unpublish, create share), `shares` (list, get, revoke), `transfers` (list, get), `transfers/:id/commands` (create, list), `commands/:id`, `events`, `audit` |
| Device (device credential) | `agent/heartbeat`, `agent/collections` (register or update metadata, unpublish), `agent/transfers` (report a versioned snapshot), `agent/events` (batch of up to 100), `agent/commands/poll` (long poll, up to 25 s), `agent/commands/:id/state`, `agent/grants/verify` |

An account token never works on an agent route, and a device credential never works on an account
route. Anything owned by another account answers 404.

## Linking an agent and remote commands

1. Create a device on the website (`POST /api/v1/devices`). The credential is shown once.
2. On the agent's machine, save the credential in a file and link:
   `dibyt cloud link --url https://cloud.example.com --device dev_... --credential-file cred.txt`.
   The link is checked with one heartbeat before anything is saved. Then restart `dibyt-server`.
3. `dibyt-server` now connects out to the cloud (no inbound port). Check it with `dibyt cloud status`.

Commands (`pause`, `resume`, `cancel`, `retry`) go to the device that receives the transfer.
They start as `pending`, become `delivered` when the agent fetches them, and only become
`acknowledged` and then `completed` (or `rejected`, `failed`, `expired`) when the agent says so.
A command expires 10 minutes after it was created. Revoking a device expires its open commands.
To resume a download from a server, the agent needs that server's token:
`dibyt config set source_token_file <file>`. If `dibyt-server` stops while it runs a resume or retry, the
command is reported as `failed` at the next start, and you can send it again.

While a transfer is changing, the agent polls every 2 seconds and reports two numbers: `bytes_verified`
(complete files whose SHA-256 was checked) and `bytes_durable` (also blocks already stored for unfinished
files). The dashboard draws its progress from both and measures speed from successive reports.

## Share links

1. Publish on the agent (`dibyt publish`), link it to the cloud, and tell the cloud where receivers
   can reach it: `dibyt config set advertise_endpoint <host>:<port>` (the data port, default 9080).
   There is no NAT traversal: this address must be reachable by the receiver (D-009).
2. Create a share on the website (`POST /api/v1/collections/:id/shares`, with optional `expires_at`,
   `max_downloads`, `scope` and `require_login`). The link `https://cloud.example.com/share#dsh_...`
   is shown once.
3. The receiver opens the link. The page shows the collection name, its size, whether the source is
   online, and the command to run. It never installs or starts anything by itself:
   `dibyt fetch --share '<link>' --cloud https://cloud.example.com --dest ./downloads`.
   Add `--files a.txt,folder/` to download only some paths.

Redeeming a link gives a grant that lasts up to 24 hours. The publisher agent asks the cloud about the
grant before every new session and serves only that collection. Revoking the share, unpublishing the
collection or revoking the publisher device stops new sessions and resumes at once. A download that is
already running finishes its current session. The download runs inside TLS 1.3: agents report the
fingerprint of their data-plane certificate in the heartbeat, the redeem reply includes it, and the
receiver refuses a publisher with another certificate. A publisher that has not reported one gets no
grant (409).

## Security and privacy

- Passwords are hashed with scrypt. Access tokens last 15 minutes; refresh tokens last 30 days and
  change on every use. If an old refresh token is used again, the whole session is revoked.
- Access tokens, refresh tokens, device credentials and share tokens are random values. Only their
  SHA-256 hashes are stored. Device credentials and share tokens are shown once.
- Security-relevant actions (logins, failed logins, device changes, publishes, shares) are written to
  the audit log, which each account can read for itself.
- Request bodies are limited to 64 KiB and unknown JSON fields are refused.
- Share and grant tokens travel only in request bodies and the URL fragment, never in a URL path or
  query, so they do not appear in logs. The public share lookup never shows addresses, paths, emails
  or IDs. Grants are stored as hashes.

## Retention

Every hour the service deletes idempotency keys older than 24 hours, sessions 7 days after they expired or were revoked,
grants 7 days after they expired, and events and audit rows older than the retention settings.

## Backup and restore

```bash
pg_dump --format=custom --file=dibyt-cloud.dump "$DATABASE_URL"
pg_restore --clean --dbname="$DATABASE_URL" dibyt-cloud.dump
```

The database holds only metadata and hashes of secrets. Still, keep backups private: they contain
email addresses and device names.

## Migrations

Migrations are numbered SQL files in `apps/cloud/migrations/`. Each one runs once inside a
transaction, and its checksum is stored. The service refuses to start if a migration file changed
after it was applied. To change the schema, add a new file. Do not edit an old one.

## Tests

```bash
cd apps/cloud
npm ci
npm run typecheck
bash test/run-with-postgres.sh   # starts a temporary PostgreSQL container, runs the tests, removes it
```

Or set `TEST_DATABASE_URL` to a PostgreSQL user that may create databases and run `npm test`.
