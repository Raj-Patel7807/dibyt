<p align="center">
  <img src="docs/images/logo.svg" width="64" height="64" alt="Dibyt logo">
</p>

<h1 align="center">Dibyt</h1>

<p align="center"><b>Move data. Recover by design.</b><br>
Send folders directly from one computer to another, with downloads that continue where they stopped.</p>

<p align="center">
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-Apache--2.0-blue.svg" alt="License: Apache-2.0"></a>
  <img src="https://img.shields.io/badge/C%2B%2B-20-blue.svg" alt="C++20">
  <img src="https://img.shields.io/badge/platform-Linux%20x86__64-lightgrey.svg" alt="Platform: Linux x86_64">
  <a href="docs/RELEASE.md"><img src="https://img.shields.io/badge/release-0.1.0%20candidate-yellow.svg" alt="Release 0.1.0 candidate"></a>
</p>

<p align="center">
  <img src="docs/images/dashboard-transfer.png" width="860" alt="A running transfer in the Dibyt dashboard: checked blocks in teal, stored blocks in amber, missing blocks in grey, with speed and controls">
</p>

## Contents

[Overview](#overview) · [Features](#features) · [Screenshots](#screenshots) · [Tech stack](#technology-stack) ·
[Architecture](#system-architecture) · [Project structure](#project-structure) · [Getting started](#getting-started) ·
[Configuration](#configuration) · [How it works](#how-it-works) · [API](#api) · [Testing](#testing-and-benchmarks) ·
[Docker](#docker-and-deployment) · [Limitations](#limitations-and-project-status) · [Roadmap](#roadmap) · [License](#license-and-acknowledgements)

## Overview

Dibyt moves folders of files from one machine to another, reliably. A **publisher** runs the Dibyt
agent next to the files. A **receiver** downloads them with their own agent over an encrypted TCP
connection. The download uses several parallel workers, survives crashes and network drops, and
checks every file with SHA-256 before it appears in the destination.

**The problem it solves.** Copying large data sets between machines with `scp` or a browser
download is fragile. When the connection drops, you often start again. Nothing tells you the files
arrived intact, and sharing access means handing out SSH accounts. Dibyt keeps durable progress,
resumes from the last verified block, verifies every file, and shares access with scoped,
revocable links.

**Why it was built.** Dibyt grew out of a Computer Networks course project
([legacy/cn-project](legacy/cn-project/README.md)). It turns the ideas from that course into a
working product:
- a binary protocol over TCP;
- chunked transfers;
- parallelism;
- crash recovery;
- integrity checks;
- transport security.

**Who it is for.** Developers and small teams who move data sets, build outputs or media between
their own machines, or to people they share with, and who want to keep the files on their own
hardware.

Dibyt has two optional halves:

| Part | What it does | Needed for |
|---|---|---|
| **Agent** (C++: `dibyt`, `dibyt-server`) | Publishes folders, serves them, downloads, verifies, resumes | Everything. Works fully on its own (local / self-hosted mode) |
| **Cloud** (Node.js + PostgreSQL) and **dashboard** (React) | Accounts, devices, share links, transfer history, remote pause/resume | Sharing with people and controlling agents from a browser. Stores metadata only, **never file bytes** |

## Features

### Implemented and tested

| Feature | What you can do |
|---|---|
| **Publish** | `dibyt publish` scans a folder, hashes every file (SHA-256) and records an immutable manifest version in a local SQLite database. Unsafe paths are rejected |
| **Serve** | `dibyt-server` serves published collections over DFP/1, Dibyt's binary protocol, on TCP. It serves only files listed in a manifest, inside a filesystem jail, with bounded connections and timeouts |
| **Encrypted transfer** | Every data connection uses TLS 1.3. Each agent has its own certificate; receivers pin its SHA-256 fingerprint, and the access token is sent only after the pin matches |
| **Parallel download** | `dibyt fetch` downloads with up to 32 workers, scheduled by file size (largest first), one TCP/TLS session per worker |
| **Integrity** | Every file is checked against its manifest SHA-256 before an atomic rename into place. Existing files are never replaced unless you pass `--overwrite` |
| **Resume and recovery** | Progress is checkpointed (fsync, then SQLite). After a crash, Ctrl+C, network loss or a killed server, `dibyt resume` re-checks the staged blocks and downloads only what is missing or damaged |
| **Pause / resume / cancel / retry** | From the CLI, the local HTTP API, or the website (website commands are shown as *pending* until the agent confirms) |
| **Local HTTP API** | Loopback-only JSON API inside `dibyt-server`: status, collections, transfers, pause, cancel |
| **Cloud control plane** | Accounts, devices with online status, collection metadata (totals only), share links, transfer history, activity and audit log |
| **Share links** | Expiry, download limit, view-only, login required, revoke. Receivers need no account: `dibyt fetch --share <link>` downloads **directly from the publisher**, never through the cloud |
| **Web dashboard** | Product page, overview, devices, collections, share links, activity log and settings. Transfers show live progress block by block (checked, stored, missing), measured speed, time left and controls. Works on phones, with a keyboard, and in light and dark themes |
| **Packaging** | Reproducible Linux `.tar.gz` and `.deb`, Docker images, and a Compose stack for the cloud |

### Partial

- **Platforms:** Linux x86_64 is supported. Windows compiles (CI cross-build) but is not supported yet: that build has no TLS, and non-ASCII file names are converted wrongly.
- **Speed on slow links:** each worker keeps one 1 MiB chunk in flight, so throughput drops on high-latency links ([measurements](docs/operations/VALIDATION.md#6-measured-performance)).

### Not available

- A relay or NAT traversal. The receiver needs a network path to the publisher (same LAN, a public address, a port forward, or an always-on self-hosted host).
- Browser-only downloads. Downloads always go through the agent.
- Uploading or publishing from the website. Publishing happens only through the local CLI.

## Screenshots

Real captures of the dashboard served by the cloud, with two linked agents and sample files. The running
download was slowed to 1.5 MB/s so that it could be captured.

| Overview | Collection and its share links |
|---|---|
| ![Overview with a running, a paused and a completed transfer](docs/images/dashboard-overview.png) | ![A collection with a share link, versions and details](docs/images/dashboard-collection.png) |
| **Product page** | **Sign in** |
| ![Product page shown to visitors](docs/images/landing.png) | ![Sign in page](docs/images/dashboard-sign-in.png) |

There is no public live demo.

## Technology stack

| Area | Technology | Role |
|---|---|---|
| Agent | C++20, CMake 3.22+, GCC 12 / Clang 14 | `dibyt` CLI and `dibyt-server` daemon; warnings as errors |
| Networking | POSIX/Winsock TCP, OpenSSL 3 (TLS 1.3) | DFP/1 data plane, HTTPS to the cloud |
| Protocol | DFP/1: 24-byte header, CRC32, 16 MiB payload cap | Handshake, manifest, chunk requests ([PROTOCOL.md](docs/protocol/PROTOCOL.md)) |
| Agent storage | SQLite (pinned, hash-verified via CMake FetchContent) | Collections, manifests, transfers, checkpoints, leases |
| JSON | nlohmann/json (pinned) | Parsing cloud replies |
| Cloud | Node.js 24 + TypeScript (`node:http`, no framework), `pg` | Accounts, devices, shares, commands, events |
| Cloud database | PostgreSQL 16 | Metadata only; plain SQL migrations |
| Dashboard | React 19, React Router, Vite | Web interface, served on the cloud's origin with a strict CSP |
| Packaging | Docker, Docker Compose, Nginx (unprivileged), `.deb` | Images, cloud stack, Linux packages |
| Testing | CTest, Node test runner, Vitest, libFuzzer, ASan/UBSan, cppcheck | Unit, integration, end-to-end, fuzzing, static analysis |
| CI | GitHub Actions | Build, test, lint, sanitizers, fuzzing, packaging, Compose test, release |

## System architecture

```mermaid
flowchart LR
    subgraph Publisher machine
        CLI1[dibyt CLI] -->|publish| DB1[(SQLite state)]
        SRV[dibyt-server] --- DB1
        SRV --- API[Local HTTP API<br/>127.0.0.1:9081]
        FS1[/Published files/] --- SRV
    end
    subgraph Receiver machine
        CLI2[dibyt fetch / resume] --- DB2[(SQLite state)]
        CLI2 --> STG[/Staging, verify, rename/]
    end
    subgraph Cloud optional
        WEB[Dashboard] --> CLOUD[Cloud API]
        CLOUD --- PG[(PostgreSQL)]
    end
    CLI2 == "DFP/1 inside TLS 1.3<br/>file bytes" ==> SRV
    SRV -. "HTTPS long polling<br/>metadata, commands" .-> CLOUD
    CLI2 -. "redeem share link" .-> CLOUD
```

- **Data plane:** file bytes move only from agent to agent over DFP/1 inside TLS 1.3.
- **Control plane:** agents always open the connection to the cloud (HTTPS long polling), so they work behind NAT with no inbound port. The cloud only ever sees metadata and commands.
- **Local API:** loopback only, for scripts and local tools. Every request needs a bearer token.

Details: [ARCHITECTURE.md](docs/architecture/ARCHITECTURE.md), [CONTRACTS.md](docs/architecture/CONTRACTS.md), [PROTOCOL.md](docs/protocol/PROTOCOL.md).

## Project structure

```text
apps/
  client/       dibyt CLI: argument parsing and commands
  server/       dibyt-server entry point (data plane, local API, cloud sync)
  api/          local HTTP API: router and loopback listener
  cloud/        cloud control plane (Node.js + TypeScript) and SQL migrations
  dashboard/    React web dashboard
src/
  common/       shared C++ library
    manifest/     folder scanning, path rules, SHA-256 manifests
    networking/   TCP, TLS, HTTP client
    protocol/     DFP/1 frame codec and messages
    security/     token auth and filesystem jail
    storage/      SQLite database and migrations
    transfer/     engine, scheduler, checkpoints, staging, resume
  server/       data-plane sessions and handshake
contracts/v1/   shared contract (IDs, state machines, error codes)
tests/          C++ unit/integration tests, e2e scripts, fuzzing, packaging and deploy tests
benchmarks/     local disk-to-disk benchmark
deploy/         Docker files, Nginx config, Compose files, systemd unit
scripts/        Linux packaging and version check
docs/           architecture, protocol, operations, security, decisions
legacy/cn-project/  the original Computer Networks course project (kept unchanged)
```

## Getting started

### Prerequisites

- Linux x86_64 with GCC 12+ (or Clang 14+), CMake 3.22+ and Ninja.
- OpenSSL 3 development files (`libssl-dev`). Without them, transfers work on loopback only.
- Optional: Node.js 22.18+ (24 recommended) and Docker, for the cloud and the dashboard.
- The first CMake configure downloads SQLite and nlohmann/json, pinned and hash-checked.

### Build and test

```bash
git clone https://github.com/Raj-Patel7807/dibyt.git && cd dibyt
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

The programs are `build/dibyt` and `build/dibyt-server`. On Debian or Ubuntu you can instead
install a release package: `sudo apt install ./dibyt_0.1.0_amd64.deb`.

### Share a folder between two machines (no cloud)

On the **publisher**:

```bash
dibyt init                                   # agent home (~/.dibyt): config, access token, database
dibyt config set data_bind 0.0.0.0           # let other machines connect (open port 9080/TCP)
dibyt publish --path ~/datasets/run-42 --name run-42
dibyt-server                                 # prints "TLS fingerprint sha256:..." and the collection is served
```

On the **receiver** (token and fingerprint come from the publisher):

```bash
DIBYT_ACCESS_TOKEN=<token> dibyt fetch --collection col_<ID> --host <publisher-ip> --port 9080 \
    --fingerprint sha256:<fingerprint> --dest ~/downloads/run-42 --workers 4
```

Stop it at any time with Ctrl+C, then continue:

```bash
dibyt transfers list
dibyt resume --transfer trf_<ID>             # only missing or damaged blocks are downloaded
dibyt cancel --transfer trf_<ID>             # or give up and delete partial files
```

Run `dibyt help <command>` for every option. Full guide: [LOCAL_MODE.md](docs/operations/LOCAL_MODE.md).

### Run the cloud and the dashboard

```bash
npm --prefix apps/cloud ci
npm --prefix apps/dashboard ci && npm --prefix apps/dashboard run build
DATABASE_URL=postgres://user:pass@127.0.0.1:5432/dibyt DASHBOARD_DIR=apps/dashboard/dist \
    npm --prefix apps/cloud start            # http://127.0.0.1:8080
```

Then, in the dashboard:

1. Create an account.
2. Add a device.
3. Link the agent: `dibyt cloud link --url <cloud-url> --device dev_<ID>`.
4. Create share links for its collections.

Receivers download with `dibyt fetch --share '<link>' --cloud <cloud-url> --dest <dir>`.

For dashboard development with hot reload, run the cloud and then
`DIBYT_CLOUD_URL=http://127.0.0.1:8080 npm --prefix apps/dashboard run dev` (port 3000).

### With Docker

See [Docker and deployment](#docker-and-deployment).

## Configuration

| Where | Setting | Default | Meaning |
|---|---|---|---|
| Agent config (`dibyt config set`) | `data_bind`, `data_port` | `127.0.0.1`, `9080` | Data-plane address and port |
| | `api_port` | `9081` | Local HTTP API (always on 127.0.0.1) |
| | `advertise_endpoint` | empty | `host:port` that share receivers should connect to |
| | `api_origins` | `http://127.0.0.1:3000,...` | Browser pages allowed to call the local API |
| | `source_token_file` | empty | Token used when the website resumes a download from a server |
| `dibyt-server` environment | `DIBYT_DATA_BIND_ADDRESS`, `DIBYT_DATA_PORT`, `DIBYT_DB_PATH`, `DIBYT_TOKEN_FILE` | | Same settings for service and container use ([example](deploy/compose/config/dibyt.env)) |
| `dibyt fetch` | `DIBYT_ACCESS_TOKEN` or `--token-file` | | Token for a self-hosted server |
| Cloud environment | `DATABASE_URL` / `DATABASE_URL_FILE`, `DATABASE_PASSWORD_FILE` | required | PostgreSQL connection; secrets can come from files |
| | `HOST`, `PORT` | `127.0.0.1`, `8080` | Listen address |
| | `TRUST_PROXY`, `ALLOWED_ORIGINS` | off, empty | Proxy and CORS settings |
| | `DASHBOARD_DIR` | empty | Serve the built dashboard on the same origin |
| Dashboard (dev only) | `DIBYT_CLOUD_URL` | `http://127.0.0.1:8080` | Where the Vite dev server forwards `/api` |

The cloud checks every setting at start and lists all problems at once
(`node src/main.ts --check-config` checks them without starting). Full lists:
[LOCAL_MODE.md](docs/operations/LOCAL_MODE.md) and [CLOUD.md](docs/operations/CLOUD.md).

## How it works

1. **Publish.** `dibyt publish` walks the folder and rejects absolute paths, `..`, and names that
   are unsafe on any platform. It hashes every file with SHA-256 and stores the manifest as an
   immutable version in SQLite. Publishing again with `--collection` adds a new version.
2. **Serve.** `dibyt-server` makes its TLS key and certificate on first start and prints the
   fingerprint. It listens for DFP/1 connections; each session must authenticate with a token or
   a share grant inside TLS within a time limit.
3. **Connect and check the manifest.** The receiver opens TLS, compares the certificate
   fingerprint with its pin (constant-time), and only then sends its token. It asks for the
   manifest and checks it as untrusted input: paths, sizes and totals.
4. **Plan the work.** The receiver records the transfer and one task per file in its SQLite
   database. A lease scheduler gives files to workers, largest first. Fencing tokens stop a
   worker that lost its lease from writing.
5. **Download chunks.** Each worker has its own TLS session and requests 1 MiB chunks of
   manifest files only. The server re-checks size and modification time and refuses the last
   chunk if the file changed since publishing.
6. **Make progress durable.** Data goes to a staging file in `.dibyt-staging/`. Each checkpoint
   is fsynced first and then recorded with the SHA-256 of its block, so an offset never points
   to unsynced data.
7. **Verify and finalize.** When a file is complete, its SHA-256 must match the manifest. Then it
   is moved into place with an atomic rename, checked again against the filesystem jail. A
   finished file is never left half-written.
8. **Resume.** After a crash or pause, the staged blocks are hashed again. Dibyt keeps the
   verified prefix and downloads the rest. Network errors are retried with exponential backoff.
9. **Cloud and dashboard (optional).**
   - `dibyt-server` long-polls the cloud and reports collection totals and transfer snapshots.
   - It runs pause/resume/cancel/retry commands from the website and acknowledges them, and the
     dashboard shows *pending* until then.
   - A share link is redeemed for a short-lived grant. The publisher checks that grant live with
     the cloud before it serves anything.

## API

### Local HTTP API (inside `dibyt-server`)

Listens on `127.0.0.1:9081` only. Every `/api/v1` request needs `Authorization: Bearer <agent token>`.
Browser calls are allowed only from `api_origins`; the `Host` header is checked too.

| Method and path | Purpose |
|---|---|
| `GET /health` | Liveness, product and version (no token) |
| `GET /api/v1/status` | Agent status: version, ports, counts |
| `GET /api/v1/collections` · `GET /api/v1/collections/{id}` | Published collections and one collection's manifest summary |
| `GET /api/v1/transfers` · `GET /api/v1/transfers/{id}` | Transfers (paginated) and one transfer's progress |
| `POST /api/v1/transfers/{id}/pause` · `POST /api/v1/transfers/{id}/cancel` | Pause or cancel a transfer run by this agent |

Errors use one JSON envelope (`{"error": {"code", "message", "request_id"}}`). Resume and retry
are CLI-only, because they run the download in the calling process.

### Cloud API

`/api/v1` on the cloud covers:
- auth (register, login, refresh, logout);
- devices and credentials;
- the agent endpoints (heartbeat, collections, transfers, events, commands, grant checks);
- shares, plus the public share lookup and redeem;
- transfers, commands, activity and audit.

The full table is in [CLOUD.md](docs/operations/CLOUD.md#api-overview). `GET /health` returns
`{"status":"ok","version":"0.1.0"}`, or 503 when the database does not answer.

## Testing and benchmarks

```bash
ctest --test-dir build --output-on-failure            # 29 C++ tests incl. real two-process e2e
npm --prefix apps/cloud test                          # needs TEST_DATABASE_URL (PostgreSQL)
bash apps/cloud/test/run-with-postgres.sh             # same, with a throwaway PostgreSQL container
npm --prefix apps/dashboard run lint && npm --prefix apps/dashboard run test
npm --prefix apps/dashboard run build
./build/benchmark_runner                              # local disk-to-disk benchmark
bash tests/e2e/validate_perf.sh build/dibyt build/dibyt-server   # throughput, CPU, memory, faults
```

Important integration tests:

| Test | What it covers |
|---|---|
| `test_two_process_transfer` | Two separate processes over TCP; every file compared by SHA-256 |
| `test_crash_resume` | Receiver and sender killed with SIGKILL, Ctrl+C, cancel, disk full |
| `test_cloud_sync_e2e` | Real agent + cloud + PostgreSQL: website resume, share links, revoke (needs `DIBYT_CLOUD_E2E_DATABASE_URL`) |
| `test_protocol_fuzz`, `fuzz_protocol` | Fuzzing of every DFP/1 decoder |
| `tests/deploy/compose_test.sh` | Compose install, backup/restore, upgrade and rollback |

Measured on one machine over loopback with TLS (Release build, 12-CPU WSL2 container):
- **512 MiB file:** 38 MiB/s;
- **5000 small files:** about 87 files/s;
- **20 ms delay with 1 % loss:** 2.6 MiB/s.

Memory stayed around 12–22 MiB. Environment and method: [VALIDATION.md](docs/operations/VALIDATION.md).
These are not comparisons with other tools.

## Docker and deployment

| What | Command | Services and ports |
|---|---|---|
| Cloud stack | `install -d -m 700 deploy/compose/secrets && openssl rand -hex 32 > deploy/compose/secrets/postgres_password && docker compose up -d --build --wait` | `db` (PostgreSQL, internal network), `cloud` (API), `web` (Nginx + dashboard) on `127.0.0.1:8080`; volume `db_data` |
| Self-hosted host | `printf '%s\n' "<token of 16+ chars>" > deploy/compose/tokens && docker compose -f deploy/compose/self-hosted.yml up -d --build` | `dibyt-server` on `127.0.0.1:9080`; volume `dibyt_data`; folders from `deploy/compose/files` (read-only) |

The containers:
- run as non-root users with read-only file systems and no Linux capabilities;
- have memory, CPU and process limits;
- have health checks;
- receive the database password as a secret file.

Put a TLS proxy (for example Caddy) in front of the web port. [DEPLOYMENT.md](docs/operations/DEPLOYMENT.md)
covers:
- DNS and TLS;
- the firewall;
- backups and restore;
- migrations;
- logs and monitoring;
- upgrade and rollback.

Nothing is deployed publicly. The Compose stack, packages and images were tested locally.

## Limitations and project status

**Status:** 0.1.0 release candidate. The verdict is **READY WITH LIMITATIONS** for Linux x86_64;
the evidence is in [RELEASE.md](docs/RELEASE.md).

- Linux x86_64 only. Windows builds but is not supported; macOS is not built.
- No relay: receivers need a network path to the publisher.
- Not tuned for high-latency links (one chunk in flight per worker).
- One cloud instance: rate limits live in memory.
- The cloud speaks HTTP; TLS comes from a reverse proxy.
- **Security residual risks** ([THREAT_MODEL.md §4](docs/security/THREAT_MODEL.md)):
  - A symlink-swap race on the publisher, which needs write access to the published folder.
  - A local token can read every collection on its agent.
- **Not yet done:**
  - no transfer between two physical machines;
  - no low-memory or permission-denied tests.

## Roadmap

1. Pipeline several chunks per worker, to use the bandwidth of high-latency links.
2. Windows support: OpenSSL in the Windows build and UTF-8-correct paths.
3. Open files with `openat`/`O_NOFOLLOW` on the publisher, to close the symlink-swap race.
4. Per-collection access tokens for self-hosted servers.
5. A metrics endpoint for monitoring.

## Documentation

| Document | Contents |
|---|---|
| [ARCHITECTURE.md](docs/architecture/ARCHITECTURE.md), [CONTRACTS.md](docs/architecture/CONTRACTS.md) | Components, data flow, shared contract |
| [PROTOCOL.md](docs/protocol/PROTOCOL.md) | DFP/1 wire format and message types |
| [STORAGE.md](docs/design/STORAGE.md) | Local SQLite schema and durability rules |
| [LOCAL_MODE.md](docs/operations/LOCAL_MODE.md), [CLOUD.md](docs/operations/CLOUD.md), [DEPLOYMENT.md](docs/operations/DEPLOYMENT.md) | Running the agent, the cloud, and production deployment |
| [VALIDATION.md](docs/operations/VALIDATION.md) | Test matrix and measured performance |
| [THREAT_MODEL.md](docs/security/THREAT_MODEL.md), [SECURITY.md](SECURITY.md) | Threats, mitigations, reporting |
| [decision.md](docs/decision.md), [ENDGAME-PLAN.md](docs/ENDGAME-PLAN.md), [RELEASE.md](docs/RELEASE.md) | Decisions, verified status, release readiness |
| [CONTRIBUTING.md](CONTRIBUTING.md), [CHANGELOG.md](CHANGELOG.md) | How to contribute, change history |

## License and acknowledgements

Dibyt is licensed under the [Apache License 2.0](LICENSE); see [NOTICE](NOTICE).
Third-party components (SQLite, public domain; nlohmann/json, MIT; OpenSSL, Apache-2.0; the Archivo
font, OFL-1.1; and the npm packages of the cloud and dashboard) are listed in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
Dibyt started as a Computer Networks course project, preserved in [legacy/cn-project](legacy/cn-project/README.md).
