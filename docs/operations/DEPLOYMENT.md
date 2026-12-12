# Deploying Dibyt

This guide covers release files, the cloud Compose stack, and how to run it day to day.
For local mode without a cloud see [LOCAL_MODE.md](LOCAL_MODE.md). For the cloud API and
its settings see [CLOUD.md](CLOUD.md).

## 1. What runs where

| Part | Where it runs | Holds |
|---|---|---|
| Agent (`dibyt`, `dibyt-server`) | On each publisher's and receiver's machine | The files, the local SQLite state, the TLS key |
| Self-hosted host (optional) | Your own always-on machine (`deploy/compose/self-hosted.yml`) | Same as an agent; keeps files available when laptops are off |
| Cloud: `db`, `cloud`, `web` | A server or VM you run (`docker-compose.yml`) | Accounts, devices, metadata, shares, events. **No file bytes** |

The agent is never deployed as a cloud service. File bytes go from agent to agent over
DFP/1 inside TLS 1.3; the cloud only hands out short-lived grants and the publisher's
certificate fingerprint.

**Choosing a host for the cloud.** Agents talk to the cloud with outbound HTTPS long polling
(up to 25 s per request, D-008), so **no WebSockets** are needed. Any host that runs
containers and allows requests of at least 60 s works. All lasting state is in PostgreSQL; the
cloud keeps nothing on disk and needs **no file storage**. Rate limits are kept in memory, so
run **one** `cloud` container (more instances would each count limits on their own).

## 2. Supported platforms and release files

| Platform | Status | Files |
|---|---|---|
| Linux x86_64, glibc 2.35+ (Ubuntu 22.04+, Debian 12+), OpenSSL 3 | Supported | `dibyt-<v>-linux-x86_64.tar.gz`, `dibyt_<v>_amd64.deb` |
| Docker, linux/amd64 | Supported | `dibyt-server`, `dibyt-cloud`, `dibyt-web` images (ghcr.io) |
| Windows | **Not supported yet.** CI cross-compiles it so it keeps building. Two gaps remain: no TLS (OpenSSL) in that build, and non-ASCII file names are not converted correctly | — |
| macOS | Not built or tested | — |

`scripts/package-linux.sh` makes the release files and `SHA256SUMS`. The same commit,
compiler and base image give the same bytes (CI builds twice and compares). On a tag, CI
also signs build provenance with Sigstore (no long-lived key).

Check a download before you install it:

```bash
sha256sum --check SHA256SUMS
gh attestation verify dibyt_0.1.0_amd64.deb --repo <owner>/dibyt   # needs the GitHub CLI
```

## 3. Install the agent (Linux)

```bash
sudo apt install ./dibyt_0.1.0_amd64.deb   # programs in /usr/bin, user "dibyt", unit file
dibyt --version
```

To run `dibyt-server` as a service (it serves folders published into its database):

```bash
sudo install -d -o dibyt -g dibyt -m 700 /var/lib/dibyt/data
head -c 32 /dev/urandom | base64 | sudo tee /etc/dibyt/tokens > /dev/null
sudo chown root:dibyt /etc/dibyt/tokens && sudo chmod 640 /etc/dibyt/tokens
sudo -u dibyt dibyt publish --path /srv/share --name team --db /var/lib/dibyt/data/state.db
sudo systemctl enable --now dibyt
journalctl -u dibyt | grep "TLS fingerprint"   # receivers pass it with --fingerprint
```

Settings are in `/etc/dibyt/dibyt.env` (kept on upgrade). The archive (`.tar.gz`) holds the
same files under `bin/` and `share/` and runs from any folder.

## 4. Deploy the cloud with Compose

```bash
git clone <repo> && cd dibyt && git checkout v0.1.0
install -d -m 700 deploy/compose/secrets
openssl rand -hex 32 > deploy/compose/secrets/postgres_password   # mode 644 inside a 700 folder
cat > .env <<'EOF'
DIBYT_WEB_PORT=8080
# Only needed for browser apps on another origin:
DIBYT_ALLOWED_ORIGINS=
EOF
docker compose up -d --build --wait
curl -s http://127.0.0.1:8080/health      # {"status":"ok","version":"0.1.0"}
```

What the stack does for you:

- **Separate containers**: `db` (PostgreSQL 16), `cloud` (API) and `web` (Nginx with the dashboard,
  sending `/api`, `/share` and `/health` to `cloud`). Only `web` has a port, on `127.0.0.1`.
- **Networks**: `db` is on an internal network with no way in or out from outside.
- **Secrets**: the database password is a Compose secret file (`/run/secrets/...`), never an
  environment variable or an image layer. The cloud reads it with `DATABASE_PASSWORD_FILE`.
