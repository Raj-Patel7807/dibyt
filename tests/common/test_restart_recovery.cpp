#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <vector>

#include "common/transfer/scheduler.hpp"
#include "common/storage/database.hpp"
#include "common/transfer/checkpoint.hpp"

namespace fs = std::filesystem;
using dibyt::core::ErrorCode;
using dibyt::core::SessionId;
using dibyt::core::TaskId;

// Simulates a process restart by closing and reopening the database between
// phases, and verifies scheduler leases and checkpoints survive it correctly.
int main() {
    const fs::path dir = fs::temp_directory_path() / "dibyt_restart_recovery";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const fs::path db_path = dir / "dibyt.db";
    const SessionId session("trf_restart");

    uint64_t last_fence = 0;

    // --- Process 1: enqueue, lease two tasks, complete one, checkpoint the other ---
    {
        dibyt::storage::Database db;
        assert(db.open(db_path) == ErrorCode::kOk);
        dibyt::storage::TransferRecord transfer;
        transfer.id = session;
        transfer.destination = dir.string();
        assert(db.insert_transfer(transfer) == ErrorCode::kOk);

        std::vector<dibyt::storage::TaskRecord> tasks(3);
        const char* names[] = {"a", "b", "c"};
        for (size_t i = 0; i < tasks.size(); ++i) {
            tasks[i].id = TaskId(std::string("t_") + names[i]);
            tasks[i].file_id = dibyt::core::FileId(std::string("f_") + names[i]);
            tasks[i].relative_path = std::string(names[i]) + ".bin";
            tasks[i].total_size = 3000 - i * 1000; // a=3000, b=2000, c=1000
        }

        dibyt::scheduler::TaskScheduler scheduler(db);
        assert(scheduler.enqueue_session_tasks(session, tasks) == ErrorCode::kOk);

        std::optional<dibyt::scheduler::LeaseToken> lease_a;
        std::optional<dibyt::scheduler::LeaseToken> lease_b;
        dibyt::scheduler::ScheduledTask st;
        assert(scheduler.acquire_lease("w1", lease_a, st) == ErrorCode::kOk && lease_a);
        assert(lease_a->task_id == TaskId("t_a"));
        assert(scheduler.acquire_lease("w2", lease_b, st) == ErrorCode::kOk && lease_b);
        assert(scheduler.complete_task(*lease_a) == ErrorCode::kOk);
        last_fence = lease_b->fence_generation;

        // t_b: 1200 bytes written, checkpoint interval 1000 -> durable at 1200
        dibyt::transfer::CheckpointStream stream(db);
        assert(stream.open_or_resume(dir, TaskId("t_b"), 2000, 1000) == ErrorCode::kOk);
        std::vector<uint8_t> chunk(1200, 0x5A);
        bool committed = false;
        assert(stream.write_chunk(0, chunk, committed) == ErrorCode::kOk && committed);
        // 300 more bytes that are never checkpointed (crash before commit)
        std::vector<uint8_t> dirty(300, 0x77);
        assert(stream.write_chunk(1200, dirty, committed) == ErrorCode::kOk && !committed);
        db.close(); // process dies
    }

    // Persisted state as seen by a fresh connection
    {
        dibyt::storage::Database db;
        assert(db.open(db_path) == ErrorCode::kOk);
        dibyt::storage::TaskRecord rec;
        assert(db.get_task(TaskId("t_a"), rec) == ErrorCode::kOk);
        assert(rec.status == dibyt::storage::TaskStatus::kCompleted);
        assert(db.get_task(TaskId("t_b"), rec) == ErrorCode::kOk);
        assert(rec.status == dibyt::storage::TaskStatus::kLeased);
        assert(rec.assigned_worker == "w2" && rec.fence_generation == last_fence);
        assert(rec.durable_offset == 1200);
    }

    // --- Process 2: restore and continue ---
    {
        dibyt::storage::Database db;
        assert(db.open(db_path) == ErrorCode::kOk);
        dibyt::scheduler::TaskScheduler scheduler(db);
        assert(scheduler.restore_session(session) == ErrorCode::kOk);
        assert(scheduler.completed_count() == 1);
        assert(scheduler.pending_count() == 2); // the dead lease on t_b was released
        assert(scheduler.active_lease_count() == 0);

        std::optional<dibyt::scheduler::LeaseToken> lease;
        dibyt::scheduler::ScheduledTask st;
        assert(scheduler.acquire_lease("w3", lease, st) == ErrorCode::kOk && lease);
        assert(lease->task_id == TaskId("t_b"));
        assert(st.durable_offset == 1200);
        assert(lease->fence_generation > last_fence); // stale w2 stays fenced out

        // Checkpoint resume truncates the uncommitted 300 bytes
        dibyt::transfer::CheckpointStream stream(db);
        assert(stream.open_or_resume(dir, TaskId("t_b"), 2000, 1000) == ErrorCode::kOk);
        assert(stream.durable_offset() == 1200);
        assert(fs::file_size(stream.staging_path()) == 1200);
        std::vector<uint8_t> rest(800, 0x5A);
        bool committed = false;
        assert(stream.write_chunk(1200, rest, committed) == ErrorCode::kOk && committed);
        assert(stream.durable_offset() == 2000);
        assert(stream.finalize_transfer() == ErrorCode::kOk);
        assert(scheduler.complete_task(*lease) == ErrorCode::kOk);

        // Restoring again must not duplicate tasks
        assert(scheduler.restore_session(session) == ErrorCode::kOk);
        assert(scheduler.completed_count() == 2 && scheduler.pending_count() == 1);
        db.close();
    }

    fs::remove_all(dir);
    std::cout << "[TEST_PASSED] Leases, fences and checkpoints survive a restart.\n";
    return 0;
}
