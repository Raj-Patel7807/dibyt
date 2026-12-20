# Changelog — Dibyt

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.0.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

---

## [Unreleased]

### Product interface
- New visual identity: a logo made of data blocks, one colour system for light and dark, and the Archivo font, self-hosted.
- The dashboard is redesigned: side navigation, a block map that shows checked, stored and missing data, measured speed and time left, guided setup, a publish command builder, and tables that become cards on phones.
- Visitors see a product page at `/`. The share page uses the same design.

### Fixed
- Agent: the connect timeout is now respected instead of waiting for the operating system.
- Agent: more workers than the server allows no longer use up retries and fail the transfer.
- Agent: a transfer that stopped while verifying, or just after a file was moved into place, can be resumed.
- Agent: collections with more than 10,000 files can be downloaded (up to the manifest limit of 100,000), and large transfers start without a quadratic restore.
- Agent: `dibyt fetch --json` escapes the destination path.
- Server: the handshake time limit covers the whole handshake, so a client that sends one byte at a time cannot hold a connection.
- Cloud sync: progress of a large file is visible before the file is complete (`bytes_durable`, cloud migration 005), and a resume interrupted by a restart is reported as failed.
- Cloud: an unknown command type such as `constructor` answers 400 instead of 500.
- Dashboard: the transfers page crashed when an agent did not report the source device; the session ended after signing out and in again; "load more" lost rows; names were missing on accounts with more than 50 items; the "Outgoing" tab was always empty.
- Default image names and package links point to the right GitHub owner.

### Release gate (Phase 14)
- `docs/RELEASE.md`: verdict READY WITH LIMITATIONS for 0.1.0 on Linux x86_64, with the gate evidence, supported platforms, limitations, release checklist, rollback, release notes and troubleshooting.
- Stale claims removed from the README, architecture overview, plan and build comments (release packaging, agent-cloud sync, share-link downloads and the retry helpers are all implemented).

### Validation (Phase 13)
- `tests/e2e/validate_perf.sh`: large file, 5000 small files, edge-case trees, network delay and loss, and a source changed after publishing, all checked by SHA-256, with throughput, CPU and memory. Results and the full test matrix: `docs/operations/VALIDATION.md`.

### Packaging and deployment (Phase 12)
- One version source (`project(VERSION)` in CMakeLists.txt); dev builds report `-dev`. `scripts/check-version.sh` keeps the cloud, dashboard and release tag equal.
- Linux release files from `scripts/package-linux.sh`: `dibyt-<v>-linux-x86_64.tar.gz`, `dibyt_<v>_amd64.deb` (service user, systemd unit, `/etc/dibyt/dibyt.env`) and `SHA256SUMS`. Builds are reproducible. Tagged releases get Sigstore build-provenance attestations and images on ghcr.io.
- Cloud Compose stack (`docker-compose.yml`): `db`, `cloud` and `web` (Nginx with the dashboard, proxying the API) in separate containers. Non-root, read-only file systems, no capabilities, limits, health checks, a persistent volume and the database password as a secret file. The self-hosted host moved to `deploy/compose/self-hosted.yml`.
- The cloud checks all settings at start (`--check-config`), reads `DATABASE_URL_FILE` / `DATABASE_PASSWORD_FILE`, and `/health` reports 503 without the database.
- CI: lint (shellcheck, actionlint, Compose files, versions), Windows MinGW build check, packaging with a reproducibility check and clean installs on Ubuntu 22.04 and Debian 12, and a Compose test (install, restart, backup/restore, upgrade from an older release and rollback). The secrets audit could never fail before (`! cmd` skips errexit); fixed.
- Fixed: builds without OpenSSL stopped on an unused function; the free-space check accepted a missing folder on Windows.
- Guide: `docs/operations/DEPLOYMENT.md` (DNS/TLS, reverse proxy, firewall, migrations, backups, logs, monitoring, upgrade and rollback).

