#include "common/storage/database.hpp"

#include <array>
#include <chrono>
#include <fstream>
#include <limits>

#include "sqlite3.h"

namespace dibyt::storage {

namespace contract = core::contract;
using core::ErrorCode;

namespace {

// ---- Schema ----------------------------------------------------------------
// Forward-only. Never edit a released migration; append a new one instead.

constexpr std::string_view kMigrationV1 = R"sql(
CREATE TABLE metadata (
    key   TEXT PRIMARY KEY NOT NULL,
    value TEXT NOT NULL
) STRICT;

CREATE TABLE collections (
    id               TEXT PRIMARY KEY NOT NULL,
    name             TEXT NOT NULL CHECK (length(name) > 0),
    root_path        TEXT NOT NULL DEFAULT '',
    total_size_bytes INTEGER NOT NULL CHECK (total_size_bytes >= 0),
    file_count       INTEGER NOT NULL CHECK (file_count >= 0),
    created_at       INTEGER NOT NULL
) STRICT;

CREATE TABLE manifests (
    id               TEXT PRIMARY KEY NOT NULL,
    collection_id    TEXT NOT NULL REFERENCES collections(id) ON DELETE CASCADE,
    version          INTEGER NOT NULL CHECK (version >= 1),
    total_size_bytes INTEGER NOT NULL CHECK (total_size_bytes >= 0),
    file_count       INTEGER NOT NULL CHECK (file_count >= 0),
    created_at       INTEGER NOT NULL,
    UNIQUE (collection_id, version)
) STRICT;

CREATE TABLE manifest_files (
    manifest_id   TEXT NOT NULL REFERENCES manifests(id) ON DELETE CASCADE,
    file_id       TEXT NOT NULL,
    relative_path TEXT NOT NULL CHECK (length(relative_path) > 0),
    size_bytes    INTEGER NOT NULL CHECK (size_bytes >= 0),
    sha256        TEXT NOT NULL CHECK (length(sha256) = 64),
    PRIMARY KEY (manifest_id, relative_path)
) STRICT;

CREATE TABLE transfers (
    id             TEXT PRIMARY KEY NOT NULL,
    collection_id  TEXT NOT NULL DEFAULT '',
    manifest_id    TEXT NOT NULL DEFAULT '',
    destination    TEXT NOT NULL,
    state          TEXT NOT NULL CHECK (state IN ('queued', 'connecting', 'transferring',
                       'verifying', 'paused', 'completed', 'failed', 'canceled')),
    bytes_total    INTEGER NOT NULL DEFAULT 0 CHECK (bytes_total >= 0),
    bytes_verified INTEGER NOT NULL DEFAULT 0
                       CHECK (bytes_verified >= 0 AND bytes_verified <= bytes_total),
    files_total    INTEGER NOT NULL DEFAULT 0 CHECK (files_total >= 0),
    files_verified INTEGER NOT NULL DEFAULT 0
                       CHECK (files_verified >= 0 AND files_verified <= files_total),
    error_code     TEXT NOT NULL DEFAULT '',
    created_at     INTEGER NOT NULL,
    updated_at     INTEGER NOT NULL
) STRICT;

CREATE INDEX idx_transfers_state ON transfers(state);

CREATE TABLE tasks (
    id               TEXT PRIMARY KEY NOT NULL,
    session_id       TEXT NOT NULL REFERENCES transfers(id) ON DELETE CASCADE,
    file_id          TEXT NOT NULL,
    relative_path    TEXT NOT NULL CHECK (length(relative_path) > 0),
    total_size       INTEGER NOT NULL CHECK (total_size >= 0),
    durable_offset   INTEGER NOT NULL DEFAULT 0
                         CHECK (durable_offset >= 0 AND durable_offset <= total_size),
    status           INTEGER NOT NULL DEFAULT 0 CHECK (status BETWEEN 0 AND 3),
    assigned_worker  TEXT NOT NULL DEFAULT '',
    lease_expires_at INTEGER NOT NULL DEFAULT 0,
    fence_generation INTEGER NOT NULL DEFAULT 0 CHECK (fence_generation >= 0),
    retry_count      INTEGER NOT NULL DEFAULT 0 CHECK (retry_count >= 0),
    updated_at       INTEGER NOT NULL,
    UNIQUE (session_id, relative_path)
) STRICT;

CREATE INDEX idx_tasks_session_status ON tasks(session_id, status);
)sql";

// v2 (Phase 05): where a transfer reads from, pause/cancel requests, and a SHA-256 per
// checkpointed block so a resume can prove which staged bytes are still intact.
constexpr std::string_view kMigrationV2 = R"sql(
ALTER TABLE transfers ADD COLUMN source TEXT NOT NULL DEFAULT '';
ALTER TABLE transfers ADD COLUMN requested_action TEXT NOT NULL DEFAULT ''
    CHECK (requested_action IN ('', 'pause', 'cancel'));

CREATE TABLE task_blocks (
    task_id      TEXT NOT NULL REFERENCES tasks(id) ON DELETE CASCADE,
    start_offset INTEGER NOT NULL CHECK (start_offset >= 0),
    end_offset   INTEGER NOT NULL CHECK (end_offset > start_offset),
    sha256       TEXT NOT NULL CHECK (length(sha256) = 64),
    PRIMARY KEY (task_id, start_offset)
) STRICT;
)sql";

