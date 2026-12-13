#pragma once

#include <cstdint>
#include <filesystem>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/contracts.hpp"
#include "common/error.hpp"
#include "common/types.hpp"

struct sqlite3;

namespace dibyt::storage {

// Persisted task status. Values are stored in SQLite; never renumber.
enum class TaskStatus : int {
    kUnassigned = 0,
    kLeased = 1,
    kCompleted = 2,
    kFailed = 3
};

struct CollectionRecord {
    core::CollectionId id;
    std::string name;
    std::string root_path;
    uint64_t total_size_bytes{0};
    uint64_t file_count{0};
    uint64_t created_at{0};
};

struct ManifestRecord {
    std::string id;
    core::CollectionId collection_id;
    uint32_t version{1};
    uint64_t total_size_bytes{0};
    uint64_t file_count{0};
    uint64_t created_at{0};
};

struct ManifestFileRecord {
    core::FileId file_id;
    std::string relative_path;
    uint64_t size_bytes{0};
    std::string sha256;
};

struct TransferRecord {
    core::SessionId id;
    std::string collection_id;
    std::string manifest_id;
    std::string destination;
    core::contract::TransferState state{core::contract::TransferState::kQueued};
    uint64_t bytes_total{0};
    uint64_t bytes_verified{0};
    uint64_t files_total{0};
    uint64_t files_verified{0};
    std::string error_code;
    uint64_t created_at{0};
    uint64_t updated_at{0};
    std::string source;           // where bytes come from: "host:port" or a local folder
    std::string requested_action; // "", "pause" or "cancel" (set by another process)
    std::string source_fingerprint; // pinned TLS certificate of a remote source ("" = none)
};

struct TaskRecord {
    core::TaskId id;
    core::SessionId session_id;
    core::FileId file_id;
    std::string relative_path;
    uint64_t total_size{0};
    uint64_t durable_offset{0};
    TaskStatus status{TaskStatus::kUnassigned};
    std::string assigned_worker;
    uint64_t lease_expires_at{0};
    uint64_t fence_generation{0};
    uint32_t retry_count{0};
};

// SHA-256 of staged bytes [start_offset, end_offset) of a task, recorded at a checkpoint.
struct BlockRecord {
    uint64_t start_offset{0};
    uint64_t end_offset{0};
    std::string sha256;
};

// A forward-only schema step. Versions start at 1 and increase by 1.
struct Migration {
    uint32_t version;
    std::string_view sql;
};

class Database;

// RAII transaction. Holds the database lock until commit or destruction, so
// statements from other threads cannot interleave. Nested use becomes a savepoint.
class Transaction {
public:
    explicit Transaction(Database& db);
    ~Transaction();

    Transaction(const Transaction&) = delete;
    Transaction& operator=(const Transaction&) = delete;

    [[nodiscard]] core::ErrorCode commit();
    void rollback() noexcept;

private:
    Database& db_;
    std::unique_lock<std::recursive_mutex> lock_;
    core::ErrorCode begin_error_{core::ErrorCode::kOk};
    bool finished_{false};
};

// Agent-local metadata and checkpoint store backed by SQLite (WAL, synchronous=FULL).
// Never stores file contents. Thread-safe: one connection guarded by a recursive mutex.
class Database {
public:
    static constexpr uint32_t kLatestSchemaVersion = 3;

    Database() = default;
    ~Database() { close(); }

    Database(const Database&) = delete;
    Database& operator=(const Database&) = delete;

    // Opens (creating if needed) and migrates to kLatestSchemaVersion.
    // Fails if the file was written by a newer schema version.
    [[nodiscard]] core::ErrorCode open(const std::filesystem::path& db_path);
    [[nodiscard]] core::ErrorCode open_with_migrations(const std::filesystem::path& db_path,
                                                       std::span<const Migration> migrations);
    void close() noexcept;

    [[nodiscard]] static std::span<const Migration> default_migrations() noexcept;

    [[nodiscard]] bool is_open() const noexcept;
    [[nodiscard]] uint32_t current_schema_version() const noexcept;
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

    // Maintenance
    [[nodiscard]] core::ErrorCode check_integrity();
    [[nodiscard]] core::ErrorCode backup_to(const std::filesystem::path& dest_path);

    // Key/value agent metadata (e.g. device id)
    [[nodiscard]] core::ErrorCode set_metadata(std::string_view key, std::string_view value);
    [[nodiscard]] core::ErrorCode get_metadata(std::string_view key, std::string& out_value);
    [[nodiscard]] core::ErrorCode delete_metadata(std::string_view key); // a missing key is not an error
    // Every metadata entry whose key starts with `prefix`, ordered by key.
    [[nodiscard]] core::ErrorCode list_metadata(std::string_view prefix,
                                                std::vector<std::pair<std::string, std::string>>& out_entries);

