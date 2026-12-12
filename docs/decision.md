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
| D-020 | Each checkpoint stores the SHA-256 of the block it made durable (`task_blocks`); resume re-hashes staged blocks and keeps only the longest verified prefix | Accepted (Phase 05) | A byte counter alone is never proof of good data. Damaged or missing blocks (bad disk, edited file, a crash between write and commit) are rewound with `rewind_checkpoint` and downloaded again. This is the one place an offset moves backwards. Costs one extra read of the staged file per resume. |
| D-021 | A file task is `completed` only after its SHA-256 matched and it was moved into place, through `complete_task` with a live lease | Accepted (Phase 05) | Earlier, reaching full size marked the task done, so a crash before the move lost the file. On resume a completed file that is missing is fetched again, and a file already moved (crash after the move) is recognised by its hash. |
| D-022 | Pause and cancel from another process are a `requested_action` column polled by the running transfer every 100 ms; a transfer is owned by one process through an OS file lock (`<dest>/.dibyt-staging/<trf>.lock`) | Accepted (Phase 05) | No socket or IPC needed. The OS frees the lock when a process dies, so a crashed transfer can always be resumed. Commands are idempotent: pausing a paused transfer or canceling a canceled one succeeds and changes nothing; cancel wins over pause. |
| D-023 | Cancel deletes partial files and keeps files that already finished; pause keeps verified staged blocks | Accepted (Phase 05) | Finished files are complete and verified, so deleting them would only lose work. Canceled and completed transfers cannot be resumed. |
| D-024 | Only network errors and busy servers are retried (bounded exponential backoff with jitter, scheduler retry limit); integrity, security, storage and auth errors fail the transfer at once | Accepted (Phase 05) | Retrying a full disk or a wrong token cannot succeed. A failed transfer keeps its verified blocks for `dibyt resume`. |
| D-025 | The agent home (`~/.dibyt`, `DIBYT_HOME`, `--home`) holds `config`, an owner-only random `token` and `dibyt.db`; `dibyt-server` uses it unless `--db`/`DIBYT_DB_PATH` is given | Accepted (Phase 06) | Local mode needs no cloud account. Precedence: flags > environment > home config > defaults. Docker keeps using `DIBYT_DB_PATH`. |
| D-026 | The local HTTP API runs inside `dibyt-server`, binds `127.0.0.1` only, uses the same tokens as the data plane, and refuses non-loopback `Host` headers and unlisted `Origin` headers | Accepted (Phase 06) | One process to run. Host check blocks DNS-rebinding pages; exact-origin CORS (never `*`). Minimal HTTP/1.1: one request per connection, 16 KiB headers, 64 KiB bodies, served one at a time. The old "reject /data and /upload paths" rule was removed: no route accepts file bytes at all. |
| D-027 | Transfers stay in their destination's `.dibyt-staging/meta.db`; the agent database stores only `transfer:<id> -> destination` | Accepted (Phase 06) | Keeps each transfer's state next to its files (moves with the folder, works after a crash) while `transfers list`, `status` and the API can find every transfer. |
| D-028 | The local API offers pause/cancel but not resume/retry or publish | Accepted (Phase 06) | Resume runs a download in the calling process; publish must stay a local CLI action. Pause/cancel answer `200 applied` when no process runs the transfer, else `202 requested` (pending until the running process confirms by changing state). |
| D-029 | Cloud control plane (`apps/cloud`) is Node.js 24 + TypeScript with the `pg` driver and the built-in `node:http` server; no web framework | Accepted (Phase 07) | Resolves U-003. Shares the language with the dashboard and the contract TypeScript, runs `.ts` files directly (no build step), and keeps dependencies to one runtime package. SQL migrations are plain files with recorded checksums. |
| D-030 | Cloud secrets are opaque random tokens stored only as SHA-256 hashes; passwords use scrypt | Accepted (Phase 07) | Access token 15 min, refresh token 30 days with rotation; a reused refresh token revokes its session. Device credentials and share tokens are shown once. A leaked database does not reveal usable tokens. |
| D-031 | The cloud stores collection manifests as totals only (version, file count, total bytes), never paths, hashes or contents | Accepted (Phase 07) | Applies the U-007 default. Unknown fields are rejected, so an agent cannot send a file list by mistake. The file list stays on the publisher's agent. |
| D-032 | Every write accepts an `Idempotency-Key` (replayed for 24 h); auth routes are rate-limited per IP, other routes per account or device | Accepted (Phase 07) | Agents retry over unreliable networks without creating duplicates. Limits are in-process per instance; a shared limiter is needed only when running several instances. |
| D-033 | The agent syncs over outbound HTTPS long polling (one request at a time, the cloud holds a command poll open up to 25 s); no WebSocket in v1 | Accepted (Phase 08) | Applies D-008. Needs no inbound port and passes normal proxies. A new command wakes a waiting poll at once (inside one cloud process; other instances deliver at the next poll). The loop backs off 1 s to 60 s with jitter when the cloud is unreachable and stops on a rejected credential. |
| D-034 | OpenSSL is an optional build dependency used only for agent-to-cloud HTTPS; plain `http://` is accepted only for loopback | Accepted (Phase 08) | Narrows U-002: the cloud channel uses OpenSSL (system CA store or `cloud_ca_file`; certificate chain and host name checked; TLS 1.2+). Data-plane encryption stays open. Builds without OpenSSL still work in local mode. |
| D-035 | nlohmann/json 3.11.3 (pinned, hash-checked) parses cloud replies in the agent | Accepted (Phase 08) | Established single-header library instead of a hand-written JSON parser. |
| D-036 | Agent sync sends snapshots, not a stream of changes: each transfer report carries a version that only goes up; the cloud ignores older versions, accepts skipped states, and never changes a finished transfer | Accepted (Phase 08) | Correct after outages, restarts and late or repeated requests. Events are only an activity log: per-device sequence kept across restarts, queue of 1000 while offline, oldest dropped first. Changes are recorded locally first, so activity during an outage is kept. |
| D-037 | Commands go to the transfer's receiving device; the agent stores each command before acting and never runs a command ID twice | Accepted (Phase 08) | Expired, misaddressed, unknown and not-applicable commands are refused. Pause/cancel use the same call as `dibyt pause/cancel`; resume/retry run inside `dibyt-server` with the same engine call as `dibyt resume` and need `source_token_file` for downloads from a server. The cloud resends unanswered commands after 30 s, expires them at their TTL (delivered ones 60 s later), and expires open commands when a device is revoked. |
| D-038 | No `unpublish` command in v1 | Accepted (Phase 08) | Publishing and unpublishing stay local (product rule). The website's unpublish ends the collection and its shares in the cloud at once; since Phase 09 this also ends every transfer grant for new sessions (D-039), so the publisher stops serving that collection to share receivers. |
| D-039 | A share link is redeemed for a short-lived transfer grant (`dgr_` token, at most 24 h and never past the link's expiry); the publisher agent checks every grant live with the cloud (`/agent/grants/verify`) before opening a data-plane session | Accepted (Phase 09) | Resolves U-005. Applies D-010. Grants are stored as hashes. Revoking the link, unpublishing the collection or removing the publisher device ends grants for new sessions at once; a session already open finishes its current download. Each redeem counts against `max_downloads`. |
| D-040 | A grant session is scoped to one collection: other manifests and chunks answer "not found", and every opened file is checked against the granted collection | Accepted (Phase 09) | A link to one collection never reveals another collection on the same agent. Local access tokens keep full access as before. |
| D-041 | Shares carry `scope` (`download` or `view`) and `require_login`; a view-only link can be looked up but not redeemed, and a login-only link needs a linked device credential | Accepted (Phase 09) | Login means a device of any account linked to the cloud, so the cloud knows who downloaded. Device binding of a grant is recorded (`receiver_device_id`) but not enforced on the data plane in v1. |
| D-042 | Share tokens travel only in the URL fragment (`/share#dsh_…`) and in request bodies, never in a query string or path | Accepted (Phase 09) | Browsers do not send the fragment to servers, so tokens stay out of access logs and `Referer`. The public lookup shows only the collection name, totals, source status and link limits: no addresses, paths, emails or IDs. The share page is static with a strict CSP and no inline script. |
| D-043 | The publisher tells the cloud where receivers can reach it with an `advertise_endpoint` (host:port) sent in its heartbeat | Accepted (Phase 09) | Applies D-009: no NAT traversal, so the publisher states a reachable address. Redeem answers 409 "source unreachable" when the publisher is offline, stale (no heartbeat for 24 h) or has no address. The address is given only to receivers who redeem. |
| D-044 | `dibyt fetch --share` saves the grant token next to the transfer (`.dibyt-staging/grant_token`, owner-only) so `dibyt resume` works; `--files` selects paths or folders inside the collection | Accepted (Phase 09) | Applies U-007 (totals only in the cloud): the file list comes from the publisher agent over the data plane. Unknown selected paths fail before any download. A resumed share download is refused once the grant ends. Data-plane traffic is still not encrypted (U-002, Phase 11). |
| D-045 | The cloud serves the built web dashboard on its own origin (`DASHBOARD_DIR`); every file is read into memory at start, paths without a file extension get `index.html`, and pages carry the same strict CSP as the share page | Accepted (Phase 10) | Resolves U-006. One origin means no CORS setup and no token sent to a second host. Request paths never reach the filesystem. `/api/*` never falls back to the page. Hashed `assets/` files are cached for a year; `index.html` is revalidated. |
| D-046 | A browser request whose `Origin` host equals the request's `Host` is accepted without being listed in `ALLOWED_ORIGINS` | Accepted (Phase 10) | Browsers send `Origin` on same-origin POSTs. Before this, the dashboard's and the Phase 09 share page's POSTs were refused in a real browser (tests used the CLI). Other sites still need to be listed. |
| D-047 | Browser sessions keep the access token in memory only and the refresh token in `sessionStorage` (it ends with the tab); parallel 401s share one refresh | Accepted (Phase 10) | Refresh tokens rotate and a reused one ends the session (D-030), so two refreshes at once would sign the user out. A script on the page could read `sessionStorage`; this is limited by the CSP (no inline or foreign scripts) and React's escaping (no `innerHTML`). An HttpOnly cookie needs CSRF protection and is left for later. |
| D-048 | The dashboard polls (transfer detail every 3 s, lists every 5–15 s, only while the tab is visible); commands are offered only for states the contract allows, need a confirmation, and show `pending`/`delivered` as not confirmed until the agent acknowledges | Accepted (Phase 10) | No push channel is needed for v1. The cloud checks the state again (409), and the agent checks it before acting (D-037). One open command per transfer at a time in the UI avoids racing commands. Overview counts come from the first page of each list and show "50+" when there are more. |
| D-049 | The dashboard uses React Router (library mode); tests use Testing Library with jsdom, and the API client is also tested against the real cloud and PostgreSQL (`test/run-with-cloud.sh`) | Accepted (Phase 10) | Established libraries instead of a hand-made router. The dashboard needs Node 22.22 or newer (CI and the image use Node 24). The old local-agent status preview is kept as a panel on the Settings page. |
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
| U-002 | Data-plane transport security (the cloud channel uses OpenSSL, D-034): TLS for DFP/1 or token-only for loopback/LAN. | Phase 11 |
| U-003 | ~~Cloud control-plane language/framework~~ Resolved by D-029 (Node.js + TypeScript, PostgreSQL). | — |
| U-004 | ~~Command delivery transport~~ Resolved by D-008 (polling). | — |
| U-005 | ~~Share-link authorization model~~ Resolved by D-039..D-042 (per-link tokens redeemed for short-lived grants checked live by the publisher). | — |
| U-006 | ~~Dashboard hosting~~ Resolved by D-045 (same origin as the cloud API). | — |
| U-007 | ~~Privacy of file lists~~ Resolved by D-031 and D-044: the cloud keeps totals only; receivers get the file list from the publisher agent. | — |
