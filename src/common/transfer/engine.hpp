#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#include "common/error.hpp"
#include "common/manifest/manifest.hpp"
#include "common/storage/database.hpp"
#include "common/transfer/remote.hpp"
#include "common/transfer/staging.hpp"
#include "common/transfer/scheduler.hpp"

namespace dibyt::transfer {

struct EngineConfig {
    uint32_t num_workers{4};
    uint32_t chunk_size_bytes{262144}; // 256 KiB; remote reads are capped at kMaxChunkBytes
    uint64_t checkpoint_interval_bytes{1048576}; // 1 MiB
    OverwritePolicy overwrite_policy{OverwritePolicy::kDisallow};
    // Called once the transfer is recorded (new or resumed), before any byte moves.
    std::function<void(const core::SessionId&)> on_started;
    // Remote fetch only: download just these manifest paths ("dir/" selects a folder).
    // Empty = every file. A path that is not in the manifest is an error.
    std::vector<std::string> only_paths;
};

// How a run ended when it returned kOk.
enum class TransferOutcome { kCompleted, kPaused, kCanceled };

// Where a worker reads file bytes from: a local folder or a remote dibyt-server.
// Each worker owns its own source, so implementations need no locking.
class ChunkSource {
public:
    virtual ~ChunkSource() = default;
    // Reads up to out.size() bytes of a manifest file at `offset`. out_read == 0
    // means the file ended before its manifest size.
    [[nodiscard]] virtual core::ErrorCode read(std::string_view relative_path, uint64_t offset,
                                               std::span<uint8_t> out, size_t& out_read) = 0;
    // True when the last read failed only because this worker got no connection while
    // another worker has one (the server's connection limit): wait, then try again.
    [[nodiscard]] virtual bool waiting_for_connection() const { return false; }
};

// Parallel, resumable transfer of a manifest into a destination folder.
//
// Every file is staged in `.dibyt-staging/task_<id>.part` with checkpointed, hashed
// blocks, checked against its manifest SHA-256, then moved into place atomically.
// While a run is active it holds the transfer's lock and polls the database for
// pause/cancel requests (from `request_control`, i.e. another process):
//   pause  -> workers stop after their current chunk, checkpoint, give leases back;
//             state `paused`. A later resume_transfer continues from verified bytes.
//   cancel -> workers stop; partial files of unfinished tasks are deleted; state
//             `canceled`. Files already moved into place are kept.
class TransferEngine {
public:
    TransferEngine(storage::Database& db, EngineConfig config = {});
    ~TransferEngine() = default;

    TransferEngine(const TransferEngine&) = delete;
    TransferEngine& operator=(const TransferEngine&) = delete;

    // Copies a collection from a local source folder.
    [[nodiscard]] core::ErrorCode execute_local_parallel_transfer(
        const std::filesystem::path& source_root,
        const std::filesystem::path& destination_root,
        const manifest::Manifest& manifest
    );

    // Downloads the latest manifest of `collection_id` from a dibyt-server, checks it,
    // then downloads every file. Each worker uses its own authenticated session.
    [[nodiscard]] core::ErrorCode execute_remote_transfer(
        const RemoteEndpoint& endpoint,
        std::string_view collection_id,
        const std::filesystem::path& destination_root,
        manifest::Manifest& out_manifest
    );

    // Continues a paused, failed or interrupted (crashed) transfer recorded in this
    // destination's database. The source must still offer the same manifest
    // (kSourceMutated otherwise). Completed files are checked to still exist with
    // their size; staged bytes are re-verified block by block. kConflict if the
    // transfer is completed, canceled, or running in another process.
    [[nodiscard]] core::ErrorCode resume_transfer(
        const core::SessionId& transfer_id,
        const std::filesystem::path& destination_root,
        const std::string& token, // remote transfers only; host and port come from the record
        manifest::Manifest& out_manifest
    );

    // Asks the running transfer to stop (same process, e.g. a signal handler thread).
    void request_pause() noexcept;
    void request_cancel() noexcept;

    // Pause or cancel a transfer of this destination (`action` is "pause" or "cancel").
    // If it is running in another process, the request is recorded and that process
    // acts on it within a moment; otherwise it is applied here. Repeating a command is
    // safe. kConflict if the transfer's state does not allow it (e.g. completed).
    [[nodiscard]] static core::ErrorCode request_control(storage::Database& db,
                                                         const core::SessionId& transfer_id,
                                                         const std::filesystem::path& destination_root,
                                                         std::string_view action, std::string& out_message);

    [[nodiscard]] const core::SessionId& last_transfer_id() const noexcept { return last_session_id_; }
    [[nodiscard]] TransferOutcome last_outcome() const noexcept { return outcome_; }
    // Bytes read from the source during the last run (a resume reads only what is missing).
    [[nodiscard]] uint64_t bytes_transferred() const noexcept { return bytes_transferred_.load(); }
    // Server message for the last remote failure, if the server sent one.
    [[nodiscard]] const std::string& last_remote_error() const noexcept { return last_remote_error_; }

private:
    using SourceFactory = std::function<std::unique_ptr<ChunkSource>()>;

    struct RunState {
        std::atomic<bool> abort{false};
        std::atomic<uint32_t> files_completed{0};
        std::atomic<int> error{static_cast<int>(core::ErrorCode::kOk)};
    };

    [[nodiscard]] core::ErrorCode start(storage::TransferRecord transfer,
                                        const std::filesystem::path& destination_root,
                                        const manifest::Manifest& manifest, const SourceFactory& make_source);
    [[nodiscard]] core::ErrorCode execute(const core::SessionId& id, const std::filesystem::path& destination_root,
                                          const manifest::Manifest& manifest, uint32_t already_completed,
                                          const SourceFactory& make_source);
    void worker_loop(uint32_t worker_idx, const std::filesystem::path& destination_root,
                     const SourceFactory& make_source, RunState& state);
    [[nodiscard]] core::ErrorCode copy_file(ChunkSource& source, scheduler::LeaseToken& lease,
                                            const scheduler::ScheduledTask& task,
                                            const std::filesystem::path& destination_root,
                                            std::vector<uint8_t>& buffer, const RunState& state,
                                            bool& out_stopped);
    [[nodiscard]] bool stop_requested() const noexcept;

    storage::Database& db_;
    EngineConfig config_;
    scheduler::TaskScheduler scheduler_;
    core::SessionId last_session_id_;
    std::string last_remote_error_;
    TransferOutcome outcome_{TransferOutcome::kCompleted};
    std::atomic<uint64_t> bytes_transferred_{0};
    std::atomic<int> stop_request_{0}; // 0 none, 1 pause, 2 cancel (cancel wins)
    // Manifest SHA-256 per relative path; read-only while workers run.
    std::unordered_map<std::string, std::string> expected_sha256_;
};

} // namespace dibyt::transfer