// v3 (Phase 11): the TLS fingerprint a remote transfer pinned, so a resume checks the same server.
constexpr std::string_view kMigrationV3 = R"sql(
ALTER TABLE transfers ADD COLUMN source_fingerprint TEXT NOT NULL DEFAULT ''
    CHECK (source_fingerprint = '' OR length(source_fingerprint) = 64);
)sql";

constexpr std::array<Migration, 3> kMigrations{{{1, kMigrationV1}, {2, kMigrationV2}, {3, kMigrationV3}}};

constexpr std::string_view kTaskColumns =
    "id, session_id, file_id, relative_path, total_size, durable_offset, status, "
    "assigned_worker, lease_expires_at, fence_generation, retry_count";

constexpr std::string_view kTransferColumns =
    "id, collection_id, manifest_id, destination, state, bytes_total, bytes_verified, "
    "files_total, files_verified, error_code, created_at, updated_at, source, requested_action, source_fingerprint";

uint64_t now_epoch_sec() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
}

ErrorCode map_rc(int rc) noexcept {
    switch (rc) {
        case SQLITE_OK:
        case SQLITE_ROW:
        case SQLITE_DONE:
            return ErrorCode::kOk;
        case SQLITE_CONSTRAINT_PRIMARYKEY:
        case SQLITE_CONSTRAINT_UNIQUE:
            return ErrorCode::kConflict;
        case SQLITE_CONSTRAINT_FOREIGNKEY:
        case SQLITE_CONSTRAINT_CHECK:
        case SQLITE_CONSTRAINT_NOTNULL:
            return ErrorCode::kInvalidArgument;
        default:
            return ErrorCode::kStorageError;
    }
}

// Prepared statement with parameter binding. All SQL values go through bind().
class Statement {
public:
    Statement(sqlite3* db, std::string_view sql) {
        rc_ = sqlite3_prepare_v2(db, sql.data(), static_cast<int>(sql.size()), &stmt_, nullptr);
    }
    ~Statement() { sqlite3_finalize(stmt_); }
    Statement(const Statement&) = delete;
    Statement& operator=(const Statement&) = delete;

    [[nodiscard]] bool ok() const noexcept { return rc_ == SQLITE_OK && stmt_ != nullptr; }

    bool bind(int idx, std::string_view value) {
        const char* data = value.data() != nullptr ? value.data() : "";
        return ok() && sqlite3_bind_text(stmt_, idx, data, static_cast<int>(value.size()),
                                         SQLITE_TRANSIENT) == SQLITE_OK;
    }
    bool bind(int idx, uint64_t value) {
        if (value > static_cast<uint64_t>(std::numeric_limits<sqlite3_int64>::max())) {
            return false;
        }
        return ok() && sqlite3_bind_int64(stmt_, idx, static_cast<sqlite3_int64>(value)) == SQLITE_OK;
    }

    int step() { return ok() ? sqlite3_step(stmt_) : rc_; }

    [[nodiscard]] uint64_t u64(int col) const {
        const sqlite3_int64 v = sqlite3_column_int64(stmt_, col);
        return v < 0 ? 0 : static_cast<uint64_t>(v);
    }
    [[nodiscard]] std::string text(int col) const {
        const auto* p = sqlite3_column_text(stmt_, col);
        const int n = sqlite3_column_bytes(stmt_, col);
        return p != nullptr ? std::string(reinterpret_cast<const char*>(p), static_cast<size_t>(n))
                            : std::string();
    }

private:
    sqlite3_stmt* stmt_{nullptr};
    int rc_{SQLITE_ERROR};
};

// Runs a statement expected to finish without rows (INSERT/UPDATE/DELETE).
ErrorCode run(Statement& stmt) {
    if (!stmt.ok()) {
        return ErrorCode::kStorageError;
    }
    const int rc = stmt.step();
    return rc == SQLITE_DONE ? ErrorCode::kOk : map_rc(rc);
}

TaskRecord read_task(const Statement& s) {
    TaskRecord t;
    t.id = core::TaskId(s.text(0));
    t.session_id = core::SessionId(s.text(1));
    t.file_id = core::FileId(s.text(2));
    t.relative_path = s.text(3);
    t.total_size = s.u64(4);
    t.durable_offset = s.u64(5);
    t.status = static_cast<TaskStatus>(s.u64(6));
    t.assigned_worker = s.text(7);
    t.lease_expires_at = s.u64(8);
    t.fence_generation = s.u64(9);
    t.retry_count = static_cast<uint32_t>(s.u64(10));
    return t;
}

bool read_transfer(const Statement& s, TransferRecord& t) {
    const auto state = contract::transfer_state_from_string(s.text(4));
    if (!state) {
        return false;
    }
    t.id = core::SessionId(s.text(0));
    t.collection_id = s.text(1);
    t.manifest_id = s.text(2);
    t.destination = s.text(3);
    t.state = *state;
    t.bytes_total = s.u64(5);
    t.bytes_verified = s.u64(6);
    t.files_total = s.u64(7);
    t.files_verified = s.u64(8);
    t.error_code = s.text(9);
    t.created_at = s.u64(10);
    t.updated_at = s.u64(11);
    t.source = s.text(12);
    t.requested_action = s.text(13);
    t.source_fingerprint = s.text(14);
    return true;
}

std::string utf8_path(const std::filesystem::path& p) {
    const auto u8 = p.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

} // namespace

// ---- Transaction ------------------------------------------------------------

Transaction::Transaction(Database& db) : db_(db), lock_(db.mutex_) {
    begin_error_ = db_.begin_transaction();
}

Transaction::~Transaction() {
    if (!finished_) {
        rollback();
    }
}

