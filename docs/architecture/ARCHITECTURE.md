# System Architecture — Dibyt (v1)

**Document status:** v1 architecture, as built (0.1.0). Contracts: [CONTRACTS.md](CONTRACTS.md). Decisions:
[decision.md](../decision.md).

> **Implementation status:** every component below is built and tested (see
> [ENDGAME-PLAN.md](../ENDGAME-PLAN.md) and [VALIDATION.md](../operations/VALIDATION.md)). Phase
> numbers show when each part was delivered. Not in v1: a relay, browser-only downloads, Windows.

---

## 1. Components and responsibilities

| Component | Location | Responsibility | Never does |
|---|---|---|---|
| **Agent / CLI** (C++) | `apps/client`, `src/common` | Scan and hash collections, build immutable manifests, serve authorized files (publisher), fetch, checkpoint, verify, and finalize (recipient), recover after crashes, emit events, execute authorized commands | Serve files outside a published manifest; act on unauthenticated commands |
| **Serving host** (C++) | `apps/server` | The agent's long-running serving mode. Runs on a publisher machine or an always-on self-hosted host (D-003) | Accept uploads from the cloud |
| **Local store** | `src/common/storage` (SQLite, Phase 02) | Agent-local collections, manifests, transfers, durable offsets, executed command IDs, event outbox | Get shared between machines |
| **Data-plane protocol** | `src/common/protocol`, `src/common/networking` | Framed binary TCP: handshake, manifest, leases, chunks, checkpoint acks | Carry control-plane metadata beyond the transfer |
| **Local API** (Phase 06) | `apps/api` | Loopback HTTP/JSON for the local CLI and a local dashboard: status, transfers, controls | Bind to non-loopback interfaces by default; carry file bytes |
| **Cloud control plane** (Phase 07) | `apps/cloud` (Node.js + TypeScript) | Accounts, devices, collection and share metadata, transfer snapshots, command queue, activity | Store or proxy file bytes |
| **Cloud database** (Phase 07) | PostgreSQL | Cloud metadata (D-007) | Hold file contents |
| **Dashboard** (Phase 10) | `apps/dashboard` (React) | Website for devices, collections, shares, transfers, history, and controls, with honest pending/acknowledged state | Talk to agents directly; claim a command is done before the agent acknowledges it |

Shared C++ code lives in one library, `src/common` (CMake target `dibyt_common`), grouped by folder:
top level (types, errors, contracts, version, logging, configuration), `manifest/` (scan, path
sanitization, SHA-256), `protocol/` (frame codec, typed payloads), `networking/` (sockets),
`storage/` (SQLite state, fsync helpers), `security/` (token auth, filesystem jail) and `transfer/`
(staging, checkpoints, task scheduler, engine, retry policy). `src/server` (`dibyt_server`) holds the
data-plane server. The applications in `apps/` stay thin: `client` (`dibyt`), `server`
(`dibyt-server`), `api` (`dibyt_api`) and `dashboard` (React).

## 2. Deployment modes

| Mode | Description | v1 support |
|---|---|---|
| **Local** | Publish and fetch on one machine through the CLI | Supported: `dibyt fetch --path` (copy) or `--collection` against a local `dibyt-server`. |
| **Self-hosted LAN** | Publisher agent or always-on host serves on a LAN; recipients connect by `host:port` + access token. No cloud account. | Supported (Phases 03–06) |
| **Hybrid** | Cloud control plane for accounts, devices, shares, and commands. Bytes go directly from the publisher's agent or self-hosted host to the recipient's agent. | Supported **only when the source is reachable** from the recipient: same LAN, public IP or port forward, or an always-on self-hosted host (D-009). Phases 07–10. |
| NAT traversal / hole punching | | **Not supported in v1** |
| Relay of file bytes | | **Not supported in v1** (optional future scope) |
| Browser-only download | | **Not supported in v1** |
| Cloud-side upload or storage of files | | **Never** (D-001) |
| Multi-source swarming | | **Not supported** |

An offline publisher cannot serve its collection. Recipients see the source as unavailable until it
comes back or an always-on self-hosted host is configured.

```mermaid
flowchart LR
    subgraph Cloud["Cloud control plane (metadata only)"]
        API["Cloud API"] --- PG[("PostgreSQL")]
        WEB["Dashboard (React)"] --> API
    end
    subgraph Pub["Publisher machine or self-hosted host"]
        PA["Dibyt agent (serving)"] --- PS[("SQLite")]
        FILES[("Collection files")] --> PA
    end
    subgraph Rec["Recipient machine"]
        RA["Dibyt agent (fetch)"] --- RS[("SQLite")]
        RA --> DEST[("Destination folder")]
    end
    PA -- "HTTPS: register, events, poll commands" --> API
    RA -- "HTTPS: register, events, poll commands" --> API
    PA == "TCP data plane: framed file bytes" ==> RA
```

