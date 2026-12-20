#include "common/transfer/engine.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <fstream>
#include <mutex>
#include <thread>

#include "common/transfer/checkpoint.hpp"
#include "common/transfer/recovery.hpp"
#include "common/transfer/transfer_lock.hpp"

namespace dibyt::transfer {

using core::ErrorCode;
using TS = core::contract::TransferState;

namespace {

// Keeps only the selected files ("dir/" keeps everything under dir). False, with the
// first selection that matched nothing, when a selection is not in the manifest.
bool keep_selected(manifest::Manifest& manifest, const std::vector<std::string>& selection, std::string& out_unknown) {
    std::vector<bool> used(selection.size(), false);
    std::vector<manifest::FileEntry> kept;
    uint64_t total = 0;
    for (auto& file : manifest.files) {
        bool keep = false;
        for (size_t i = 0; i < selection.size(); ++i) {
            const auto& s = selection[i];
            const bool folder = !s.empty() && s.back() == '/';
            if (folder ? file.relative_path.rfind(s, 0) == 0 : file.relative_path == s) {
                used[i] = true;
                keep = true;
            }
        }
        if (keep) {
            total += file.size_bytes;
            kept.push_back(std::move(file));
        }
    }
    for (size_t i = 0; i < selection.size(); ++i) {
        if (!used[i]) {
            out_unknown = selection[i];
            return false;
        }
    }
    manifest.files = std::move(kept);
    manifest.total_size_bytes = total;
    return true;
}

// A held lease is renewed well before it expires (scheduler default TTL: 15 s).
constexpr auto kLeaseRenewInterval = std::chrono::seconds(5);
// How often a running transfer looks for pause/cancel requests from other processes.
constexpr auto kControlPollInterval = std::chrono::milliseconds(100);

constexpr int kStopNone = 0;
constexpr int kStopPause = 1;
constexpr int kStopCancel = 2;

class LocalChunkSource final : public ChunkSource {
public:
    explicit LocalChunkSource(std::filesystem::path root) : root_(std::move(root)) {}

    ErrorCode read(std::string_view relative_path, uint64_t offset, std::span<uint8_t> out,
                   size_t& out_read) override {
        out_read = 0;
        if (open_path_ != relative_path) {
            in_.close();
            in_.clear();
            in_.open(root_ / std::filesystem::path(relative_path), std::ios::binary);
            if (!in_.is_open()) {
                open_path_.clear();
                return ErrorCode::kSourceMutated;
            }
            open_path_ = relative_path;
        }
        in_.clear();
        in_.seekg(static_cast<std::streamoff>(offset));
        in_.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(out.size()));
        if (in_.bad()) {
            return ErrorCode::kStorageError;
        }
        out_read = static_cast<size_t>(in_.gcount());
        return ErrorCode::kOk;
    }

private:
    std::filesystem::path root_;
    std::string open_path_;
    std::ifstream in_;
};

class RemoteChunkSource final : public ChunkSource {
public:
    RemoteChunkSource(const RemoteEndpoint& endpoint, std::string manifest_id, std::atomic<uint32_t>& connected,
                      std::string& last_error, std::mutex& last_error_mutex)
        : endpoint_(endpoint), manifest_id_(std::move(manifest_id)), connected_(connected),
          last_error_(last_error), last_error_mutex_(last_error_mutex) {}
    ~RemoteChunkSource() override { count_connection(false); }

    ErrorCode read(std::string_view relative_path, uint64_t offset, std::span<uint8_t> out,
                   size_t& out_read) override {
        out_read = 0;
        auto err = session_.is_open() ? ErrorCode::kOk : session_.open(endpoint_);
        const bool opened = err == ErrorCode::kOk;
        count_connection(opened);
        if (opened) {
            err = session_.read_chunk(manifest_id_, relative_path, offset,
                                      out.first(std::min<size_t>(out.size(), protocol::kMaxChunkBytes)),
                                      out_read);
            count_connection(session_.is_open());
        }
        waiting_ = !opened && connected_.load() > 0;
        if (err != ErrorCode::kOk && !session_.last_error_message().empty()) {
            std::lock_guard lock(last_error_mutex_);
            last_error_ = session_.last_error_message();
        }
        return err;
    }

