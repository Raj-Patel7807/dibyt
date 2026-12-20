// Pause, resume, cancel and recovery over a real loopback connection.
// Covers: pause in the same process and from another process, resume that
// re-checks staged blocks (a corrupted block is downloaded again), cancel during a
// transfer, duplicate and conflicting commands, server loss and restart, a
// transfer already running elsewhere, and a destination that cannot be written.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "common/manifest/manifest.hpp"
#include "common/networking/tcp.hpp"
#include "common/storage/database.hpp"
#include "common/transfer/engine.hpp"
#include "common/transfer/remote.hpp"
#include "common/transfer/transfer_lock.hpp"
#include "server/server.hpp"
#include "tls_test.hpp"

namespace fs = std::filesystem;
using dibyt::core::ErrorCode;
using dibyt::core::contract::TransferState;
namespace transfer = dibyt::transfer;
namespace storage = dibyt::storage;

namespace {

const std::string kToken = "pause-resume-test-token-0123456789";

void check(bool condition, const char* what) {
    if (!condition) {
        std::cerr << "FAILED: " << what << "\n";
        std::abort();
    }
}

void write_random_file(const fs::path& path, size_t n, uint32_t seed) {
    fs::create_directories(path.parent_path());
    std::mt19937 rng(seed);
    std::vector<char> bytes(n);
    for (auto& b : bytes) {
        b = static_cast<char>(rng());
    }
    std::ofstream out(path, std::ios::binary);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

std::string sha256_of(const fs::path& path) {
    std::string hex;
    check(dibyt::manifest::compute_file_sha256(path, hex) == ErrorCode::kOk, "hash file");
    return hex;
}

void publish(storage::Database& db, const fs::path& root, const std::string& collection_id) {
    dibyt::manifest::Manifest m;
    check(dibyt::manifest::build_collection_manifest(root, "test", {}, m) == ErrorCode::kOk, "scan source");
    storage::CollectionRecord col;
    col.id = dibyt::core::CollectionId(collection_id);
    col.name = "test";
    col.root_path = fs::weakly_canonical(root).string();
    col.total_size_bytes = m.total_size_bytes;
    col.file_count = m.files.size();
    check(db.insert_collection(col) == ErrorCode::kOk, "insert collection");
    storage::ManifestRecord rec;
    rec.id = "man_" + collection_id;
    rec.collection_id = col.id;
    rec.version = 1;
    rec.total_size_bytes = m.total_size_bytes;
    rec.file_count = m.files.size();
    std::vector<storage::ManifestFileRecord> files;
    for (const auto& f : m.files) {
        files.push_back({f.id, f.relative_path, f.size_bytes, f.sha256_hex});
    }
    check(db.insert_manifest(rec, files) == ErrorCode::kOk, "insert manifest");
}

transfer::RemoteEndpoint endpoint(uint16_t port) {
    transfer::RemoteEndpoint ep;
    ep.port = port;
    ep.token = kToken;
    ep.io_timeout = std::chrono::milliseconds(10000);
    return ep;
}

transfer::EngineConfig small_chunks() {
    transfer::EngineConfig config;
    config.num_workers = 2;
    config.chunk_size_bytes = 65536;
    config.checkpoint_interval_bytes = 1u << 20;
    return config;
}

// Calls `action` once the engine has written at least `bytes` in this run.
std::thread when_progress(const transfer::TransferEngine& engine, uint64_t bytes, std::function<void()> action) {
    return std::thread([&engine, bytes, action = std::move(action)] {
        while (engine.bytes_transferred() < bytes) {
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
        action();
    });
}

fs::path staging(const fs::path& dest) {
    return dest / ".dibyt-staging";
}

size_t count_parts(const fs::path& dest) {
    size_t n = 0;
    for (const auto& entry : fs::directory_iterator(staging(dest))) {
        if (entry.path().extension() == ".part") {
            ++n;
        }
    }
    return n;
}

TransferState state_of(storage::Database& db, const dibyt::core::SessionId& id) {
    storage::TransferRecord rec;
    check(db.get_transfer(id, rec) == ErrorCode::kOk, "read transfer");
    return rec.state;
}

struct Fixture {
    fs::path work;
    fs::path src;
    storage::Database server_db;
    std::unique_ptr<dibyt::server::DataPlaneServer> server;
    uint16_t port{0};
    std::string collection = "col_01JPAUSERESUMETEST000000";

    void start_server(uint16_t fixed_port) {
        dibyt::server::ServerConfig config;
        config.port = fixed_port;
        config.authenticate = [](std::string_view token) { return token == kToken; };
        config.tls = dibyt::test::server_tls(work / "tls");
        server = std::make_unique<dibyt::server::DataPlaneServer>(server_db, config);
        check(server->start() == ErrorCode::kOk, "server start");
        port = server->port();
    }
};

// 1. Pause in this process, corrupt one staged block, resume: only the bad block
//    and what follows it are downloaded again, and the result is byte-exact.
void test_pause_then_resume_rechecks_blocks(Fixture& f) {
    const fs::path dest = f.work / "dest_pause";
    storage::Database db;
    check(db.open(f.work / "pause.db") == ErrorCode::kOk, "open receiver db");

    transfer::TransferEngine engine(db, small_chunks());
    dibyt::manifest::Manifest m;
    auto watcher = when_progress(engine, 4u << 20, [&] {
        engine.request_pause();
        engine.request_pause(); // a duplicate request changes nothing
    });
    auto err = engine.execute_remote_transfer(endpoint(f.port), f.collection, dest, m);
    watcher.join();
    check(err == ErrorCode::kOk, "pause is not an error");
    check(engine.last_outcome() == transfer::TransferOutcome::kPaused, "outcome paused");
    const auto id = engine.last_transfer_id();
    check(state_of(db, id) == TransferState::kPaused, "state paused");
    check(!fs::exists(dest / "big.bin"), "paused file is not published");
    check(count_parts(dest) >= 1, "partial file kept while paused");

    // Find the big file's task and its committed blocks.
    std::vector<storage::TaskRecord> tasks;
    check(db.list_session_tasks(id, tasks) == ErrorCode::kOk, "list tasks");
    const storage::TaskRecord* big = nullptr;
    for (const auto& t : tasks) {
        if (t.relative_path == "big.bin") {
            big = &t;
        }
    }
    check(big != nullptr, "big task present");
    std::vector<storage::BlockRecord> blocks;
    check(db.list_blocks(big->id, blocks) == ErrorCode::kOk, "list blocks");
    check(blocks.size() >= 3, "several blocks committed before pause");
    check(big->durable_offset == blocks.back().end_offset, "durable offset matches last block");

    // Flip one byte inside the second block of the staged file.
    const fs::path part = staging(dest) / ("task_" + big->id.value() + ".part");
    check(fs::exists(part), "part file exists");
    {
        std::fstream io(part, std::ios::in | std::ios::out | std::ios::binary);
        io.seekg(static_cast<std::streamoff>(blocks[1].start_offset + 17));
        char c = 0;
        io.read(&c, 1);
        c = static_cast<char>(c ^ 0x5A);
        io.seekp(static_cast<std::streamoff>(blocks[1].start_offset + 17));
        io.write(&c, 1);
    }
    const uint64_t good_prefix = blocks[1].start_offset;

    // Pause on a paused transfer is a no-op.
    std::string message;
    check(transfer::TransferEngine::request_control(db, id, dest, "pause", message) == ErrorCode::kOk,
          "duplicate pause accepted");

    transfer::TransferEngine resumer(db, small_chunks());
    dibyt::manifest::Manifest m2;
    err = resumer.resume_transfer(id, dest, kToken, m2);
    check(err == ErrorCode::kOk, "resume succeeds");
    check(resumer.last_outcome() == transfer::TransferOutcome::kCompleted, "resume completed");
    check(state_of(db, id) == TransferState::kCompleted, "state completed");
    check(sha256_of(dest / "big.bin") == sha256_of(f.src / "big.bin"), "big file byte-exact");
    check(sha256_of(dest / "small" / "one.bin") == sha256_of(f.src / "small" / "one.bin"), "small file byte-exact");

    // Only the bytes after the last good block were fetched for the big file.
    // Small files may have been fetched in either run, so allow for them.
    const uint64_t big_size = fs::file_size(f.src / "big.bin");
    const uint64_t small_total = m2.total_size_bytes - big_size;
    check(resumer.bytes_transferred() >= big_size - good_prefix, "corrupt block downloaded again");
    check(resumer.bytes_transferred() <= big_size - good_prefix + small_total, "good blocks not downloaded again");
    check(count_parts(dest) == 0, "no partial files after completion");
    check(!fs::exists(staging(dest) / (id.value() + ".lock")), "lock file removed after completion");

    // A finished transfer cannot be resumed, paused or canceled.
    check(resumer.resume_transfer(id, dest, kToken, m2) == ErrorCode::kConflict, "resume after completion");
    check(transfer::TransferEngine::request_control(db, id, dest, "pause", message) == ErrorCode::kConflict,
          "pause after completion");
    check(transfer::TransferEngine::request_control(db, id, dest, "cancel", message) == ErrorCode::kConflict,
          "cancel after completion");
}

// 2. Pause from another process (separate database connection), then cancel the
//    paused transfer: partial files go away; repeating cancel is harmless.
void test_external_pause_then_cancel(Fixture& f) {
    const fs::path dest = f.work / "dest_external";
    const fs::path db_path = f.work / "external.db";
    storage::Database db;
    check(db.open(db_path) == ErrorCode::kOk, "open receiver db");

    // Small blocks mean a sync every 64 KiB, so the run easily outlasts the
    // 100 ms polling interval after the request is recorded.
    transfer::EngineConfig config = small_chunks();
    config.checkpoint_interval_bytes = 65536;
    transfer::TransferEngine engine(db, config);
    dibyt::manifest::Manifest m;
    std::atomic<bool> recorded{false};
    auto watcher = when_progress(engine, 1u << 20, [&] {
        storage::Database other;
        check(other.open(db_path) == ErrorCode::kOk, "open second connection");
        std::string message;
        check(transfer::TransferEngine::request_control(other, engine.last_transfer_id(), dest, "pause", message) ==
                  ErrorCode::kOk,
              "pause request recorded");
        recorded = true;
    });
    auto err = engine.execute_remote_transfer(endpoint(f.port), f.collection, dest, m);
    watcher.join();
    check(recorded.load(), "pause was requested");
    check(err == ErrorCode::kOk, "external pause is not an error");
    check(engine.last_outcome() == transfer::TransferOutcome::kPaused, "outcome paused by other process");
    const auto id = engine.last_transfer_id();
    check(state_of(db, id) == TransferState::kPaused, "state paused");
    check(count_parts(dest) >= 1, "partial kept");

    std::string message;
    check(transfer::TransferEngine::request_control(db, id, dest, "cancel", message) == ErrorCode::kOk, "cancel");
    check(state_of(db, id) == TransferState::kCanceled, "state canceled");
    check(count_parts(dest) == 0, "partials deleted on cancel");
    check(!fs::exists(staging(dest) / (id.value() + ".lock")), "lock removed on cancel");
    check(transfer::TransferEngine::request_control(db, id, dest, "cancel", message) == ErrorCode::kOk,
          "second cancel is a no-op");
    check(transfer::TransferEngine::request_control(db, id, dest, "pause", message) == ErrorCode::kConflict,
          "pause after cancel");
    transfer::TransferEngine resumer(db, small_chunks());
    check(resumer.resume_transfer(id, dest, kToken, m) == ErrorCode::kConflict, "resume after cancel");
    check(transfer::TransferEngine::request_control(db, id, dest, "stop", message) == ErrorCode::kInvalidArgument,
          "unknown action rejected");
}

// 3. Cancel while running; a pause racing with the cancel never wins.
void test_cancel_while_running(Fixture& f) {
    const fs::path dest = f.work / "dest_cancel";
    storage::Database db;
    check(db.open(f.work / "cancel.db") == ErrorCode::kOk, "open receiver db");

    transfer::TransferEngine engine(db, small_chunks());
    dibyt::manifest::Manifest m;
    auto watcher = when_progress(engine, 2u << 20, [&] {
        engine.request_cancel();
        engine.request_pause(); // a later pause must not undo the cancel
    });
    auto err = engine.execute_remote_transfer(endpoint(f.port), f.collection, dest, m);
    watcher.join();
    check(err == ErrorCode::kOk, "cancel is not an error");
    check(engine.last_outcome() == transfer::TransferOutcome::kCanceled, "outcome canceled");
    const auto id = engine.last_transfer_id();
    check(state_of(db, id) == TransferState::kCanceled, "state canceled");
    check(count_parts(dest) == 0, "partials deleted");
    check(!fs::exists(dest / "big.bin"), "unfinished file never published");
    check(!fs::exists(staging(dest) / (id.value() + ".lock")), "lock removed");
}

// 4. The server goes away mid-transfer: the transfer fails with a network error but
//    keeps its verified blocks; after the server restarts, resume finishes it.
void test_server_restart(Fixture& f) {
    const fs::path dest = f.work / "dest_restart";
    storage::Database db;
    check(db.open(f.work / "restart.db") == ErrorCode::kOk, "open receiver db");

    transfer::EngineConfig config = small_chunks();
    transfer::TransferEngine engine(db, config);
    dibyt::manifest::Manifest m;
    const uint16_t port = f.port;
    auto watcher = when_progress(engine, 3u << 20, [&] { f.server->stop(); });
    auto err = engine.execute_remote_transfer(endpoint(port), f.collection, dest, m);
    watcher.join();
    check(err != ErrorCode::kOk, "transfer fails while the server is down");
    const auto id = engine.last_transfer_id();
    check(state_of(db, id) == TransferState::kFailed, "state failed");

    f.start_server(port);
    check(f.port == port, "server back on the same port");
    transfer::TransferEngine resumer(db, config);
    dibyt::manifest::Manifest m2;
    err = resumer.resume_transfer(id, dest, kToken, m2);
    check(err == ErrorCode::kOk, "resume after server restart");
    check(state_of(db, id) == TransferState::kCompleted, "completed after restart");
    check(sha256_of(dest / "big.bin") == sha256_of(f.src / "big.bin"), "byte-exact after restart");
    check(resumer.bytes_transferred() < m2.total_size_bytes, "verified bytes kept across the failure");
}

// 5. A transfer that another process is running cannot be resumed twice.
void test_resume_while_locked(Fixture& f) {
    const fs::path dest = f.work / "dest_locked";
    storage::Database db;
    check(db.open(f.work / "locked.db") == ErrorCode::kOk, "open receiver db");

    transfer::TransferEngine engine(db, small_chunks());
    dibyt::manifest::Manifest m;
    auto watcher = when_progress(engine, 1u << 20, [&] { engine.request_pause(); });
    check(engine.execute_remote_transfer(endpoint(f.port), f.collection, dest, m) == ErrorCode::kOk, "paused run");
    watcher.join();
    const auto id = engine.last_transfer_id();

    transfer::TransferLock other_process;
    check(other_process.try_acquire(staging(dest) / (id.value() + ".lock")), "take the lock");
    transfer::TransferEngine resumer(db, small_chunks());
    check(resumer.resume_transfer(id, dest, kToken, m) == ErrorCode::kConflict, "second resume refused");

    // While the lock is held, a pause/cancel request is only recorded for the owner.
    std::string message;
    check(transfer::TransferEngine::request_control(db, id, dest, "cancel", message) == ErrorCode::kOk,
          "cancel recorded");
    check(transfer::TransferEngine::request_control(db, id, dest, "pause", message) == ErrorCode::kOk,
          "pause recorded");
    storage::TransferRecord rec;
    check(db.get_transfer(id, rec) == ErrorCode::kOk && rec.requested_action == "cancel",
          "pause does not replace a pending cancel");
    other_process.release();

    // Resume clears the stale request and finishes.
    check(resumer.resume_transfer(id, dest, kToken, m) == ErrorCode::kOk, "resume after lock released");
    check(state_of(db, id) == TransferState::kCompleted, "completed");
    check(sha256_of(dest / "big.bin") == sha256_of(f.src / "big.bin"), "byte-exact");
}

// 6. The destination is a file, not a folder: fails cleanly, writes nothing.
void test_unwritable_destination(Fixture& f) {
    const fs::path dest = f.work / "dest_is_a_file";
    { std::ofstream(dest) << "not a folder"; }
    storage::Database db;
    check(db.open(f.work / "unwritable.db") == ErrorCode::kOk, "open receiver db");
    transfer::TransferEngine engine(db, small_chunks());
    dibyt::manifest::Manifest m;
    check(engine.execute_remote_transfer(endpoint(f.port), f.collection, dest, m) != ErrorCode::kOk,
          "unwritable destination fails");
    check(fs::is_regular_file(dest), "existing file untouched");
}

// 7. More workers than the server has free connections: the extra workers wait for the
//    ones that are connected instead of using up the retries of their files.
void test_more_workers_than_connections(Fixture& f) {
    const fs::path src = f.work / "many";
    for (int i = 0; i < 12; ++i) {
        write_random_file(src / std::to_string(i), 6u << 20, static_cast<uint32_t>(100 + i));
    }
    const std::string collection = "col_01JLIMITEDSERVER00000000";
    publish(f.server_db, src, collection);

    dibyt::server::ServerConfig server_config;
    server_config.port = 0;
    server_config.max_connections = 1;
    server_config.authenticate = [](std::string_view token) { return token == kToken; };
    server_config.tls = dibyt::test::server_tls(f.work / "tls");
    dibyt::server::DataPlaneServer limited(f.server_db, server_config);
    check(limited.start() == ErrorCode::kOk, "limited server start");

    const fs::path dest = f.work / "dest_limited";
    storage::Database db;
    check(db.open(f.work / "limited.db") == ErrorCode::kOk, "open receiver db");
    transfer::EngineConfig config = small_chunks();
    config.num_workers = 8;
    config.checkpoint_interval_bytes = 65536; // slow enough to outlast every retry
    transfer::TransferEngine engine(db, config);
    dibyt::manifest::Manifest m;
    check(engine.execute_remote_transfer(endpoint(limited.port()), collection, dest, m) == ErrorCode::kOk,
          "transfer completes with fewer connections than workers");
    std::vector<storage::TaskRecord> tasks;
    check(db.list_session_tasks(engine.last_transfer_id(), tasks) == ErrorCode::kOk, "list tasks");
    for (const auto& t : tasks) {
        check(t.retry_count <= 1, "waiting for a free connection is not a failed attempt");
    }
    limited.stop();
}

// 8. The process died between two steps of finishing a transfer.
void test_crash_while_finishing(Fixture& f) {
    const fs::path dest = f.work / "dest_finishing";
    storage::Database db;
    check(db.open(f.work / "finishing.db") == ErrorCode::kOk, "open receiver db");
    transfer::TransferEngine engine(db, small_chunks());
    dibyt::manifest::Manifest m;
    auto watcher = when_progress(engine, 2u << 20, [&] { engine.request_pause(); });
    check(engine.execute_remote_transfer(endpoint(f.port), f.collection, dest, m) == ErrorCode::kOk, "paused run");
    watcher.join();
    const auto id = engine.last_transfer_id();

    // One file was linked into place, but its staged copy was not deleted yet and its
    // task was not marked complete.
    std::vector<storage::TaskRecord> tasks;
    check(db.list_session_tasks(id, tasks) == ErrorCode::kOk, "list tasks");
    for (const auto& t : tasks) {
        if (t.relative_path == "small/one.bin") {
            fs::create_directories(dest / "small");
            fs::remove(dest / "small" / "one.bin");
            fs::copy_file(f.src / "small" / "one.bin", staging(dest) / ("task_" + t.id.value() + ".part"),
                          fs::copy_options::overwrite_existing);
            fs::create_hard_link(staging(dest) / ("task_" + t.id.value() + ".part"), dest / "small" / "one.bin");
            check(db.set_task_status(t.id, storage::TaskStatus::kLeased, 0) == ErrorCode::kOk, "task left leased");
        }
    }
    transfer::TransferEngine resumer(db, small_chunks());
    check(resumer.resume_transfer(id, dest, kToken, m) == ErrorCode::kOk, "resume after a crash while publishing");
    check(sha256_of(dest / "small" / "one.bin") == sha256_of(f.src / "small" / "one.bin"), "published file kept");
    check(count_parts(dest) == 0, "leftover staged copy removed");

    // Every file was in place, but the record still said `verifying`.
    storage::TransferRecord rec;
    check(db.get_transfer(id, rec) == ErrorCode::kOk, "read transfer");
    rec.id = dibyt::core::SessionId("trf_01JVERIFYINGCRASH000000000");
    rec.state = TransferState::kVerifying;
    check(db.insert_transfer(rec) == ErrorCode::kOk, "insert interrupted transfer");
    for (auto t : tasks) {
        t.id = dibyt::core::TaskId(rec.id.value() + t.relative_path.substr(t.relative_path.rfind('/') + 1));
        t.session_id = rec.id;
        t.status = storage::TaskStatus::kCompleted;
        t.durable_offset = t.total_size;
        check(db.insert_task(t) == ErrorCode::kOk, "insert finished task");
    }
    transfer::TransferEngine finisher(db, small_chunks());
    check(finisher.resume_transfer(rec.id, dest, kToken, m) == ErrorCode::kOk, "resume after a crash while verifying");
    check(state_of(db, rec.id) == TransferState::kCompleted, "interrupted transfer completed");
    check(finisher.bytes_transferred() == 0, "nothing downloaded again");
}

} // namespace

int main() {
    check(dibyt::networking::init_network_subsystem(), "network init");

    Fixture f;
    f.work = fs::temp_directory_path() / "dibyt_pause_resume_test";
    fs::remove_all(f.work);
    f.src = f.work / "published";
    write_random_file(f.src / "big.bin", 64u << 20, 7); // large enough to pause mid-way
    write_random_file(f.src / "small" / "one.bin", 300000, 8);
    write_random_file(f.src / "small" / "two.bin", 1, 9);

    check(f.server_db.open(f.work / "server.db") == ErrorCode::kOk, "open server db");
    publish(f.server_db, f.src, f.collection);
    f.start_server(0);

    test_pause_then_resume_rechecks_blocks(f);
    test_external_pause_then_cancel(f);
    test_cancel_while_running(f);
    test_resume_while_locked(f);
    test_unwritable_destination(f);
    test_more_workers_than_connections(f);
    test_crash_while_finishing(f);
    test_server_restart(f); // last: it restarts the server

    f.server->stop();
    f.server.reset();
    f.server_db.close();
    fs::remove_all(f.work);
    dibyt::networking::shutdown_network_subsystem();
    std::cout << "test_pause_resume: all passed\n";
    return 0;
}