### Security
- Data-plane encryption (Phase 11): every DFP/1 connection runs inside TLS 1.3 (OpenSSL 3). Each agent creates a P-256 key and a self-signed certificate on first start (`<home>/tls/`, owner-only key) and prints its fingerprint. Receivers pin it: `dibyt fetch --fingerprint` for self-hosted servers (not needed on loopback), or the fingerprint the cloud returns with a share grant. Tokens and grants are sent only after the pin matches. No plain-text mode; builds without OpenSSL 3 work on loopback only. Transfers store their pin (schema v3) for resume.
- Cloud: agents report `data_fingerprint`; redeem returns `source_fingerprint` and refuses a publisher without one. The client address behind a proxy is the last `X-Forwarded-For` entry (the first one let a client dodge login limits). Rate-limit memory is bounded without resetting open windows. Header (15 s) and request (30 s) timeouts.
- Receivers check free disk space before a transfer starts or resumes.
- DFP/1 fuzzing: `test_protocol_fuzz` (every ctest, also under ASan + UBSan) and a libFuzzer target `fuzz_protocol` (`-DDIBYT_BUILD_FUZZERS=ON`). CI adds ASan + UBSan, cppcheck, `npm audit` and the real-cloud end-to-end test.
- Dashboard dev tooling: vitest 5 and `npm audit fix` remove 14 advisories in dev and test dependencies.
- Threat model re-reviewed with findings and residual risks (`docs/security/THREAT_MODEL.md` §4).