    bool waiting_for_connection() const override { return waiting_; }

private:
    void count_connection(bool connected) {
        if (connected != counted_) {
            connected ? ++connected_ : --connected_;
            counted_ = connected;
        }
    }

    const RemoteEndpoint& endpoint_;
    std::string manifest_id_;
    RemoteSession session_;
    std::atomic<uint32_t>& connected_; // open sessions of all workers of this transfer
    bool counted_{false};
    bool waiting_{false};
    std::string& last_error_;
    std::mutex& last_error_mutex_;
};

std::filesystem::path lock_path(const std::filesystem::path& destination_root, const core::SessionId& id) {
    return destination_root / kStagingDirName / (id.value() + ".lock");
}

std::filesystem::path part_path(const std::filesystem::path& destination_root, const core::TaskId& id) {
    return destination_root / kStagingDirName / ("task_" + id.value() + ".part");
}

// Cancel cleanup: deletes the staged bytes of every unfinished task and forgets
// their checkpoints. Files already moved into place are kept.
ErrorCode discard_partials(storage::Database& db, const std::filesystem::path& destination_root,
                           const core::SessionId& id) {
    std::vector<storage::TaskRecord> tasks;
    if (auto err = db.list_session_tasks(id, tasks); err != ErrorCode::kOk) {
        return err;
    }
    for (const auto& task : tasks) {
        if (task.status == storage::TaskStatus::kCompleted) {
            continue;
        }
        std::error_code ec;
        std::filesystem::remove(part_path(destination_root, task.id), ec);
        if (ec) {
            return ErrorCode::kStorageError;
        }
        if (auto err = db.rewind_checkpoint(task.id, 0); err != ErrorCode::kOk) {
            return err;
        }
    }
    return ErrorCode::kOk;
}

// Walks the contract state machine to `transferring` from wherever a stopped,
// failed or interrupted transfer was left (verifying -> failed -> queued -> connecting).
ErrorCode advance_to_transferring(storage::Database& db, const core::SessionId& id) {
    for (int step = 0; step < 5; ++step) {
        storage::TransferRecord rec;
        if (auto err = db.get_transfer(id, rec); err != ErrorCode::kOk) {
            return err;
        }
        TS next = TS::kTransferring;
        switch (rec.state) {
            case TS::kTransferring:
                return ErrorCode::kOk;
            case TS::kVerifying: // the process stopped just before it marked the transfer complete
                next = TS::kFailed;
                break;
            case TS::kPaused:
            case TS::kFailed:
                next = TS::kQueued;
                break;
            case TS::kQueued:
                next = TS::kConnecting;
                break;
            case TS::kConnecting:
                next = TS::kTransferring;
                break;
            default:
                return ErrorCode::kConflict;
        }
        if (auto err = db.update_transfer_state(id, next); err != ErrorCode::kOk) {
            return err;
        }
    }
    return ErrorCode::kInternalError;
}

bool parse_host_port(const std::string& source, std::string& host, uint16_t& port) {
    const auto colon = source.rfind(':');
    if (colon == std::string::npos || colon == 0) {
        return false;
    }
    uint32_t value = 0;
    const char* first = source.data() + colon + 1;
    const char* last = source.data() + source.size();
    auto [ptr, ec] = std::from_chars(first, last, value);
    if (ec != std::errc{} || ptr != last || value == 0 || value > 65535) {
        return false;
    }
    host = source.substr(0, colon);
    port = static_cast<uint16_t>(value);
    return true;
}

} // namespace

TransferEngine::TransferEngine(storage::Database& db, EngineConfig config)
    : db_(db), config_(config), scheduler_(db) {}

void TransferEngine::request_pause() noexcept {
    int expected = kStopNone;
    stop_request_.compare_exchange_strong(expected, kStopPause);
}

void TransferEngine::request_cancel() noexcept {
    stop_request_.store(kStopCancel);
}

bool TransferEngine::stop_requested() const noexcept {
    return stop_request_.load() != kStopNone;
}

ErrorCode TransferEngine::execute_local_parallel_transfer(
    const std::filesystem::path& source_root,
    const std::filesystem::path& destination_root,
    const manifest::Manifest& manifest
) {
    storage::TransferRecord transfer;
    transfer.collection_id = manifest.collection_id.value();
    std::error_code ec;
    const auto absolute_source = std::filesystem::absolute(source_root, ec);
    transfer.source = ec ? source_root.string() : absolute_source.string();
    return start(std::move(transfer), destination_root, manifest,
                 [&source_root] { return std::make_unique<LocalChunkSource>(source_root); });
}

