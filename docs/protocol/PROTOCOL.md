# Dibyt Wire Protocol Specification (DFP/1)

**Protocol Name:** Dibyt Framing Protocol  
**Current Version:** 1 (`0x0001`)  
**Byte Order:** Big-Endian (Network Byte Order)  
**Status:** Canonical Data-Plane Specification

---

## 0. Transport: TLS 1.3

Every DFP/1 connection starts with a TLS 1.3 handshake (OpenSSL 3). Frames, tokens and file bytes travel
only inside TLS. The server has a P-256 key and a self-signed certificate, created on first start
(`<home>/tls/`, or `tls/` next to `--db`). The receiver does not use certificate authorities: it compares
the SHA-256 of the server's certificate with the pin it was given (the cloud returns it with a share
grant; self-hosted users pass `--fingerprint`). On a mismatch it closes the connection before sending
the handshake. Loopback connections may skip the pin. There is no plain-text mode and nothing to
negotiate. Builds without OpenSSL 3 skip TLS and may only use loopback addresses.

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
| `0x0030` | `DATA_CHUNK` | Server -> Client | Answer to `CHUNK_REQ`: the offset and the file bytes. |
| `0x0031` | `CHECKPOINT_ACK`| Client -> Server | Receiver confirms durable flush offset on disk. |
| `0x0032` | `CHUNK_REQ` | Client -> Server | Read part of one file of a published manifest (manifest ID, path, offset, length). |
| `0x0040` | `HEARTBEAT` | Bi-directional | Keepalive and active lease TTL extension. |
| `0x00FF` | `ERROR_ABORT` | Bi-directional | Error reply or session termination (payload in section 5). |

Implemented in `dibyt-server` today: `HANDSHAKE_*`, `MANIFEST_*`, `CHUNK_REQ` / `DATA_CHUNK`, `HEARTBEAT`, `ERROR_ABORT`. `LEASE_TASK_*` and `CHECKPOINT_ACK` are reserved and unused: the receiver leases tasks to its own workers and keeps its own checkpoints, so the server does not need them. The server answers reserved types (and a `DATA_CHUNK` sent by a client) with `protocol_violation` and closes.

---

## 3. Limits & Security Invariants

