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
};

// Where a worker reads file bytes from: a local folder or a remote dibyt-server.
// Each worker owns its own source, so implementations need no locking.
class ChunkSource {
public:
    virtual ~ChunkSource() = default;
    // Reads up to out.size() bytes of a manifest file at `offset`. out_read == 0
    // means the file ended before its manifest size.
    [[nodiscard]] virtual core::ErrorCode read(std::string_view relative_path, uint64_t offset,
                                               std::span<uint8_t> out, size_t& out_read) = 0;
};

// Parallel transfer of a manifest into a destination folder. Every file is written to
// staging, checked against its manifest SHA-256, then moved into place atomically.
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

    // Transfer ID (contract `trf_` ID) recorded in storage by the last execution.
    [[nodiscard]] const core::SessionId& last_transfer_id() const noexcept { return last_session_id_; }
    // Server message for the last remote failure, if the server sent one.
    [[nodiscard]] const std::string& last_remote_error() const noexcept { return last_remote_error_; }

private:
    using SourceFactory = std::function<std::unique_ptr<ChunkSource>()>;

    struct RunState {
        std::atomic<bool> abort{false};
        std::atomic<uint32_t> files_completed{0};
        std::atomic<int> error{static_cast<int>(core::ErrorCode::kOk)};
    };

    [[nodiscard]] core::ErrorCode run(storage::TransferRecord transfer,
                                      const std::filesystem::path& destination_root,
                                      const manifest::Manifest& manifest, const SourceFactory& make_source);
    void worker_loop(uint32_t worker_idx, const std::filesystem::path& destination_root,
                     const SourceFactory& make_source, RunState& state);
    [[nodiscard]] core::ErrorCode copy_file(ChunkSource& source, scheduler::LeaseToken& lease,
                                            const scheduler::ScheduledTask& task,
                                            const std::filesystem::path& destination_root,
                                            std::vector<uint8_t>& buffer, const RunState& state);

    storage::Database& db_;
    EngineConfig config_;
    scheduler::TaskScheduler scheduler_;
    core::SessionId last_session_id_;
    std::string last_remote_error_;
    // Manifest SHA-256 per relative path; read-only while workers run.
    std::unordered_map<std::string, std::string> expected_sha256_;
};

} // namespace dibyt::transfer
