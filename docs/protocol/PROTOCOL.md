# Dibyt Wire Protocol Specification (DFP/1)

**Protocol Name:** Dibyt Framing Protocol  
**Current Version:** 1 (`0x0001`)  
**Byte Order:** Big-Endian (Network Byte Order)  
**Status:** Canonical Data-Plane Specification

---

## 1. Frame Envelope Layout

Every frame on the wire begins with an immutable, fixed 24-byte envelope header:

```text
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|       Magic: 'D' 'B' 'Y' 'T' (0x44 0x42 0x59 0x54)           |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|   Version (uint16_t)          |   Message Type (uint16_t)     |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|   Flags (uint16_t)            |   Status Code (uint16_t)      |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                       Request ID (uint32_t)                   |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                       Payload Length (uint32_t)               |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                       CRC32 Checksum (uint32_t)               |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                       Payload (0 .. N bytes)                  |
|                                ...                            |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
```

### Exact Envelope Field Widths:
- `magic` (4 bytes): `0x44425954` (`"DBYT"`)
- `version` (2 bytes): `0x0001`
- `msg_type` (2 bytes): Command or response enumeration
- `flags` (2 bytes): Bitmask (`0x0001` = End of Stream, `0x0002` = Compressed)
- `status_code` (2 bytes): `0x0000` = OK / Success; non-zero = error
- `request_id` (4 bytes): Monotonically increasing request correlation ID
- `payload_length` (4 bytes): Payload byte length (bounded: $\le 16\text{ MiB}$)
- `crc32` (4 bytes): CRC32 digest computed over payload bytes (0 for empty payload)

Total Header Size: **24 bytes**.

---

## 2. Message Types Catalogue

| Code (Hex) | Name | Direction | Description |
|---|---|---|---|
| `0x0001` | `HANDSHAKE_REQ` | Client -> Server | Client version, capabilities, and worker authentication token. |
| `0x0002` | `HANDSHAKE_RESP` | Server -> Client | Version acceptance, negotiated parameters, server session ID. |
| `0x0010` | `MANIFEST_REQ` | Client -> Server | Request the latest manifest of a collection by collection ID. |
| `0x0011` | `MANIFEST_RESP` | Server -> Client | Collection catalog, file counts, and file digests. |
| `0x0020` | `LEASE_TASK_REQ` | Client -> Server | Worker requests next transferable task lease. |
| `0x0021` | `LEASE_TASK_RESP`| Server -> Client | Task assignment: File ID, relative path, size, hash, lease TTL. |
| `0x0030` | `DATA_CHUNK` | Server -> Client | Binary chunk containing task ID, byte offset, chunk size, and bytes. |
| `0x0031` | `CHECKPOINT_ACK`| Client -> Server | Receiver confirms durable flush offset on disk. |
| `0x0040` | `HEARTBEAT` | Bi-directional | Keepalive and active lease TTL extension. |
| `0x00FF` | `ERROR_ABORT` | Bi-directional | Error reply or session termination (payload in section 5). |

Implemented in `dibyt-server` today: `HANDSHAKE_*`, `MANIFEST_*`, `HEARTBEAT`, `ERROR_ABORT`. `LEASE_TASK_*`, `DATA_CHUNK` and `CHECKPOINT_ACK` are reserved for remote transfer; the server answers them with `protocol_violation` and closes.

---

## 3. Limits & Security Invariants

1. **Pre-Allocation Bounds:** The receiver reads the 24-byte header first. If `payload_length > 16777216` (16 MiB), the socket connection is aborted immediately without allocating a payload buffer.
2. **Endianness Stability:** All multi-byte integers are serialized with explicit bit shifting (`>> 24`, `>> 16`, etc.) ensuring identical wire bytes across x86, ARM, big-endian, and little-endian architectures. Native C++ struct copying (`memcpy`) over sockets is forbidden.
3. **Correlation:** Request IDs allow asynchronous pipelining of multiple task frames over a single TCP stream.
4. **Request ordering:** Within a session, every client request ID (including the handshake's) must be strictly greater than the previous one. A repeated or smaller ID is a `protocol_violation` and closes the session. Responses echo the request ID.

---

## 4. Session Lifecycle (implemented)

1. Client connects. The server allows `max_connections` concurrent sessions (default 16); an extra connection receives `ERROR_ABORT rate_limited` ("server busy") and is closed.
2. The first frame must be `HANDSHAKE_REQ` within the handshake timeout (default 5 s) and at most **4 KiB** of payload. Anything else (wrong type, bad magic, CRC mismatch, oversize, malformed payload) gets an `ERROR_ABORT` and the connection is closed; a silent client is closed when the timeout expires.
3. The server checks that `[min_version, max_version]` contains 1 (`protocol_violation` otherwise) and verifies the token in constant time (`unauthorized` otherwise). Tokens are never logged.
4. The server replies `HANDSHAKE_RESP` with a new session ID.
5. Requests (at most **64 KiB** of payload each) are served until the client disconnects, sends `ERROR_ABORT`, is idle longer than the idle timeout (default 30 s), or the server stops. On stop, the server unblocks and closes every session before returning.
6. `MANIFEST_REQ` errors that leave the session open: `not_found` (unknown collection or no manifest), `invalid_argument` (malformed request or manifest above 16 MiB), `storage_error`. All other errors close the session.

## 5. Payload Encodings

Integers are big-endian. `str` is a `u32` byte length followed by that many UTF-8 bytes. Decoders reject truncated payloads, fields above their limit, and trailing bytes.

| Message | Fields, in order | Limits |
|---|---|---|
| `HANDSHAKE_REQ` | `u16 min_version`, `u16 max_version`, `str client_name`, `str token` | name 128 B, token 512 B |
| `HANDSHAKE_RESP` | `u16 version`, `str session_id`, `u32 max_request_bytes`, `u32 idle_timeout_ms` | session ID `ses_` + 32 hex |
| `MANIFEST_REQ` | `str collection_id` | 1–128 B |
| `MANIFEST_RESP` | `str collection_id`, `str manifest_id`, `str name`, `u32 version`, `u64 total_size_bytes`, `u32 file_count`, then per file: `str file_id`, `str relative_path`, `u64 size_bytes`, `str sha256` | IDs 128 B, path 4096 B, sha256 exactly 64 hex chars |
| `HEARTBEAT` | empty | |
| `ERROR_ABORT` | `str wire_code`, `str message`; header `status_code` = numeric code below | message 1024 B |

### Status codes (header `status_code` of `ERROR_ABORT`)

Values are stable and must not be renumbered. Wire codes come from `contracts/v1/contract.json`.

| Value | Wire code | Value | Wire code |
|---|---|---|---|
| 1 | `invalid_argument` | 8 | `lease_expired` |
| 2 | `network_error` | 9 | `not_found` |
| 3 | `protocol_violation` | 10 | `conflict` |
| 4 | `integrity_mismatch` | 11 | `internal_error` |
| 5 | `storage_error` | 12 | `unauthorized` |
| 6 | `security_violation` | 13 | `rate_limited` |
| 7 | `source_mutated` | | |

The protocol is unencrypted. Run it on loopback, a private network, or a VPN until TLS is added.
