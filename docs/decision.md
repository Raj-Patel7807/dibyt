# Dibyt Decision Log

This is the single source of truth for product direction and architecture decisions.
Detailed rationale for the original ADRs lives in
[decisions/01-ARCHITECTURE-DECISIONS.md](decisions/01-ARCHITECTURE-DECISIONS.md); new decisions are
recorded here first. Execution status lives in [ENDGAME-PLAN.md](ENDGAME-PLAN.md).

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
| ADR-0001 | Modular monolith (C++ libs + thin apps) | Accepted | Matches current tree (`libs/*`, `apps/*`). |
| ADR-0002 | SQLite as local metadata/state store | Accepted, **not implemented** | `libs/storage` is an in-memory mock today; real SQLite is Phase 02. |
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
| U-001 | NAT traversal: how does a recipient reach a publisher behind NAT without a relay? (Options: require reachable host/port forwarding for v1; self-hosted always-on host; later relay.) | Phase 01/04 |
| U-002 | Data-plane transport security: TLS library choice (OpenSSL vs mbedTLS) or token-only for loopback/LAN in early phases. | Phase 03/11 |
| U-003 | Cloud control-plane stack and database (language/framework, PostgreSQL vs SQLite). | Phase 07 |
| U-004 | Agent ↔ cloud command delivery: long-poll vs WebSocket. | Phase 08 |
| U-005 | Share-link authorization model: per-link tokens, expiry, recipient device binding. | Phase 09 |
| U-006 | Dashboard hosting: same origin as cloud API or separate static host. | Phase 10 |
