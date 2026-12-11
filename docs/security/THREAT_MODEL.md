# Security Threat Model & Release Gates — Dibyt

**Document Status:** v1 threat model (target controls). Trust boundaries: [ARCHITECTURE.md §6](../architecture/ARCHITECTURE.md#6-trust-boundaries).

> **Implementation status:** Implemented and tested today: frame size limits (16 MiB global, 4 KiB handshake, 64 KiB request, checked before allocation), path sanitization, `FilesystemJail`, token auth in the DFP/1 handshake with constant-time comparison (server refuses to start without a token; tokens are never logged), loopback default bind with a warning otherwise, a global session limit (`rate_limited`), handshake and idle timeouts, manifest-only serving by collection ID, and file serving limited to manifest rows (opened through `FilesystemJail`, refused when the file changed since publishing). The receiver rejects unsafe manifest paths and writes only inside its destination (jail check before and after staging, `.dibyt-staging` reserved, no silent overwrite). Per-IP rate limiting, per-collection authorization, and TLS are not implemented; any valid token can read any published manifest.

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
| **THREAT-05** | **Man-in-the-Middle (MitM) Tampering** | Active network attacker modifies chunk bytes in flight to alter file contents. | **Cryptographic SHA-256 Verification & TLS:** Chunks are written to staging files. The final file is accepted only if the full SHA-256 matches the authentic manifest. Transport encryption (TLS) is planned (U-002, Phase 11) and not implemented yet. |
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
