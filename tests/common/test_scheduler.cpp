#include <cassert>
#include <iostream>
#include <vector>
#include <thread>
#include "common/transfer/remote.hpp"
#include "common/transfer/scheduler.hpp"

// Test suite for dynamic task scheduler, lease fencing, and worker pool fairness
int main() {
    std::cout << "[TEST] Running Dynamic Task Scheduler & Lease Fencing Tests...\n";

    std::filesystem::path temp_db = std::filesystem::temp_directory_path() / "dibyt_sched_test.db";
    std::filesystem::remove(temp_db);

    dibyt::storage::Database db;
    assert(db.open(temp_db) == dibyt::core::ErrorCode::kOk);

    {
        dibyt::storage::TransferRecord transfer;
        transfer.id = dibyt::core::SessionId("sess_01");
        transfer.destination = "unused";
        assert(db.insert_transfer(transfer) == dibyt::core::ErrorCode::kOk);
    }

    dibyt::scheduler::SchedulerConfig config;
    config.default_lease_ttl_sec = 2; // Short 2-second lease for testing
    config.max_queue_depth = 100;

    dibyt::scheduler::TaskScheduler scheduler(db, config);

    // 1. Enqueue 3 tasks of uneven sizes: 10KB, 500MB, 1MB
    std::vector<dibyt::storage::TaskRecord> input_tasks;
    {
        dibyt::storage::TaskRecord t1;
        t1.id = dibyt::core::TaskId("task_small");
        t1.relative_path = "small.bin";
        t1.total_size = 10240; // 10 KiB
        input_tasks.push_back(t1);

        dibyt::storage::TaskRecord t2;
        t2.id = dibyt::core::TaskId("task_huge");
        t2.relative_path = "huge.bin";
        t2.total_size = 524288000; // 500 MiB
        input_tasks.push_back(t2);

        dibyt::storage::TaskRecord t3;
        t3.id = dibyt::core::TaskId("task_med");
        t3.relative_path = "med.bin";
        t3.total_size = 1048576; // 1 MiB
        input_tasks.push_back(t3);
    }

    assert(scheduler.enqueue_session_tasks(dibyt::core::SessionId("sess_01"), input_tasks) == dibyt::core::ErrorCode::kOk);
    assert(scheduler.pending_count() == 3);

    // 2. Worker 1 pulls work: must receive the LARGEST task first (LPT scheduling)
    std::optional<dibyt::scheduler::LeaseToken> lease_w1;
    dibyt::scheduler::ScheduledTask task_w1;
    assert(scheduler.acquire_lease("worker_01", lease_w1, task_w1) == dibyt::core::ErrorCode::kOk);
    assert(lease_w1.has_value());
    assert(task_w1.id == dibyt::core::TaskId("task_huge"));
    assert(task_w1.total_size_bytes == 524288000);
    assert(scheduler.pending_count() == 2);
    assert(scheduler.active_lease_count() == 1);

    // 3. Worker 2 pulls work: receives 1MB task
    std::optional<dibyt::scheduler::LeaseToken> lease_w2;
    dibyt::scheduler::ScheduledTask task_w2;
    assert(scheduler.acquire_lease("worker_02", lease_w2, task_w2) == dibyt::core::ErrorCode::kOk);
    assert(lease_w2.has_value());
    assert(task_w2.id == dibyt::core::TaskId("task_med"));

    // 4. Stale Worker Fencing Defense
    // Simulate Worker 1 and Worker 2 stalling until lease expires
    std::this_thread::sleep_for(std::chrono::milliseconds(2500)); // Sleep past 2s TTL

    // Housekeeping reclaims expired lease
    uint32_t reclaimed = scheduler.reclaim_expired_leases();
    assert(reclaimed >= 1); // Expired leased tasks reclaimed

    // Worker 3 now claims the huge task
    std::optional<dibyt::scheduler::LeaseToken> lease_w3;
    dibyt::scheduler::ScheduledTask task_w3;
    assert(scheduler.acquire_lease("worker_03", lease_w3, task_w3) == dibyt::core::ErrorCode::kOk);
    assert(lease_w3.has_value());
    assert(task_w3.id == dibyt::core::TaskId("task_huge"));
    // New fencing generation assigned
    assert(lease_w3->fence_generation > lease_w1->fence_generation);

    // Zombie Worker 1 attempts to complete task with OLD fence token: MUST BE FENCED OUT
    auto err_stale = scheduler.complete_task(*lease_w1);
    assert(err_stale == dibyt::core::ErrorCode::kTaskLeaseExpired);

    // The zombie cannot renew its lost lease either; the current holder can, and the
    // new expiry is written through to storage.
    assert(scheduler.renew_lease(*lease_w1) == dibyt::core::ErrorCode::kTaskLeaseExpired);
    const uint64_t old_expiry = lease_w3->expires_epoch_sec;
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    assert(scheduler.renew_lease(*lease_w3) == dibyt::core::ErrorCode::kOk);
    assert(lease_w3->expires_epoch_sec > old_expiry);
    {
        dibyt::storage::TaskRecord stored;
        assert(db.get_task(dibyt::core::TaskId("task_huge"), stored) == dibyt::core::ErrorCode::kOk);
        assert(stored.lease_expires_at == lease_w3->expires_epoch_sec);
        assert(stored.fence_generation == lease_w3->fence_generation);
    }

    // Valid Worker 3 completes task with CURRENT fence token: SUCCEEDS
    assert(scheduler.complete_task(*lease_w3) == dibyt::core::ErrorCode::kOk);
    // A completed task's lease cannot be renewed.
    assert(scheduler.renew_lease(*lease_w3) == dibyt::core::ErrorCode::kTaskLeaseExpired);

    // Pause gives a lease back: the task is pending again without a retry counted,
    // and the old token can no longer complete it.
    {
        std::optional<dibyt::scheduler::LeaseToken> lease;
        dibyt::scheduler::ScheduledTask task;
        assert(scheduler.acquire_lease("worker_04", lease, task) == dibyt::core::ErrorCode::kOk && lease);
        const size_t pending_before = scheduler.pending_count();
        assert(scheduler.release_lease(*lease) == dibyt::core::ErrorCode::kOk);
        assert(scheduler.pending_count() == pending_before + 1);
        assert(scheduler.release_lease(*lease) == dibyt::core::ErrorCode::kTaskLeaseExpired); // duplicate
        dibyt::storage::TaskRecord stored;
        assert(db.get_task(task.id, stored) == dibyt::core::ErrorCode::kOk);
        assert(stored.status == dibyt::storage::TaskStatus::kUnassigned && stored.retry_count == task.retry_count);
        std::optional<dibyt::scheduler::LeaseToken> again;
        dibyt::scheduler::ScheduledTask same;
        assert(scheduler.acquire_lease("worker_05", again, same) == dibyt::core::ErrorCode::kOk && again);
        assert(again->fence_generation > lease->fence_generation);
        assert(scheduler.complete_task(*lease) == dibyt::core::ErrorCode::kTaskLeaseExpired);
    }
    assert(scheduler.completed_count() == 1);

    // A collection as large as the manifest limit allows can be queued (default settings).
    {
        dibyt::storage::TransferRecord transfer;
        transfer.id = dibyt::core::SessionId("sess_large");
        transfer.destination = "unused";
        assert(db.insert_transfer(transfer) == dibyt::core::ErrorCode::kOk);
        std::vector<dibyt::storage::TaskRecord> many(dibyt::transfer::ManifestLimits{}.max_files);
        for (size_t i = 0; i < many.size(); ++i) {
            many[i].id = dibyt::core::TaskId("many_" + std::to_string(i));
            many[i].relative_path = std::to_string(i);
        }
        dibyt::scheduler::TaskScheduler large(db);
        assert(large.enqueue_session_tasks(transfer.id, many) == dibyt::core::ErrorCode::kOk);
        dibyt::scheduler::TaskScheduler restored(db);
        assert(restored.restore_session(transfer.id) == dibyt::core::ErrorCode::kOk);
        assert(restored.pending_count() == many.size());
    }

    db.close();
    std::filesystem::remove(temp_db);

    std::cout << "[SMOKE_TEST_PASSED] Dynamic task scheduler, LPT ordering, and lease fencing verified.\n";
    return 0;
}
