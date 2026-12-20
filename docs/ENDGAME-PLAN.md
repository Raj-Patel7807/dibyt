# Dibyt Endgame Plan

Status of the codebase as verified in Phase 00, and the phases that take it to a v1 release
decision. Product direction and decisions: [decision.md](decision.md).

**Overall status:** pre-alpha. Core libraries and durable local state exist and are tested; there is no working
networked transfer, no running server, and no cloud control plane.

---

## 1. Baseline build and test (recorded 2026-12-10, Phase 00)

Environment: Docker `ubuntu:22.04`, GCC 12, CMake + Ninja, Release.

```bash
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER=gcc-12 -DCMAKE_CXX_COMPILER=g++-12 -DDIBYT_BUILD_TESTS=ON
cmake --build build
ctest --test-dir build --output-on-failure
./build/benchmark_runner
```

| Check | Result |
|---|---|
| C++ build (`-Werror`) | Pass, no warnings |
| `ctest` | 15/15 pass |
| `benchmark_runner` (10 MiB local copy, 4 workers) | Pass; ~250 MiB/s in this run. Local disk-to-disk, not network. |
| Dashboard `npm ci && npm run lint && npm run test && npm run build` (Node 24) | Pass; 3 tests |
| Native Windows build | Not run (no CMake on the dev host) |
| Docker image build / compose smoke | Not run |

Binaries are written to `build/dibyt` and `build/dibyt-server`.

## 2. Implementation inventory

Legend: **Implemented** = real behavior with tests. **Partial** = real code, missing key behavior.
**Stub** = placeholder or hardcoded behavior. **Docs-only** = described but no code.
**Not started** = neither.