ErrorCode Transaction::commit() {
    if (finished_) {
        return begin_error_;
    }
    if (begin_error_ != ErrorCode::kOk) {
        finished_ = true;
        return begin_error_;
    }
    const auto err = db_.commit_transaction();
    if (err == ErrorCode::kOk) {
        finished_ = true;
    }
    return err;
}

void Transaction::rollback() noexcept {
    if (!finished_ && begin_error_ == ErrorCode::kOk) {
        (void)db_.rollback_transaction();
    }
    finished_ = true;
}

// ---- Lifecycle ----------------------------------------------------------------

std::span<const Migration> Database::default_migrations() noexcept {
    return kMigrations;
}

ErrorCode Database::open(const std::filesystem::path& db_path) {
    return open_with_migrations(db_path, kMigrations);
}

ErrorCode Database::open_with_migrations(const std::filesystem::path& db_path,
                                         std::span<const Migration> migrations) {
    std::lock_guard lock(mutex_);
    close();

    for (size_t i = 0; i < migrations.size(); ++i) {
        if (migrations[i].version != i + 1) {
            return ErrorCode::kInvalidArgument;
        }
    }
    if (db_path.empty()) {
        return ErrorCode::kInvalidArgument;
    }

    std::error_code ec;
    if (db_path.has_parent_path()) {
        std::filesystem::create_directories(db_path.parent_path(), ec);
        if (ec) {
            return ErrorCode::kStorageError;
        }
    }
    if (std::filesystem::is_directory(db_path, ec)) {
        return ErrorCode::kStorageError;
    }
    if (!std::filesystem::exists(db_path, ec)) {
        // Create the file first so it is owner-only (SQLite copies these
        // permissions to the -wal and -shm files on POSIX).
        { std::ofstream create(db_path, std::ios::binary); }
        std::filesystem::permissions(db_path,
                                     std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                                     std::filesystem::perm_options::replace, ec);
    }

    const int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX |
                      SQLITE_OPEN_EXRESCODE;
    if (sqlite3_open_v2(utf8_path(db_path).c_str(), &db_, flags, nullptr) != SQLITE_OK) {
        close();
        return ErrorCode::kStorageError;
    }
    path_ = db_path;
    sqlite3_extended_result_codes(db_, 1);
    sqlite3_busy_timeout(db_, 5000);

    auto fail = [this](ErrorCode err) {
        close();
        return err;
    };

    if (execute("PRAGMA foreign_keys = ON; PRAGMA trusted_schema = OFF;") != ErrorCode::kOk) {
        return fail(ErrorCode::kStorageError);
    }
    {
        // WAL lets readers proceed during writes; synchronous=FULL syncs the WAL on
        // every commit so a committed checkpoint survives power loss.
        Statement wal(db_, "PRAGMA journal_mode = WAL");
        if (wal.step() != SQLITE_ROW || wal.text(0) != "wal") {
            return fail(ErrorCode::kStorageError);
        }
    }
    if (execute("PRAGMA synchronous = FULL;") != ErrorCode::kOk) {
        return fail(ErrorCode::kStorageError);
    }

    uint32_t version = 0;
    if (read_schema_version(version) != ErrorCode::kOk) {
        return fail(ErrorCode::kStorageError);
    }
    if (version > migrations.size()) {
        return fail(ErrorCode::kStorageError); // written by a newer Dibyt; refuse to downgrade
    }
    schema_version_ = version;

    if (const auto err = run_migrations(migrations); err != ErrorCode::kOk) {
        return fail(err);
    }
    return ErrorCode::kOk;
}

void Database::close() noexcept {
    std::lock_guard lock(mutex_);
    if (db_ != nullptr) {
        if (txn_depth_ > 0) {
            sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
        }
        sqlite3_close_v2(db_);
        db_ = nullptr;
    }
    schema_version_ = 0;
    txn_depth_ = 0;
}

bool Database::is_open() const noexcept {
    std::lock_guard lock(mutex_);
    return db_ != nullptr;
}

uint32_t Database::current_schema_version() const noexcept {
    std::lock_guard lock(mutex_);
    return schema_version_;
}

ErrorCode Database::execute(std::string_view sql) {
    if (db_ == nullptr) {
        return ErrorCode::kStorageError;
    }
    if (sql.empty()) {
        return ErrorCode::kInvalidArgument;
    }
    const std::string owned(sql);
    return map_rc(sqlite3_exec(db_, owned.c_str(), nullptr, nullptr, nullptr));
}

ErrorCode Database::read_schema_version(uint32_t& out_version) {
    Statement s(db_, "PRAGMA user_version");
    if (s.step() != SQLITE_ROW) {
        return ErrorCode::kStorageError;
    }
    out_version = static_cast<uint32_t>(s.u64(0));
    return ErrorCode::kOk;
}

ErrorCode Database::run_migrations(std::span<const Migration> migrations) {
    for (const auto& m : migrations) {
        if (m.version <= schema_version_) {
            continue;
        }
        Transaction txn(*this);
        auto err = execute(m.sql);
        if (err == ErrorCode::kOk) {
            err = execute("PRAGMA user_version = " + std::to_string(m.version));
        }
        if (err == ErrorCode::kOk) {
            err = txn.commit();
        }
        if (err != ErrorCode::kOk) {
            return ErrorCode::kStorageError;
        }
        schema_version_ = m.version;
    }
    return ErrorCode::kOk;
}

// ---- Transactions ---------------------------------------------------------------

