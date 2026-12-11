# Dibyt Decision Log

This is the single source of truth for product direction and architecture decisions.
Contracts: [architecture/CONTRACTS.md](architecture/CONTRACTS.md). Execution status lives in [ENDGAME-PLAN.md](ENDGAME-PLAN.md).

---

## 1. Product direction (authoritative)

Dibyt is a local-first developer file-distribution product with an optional cloud control plane.

1. **Publishing is local.** A collection is published only by the publisher's local `dibyt` CLI/agent.
   There is no cloud-side publishing or file upload in v1.
2. **File bytes never go to the cloud.** File contents stay on the publisher's machine or an explicitly
   configured self-hosted host. The cloud stores accounts, devices, collection/share/transfer metadata,
   commands, and activity only.
3. **Control plane vs data plane.** Metadata, commands, and events travel on the control plane
   (HTTP/JSON). File bytes travel on the data plane (Dibyt TCP framing protocol), preferably directly
   between authenticated devices. A relay is optional future scope.
4. **The local C++ agent does the work.** Scanning, hashing, transfer, verification, checkpoints,
   recovery, event reporting, and execution of authorized commands.
5. **The website is a control surface.** Accounts, devices, published collections, share links,
   transfers, permissions, activity, and controls. Website pause/resume/cancel/retry commands are
   *pending* until the relevant agent acknowledges them; the UI must show pending vs acknowledged vs
   completed accurately.
6. **Recipients download through the agent.** Share links let recipients inspect permitted metadata
   and download via the local agent (reliable, resumable). Browser-only download is optional.
7. **Self-hosted works without a cloud account.** Local and self-hosted usage must not depend on the
   cloud control plane.
8. **Availability.** An offline publisher cannot serve files unless an always-on self-hosted Dibyt
   host is configured.
9. **No arbitrary filesystem access.** Only manifest-backed, authorized collection files are served.

## 2. Decision register

