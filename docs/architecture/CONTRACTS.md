# Dibyt Cross-Component Contracts — v1

**Contract version:** 1. Machine-readable source: [`contracts/v1/contract.json`](../../contracts/v1/contract.json).
**Implementations:** C++ `src/common/contracts.hpp`, TypeScript
`apps/dashboard/src/contracts.ts`. Contract tests (`ContractV1Test`, `contracts.test.ts`) fail if
either drifts from the JSON.

> **Implementation status:** Only the shared enums, state machines, IDs, error codes, and timestamp
> format exist in code. The HTTP APIs, events, and commands described below are specifications for
> Phases 03–10. Nothing here is served yet.

---

## 1. Versioning

| Surface | Rule |
|---|---|
| Contract | `contract_version` integer. Additive changes keep the version; renames, removals, or semantic changes bump it and add `contracts/v<N>/`. |
| HTTP APIs (local and cloud) | Path-versioned (`/api/v1`). Within v1, changes are additive only. Clients ignore unknown fields. |
| Data-plane protocol | 16-bit `version` in every frame header (currently `1`). The handshake rejects an unsupported version with `ERROR_ABORT` and `protocol_violation`. See [PROTOCOL.md](../protocol/PROTOCOL.md). |
| Agent ↔ cloud | Agent sends `agent_version` and `contract_version` on registration and every sync. The cloud refuses an unsupported `contract_version` with `409 conflict`. |

## 2. Identifiers

Format: `<prefix>_<ULID>`. A ULID is 26 uppercase Crockford base32 characters: a 48-bit millisecond
timestamp, then 80 random bits. IDs sort by creation time, which also gives stable pagination order.

| Entity | Prefix | Issued by |
|---|---|---|
| Account | `acc` | Cloud |
| Device | `dev` | Cloud on registration; local agent in self-hosted mode |
| Collection | `col` | Publisher agent |
| Manifest | `man` | Publisher agent (one per immutable snapshot) |
| Share | `shr` | Cloud (hybrid) or publisher agent (self-hosted) |
| Transfer | `trf` | Recipient agent |
| Event | `evt` | Emitting component |
| Command | `cmd` | Cloud |

IDs identify things. They never authorize anything. Share tokens and device credentials are separate
secrets (§8).

## 3. Common API conventions

- **Timestamps:** RFC 3339 UTC with milliseconds, e.g. `2026-12-10T08:30:05.042Z`. No local offsets.
- **Sizes:** integer bytes (`*_bytes`). **Hashes:** lowercase hex SHA-256 (`sha256`).
- **Field names:** `snake_case`. **Enums:** lowercase strings from the contract JSON.
- **Pagination:** `GET ...?limit=<1..200, default 50>&cursor=<opaque>`. Response:
  `{"items": [...], "next_cursor": "<opaque>" | null}`. Ordered by ID, newest first.
- **Errors:** non-2xx responses carry
  `{"error": {"code": "<wire code>", "message": "<human text>", "request_id": "<id>"}}`.

| Wire code | HTTP status |
|---|---|
| `invalid_argument` | 400 |
| `unauthorized` | 401 |
| `forbidden`, `security_violation` | 403 |
| `not_found` | 404 |
| `conflict` | 409 |
| `expired` | 410 |
| `integrity_mismatch`, `source_mutated` | 422 |
| `rate_limited` | 429 |
| `storage_error`, `internal_error` | 500 |
| `network_error`, `protocol_violation`, `lease_expired` | 502 (when surfaced over HTTP) |

## 4. Resource schemas (v1)

Required fields only. Optional fields are marked `?`.

```text
Device      { id, account_id?, name, platform, agent_version, contract_version,
              last_seen_at?, data_endpoint? }            // online = last_seen_at within 90 s
Collection  { id, name, publisher_device_id, current_manifest_id, file_count,
              total_bytes, published_at, unpublished_at? }
Manifest    { id, collection_id, version, created_at, file_count, total_bytes,
              files?: [{ path, size_bytes, sha256 }] }   // files: see U-007
Share       { id, collection_id, created_by, created_at, expires_at?,
              max_downloads?, download_count, revoked_at? }
Transfer    { id, collection_id, manifest_id, source_device_id, destination_device_id,
              share_id?, state, bytes_total, bytes_verified, bytes_durable?, files_total,
              files_verified, created_at, updated_at, reported_at?, error?: { code, message } }
Command     { id, type, transfer_id, target_device_id, issued_by, state,
              created_at, expires_at, delivered_at?, acknowledged_at?, finished_at?,
              result?: { code, message } }
Event       { id, type, device_id, sequence, occurred_at,
              transfer_id?, command_id?, collection_id?, data: {} }
```

- **Event ordering:** `sequence` is a per-device, strictly increasing integer. The cloud de-duplicates
  by `id` and orders by `(device_id, sequence)`.