| Area | Location | Status | Evidence |
|---|---|---|---|
| Core types, errors, version | `src/common` | Implemented | `test_core_smoke` |
| Contract v1: IDs, transfer/command state machines, wire error codes, timestamps | `contracts/v1`, `src/common/contracts`, dashboard `src/contracts.ts` | Implemented | `ContractV1Test`, `contracts.test.ts` (both checked against `contract.json`) |
| Manifest scanner, path sanitization, SHA-256 | `src/common/manifest` | Implemented | `test_manifest` |
| Frame codec (24-byte header, CRC32, 16 MiB cap) and typed payloads (handshake, manifest, error) | `src/common/protocol` | Implemented | `test_protocol`; spec in `docs/protocol/PROTOCOL.md` |
| TCP socket wrapper, listener, frame send/recv | `src/common/networking` | Implemented | Per-call payload cap, no SIGPIPE on closed peers; used by `src/server` |
| Staging + SHA-256 verify + atomic rename | `src/common/transfer/staging` | Implemented | Destination path checked through `FilesystemJail` at open and again before the move; `.dibyt-staging` reserved; no-overwrite uses a hard link so a file created meanwhile is never replaced (`conflict`); `test_staging` |
| Checkpoint stream | `src/common/transfer/checkpoint` | Implemented | fsync before SQLite commit; each checkpoint stores the SHA-256 of its block; resume re-hashes staged blocks and keeps only the verified prefix (`test_checkpoint`, `test_restart_recovery`) |
| Local metadata store | `src/common/storage` | Implemented | SQLite (WAL, synchronous=FULL), forward migrations, constraints, transactions; `StorageDatabaseUnitTest` (see [design/STORAGE.md](design/STORAGE.md)) |
| Lease scheduler (LPT, fencing) | `src/common/transfer/scheduler` | Implemented | Leases, fences, completion, failures written through to SQLite; `restore_session` after restart (`RestartRecoveryTest`); `renew_lease` keeps long files leased and is the fence check before a file is moved into place |
| Transfer engine | `src/common/transfer/engine`, `remote` | Implemented | Remote download over DFP/1 (one session per worker, one 1 MiB chunk in flight) and local copy share one worker loop; untrusted manifest checked (`validate_remote_manifest`); network errors retried with backoff; `test_remote_transfer`, `test_two_process_transfer`. Pause, resume, cancel and crash recovery (Phase 05) |
| Retry classification / backoff | `src/common/transfer/recovery.hpp` | Implemented | Used by the transfer engine: network drops and busy servers are retried with exponential backoff (`test_recovery`, `test_remote_transfer`) |
| Logging, config, metrics | `src/common/logger`, `src/common/config` | Partial | Secrets redacted, JSON lines escaped, bad env numbers rejected without throwing; no `/metrics` endpoint |
| Token auth, filesystem jail | `src/common/security` | Partial | In-memory token set checked in the DFP/1 handshake; jail containment is checked per path component after resolving symlinks (`test_security`); DFP/1 runs inside TLS 1.3 with pinned self-signed certificates (`src/common/networking/tls`, D-050..D-052) |
| Local HTTP API | `apps/api`, served by `dibyt-server` | Implemented | Loopback-only listener; bearer auth; Host and Origin checks; status, collections, transfers (paginated), pause/cancel; error envelope; `test_api` (router + real socket), `test_local_mode` |
| Data-plane server | `src/server`, `apps/server` | Implemented | Bounded sessions, handshake with token auth, manifest serving from SQLite, `CHUNK_REQ` for manifest files only (jail, size/mtime checks, in-order hash refuses the last chunk of a changed file), timeouts, graceful SIGINT/SIGTERM; `test_server`, `test_remote_transfer` |
| CLI `publish` | `apps/client` | Implemented | Scans and records the collection and an immutable manifest version in the agent home database (or `--db`); `--collection` adds a new version |
| CLI `fetch` | `apps/client` | Implemented | `--collection --host --port` downloads from `dibyt-server` (token from `--token-file` or `DIBYT_ACCESS_TOKEN`); `--path` copies locally |
| CLI `init`/`config`/`collections`/`transfers`/`status`/`retry` | `apps/client`, `src/common/home`, `local_state` | Implemented | Agent home with config, owner-only token and database; status probes the data port and the API; `test_home`, `test_cli_parser`, `test_local_mode` |
| Web dashboard | `apps/dashboard`, served by `apps/cloud` (`DASHBOARD_DIR`) | Implemented | React + React Router on the cloud's origin: sign-in with refresh, overview, devices (add with one-time credential, revoke), collections and detail (source availability, versions, unpublish), share links (create with expiry, limit, view-only, login; copy once; revoke), incoming/outgoing transfers and detail with pause/resume/cancel/retry (state-gated, confirmed, pending vs acknowledged), activity and security log, settings with the local agent panel. Loading, empty, error and offline states; mobile layout; keyboard and screen-reader basics. No publish or upload UI. Tests: `api.test.ts`, `pages.test.tsx`, `cloud.it.test.ts` (real cloud), cloud `dashboard.test.ts`; checked in headless Chrome at 390 px and 1280 px (no CSP errors, no overflow) |
| Dockerfile / compose / systemd / packages | `Dockerfile`, `docker-compose.yml`, `deploy/`, `scripts/package-linux.sh` | Implemented | Cloud stack `db` + `cloud` + `web` and self-hosted `dibyt-server` compose files: non-root, read-only, limits, health checks, secret files. `tests/deploy/compose_test.sh` (install, restart, backup/restore, upgrade from `1cbd07e` and rollback). Reproducible `.tar.gz`/`.deb`; `tests/packaging/install_test.sh` on Ubuntu 22.04 and Debian 12 (incl. `systemd-analyze verify`). The unit has not run under a real systemd |
| CI | `.github/workflows/ci.yml` | Implemented, green on GitHub (2026-12-13) | Lint, C++ (+ real cloud e2e), ASan/UBSan, cppcheck, fuzzing, Windows MinGW build, packages, dashboard, cloud, images + compose test; tag release with version check, attestations and ghcr.io images. Jobs were run locally only (nothing pushed) |
| Pause/resume/cancel, crash recovery | `src/common/transfer/engine`, `transfer_lock`, `apps/client` | Implemented | `dibyt pause/resume/cancel`, Ctrl+C pauses; one process per transfer (`TransferLock`); `test_pause_resume`, `test_crash_resume` (receiver and sender killed with SIGKILL, Ctrl+C, cancel, disk full) |
| Cloud accounts, devices, metadata API | `apps/cloud` | Implemented | Node.js/TypeScript + PostgreSQL: accounts and sessions (refresh rotation, reuse detection), devices and credentials, heartbeat/online state, collection metadata (totals only), shares, transfer reports, events, audit log, idempotency, rate limits, retention; 16 tests against real PostgreSQL ([guide](operations/CLOUD.md)) |
| Agent cloud sync and commands | `src/common/cloud_sync`, `networking/http_client`, `apps/cloud` | Implemented | Outbound HTTPS long polling from `dibyt-server` (OpenSSL, certificate and host checks); `dibyt cloud link/status/unlink`; versioned transfer snapshots, totals-only collections, bounded event queue; pause/resume/cancel/retry commands with expiry, de-duplication and audit; `test_http_client` (incl. TLS), `test_cloud_sync`, cloud `commands.test.ts`, `test_cloud_sync_e2e` (real agent + cloud + PostgreSQL; skipped without them) |
| Share links and recipient downloads | `apps/cloud` (`/share`, public lookup/redeem, grants), `src/server`, `src/common/cloud_sync`, `apps/client` | Implemented | Public share page (token in the URL fragment, strict CSP); lookup shows totals and source status only; redeem gives a short-lived grant checked live by the publisher; grant sessions limited to one collection; `scope`, `require_login`, expiry, download limit, revoke; `advertise_endpoint` heartbeat; `dibyt fetch --share [--files]`, resume with the saved grant; cloud `shares.test.ts`, `test_share_access`, `test_cloud_sync_e2e` share section. The receiver pins the publisher's TLS fingerprint from the grant |