ErrorCode Database::begin_transaction() {
    if (db_ == nullptr) {
        return ErrorCode::kStorageError;
    }
    const auto err = txn_depth_ == 0 ? execute("BEGIN IMMEDIATE")
                                     : execute("SAVEPOINT sp_" + std::to_string(txn_depth_));
    if (err == ErrorCode::kOk) {
        ++txn_depth_;
    }
    return err == ErrorCode::kOk ? err : ErrorCode::kStorageError;
}

ErrorCode Database::commit_transaction() {
    if (db_ == nullptr || txn_depth_ == 0) {
        return ErrorCode::kStorageError;
    }
    const auto err = txn_depth_ == 1 ? execute("COMMIT")
                                     : execute("RELEASE sp_" + std::to_string(txn_depth_ - 1));
    if (err == ErrorCode::kOk) {
        --txn_depth_;
    }
    return err == ErrorCode::kOk ? err : ErrorCode::kStorageError;
}

ErrorCode Database::rollback_transaction() {
    if (db_ == nullptr || txn_depth_ == 0) {
        return ErrorCode::kStorageError;
    }
    ErrorCode err;
    if (txn_depth_ == 1) {
        err = sqlite3_get_autocommit(db_) != 0 ? ErrorCode::kOk : execute("ROLLBACK");
    } else {
        const std::string sp = "sp_" + std::to_string(txn_depth_ - 1);
        err = execute("ROLLBACK TO " + sp + "; RELEASE " + sp);
    }
    --txn_depth_;
    return err;
}

// ---- Maintenance ----------------------------------------------------------------

ErrorCode Database::check_integrity() {
    std::lock_guard lock(mutex_);
    if (db_ == nullptr) {
        return ErrorCode::kStorageError;
    }
    Statement s(db_, "PRAGMA integrity_check");
    return s.step() == SQLITE_ROW && s.text(0) == "ok" ? ErrorCode::kOk : ErrorCode::kStorageError;
}

ErrorCode Database::backup_to(const std::filesystem::path& dest_path) {
    std::lock_guard lock(mutex_);
    if (db_ == nullptr || dest_path.empty()) {
        return ErrorCode::kStorageError;
    }
    sqlite3* dest = nullptr;
    if (sqlite3_open_v2(utf8_path(dest_path).c_str(), &dest,
                        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) != SQLITE_OK) {
        sqlite3_close_v2(dest);
        return ErrorCode::kStorageError;
    }
    sqlite3_backup* backup = sqlite3_backup_init(dest, "main", db_, "main");
    int rc = SQLITE_ERROR;
    if (backup != nullptr) {
        rc = sqlite3_backup_step(backup, -1);
        sqlite3_backup_finish(backup);
    }
    sqlite3_close_v2(dest);
    return rc == SQLITE_DONE ? ErrorCode::kOk : ErrorCode::kStorageError;
}

// ---- Metadata -------------------------------------------------------------------

ErrorCode Database::set_metadata(std::string_view key, std::string_view value) {
    std::lock_guard lock(mutex_);
    if (db_ == nullptr) {
        return ErrorCode::kStorageError;
    }
    if (key.empty()) {
        return ErrorCode::kInvalidArgument;
    }
    Statement s(db_, "INSERT INTO metadata (key, value) VALUES (?1, ?2) "
                     "ON CONFLICT(key) DO UPDATE SET value = excluded.value");
    s.bind(1, key);
    s.bind(2, value);
    return run(s);
}

ErrorCode Database::get_metadata(std::string_view key, std::string& out_value) {
    std::lock_guard lock(mutex_);
    if (db_ == nullptr) {
        return ErrorCode::kStorageError;
    }
    Statement s(db_, "SELECT value FROM metadata WHERE key = ?1");
    s.bind(1, key);
    const int rc = s.step();
    if (rc == SQLITE_DONE) {
        return ErrorCode::kNotFound;
    }
    if (rc != SQLITE_ROW) {
        return map_rc(rc);
    }
    out_value = s.text(0);
    return ErrorCode::kOk;
}

ErrorCode Database::delete_metadata(std::string_view key) {
    std::lock_guard lock(mutex_);
    if (db_ == nullptr) {
        return ErrorCode::kStorageError;
    }
    Statement s(db_, "DELETE FROM metadata WHERE key = ?1");
    s.bind(1, key);
    return run(s);
}

// ---- Collections and manifests ------------------------------------------------------

ErrorCode Database::insert_collection(const CollectionRecord& col) {
    std::lock_guard lock(mutex_);
    if (db_ == nullptr) {
        return ErrorCode::kStorageError;
    }
    if (col.id.empty()) {
        return ErrorCode::kInvalidArgument;
    }
    Statement s(db_, "INSERT INTO collections (id, name, root_path, total_size_bytes, file_count, "
                     "created_at) VALUES (?1, ?2, ?3, ?4, ?5, ?6)");
    s.bind(1, col.id.value());
    s.bind(2, col.name);
    s.bind(3, col.root_path);
    if (!s.bind(4, col.total_size_bytes) || !s.bind(5, col.file_count)) {
        return ErrorCode::kInvalidArgument;
    }
    s.bind(6, col.created_at != 0 ? col.created_at : now_epoch_sec());
    return run(s);
}

ErrorCode Database::list_metadata(std::string_view prefix,
                                  std::vector<std::pair<std::string, std::string>>& out_entries) {
    std::lock_guard lock(mutex_);
    if (db_ == nullptr) {
        return ErrorCode::kStorageError;
    }
    out_entries.clear();
    Statement s(db_, "SELECT key, value FROM metadata WHERE substr(key, 1, length(?1)) = ?1 ORDER BY key");
    s.bind(1, prefix);
    int rc = SQLITE_ROW;
    while ((rc = s.step()) == SQLITE_ROW) {
        out_entries.emplace_back(s.text(0), s.text(1));
    }
    return rc == SQLITE_DONE ? ErrorCode::kOk : map_rc(rc);
}

