# Security Threat Model & Release Gates — Dibyt

**Document Status:** v1 threat model (target controls). Trust boundaries: [ARCHITECTURE.md §6](../architecture/ARCHITECTURE.md#6-trust-boundaries).

> **Implementation status (Phase 11 review):** Implemented and tested today: TLS 1.3 on every data-plane
> connection with a pinned server certificate (D-050..D-052); frame size limits (16 MiB global, 4 KiB
> handshake, 64 KiB request, checked before allocation); path sanitization and `FilesystemJail`; token
> auth in the DFP/1 handshake with constant-time comparison, sent only inside TLS; loopback default bind;
> a global session limit; handshake and idle timeouts; file serving limited to manifest rows; grant
> sessions limited to one collection (D-040). The receiver rejects unsafe manifest paths, writes only
> inside its destination and checks free disk space first. The cloud has per-IP and per-account rate
> limits, request timeouts and retention. A local access token can still read every published
> collection (it is the owner's token); per-collection tokens are not implemented. Section 4 lists
> what the review found and what is left.

---

## 1. Threat Landscape & Assumptions

Dibyt distributes data between user devices over LANs and, in hybrid mode, public networks, coordinated by an optional cloud control plane that never holds file contents. When exposed to untrusted or semi-trusted networks, Dibyt treats all incoming network streams as potentially hostile.

### Untrusted Inputs:
1. TCP wire frames (malicious headers, manipulated lengths, corrupted payloads).
2. Remote manifest paths (directory traversal payloads, symlink attacks).
3. Client-supplied session IDs, worker IDs, and offset claims.
4. HTTP control-plane API payloads (local API and cloud API).
5. Commands and grants received by an agent from the cloud.
6. Events and transfer snapshots reported by agents to the cloud.

---

## 2. Identified Threats & Mitigations

| Threat ID | Threat Description | Attack Vector | Dibyt Mitigation Strategy |
|---|---|---|---|
| **THREAT-01** | **Directory Traversal** | Attacker crafts a manifest with paths like `../../etc/shadow` or `C:\Windows\System32\cmd.exe`. | **Canonical Jail Sandboxing:** Receiver normalizes all paths relative to the destination root (`std::filesystem::weakly_canonical`). Paths containing parent traversal `..` or escaping the root boundary are rejected immediately. |
| **THREAT-02** | **Symlink Escape Attack** | Manifest or source directory contains symlinks pointing outside the published collection tree. | **Strict Symlink Policy:** By default, symlinks are not resolved or followed. If symlinks are enabled via configuration, their resolved target must reside within the jail boundary. |
| **THREAT-03** | **Memory Exhaustion (DoS)** | Attacker sends a frame header declaring a 4 GB payload length to trigger massive memory allocation. | **Strict Frame Limits:** Payload length field is validated before allocation. Any frame declaring $> 16\text{ MiB}$ causes immediate socket termination without memory allocation. |
| **THREAT-04** | **Unbounded Worker Starvation** | Rogue client connects hundreds of parallel worker sockets to exhaust server file descriptors. | **Bounded Connection Pools:** The server enforces a strict global and per-session worker connection limit with connection timeouts and IP rate-limiting. |
| **THREAT-05** | **Man-in-the-Middle (MitM) Tampering** | Active network attacker reads or changes bytes in flight, or pretends to be the publisher. | **TLS 1.3 with a pinned certificate, then SHA-256:** every DFP/1 connection starts with TLS 1.3. The receiver checks the server certificate's SHA-256 fingerprint (from the cloud for share links, from `--fingerprint` for self-hosted servers) before it sends any token. Each file is accepted only if its SHA-256 matches the manifest. |
| **THREAT-13** | **Downgrade to plain text** | Attacker in the middle asks both sides to skip encryption. | There is nothing to negotiate: a TLS build always uses TLS 1.3 and has no plain-text mode. A build without OpenSSL can only use loopback addresses, on both sides. |
| **THREAT-14** | **Rate-limit bypass with forged proxy headers** | Client sends its own `X-Forwarded-For` to get a fresh limit for every login attempt. | With `TRUST_PROXY=1` the cloud uses the last `X-Forwarded-For` entry (written by your proxy), not the first one (D-054). Without it the header is ignored. |
| **THREAT-15** | **Disk exhaustion on the receiver** | A very large collection fills the receiver's disk half way. | The receiver checks free space for all bytes still to be written before a transfer starts or resumes (D-053). Write errors later (another program fills the disk) stop the transfer with a storage error; nothing partial is published. |
| **THREAT-06** | **Unconfirmed Checkpoint Fraud** | Malicious client reports false durable offsets to trick the sender into skipping crucial bytes. | **Receiver Authority & Integrity Check:** The receiver only requests the bytes it has stored. If an offset skips bytes, the post-transfer SHA-256 verification will fail, quarantining the file. |
| **THREAT-07** | **Insecure Default Binding** | Daemon binds to `0.0.0.0` automatically, exposing unauthenticated endpoints to the public internet. | **Loopback-First Binding:** Default bind address is strictly `127.0.0.1` unless explicitly overridden via CLI flags or configuration. |
| **THREAT-08** | **Forged or replayed remote command** | Attacker or stale cloud state delivers `cancel` to an agent, or replays an old command. | **Command contract:** device-authenticated cloud session only, `target_device_id` must match, `expires_at` enforced, command ID dedup, local applicability check ([CONTRACTS.md §6](../architecture/CONTRACTS.md#6-command-lifecycle)). |
| **THREAT-09** | **Share link leakage** | A share URL is forwarded or logged. | Share tokens are secrets separate from IDs, stored hashed, with optional expiry, download limits, and revocation. Grants are short-lived and bound to a recipient device. |
| **THREAT-10** | **Cloud compromise exposing file contents** | Attacker gains access to the cloud database or service. | The cloud never stores or proxies file bytes (D-001). Exposure is limited to metadata. Whether file paths are uploaded is open (U-007). |
| **THREAT-11** | **Arbitrary file read via serving agent** | Recipient requests paths outside the published collection. | The publisher serves only files listed in the authorized immutable manifest; request paths are never used to open files. |
| **THREAT-12** | **Misleading UI state** | Dashboard shows an action as done when the agent never ran it. | Commands stay `pending`/`delivered` until the agent reports `acknowledged`/`completed`. |

---

## 3. Mandatory Security Release Gates

Before any production or developer preview release (v0.1) is cleared:
1. **Fuzz Testing:** Protocol frame parser must undergo fuzz testing (via LLVM `libFuzzer` or AFL++) with zero unhandled memory violations.
2. **Filesystem Boundary Tests:** Integration test suite must include negative test cases for path traversal, symlink escapes, and null byte injections in file paths.
3. **No Real Secrets in Repository:** Automated scan ensuring zero hard-coded API tokens, private keys, or credentials in source, docs, or commit history.
4. **Leak Sanitizer & Valgrind Cleanliness:** Clean execution under Clang AddressSanitizer (`ASan`), UndefinedBehaviorSanitizer (`UBSan`), and ThreadSanitizer (`TSan`).

---

## 4. Phase 11 review: findings and residual risk

The trust boundaries were reviewed again end to end: the data plane (receiver ↔ publisher agent), the
agent ↔ cloud channel, the browser ↔ cloud, the local API, and the files on disk. Each finding below has
a test that shows the fix, or is listed as residual risk.

| Area | Finding | Severity | Result |
|---|---|---|---|
| Data plane | DFP/1, the access token and grants travelled in plain text (U-002) | High | Fixed: TLS 1.3 with pinned certificates (D-050..D-052). Tests: `test_server` (plain DFP/1 never reaches the token check, wrong pin refused before the token is sent, key file owner-only), `test_local_mode` (wrong `--fingerprint` refused with the real binaries), `test_cloud_sync_e2e` (the receiver pins the fingerprint the cloud got from the publisher) |
| Data plane | A vanished peer during a TLS write killed the process with SIGPIPE | Medium | Fixed: TLS writes use `MSG_NOSIGNAL` (`test_crash_resume`, sender crash) |
| Cloud | Behind a proxy, the first `X-Forwarded-For` entry (set by the client) chose the rate-limit key | Medium | Fixed (D-054); cloud test "a client cannot dodge the limit" |
| Cloud | A flood of new keys cleared every rate-limit window at once | Low | Fixed: finished windows are dropped first (cloud limiter test) |
| Cloud | No header or request timeout: slow clients could hold connections | Low | Fixed: 15 s headers, 30 s request (the 25 s command poll still fits) |
| Receiver | A transfer larger than the free disk space failed only part way | Low | Fixed (D-053); `test_staging`, `test_crash_resume` on a 4 MiB disk |
| Dependencies | 14 advisories in the dashboard's dev and test tools (vite dev server, vitest) | Moderate (dev only) | Fixed: vitest 5 and `npm audit fix`; `npm audit` is clean for both apps and runs in CI |
| Protocol | No fuzzing of the decoders | Gate | Done: `test_protocol_fuzz` (in every ctest and under ASan + UBSan) and the libFuzzer target `fuzz_protocol` (CI, 2 minutes) |

Checked and found in order (no change): SQL uses parameters only (no string-built queries with user
input); the cloud makes no outbound requests (no SSRF from the cloud); every account route checks the
account (IDOR tests in `api.test.ts`); browser sessions use bearer tokens, not cookies, so CSRF does not
apply; the dashboard and share page have a strict CSP and React escaping; share tokens stay in the URL
fragment and the page sends no referrer; tokens and credentials are stored as SHA-256 hashes in the
cloud and in owner-only files on agents; secrets are never logged; old events, audit rows, sessions,
grants and idempotency keys are deleted by the retention job.

### Residual risks (not release-blocking; accepted for 0.1.0 in [RELEASE.md](../RELEASE.md))

- **Symlink swap race on the publisher.** The server resolves a file through the jail and then opens
  it. Someone who can write inside the published folder could swap a symlink between those two steps
  and make the server read a file outside the folder for a resumed (out-of-order) read. A full in-order
  read is still refused when the hash does not match. Fix: open with `O_NOFOLLOW` relative to a folder
  handle (`openat`). Risk is limited to people who can already write into the published folder.
- **The advertised address comes from the publisher.** A receiver connects to the host and port the
  publisher reported. A dishonest publisher could point receivers at another address; the receiver only
  sends a TLS hello there and stops when the certificate does not match the pin.
- **The local access token reads every collection** of that agent. Per-collection local tokens are not
  implemented; share links (grants) are already limited to one collection.
- **The cloud speaks plain HTTP** and must run behind a TLS proxy (documented in CLOUD.md).
- **The refresh token is in `sessionStorage`** (D-047); a script injection would expose it. The CSP
  makes that hard but not impossible.
- **Builds without OpenSSL 3** (for example a Windows build without OpenSSL) work on loopback only.

No critical or high finding is open. These statements describe what was tested; they are not a promise
that no other weakness exists.
