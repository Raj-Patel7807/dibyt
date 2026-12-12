#pragma once

#include <string>
#include <string_view>
#include <filesystem>
#include <span>
#include <vector>
#include <fstream>
#include <cstdint>
#include "common/error.hpp"
#include "common/types.hpp"

namespace dibyt::transfer {

// Folder inside every destination that holds partial files and receiver state.
inline constexpr std::string_view kStagingDirName = ".dibyt-staging";

enum class OverwritePolicy {
    kDisallow,      // Reject and abort if target file already exists (default secure)
    kOverwrite      // Atomically replace existing destination file
};

// Checks that `relative_path` is a safe target inside `destination_root`: canonical,
// not in the staging folder, inside the destination after resolving symlinks, and
// (with kDisallow) not already present. Errors: kSecurityViolation, kConflict.
// Fails with kStorageError when the folder's disk has less than `needed` bytes free,
// so a transfer stops before it starts instead of filling the disk half way.
[[nodiscard]] core::ErrorCode ensure_free_space(const std::filesystem::path& folder, uint64_t needed);

[[nodiscard]] core::ErrorCode check_destination(const std::filesystem::path& destination_root,
                                                std::string_view relative_path, OverwritePolicy policy,
                                                std::filesystem::path& out_final_path);

// Verifies a complete, synced staging file (size and SHA-256 against the manifest)
// and moves it to its destination: a hard link with kDisallow (never replaces a file,
// kConflict), one atomic rename with kOverwrite. The staging file is left in place on
// failure; the caller decides whether to keep or delete it.
[[nodiscard]] core::ErrorCode publish_staged_file(const std::filesystem::path& staging_path,
                                                  const std::filesystem::path& destination_root,
                                                  std::string_view relative_path,
                                                  std::string_view expected_sha256_hex,
                                                  uint64_t expected_size, OverwritePolicy policy);

// Destination staging and atomic commit manager
class StagedFileWriter {
public:
    StagedFileWriter() = default;
    ~StagedFileWriter() { abort(); }

    StagedFileWriter(const StagedFileWriter&) = delete;
    StagedFileWriter& operator=(const StagedFileWriter&) = delete;

    StagedFileWriter(StagedFileWriter&&) noexcept;
    StagedFileWriter& operator=(StagedFileWriter&&) noexcept;

    // Initialize temporary staging file in staging directory on same filesystem root.
    // Errors: kSecurityViolation (path escapes the destination or names the staging
    // folder), kConflict (target exists and policy is kDisallow), kStorageError.
    [[nodiscard]] core::ErrorCode open(
        const std::filesystem::path& destination_root,
        std::string_view relative_target_path,
        std::string_view expected_sha256_hex,
        uint64_t expected_total_size,
        OverwritePolicy policy = OverwritePolicy::kDisallow
    );

    // Stream incoming payload chunks into the staging file
    [[nodiscard]] core::ErrorCode append_chunk(std::span<const uint8_t> chunk);

    // Flush and synchronize dirty OS page cache to physical storage
    [[nodiscard]] core::ErrorCode flush_to_disk();

    // Verify cryptographic SHA-256 and atomically rename into target path
    [[nodiscard]] core::ErrorCode finalize();

    // Purge staging file if aborted or verification failed
    void abort() noexcept;

    [[nodiscard]] uint64_t bytes_written() const noexcept { return bytes_written_; }
    [[nodiscard]] const std::filesystem::path& staging_path() const noexcept { return staging_path_; }
    [[nodiscard]] const std::filesystem::path& final_path() const noexcept { return final_path_; }

private:
    std::filesystem::path staging_path_;
    std::filesystem::path final_path_;
    std::filesystem::path destination_root_;
    std::string relative_path_;
    std::string expected_sha256_hex_;
    uint64_t expected_total_size_{0};
    uint64_t bytes_written_{0};
    OverwritePolicy policy_{OverwritePolicy::kDisallow};
    std::ofstream file_stream_;
    bool is_finalized_{false};
};

} // namespace dibyt::transfer
