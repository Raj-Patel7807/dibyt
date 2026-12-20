#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "common/error.hpp"
#include "common/networking/http_client.hpp"
#include "common/storage/database.hpp"

// Keeps the optional cloud up to date and runs commands sent from the website.
//
// The agent always starts the connection (outbound HTTPS polling, D-008), so no
// inbound port is needed. Each round:
//   1. reports local collections (totals only) and transfer snapshots,
//   2. sends queued activity events,
//   3. long-polls for commands, runs them, and reports their state.
// Everything that must survive a restart or a network outage is kept in the
// agent database (metadata keys under "cloud:"), so nothing is lost while offline.
namespace dibyt::transfer {
class TransferEngine;
}

namespace dibyt::cloud {

struct SyncConfig {
    networking::HttpUrl url;
    networking::HttpClientConfig http;
    std::string device_id;
    std::string credential;
    std::string source_token;       // resumes a download from a server; empty = only local copies
    std::string advertise_endpoint; // "host:port" receivers use to reach this agent's data plane; may be empty
    std::string data_fingerprint;   // SHA-256 of the data plane's TLS certificate; receivers pin it
    uint32_t poll_wait_seconds{15}; // how long the cloud may hold a command poll open
    size_t max_outbox{1000};        // queued events kept while offline; the oldest are dropped first
    size_t max_jobs{4};             // downloads resumed by commands at the same time
};

struct SyncStatus {
    std::string last_success; // RFC 3339, empty if never
    std::string last_error;   // empty after a good round
    size_t pending_events{0};
    size_t open_commands{0};  // commands whose final state the cloud has not received yet
};

class CloudSync {
public:
    CloudSync(storage::Database& agent_db, SyncConfig config);
    ~CloudSync(); // pauses and joins downloads it started
    CloudSync(const CloudSync&) = delete;
    CloudSync& operator=(const CloudSync&) = delete;

    // One round. kUnauthorized: the device credential was rejected (revoked or rotated).
    // kNetworkError: the cloud could not be reached; local state is kept for the next round.
    [[nodiscard]] core::ErrorCode sync_once(uint32_t wait_seconds, std::string& error);

    // Repeats sync_once until `stop` is set or the credential is rejected.
    // Waits 1 s, 2 s, 4 s ... up to 60 s between failed rounds.
    void run(const std::atomic<bool>& stop);

    // Checks a download grant that a receiver presented to this agent's data plane.
    // True only when the cloud confirms it for this device; sets the allowed collection.
    // Takes at most a few seconds (it runs inside a data-plane handshake).
    [[nodiscard]] bool verify_grant(std::string_view token, std::string& out_collection_id);

    // Asks running downloads to pause and waits for them.
    void stop_jobs();
    // Waits for downloads started by commands (tests).
    void wait_for_jobs();

private:
    struct Job {
        std::thread thread;
        std::atomic<transfer::TransferEngine*> engine{nullptr};
        std::atomic<bool> done{false};
    };

    [[nodiscard]] core::ErrorCode call(std::string_view method, const std::string& path, const std::string& body,
                                       uint32_t wait_seconds, int& status, std::string& response,
                                       std::string& error);
    [[nodiscard]] core::ErrorCode heartbeat(std::string& error);
    [[nodiscard]] core::ErrorCode push_collections(std::string& error);
    [[nodiscard]] core::ErrorCode push_transfers(std::string& error);
    [[nodiscard]] core::ErrorCode flush_events(std::string& error);
    [[nodiscard]] core::ErrorCode poll_commands(uint32_t wait_seconds, std::string& error);
    [[nodiscard]] core::ErrorCode report_commands(std::string& error);

    void handle_command(const std::string& command_json);
    void start_job(const std::string& command_id, const std::string& transfer_id, const std::string& destination,
                   bool remote);
    void set_command_state(const std::string& command_id, std::string_view state, std::string_view code,
                           std::string_view message);
    void enqueue_event(std::string_view type, std::string_view transfer_id, std::string_view command_id,
                       std::string_view collection_id, const std::string& data_json);
    void reap_jobs();
    void fail_interrupted_commands();

    storage::Database& db_;
    SyncConfig config_;
    std::mutex state_mutex_; // command records and the event queue
    std::mutex jobs_mutex_;
    std::vector<std::unique_ptr<Job>> jobs_;
    std::chrono::steady_clock::time_point next_heartbeat_{};
    bool transfers_changed_{false}; // in the last round
};

// Status for `dibyt cloud status`, read from the agent database.
[[nodiscard]] SyncStatus read_status(storage::Database& agent_db);

} // namespace dibyt::cloud