### Added
- The dashboard's Devices page shows each device's data address and TLS fingerprint (with a copy button).
- Web dashboard (Phase 10): sign-in with token refresh; overview; devices (add with a one-time credential and link command, online state from heartbeats, revoke); collections with source availability, versions and unpublish; share links (expiry, download limit, view-only, login required, copy once, revoke); incoming and outgoing transfers with pause/resume/cancel/retry offered only for valid states, confirmed first, and shown as pending until the agent acknowledges; activity and security log; settings with the local agent panel. Loading, empty, error and offline states, mobile layout, keyboard and screen-reader basics. No publish or upload UI.
- The cloud serves the built dashboard from memory on its own origin (`DASHBOARD_DIR`) with a strict CSP. Tests: dashboard `api.test.ts`, `pages.test.tsx`, `cloud.it.test.ts` against the real cloud (`npm run test:cloud`), cloud `dashboard.test.ts`.
- Share links and recipient downloads (Phase 09): a static share page at `/share` (token in the URL fragment, strict CSP); public `shares/lookup` (name, totals, source status, link limits; no addresses or IDs) and `shares/redeem`, which gives a short-lived transfer grant. Shares have `scope` (`download`/`view`) and `require_login`. Revoke, unpublish, expiry and download limits end access.
- The publisher agent checks each grant live with the cloud (`agent/grants/verify`) and limits that session to the granted collection. `advertise_endpoint` tells the cloud where receivers can reach the agent.
- `dibyt fetch --share <link> --cloud <url> [--files a,dir/]`: downloads with no cloud account; the grant is saved for `dibyt resume`. Tests: cloud `shares.test.ts`, `test_share_access`, and a share section in `test_cloud_sync_e2e`.
- Agent cloud sync (Phase 08): `dibyt cloud link|status|unlink`; `dibyt-server` long-polls the cloud over outbound HTTPS (OpenSSL, certificate and host checks, loopback-only plain HTTP), with backoff and a stop on a revoked credential. Collections are reported as totals only; transfers as versioned snapshots; activity events with per-device sequence numbers, queued while offline (bounded).
- Remote commands: `POST /transfers/:id/commands` (pause, resume, cancel, retry), long-poll delivery to the receiving device only, redelivery, expiry, acknowledgement and completion states, audit. The agent never runs a command twice and refuses expired, misaddressed or not-applicable ones. Resume/retry run inside `dibyt-server` (`source_token_file` for server downloads).
- Tests: `test_http_client` (URL rules, framing limits, TLS trust and host name), `test_cloud_sync` (fake cloud, real resume), cloud `commands.test.ts`, and `test_cloud_sync_e2e` (real agent, cloud and PostgreSQL).
- Cloud control plane (Phase 07, `apps/cloud`): Node.js/TypeScript service with PostgreSQL. Accounts with scrypt passwords, short access tokens and rotating refresh tokens (reuse revokes the session); devices with one-time credentials, rotation, revocation and online state; collection metadata (totals only, unknown fields refused); shares with hashed tokens; transfer reports with state checks; event batches with de-duplication; audit log; `Idempotency-Key`; per-IP and per-account rate limits; retention job.
- Cloud tests against a real PostgreSQL 16 (`test/run-with-postgres.sh` locally, `cloud` job in CI) and `docs/operations/CLOUD.md`.
- Local mode (Phase 06): `dibyt init`, `config show|set`, `collections list|show`, `transfers list|show`, `retry`, and a real `status` (home, counts, data port and API reachability). `publish` records into the agent home by default; `--dest` is optional for transfer commands started from the same home.
- Local HTTP API inside `dibyt-server` on `127.0.0.1` (`api_port`, default 9081): status, collections, transfers (paginated), pause/cancel; bearer auth, loopback `Host` check, exact-origin CORS, v1 error envelope, size limits.
- `docs/operations/LOCAL_MODE.md`: setup, ports, firewall, API, logs, backup and uninstall.
- Tests: `test_home`, `test_api` (router + real socket), `test_local_mode` (end to end with the real binaries).
- Pause, resume and cancel (Phase 05): `dibyt pause|resume|cancel --transfer <id> --dest <dir>`; Ctrl+C pauses a running fetch or resume. Exit codes 5 (paused) and 6 (canceled). Commands are idempotent and cancel wins over pause.
- Crash recovery: each checkpoint stores the SHA-256 of its block (schema v2, `task_blocks`). Resume re-hashes staged blocks, keeps the verified prefix and downloads only missing or damaged data. Remote resume refuses a collection that was published again (`source_mutated`).
- One process per transfer through an OS file lock; a second `resume` of a running transfer is refused.
- Scheduler `release_lease` returns a paused task to the queue without counting a retry.
- Tests: `test_pause_resume` (pause in-process and from another connection, corrupted block, cancel races, server restart, locked transfer, unwritable destination) and `test_crash_resume` (receiver and sender killed with SIGKILL, Ctrl+C, cancel, disk full).
- Remote transfer (Phase 04): `dibyt fetch --collection <id> --host --port` downloads a published collection from `dibyt-server` over DFP/1 with parallel workers, one authenticated session each. New `CHUNK_REQ` message; `DATA_CHUNK` carries file bytes (≤ 1 MiB, one request in flight per session).
- The server serves only files listed in a published manifest, opened through `FilesystemJail`, and refuses files that changed since publishing (size, modification time, and an in-order SHA-256 that withholds the last chunk on mismatch).
- Receivers validate the manifest (canonical paths, no staging folder, no case duplicates or file/folder clashes, SHA-256 format, totals) and verify every file's SHA-256 before moving it into place.
- Scheduler `renew_lease`: long files keep their lease, and a worker that lost its lease cannot publish the file.
- Tests: `test_remote_transfer` (loopback server + engine) and `test_two_process_transfer` (separate `dibyt-server` and `dibyt` processes).
- Data-plane server (`src/server`, `dibyt-server`): DFP/1 handshake with token auth and version check, manifest serving from SQLite, heartbeat, bounded concurrent sessions, handshake/idle timeouts, strictly increasing request IDs, graceful shutdown on SIGINT/SIGTERM. Loopback by default; refuses to start without an access token.
- Typed DFP/1 payloads (handshake, manifest, error) with strict decoders; stable numeric error codes including `unauthorized` and `rate_limited`.
- `dibyt publish --db <file> [--collection <id>]` records collections and versioned manifests for the server.
- Real SQLite persistence for collections, manifests, transfers, tasks, leases, and agent metadata: forward migrations, constraints, savepoint-capable transactions, online backup, integrity check (`docs/design/STORAGE.md`).
- Scheduler writes leases, fence generations, completions, and failures through to SQLite and can restore a session after restart.
- Checkpoints and finalization fsync data before recording progress or renaming.
- Contract v1 (`contracts/v1/contract.json`) with C++ (`dibyt/core/contracts.hpp`) and dashboard TypeScript implementations, cross-checked by tests: prefixed ULID identifiers, transfer and command state machines, wire error codes, RFC 3339 timestamps.
- `docs/architecture/CONTRACTS.md` and a rewritten v1 `ARCHITECTURE.md`: components, deployment modes, trust boundaries, and Mermaid diagrams.
- **Repository Documentation Foundation (Sprint 01):**
  - Canonical project documentation tree under `docs/` covering Product PRD, System Architecture, Checkpoint/Resume Semantics, Dynamic Task Scheduler, Cryptographic Integrity Finalization, Binary Protocol Specification (Draft), Development Standards, Testing Strategy, Threat Model, Proposed Deployment & Runbook, and 20-Sprint Roadmap.
  - Initial Architecture Decision Records: ADR-0001 (Modular Monolith), ADR-0002 (SQLite-First State Store), ADR-0003 (Control Plane / Data Plane Separation), ADR-0004 (Linux-First Support), and ADR-0005 (Immutable Manifest Snapshots).
  - Open source governance and legal files: `LICENSE` (Apache-2.0), `NOTICE`, `AUTHORS.md`, `CONTRIBUTING.md`, `CODE_OF_CONDUCT.md`, `SECURITY.md`, `SUPPORT.md`, `THIRD_PARTY_NOTICES.md`, and `CITATION.cff`.
  - Development dotfiles: `.editorconfig`, `.gitattributes`, `.gitignore`, and `.env.example`.
  - Detailed retrospective technical analysis of the academic coursework predecessor implementations (`docs/design/LEGACY_ANALYSIS.md`).