ErrorCode TransferEngine::execute_remote_transfer(
    const RemoteEndpoint& endpoint,
    std::string_view collection_id,
    const std::filesystem::path& destination_root,
    manifest::Manifest& out_manifest
) {
    last_remote_error_.clear();
    protocol::ManifestResponse response;
    // Every worker session (and a later resume) must reach the server the first one saw.
    RemoteEndpoint pinned = endpoint;
    {
        RemoteSession session;
        auto err = session.open(endpoint);
        if (err == ErrorCode::kOk) {
            err = session.fetch_manifest(collection_id, response);
        }
        if (err != ErrorCode::kOk) {
            last_remote_error_ = session.last_error_message();
            return err;
        }
        pinned.fingerprint = session.peer_fingerprint();
    }
    if (auto err = validate_remote_manifest(response, ManifestLimits{}, out_manifest); err != ErrorCode::kOk) {
        last_remote_error_ = "the server sent an unsafe or invalid manifest";
        return err;
    }
    // Selection is checked against the manifest only: nothing outside it can be asked for.
    if (std::string unknown; !config_.only_paths.empty() && !keep_selected(out_manifest, config_.only_paths, unknown)) {
        last_remote_error_ = "not in this collection: " + unknown;
        return ErrorCode::kInvalidArgument;
    }

    storage::TransferRecord transfer;
    transfer.collection_id = response.collection_id;
    transfer.manifest_id = response.manifest_id;
    transfer.source = endpoint.host + ":" + std::to_string(endpoint.port);
    transfer.source_fingerprint = pinned.fingerprint;
    std::mutex error_mutex;
    std::atomic<uint32_t> connected{0};
    return start(std::move(transfer), destination_root, out_manifest,
                 [&pinned, &response, &connected, &error_mutex, this] {
                     return std::make_unique<RemoteChunkSource>(pinned, response.manifest_id, connected,
                                                                last_remote_error_, error_mutex);
                 });
}

ErrorCode TransferEngine::start(storage::TransferRecord transfer, const std::filesystem::path& destination_root,
                                const manifest::Manifest& manifest, const SourceFactory& make_source) {
    outcome_ = TransferOutcome::kCompleted;
    bytes_transferred_ = 0;
    if (manifest.files.empty()) {
        return ErrorCode::kOk;
    }
    std::error_code dir_ec;
    std::filesystem::create_directories(destination_root, dir_ec);
    if (ensure_free_space(destination_root, manifest.total_size_bytes) != ErrorCode::kOk) {
        last_remote_error_ = "not enough free disk space in " + destination_root.string();
        return ErrorCode::kStorageError;
    }

    namespace contract = core::contract;

    // 1. Durable transfer record (state machine per contract v1)
    core::SessionId session_id(contract::generate_id(contract::IdKind::kTransfer));
    transfer.id = session_id;
    transfer.destination = destination_root.string();
    transfer.state = TS::kQueued;
    transfer.bytes_total = manifest.total_size_bytes;
    transfer.files_total = manifest.files.size();
    if (auto err = db_.insert_transfer(transfer); err != ErrorCode::kOk) {
        return err;
    }
    last_session_id_ = session_id;

    // 2. One task per manifest file, persisted before any work starts
    expected_sha256_.clear();
    std::vector<storage::TaskRecord> tasks;
    tasks.reserve(manifest.files.size());
    for (size_t i = 0; i < manifest.files.size(); ++i) {
        const auto& f = manifest.files[i];
        expected_sha256_[f.relative_path] = f.sha256_hex;
        storage::TaskRecord tr;
        tr.id = core::TaskId(session_id.value() + "_t" + std::to_string(i));
        tr.session_id = session_id;
        tr.file_id = f.id;
        tr.relative_path = f.relative_path;
        tr.total_size = f.size_bytes;
        tasks.push_back(std::move(tr));
    }
    if (auto err = scheduler_.enqueue_session_tasks(session_id, tasks); err != ErrorCode::kOk) {
        (void)db_.update_transfer_state(session_id, TS::kFailed, contract::error_code_to_wire(err));
        return err;
    }

    TransferLock lock;
    if (!lock.try_acquire(lock_path(destination_root, session_id))) {
        return ErrorCode::kStorageError; // a fresh ID cannot be locked elsewhere; the folder is unusable
    }
    const auto err = execute(session_id, destination_root, manifest, 0, make_source);
    if (outcome_ != TransferOutcome::kPaused && err == ErrorCode::kOk) {
        lock.release();
        std::error_code ec;
        std::filesystem::remove(lock_path(destination_root, session_id), ec);
    }
    return err;
}

