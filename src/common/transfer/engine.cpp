#include "common/transfer/engine.hpp"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <mutex>
#include <thread>

#include "common/transfer/recovery.hpp"

namespace dibyt::transfer {

using core::ErrorCode;

namespace {

// A held lease is renewed well before it expires (scheduler default TTL: 15 s).
constexpr auto kLeaseRenewInterval = std::chrono::seconds(5);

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
    RemoteChunkSource(const RemoteEndpoint& endpoint, std::string manifest_id,
                      std::string& last_error, std::mutex& last_error_mutex)
        : endpoint_(endpoint), manifest_id_(std::move(manifest_id)),
          last_error_(last_error), last_error_mutex_(last_error_mutex) {}

    ErrorCode read(std::string_view relative_path, uint64_t offset, std::span<uint8_t> out,
                   size_t& out_read) override {
        out_read = 0;
        auto err = session_.is_open() ? ErrorCode::kOk : session_.open(endpoint_);
        if (err == ErrorCode::kOk) {
            err = session_.read_chunk(manifest_id_, relative_path, offset,
                                      out.first(std::min<size_t>(out.size(), protocol::kMaxChunkBytes)),
                                      out_read);
        }
        if (err != ErrorCode::kOk && !session_.last_error_message().empty()) {
            std::lock_guard lock(last_error_mutex_);
            last_error_ = session_.last_error_message();
        }
        return err;
    }

private:
    const RemoteEndpoint& endpoint_;
    std::string manifest_id_;
    RemoteSession session_;
    std::string& last_error_;
    std::mutex& last_error_mutex_;
};

} // namespace

TransferEngine::TransferEngine(storage::Database& db, EngineConfig config)
    : db_(db), config_(config), scheduler_(db) {}

ErrorCode TransferEngine::execute_local_parallel_transfer(
    const std::filesystem::path& source_root,
    const std::filesystem::path& destination_root,
    const manifest::Manifest& manifest
) {
    storage::TransferRecord transfer;
    transfer.collection_id = manifest.collection_id.value();
    return run(std::move(transfer), destination_root, manifest,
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
    }
    if (auto err = validate_remote_manifest(response, ManifestLimits{}, out_manifest); err != ErrorCode::kOk) {
        last_remote_error_ = "the server sent an unsafe or invalid manifest";
        return err;
    }

    storage::TransferRecord transfer;
    transfer.collection_id = response.collection_id;
    transfer.manifest_id = response.manifest_id;
    std::mutex error_mutex;
    return run(std::move(transfer), destination_root, out_manifest,
               [&endpoint, &response, &error_mutex, this] {
                   return std::make_unique<RemoteChunkSource>(endpoint, response.manifest_id,
                                                              last_remote_error_, error_mutex);
               });
}

ErrorCode TransferEngine::run(storage::TransferRecord transfer, const std::filesystem::path& destination_root,
                              const manifest::Manifest& manifest, const SourceFactory& make_source) {
    if (manifest.files.empty()) {
        return ErrorCode::kOk;
    }

    namespace contract = core::contract;
    using TS = contract::TransferState;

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

    // 2. One task per manifest file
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

    // 3. Persist and enqueue tasks in the scheduler (LPT ordering)
    auto err = scheduler_.enqueue_session_tasks(session_id, tasks);
    if (err == ErrorCode::kOk) {
        err = db_.update_transfer_state(session_id, TS::kConnecting);
    }
    if (err == ErrorCode::kOk) {
        err = db_.update_transfer_state(session_id, TS::kTransferring);
    }
    if (err != ErrorCode::kOk) {
        (void)db_.update_transfer_state(session_id, TS::kFailed, contract::error_code_to_wire(err));
        return err;
    }

    // 4. Bounded worker pool; no more workers than files
    RunState state;
    const auto file_count = static_cast<uint32_t>(std::min<size_t>(manifest.files.size(), 32));
    const uint32_t worker_count = std::clamp(config_.num_workers, 1u, file_count);
    std::vector<std::thread> workers;
    workers.reserve(worker_count);
    for (uint32_t i = 0; i < worker_count; ++i) {
        workers.emplace_back(&TransferEngine::worker_loop, this, i, std::cref(destination_root),
                             std::cref(make_source), std::ref(state));
    }
    for (auto& w : workers) {
        w.join();
    }

    if (state.files_completed.load() != manifest.files.size()) {
        err = static_cast<ErrorCode>(state.error.load());
        if (err == ErrorCode::kOk) {
            err = ErrorCode::kInternalError;
        }
        (void)db_.update_transfer_state(session_id, TS::kFailed, contract::error_code_to_wire(err));
        return err;
    }

    // Every file was SHA-256 verified before its atomic rename.
    err = db_.update_transfer_progress(session_id, manifest.total_size_bytes, manifest.files.size());
    if (err == ErrorCode::kOk) {
        err = db_.update_transfer_state(session_id, TS::kVerifying);
    }
    if (err == ErrorCode::kOk) {
        err = db_.update_transfer_state(session_id, TS::kCompleted);
    }
    return err;
}

void TransferEngine::worker_loop(uint32_t worker_idx, const std::filesystem::path& destination_root,
                                 const SourceFactory& make_source, RunState& state) {
    const std::string worker_id = "worker_" + std::to_string(worker_idx);
    std::unique_ptr<ChunkSource> source; // created on first task, so idle workers open nothing
    std::vector<uint8_t> buffer(std::max<uint32_t>(config_.chunk_size_bytes, 4096));
    ExponentialBackoff backoff;

    while (!state.abort.load()) {
        std::optional<scheduler::LeaseToken> lease;
        scheduler::ScheduledTask task;
        if (scheduler_.acquire_lease(worker_id, lease, task) != ErrorCode::kOk || !lease.has_value()) {
            break; // nothing left to lease
        }
        if (!source) {
            source = make_source();
        }

        auto err = copy_file(*source, *lease, task, destination_root, buffer, state);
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
                                    std::vector<uint8_t>& buffer, const RunState& state) {
    StagedFileWriter writer;
    if (auto err = writer.open(destination_root, task.relative_path, expected_sha256_.at(task.relative_path),
                               task.total_size_bytes, config_.overwrite_policy);
        err != ErrorCode::kOk) {
        return err;
    }

    auto last_renew = std::chrono::steady_clock::now();
    uint64_t offset = 0;
    while (offset < task.total_size_bytes) {
        if (state.abort.load()) {
            return ErrorCode::kInternalError; // stopped because another worker failed
        }
        const auto want = static_cast<size_t>(std::min<uint64_t>(buffer.size(), task.total_size_bytes - offset));
        size_t got = 0;
        if (auto err = source.read(task.relative_path, offset, std::span(buffer.data(), want), got);
            err != ErrorCode::kOk) {
            return err;
        }
        if (got == 0) {
            return ErrorCode::kSourceMutated; // file is shorter than its manifest entry
        }
        if (auto err = writer.append_chunk(std::span<const uint8_t>(buffer.data(), got)); err != ErrorCode::kOk) {
            return err;
        }
        offset += got;

        if (std::chrono::steady_clock::now() - last_renew >= kLeaseRenewInterval) {
            if (auto err = scheduler_.renew_lease(lease); err != ErrorCode::kOk) {
                return err;
            }
            last_renew = std::chrono::steady_clock::now();
        }
    }

    // Fence check: only the worker that still holds the lease may publish the file.
    if (auto err = scheduler_.renew_lease(lease); err != ErrorCode::kOk) {
        return err;
    }
    return writer.finalize();
}

} // namespace dibyt::transfer
