#include "common/transfer/staging.hpp"
#include "common/manifest/manifest.hpp"
#include "common/security/auth.hpp"
#include "common/storage/file_sync.hpp"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <random>
#include <sstream>

#if !defined(_WIN32)
    #include <unistd.h>
    #include <fcntl.h>
#endif

namespace dibyt::transfer {

namespace {

std::string generate_random_tag() {
    static thread_local std::mt19937_64 rng(
        static_cast<uint64_t>(std::chrono::high_resolution_clock::now().time_since_epoch().count())
    );
    uint64_t r = rng();
    std::ostringstream oss;
    oss << std::hex << r;
    return oss.str();
}


core::ErrorCode resolve_inside(const std::filesystem::path& root, std::string_view relative_path,
                               std::filesystem::path& out) {
    return security::FilesystemJail(root).resolve_safe_path(relative_path, out) == core::ErrorCode::kOk
               ? core::ErrorCode::kOk
               : core::ErrorCode::kSecurityViolation;
}

core::ErrorCode move_into_place(const std::filesystem::path& staging_path,
                                const std::filesystem::path& final_path, OverwritePolicy policy) {
    std::error_code ec;
    if (policy == OverwritePolicy::kOverwrite) {
        // rename() replaces an existing file in one atomic step.
        std::filesystem::rename(staging_path, final_path, ec);
        return ec ? core::ErrorCode::kStorageError : core::ErrorCode::kOk;
    }

    // No overwrite: a hard link fails if the target exists, so a file created by
    // someone else in the meantime is never replaced. Then drop the staging name.
    std::filesystem::create_hard_link(staging_path, final_path, ec);
    if (ec == std::errc::file_exists) {
        return core::ErrorCode::kConflict;
    }
    if (!ec) {
        std::filesystem::remove(staging_path, ec);
        return core::ErrorCode::kOk; // a leftover staging name is harmless
    }
    // Filesystems without hard links: check, then rename (small race window).
    if (std::filesystem::exists(final_path, ec)) {
        return core::ErrorCode::kConflict;
    }
    std::filesystem::rename(staging_path, final_path, ec);
    return ec ? core::ErrorCode::kStorageError : core::ErrorCode::kOk;
}

} // namespace

StagedFileWriter::StagedFileWriter(StagedFileWriter&& other) noexcept
    : staging_path_(std::move(other.staging_path_)),
      final_path_(std::move(other.final_path_)),
      destination_root_(std::move(other.destination_root_)),
      relative_path_(std::move(other.relative_path_)),
      expected_sha256_hex_(std::move(other.expected_sha256_hex_)),
      expected_total_size_(other.expected_total_size_),
      bytes_written_(other.bytes_written_),
      policy_(other.policy_),
      file_stream_(std::move(other.file_stream_)),
      is_finalized_(other.is_finalized_) {
    other.is_finalized_ = true; // Prevent destructor of moved-from instance from unlinking
}

StagedFileWriter& StagedFileWriter::operator=(StagedFileWriter&& other) noexcept {
    if (this != &other) {
        abort();
        staging_path_ = std::move(other.staging_path_);
        final_path_ = std::move(other.final_path_);
        destination_root_ = std::move(other.destination_root_);
        relative_path_ = std::move(other.relative_path_);
        expected_sha256_hex_ = std::move(other.expected_sha256_hex_);
        expected_total_size_ = other.expected_total_size_;
        bytes_written_ = other.bytes_written_;
        policy_ = other.policy_;
        file_stream_ = std::move(other.file_stream_);
        is_finalized_ = other.is_finalized_;
        other.is_finalized_ = true;
    }
    return *this;
}

core::ErrorCode StagedFileWriter::open(
    const std::filesystem::path& destination_root,
    std::string_view relative_target_path,
    std::string_view expected_sha256_hex,
    uint64_t expected_total_size,
    OverwritePolicy policy
) {
    abort();
    policy_ = policy;
    expected_sha256_hex_ = expected_sha256_hex;
    expected_total_size_ = expected_total_size;
    bytes_written_ = 0;
    is_finalized_ = false;

    destination_root_ = destination_root;
    relative_path_ = std::string(relative_target_path);
    if (auto err = check_destination(destination_root, relative_target_path, policy_, final_path_);
        err != core::ErrorCode::kOk) {
        return err;
    }

    std::error_code ec;
    // Ensure staging directory exists within the SAME destination root to guarantee atomic rename
    std::filesystem::path staging_dir = destination_root / kStagingDirName;
    std::filesystem::create_directories(staging_dir, ec);
    if (ec) {
        return core::ErrorCode::kStorageError;
    }

    // Construct unique staging file name
    std::string tag = generate_random_tag();
    staging_path_ = staging_dir / ("dibyt_part_" + tag + ".tmp");

    file_stream_.open(staging_path_, std::ios::binary | std::ios::trunc | std::ios::out);
    if (!file_stream_.is_open()) {
        return core::ErrorCode::kStorageError;
    }

    return core::ErrorCode::kOk;
}

core::ErrorCode StagedFileWriter::append_chunk(std::span<const uint8_t> chunk) {
    if (!file_stream_.is_open() || is_finalized_) {
        return core::ErrorCode::kStorageError;
    }

    if (chunk.empty()) {
        return core::ErrorCode::kOk;
    }

    file_stream_.write(
        reinterpret_cast<const char*>(chunk.data()), 
        static_cast<std::streamsize>(chunk.size())
    );

    if (file_stream_.bad()) {
        return core::ErrorCode::kStorageError;
    }

    bytes_written_ += chunk.size();
    return core::ErrorCode::kOk;
}

core::ErrorCode StagedFileWriter::flush_to_disk() {
    if (!file_stream_.is_open()) {
        return core::ErrorCode::kStorageError;
    }
    file_stream_.flush();
    if (file_stream_.bad()) {
        return core::ErrorCode::kStorageError;
    }
    return storage::sync_file(staging_path_);
}

core::ErrorCode StagedFileWriter::finalize() {
    if (!file_stream_.is_open() || is_finalized_) {
        return core::ErrorCode::kStorageError;
    }

    // 1. Flush and close staging stream, then force the bytes to stable storage
    file_stream_.flush();
    const bool write_failed = file_stream_.bad();
    file_stream_.close();
    if (write_failed || storage::sync_file(staging_path_) != core::ErrorCode::kOk) {
        abort();
        return core::ErrorCode::kStorageError;
    }

    // 2. Size, SHA-256, jail check and atomic move
    if (bytes_written_ != expected_total_size_) {
        abort();
        return core::ErrorCode::kIntegrityMismatch;
    }
    if (auto err = publish_staged_file(staging_path_, destination_root_, relative_path_, expected_sha256_hex_,
                                       expected_total_size_, policy_);
        err != core::ErrorCode::kOk) {
        abort();
        return err;
    }
    is_finalized_ = true;
    return core::ErrorCode::kOk;
}

void StagedFileWriter::abort() noexcept {
    if (file_stream_.is_open()) {
        file_stream_.close();
    }
    if (!is_finalized_ && !staging_path_.empty()) {
        std::error_code ec;
        std::filesystem::remove(staging_path_, ec);
    }
    is_finalized_ = true;
}

core::ErrorCode check_destination(const std::filesystem::path& destination_root,
                                  std::string_view relative_path, OverwritePolicy policy,
                                  std::filesystem::path& out_final_path) {
    std::string sanitized;
    if (auto err = manifest::sanitize_relative_path(std::filesystem::path(relative_path), sanitized);
        err != core::ErrorCode::kOk) {
        return err;
    }

    // The staging folder belongs to Dibyt; a file must never be written into it
    // (compared ignoring ASCII case, for case-insensitive filesystems).
    std::string first = sanitized.substr(0, sanitized.find('/'));
    std::transform(first.begin(), first.end(), first.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (first == kStagingDirName) {
        return core::ErrorCode::kSecurityViolation;
    }

    // The final path must stay inside the destination even after resolving symlinks
    // already present there (e.g. "dest/sub" linking to "/etc").
    if (auto err = resolve_inside(destination_root, sanitized, out_final_path); err != core::ErrorCode::kOk) {
        return err;
    }
    std::error_code ec;
    if (policy == OverwritePolicy::kDisallow && std::filesystem::exists(out_final_path, ec)) {
        return core::ErrorCode::kConflict;
    }
    return core::ErrorCode::kOk;
}

core::ErrorCode publish_staged_file(const std::filesystem::path& staging_path,
                                    const std::filesystem::path& destination_root,
                                    std::string_view relative_path, std::string_view expected_sha256_hex,
                                    uint64_t expected_size, OverwritePolicy policy) {
    std::error_code ec;
    const auto size = std::filesystem::file_size(staging_path, ec);
    if (ec) {
        return core::ErrorCode::kStorageError;
    }
    if (size != expected_size) {
        return core::ErrorCode::kIntegrityMismatch;
    }
    std::string computed;
    if (auto err = manifest::compute_file_sha256(staging_path, computed); err != core::ErrorCode::kOk) {
        return err;
    }
    if (computed != expected_sha256_hex) {
        return core::ErrorCode::kIntegrityMismatch;
    }

    // Create parent folders, then check again that the final path is still inside the
    // destination (a symlink may have appeared since the transfer started).
    std::filesystem::path final_path;
    if (auto err = check_destination(destination_root, relative_path, OverwritePolicy::kOverwrite, final_path);
        err != core::ErrorCode::kOk) {
        return err;
    }
    std::filesystem::create_directories(final_path.parent_path(), ec);
    if (ec) {
        return core::ErrorCode::kStorageError;
    }
    if (auto err = resolve_inside(destination_root, relative_path, final_path); err != core::ErrorCode::kOk) {
        return err;
    }
    if (auto err = move_into_place(staging_path, final_path, policy); err != core::ErrorCode::kOk) {
        return err;
    }
    (void)storage::sync_directory(final_path.parent_path()); // persist the rename itself
    return core::ErrorCode::kOk;
}

core::ErrorCode ensure_free_space(const std::filesystem::path& folder, uint64_t needed) {
    // Windows reports the drive's free space even for a folder that does not exist.
    std::error_code ec;
    if (!std::filesystem::is_directory(folder, ec)) {
        return core::ErrorCode::kStorageError;
    }
    const auto info = std::filesystem::space(folder, ec);
    return !ec && info.available >= needed ? core::ErrorCode::kOk : core::ErrorCode::kStorageError;
}

} // namespace dibyt::transfer