ErrorCode TransferEngine::resume_transfer(const core::SessionId& transfer_id,
                                          const std::filesystem::path& destination_root,
                                          const std::string& token, manifest::Manifest& out_manifest) {
    outcome_ = TransferOutcome::kCompleted;
    bytes_transferred_ = 0;
    last_remote_error_.clear();
    last_session_id_ = transfer_id;

    storage::TransferRecord record;
    if (auto err = db_.get_transfer(transfer_id, record); err != ErrorCode::kOk) {
        return err;
    }
    if (record.state == TS::kCompleted || record.state == TS::kCanceled) {
        return ErrorCode::kConflict;
    }
    TransferLock lock;
    if (!lock.try_acquire(lock_path(destination_root, transfer_id))) {
        return ErrorCode::kConflict; // another process is running this transfer
    }
    if (auto err = db_.set_requested_action(transfer_id, ""); err != ErrorCode::kOk) {
        return err;
    }

    // 1. The source must still offer exactly the manifest this transfer started with.
    RemoteEndpoint endpoint;
    std::mutex error_mutex;
    std::atomic<uint32_t> connected{0};
    SourceFactory make_source;
    const bool remote = !record.manifest_id.empty();
    if (remote) {
        if (!parse_host_port(record.source, endpoint.host, endpoint.port)) {
            return ErrorCode::kInvalidArgument;
        }
        endpoint.token = token;
        endpoint.fingerprint = record.source_fingerprint;
        protocol::ManifestResponse response;
        RemoteSession session;
        auto err = session.open(endpoint);
        if (err == ErrorCode::kOk) {
            err = session.fetch_manifest(record.collection_id, response);
        }
        if (err != ErrorCode::kOk) {
            last_remote_error_ = session.last_error_message();
            return err;
        }
        if (response.manifest_id != record.manifest_id) {
            last_remote_error_ = "the collection was published again; start a new fetch";
            return ErrorCode::kSourceMutated;
        }
        if (auto verr = validate_remote_manifest(response, ManifestLimits{}, out_manifest); verr != ErrorCode::kOk) {
            return verr;
        }
        make_source = [&endpoint, &record, &connected, &error_mutex, this] {
            return std::make_unique<RemoteChunkSource>(endpoint, record.manifest_id, connected,
                                                       last_remote_error_, error_mutex);
        };
    } else {
        if (auto err = manifest::build_collection_manifest(record.source, "fetch_job", {}, out_manifest);
            err != ErrorCode::kOk) {
            return err;
        }
        make_source = [&record] { return std::make_unique<LocalChunkSource>(record.source); };
    }

    std::vector<storage::TaskRecord> tasks;
    if (auto err = db_.list_session_tasks(transfer_id, tasks); err != ErrorCode::kOk) {
        return err;
    }
    // A download of selected files has tasks for those files only; resume the same set.
    if (remote) {
        std::vector<std::string> task_paths;
        for (const auto& task : tasks) {
            task_paths.push_back(task.relative_path);
        }
        if (std::string unknown; !keep_selected(out_manifest, task_paths, unknown)) {
            return ErrorCode::kSourceMutated;
        }
    }
    expected_sha256_.clear();
    std::unordered_map<std::string, uint64_t> sizes;
    for (const auto& f : out_manifest.files) {
        expected_sha256_[f.relative_path] = f.sha256_hex;
        sizes[f.relative_path] = f.size_bytes;
    }
    if (tasks.size() != out_manifest.files.size()) {
        return ErrorCode::kSourceMutated;
    }
    uint64_t still_needed = 0;
    for (const auto& task : tasks) {
        const auto it = sizes.find(task.relative_path);
        if (it == sizes.end() || it->second != task.total_size) {
            return ErrorCode::kSourceMutated;
        }
        still_needed += task.total_size - task.durable_offset;
    }
    if (ensure_free_space(destination_root, still_needed) != ErrorCode::kOk) {
        last_remote_error_ = "not enough free disk space in " + destination_root.string();
        return ErrorCode::kStorageError;
    }

    // 2. Re-check finished work instead of trusting the records.
    uint32_t completed = 0;
    for (const auto& task : tasks) {
        std::filesystem::path final_path;
        if (auto err = check_destination(destination_root, task.relative_path, OverwritePolicy::kOverwrite,
                                         final_path);
            err != ErrorCode::kOk) {
            return err;
        }
        std::error_code ec;
        const bool final_ok = std::filesystem::is_regular_file(final_path, ec) &&
                              std::filesystem::file_size(final_path, ec) == task.total_size && !ec;
        storage::TaskStatus status = task.status;
        if (task.status == storage::TaskStatus::kCompleted && !final_ok) {
            status = storage::TaskStatus::kUnassigned; // finished file was removed: fetch it again
        } else if (task.status != storage::TaskStatus::kCompleted) {
            // A crash after the file was put in place, before the task was marked complete
            // (its staged copy may still exist): accept it only if its SHA-256 matches.
            std::string sha;
            if (final_ok && manifest::compute_file_sha256(final_path, sha) == ErrorCode::kOk &&
                sha == expected_sha256_[task.relative_path]) {
                status = storage::TaskStatus::kCompleted;
                std::filesystem::remove(part_path(destination_root, task.id), ec);
            } else if (task.status == storage::TaskStatus::kFailed) {
                status = storage::TaskStatus::kUnassigned; // a resume retries failed files
            }
        }
        if (status != task.status) {
            const uint32_t retries = status == storage::TaskStatus::kUnassigned ? 0 : task.retry_count;
            if (auto err = db_.set_task_status(task.id, status, retries); err != ErrorCode::kOk) {
                return err;
            }
        }
        completed += status == storage::TaskStatus::kCompleted ? 1 : 0;
    }

    // 3. Leases of a crashed process are dropped; staged bytes are re-verified per file.
    if (auto err = scheduler_.restore_session(transfer_id); err != ErrorCode::kOk) {
        return err;
    }
    stop_request_ = kStopNone;
    const auto err = execute(transfer_id, destination_root, out_manifest, completed, make_source);
    if (outcome_ != TransferOutcome::kPaused && err == ErrorCode::kOk) {
        lock.release();
        std::error_code ec;
        std::filesystem::remove(lock_path(destination_root, transfer_id), ec);
    }
    return err;
}