ErrorCode Database::list_collections(std::vector<CollectionRecord>& out_cols) {
    std::lock_guard lock(mutex_);
    if (db_ == nullptr) {
        return ErrorCode::kStorageError;
    }
    out_cols.clear();
    Statement s(db_, "SELECT id, name, root_path, total_size_bytes, file_count, created_at "
                     "FROM collections ORDER BY id DESC");
    int rc = SQLITE_ROW;
    while ((rc = s.step()) == SQLITE_ROW) {
        CollectionRecord col;
        col.id = core::CollectionId(s.text(0));
        col.name = s.text(1);
        col.root_path = s.text(2);
        col.total_size_bytes = s.u64(3);
        col.file_count = s.u64(4);
        col.created_at = s.u64(5);
        out_cols.push_back(std::move(col));
    }
    return rc == SQLITE_DONE ? ErrorCode::kOk : map_rc(rc);
}

ErrorCode Database::get_collection(const core::CollectionId& id, CollectionRecord& out_col) {
    std::lock_guard lock(mutex_);
    if (db_ == nullptr) {
        return ErrorCode::kStorageError;
    }
    if (id.empty()) {
        return ErrorCode::kInvalidArgument;
    }
    Statement s(db_, "SELECT id, name, root_path, total_size_bytes, file_count, created_at "
                     "FROM collections WHERE id = ?1");
    s.bind(1, id.value());
    const int rc = s.step();
    if (rc == SQLITE_DONE) {
        return ErrorCode::kNotFound;
    }
    if (rc != SQLITE_ROW) {
        return map_rc(rc);
    }
    out_col.id = core::CollectionId(s.text(0));
    out_col.name = s.text(1);
    out_col.root_path = s.text(2);
    out_col.total_size_bytes = s.u64(3);
    out_col.file_count = s.u64(4);
    out_col.created_at = s.u64(5);
    return ErrorCode::kOk;
}

ErrorCode Database::insert_manifest(const ManifestRecord& manifest,
                                    std::span<const ManifestFileRecord> files) {
    Transaction txn(*this);
    if (db_ == nullptr) {
        return ErrorCode::kStorageError;
    }
    if (manifest.id.empty() || manifest.collection_id.empty()) {
        return ErrorCode::kInvalidArgument;
    }
    {
        Statement s(db_, "INSERT INTO manifests (id, collection_id, version, total_size_bytes, "
                         "file_count, created_at) VALUES (?1, ?2, ?3, ?4, ?5, ?6)");
        s.bind(1, manifest.id);
        s.bind(2, manifest.collection_id.value());
        s.bind(3, static_cast<uint64_t>(manifest.version));
        if (!s.bind(4, manifest.total_size_bytes) || !s.bind(5, manifest.file_count)) {
            return ErrorCode::kInvalidArgument;
        }
        s.bind(6, manifest.created_at != 0 ? manifest.created_at : now_epoch_sec());
        if (const auto err = run(s); err != ErrorCode::kOk) {
            return err;
        }
    }
    for (const auto& f : files) {
        Statement s(db_, "INSERT INTO manifest_files (manifest_id, file_id, relative_path, "
                         "size_bytes, sha256) VALUES (?1, ?2, ?3, ?4, ?5)");
        s.bind(1, manifest.id);
        s.bind(2, f.file_id.value());
        s.bind(3, f.relative_path);
        if (!s.bind(4, f.size_bytes)) {
            return ErrorCode::kInvalidArgument;
        }
        s.bind(5, f.sha256);
        if (const auto err = run(s); err != ErrorCode::kOk) {
            return err;
        }
    }
    return txn.commit();
}

namespace {

ErrorCode read_manifest_row(Statement& s, ManifestRecord& out_manifest) {
    const int rc = s.step();
    if (rc == SQLITE_DONE) {
        return ErrorCode::kNotFound;
    }
    if (rc != SQLITE_ROW) {
        return map_rc(rc);
    }
    out_manifest.id = s.text(0);
    out_manifest.collection_id = core::CollectionId(s.text(1));
    out_manifest.version = static_cast<uint32_t>(s.u64(2));
    out_manifest.total_size_bytes = s.u64(3);
    out_manifest.file_count = s.u64(4);
    out_manifest.created_at = s.u64(5);
    return ErrorCode::kOk;
}

constexpr std::string_view kManifestSelect =
    "SELECT id, collection_id, version, total_size_bytes, file_count, created_at FROM manifests ";

} // namespace

ErrorCode Database::get_manifest(std::string_view id, ManifestRecord& out_manifest) {
    std::lock_guard lock(mutex_);
    if (db_ == nullptr) {
        return ErrorCode::kStorageError;
    }
    Statement s(db_, std::string(kManifestSelect) + "WHERE id = ?1");
    s.bind(1, id);
    return read_manifest_row(s, out_manifest);
}

ErrorCode Database::get_latest_manifest(const core::CollectionId& collection_id,
                                        ManifestRecord& out_manifest) {
    std::lock_guard lock(mutex_);
    if (db_ == nullptr) {
        return ErrorCode::kStorageError;
    }
    Statement s(db_, std::string(kManifestSelect) +
                     "WHERE collection_id = ?1 ORDER BY version DESC LIMIT 1");
    s.bind(1, collection_id.value());
    return read_manifest_row(s, out_manifest);
}