### Fixed
- The cloud refused same-origin browser POSTs (browsers send `Origin` on them) unless the cloud's own address was in `ALLOWED_ORIGINS`, so the share page's lookup failed in a real browser.
- `dibyt status` always printed "idle"; the dashboard pointed at an API nothing served. Both now use real data.
- JSON output escapes names and paths (control characters become `\u00XX`).
- A task was marked completed when its staged file reached full size, before the SHA-256 check and the move; a crash in between lost the file. Tasks now complete only after the file is in place.
- `complete_task` accepted a lease that had already been released.
- Staging: a symlink in the destination could redirect a write outside it, and the no-overwrite policy could still replace a file created during the transfer; `--overwrite` removed the old file before renaming (not atomic). An existing target now returns `conflict` instead of `storage_error`.
- The transfer engine verified local copies against a hash computed from the source at copy time instead of the manifest hash.
- `FilesystemJail` compared paths as strings, so a symlink inside the jail pointing to a sibling directory sharing the jail's name prefix (`/srv/jail` vs `/srv/jail_old`) was accepted. Containment is now checked per path component after resolving symlinks.
- Docker Compose: the server bound to loopback inside its container (unreachable through the port mapping) and its token file was never mounted; both fixed. The dashboard and its Dockerfile are labelled as placeholders.
- Sends no longer raise SIGPIPE when a peer disconnects; frame reads enforce a per-call payload cap before allocating.
- Invalid numeric flags and environment values are reported instead of throwing.
- Log redaction covers every occurrence of `token=`, `password=`, `secret=` and `Bearer`; JSON log fields are escaped.
- Docker, compose and systemd files use the server's real options instead of a nonexistent `--config` flag and HTTP health endpoint.
- Dashboard ESLint no longer lints the `dist/` build output.

### Changed
- Transfer reports to the cloud need a `version`; older versions are ignored and finished transfers never change (migration `002_commands.sql`).
- `connect_to` resolves host names (IPv4 and IPv6). Log lines are flushed right away.
- Repository layout: the ten `libs/*` libraries are one shared C++ library, `src/common` (with `manifest/`, `networking/`, `protocol/`, `security/`, `storage/`, `transfer/` folders), plus `src/server`; applications live in `apps/client`, `apps/server`, `apps/api` and `apps/dashboard`; tests in `tests/{common,client,server,api}`; the course project moved to `legacy/cn-project`. No behavior change.
- Documentation baseline: added `docs/ENDGAME-PLAN.md` (verified inventory, baseline build/test results, phased plan) and `docs/decision.md` (product direction, decision register, open decisions).
- README and production readiness checklist now reflect verified behavior; earlier claims of SQLite persistence, networked transfer, a running server, and completed sprints were removed.

### Removed
- Repository cleanup: duplicate Docker/compose files with wrong binary paths, unused `.env.example`, GitHub issue/PR templates, governance boilerplate (`AUTHORS.md`, `CITATION.cff`, `CODE_OF_CONDUCT.md`, `SUPPORT.md`), `AGENT.md`, and outdated or duplicated docs (PRD, runbook, self-hosting guide, readiness checklist, OpenAPI draft, dependency policy/SBOM, standards, testing, legacy analysis, scheduler/integrity/checkpoint design notes, ADR folder). Useful content was folded into `README.md`, `docs/design/STORAGE.md`, `docs/decision.md`, and `THIRD_PARTY_NOTICES.md`.
- Dead code: empty `core.cpp`, unused scheduler `transition_state`/`renew_lease`/`lifecycle_state_to_string`, unused DB-level leasing, hardcoded API endpoints, and placeholder dashboard type tests.
- Superseded or inaccurate docs: `docs/planning/ROADMAP.md`, `docs/protocol/SPECIFICATION.md` (draft conflicting with the implemented codec), `docs/security/FINAL-SECURITY-REVIEW.md`, `docs/deployment/DEPLOYMENT-VERIFICATION.md`, `docs/deployment/DEPLOYMENT.md` (duplicate of `SELF_HOSTED.md`); `docs/design/checkpointing.md` merged into `CHECKPOINT_RESUME.md`.