ErrorCode TransferEngine::execute(const core::SessionId& id, const std::filesystem::path& destination_root,
                                  const manifest::Manifest& manifest, uint32_t already_completed,
                                  const SourceFactory& make_source) {
    namespace contract = core::contract;
    if (auto err = advance_to_transferring(db_, id); err != ErrorCode::kOk) {
        return err;
    }
    if (config_.on_started) {
        config_.on_started(id);
    }

    RunState state;
    state.files_completed = already_completed;
    const auto total = static_cast<uint32_t>(manifest.files.size());

    // Pause/cancel requests from other processes arrive through the database.
    std::atomic<bool> run_finished{false};
    std::thread control_monitor([&] {
        while (!run_finished.load()) {
            storage::TransferRecord rec;
            if (db_.get_transfer(id, rec) == ErrorCode::kOk) {
                if (rec.requested_action == "cancel") {
                    request_cancel();
                } else if (rec.requested_action == "pause") {
                    request_pause();
                }
            }
            std::this_thread::sleep_for(kControlPollInterval);
        }
    });

    // Bounded worker pool; no more workers than files left
    const uint32_t remaining = std::max<uint32_t>(total - std::min(total, already_completed), 1);
    const uint32_t worker_count = std::clamp(config_.num_workers, 1u, std::min(remaining, 32u));
    std::vector<std::thread> workers;
    workers.reserve(worker_count);
    for (uint32_t i = 0; i < worker_count; ++i) {
        workers.emplace_back(&TransferEngine::worker_loop, this, i, std::cref(destination_root),
                             std::cref(make_source), std::ref(state));
    }
    for (auto& w : workers) {
        w.join();
    }
    run_finished = true;
    control_monitor.join();
    (void)db_.set_requested_action(id, "");

    if (stop_request_.load() == kStopCancel) {
        auto err = discard_partials(db_, destination_root, id);
        if (err == ErrorCode::kOk) {
            err = db_.update_transfer_state(id, TS::kCanceled);
        }
        outcome_ = TransferOutcome::kCanceled;
        return err;
    }
    if (state.files_completed.load() == total) {
        auto err = db_.update_transfer_progress(id, manifest.total_size_bytes, total);
        if (err == ErrorCode::kOk) {
            err = db_.update_transfer_state(id, TS::kVerifying);
        }
        if (err == ErrorCode::kOk) {
            err = db_.update_transfer_state(id, TS::kCompleted);
        }
        outcome_ = TransferOutcome::kCompleted;
        return err;
    }
    if (stop_request_.load() == kStopPause && !state.abort.load()) {
        outcome_ = TransferOutcome::kPaused;
        return db_.update_transfer_state(id, TS::kPaused);
    }

    auto err = static_cast<ErrorCode>(state.error.load());
    if (err == ErrorCode::kOk) {
        err = ErrorCode::kInternalError;
    }
    (void)db_.update_transfer_state(id, TS::kFailed, contract::error_code_to_wire(err));
    return err;
}