1. **Pre-Allocation Bounds:** The receiver reads the 24-byte header first. If `payload_length > 16777216` (16 MiB), the socket connection is aborted immediately without allocating a payload buffer.
2. **Endianness Stability:** All multi-byte integers are serialized with explicit bit shifting (`>> 24`, `>> 16`, etc.) ensuring identical wire bytes across x86, ARM, big-endian, and little-endian architectures. Native C++ struct copying (`memcpy`) over sockets is forbidden.
3. **Correlation:** Request IDs allow asynchronous pipelining of multiple task frames over a single TCP stream.
4. **Request ordering:** Within a session, every client request ID (including the handshake's) must be strictly greater than the previous one. A repeated or smaller ID is a `protocol_violation` and closes the session. Responses echo the request ID.

---

## 4. Session Lifecycle (implemented)

1. Client connects and runs TLS (section 0). The server allows `max_connections` concurrent sessions (default 16); an extra connection is closed before TLS (a build without TLS sends `ERROR_ABORT rate_limited` first). A client that does not finish TLS within the handshake timeout is closed.
2. The first frame must be `HANDSHAKE_REQ` within the handshake timeout (default 5 s) and at most **4 KiB** of payload. Anything else (wrong type, bad magic, CRC mismatch, oversize, malformed payload) gets an `ERROR_ABORT` and the connection is closed; a silent client is closed when the timeout expires.
3. The server checks that `[min_version, max_version]` contains 1 (`protocol_violation` otherwise) and verifies the token in constant time (`unauthorized` otherwise). Tokens are never logged.
4. The server replies `HANDSHAKE_RESP` with a new session ID.
5. Requests (at most **64 KiB** of payload each) are served until the client disconnects, sends `ERROR_ABORT`, is idle longer than the idle timeout (default 30 s), or the server stops. On stop, the server unblocks and closes every session before returning.
6. `MANIFEST_REQ` errors that leave the session open: `not_found` (unknown collection or no manifest), `invalid_argument` (malformed request or manifest above 16 MiB), `storage_error`. All other errors close the session.
7. `CHUNK_REQ` errors that leave the session open: `not_found` (manifest ID or path not in that manifest), `invalid_argument` (malformed request, offset past the end), `security_violation` (the file now resolves outside the published folder), `source_mutated` (the file changed since it was published), `storage_error`.

## 4a. File Serving (CHUNK_REQ)

The receiver downloads with several workers. Each worker opens its own session and sends one `CHUNK_REQ` at a time, then waits for the answer, so a session never has more than one chunk (at most **1 MiB**) in flight. This is the flow control: the server only reads a chunk when the receiver asks for it.

The server serves only files listed in a published manifest:

1. The request names a file by its exact path in the manifest. The server uses that path only to look up the manifest row (`manifest_files` primary key). A path that is not in the manifest, such as `../state.db` or a file that is in the folder but was not published, gets `not_found`.
2. The file is opened at the collection's published folder plus the path from the manifest row, through `FilesystemJail`. If a symlink now points outside the published folder, the answer is `security_violation`.
3. Changed files are refused:
   - When a file is first opened in a session, its size must equal the manifest size.
   - Every later chunk checks that the size and modification time are still the same.
   - Chunks read in order from offset 0 are hashed as they are sent. If the finished SHA-256 does not match the manifest, the **last** chunk is refused with `source_mutated`, so the receiver never gets the whole changed file.
   - Reads out of order (for example a resumed download) skip this hash. The receiver still checks SHA-256 itself before it accepts any file.

The receiver also treats the manifest as untrusted. It rejects:

- non-canonical paths (`a//b`, `./a`, `../a`, `/a`);
- backslashes, colons and control characters;
- paths inside `.dibyt-staging`;
- duplicates that differ only in ASCII case;
- a path used both as a file and as a folder;
- SHA-256 values that are not 64 lowercase hex characters;
- totals that do not add up.

Each file is written to `.dibyt-staging`, checked against its SHA-256, and then moved into place. With the default policy an existing file is never replaced (`conflict`); with `--overwrite` it is replaced in one atomic rename.

## 5. Payload Encodings

Integers are big-endian. `str` is a `u32` byte length followed by that many UTF-8 bytes. Decoders reject truncated payloads, fields above their limit, and trailing bytes.

| Message | Fields, in order | Limits |
|---|---|---|
| `HANDSHAKE_REQ` | `u16 min_version`, `u16 max_version`, `str client_name`, `str token` | name 128 B, token 512 B |
| `HANDSHAKE_RESP` | `u16 version`, `str session_id`, `u32 max_request_bytes`, `u32 idle_timeout_ms` | session ID `ses_` + 32 hex |
| `MANIFEST_REQ` | `str collection_id` | 1–128 B |
| `MANIFEST_RESP` | `str collection_id`, `str manifest_id`, `str name`, `u32 version`, `u64 total_size_bytes`, `u32 file_count`, then per file: `str file_id`, `str relative_path`, `u64 size_bytes`, `str sha256` | IDs 128 B, path 4096 B, sha256 exactly 64 hex chars |
| `CHUNK_REQ` | `str manifest_id`, `str relative_path`, `u64 offset`, `u32 length` | ID 1–128 B, path 1–4096 B, length 1 B – 1 MiB |
| `DATA_CHUNK` | `u64 offset` (echoes the request), `u32 length`, then that many bytes | at most 1 MiB; shorter than asked only at the end of the file |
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

Encryption and server identity come from TLS 1.3 with a pinned certificate (section 0). File integrity is
also checked end to end with SHA-256.