| ID | Decision | Status | Notes |
|---|---|---|---|
| ADR-0001 | Modular monolith (C++ libs + thin apps) | Accepted | Since the layout refactor: one shared library `src/common` (folders per area), `src/server`, and thin `apps/{client,server,api,dashboard}` (D-015). |
| ADR-0002 | SQLite as local metadata/state store | Accepted, implemented (Phase 02) | See [design/STORAGE.md](design/STORAGE.md). |
| ADR-0003 | Control plane (HTTP) / data plane (TCP) separation | Accepted | Extended by D-002 to cover the cloud control plane. |
| ADR-0004 | Linux-first platform support | **Superseded in part** by D-004 | Recipients and publishers run the agent on their own machines. |
| ADR-0005 | Immutable manifest snapshots | Accepted | A published collection is a fixed manifest; changes produce a new manifest. |
| ADR-0006 | Containerized self-hosted deployment, non-root | Accepted | Applies to the self-hosted host and the cloud service, not to the user agent. |
| D-001 | Publishing only via local CLI/agent; no cloud upload | Accepted | Product direction §1.1–1.2. |
| D-002 | Cloud control plane stores metadata only; agents talk to it over HTTPS | Accepted | Design and API contracts in Phase 01/07. |
| D-003 | The "server" role becomes the agent's serving mode | Accepted | The existing `dibyt-server` daemon is the publisher-side/self-hosted data-plane host. The same agent can run on a publisher laptop or an always-on host. Smallest change from the prior single-server model. |
| D-004 | Agent must build and pass tests on Linux and Windows; macOS best-effort | Proposed | Existing code already abstracts Winsock. CI matrix in Phase 12. |
| D-005 | Website commands use a pending → acknowledged → completed/failed state machine | Accepted | Contract in Phase 01, delivery in Phase 08. |
| D-006 | Documentation must distinguish implemented, partial, stubbed, and planned | Accepted | Earlier "all sprints done" claims were removed in Phase 00. |
| D-007 | Cloud metadata database is PostgreSQL; agents keep local SQLite | Accepted (Phase 01) | Narrows U-003. The cloud API language/framework is still open. |
| D-008 | Agents receive commands by outbound HTTPS polling of the cloud | Accepted (Phase 01) | Resolves U-004. Works behind NAT and firewalls with no inbound port. WebSocket push may be added later without changing the command contract. |
| D-009 | v1 has no NAT traversal or relay; hybrid transfers need a reachable source | Accepted (Phase 01) | Resolves U-001 for v1. Reachable means same LAN, public IP or port forward, or an always-on self-hosted host. The UI must say "source unreachable" instead of failing silently. |
| D-010 | Data-plane auth: local access tokens (self-hosted), cloud-issued transfer grants validated by the publisher agent (hybrid) | Accepted (Phase 01) | No new crypto dependency. Grant mechanics in Phase 09. |
| D-011 | `contracts/v1/contract.json` is the canonical cross-language contract | Accepted (Phase 01) | C++ and TypeScript mirrors are tested against it. |
| D-012 | IDs are `<prefix>_<ULID>`; timestamps are RFC 3339 UTC with milliseconds | Accepted (Phase 01) | Time-ordered IDs give stable cursor pagination. IDs are never secrets. |
| D-013 | SQLite amalgamation fetched by CMake from a pinned URL with SHA3-256 verification, not vendored | Accepted (Phase 02) | Keeps the repo small; offline builds use `FETCHCONTENT_SOURCE_DIR_SQLITE3`. |
| D-014 | `synchronous=FULL` + WAL, fsync data before committing offsets | Accepted (Phase 02) | Costs a sync per checkpoint (every 1 MiB by default) in exchange for crash-safe progress. |
| D-016 | File bytes are pulled with `CHUNK_REQ` → `DATA_CHUNK`, one request in flight per session, one session per receiver worker | Accepted (Phase 04) | Simple flow control and bounded memory (≤ 1 MiB per session) with no window logic. Costs one round trip per chunk; pipelining can be added later without changing the messages. `LEASE_TASK_*` and `CHECKPOINT_ACK` stay unused: the receiver schedules and checkpoints locally. |
| D-017 | `CHUNK_REQ` names a file by manifest ID + exact manifest path | Accepted (Phase 04) | File IDs are a hash prefix and can repeat for identical files; the path is the manifest's primary key. The path is only a lookup key: the opened path comes from the manifest row, through `FilesystemJail`. |
| D-018 | The server checks a source file by size and modification time per chunk, and hashes in-order reads as it sends them, refusing the last chunk on a mismatch | Accepted (Phase 04) | Hashing the whole file before the first byte made large files hit the receiver's socket timeout (seen under load in tests). This way costs no extra disk read; out-of-order reads rely on the receiver's own SHA-256 check. |
| D-019 | Receiver no-overwrite uses a hard link (fails if the target exists); `--overwrite` uses one atomic rename | Accepted (Phase 04) | A file created in the destination during the transfer is never replaced. Filesystems without hard links fall back to check-then-rename (small race window). |
| D-015 | Layout: ten `libs/*` CMake libraries merged into one `dibyt_common` (`src/common/<area>/`), plus `dibyt_server` and `dibyt_api`; apps renamed to `apps/{client,server,api,dashboard}`; headers beside sources | Accepted (layout refactor) | Fewer targets and include paths with no behavior change. All applications (CLI, server, API, dashboard) and all existing functionality are kept. |

## 3. Conflicts with earlier documents

- The previous README/roadmap described a single self-hosted server that receivers fetch from, with no
  accounts or website-driven control. The product now adds an optional cloud control plane and treats
  the publisher's agent as the data-plane source (D-002, D-003). Self-hosted mode remains first-class.
- ADR-0004 (Linux-first) conflicts with recipients installing the agent on their own machines.
  Proposed correction: D-004.
- The earlier PRD lists peer-to-peer swarming as a non-goal. That still holds: "direct" here means one
  publisher-to-recipient connection, not swarming.

## 4. Unresolved decisions

| ID | Question | Needed by |
|---|---|---|
| U-001 | ~~NAT traversal for v1~~ Resolved by D-009 (not supported in v1; revisit relay after v1). | — |
| U-002 | Data-plane transport security: TLS library choice (OpenSSL vs mbedTLS) or token-only for loopback/LAN in early phases. | Phase 03/11 |
| U-003 | Cloud control-plane language/framework (database decided: D-007). | Phase 07 |
| U-004 | ~~Command delivery transport~~ Resolved by D-008 (polling). | — |
| U-005 | Share-link authorization model: per-link tokens, expiry, recipient device binding. | Phase 09 |
| U-006 | Dashboard hosting: same origin as cloud API or separate static host. | Phase 10 |
| U-007 | Privacy: does the cloud receive per-file paths/sizes/hashes for a collection, or only totals? (Default until decided: totals only, file list fetched from the publisher agent.) | Phase 09 |
