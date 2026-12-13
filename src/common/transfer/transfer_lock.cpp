#include "common/transfer/transfer_lock.hpp"

#if defined(_WIN32)
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #include <windows.h>
#else
    #include <fcntl.h>
    #include <sys/file.h>
    #include <unistd.h>
#endif

namespace dibyt::transfer {

bool TransferLock::try_acquire(const std::filesystem::path& lock_path) {
    release();
    std::error_code ec;
    std::filesystem::create_directories(lock_path.parent_path(), ec);
#if defined(_WIN32)
    HANDLE h = CreateFileW(lock_path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    OVERLAPPED overlapped{};
    if (!LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &overlapped)) {
        CloseHandle(h);
        return false;
    }
    handle_ = h;
#else
    const int fd = ::open(lock_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) {
        return false;
    }
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        ::close(fd);
        return false;
    }
    handle_ = fd;
#endif
    return true;
}

void TransferLock::release() noexcept {
    if (handle_ == kNone) {
        return;
    }
#if defined(_WIN32)
    CloseHandle(static_cast<HANDLE>(handle_));
#else
    ::close(handle_);
#endif
    handle_ = kNone;
}

} // namespace dibyt::transfer