ErrorCode Database::list_manifest_files(std::string_view manifest_id,
                                        std::vector<ManifestFileRecord>& out_files) {
    std::lock_guard lock(mutex_);
    if (db_ == nullptr) {
        return ErrorCode::kStorageError;
    }
    out_files.clear();
    Statement s(db_, "SELECT file_id, relative_path, size_bytes, sha256 FROM manifest_files "
                     "WHERE manifest_id = ?1 ORDER BY relative_path");
    s.bind(1, manifest_id);
    int rc = SQLITE_ROW;
    while ((rc = s.step()) == SQLITE_ROW) {
        out_files.push_back({core::FileId(s.text(0)), s.text(1), s.u64(2), s.text(3)});
    }
    return rc == SQLITE_DONE ? ErrorCode::kOk : map_rc(rc);
}

ErrorCode Database::get_manifest_file(std::string_view manifest_id, std::string_view relative_path,
                                      ManifestFileRecord& out_file) {
    std::lock_guard lock(mutex_);
    if (db_ == nullptr) {
        return ErrorCode::kStorageError;
    }
    Statement s(db_, "SELECT file_id, relative_path, size_bytes, sha256 FROM manifest_files "
                     "WHERE manifest_id = ?1 AND relative_path = ?2");
    s.bind(1, manifest_id);
    s.bind(2, relative_path);
    const int rc = s.step();
    if (rc == SQLITE_DONE) {
        return ErrorCode::kNotFound;
    }
    if (rc != SQLITE_ROW) {
        return map_rc(rc);
    }
    out_file = {core::FileId(s.text(0)), s.text(1), s.u64(2), s.text(3)};
    return ErrorCode::kOk;
}

// ---- Transfers --------------------------------------------------------------------

ErrorCode Database::insert_transfer(const TransferRecord& t) {
    std::lock_guard lock(mutex_);
    if (db_ == nullptr) {
        return ErrorCode::kStorageError;
    }
    if (t.id.empty()) {
        return ErrorCode::kInvalidArgument;
    }
    const uint64_t now = now_epoch_sec();
    Statement s(db_, "INSERT INTO transfers (id, collection_id, manifest_id, destination, state, "
                     "bytes_total, bytes_verified, files_total, files_verified, error_code, "
                     "created_at, updated_at, source, source_fingerprint) "
                     "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14)");
    s.bind(1, t.id.value());
    s.bind(2, t.collection_id);
    s.bind(3, t.manifest_id);
    s.bind(4, t.destination);
    s.bind(5, contract::to_string(t.state));
    if (!s.bind(6, t.bytes_total) || !s.bind(7, t.bytes_verified) || !s.bind(8, t.files_total) ||
        !s.bind(9, t.files_verified)) {
        return ErrorCode::kInvalidArgument;
    }
    s.bind(10, t.error_code);
    s.bind(11, t.created_at != 0 ? t.created_at : now);
    s.bind(12, now);
    s.bind(13, t.source);
    s.bind(14, t.source_fingerprint);
    return run(s);
}

ErrorCode Database::list_transfers(std::vector<TransferRecord>& out_transfers) {
    std::lock_guard lock(mutex_);
    if (db_ == nullptr) {
        return ErrorCode::kStorageError;
    }
    out_transfers.clear();
    Statement s(db_, "SELECT " + std::string(kTransferColumns) + " FROM transfers ORDER BY id DESC");
    int rc = SQLITE_ROW;
    while ((rc = s.step()) == SQLITE_ROW) {
        TransferRecord rec;
        if (!read_transfer(s, rec)) {
            return ErrorCode::kStorageError;
        }
        out_transfers.push_back(std::move(rec));
    }
    return rc == SQLITE_DONE ? ErrorCode::kOk : map_rc(rc);
}

ErrorCode Database::transfer_progress(const core::SessionId& id, TransferProgress& out) {
    std::lock_guard lock(mutex_);
    if (db_ == nullptr) {
        return ErrorCode::kStorageError;
    }
    Statement s(db_, "SELECT COALESCE(SUM(CASE WHEN status = ?2 THEN total_size ELSE 0 END), 0), "
                     "COALESCE(SUM(CASE WHEN status = ?2 THEN total_size ELSE durable_offset END), 0), "
                     "COALESCE(SUM(status = ?2), 0) FROM tasks WHERE session_id = ?1");
    s.bind(1, id.value());
    s.bind(2, static_cast<uint64_t>(TaskStatus::kCompleted));
    const int rc = s.step();
    if (rc != SQLITE_ROW) {
        return map_rc(rc);
    }
    out.verified_bytes = s.u64(0);
    out.durable_bytes = s.u64(1);
    out.files_completed = s.u64(2);
    return ErrorCode::kOk;
}

ErrorCode Database::get_transfer(const core::SessionId& id, TransferRecord& out_transfer) {
    std::lock_guard lock(mutex_);
    if (db_ == nullptr) {
        return ErrorCode::kStorageError;
    }
    Statement s(db_, "SELECT " + std::string(kTransferColumns) + " FROM transfers WHERE id = ?1");
    s.bind(1, id.value());
    const int rc = s.step();
    if (rc == SQLITE_DONE) {
        return ErrorCode::kNotFound;
    }
    if (rc != SQLITE_ROW) {
        return map_rc(rc);
    }
    return read_transfer(s, out_transfer) ? ErrorCode::kOk : ErrorCode::kStorageError;
}