- **Transfer reports:** the receiving agent sends the whole transfer as a snapshot with a `version`
  that only goes up. The cloud ignores a version it already has (late or repeated request) and
  never changes a `completed` or `canceled` transfer (D-036).
- **Transfer progress:** `bytes_verified` counts only complete files whose SHA-256 was checked.
  `bytes_durable` (optional in reports) also counts the bytes already stored safely for files still
  in progress, so `bytes_verified <= bytes_durable <= bytes_total`.
- **Event types:** `device.online`, `device.offline`, `collection.published`,
  `collection.unpublished`, `transfer.created`, `transfer.state_changed`, `transfer.progress`,
  `command.state_changed`.

## 5. Transfer state machine

```mermaid
stateDiagram-v2
    [*] --> queued
    queued --> connecting
    queued --> paused
    connecting --> transferring
    connecting --> paused
    connecting --> failed
    transferring --> connecting: connection lost, auto-retry
    transferring --> verifying
    transferring --> paused
    transferring --> failed
    verifying --> completed
    verifying --> failed
    paused --> queued: resume
    failed --> queued: retry
    queued --> canceled
    connecting --> canceled
    transferring --> canceled
    verifying --> canceled
    paused --> canceled
    failed --> canceled
    completed --> [*]
    canceled --> [*]
```

- Terminal: `completed`, `canceled`. A `failed` transfer stays retryable until it is canceled.
- `completed` is only reachable from `verifying`. Every file must pass SHA-256 against the manifest.
- The recipient agent owns this state. Others only observe it (§7).

## 6. Command lifecycle

Commands are website-initiated requests to an agent: `pause`, `resume`, `cancel`, `retry`.

```mermaid
stateDiagram-v2
    [*] --> pending: cloud records command
    pending --> delivered: agent fetched it
    pending --> expired: TTL passed before delivery
    delivered --> acknowledged: agent validated and accepted
    delivered --> rejected: not applicable / unauthorized
    delivered --> expired: agent saw expires_at passed
    acknowledged --> completed: transfer reached target state
    acknowledged --> failed: execution error
    completed --> [*]
    failed --> [*]
    rejected --> [*]
    expired --> [*]
```

| Command | Applies when transfer is | Target state |
|---|---|---|
| `pause` | queued, connecting, transferring | paused |
| `resume` | paused | queued |
| `cancel` | any non-terminal state | canceled |
| `retry` | failed | queued |

Rules:
1. **ID and dedup:** the command `id` is the idempotency key. The agent persists each executed command
   ID with its result. A redelivered command returns the stored result and is not run again.
2. **Expiry:** `expires_at = created_at + 600 s` by default. The cloud marks undelivered commands
   `expired`. The agent rejects any command past `expires_at` with `expired`.
3. **Authorization:** the cloud only creates commands for transfers that involve a device owned by the
   issuing account. The agent accepts a command only when `target_device_id` is itself, the command
   arrived over its authenticated cloud session, and the transfer exists locally.
4. **Applicability:** the agent checks the table above against its *local* transfer state. If the
   command no longer applies, the agent replies `rejected` with `conflict`.
5. **Delivery:** the agent long-polls `POST /agent/commands/poll` over outbound HTTPS (D-008, D-033) and
   reports each step with `POST /agent/commands/{id}/state`, one transition at a time. It also logs a
   `command.state_changed` event. The cloud resends a delivered command that got no answer after 30 s;
   the agent answers a repeat with its stored result and never runs it twice.
6. **UI honesty:** the dashboard shows `pending` and `delivered` as *requested*, not done. It shows
   success only at `acknowledged` (accepted) or `completed` (done).

## 7. Source of truth

| Data | Authoritative owner | Others hold |
|---|---|---|
| File bytes and on-disk verification | Recipient agent (verified chunks and SHA-256) | Nothing. The cloud never stores bytes. |
| Transfer state and durable offsets | Recipient agent's local SQLite | Cloud: last reported snapshot with `reported_at` |
| Collection contents and manifest | Publisher agent | Cloud: published metadata copy |
| Accounts, devices, shares, command records | Cloud (hybrid) or local agent (self-hosted) | Agents: cached credentials and config |
| Command execution result | Target agent | Cloud: reported state |

If the cloud and an agent disagree on transfer state, the agent wins and the cloud updates its copy
on the next report.

## 8. Data-plane authorization

- **Self-hosted / LAN:** the publisher agent issues access tokens locally. The recipient presents a
  token in `HANDSHAKE_REQ`, and the publisher checks it against its local token store.
- **Hybrid:** the cloud issues a short-lived *transfer grant* for a share. The recipient presents it in
  `HANDSHAKE_REQ`. The publisher agent validates it with the cloud before serving the manifest. The
  grant binds share, collection, manifest, and recipient device.
- In both modes the publisher serves only files listed in the authorized manifest. Paths come from the
  manifest, never from the request.
- Share tokens and grants are secrets. They are stored hashed, never logged, and never embedded in IDs.