- **Non-root, read-only**: `cloud` runs as uid 10001 and `web` as Nginx's unprivileged user. Both
  have read-only file systems and drop all Linux capabilities, with `no-new-privileges`.
- **Limits**: memory, CPU and process limits per container; logs rotate at 10 MB × 5 files.
- **Health checks**: `db` uses `pg_isready`, `cloud` uses `/health` (503 when the database does not
  answer), and `web` checks its own page. Each service starts only when the one it needs is healthy.
- **Persistent volume**: `db_data`. Nothing else needs to be kept.

The cloud checks all of its settings before it starts and lists every problem at once. To
check them without starting:

```bash
docker compose run --rm cloud node src/main.ts --check-config
```

## 5. DNS, TLS and the reverse proxy

1. Create an `A` (and `AAAA`) record, for example `dibyt.example.com`, pointing at the server.
2. Put a TLS proxy on ports 80/443 in front of `127.0.0.1:8080`. Caddy gets and renews the
   certificate by itself:

   ```
   dibyt.example.com {
       reverse_proxy 127.0.0.1:8080
       header Strict-Transport-Security "max-age=31536000"
   }
   ```

   With Nginx, use `proxy_pass http://127.0.0.1:8080;`,
   `proxy_set_header Host $http_host;`, `proxy_set_header X-Forwarded-For $remote_addr;` and
   `proxy_read_timeout 60s;` (agents wait up to 25 s per poll).
3. Agents link with `dibyt cloud link --url https://dibyt.example.com --device <dev_id>`.

The `web` container trusts `X-Forwarded-For` only from private addresses (your proxy on the
same host or network). Do not let untrusted machines on that private network reach port 8080:
they could pick their own address for rate limiting.

## 6. Firewall

| Machine | Inbound | Outbound |
|---|---|---|
| Cloud server | 443 (and 80 for certificate renewal). Nothing else; 8080 stays on loopback | Certificate authority (ACME) only |
| Agent that only downloads or publishes through the cloud | Nothing | 443 to the cloud |
| Publisher or self-hosted host that receivers reach | The data port (default 9080/TCP) from the receivers | 443 to the cloud |

Agents always open the connection to the cloud, so they work behind NAT. In v1 there is no relay: a
receiver needs a network path to the publisher's data port (same LAN, public address, port
forward or an always-on self-hosted host, D-009).

## 7. Migrations

The cloud applies `apps/cloud/migrations/NNN_*.sql` when it starts. Each one runs in its own
transaction, under a lock, so two starting containers never both apply it. Migrations only move
forward. An applied file that was changed later stops the start. To apply them on their own:

```bash
docker compose run --rm cloud node src/main.ts --migrate-only
```

## 8. Backups and restore

Back up the database regularly and keep copies on another machine:

```bash
docker compose exec -T db pg_dump -U dibyt -d dibyt -Fc > dibyt-$(date +%F).dump
```

Restore into an empty database before the cloud starts:

```bash
docker compose down -v                       # deletes the current database volume
docker compose up -d --wait db
docker compose exec -T db pg_restore -U dibyt -d dibyt --no-owner < dibyt-2026-12-12.dump
docker compose up -d --wait
```

For an agent or self-hosted host, keep its state folder: `~/.dibyt/` (or the `dibyt_data`
volume, or `/var/lib/dibyt`). It holds the database, tokens and the TLS key. Stop the server
before you copy it. If the TLS key is lost, a new one is made and receivers need the new
fingerprint.

## 9. Logs and monitoring

- `docker compose logs -f cloud web`; agent: `journalctl -u dibyt` or `docker logs dibyt-server`.
  Agents write JSON lines with tokens and secrets redacted.
- Watch `GET /health` from outside (HTTP 200 = the API and the database work) and
  `docker compose ps` (each service shows `healthy`).
- Watch free disk space for the `db_data` volume. Events and audit entries are deleted after
  `EVENT_RETENTION_DAYS` and `AUDIT_RETENTION_DAYS`.
- There is no metrics endpoint yet.

## 10. Upgrade and rollback

Upgrade:

1. Take a backup (section 8).
2. `git checkout v<new>` (or set `DIBYT_TAG=<new>` to use published images), then
   `docker compose up -d --build --wait`.
3. Check `docker compose logs cloud` for `applied migrations: ...` and check `/health`.
4. Agents: install the new `.deb` (`sudo apt install ./dibyt_<new>_amd64.deb`); the service
   restarts with `sudo systemctl restart dibyt`.

Rollback: migrations do not run backwards, so go back with the backup from step 1:
restore it (section 8), then start the previous version (`git checkout v<old>` or
`DIBYT_TAG=<old>`).

`tests/deploy/compose_test.sh` runs all of this with real containers: a clean install, the
dashboard and proxy, restart persistence, backup and restore, and an upgrade from an older
release followed by a rollback to it.
