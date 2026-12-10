#include "dibyt/scheduler/scheduler.hpp"
#include <algorithm>

namespace dibyt::scheduler {

uint64_t TaskScheduler::current_epoch_sec() noexcept {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()
        ).count()
    );
}

TaskScheduler::TaskScheduler(storage::Database& db, SchedulerConfig config)
    : db_(db), config_(config) {}

namespace {

storage::TaskStatus to_storage_status(LifecycleState state) noexcept {
    switch (state) {
        case LifecycleState::kPending:
        case LifecycleState::kRetryableFailed:
            return storage::TaskStatus::kUnassigned;
        case LifecycleState::kLeased:
        case LifecycleState::kReceiving:
        case LifecycleState::kVerifying:
            return storage::TaskStatus::kLeased;
        case LifecycleState::kComplete:
            return storage::TaskStatus::kCompleted;
        case LifecycleState::kTerminalFailed:
            return storage::TaskStatus::kFailed;
    }
    return storage::TaskStatus::kUnassigned;
}

bool lease_matches(const ScheduledTask& task, const LeaseToken& token) noexcept {
    return task.current_lease.fence_generation == token.fence_generation &&
           task.current_lease.worker_id == token.worker_id;
}

} // namespace

core::ErrorCode TaskScheduler::persist_status(const ScheduledTask& task) {
    return db_.set_task_status(task.id, to_storage_status(task.state), task.retry_count);
}

void TaskScheduler::sort_queue() {
    // Fairness & makespan: Longest Processing Time first
    std::stable_sort(task_queue_.begin(), task_queue_.end(),
                     [](const ScheduledTask& a, const ScheduledTask& b) {
                         return a.total_size_bytes > b.total_size_bytes;
                     });
}

core::ErrorCode TaskScheduler::enqueue_session_tasks(
    const core::SessionId& session_id,
    const std::vector<storage::TaskRecord>& tasks
) {
    std::lock_guard<std::mutex> lock(mutex_);

    if (task_queue_.size() + tasks.size() > config_.max_queue_depth) {
        return core::ErrorCode::kStorageError; // Backpressure limit reached
    }

    // Persist all tasks atomically before they become leasable.
    storage::Transaction txn(db_);
    for (const auto& tr : tasks) {
        storage::TaskRecord rec = tr;
        rec.session_id = session_id;
        rec.status = storage::TaskStatus::kUnassigned;
        if (auto err = db_.insert_task(rec); err != core::ErrorCode::kOk) {
            return err;
        }
    }
    if (auto err = txn.commit(); err != core::ErrorCode::kOk) {
        return err;
    }

    for (const auto& tr : tasks) {
        ScheduledTask st;
        st.id = tr.id;
        st.session_id = session_id;
        st.file_id = tr.file_id;
        st.relative_path = tr.relative_path;
        st.total_size_bytes = tr.total_size;
        st.durable_offset = tr.durable_offset;
        st.state = LifecycleState::kPending;
        task_queue_.push_back(std::move(st));
    }
    sort_queue();
    return core::ErrorCode::kOk;
}

core::ErrorCode TaskScheduler::restore_session(const core::SessionId& session_id) {
    std::lock_guard<std::mutex> lock(mutex_);

    std::vector<storage::TaskRecord> records;
    if (auto err = db_.list_session_tasks(session_id, records); err != core::ErrorCode::kOk) {
        return err;
    }

    for (const auto& rec : records) {
        next_fence_generation_ = std::max(next_fence_generation_, rec.fence_generation + 1);
        const bool known = std::any_of(task_queue_.begin(), task_queue_.end(),
                                       [&](const ScheduledTask& t) { return t.id == rec.id; });
        if (known) {
            continue;
        }

        ScheduledTask st;
        st.id = rec.id;
        st.session_id = rec.session_id;
        st.file_id = rec.file_id;
        st.relative_path = rec.relative_path;
        st.total_size_bytes = rec.total_size;
        st.durable_offset = rec.durable_offset;
        st.retry_count = rec.retry_count;
        switch (rec.status) {
            case storage::TaskStatus::kCompleted:
                st.state = LifecycleState::kComplete;
                break;
            case storage::TaskStatus::kFailed:
                st.state = LifecycleState::kTerminalFailed;
                break;
            case storage::TaskStatus::kLeased:
            case storage::TaskStatus::kUnassigned:
                st.state = LifecycleState::kPending; // previous process's lease is gone
                break;
        }
        if (rec.status == storage::TaskStatus::kLeased) {
            if (auto err = persist_status(st); err != core::ErrorCode::kOk) {
                return err;
            }
        }
        task_queue_.push_back(std::move(st));
    }
    sort_queue();
    return core::ErrorCode::kOk;
}

core::ErrorCode TaskScheduler::acquire_lease(
    std::string_view worker_id,
    std::optional<LeaseToken>& out_lease,
    ScheduledTask& out_task
) {
    std::lock_guard<std::mutex> lock(mutex_);
    out_lease = std::nullopt;

    const uint64_t now = current_epoch_sec();

    for (auto& task : task_queue_) {
        bool is_claimable = task.state == LifecycleState::kPending ||
                            task.state == LifecycleState::kRetryableFailed;
        if ((task.state == LifecycleState::kLeased || task.state == LifecycleState::kReceiving) &&
            task.current_lease.expires_epoch_sec < now) {
            is_claimable = true;
        }
        if (!is_claimable) {
            continue;
        }

        LeaseToken token;
        token.task_id = task.id;
        token.worker_id = std::string(worker_id);
        token.lease_epoch_sec = now;
        token.expires_epoch_sec = now + config_.default_lease_ttl_sec;
        token.fence_generation = next_fence_generation_;

        // Persist the lease and its fence before handing it out.
        auto err = db_.record_task_lease(task.id, token.worker_id, token.expires_epoch_sec,
                                         token.fence_generation);
        if (err != core::ErrorCode::kOk) {
            return err;
        }
        ++next_fence_generation_;

        task.state = LifecycleState::kLeased;
        task.current_lease = token;
        out_lease = token;
        out_task = task;
        return core::ErrorCode::kOk;
    }

    return core::ErrorCode::kOk; // No pending tasks available (idle)
}

