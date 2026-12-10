#pragma once

#include <filesystem>

#include "dibyt/core/error.hpp"

namespace dibyt::storage {

// Force a file's written data to stable storage (fsync / FlushFileBuffers).
// Call after flushing any user-space stream buffer and before recording progress.
[[nodiscard]] core::ErrorCode sync_file(const std::filesystem::path& path) noexcept;

// Persist directory entries (e.g. after rename). POSIX fsync on the directory;
// a no-op on Windows, where NTFS journals metadata.
[[nodiscard]] core::ErrorCode sync_directory(const std::filesystem::path& path) noexcept;

} // namespace dibyt::storage