## 3. Phases

Each phase ends with passing tests for its scope, updated docs, and local commits.

| Phase | Scope | Depends on | Exit gate (measurable) | Status |
|---|---|---|---|---|
| 00 | Baseline, inventory, doc cleanup | — | This document; misleading claims removed; baseline recorded | Complete |
| 01 | Architecture and contracts | 00 | Agent/cloud/data-plane contracts documented; protocol and command state machine defined in code with tests | Complete |
| 02 | Durable local storage | 01 | Real SQLite with versioned migrations; state survives process restart in tests | Complete |
| 03 | TCP server and protocol lifecycle | 02 | `dibyt-server` accepts connections, handshake with auth, serves manifest; integration test over loopback | Complete |
| 04 | Remote agent transfer | 03 | `dibyt fetch` downloads a collection over TCP and verifies SHA-256 in an integration test | Done: `test_two_process_transfer` (separate `dibyt-server` and `dibyt` processes, SHA-256 compared with `sha256sum`) and `test_remote_transfer` |
| 05 | Pause/resume/cancel/recovery | 04 | Killed transfer resumes from durable offset without re-sending verified bytes (test) | Done: `test_crash_resume` kills the receiver with SIGKILL and checks resume downloads less than the whole collection; `test_pause_resume` checks a corrupted block is downloaded again and good blocks are not |
| 06 | CLI, local API, self-hosted mode | 05 | Local HTTP API served by agent; self-hosted flow works without cloud account (test) | Done: `test_local_mode` (init, config, publish, server + API, fetch, transfers) and `test_api` |
| 07 | Cloud control plane | 01 | Accounts, devices, collection metadata API with DB; no file-byte endpoints (tests) | Done: `apps/cloud` tests (auth, IDOR, devices, metadata, shares, transfers, events, limits, schema) run against PostgreSQL 16; CI job `cloud` |
| 08 | Agent cloud sync and commands | 06, 07 | Commands move pending → acknowledged → completed; agent reports events (tests) | Done: website resume reaches the agent, runs the download and completes (`test_cloud_sync_e2e`); duplicates, expiry, offline and revoked cases tested. No `unpublish` command (D-038) |
| 09 | Sharing and download access | 08 | Share link authorizes a recipient agent to download (E2E test) | Done: a receiver with no cloud account downloads a whole collection and a selected folder from a share link, and a revoked link stops both new downloads and resume (`test_cloud_sync_e2e`); grant scope and file selection in `test_share_access` |
| 10 | Web dashboard and controls | 09 | Dashboard shows real data and accurate command state (tests) | Done: every page reads the real API; commands show pending until the agent acknowledges (`pages.test.tsx`, `cloud.it.test.ts` against the real cloud); served by the cloud with a strict CSP; real-browser check at phone and desktop widths |
| 11 | Security and reliability hardening | 10 | TLS on data plane, rate limits, threat model re-reviewed with evidence | Done: TLS 1.3 with pinned certificates on every DFP/1 connection (`test_server`, `test_local_mode`, `test_cloud_sync_e2e`); X-Forwarded-For and limiter fixes, HTTP timeouts (cloud tests); free-space check; DFP/1 fuzzing (`test_protocol_fuzz`, libFuzzer `fuzz_protocol`); ASan + UBSan, cppcheck and `npm audit` in CI. Findings and residual risks: [THREAT_MODEL.md §4](security/THREAT_MODEL.md#4-phase-11-review-findings-and-residual-risk) |
| 12 | Packaging, CI, deployment | 11 | Linux + Windows CI green; images build; compose smoke passes | Done for Linux: reproducible packages with clean installs, three images, compose install/backup/restore/upgrade/rollback test (all run locally). Windows builds but is not supported (D-056: no TLS build, non-ASCII paths); CI not run on GitHub |
| 13 | End-to-end validation and performance | 12 | Scripted E2E suite and measured network throughput recorded | Done on Linux: [validation matrix and measurements](operations/VALIDATION.md); `tests/e2e/validate_perf.sh` (large, 5000 small, edge trees, delay + loss, source change; SHA-256 checked). Open: low memory, permissions, DB restart under load, two machines, Windows |
| 14 | Release gate | 13 | READY / NOT READY verdict backed by evidence | Done: **READY WITH LIMITATIONS** for 0.1.0 on Linux x86_64 ([RELEASE.md](RELEASE.md)). CI green on GitHub (2026-12-13); no two-machine run |
