# Dibyt — Move data. Recover by design.

[![License](https://img.shields.io/badge/license-Apache--2.0-blue.svg)](LICENSE)
[![C++ Standard](https://img.shields.io/badge/C%2B%2B-20-blue.svg)](CMakeLists.txt)
[![Status](https://img.shields.io/badge/status-release%20candidate-yellow.svg)](docs/RELEASE.md)

Dibyt is a local-first file distribution system written in C++20. A publisher's local Dibyt agent
scans, hashes, and serves a collection; recipients download it through their own agent with parallel
streams, checkpoints, resume, and SHA-256 verification. An optional cloud control plane manages
accounts, devices, share links, transfer history, and remote controls. It stores metadata only, never
file contents.

> **Status: 0.1.0 release candidate, Linux only.** The verdict and its evidence are in
> [docs/RELEASE.md](docs/RELEASE.md) (READY WITH LIMITATIONS). Networked transfer with resume and
> SHA-256 checks, TLS 1.3 with pinned certificates, the local HTTP API, the cloud control plane,
> share links, remote commands and the web dashboard are implemented and tested. Linux packages
> and Docker images are built in CI. Windows builds but is not supported yet; there is no relay, so
> a receiver needs a network path to the publisher. See the [Endgame Plan](docs/ENDGAME-PLAN.md)
> for the inventory and the [Decision Log](docs/decision.md) for product direction.

---

## What works today

| Feature | State |
|---|---|
| Collection scan with path sanitization and SHA-256 manifest | Implemented |
| Contract v1: IDs, transfer and command state machines, error codes ([spec](docs/architecture/CONTRACTS.md)) | Implemented in C++ and TypeScript, tested against `contracts/v1/contract.json` |
| Binary frame codec (24-byte header, CRC32, 16 MiB payload cap) and typed handshake/manifest/error payloads | Implemented |
| Staging with SHA-256 verification and atomic rename | Implemented |
| Local state in SQLite (transfers, tasks, checkpoints, leases) with migrations and crash recovery | Implemented |
| Parallel transfer engine | Implemented: remote download from `dibyt-server` over TCP (one authenticated session per worker) and local folder copy; every file SHA-256 verified before an atomic move |
| `dibyt-server` data plane: token handshake, manifest serving, file chunks for published files only, limits, timeouts, graceful shutdown | Implemented |
| Pause, resume, cancel, and recovery after a crash | Implemented: `dibyt pause/resume/cancel`; resume re-checks staged data block by block and downloads only what is missing or damaged |
| Local HTTP API (`apps/api`, served by `dibyt-server`) | Implemented: loopback only, bearer token, strict CORS and Host checks; status, collections, transfers, pause/cancel ([guide](docs/operations/LOCAL_MODE.md)) |
| Web dashboard (`apps/dashboard`) | Implemented: served by the cloud on its own origin. Devices with online state, collections (no publish or upload: that stays in the CLI), share links, transfers with pause/resume/cancel/retry that show pending until the agent confirms, activity and security log, and a local agent panel |
| Cloud control plane (`apps/cloud`) | Implemented: accounts, devices, collection metadata (totals only), shares, transfer history, events, audit ([guide](docs/operations/CLOUD.md)) |
| Agent cloud sync and remote commands | Implemented: `dibyt cloud link`; `dibyt-server` connects out over HTTPS (no inbound port), reports collections (totals only) and transfers, and runs pause/resume/cancel/retry sent from the website. Pending vs confirmed is shown honestly |
| Share links | Implemented: website share links (expiry, download limit, view-only, login required, revoke); `dibyt fetch --share` downloads straight from the publisher with a short-lived grant the publisher checks with the cloud; `--files` selects paths. The receiver pins the publisher's TLS certificate |
| Release packaging and deployment | Implemented: reproducible `.tar.gz` and `.deb` for Linux x86_64, Docker images and a Compose stack for the cloud ([guide](docs/operations/DEPLOYMENT.md)) |
| Browser-only downloads, relay, Windows and macOS | Not available in v1 (downloads go through the agent) |

## Repository layout

```text
apps/
  client/      dibyt CLI (publish, fetch, resume, share, cloud link, ...)
  server/      dibyt-server daemon (DFP/1 data plane)
  api/         local HTTP API: router and loopback listener (run inside dibyt-server)
  cloud/       cloud control plane (Node.js + PostgreSQL)
  dashboard/   React web dashboard
src/
  common/      shared C++ library: types, errors, contracts, logging, config
    manifest/  networking/  protocol/  security/  storage/  transfer/
  server/      data-plane server sessions and handshake
contracts/v1/  shared contract (C++ and TypeScript are tested against it)
tests/         common/, client/, server/, api/, e2e/, deploy/, packaging/, fuzz/
scripts/       packaging and version checks
benchmarks/  deploy/  docs/  legacy/cn-project/ (original course project)
```

## Build and test

Prerequisites: a C++20 compiler (GCC 12+ or Clang 14+), CMake 3.22+, Ninja or Make. The first
configure downloads the pinned SQLite amalgamation (see [STORAGE.md](docs/design/STORAGE.md)).

```bash
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DDIBYT_BUILD_TESTS=ON
cmake --build build
ctest --test-dir build --output-on-failure
./build/benchmark_runner      # local disk-to-disk benchmark, not network throughput
```

Dashboard:

```bash
npm --prefix apps/dashboard ci
npm --prefix apps/dashboard run lint
npm --prefix apps/dashboard run test
npm --prefix apps/dashboard run build
npm --prefix apps/dashboard run test:cloud   # builds, starts the real cloud + PostgreSQL (Docker), tests against it
```

To use the dashboard, start the cloud with `DASHBOARD_DIR=apps/dashboard/dist` and open the cloud's
address ([CLOUD.md](docs/operations/CLOUD.md)). For development, run the cloud and then
`DIBYT_CLOUD_URL=http://127.0.0.1:8080 npm --prefix apps/dashboard run dev` (port 3000).

## CLI

No cloud account is needed. Full guide: [docs/operations/LOCAL_MODE.md](docs/operations/LOCAL_MODE.md).

```bash
# Create the agent home (~/.dibyt, or $DIBYT_HOME, or --home <dir>): config, token, database
dibyt init
dibyt config show
dibyt config set data_bind 0.0.0.0          # serve other machines (open only the data port)

# Publish a local folder (local CLI only); a new version of the same collection with --collection
dibyt publish --path /path/to/data --name dataset_01 [--json]
dibyt publish --path /path/to/data --collection col_<ULID>
dibyt collections list
dibyt collections show col_<ULID>

# Serve: data plane on data_port, local HTTP API on 127.0.0.1:api_port (Ctrl+C stops)
dibyt-server
dibyt status                                  # agent home, counts, server and API reachability

# On another machine: download a collection, verifying every file's SHA-256
DIBYT_ACCESS_TOKEN=<token> dibyt fetch --collection col_<ULID> --host <server> --port 9080 \
    --dest /path/to/downloads --workers 4 [--overwrite] [--json]
# (or --token-file <file> instead of the environment variable)

# Download from a share link (no cloud account needed); --files picks some paths
dibyt fetch --share 'https://cloud.example.com/share#dsh_...' --cloud https://cloud.example.com \
    --dest /path/to/downloads [--files docs/,big.bin]

# Copy a local directory with parallel workers and SHA-256 verification
dibyt fetch --path /path/to/source --dest /path/to/downloads --workers 4 [--overwrite] [--json]

# Pause, resume or cancel a transfer (the ID is printed when fetch starts).
# Ctrl+C during fetch or resume also pauses. Exit code 5 = paused, 6 = canceled.
# --dest is only needed for transfers started from another agent home.
dibyt transfers list
dibyt status --transfer trf_...
dibyt pause  --transfer trf_...
dibyt resume --transfer trf_... [--token-file <file>] [--workers N]
dibyt retry  --transfer trf_...               # resume, for a failed transfer only
dibyt cancel --transfer trf_...
```

`fetch` never replaces an existing file unless `--overwrite` is given. Downloads use TLS 1.3. For a server
that is not on this machine, pass the fingerprint that `dibyt-server` prints at start:
`--fingerprint sha256:<64 hex digits>` (share links carry it for you). A paused, failed or killed download continues with
`dibyt resume`: staged bytes are kept only if their block hashes still match. `cancel` deletes partial
files but keeps files that already finished. Share links: `dibyt fetch --share` (see the
[Endgame Plan](docs/ENDGAME-PLAN.md)).

## Docker Compose

The cloud (PostgreSQL, the cloud API and the web front end with the dashboard):

```bash
install -d -m 700 deploy/compose/secrets
openssl rand -hex 32 > deploy/compose/secrets/postgres_password   # git-ignored
docker compose up -d --build --wait                               # http://127.0.0.1:8080
```

An always-on self-hosted host (`dibyt-server`, the DFP/1 data plane on `127.0.0.1:9080`):

```bash
printf '%s\n' "<a token of 16+ characters>" > deploy/compose/tokens   # git-ignored
docker compose -f deploy/compose/self-hosted.yml up -d --build
```

TLS, DNS, firewall, backups, upgrades and the Linux packages are covered in
[docs/operations/DEPLOYMENT.md](docs/operations/DEPLOYMENT.md).

## Server

```bash
# Tokens: one per line, at least 16 characters. Or set DIBYT_ACCESS_TOKEN for a single token.
dibyt-server --db ~/.dibyt/state.db --token-file ~/.dibyt/tokens [--bind 127.0.0.1] [--port 9080] [--max-connections 16]
```

The server listens on loopback by default, refuses to start without a token, and stops cleanly on
SIGINT/SIGTERM. Environment equivalents: `DIBYT_DATA_BIND_ADDRESS`, `DIBYT_DATA_PORT`, `DIBYT_DB_PATH`,
`DIBYT_TOKEN_FILE`. Every connection uses TLS 1.3: on first start the server creates a key and a
self-signed certificate (`<home>/tls/`, or `tls/` next to `--db`) and prints its fingerprint. Builds
without OpenSSL 3 can only listen on loopback. Clients handshake and request manifests as described in
[PROTOCOL.md](docs/protocol/PROTOCOL.md).

## Architecture

- **Control plane** (HTTP/JSON): accounts, devices, collection and transfer metadata, commands, and
  activity. Website commands stay *pending* until the relevant agent acknowledges them.
- **Data plane** (Dibyt TCP framing protocol): file bytes, preferably directly between authorized
  devices. Only manifest-backed, authorized collection files are served.
- **Local agent** (C++): scanning, hashing, transfer, verification, checkpoints, recovery, and
  execution of authorized commands. Self-hosted use works without a cloud account.

Details: [Architecture](docs/architecture/ARCHITECTURE.md),
[Protocol](docs/protocol/PROTOCOL.md), [Decision Log](docs/decision.md).

## Documentation

- [Endgame Plan](docs/ENDGAME-PLAN.md): verified status
- [Decision Log](docs/decision.md): product direction and technical decisions
- [Architecture](docs/architecture/ARCHITECTURE.md) and [Contracts v1](docs/architecture/CONTRACTS.md)
- [Protocol](docs/protocol/PROTOCOL.md)
- [Local state storage](docs/design/STORAGE.md)
- [Threat Model](docs/security/THREAT_MODEL.md)
- [Deployment](docs/operations/DEPLOYMENT.md), [Cloud](docs/operations/CLOUD.md), [Local mode](docs/operations/LOCAL_MODE.md)
- [Validation and performance](docs/operations/VALIDATION.md), [Release readiness](docs/RELEASE.md)
- Academic predecessor: [legacy/cn-project](legacy/cn-project/README.md)

## License

- Dibyt source code and documentation are released under the **Apache License, Version 2.0**. See
  [LICENSE](LICENSE) and [NOTICE](NOTICE).
- Historical coursework in `legacy/cn-project/` is preserved for academic attribution. See
  [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