The cloud never touches the thick data-plane edge. In self-hosted mode the cloud box is absent and the
agents work the same way, using locally issued tokens.

## 3. Plane rules

**Control plane** (HTTP/JSON: cloud API, local API)
- Configuration, registration, metadata, commands, events, and status.
- Never routes, proxies, or buffers file contents. Requests to bulk-data paths are rejected.

**Data plane** (Dibyt framing protocol over TCP, [PROTOCOL.md](../protocol/PROTOCOL.md))
- Handshake with token or grant, then manifest, task leases, chunks, and checkpoint acks.
- Bounded frames (16 MiB), bounded workers, timeouts, and handling of partial reads and writes.
- Always inside TLS 1.3; the receiver pins the publisher's certificate fingerprint (D-050..D-052).

## 4. Hybrid flow: share and download

```mermaid
sequenceDiagram
    autonumber
    actor P as Publisher
    participant PA as Publisher agent
    participant C as Cloud API
    actor R as Recipient
    participant RA as Recipient agent

    P->>PA: dibyt publish ./data
    PA->>PA: scan, SHA-256, immutable manifest (SQLite)
    PA->>C: collection.published (metadata only)
    P->>C: create share link (website)
    R->>C: open share link, view permitted metadata
    R->>RA: dibyt fetch <share link>
    RA->>C: request transfer grant
    C-->>RA: grant + source data endpoint
    RA->>PA: HANDSHAKE_REQ (grant)
    PA->>C: validate grant
    PA-->>RA: HANDSHAKE_RESP, MANIFEST_RESP
    loop parallel workers
        PA-->>RA: DATA_CHUNK
        RA->>RA: write staging, fsync, commit offset
        RA-->>PA: CHECKPOINT_ACK
    end
    RA->>RA: verify SHA-256, atomic rename
    RA->>C: transfer.state_changed (completed)
```

## 5. Command flow: website pause

```mermaid
sequenceDiagram
    autonumber
    actor U as User (website)
    participant C as Cloud API
    participant A as Target agent
    U->>C: POST pause (transfer trf_...)
    C-->>U: command cmd_... state=pending (shown as "requested")
    A->>C: poll commands
    C-->>A: cmd_... (state -> delivered)
    A->>A: check target, expiry, dedup, applicability
    A->>C: command.state_changed acknowledged
    A->>A: pause transfer (durable checkpoint)
    A->>C: transfer.state_changed paused, command completed
    C-->>U: shows "paused (confirmed)"
```

## 6. Trust boundaries

```mermaid
flowchart TB
    subgraph TB1["Boundary A: recipient machine"]
        RA[Recipient agent]
    end
    subgraph TB2["Boundary B: publisher machine"]
        PA[Publisher agent] --> FS[(Collection root only)]
    end
    subgraph TB3["Boundary C: cloud"]
        API[Cloud API]
    end
    BROWSER[User browser] -->|session auth| API
    RA <-->|device credential, HTTPS| API
    PA <-->|device credential, HTTPS| API
    RA -->|grant/token, data plane| PA
```

| Boundary crossing | Untrusted input | Control |
|---|---|---|
| Network → publisher agent (data plane) | Frames, tokens, task/offset claims | Frame limits, handshake auth, manifest-only file access, `FilesystemJail` |
| Publisher → recipient agent | Manifest paths, chunk bytes | Path sanitization, staging + SHA-256 before finalize |
| Cloud → agent | Commands | Device-authenticated session, target check, expiry, dedup, local applicability |
| Agent → cloud | Events, snapshots | Device authentication; per-device sequence; cloud treats agent data as reports, not authority over other devices |
| Browser → cloud | API requests | Account session, ownership checks, rate limits |

Full threat list: [THREAT_MODEL.md](../security/THREAT_MODEL.md).

## 7. Scalability principles

Target: 10–100 concurrent peer connections per serving agent on commodity hardware.
1. **Bounded thread pools.** No thread per connection. Workers are capped by configuration.
2. **Bounded buffers.** 64 KiB default chunks; frames at most 16 MiB.
3. **Dynamic work leases.** Workers lease the next task instead of binding files to connections.
4. **Lease expiry.** A dropped or hung worker's lease expires and the task is reassigned.
5. **Backpressure.** Reads pause when disk writes saturate.