ErrorCode Database::update_transfer_state(const core::SessionId& id, contract::TransferState to,
                                          std::string_view error_code) {
    Transaction txn(*this);
    TransferRecord current;
    if (const auto err = get_transfer(id, current); err != ErrorCode::kOk) {
        return err;
    }
    if (current.state == to) {
        return ErrorCode::kOk; // idempotent re-application
    }
    if (!contract::can_transition(current.state, to)) {
        return ErrorCode::kConflict;
    }
    Statement s(db_, "UPDATE transfers SET state = ?1, error_code = ?2, updated_at = ?3 WHERE id = ?4");
    s.bind(1, contract::to_string(to));
    s.bind(2, error_code);
    s.bind(3, now_epoch_sec());
    s.bind(4, id.value());
    if (const auto err = run(s); err != ErrorCode::kOk) {
        return err;
    }
    return txn.commit();
}

ErrorCode Database::update_transfer_progress(const core::SessionId& id, uint64_t bytes_verified,
                                             uint64_t files_verified) {
    std::lock_guard lock(mutex_);
    if (db_ == nullptr) {
        return ErrorCode::kStorageError;
    }
    Statement s(db_, "UPDATE transfers SET bytes_verified = ?1, files_verified = ?2, updated_at = ?3 "
                     "WHERE id = ?4");
    if (!s.bind(1, bytes_verified) || !s.bind(2, files_verified)) {
        return ErrorCode::kInvalidArgument;
    }
    s.bind(3, now_epoch_sec());
    s.bind(4, id.value());
    if (const auto err = run(s); err != ErrorCode::kOk) {
        return err;
    }
    return sqlite3_changes(db_) == 1 ? ErrorCode::kOk : ErrorCode::kNotFound;
}

// ---- Tasks ------------------------------------------------------------------------

ErrorCode Database::insert_task(const TaskRecord& task) {
    std::lock_guard lock(mutex_);
    if (db_ == nullptr) {
        return ErrorCode::kStorageError;
    }
    if (task.id.empty() || task.session_id.empty()) {
        return ErrorCode::kInvalidArgument;
    }
    Statement s(db_, "INSERT INTO tasks (" + std::string(kTaskColumns) + ", updated_at) "
                     "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12)");
    s.bind(1, task.id.value());
    s.bind(2, task.session_id.value());
    s.bind(3, task.file_id.value());
    s.bind(4, task.relative_path);
    if (!s.bind(5, task.total_size) || !s.bind(6, task.durable_offset) ||
        !s.bind(9, task.lease_expires_at) || !s.bind(10, task.fence_generation)) {
        return ErrorCode::kInvalidArgument;
    }
    s.bind(7, static_cast<uint64_t>(task.status));
    s.bind(8, task.assigned_worker);
    s.bind(11, static_cast<uint64_t>(task.retry_count));
    s.bind(12, now_epoch_sec());
    return run(s);
}

ErrorCode Database::get_task(const core::TaskId& id, TaskRecord& out_task) {
    std::lock_guard lock(mutex_);
    if (db_ == nullptr) {
        return ErrorCode::kStorageError;
    }
    if (id.empty()) {
        return ErrorCode::kInvalidArgument;
    }
    Statement s(db_, "SELECT " + std::string(kTaskColumns) + " FROM tasks WHERE id = ?1");
    s.bind(1, id.value());
    const int rc = s.step();
    if (rc == SQLITE_DONE) {
        return ErrorCode::kNotFound;
    }
    if (rc != SQLITE_ROW) {
        return map_rc(rc);
    }
    out_task = read_task(s);
    return ErrorCode::kOk;
}

ErrorCode Database::list_session_tasks(const core::SessionId& session_id,
                                       std::vector<TaskRecord>& out_tasks) {
    std::lock_guard lock(mutex_);
    if (db_ == nullptr) {
        return ErrorCode::kStorageError;
    }
    out_tasks.clear();
    Statement s(db_, "SELECT " + std::string(kTaskColumns) +
                     " FROM tasks WHERE session_id = ?1 ORDER BY total_size DESC, id");
    s.bind(1, session_id.value());
    int rc = SQLITE_ROW;
    while ((rc = s.step()) == SQLITE_ROW) {
        out_tasks.push_back(read_task(s));
    }
    return rc == SQLITE_DONE ? ErrorCode::kOk : map_rc(rc);
}

ErrorCode Database::update_checkpoint(const core::TaskId& id, uint64_t durable_offset) {
    Transaction txn(*this);
    TaskRecord task;
    if (const auto err = get_task(id, task); err != ErrorCode::kOk) {
        return err;
    }
    if (durable_offset > task.total_size) {
        return ErrorCode::kInvalidArgument;
    }
    if (durable_offset < task.durable_offset) {
        return ErrorCode::kConflict; // durable progress never moves backwards
    }
    // Reaching the full size does not complete the task: that happens only after the
    // file is verified and moved into place (TaskScheduler::complete_task).
    Statement s(db_, "UPDATE tasks SET durable_offset = ?1, updated_at = ?2 WHERE id = ?3");
    s.bind(1, durable_offset);
    s.bind(2, now_epoch_sec());
    s.bind(3, id.value());
    if (const auto err = run(s); err != ErrorCode::kOk) {
        return err;
    }
    return txn.commit();
}

