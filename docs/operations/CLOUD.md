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
| `DATABASE_URL` | required | PostgreSQL connection string |
| `HOST` / `PORT` | `127.0.0.1` / `8080` | Listen address |
| `ALLOWED_ORIGINS` | empty | Comma-separated browser origins allowed by CORS. Requests from any other origin get 403 |
| `TRUST_PROXY` | off | Set to `1` only behind your own proxy, so the client IP is read from `X-Forwarded-For` |
| `AUTH_RATE_LIMIT` | `20` | Login, register and refresh requests per IP per minute |
| `RATE_LIMIT` | `600` | Other requests per account or device per minute |
| `EVENT_RETENTION_DAYS` | `90` | Events older than this are deleted |
| `AUDIT_RETENTION_DAYS` | `365` | Audit rows older than this are deleted |

## API overview

All routes are under `/api/v1`. Errors use `{"error":{"code","message","request_id"}}`. Lists use
`{items, next_cursor}` with `?limit=1..200` (default 50) and `?cursor=`. Every `POST` accepts an
`Idempotency-Key` header; a repeat with the same key returns the first answer for 24 hours.

| Who calls | Routes |
|---|---|
| Anyone | `POST auth/register`, `auth/login`, `auth/refresh`; `GET /health` |
| Account (access token) | `auth/logout`, `me`, `devices` (create, list, get, rotate credentials, revoke), `collections` (list, get, unpublish, create share), `shares` (list, get, revoke), `transfers` (list, get), `transfers/:id/commands` (create, list), `commands/:id`, `events`, `audit` |
| Device (device credential) | `agent/heartbeat`, `agent/collections` (register or update metadata, unpublish), `agent/transfers` (report a versioned snapshot), `agent/events` (batch of up to 100), `agent/commands/poll` (long poll, up to 25 s), `agent/commands/:id/state` |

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
`dibyt config set source_token_file <file>`.

## Security and privacy

- Passwords are hashed with scrypt. Access tokens last 15 minutes; refresh tokens last 30 days and
  change on every use. If an old refresh token is used again, the whole session is revoked.
- Access tokens, refresh tokens, device credentials and share tokens are random values. Only their
  SHA-256 hashes are stored. Device credentials and share tokens are shown once.
- Security-relevant actions (logins, failed logins, device changes, publishes, shares) are written to
  the audit log, which each account can read for itself.
- Request bodies are limited to 64 KiB and unknown JSON fields are refused.

## Retention

Every hour the service deletes idempotency keys older than 24 hours, sessions 7 days after they expired or were revoked,
and events and audit rows older than the retention settings.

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