void TransferEngine::worker_loop(uint32_t worker_idx, const std::filesystem::path& destination_root,
                                 const SourceFactory& make_source, RunState& state) {
    const std::string worker_id = "worker_" + std::to_string(worker_idx);
    std::unique_ptr<ChunkSource> source; // created on first task, so idle workers open nothing
    std::vector<uint8_t> buffer(std::max<uint32_t>(config_.chunk_size_bytes, 4096));
    ExponentialBackoff backoff;
    uint32_t waits = 0;

    while (!state.abort.load() && !stop_requested()) {
        std::optional<scheduler::LeaseToken> lease;
        scheduler::ScheduledTask task;
        if (scheduler_.acquire_lease(worker_id, lease, task) != ErrorCode::kOk || !lease.has_value()) {
            break; // nothing left to lease
        }
        if (!source) {
            source = make_source();
        }

        bool stopped = false;
        auto err = copy_file(*source, *lease, task, destination_root, buffer, state, stopped);
        if (stopped) {
            (void)scheduler_.release_lease(*lease); // paused or canceled: not a failure
            break;
        }
        if (err == ErrorCode::kOk) {
            err = scheduler_.complete_task(*lease);
        }
        if (err == ErrorCode::kOk) {
            state.files_completed.fetch_add(1);
            continue;
        }
        if (state.abort.load()) {
            break; // another worker failed; its error is the one reported
        }
        if (source->waiting_for_connection() && classify_error(err) == ErrorClassification::kTransientRetryable) {
            (void)scheduler_.release_lease(*lease); // not this file's fault: no retry is used up
            std::this_thread::sleep_for(backoff.calculate_delay(++waits));
            continue;
        }

        // Network drops and busy servers are retried with backoff (bounded by the
        // scheduler's retry limit); everything else stops the whole transfer.
        const bool retryable = classify_error(err) == ErrorClassification::kTransientRetryable;
        int expected = static_cast<int>(ErrorCode::kOk);
        state.error.compare_exchange_strong(expected, static_cast<int>(err));
        if (!retryable) {
            state.error.store(static_cast<int>(err));
        }
        (void)scheduler_.report_failure(*lease, !retryable);
        if (!retryable) {
            state.abort.store(true);
            break;
        }
        std::this_thread::sleep_for(backoff.calculate_delay(task.retry_count + 1));
    }
}

