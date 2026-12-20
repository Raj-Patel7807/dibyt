# Release readiness — Dibyt 0.1.0

**Verdict: READY WITH LIMITATIONS** (Linux x86_64 and Docker linux/amd64 only).

The code is on GitHub and CI passed there on `main` (2026-12-13). Nothing has been tagged or published.
Changes made after that run need a new green run before a release (see the checklist in section 5).

## 1. Release gates and evidence

| Gate | Result | Evidence |
|---|---|---|
| No open critical or high security issue | Pass | [THREAT_MODEL.md §4](security/THREAT_MODEL.md#4-phase-11-review-findings-and-residual-risk): the high finding (plain-text data plane) was fixed with TLS 1.3 + pinning. The remaining risks are medium or low and listed in section 3 |
| No data-loss path | Pass | Files are moved into place only after SHA-256 matches. Existing files are never replaced without `--overwrite`. Offsets are fsynced before they are recorded. Checked by `test_staging`, `test_checkpoint`, `test_crash_resume`, `validate_perf.sh` E |
| Recovery works | Pass | Receiver and sender killed with SIGKILL, Ctrl+C, cancel, disk full (`test_crash_resume`). Corrupted blocks are downloaded again (`test_pause_resume`). Website resume (`test_cloud_sync_e2e`) |
| Core workflows verified | Pass, with limits | Publish → serve → fetch, share link → receiver download, remote commands, revoke: see [VALIDATION.md](operations/VALIDATION.md). All runs were on one machine or between a container and its host, not between two physical machines |
| C++ build and tests (Release, gcc 12, Ubuntu 22.04) | Pass | Phase 14: 28 of 29 tests run and passed, real-cloud e2e skipped (passed in Phase 11). See section 4 |
| Sanitizers and fuzzing | Pass (Phase 11) | ASan + UBSan 28/28, libFuzzer 9.6 M inputs with no crash. Not rerun in Phase 14 |
| Static analysis, dependency audit | Pass | cppcheck clean (Phase 11); `npm audit`: 0 vulnerabilities in the cloud and the dashboard (Phase 14) |
| Cloud and dashboard | Pass | Cloud 40/40 against PostgreSQL 16. Dashboard tsc + eslint clean, vitest 23 passed (7 real-cloud tests skipped there; 7/7 in Phase 11) |
| Packages | Pass (Phase 12) | Two builds gave identical bytes. Clean install, real transfer and uninstall passed on Ubuntu 22.04 and Debian 12 |
| Deployment | Pass (Phase 12) | `tests/deploy/compose_test.sh`: fresh install, restart persistence, backup, restore, upgrade from `1cbd07e` and rollback |
| Performance recorded | Pass | [VALIDATION.md §6](operations/VALIDATION.md#6-measured-performance) |
| CI on GitHub | Pass for `2d04e4d` | All jobs green on `main` on 2026-12-13; the release job runs on tags only. Later commits are checked by the next run |

## 2. Supported platforms

| Platform | Status |
|---|---|
| Linux x86_64, glibc 2.35+ (Ubuntu 22.04+, Debian 12+), OpenSSL 3 | Supported |
| Docker linux/amd64: `dibyt-server`, `dibyt-cloud`, `dibyt-web` | Supported |
| Cloud: Node.js 22.18+ (images use 24), PostgreSQL 16 | Supported |
| Windows | Not supported (builds only; no TLS in that build, non-ASCII paths broken, D-056) |
| macOS, Linux arm64 | Not built |

## 3. Known limitations

- **No relay or NAT traversal (D-009).** The receiver needs a network path to the publisher's
  data port. Without it, use an always-on self-hosted host.
- **Downloads go through the agent.** There are no browser-only downloads.
- **Speed is not optimized (D-062).** Each worker has one 1 MiB chunk in flight, which is slow on
  links with delay (2.6 MiB/s at 20 ms + 1 % loss). Small files run at about 87 files/s.
- **One cloud instance.** Rate limits are kept in memory per instance (D-059).
- **The cloud speaks HTTP.** TLS comes from your reverse proxy ([DEPLOYMENT.md §5](operations/DEPLOYMENT.md#5-dns-tls-and-the-reverse-proxy)).
- **Security residual risks** (THREAT_MODEL §4):
  - Someone who can already write inside a published folder can swap a symlink at the right moment and make the server read outside it.
  - A local access token can read every collection on that agent.
  - The dashboard keeps its refresh token in `sessionStorage`.
- **Not tested:**
  - low memory;
  - permission-denied folders;
  - PostgreSQL restarting while agents are connected;
  - two physical machines;
  - a real systemd boot of the unit (it was only checked with `systemd-analyze verify`).
- **No metrics endpoint.** Use `/health` and the logs.

## 4. Phase 14 check run

Environment: Windows 11 host, Docker Desktop (WSL2 6.6.87), `ubuntu:22.04` with gcc 12 and OpenSSL 3.0.2;
Node 24 on the host; PostgreSQL 16 in Docker. Each check was limited to 5 minutes.

| Check | Result |
|---|---|
| C++ Release build, all targets | OK, 0 warnings or errors (`-Werror`) |
| ctest (with disk-full on a 4 MiB tmpfs) | 28/28 run passed; `test_cloud_sync_e2e` skipped (no Node.js/PostgreSQL in that container; last passed in Phase 11) |
| Cloud typecheck + 40 tests (PostgreSQL 16) | 40/40 pass |
| Dashboard tsc, eslint, vitest | Clean; 23 passed, 7 skipped |
| `npm audit` (cloud, dashboard) | 0 vulnerabilities |
| Not rerun in Phase 14 | ASan/UBSan, libFuzzer, cppcheck, packaging, Compose test, install test (last results: Phases 11 and 12) |

## 5. Release checklist (for the owner)

1. Push `main` and wait until every CI job is green on GitHub.
2. Tag `v0.1.0`. The release job checks the tag against the version, builds the packages,
   adds Sigstore provenance, pushes the images and creates the GitHub release.
3. Check the release: `sha256sum --check SHA256SUMS` and `gh attestation verify <file> --repo <owner>/dibyt`.
4. Install the `.deb` on a clean machine and run a publish → fetch between **two machines**
   (not yet done).

**Rollback:** for agents, install the previous `.deb`. For the cloud, restore the backup taken
before the upgrade and start the previous image ([DEPLOYMENT.md §10](operations/DEPLOYMENT.md#10-upgrade-and-rollback)).
Migrations only move forward (D-061).

## 6. Release notes — 0.1.0

First release. A local-first file distribution agent with an optional cloud control plane:

- **Agent:**
  - `dibyt publish` scans and records a folder.
  - `dibyt-server` serves it over DFP/1 inside TLS 1.3 with pinned certificates.
  - `dibyt fetch` downloads with parallel workers, SHA-256 checks, resume after crashes, and pause/resume/cancel/retry.
  - A local HTTP API is available on loopback.
- **Cloud:** accounts, devices, collection metadata (totals only, never file contents), share links with expiry, limits and revoke, transfer history, activity and audit.
- **Remote commands:** pause/resume/cancel/retry from the website, shown as pending until the agent confirms.
- **Web dashboard** served behind the same origin.
- **Packages:** Linux `.tar.gz` and `.deb` with `SHA256SUMS`, Docker images, and a Compose stack for the cloud.

Full change list: [CHANGELOG.md](../CHANGELOG.md).

## 7. Troubleshooting

| Problem | Fix |
|---|---|
| `does not match the expected fingerprint` | The server has a new TLS identity, or you are reaching the wrong host. Get the `TLS fingerprint` line from the server log and pass it with `--fingerprint` |
| `no access token configured` | Create the token file (one token per line, 16+ characters) or set `DIBYT_ACCESS_TOKEN` |
| `this build has no TLS` | Use a build with OpenSSL 3 (the release packages have it) or stay on loopback |
| A share download says the source is unreachable | The publisher is offline or its data port cannot be reached (D-009). Check `advertise_endpoint` and the firewall |
| The cloud stops at start with `invalid configuration` | Fix every listed setting; `node src/main.ts --check-config` checks them only |
| `/health` returns 503 | The cloud cannot reach PostgreSQL: check `docker compose ps db` and the password secret |
| Fetch fails with a storage error | The destination does not have enough free space (checked before the download starts) |
| A command shows "pending" for a long time | The agent is offline or not linked. Commands expire; check `dibyt cloud status` on the agent |
