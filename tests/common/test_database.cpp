#include <array>
#include <atomic>
#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "common/storage/database.hpp"

namespace fs = std::filesystem;
using dibyt::core::ErrorCode;
using dibyt::core::SessionId;
using dibyt::core::TaskId;
using dibyt::core::contract::TransferState;
using namespace dibyt::storage;

namespace {

// Builds strings by appending; avoids a GCC 12 -Wrestrict false positive on
// operator+(const char*, std::string&&) at -O3.
template <typename... Parts>
std::string cat(const Parts&... parts) {
    std::string out;
    (out.append(parts), ...);
    return out;
}

fs::path fresh_dir(const std::string& name) {
    fs::path dir = fs::temp_directory_path() / cat("dibyt_storage_", name);
    fs::remove_all(dir);
    fs::create_directories(dir);
    return dir;
}

TransferRecord make_transfer(const std::string& id, uint64_t bytes_total = 1000, uint64_t files = 2) {
    TransferRecord t;
    t.id = SessionId(id);
    t.destination = "/tmp/dest";
    t.bytes_total = bytes_total;
    t.files_total = files;
    return t;
}

TaskRecord make_task(const std::string& id, const std::string& session, const std::string& path,
                     uint64_t size) {
    TaskRecord t;
    t.id = TaskId(id);
    t.session_id = SessionId(session);
    t.file_id = dibyt::core::FileId(cat("f_", id));
    t.relative_path = path;
    t.total_size = size;
    return t;
}

const std::string kSha(64, 'a');

void test_fresh_database_and_records() {
    const fs::path dir = fresh_dir("fresh");
    const fs::path db_path = dir / "state" / "dibyt.db";
    Database db;
    assert(db.open(db_path) == ErrorCode::kOk);
    assert(db.is_open());
    assert(db.current_schema_version() == Database::kLatestSchemaVersion);
    assert(db.check_integrity() == ErrorCode::kOk);
#ifndef _WIN32
    const auto perms = fs::status(db_path).permissions();
    assert((perms & (fs::perms::group_all | fs::perms::others_all)) == fs::perms::none);
#endif

    // Collections: insert, read back, duplicate, missing
    CollectionRecord col;
    col.id = dibyt::core::CollectionId("col_1");
    col.name = "dataset";
    col.root_path = "/data/dataset";
    col.total_size_bytes = 300;
    col.file_count = 2;
    assert(db.insert_collection(col) == ErrorCode::kOk);
    assert(db.insert_collection(col) == ErrorCode::kConflict);
    CollectionRecord got;
    assert(db.get_collection(col.id, got) == ErrorCode::kOk);
    assert(got.name == "dataset" && got.root_path == "/data/dataset" && got.file_count == 2);
    assert(db.get_collection(dibyt::core::CollectionId("col_missing"), got) == ErrorCode::kNotFound);
    CollectionRecord unnamed = col;
    unnamed.id = dibyt::core::CollectionId("col_2");
    unnamed.name = "";
    assert(db.insert_collection(unnamed) == ErrorCode::kInvalidArgument); // CHECK constraint

    // Manifests are atomic: a bad file row rolls back the whole manifest
    ManifestRecord m;
    m.id = "man_1";
    m.collection_id = col.id;
    m.total_size_bytes = 300;
    m.file_count = 2;
    std::vector<ManifestFileRecord> files{{dibyt::core::FileId("f_a"), "a.bin", 100, kSha},
                                          {dibyt::core::FileId("f_b"), "a.bin", 200, kSha}};
    assert(db.insert_manifest(m, files) == ErrorCode::kConflict);
    ManifestRecord got_m;
    assert(db.get_manifest("man_1", got_m) == ErrorCode::kNotFound);
    files[1].relative_path = "dir/b.bin";
    assert(db.insert_manifest(m, files) == ErrorCode::kOk);
    assert(db.get_manifest("man_1", got_m) == ErrorCode::kOk && got_m.file_count == 2);
    std::vector<ManifestFileRecord> got_files;
    assert(db.list_manifest_files("man_1", got_files) == ErrorCode::kOk);
    assert(got_files.size() == 2 && got_files[0].relative_path == "a.bin");
    ManifestFileRecord one;
    assert(db.get_manifest_file("man_1", "a.bin", one) == ErrorCode::kOk);
    assert(one.relative_path == "a.bin" && one.sha256 == got_files[0].sha256);
    assert(db.get_manifest_file("man_1", "A.BIN", one) == ErrorCode::kNotFound);
    assert(db.get_manifest_file("man_x", "a.bin", one) == ErrorCode::kNotFound);
    ManifestRecord bad_hash = m;
    bad_hash.id = "man_2";
    bad_hash.version = 2;
    std::vector<ManifestFileRecord> short_hash{{dibyt::core::FileId("f_c"), "c.bin", 1, "abc"}};
    assert(db.insert_manifest(bad_hash, short_hash) == ErrorCode::kInvalidArgument);
    ManifestRecord orphan = m;
    orphan.id = "man_3";
    orphan.collection_id = dibyt::core::CollectionId("col_missing");
    assert(db.insert_manifest(orphan, {}) == ErrorCode::kInvalidArgument); // foreign key

    // Transfers follow the contract state machine
    assert(db.insert_transfer(make_transfer("trf_1")) == ErrorCode::kOk);
    assert(db.insert_transfer(make_transfer("trf_1")) == ErrorCode::kConflict);
    assert(db.update_transfer_state(SessionId("trf_1"), TransferState::kCompleted) == ErrorCode::kConflict);
    assert(db.update_transfer_state(SessionId("trf_1"), TransferState::kConnecting) == ErrorCode::kOk);
    assert(db.update_transfer_state(SessionId("trf_1"), TransferState::kConnecting) == ErrorCode::kOk);
    assert(db.update_transfer_state(SessionId("trf_1"), TransferState::kFailed, "network_error") == ErrorCode::kOk);
    TransferRecord tr;
    assert(db.get_transfer(SessionId("trf_1"), tr) == ErrorCode::kOk);
    assert(tr.state == TransferState::kFailed && tr.error_code == "network_error");
    assert(db.update_transfer_progress(SessionId("trf_1"), 2000, 1) == ErrorCode::kInvalidArgument);
    assert(db.update_transfer_progress(SessionId("trf_1"), 500, 1) == ErrorCode::kOk);
    assert(db.update_transfer_progress(SessionId("trf_missing"), 1, 1) == ErrorCode::kNotFound);
    assert(db.update_transfer_state(SessionId("trf_missing"), TransferState::kQueued) == ErrorCode::kNotFound);

    // Tasks: foreign key, duplicates, checkpoint bounds and monotonicity
    assert(db.insert_task(make_task("t_orphan", "trf_missing", "x.bin", 10)) == ErrorCode::kInvalidArgument);
    assert(db.insert_task(make_task("t_1", "trf_1", "a.bin", 1000)) == ErrorCode::kOk);
    assert(db.insert_task(make_task("t_1", "trf_1", "other.bin", 1000)) == ErrorCode::kConflict);
    assert(db.insert_task(make_task("t_2", "trf_1", "a.bin", 1000)) == ErrorCode::kConflict);
    assert(db.update_checkpoint(TaskId("t_1"), 400) == ErrorCode::kOk);
    assert(db.update_checkpoint(TaskId("t_1"), 300) == ErrorCode::kConflict);
    assert(db.update_checkpoint(TaskId("t_1"), 1001) == ErrorCode::kInvalidArgument);
    assert(db.update_checkpoint(TaskId("t_missing"), 1) == ErrorCode::kNotFound);
    TaskRecord task;
    assert(db.get_task(TaskId("t_1"), task) == ErrorCode::kOk);
    assert(task.durable_offset == 400 && task.status == TaskStatus::kUnassigned);
    // Reaching the full size is not completion: the file is not verified yet.
    assert(db.update_checkpoint(TaskId("t_1"), 1000) == ErrorCode::kOk);
    assert(db.get_task(TaskId("t_1"), task) == ErrorCode::kOk && task.status == TaskStatus::kUnassigned);

    // Verified blocks: contiguous only, recorded with the checkpoint, rewind drops later ones.
    assert(db.insert_task(make_task("t_blk", "trf_1", "blk.bin", 300)) == ErrorCode::kOk);
    const std::string h1(64, '1');
    const std::string h2(64, '2');
    assert(db.commit_block(TaskId("t_blk"), 0, 100, h1) == ErrorCode::kOk);
    assert(db.commit_block(TaskId("t_blk"), 50, 150, h2) == ErrorCode::kConflict); // overlaps
    assert(db.commit_block(TaskId("t_blk"), 100, 100, h2) == ErrorCode::kConflict); // empty
    assert(db.commit_block(TaskId("t_blk"), 100, 250, h2) == ErrorCode::kOk);
    std::vector<dibyt::storage::BlockRecord> blocks;
    assert(db.list_blocks(TaskId("t_blk"), blocks) == ErrorCode::kOk && blocks.size() == 2);
    assert(blocks[1].start_offset == 100 && blocks[1].end_offset == 250 && blocks[1].sha256 == h2);
    assert(db.get_task(TaskId("t_blk"), task) == ErrorCode::kOk && task.durable_offset == 250);
    assert(db.rewind_checkpoint(TaskId("t_blk"), 260) == ErrorCode::kInvalidArgument);
    assert(db.rewind_checkpoint(TaskId("t_blk"), 100) == ErrorCode::kOk);
    assert(db.list_blocks(TaskId("t_blk"), blocks) == ErrorCode::kOk && blocks.size() == 1);
    assert(db.get_task(TaskId("t_blk"), task) == ErrorCode::kOk && task.durable_offset == 100);

    // Pause/cancel requests
    assert(db.set_requested_action(SessionId("trf_1"), "pause") == ErrorCode::kOk);
    assert(db.set_requested_action(SessionId("trf_1"), "pause") == ErrorCode::kOk); // duplicate is fine
    assert(db.set_requested_action(SessionId("trf_1"), "explode") == ErrorCode::kInvalidArgument);
    assert(db.set_requested_action(SessionId("trf_missing"), "cancel") == ErrorCode::kNotFound);
    TransferRecord requested;
    assert(db.get_transfer(SessionId("trf_1"), requested) == ErrorCode::kOk);
    assert(requested.requested_action == "pause");
    assert(db.set_requested_action(SessionId("trf_1"), "") == ErrorCode::kOk);

    // Status changes away from leased clear the lease owner
    assert(db.insert_task(make_task("t_small", "trf_1", "s.bin", 10)) == ErrorCode::kOk);
    assert(db.record_task_lease(TaskId("t_small"), "w1", 99, 7) == ErrorCode::kOk);
    assert(db.get_task(TaskId("t_small"), task) == ErrorCode::kOk);
    assert(task.status == TaskStatus::kLeased && task.assigned_worker == "w1" && task.fence_generation == 7);
    assert(db.record_task_lease(TaskId("t_missing"), "w1", 99, 1) == ErrorCode::kNotFound);
    assert(db.set_task_status(TaskId("t_small"), TaskStatus::kUnassigned, 1) == ErrorCode::kOk);
    assert(db.get_task(TaskId("t_small"), task) == ErrorCode::kOk);
    assert(task.assigned_worker.empty() && task.retry_count == 1);

    // Metadata
    assert(db.set_metadata("device_id", "dev_A") == ErrorCode::kOk);
    assert(db.set_metadata("device_id", "dev_B") == ErrorCode::kOk);
    std::string value;
    assert(db.get_metadata("device_id", value) == ErrorCode::kOk && value == "dev_B");
    assert(db.get_metadata("absent", value) == ErrorCode::kNotFound);

    // Restart persistence: close and reopen
    db.close();
    assert(!db.is_open());
    assert(db.open(db_path) == ErrorCode::kOk);
    assert(db.get_task(TaskId("t_1"), task) == ErrorCode::kOk && task.durable_offset == 1000);
    assert(db.get_transfer(SessionId("trf_1"), tr) == ErrorCode::kOk && tr.bytes_verified == 500);
    assert(db.get_metadata("device_id", value) == ErrorCode::kOk && value == "dev_B");
    assert(db.list_manifest_files("man_1", got_files) == ErrorCode::kOk && got_files.size() == 2);

    // Online backup produces an openable copy
    const fs::path backup_path = dir / "backup.db";
    assert(db.backup_to(backup_path) == ErrorCode::kOk);
    db.close();
    Database restored;
    assert(restored.open(backup_path) == ErrorCode::kOk);
    assert(restored.get_task(TaskId("t_1"), task) == ErrorCode::kOk && task.durable_offset == 1000);
    assert(restored.check_integrity() == ErrorCode::kOk);
    restored.close();
    fs::remove_all(dir);
}

void test_transactions() {
    const fs::path dir = fresh_dir("txn");
    Database db;
    assert(db.open(dir / "dibyt.db") == ErrorCode::kOk);
    assert(db.insert_transfer(make_transfer("trf_t")) == ErrorCode::kOk);

    {
        Transaction txn(db);
        assert(db.insert_task(make_task("t_rolled_back", "trf_t", "r.bin", 5)) == ErrorCode::kOk);
        // destroyed without commit
    }
    TaskRecord task;
    assert(db.get_task(TaskId("t_rolled_back"), task) == ErrorCode::kNotFound);

    {
        Transaction outer(db);
        assert(db.insert_task(make_task("t_outer", "trf_t", "o.bin", 5)) == ErrorCode::kOk);
        {
            Transaction inner(db);
            assert(db.insert_task(make_task("t_inner", "trf_t", "i.bin", 5)) == ErrorCode::kOk);
            inner.rollback();
        }
        assert(outer.commit() == ErrorCode::kOk);
    }
    assert(db.get_task(TaskId("t_outer"), task) == ErrorCode::kOk);
    assert(db.get_task(TaskId("t_inner"), task) == ErrorCode::kNotFound);
    db.close();
    fs::remove_all(dir);
}

const std::string_view kV2 = "CREATE TABLE audit (id INTEGER PRIMARY KEY, note TEXT NOT NULL) STRICT;";
const std::string_view kBadV2 = "CREATE TABLE broken (;";

void test_migrations() {
    const fs::path dir = fresh_dir("migrate");
    const fs::path db_path = dir / "dibyt.db";
    {
        Database db;
        assert(db.open(db_path) == ErrorCode::kOk);
        assert(db.insert_transfer(make_transfer("trf_keep")) == ErrorCode::kOk);
    }

    // Test migrations go one step past the real schema.
    const uint32_t latest = Database::kLatestSchemaVersion;
    const auto with_extra = [](std::string_view sql) {
        std::vector<Migration> list(Database::default_migrations().begin(),
                                    Database::default_migrations().end());
        list.push_back({Database::kLatestSchemaVersion + 1, sql});
        return list;
    };

    // A failing migration rolls back and leaves the current version intact
    {
        const auto bad = with_extra(kBadV2);
        Database db;
        assert(db.open_with_migrations(db_path, bad) == ErrorCode::kStorageError);
        assert(!db.is_open());
        assert(db.open(db_path) == ErrorCode::kOk && db.current_schema_version() == latest);
    }

    // Forward migration applies once and preserves data
    const auto next = with_extra(kV2);
    {
        Database db;
        assert(db.open_with_migrations(db_path, next) == ErrorCode::kOk);
        assert(db.current_schema_version() == latest + 1);
        TransferRecord tr;
        assert(db.get_transfer(SessionId("trf_keep"), tr) == ErrorCode::kOk);
    }
    {
        Database db;
        assert(db.open_with_migrations(db_path, next) == ErrorCode::kOk); // idempotent reopen
        assert(db.current_schema_version() == latest + 1);
    }

    // An older binary refuses a newer schema instead of corrupting it
    {
        Database db;
        assert(db.open(db_path) == ErrorCode::kStorageError);
    }

    // Migration lists must be sequential
    {
        const std::array<Migration, 1> gap{{{2, kV2}}};
        Database db;
        assert(db.open_with_migrations(dir / "other.db", gap) == ErrorCode::kInvalidArgument);
    }
    fs::remove_all(dir);
}

void test_concurrency() {
    const fs::path dir = fresh_dir("concurrency");
    const fs::path db_path = dir / "dibyt.db";
    Database db;
    assert(db.open(db_path) == ErrorCode::kOk);
    assert(db.insert_transfer(make_transfer("trf_c")) == ErrorCode::kOk);

    constexpr int kThreads = 8;
    constexpr int kPerThread = 50;
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;

    // Threads sharing one connection, each committing its own transactions
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            for (int i = 0; i < kPerThread; ++i) {
                const std::string id = cat("t_", std::to_string(t), "_", std::to_string(i));
                Transaction txn(db);
                if (db.insert_task(make_task(id, "trf_c", cat(id, ".bin"), 100)) != ErrorCode::kOk ||
                    db.update_checkpoint(TaskId(id), 50) != ErrorCode::kOk ||
                    txn.commit() != ErrorCode::kOk) {
                    failures++;
                }
            }
        });
    }

    // A second connection (as another process would) writing concurrently
    Database other;
    assert(other.open(db_path) == ErrorCode::kOk);
    threads.emplace_back([&] {
        for (int i = 0; i < kPerThread; ++i) {
            if (other.set_metadata(cat("k", std::to_string(i)), "v") != ErrorCode::kOk) {
                failures++;
            }
        }
    });

    for (auto& th : threads) {
        th.join();
    }
    assert(failures == 0);

    std::vector<TaskRecord> tasks;
    assert(db.list_session_tasks(SessionId("trf_c"), tasks) == ErrorCode::kOk);
    assert(tasks.size() == static_cast<size_t>(kThreads * kPerThread));
    for (const auto& t : tasks) {
        assert(t.durable_offset == 50);
    }
    std::string v;
    assert(db.get_metadata("k49", v) == ErrorCode::kOk);
    other.close();
    db.close();
    fs::remove_all(dir);
}

void test_errors() {
    const fs::path dir = fresh_dir("errors");

    Database closed;
    TaskRecord task;
    assert(closed.get_task(TaskId("x"), task) == ErrorCode::kStorageError);
    assert(closed.insert_transfer(make_transfer("trf_x")) == ErrorCode::kStorageError);
    assert(closed.check_integrity() == ErrorCode::kStorageError);
    {
        Transaction txn(closed);
        assert(txn.commit() == ErrorCode::kStorageError);
    }

    Database db;
    assert(db.open(dir) == ErrorCode::kStorageError); // a directory, not a file
    assert(db.open("") == ErrorCode::kInvalidArgument);

    const fs::path garbage = dir / "garbage.db";
    {
        std::ofstream out(garbage, std::ios::binary);
        out << std::string(8192, 'x');
    }
    assert(db.open(garbage) == ErrorCode::kStorageError);
    assert(!db.is_open());
    fs::remove_all(dir);
}

} // namespace

int main() {
    test_fresh_database_and_records();
    test_transactions();
    test_migrations();
    test_concurrency();
    test_errors();
    std::cout << "[TEST_PASSED] SQLite storage: schema, constraints, transactions, migrations, "
                 "restart, concurrency, errors.\n";
    return 0;
}