ErrorCode Database::record_task_lease(const core::TaskId& id, std::string_view worker_id,
                                      uint64_t lease_expires_at, uint64_t fence_generation) {
    std::lock_guard lock(mutex_);
    if (db_ == nullptr) {
        return ErrorCode::kStorageError;
    }
    Statement s(db_, "UPDATE tasks SET status = ?1, assigned_worker = ?2, lease_expires_at = ?3, "
                     "fence_generation = ?4, updated_at = ?5 WHERE id = ?6");
    s.bind(1, static_cast<uint64_t>(TaskStatus::kLeased));
    s.bind(2, worker_id);
    if (!s.bind(3, lease_expires_at) || !s.bind(4, fence_generation)) {
        return ErrorCode::kInvalidArgument;
    }
    s.bind(5, now_epoch_sec());
    s.bind(6, id.value());
    if (const auto err = run(s); err != ErrorCode::kOk) {
        return err;
    }
    return sqlite3_changes(db_) == 1 ? ErrorCode::kOk : ErrorCode::kNotFound;
}

ErrorCode Database::set_task_status(const core::TaskId& id, TaskStatus status, uint32_t retry_count) {
    std::lock_guard lock(mutex_);
    if (db_ == nullptr) {
        return ErrorCode::kStorageError;
    }
    // Leaving the leased state clears the lease owner.
    Statement s(db_, "UPDATE tasks SET status = ?1, retry_count = ?2, updated_at = ?3, "
                     "assigned_worker = CASE WHEN ?1 = 1 THEN assigned_worker ELSE '' END, "
                     "lease_expires_at = CASE WHEN ?1 = 1 THEN lease_expires_at ELSE 0 END "
                     "WHERE id = ?4");
    s.bind(1, static_cast<uint64_t>(status));
    s.bind(2, static_cast<uint64_t>(retry_count));
    s.bind(3, now_epoch_sec());
    s.bind(4, id.value());
    if (const auto err = run(s); err != ErrorCode::kOk) {
        return err;
    }
    return sqlite3_changes(db_) == 1 ? ErrorCode::kOk : ErrorCode::kNotFound;
}

// ---- Phase 05: transfer control and verified blocks --------------------------------

ErrorCode Database::set_requested_action(const core::SessionId& id, std::string_view action) {
    std::lock_guard lock(mutex_);
    if (db_ == nullptr) {
        return ErrorCode::kStorageError;
    }
    if (action != "" && action != "pause" && action != "cancel") {
        return ErrorCode::kInvalidArgument;
    }
    Statement s(db_, "UPDATE transfers SET requested_action = ?1, updated_at = ?2 WHERE id = ?3");
    s.bind(1, action);
    s.bind(2, now_epoch_sec());
    s.bind(3, id.value());
    if (const auto err = run(s); err != ErrorCode::kOk) {
        return err;
    }
    return sqlite3_changes(db_) == 1 ? ErrorCode::kOk : ErrorCode::kNotFound;
}

ErrorCode Database::commit_block(const core::TaskId& id, uint64_t start_offset, uint64_t end_offset,
                                 std::string_view sha256) {
    Transaction txn(*this);
    TaskRecord task;
    if (const auto err = get_task(id, task); err != ErrorCode::kOk) {
        return err;
    }
    // Blocks are contiguous: each one starts where durable progress ends.
    if (start_offset != task.durable_offset || end_offset <= start_offset) {
        return ErrorCode::kConflict;
    }
    Statement s(db_, "INSERT INTO task_blocks (task_id, start_offset, end_offset, sha256) "
                     "VALUES (?1, ?2, ?3, ?4)");
    s.bind(1, id.value());
    s.bind(2, start_offset);
    s.bind(3, end_offset);
    s.bind(4, sha256);
    if (const auto err = run(s); err != ErrorCode::kOk) {
        return err;
    }
    if (const auto err = update_checkpoint(id, end_offset); err != ErrorCode::kOk) {
        return err;
    }
    return txn.commit();
}

ErrorCode Database::list_blocks(const core::TaskId& id, std::vector<BlockRecord>& out_blocks) {
    std::lock_guard lock(mutex_);
    if (db_ == nullptr) {
        return ErrorCode::kStorageError;
    }
    out_blocks.clear();
    Statement s(db_, "SELECT start_offset, end_offset, sha256 FROM task_blocks WHERE task_id = ?1 "
                     "ORDER BY start_offset");
    s.bind(1, id.value());
    int rc = SQLITE_ROW;
    while ((rc = s.step()) == SQLITE_ROW) {
        out_blocks.push_back({s.u64(0), s.u64(1), s.text(2)});
    }
    return rc == SQLITE_DONE ? ErrorCode::kOk : map_rc(rc);
}

ErrorCode Database::rewind_checkpoint(const core::TaskId& id, uint64_t offset) {
    Transaction txn(*this);
    TaskRecord task;
    if (const auto err = get_task(id, task); err != ErrorCode::kOk) {
        return err;
    }
    if (offset > task.durable_offset) {
        return ErrorCode::kInvalidArgument; // only backwards; forward goes through commit_block
    }
    Statement del(db_, "DELETE FROM task_blocks WHERE task_id = ?1 AND end_offset > ?2");
    del.bind(1, id.value());
    del.bind(2, offset);
    if (const auto err = run(del); err != ErrorCode::kOk) {
        return err;
    }
    Statement upd(db_, "UPDATE tasks SET durable_offset = ?1, updated_at = ?2 WHERE id = ?3");
    upd.bind(1, offset);
    upd.bind(2, now_epoch_sec());
    upd.bind(3, id.value());
    if (const auto err = run(upd); err != ErrorCode::kOk) {
        return err;
    }
    return txn.commit();
}

} // namespace dibyt::storage
