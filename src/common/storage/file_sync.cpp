#include "common/storage/file_sync.hpp"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace dibyt::storage {

#ifdef _WIN32

core::ErrorCode sync_file(const std::filesystem::path& path) noexcept {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return core::ErrorCode::kStorageError;
    }
    const BOOL ok = FlushFileBuffers(h);
    CloseHandle(h);
    return ok ? core::ErrorCode::kOk : core::ErrorCode::kStorageError;
}

core::ErrorCode sync_directory(const std::filesystem::path&) noexcept {
    return core::ErrorCode::kOk;
}

#else

namespace {

core::ErrorCode fsync_path(const std::filesystem::path& path, int flags) noexcept {
    const int fd = ::open(path.c_str(), flags | O_CLOEXEC);
    if (fd < 0) {
        return core::ErrorCode::kStorageError;
    }
#ifdef __APPLE__
    int rc = ::fcntl(fd, F_FULLFSYNC);
    if (rc != 0) {
        rc = ::fsync(fd);
    }
#else
    const int rc = ::fsync(fd);
#endif
    ::close(fd);
    return rc == 0 ? core::ErrorCode::kOk : core::ErrorCode::kStorageError;
}

} // namespace

core::ErrorCode sync_file(const std::filesystem::path& path) noexcept {
    return fsync_path(path, O_RDONLY);
}

core::ErrorCode sync_directory(const std::filesystem::path& path) noexcept {
    return fsync_path(path, O_RDONLY | O_DIRECTORY);
}

#endif

} // namespace dibyt::storage
