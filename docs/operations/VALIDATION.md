# Validation matrix and measured performance

This page lists every end-to-end scenario Dibyt is checked against, the test that covers
it, and what has not been run. Results are from real runs (Phase 13, 2026-12-13).

## 1. Platforms

| Platform | Status |
|---|---|
| Linux x86_64 (Ubuntu 22.04, Debian 12) | Supported. All tests below run here |
| Windows | Builds (MinGW cross compile). Not supported yet (D-056). Windows ↔ Linux transfers **not tested** |
| macOS | Not built |

## 2. Modes

| Mode | Covered by |
|---|---|
| Local (one machine, no cloud) | `test_local_mode`, `test_two_process_transfer` |
| Self-hosted (always-on host, other machine) | `test_two_process_transfer` (separate processes over TCP), self-hosted Compose check in Phase 12 (container → host, pinned fingerprint). A real two-machine LAN run **was not done** |
| Hybrid (cloud control plane + agent data plane) | `test_cloud_sync_e2e` (real agent, real cloud, PostgreSQL) |

## 3. Workflows

| Workflow | Test |
|---|---|
| Account and device auth, device credentials, revoked device | cloud `api.test.ts`, `test_cloud_sync_e2e` step 7 |
| Local publish, metadata registration (totals only) | `test_local_mode`, `test_cloud_sync_e2e` step 3 |
| Share link, receiver access, agent download, file selection | cloud `shares.test.ts`, `test_share_access`, `test_cloud_sync_e2e` step 6 |
| SHA-256 verification of every file | every download test; `validate_perf.sh` compares whole trees |
| Website progress and pause/resume/cancel/retry (pending → acknowledged) | cloud `commands.test.ts`, dashboard `pages.test.tsx`, `test_cloud_sync_e2e` steps 4–5 |
| Share revoke (new and resumed downloads refused) | `test_cloud_sync_e2e` step 6 |
| Device online/offline | cloud `api.test.ts`, `shares.test.ts` (offline publisher) |

## 4. Data sets

| Data | Test |
|---|---|
| Large file (512 MiB) | `validate_perf.sh` A |
| Many small files (5000 × 4 KiB in 50 folders) | `validate_perf.sh` B |
| Empty, binary, Unicode names, spaces, 40-level deep tree | `validate_perf.sh` C, `test_two_process_transfer` |
| Source changed after publishing | `validate_perf.sh` E, `test_server` (changed file refuses the last chunk) |

## 5. Failures

| Failure | Test |
|---|---|
| Network delay and loss (20 ms ± 5 ms, 1 % loss on loopback) | `validate_perf.sh` D (needs `tc` and `CAP_NET_ADMIN`) |
| Receiver killed (SIGKILL), sender killed and restarted, Ctrl+C, cancel | `test_crash_resume` |
| Disk full | `test_crash_resume` step 4 (4 MiB tmpfs) |
| Corrupted staged block | `test_pause_resume` |
| Wrong token, wrong TLS pin, revoked credential or grant | `test_two_process_transfer`, `test_server`, `test_cloud_sync_e2e` |
| Database lost under the cloud | cloud `config.test.ts` (`/health` 503); restart persistence in `tests/deploy/compose_test.sh` |
| Malformed protocol input | `test_protocol_fuzz`, libFuzzer `fuzz_protocol` |
| An incomplete file marked complete | Never seen: files are renamed into place only after the SHA-256 matches. Checked in `test_staging`, `test_crash_resume` and `validate_perf.sh` E |

**Not tested (open):** low memory (no cgroup memory-pressure run), permission-denied
destination and source folders, PostgreSQL restarted while agents are connected, a real
lossy Wi-Fi or WAN link, two physical machines, and Windows ↔ Linux transfers.

## 6. Measured performance

Run: `tests/e2e/validate_perf.sh <dibyt> <dibyt-server>`, Release build (gcc 12),
`ubuntu:22.04` container on Docker Desktop (WSL2 kernel 6.6.87, 12 CPUs, 7.8 GiB RAM),
sender and receiver on the same machine over loopback, TLS 1.3 on, default worker count.

| Run | Files | Bytes | Time | Throughput | Receiver CPU | Receiver peak RSS | Sender peak RSS |
|---|---|---|---|---|---|---|---|
| Large | 1 | 512 MiB | 13.4 s | 38.1 MiB/s | 6.0 s | 12 MiB | 12 MiB |
| Small | 5000 | 19.5 MiB | 57.5 s | 87 files/s | 9.5 s | 22 MiB | 15 MiB |
| Edge cases | 6 | 1.1 MiB | 0.2 s | — | 0.05 s | 13 MiB | 12 MiB |
| 20 ms delay, 1 % loss | 1 | 64 MiB | 24.6 s | 2.6 MiB/s | 1.4 s | 12 MiB | 11 MiB |

All downloads matched their sources by SHA-256. Memory stays small and flat because data
streams in 1 MiB chunks.

**What limits speed today** (correctness first; not optimized yet):

- Each worker has **one 1 MiB chunk in flight** and waits for it before asking for the next.
  On a link with delay, throughput is about one chunk per round trip per worker. This is why
  the delayed run is slow. Pipelining several chunks per worker is the main fix.
- **Small files** cost a fixed amount each: a request round trip, fsync of the file, an
  atomic rename and a SQLite update. That gives about 87 files/s.
- Loopback numbers include encryption and SHA-256 on both sides, on one machine.

**No comparison with scp or rsync** is claimed: no run was done on the same machines with
the same files, encryption and checks. Such a comparison must use the same file set, both
ends on the same hosts, and `rsync -c` or a hash check afterwards to be fair.