core::ErrorCode TaskScheduler::renew_lease(const LeaseToken& token) {
    std::lock_guard<std::mutex> lock(mutex_);

    for (auto& task : task_queue_) {
        if (task.id != token.task_id) {
            continue;
        }
        if (!lease_matches(task, token)) {
            return core::ErrorCode::kTaskLeaseExpired; // Stale worker fenced out
        }
        const uint64_t expires = current_epoch_sec() + config_.default_lease_ttl_sec;
        auto err = db_.record_task_lease(task.id, token.worker_id, expires, token.fence_generation);
        if (err != core::ErrorCode::kOk) {
            return err;
        }
        task.current_lease.expires_epoch_sec = expires;
        return core::ErrorCode::kOk;
    }

    return core::ErrorCode::kInvalidArgument;
}

core::ErrorCode TaskScheduler::transition_state(
    const LeaseToken& token,
    LifecycleState target_state
) {
    std::lock_guard<std::mutex> lock(mutex_);

    for (auto& task : task_queue_) {
        if (task.id != token.task_id) {
            continue;
        }
        if (!lease_matches(task, token)) {
            return core::ErrorCode::kTaskLeaseExpired;
        }
        ScheduledTask updated = task;
        updated.state = target_state;
        if (to_storage_status(updated.state) != to_storage_status(task.state)) {
            if (auto err = persist_status(updated); err != core::ErrorCode::kOk) {
                return err;
            }
        }
        task.state = target_state;
        return core::ErrorCode::kOk;
    }

    return core::ErrorCode::kInvalidArgument;
}

core::ErrorCode TaskScheduler::complete_task(const LeaseToken& token) {
    std::lock_guard<std::mutex> lock(mutex_);

    for (auto& task : task_queue_) {
        if (task.id != token.task_id) {
            continue;
        }
        // Strict fencing: a stale worker cannot complete a re-assigned task
        if (!lease_matches(task, token)) {
            return core::ErrorCode::kTaskLeaseExpired;
        }
        ScheduledTask updated = task;
        updated.state = LifecycleState::kComplete;
        if (auto err = persist_status(updated); err != core::ErrorCode::kOk) {
            return err;
        }
        task.state = updated.state;
        return core::ErrorCode::kOk;
    }

    return core::ErrorCode::kInvalidArgument;
}

core::ErrorCode TaskScheduler::report_failure(const LeaseToken& token, bool fatal) {
    std::lock_guard<std::mutex> lock(mutex_);

    for (auto& task : task_queue_) {
        if (task.id != token.task_id) {
            continue;
        }
        if (task.current_lease.fence_generation != token.fence_generation) {
            return core::ErrorCode::kTaskLeaseExpired;
        }
        ScheduledTask updated = task;
        updated.retry_count++;
        updated.state = (fatal || updated.retry_count >= updated.max_retries)
                            ? LifecycleState::kTerminalFailed
                            : LifecycleState::kRetryableFailed;
        if (auto err = persist_status(updated); err != core::ErrorCode::kOk) {
            return err;
        }
        task.retry_count = updated.retry_count;
        task.state = updated.state;
        return core::ErrorCode::kOk;
    }

    return core::ErrorCode::kInvalidArgument;
}

uint32_t TaskScheduler::reclaim_expired_leases() {
    std::lock_guard<std::mutex> lock(mutex_);
    const uint64_t now = current_epoch_sec();
    uint32_t reclaimed = 0;

    for (auto& task : task_queue_) {
        if ((task.state != LifecycleState::kLeased && task.state != LifecycleState::kReceiving) ||
            task.current_lease.expires_epoch_sec > now) {
            continue;
        }
        ScheduledTask updated = task;
        updated.retry_count++;
        updated.state = updated.retry_count >= updated.max_retries
                            ? LifecycleState::kTerminalFailed
                            : LifecycleState::kRetryableFailed;
        if (persist_status(updated) != core::ErrorCode::kOk) {
            continue; // keep in-memory state consistent with storage; retry next sweep
        }
        task.retry_count = updated.retry_count;
        task.state = updated.state;
        reclaimed++;
    }

    return reclaimed;
}

size_t TaskScheduler::pending_count() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return static_cast<size_t>(std::count_if(task_queue_.begin(), task_queue_.end(),
                         [](const ScheduledTask& t) {
                             return t.state == LifecycleState::kPending || 
                                    t.state == LifecycleState::kRetryableFailed;
                         }));
}

size_t TaskScheduler::active_lease_count() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return static_cast<size_t>(std::count_if(task_queue_.begin(), task_queue_.end(),
                         [](const ScheduledTask& t) {
                             return t.state == LifecycleState::kLeased || 
                                    t.state == LifecycleState::kReceiving ||
                                    t.state == LifecycleState::kVerifying;
                         }));
}

size_t TaskScheduler::completed_count() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return static_cast<size_t>(std::count_if(task_queue_.begin(), task_queue_.end(),
                         [](const ScheduledTask& t) {
                             return t.state == LifecycleState::kComplete;
                         }));
}

} // namespace dibyt::scheduler
