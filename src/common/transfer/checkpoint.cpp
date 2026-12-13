#include "common/transfer/checkpoint.hpp"
#include "common/storage/file_sync.hpp"
#include "common/transfer/staging.hpp"

#include <algorithm>
#include <vector>

namespace dibyt::transfer {

CheckpointStream::CheckpointStream(storage::Database& db) : db_(db) {}

CheckpointStream::~CheckpointStream() {
    if (stream_.is_open()) {
        stream_.close();
    }
}

core::ErrorCode CheckpointStream::open_or_resume(
    const std::filesystem::path& destination_root,
    const core::TaskId& task_id,
    uint64_t total_expected_size,
    uint64_t checkpoint_interval_bytes
) {
    if (stream_.is_open()) {
        stream_.close();
    }
    task_id_ = task_id;
    total_expected_size_ = total_expected_size;
    checkpoint_interval_bytes_ = std::max<uint64_t>(checkpoint_interval_bytes, 1);
    uncommitted_bytes_ = 0;
    block_hash_ = manifest::Sha256{};

    storage::TaskRecord record;
    if (auto err = db_.get_task(task_id_, record); err != core::ErrorCode::kOk) {
        return err;
    }

    std::error_code ec;
    const std::filesystem::path staging_dir = destination_root / kStagingDirName;
    std::filesystem::create_directories(staging_dir, ec);
    if (ec) {
        return core::ErrorCode::kStorageError;
    }
    staging_path_ = staging_dir / ("task_" + task_id_.value() + ".part");

    // Trust only bytes whose recorded block hash still matches the file.
    uint64_t verified = 0;
    if (auto err = verify_staged_blocks(verified); err != core::ErrorCode::kOk) {
        return err;
    }
    if (verified != record.durable_offset) {
        if (auto err = db_.rewind_checkpoint(task_id_, verified); err != core::ErrorCode::kOk) {
            return err;
        }
    }
    durable_offset_ = verified;

    // Cut off anything after the verified prefix (bytes written after the last
    // checkpoint, or a damaged block), then append from there.
    if (std::filesystem::exists(staging_path_, ec)) {
        if (std::filesystem::file_size(staging_path_, ec) != durable_offset_ || ec) {
            std::filesystem::resize_file(staging_path_, durable_offset_, ec);
            if (ec) {
                return core::ErrorCode::kStorageError;
            }
        }
    } else {
        std::ofstream create(staging_path_, std::ios::binary);
        if (!create.is_open()) {
            return core::ErrorCode::kStorageError;
        }
    }

    stream_.open(staging_path_, std::ios::in | std::ios::out | std::ios::binary);
    if (!stream_.is_open()) {
        return core::ErrorCode::kStorageError;
    }
    stream_.seekp(static_cast<std::streamoff>(durable_offset_));
    return core::ErrorCode::kOk;
}

core::ErrorCode CheckpointStream::verify_staged_blocks(uint64_t& out_verified) {
    out_verified = 0;
    std::vector<storage::BlockRecord> blocks;
    if (auto err = db_.list_blocks(task_id_, blocks); err != core::ErrorCode::kOk) {
        return err;
    }
    std::ifstream in(staging_path_, std::ios::binary);
    if (!in.is_open()) {
        return core::ErrorCode::kOk; // no staged file: nothing to trust
    }
    std::vector<uint8_t> buffer(65536);
    for (const auto& block : blocks) {
        if (block.start_offset != out_verified) {
            break;
        }
        manifest::Sha256 hash;
        uint64_t left = block.end_offset - block.start_offset;
        while (left > 0) {
            const auto want = static_cast<std::streamsize>(std::min<uint64_t>(left, buffer.size()));
            in.read(reinterpret_cast<char*>(buffer.data()), want);
            const auto got = static_cast<size_t>(in.gcount());
            if (got == 0) {
                break;
            }
            hash.update(std::span<const uint8_t>(buffer.data(), got));
            left -= got;
        }
        if (left != 0 || hash.final_hex() != block.sha256) {
            break; // file is shorter or the bytes changed
        }
        out_verified = block.end_offset;
    }
    return core::ErrorCode::kOk;
}

core::ErrorCode CheckpointStream::write_chunk(
    uint64_t offset, 
    std::span<const uint8_t> data,
    bool& out_checkpoint_committed
) {
    out_checkpoint_committed = false;

    if (!stream_.is_open()) {
        return core::ErrorCode::kStorageError;
    }

    // Strict contiguous sequencing enforcement: disallow gap or out-of-order writes
    if (offset != durable_offset_ + uncommitted_bytes_) {
        return core::ErrorCode::kProtocolViolation;
    }
    if (data.size() > total_expected_size_ - offset) {
        return core::ErrorCode::kProtocolViolation; // more bytes than the file has
    }

    if (data.empty()) {
        return core::ErrorCode::kOk;
    }

    stream_.write(
        reinterpret_cast<const char*>(data.data()), 
        static_cast<std::streamsize>(data.size())
    );

    if (stream_.bad()) {
        return core::ErrorCode::kStorageError;
    }

    block_hash_.update(data);
    uncommitted_bytes_ += data.size();

    // Check if checkpoint interval has elapsed or end-of-file reached
    uint64_t total_written = durable_offset_ + uncommitted_bytes_;
    if (uncommitted_bytes_ >= checkpoint_interval_bytes_ || total_written >= total_expected_size_) {
        auto err = commit_checkpoint_internal(total_written);
        if (err != core::ErrorCode::kOk) {
            return err;
        }
        out_checkpoint_committed = true;
    }

    return core::ErrorCode::kOk;
}

core::ErrorCode CheckpointStream::checkpoint_now() {
    if (uncommitted_bytes_ == 0) {
        return core::ErrorCode::kOk;
    }
    return commit_checkpoint_internal(durable_offset_ + uncommitted_bytes_);
}

core::ErrorCode CheckpointStream::commit_checkpoint_internal(uint64_t offset) {
    // 1. Force the bytes to stable storage. The offset must never be recorded (or
    //    acknowledged) before the data it covers is durable.
    stream_.flush();
    if (stream_.bad()) {
        return core::ErrorCode::kStorageError;
    }
    if (auto err = storage::sync_file(staging_path_); err != core::ErrorCode::kOk) {
        return err;
    }

    // 2. Record the block hash and the new offset in one transaction.
    if (auto err = db_.commit_block(task_id_, durable_offset_, offset, block_hash_.final_hex());
        err != core::ErrorCode::kOk) {
        return err;
    }
    block_hash_ = manifest::Sha256{};
    durable_offset_ = offset;
    uncommitted_bytes_ = 0;
    return core::ErrorCode::kOk;
}

core::ErrorCode CheckpointStream::finalize_transfer() {
    if (durable_offset_ < total_expected_size_) {
        return core::ErrorCode::kIntegrityMismatch;
    }
    if (stream_.is_open()) {
        stream_.close();
    }
    return core::ErrorCode::kOk;
}

void CheckpointStream::discard() noexcept {
    if (stream_.is_open()) {
        stream_.close();
    }
    uncommitted_bytes_ = 0;
    if (!staging_path_.empty()) {
        std::error_code ec;
        std::filesystem::remove(staging_path_, ec);
    }
    if (!task_id_.empty() && db_.rewind_checkpoint(task_id_, 0) == core::ErrorCode::kOk) {
        durable_offset_ = 0;
    }
}

core::ErrorCode reconcile_reconnect(
    const ReconcileRequest& req,
    const storage::TaskRecord& current_task,
    ReconcileResult& out_result
) {
    out_result.can_resume = false;
    out_result.resume_offset = 0;

    // Validate identity matching
    if (req.task_id != current_task.id || req.session_id != current_task.session_id) {
        return core::ErrorCode::kInvalidArgument;
    }

    // Validate size and bounds
    if (req.file_size != current_task.total_size) {
        return core::ErrorCode::kSourceMutated;
    }

    // Invariant: Authoritative resume offset is bounded by the receiver's durable progress
    if (req.receiver_claimed_offset > current_task.total_size) {
        return core::ErrorCode::kProtocolViolation;
    }

    out_result.can_resume = true;
    out_result.resume_offset = req.receiver_claimed_offset;
    return core::ErrorCode::kOk;
}

} // namespace dibyt::transfer
