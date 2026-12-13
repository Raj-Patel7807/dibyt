#pragma once

#include <string>
#include <cstdint>
#include <filesystem>
#include <span>
#include <fstream>
#include "common/error.hpp"
#include "common/types.hpp"
#include "common/manifest/manifest.hpp"
#include "common/storage/database.hpp"

namespace dibyt::transfer {

// Resumable staging file of one task. Every checkpoint fsyncs the new bytes, then
// records their SHA-256 as a block together with the new durable offset (one SQLite
// transaction). A resume trusts staged bytes only as far as those block hashes still
// match the file: everything after the first missing or changed block is cut off and
// downloaded again. Byte counters alone are never taken as proof.
class CheckpointStream {
public:
    explicit CheckpointStream(storage::Database& db);
    ~CheckpointStream();

    CheckpointStream(const CheckpointStream&) = delete;
    CheckpointStream& operator=(const CheckpointStream&) = delete;

    // Opens or resumes `<destination_root>/.dibyt-staging/task_<id>.part`, verifying the
    // recorded blocks and truncating the file to the verified length.
    [[nodiscard]] core::ErrorCode open_or_resume(
        const std::filesystem::path& destination_root,
        const core::TaskId& task_id,
        uint64_t total_expected_size,
        uint64_t checkpoint_interval_bytes = 1048576
    );

    // Write chunk at expected offset; enforces contiguous sequencing
    [[nodiscard]] core::ErrorCode write_chunk(
        uint64_t offset, 
        std::span<const uint8_t> data,
        bool& out_checkpoint_committed
    );

    // Makes every written byte durable and recorded (used before pausing).
    [[nodiscard]] core::ErrorCode checkpoint_now();

    // Checks that every byte is durable, then closes the file (it stays in staging).
    [[nodiscard]] core::ErrorCode finalize_transfer();

    // Closes and deletes the staging file and forgets its blocks (cancel, bad data).
    void discard() noexcept;

    [[nodiscard]] uint64_t durable_offset() const noexcept { return durable_offset_; }
    [[nodiscard]] const std::filesystem::path& staging_path() const noexcept { return staging_path_; }

private:
    [[nodiscard]] core::ErrorCode commit_checkpoint_internal(uint64_t offset);
    [[nodiscard]] core::ErrorCode verify_staged_blocks(uint64_t& out_verified);

    storage::Database& db_;
    core::TaskId task_id_;
    std::filesystem::path staging_path_;
    uint64_t total_expected_size_{0};
    uint64_t durable_offset_{0};
    uint64_t uncommitted_bytes_{0};
    uint64_t checkpoint_interval_bytes_{1048576};
    std::fstream stream_;
    manifest::Sha256 block_hash_; // bytes written since the last checkpoint
};

// Reconnection reconciliation engine
struct ReconcileRequest {
    core::SessionId session_id;
    core::TaskId task_id;
    core::FileId file_id;
    std::string expected_sha256;
    uint64_t file_size{0};
    uint64_t receiver_claimed_offset{0};
};

struct ReconcileResult {
    bool can_resume{false};
    uint64_t resume_offset{0};
};

// Validates receiver resumption claims against authoritative sender manifest and SQLite bounds
[[nodiscard]] core::ErrorCode reconcile_reconnect(
    const ReconcileRequest& req,
    const storage::TaskRecord& current_task,
    ReconcileResult& out_result
);

} // namespace dibyt::transfer
