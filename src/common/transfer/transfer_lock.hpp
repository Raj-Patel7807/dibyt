#pragma once

#include <filesystem>

namespace dibyt::transfer {

// Exclusive OS file lock on `<destination>/.dibyt-staging/<transfer_id>.lock`, held
// while a process runs that transfer. Stops a second `resume` (or a cancel cleanup)
// from touching staging files another process is writing. The OS drops the lock when
// the process exits, so a crash never leaves a stale lock behind.
class TransferLock {
public:
    TransferLock() = default;
    ~TransferLock() { release(); }

    TransferLock(const TransferLock&) = delete;
    TransferLock& operator=(const TransferLock&) = delete;

    // Returns false if another process (or another TransferLock) holds it.
    [[nodiscard]] bool try_acquire(const std::filesystem::path& lock_path);
    void release() noexcept;
    [[nodiscard]] bool held() const noexcept { return handle_ != kNone; }

private:
#if defined(_WIN32)
    using Handle = void*;
    static constexpr Handle kNone = nullptr;
#else
    using Handle = int;
    static constexpr Handle kNone = -1;
#endif
    Handle handle_{kNone};
};

} // namespace dibyt::transfer