    // Collections and immutable manifests
    [[nodiscard]] core::ErrorCode insert_collection(const CollectionRecord& col);
    [[nodiscard]] core::ErrorCode get_collection(const core::CollectionId& id, CollectionRecord& out_col);
    // All collections, newest first.
    [[nodiscard]] core::ErrorCode list_collections(std::vector<CollectionRecord>& out_cols);
    [[nodiscard]] core::ErrorCode insert_manifest(const ManifestRecord& manifest,
                                                  std::span<const ManifestFileRecord> files);
    [[nodiscard]] core::ErrorCode get_manifest(std::string_view id, ManifestRecord& out_manifest);
    [[nodiscard]] core::ErrorCode get_latest_manifest(const core::CollectionId& collection_id,
                                                      ManifestRecord& out_manifest);
    [[nodiscard]] core::ErrorCode list_manifest_files(std::string_view manifest_id,
                                                      std::vector<ManifestFileRecord>& out_files);
    // One file of a manifest, looked up by its exact relative path (kNotFound if absent).
    [[nodiscard]] core::ErrorCode get_manifest_file(std::string_view manifest_id,
                                                    std::string_view relative_path,
                                                    ManifestFileRecord& out_file);

    // Transfers (state changes must be legal per contract v1)
    [[nodiscard]] core::ErrorCode insert_transfer(const TransferRecord& transfer);
    [[nodiscard]] core::ErrorCode get_transfer(const core::SessionId& id, TransferRecord& out_transfer);
    // All transfers, newest first.
    [[nodiscard]] core::ErrorCode list_transfers(std::vector<TransferRecord>& out_transfers);
    struct TransferProgress {
        uint64_t verified_bytes{0}; // files that passed the full SHA-256 check and were moved into place
        uint64_t durable_bytes{0};  // verified files plus committed blocks of unfinished files
        uint64_t files_completed{0};
    };
    // Progress computed from the task rows (never from in-memory counters).
    [[nodiscard]] core::ErrorCode transfer_progress(const core::SessionId& id, TransferProgress& out);
    [[nodiscard]] core::ErrorCode update_transfer_state(const core::SessionId& id,
                                                        core::contract::TransferState to,
                                                        std::string_view error_code = {});
    [[nodiscard]] core::ErrorCode update_transfer_progress(const core::SessionId& id,
                                                           uint64_t bytes_verified,
                                                           uint64_t files_verified);

    // Tasks, checkpoints, leases
    [[nodiscard]] core::ErrorCode insert_task(const TaskRecord& task);
    [[nodiscard]] core::ErrorCode get_task(const core::TaskId& id, TaskRecord& out_task);
    [[nodiscard]] core::ErrorCode list_session_tasks(const core::SessionId& session_id,
                                                     std::vector<TaskRecord>& out_tasks);
    [[nodiscard]] core::ErrorCode update_checkpoint(const core::TaskId& id, uint64_t durable_offset);
    [[nodiscard]] core::ErrorCode record_task_lease(const core::TaskId& id, std::string_view worker_id,
                                                    uint64_t lease_expires_at, uint64_t fence_generation);
    [[nodiscard]] core::ErrorCode set_task_status(const core::TaskId& id, TaskStatus status,
                                                  uint32_t retry_count);

    // Pause/cancel requests for a running transfer ("" clears). kNotFound if unknown.
    [[nodiscard]] core::ErrorCode set_requested_action(const core::SessionId& id, std::string_view action);

    // Records a verified block and advances durable_offset to end_offset in one
    // transaction. start_offset must equal the current durable_offset (kConflict).
    [[nodiscard]] core::ErrorCode commit_block(const core::TaskId& id, uint64_t start_offset,
                                               uint64_t end_offset, std::string_view sha256);
    [[nodiscard]] core::ErrorCode list_blocks(const core::TaskId& id, std::vector<BlockRecord>& out_blocks);
    // Moves durable progress back to `offset` and forgets blocks past it. Used only when
    // a resume finds staged bytes that no longer match their recorded SHA-256.
    [[nodiscard]] core::ErrorCode rewind_checkpoint(const core::TaskId& id, uint64_t offset);

private:
    friend class Transaction;

    [[nodiscard]] core::ErrorCode execute(std::string_view sql);
    [[nodiscard]] core::ErrorCode run_migrations(std::span<const Migration> migrations);
    [[nodiscard]] core::ErrorCode read_schema_version(uint32_t& out_version);
    [[nodiscard]] core::ErrorCode begin_transaction();
    [[nodiscard]] core::ErrorCode commit_transaction();
    [[nodiscard]] core::ErrorCode rollback_transaction();

    mutable std::recursive_mutex mutex_;
    sqlite3* db_{nullptr};
    std::filesystem::path path_;
    uint32_t schema_version_{0};
    uint32_t txn_depth_{0};
};

} // namespace dibyt::storage