ErrorCode TransferEngine::copy_file(ChunkSource& source, scheduler::LeaseToken& lease,
                                    const scheduler::ScheduledTask& task,
                                    const std::filesystem::path& destination_root,
                                    std::vector<uint8_t>& buffer, const RunState& state, bool& out_stopped) {
    out_stopped = false;
    std::filesystem::path final_path;
    if (auto err = check_destination(destination_root, task.relative_path, config_.overwrite_policy, final_path);
        err != ErrorCode::kOk) {
        return err;
    }

    // Resumes from the last checkpoint whose block hashes still match the staged file.
    CheckpointStream stream(db_);
    if (auto err = stream.open_or_resume(destination_root, task.id, task.total_size_bytes,
                                         config_.checkpoint_interval_bytes);
        err != ErrorCode::kOk) {
        return err;
    }

    auto last_renew = std::chrono::steady_clock::now();
    uint64_t offset = stream.durable_offset();
    while (offset < task.total_size_bytes) {
        if (state.abort.load()) {
            return ErrorCode::kInternalError; // stopped because another worker failed
        }
        if (stop_requested()) {
            out_stopped = true;
            return stream.checkpoint_now(); // keep every byte already written
        }
        const auto want = static_cast<size_t>(std::min<uint64_t>(buffer.size(), task.total_size_bytes - offset));
        size_t got = 0;
        if (auto err = source.read(task.relative_path, offset, std::span(buffer.data(), want), got);
            err != ErrorCode::kOk) {
            (void)stream.checkpoint_now(); // a retry continues from here
            return err;
        }
        if (got == 0) {
            return ErrorCode::kSourceMutated; // file is shorter than its manifest entry
        }
        bool committed = false;
        if (auto err = stream.write_chunk(offset, std::span<const uint8_t>(buffer.data(), got), committed);
            err != ErrorCode::kOk) {
            return err;
        }
        offset += got;
        bytes_transferred_.fetch_add(got);

        if (std::chrono::steady_clock::now() - last_renew >= kLeaseRenewInterval) {
            if (auto err = scheduler_.renew_lease(lease); err != ErrorCode::kOk) {
                return err;
            }
            last_renew = std::chrono::steady_clock::now();
        }
    }
    if (auto err = stream.finalize_transfer(); err != ErrorCode::kOk) {
        return err;
    }

    // Fence check: only the worker that still holds the lease may publish the file.
    if (auto err = scheduler_.renew_lease(lease); err != ErrorCode::kOk) {
        return err;
    }
    const auto err = publish_staged_file(stream.staging_path(), destination_root, task.relative_path,
                                         expected_sha256_.at(task.relative_path), task.total_size_bytes,
                                         config_.overwrite_policy);
    if (err == ErrorCode::kIntegrityMismatch) {
        stream.discard(); // the staged bytes are wrong: never resume from them
    }
    return err;
}

ErrorCode TransferEngine::request_control(storage::Database& db, const core::SessionId& transfer_id,
                                          const std::filesystem::path& destination_root, std::string_view action,
                                          std::string& out_message) {
    if (action != "pause" && action != "cancel") {
        return ErrorCode::kInvalidArgument;
    }
    storage::TransferRecord record;
    if (auto err = db.get_transfer(transfer_id, record); err != ErrorCode::kOk) {
        out_message = "transfer not found";
        return err;
    }

    TransferLock lock;
    if (!lock.try_acquire(lock_path(destination_root, transfer_id))) {
        // Running in another process: record the request; that process acts on it.
        if (action == "pause" && record.requested_action == "cancel") {
            out_message = "cancel already requested";
            return ErrorCode::kOk;
        }
        out_message = std::string(action) + " requested; the running transfer stops after its current chunk";
        return db.set_requested_action(transfer_id, action);
    }

    const std::string state(core::contract::to_string(record.state));
    if (action == "pause") {
        if (record.state == TS::kPaused) {
            out_message = "already paused";
            return ErrorCode::kOk;
        }
        if (record.state != TS::kQueued && record.state != TS::kConnecting && record.state != TS::kTransferring) {
            out_message = "cannot pause a " + state + " transfer";
            return ErrorCode::kConflict;
        }
        out_message = "paused";
        auto err = db.update_transfer_state(transfer_id, TS::kPaused);
        return err == ErrorCode::kOk ? db.set_requested_action(transfer_id, "") : err;
    }

    if (record.state == TS::kCanceled) {
        out_message = "already canceled";
        return ErrorCode::kOk;
    }
    if (record.state == TS::kCompleted) {
        out_message = "cannot cancel a completed transfer";
        return ErrorCode::kConflict;
    }
    auto err = discard_partials(db, destination_root, transfer_id);
    if (err == ErrorCode::kOk) {
        err = db.update_transfer_state(transfer_id, TS::kCanceled);
    }
    if (err == ErrorCode::kOk) {
        err = db.set_requested_action(transfer_id, "");
    }
    if (err == ErrorCode::kOk) {
        lock.release();
        std::error_code ec;
        std::filesystem::remove(lock_path(destination_root, transfer_id), ec);
        out_message = "canceled; partial files deleted";
    }
    return err;
}

} // namespace dibyt::transfer
