# Local State Storage

The agent keeps its local state in one SQLite database. Code: `src/common/storage`. File contents are
never stored in SQLite. Only metadata, progress, and leases are.

## Location and permissions

- `dibyt fetch` currently uses `<dest>/.dibyt-staging/meta.db`. A per-user agent data directory comes
  with the agent configuration in Phase 06.
- On POSIX the file is created owner-only (`0600`), and SQLite gives its `-wal`/`-shm` files the
  same mode. Keep the parent directory private to the agent's user.

## Schema (version 2)

| Table | Purpose |
|---|---|
| `metadata` | Key/value agent settings (e.g. device ID) |
| `collections` | Published collections and their local root path |
| `manifests`, `manifest_files` | Immutable manifest snapshots: path, size, SHA-256 per file |
| `transfers` | One row per transfer; `state` is checked against the contract v1 state names |
| `tasks` | One row per file in a transfer: durable offset, status, lease owner/expiry, fence generation, retries |
| `task_blocks` | (v2) One row per durable block of a task: start, end and SHA-256 of the bytes in that block |

Version 2 also adds `transfers.source` (`host:port` or the local source folder, used by resume) and
`transfers.requested_action` (`''`, `pause` or `cancel`, set by another process).

Constraints carry the invariants. Foreign keys cascade, `durable_offset <= total_size`,
`bytes_verified <= bytes_total`, SHA-256 is exactly 64 hex characters, and each path is unique per
manifest and per transfer. Tables are `STRICT`. All values go through bound parameters.

## Durability

| Setting | Value | Why |
|---|---|---|
| `journal_mode` | `WAL` | Readers do not block the writer |
| `synchronous` | `FULL` | WAL is synced on every commit, so a committed checkpoint survives power loss |
| `foreign_keys` | `ON` | Referential integrity |
| `busy_timeout` | 5 s | Waits for another connection's lock instead of failing |

Checkpoint order (`CheckpointStream`): write bytes → flush stream → `fsync` the staging file
(`FlushFileBuffers` on Windows) → commit the new offset in SQLite → only then may progress be
acknowledged. Finalization syncs the file before the atomic rename and syncs the directory after it
(POSIX). `commit_block` stores the block's SHA-256 and the new offset in one transaction; the block must
start at the current offset. `update_checkpoint` rejects a lower offset with `conflict`. The only way
back is `rewind_checkpoint`, used when resume finds a staged block whose hash no longer matches: it
deletes that block and every later one.

A task is marked `completed` only after the whole file's SHA-256 matched and the file was moved into
place (`TaskScheduler::complete_task`), never because its offset reached the file size.

### Crash boundaries

The receiver's verified blocks are authoritative. Whatever the sender believes, a resume starts at
the end of the last block whose SHA-256 still matches the staged file.

| Crash point | State on disk | Recovery |
|---|---|---|
| Before bytes are written | Staging file at committed offset `O` | Re-hash blocks up to `O`, resume at `O` |
| During write / before `fsync` | Staging file may hold bytes past `O` | Truncate to `O`, resume |
| After `fsync`, before SQLite commit | Bytes durable, offset still `O` | Truncate to `O`, resend (no corruption, some rework) |
| After commit, before ack reaches sender | Offset `O'` committed | Recipient presents `O'`; sender seeks forward |
| After the full-file check, before the move | Complete staged file, task not completed | Blocks verify; final SHA-256 checked again; moved |
| After the move, before `complete_task` | Final file present, no staged file | Final file's SHA-256 matches the manifest: marked completed |
| Staged file damaged or shortened | Block hash mismatch | Rewind to the last good block, download the rest |

### Integrity

Files are written to `<dest>/.dibyt-staging/` under temporary names. A file is moved into place only
after its full SHA-256 matches the manifest. The move is an atomic rename within the same filesystem.
On a mismatch the staged file is deleted and the task fails.

## Pause, resume, cancel

| Command | What happens | What stays on disk |
|---|---|---|
| `pause` (or Ctrl+C) | Workers stop after their current chunk, sync and commit what they wrote, and give their leases back. State becomes `paused`. | Verified staged blocks and every finished file |
| `resume` | Allowed from `paused`, `failed`, or a transfer whose process died. The source manifest is fetched again and must be the same version; every staged block is re-hashed; finished files are checked. Only missing or damaged data is downloaded. | Same as a normal run |
| `cancel` | Workers stop; every `.part` file of the transfer is deleted. State becomes `canceled` and cannot be resumed. | Files that already finished (they are complete and verified) |

Guarantees:

- A file appears at its final path only after its full SHA-256 matched the manifest.
- Progress counts only bytes covered by a block whose hash was committed after `fsync`.
- Each transfer is run by one process at a time (an OS file lock in `.dibyt-staging`). The OS
  releases the lock if the process dies, so a crash never blocks a later resume.
- Repeating a command is safe: pausing a paused transfer or canceling a canceled one succeeds and
  changes nothing. Cancel wins over pause. Completed transfers refuse all three commands.
- Commands from another process are stored in `transfers.requested_action`; the running process
  checks it every 100 ms. If no process is running, `pause` and `cancel` update the state directly.

## Concurrency

One `Database` object wraps one connection guarded by a recursive mutex. A `Transaction` holds that
mutex until it commits or is destroyed, so threads cannot interleave statements inside another
thread's transaction. Nested transactions become savepoints. Write transactions use
`BEGIN IMMEDIATE`. Separate connections or processes coordinate through SQLite file locks and
`busy_timeout`.

Leases and fence generations are written to `tasks` before a lease is handed out. After a restart,
`TaskScheduler::restore_session` reloads tasks. Leases from the dead process become pending again,
durable offsets are kept, and new fence generations start above the highest persisted one, so stale
workers stay fenced out.

## Migrations

Migrations are forward-only, numbered from 1, and tracked in `PRAGMA user_version`. Each one runs in
its own transaction: a failing migration rolls back and leaves the previous version intact. A
database written by a newer schema is refused rather than modified. Never edit a released migration.
Append a new one instead.

## Backup, restore, recovery

- **Backup (online):** `Database::backup_to(path)` uses the SQLite online backup API and is safe while
  the agent runs. With the CLI: `sqlite3 meta.db ".backup backup.db"`.
- **Restore:** stop the agent, replace `meta.db` with the backup, delete any `meta.db-wal` and
  `meta.db-shm`, then start the agent. Transfers resume from the restored offsets. Staging files
  longer than the restored offset are truncated on resume.
- **Crash recovery:** automatic. SQLite replays the WAL on open, and `CheckpointStream` truncates each
  staging file back to its last committed offset.
- **Corruption check:** `Database::check_integrity()` (`PRAGMA integrity_check`).

## Dependency

The SQLite 3.55.0 amalgamation is fetched by CMake (`FetchContent`) from a pinned URL and verified
with its published SHA3-256 hash. For offline builds, set `FETCHCONTENT_SOURCE_DIR_SQLITE3` to an
extracted copy of the same archive.
