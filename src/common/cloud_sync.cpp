#include "common/cloud_sync.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <random>

#include <nlohmann/json.hpp>

#include "common/contracts.hpp"
#include "common/local_state.hpp"
#include "common/logger.hpp"
#include "common/transfer/engine.hpp"
#include "common/version.hpp"

namespace dibyt::cloud {
namespace {

using core::ErrorCode;
using nlohmann::json;
namespace contract = core::contract;

constexpr std::string_view kCollectionKey = "cloud:collection:"; // -> last reported manifest version
constexpr std::string_view kTransferKey = "cloud:transfer:";     // -> last reported snapshot
constexpr std::string_view kCommandKey = "cloud:command:";       // -> command record
constexpr std::string_view kOutboxKey = "cloud:outbox:";         // -> queued event, ordered by sequence
constexpr std::string_view kSequenceKey = "cloud:event_sequence";
constexpr std::string_view kLastSuccessKey = "cloud:last_success";
constexpr std::string_view kLastErrorKey = "cloud:last_error";
constexpr size_t kEventBatch = 100;
constexpr uint32_t kActivePollSeconds = 2;          // poll wait while a transfer makes progress
constexpr uint64_t kProgressEventSeconds = 15;      // progress events per transfer are at least this far apart
constexpr uint64_t kKeepFinishedSeconds = 7 * 24 * 3600; // finished commands are forgotten after a week

std::string now_text() {
    return contract::format_timestamp(std::chrono::system_clock::now());
}

uint64_t now_seconds() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
            .count());
}

void log(observability::LogLevel level, std::string_view event, std::string_view message) {
    observability::StructuredLogger::instance().log_event(level, event, message);
}

// Field readers that never throw: a missing or wrong-typed field gives the default.
std::string text_of(const json& j, const char* key) {
    const auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}

uint64_t number_of(const json& j, const char* key) {
    const auto it = j.find(key);
    return it != j.end() && it->is_number_unsigned() ? it->get<uint64_t>() : 0;
}

bool is_true(const json& j, const char* key) {
    const auto it = j.find(key);
    return it != j.end() && it->is_boolean() && it->get<bool>();
}

json parse_object(const std::string& text) {
    auto j = json::parse(text, nullptr, false);
    return j.is_object() ? j : json::object();
}

bool is_final(std::string_view state) {
    return state == "completed" || state == "failed" || state == "rejected" || state == "expired";
}

std::string pad_sequence(uint64_t sequence) {
    char buffer[24];
    std::snprintf(buffer, sizeof(buffer), "%020llu", static_cast<unsigned long long>(sequence));
    return buffer;
}

} // namespace

CloudSync::CloudSync(storage::Database& agent_db, SyncConfig config) : db_(agent_db), config_(std::move(config)) {
    fail_interrupted_commands();
}

CloudSync::~CloudSync() {
    stop_jobs();
}

ErrorCode CloudSync::call(std::string_view method, const std::string& path, const std::string& body,
                          uint32_t wait_seconds, int& status, std::string& response, std::string& error) {
    auto http = config_.http;
    if (wait_seconds > 0) {
        http.timeout = std::max(http.timeout, std::chrono::milliseconds((wait_seconds + 15) * 1000));
    }
    networking::HttpRequest request{std::string(method), "/api/v1" + path, config_.credential, body};
    networking::HttpResponse reply;
    if (auto err = networking::http_request(config_.url, request, http, reply, error); err != ErrorCode::kOk) {
        // A TLS certificate problem will not fix itself by retrying fast, but the
        // caller treats every transport failure the same way: back off and try again.
        return err == ErrorCode::kInvalidArgument ? err : ErrorCode::kNetworkError;
    }
    status = reply.status;
    response = std::move(reply.body);
    if (status == 401) {
        error = "the cloud rejected this device's credential (revoked or rotated); run 'dibyt cloud link' again";
        return ErrorCode::kUnauthorized;
    }
    if (status == 429 || status >= 500) {
        error = "the cloud is busy or failing (HTTP " + std::to_string(status) + ")";
        return ErrorCode::kNetworkError;
    }
    return ErrorCode::kOk;
}

// ---- Local state -> cloud -----------------------------------------------------------

// Tells the cloud which address receivers should use. Polls already keep the device
// "online"; this only needs to run now and then.
ErrorCode CloudSync::heartbeat(std::string& error) {
    if (std::chrono::steady_clock::now() < next_heartbeat_) {
        return ErrorCode::kOk;
    }
    json body = {{"agent_version", core::kProductVersion}};
    if (!config_.advertise_endpoint.empty()) {
        body["data_endpoint"] = config_.advertise_endpoint;
    }
    if (!config_.data_fingerprint.empty()) {
        body["data_fingerprint"] = config_.data_fingerprint;
    }
    int status = 0;
    std::string response;
    if (auto err = call("POST", "/agent/heartbeat", body.dump(), 0, status, response, error); err != ErrorCode::kOk) {
        return err;
    }
    if (status != 200) {
        log(observability::LogLevel::kWarn, "cloud_heartbeat_refused", "HTTP " + std::to_string(status) + " " + response);
    }
    next_heartbeat_ = std::chrono::steady_clock::now() + std::chrono::minutes(1);
    return ErrorCode::kOk;
}

bool CloudSync::verify_grant(std::string_view token, std::string& out_collection_id) {
    out_collection_id.clear();
    if (token.substr(0, 4) != "dgr_" || token.size() > 200) {
        return false; // not a grant: never send other secrets to the cloud
    }
    auto http = config_.http;
    http.timeout = std::chrono::milliseconds(4000);
    networking::HttpResponse reply;
    std::string error;
    const networking::HttpRequest request{"POST", "/api/v1/agent/grants/verify", config_.credential,
                                          json{{"token", token}}.dump()};
    if (networking::http_request(config_.url, request, http, reply, error) != ErrorCode::kOk || reply.status != 200) {
        log(observability::LogLevel::kWarn, "grant_refused",
            error.empty() ? "HTTP " + std::to_string(reply.status) : error);
        return false;
    }
    const std::string collection = text_of(parse_object(reply.body), "collection_id");
    if (!contract::is_valid_id(contract::IdKind::kCollection, collection)) {
        return false;
    }
    out_collection_id = collection;
    log(observability::LogLevel::kInfo, "grant_accepted", "download grant for " + collection);
    return true;
}

// Both push functions first record local changes and queue their events (no network
// needed, so activity during an outage is kept), then send what the cloud has not
// received yet. A transport failure stops sending but not recording.

ErrorCode CloudSync::push_collections(std::string& error) {
    std::vector<storage::CollectionRecord> collections;
    if (auto err = db_.list_collections(collections); err != ErrorCode::kOk) {
        error = "cannot read local collections";
        return err;
    }
    ErrorCode result = ErrorCode::kOk;
    for (const auto& col : collections) {
        storage::ManifestRecord manifest;
        if (db_.get_latest_manifest(col.id, manifest) != ErrorCode::kOk ||
            !contract::is_valid_id(contract::IdKind::kCollection, col.id.value()) ||
            !contract::is_valid_id(contract::IdKind::kManifest, manifest.id)) {
            continue;
        }
        const std::string key = std::string(kCollectionKey) + col.id.value();
        std::string text;
        (void)db_.get_metadata(key, text);
        json stored = parse_object(text);
        if (number_of(stored, "version") != manifest.version) {
            stored = {{"version", manifest.version}, {"sent", false}};
            (void)db_.set_metadata(key, stored.dump());
            enqueue_event("collection.published", "", "", col.id.value(), json{{"version", manifest.version}}.dump());
        }
        if (is_true(stored, "sent") || result != ErrorCode::kOk) {
            continue;
        }
        // Totals only: the file list never leaves this machine (D-031).
        const json body = {{"id", col.id.value()},
                           {"name", col.name},
                           {"manifest",
                            {{"id", manifest.id},
                             {"version", manifest.version},
                             {"file_count", manifest.file_count},
                             {"total_bytes", manifest.total_size_bytes}}}};
        int status = 0;
        std::string response;
        if (auto err = call("POST", "/agent/collections", body.dump(), 0, status, response, error);
            err != ErrorCode::kOk) {
            result = err;
            continue;
        }
        if (status != 200 && status != 201) {
            // Marked as sent anyway, so one refused collection is not resent every round.
            log(observability::LogLevel::kWarn, "cloud_collection_refused",
                col.id.value() + ": HTTP " + std::to_string(status) + " " + response);
        }
        stored["sent"] = true;
        (void)db_.set_metadata(key, stored.dump());
    }
    return result;
}

ErrorCode CloudSync::push_transfers(std::string& error) {
    std::vector<local::TransferView> transfers;
    if (auto err = local::list_transfers(db_, transfers); err != ErrorCode::kOk) {
        error = "cannot read local transfers";
        return err;
    }
    ErrorCode result = ErrorCode::kOk;
    transfers_changed_ = false;
    for (const auto& view : transfers) {
        const auto& r = view.record;
        // Local folder copies have no collection or manifest in the cloud.
        if (!contract::is_valid_id(contract::IdKind::kTransfer, r.id.value()) ||
            !contract::is_valid_id(contract::IdKind::kCollection, r.collection_id) ||
            !contract::is_valid_id(contract::IdKind::kManifest, r.manifest_id)) {
            continue;
        }
        const std::string key = std::string(kTransferKey) + r.id.value();
        const std::string state(contract::to_string(r.state));
        const uint64_t bytes = std::min<uint64_t>(view.progress.verified_bytes, r.bytes_total);
        const uint64_t durable = std::clamp<uint64_t>(view.progress.durable_bytes, bytes, r.bytes_total);
        const uint64_t files = std::min<uint64_t>(view.progress.files_completed, r.files_total);
        std::string text;
        const bool known = db_.get_metadata(key, text) == ErrorCode::kOk;
        json stored = parse_object(text);
        const std::string previous = text_of(stored, "state");
        if (!known || previous != state || number_of(stored, "bytes") != bytes ||
            number_of(stored, "durable") != durable ||
            number_of(stored, "files") != files || text_of(stored, "error") != r.error_code) {
            const bool progress_event = files != number_of(stored, "files") &&
                                        now_seconds() >= number_of(stored, "event_at") + kProgressEventSeconds;
            const bool event = !known || previous != state || progress_event;
            // The version only goes up, so the cloud can ignore an older report that arrives late.
            stored = {{"version", number_of(stored, "version") + 1}, {"state", state}, {"bytes", bytes},
                      {"durable", durable}, {"files", files}, {"error", r.error_code},
                      {"event_at", event ? now_seconds() : number_of(stored, "event_at")}, {"sent", false}};
            (void)db_.set_metadata(key, stored.dump());
            transfers_changed_ = true;
            const char* type = !known ? "transfer.created"
                               : previous != state ? "transfer.state_changed"
                                                   : "transfer.progress";
            if (event) {
                enqueue_event(type, r.id.value(), "", r.collection_id,
                              json{{"state", state}, {"bytes_verified", bytes}, {"files_verified", files}}.dump());
            }
        }
        if (is_true(stored, "sent") || result != ErrorCode::kOk) {
            continue;
        }
        json body = {{"id", r.id.value()},
                     {"collection_id", r.collection_id},
                     {"manifest_id", r.manifest_id},
                     {"state", state},
                     {"version", number_of(stored, "version")},
                     {"bytes_total", r.bytes_total},
                     {"bytes_verified", bytes},
                     {"bytes_durable", durable},
                     {"files_total", r.files_total},
                     {"files_verified", files}};
        if (!r.error_code.empty()) {
            body["error_code"] = r.error_code;
        }
        int status = 0;
        std::string response;
        if (auto err = call("POST", "/agent/transfers", body.dump(), 0, status, response, error);
            err != ErrorCode::kOk) {
            result = err;
            continue;
        }
        if (status != 200 && status != 201) {
            log(observability::LogLevel::kWarn, "cloud_transfer_refused",
                r.id.value() + ": HTTP " + std::to_string(status) + " " + response);
        }
        stored["sent"] = true;
        (void)db_.set_metadata(key, stored.dump());
    }
    return result;
}

void CloudSync::enqueue_event(std::string_view type, std::string_view transfer_id, std::string_view command_id,
                              std::string_view collection_id, const std::string& data_json) {
    std::lock_guard lock(state_mutex_);
    std::string text;
    uint64_t sequence = 0;
    if (db_.get_metadata(kSequenceKey, text) == ErrorCode::kOk) {
        sequence = std::strtoull(text.c_str(), nullptr, 10);
    }
    ++sequence;
    json event = {{"id", contract::generate_id(contract::IdKind::kEvent)},
                  {"type", type},
                  {"sequence", sequence},
                  {"occurred_at", now_text()},
                  {"data", parse_object(data_json)}};
    if (!transfer_id.empty()) event["transfer_id"] = transfer_id;
    if (!command_id.empty()) event["command_id"] = command_id;
    if (!collection_id.empty()) event["collection_id"] = collection_id;

    storage::Transaction tx(db_);
    if (db_.set_metadata(kSequenceKey, std::to_string(sequence)) != ErrorCode::kOk ||
        db_.set_metadata(std::string(kOutboxKey) + pad_sequence(sequence), event.dump()) != ErrorCode::kOk ||
        tx.commit() != ErrorCode::kOk) {
        log(observability::LogLevel::kWarn, "cloud_event_lost", "cannot queue a cloud event");
        return;
    }
    // Bounded while offline: drop the oldest events. Transfer and command state is
    // still correct in the cloud because it is sent as snapshots, not as events.
    std::vector<std::pair<std::string, std::string>> queued;
    if (db_.list_metadata(kOutboxKey, queued) == ErrorCode::kOk && queued.size() > config_.max_outbox) {
        for (size_t i = 0; i < queued.size() - config_.max_outbox; ++i) {
            (void)db_.delete_metadata(queued[i].first);
        }
        log(observability::LogLevel::kWarn, "cloud_events_dropped", "event queue full; oldest events dropped");
    }
}

ErrorCode CloudSync::flush_events(std::string& error) {
    for (;;) {
        std::vector<std::pair<std::string, std::string>> queued;
        {
            std::lock_guard lock(state_mutex_);
            if (auto err = db_.list_metadata(kOutboxKey, queued); err != ErrorCode::kOk) {
                return err;
            }
        }
        if (queued.empty()) {
            return ErrorCode::kOk;
        }
        queued.resize(std::min(queued.size(), kEventBatch));
        json events = json::array();
        for (const auto& [key, value] : queued) {
            events.push_back(parse_object(value));
        }
        int status = 0;
        std::string response;
        if (auto err = call("POST", "/agent/events", json{{"events", events}}.dump(), 0, status, response, error);
            err != ErrorCode::kOk) {
            return err;
        }
        if (status != 200) {
            // The cloud will never accept this batch; keeping it would block every later event.
            log(observability::LogLevel::kWarn, "cloud_events_refused", "HTTP " + std::to_string(status) + " " + response);
        }
        std::lock_guard lock(state_mutex_);
        for (const auto& entry : queued) {
            (void)db_.delete_metadata(entry.first);
        }
    }
}

// ---- Commands -----------------------------------------------------------------------

ErrorCode CloudSync::poll_commands(uint32_t wait_seconds, std::string& error) {
    int status = 0;
    std::string response;
    if (auto err = call("POST", "/agent/commands/poll", json{{"wait_seconds", wait_seconds}}.dump(), wait_seconds,
                        status, response, error);
        err != ErrorCode::kOk) {
        return err;
    }
    const auto reply = parse_object(response);
    const auto items = reply.find("items");
    if (status != 200 || items == reply.end() || !items->is_array()) {
        error = "unexpected reply to the command poll (HTTP " + std::to_string(status) + ")";
        return ErrorCode::kProtocolViolation;
    }
    for (const auto& item : *items) {
        if (item.is_object()) {
            handle_command(item.dump());
        }
    }
    return ErrorCode::kOk;
}

void CloudSync::set_command_state(const std::string& command_id, std::string_view state, std::string_view code,
                                  std::string_view message) {
    {
        std::lock_guard lock(state_mutex_);
        const std::string key = std::string(kCommandKey) + command_id;
        std::string text;
        if (db_.get_metadata(key, text) != ErrorCode::kOk) {
            return;
        }
        json record = parse_object(text);
        if (is_final(text_of(record, "state"))) {
            return; // a final state never changes
        }
        record["state"] = state;
        record["code"] = code;
        record["message"] = std::string(message.substr(0, 500));
        record["updated"] = now_seconds();
        if (db_.set_metadata(key, record.dump()) != ErrorCode::kOk) {
            log(observability::LogLevel::kError, "cloud_command_store_failed", command_id);
            return;
        }
    }
    enqueue_event("command.state_changed", "", command_id, "", json{{"state", state}, {"code", code}}.dump());
}

void CloudSync::handle_command(const std::string& command_json) {
    const auto cmd = parse_object(command_json);
    const std::string id = text_of(cmd, "id");
    if (!contract::is_valid_id(contract::IdKind::kCommand, id)) {
        log(observability::LogLevel::kWarn, "cloud_command_invalid", "command without a valid id ignored");
        return;
    }
    const std::string key = std::string(kCommandKey) + id;
    {
        std::lock_guard lock(state_mutex_);
        std::string existing;
        if (db_.get_metadata(key, existing) == ErrorCode::kOk) {
            // Delivered again (for example our answer was lost). Never run it twice:
            // resend the stored result on the next report instead.
            json record = parse_object(existing);
            record["reported"] = "delivered";
            (void)db_.set_metadata(key, record.dump());
            return;
        }
        // Store the command before acting on it, so a crash cannot run it twice.
        const json record = {{"type", text_of(cmd, "type")}, {"transfer_id", text_of(cmd, "transfer_id")},
                             {"state", "delivered"},         {"reported", "delivered"},
                             {"code", ""},                   {"message", ""},
                             {"updated", now_seconds()}};
        if (db_.set_metadata(key, record.dump()) != ErrorCode::kOk) {
            return; // not stored, not acknowledged: the cloud delivers it again
        }
    }

    const auto type = contract::command_type_from_string(text_of(cmd, "type"));
    const std::string transfer_id = text_of(cmd, "transfer_id");
    const std::string expires_at = text_of(cmd, "expires_at");
    if (!type || text_of(cmd, "target_device_id") != config_.device_id ||
        !contract::is_valid_id(contract::IdKind::kTransfer, transfer_id)) {
        set_command_state(id, "rejected", "invalid_argument", "command is malformed or not for this device");
        return;
    }
    if (!contract::is_valid_timestamp(expires_at) || expires_at <= now_text()) {
        set_command_state(id, "expired", "expired", "command arrived after it expired");
        return;
    }
    std::filesystem::path destination;
    local::TransferView view;
    if (local::find_destination(db_, core::SessionId(transfer_id), destination) != ErrorCode::kOk ||
        local::load_transfer(destination, core::SessionId(transfer_id), view) != ErrorCode::kOk) {
        set_command_state(id, "rejected", "not_found", "this agent has no such transfer");
        return;
    }
    const auto state = view.record.state;
    const auto target = contract::command_target_state(*type);
    const bool stops = *type == contract::CommandType::kPause || *type == contract::CommandType::kCancel;
    if (stops && state == target) {
        set_command_state(id, "completed", "", "already " + std::string(contract::to_string(state)));
        return;
    }
    if (!contract::command_applies(*type, state)) {
        set_command_state(id, "rejected", "conflict", "transfer is " + std::string(contract::to_string(state)));
        return;
    }
    set_command_state(id, "acknowledged", "", "");

    if (stops) {
        // Same path as `dibyt pause|cancel`: applied now, or requested from the running process.
        storage::Database transfer_db;
        std::string message;
        auto err = transfer_db.open(local::transfer_db_path(destination));
        if (err == ErrorCode::kOk) {
            err = transfer::TransferEngine::request_control(transfer_db, view.record.id, destination,
                                                            contract::to_string(*type), message);
        }
        if (err != ErrorCode::kOk) {
            set_command_state(id, "failed", contract::error_code_to_wire(err), message);
            return;
        }
        storage::TransferRecord after;
        if (transfer_db.get_transfer(view.record.id, after) == ErrorCode::kOk && after.state == target) {
            set_command_state(id, "completed", "", message);
        }
        return; // otherwise report_commands() completes it once the running process stops
    }
    const bool remote = !view.record.manifest_id.empty();
    if (remote && config_.source_token.empty()) {
        set_command_state(id, "failed", "unauthorized",
                          "no token for the source server; set source_token_file with 'dibyt config set'");
        return;
    }
    start_job(id, transfer_id, destination.string(), remote);
}

void CloudSync::start_job(const std::string& command_id, const std::string& transfer_id,
                          const std::string& destination, bool remote) {
    std::lock_guard lock(jobs_mutex_);
    reap_jobs();
    if (jobs_.size() >= config_.max_jobs) {
        set_command_state(command_id, "failed", "rate_limited", "the agent is already running its maximum downloads");
        return;
    }
    auto job = std::make_unique<Job>();
    Job* raw = job.get();
    raw->thread = std::thread([this, raw, command_id, transfer_id, destination, remote] {
        storage::Database transfer_db;
        auto err = transfer_db.open(local::transfer_db_path(destination));
        if (err == ErrorCode::kOk) {
            // The same engine call as `dibyt resume`; the command is done once data flows again.
            transfer::EngineConfig engine_config;
            engine_config.on_started = [this, &command_id](const core::SessionId&) {
                set_command_state(command_id, "completed", "", "transfer is running");
            };
            transfer::TransferEngine engine(transfer_db, engine_config);
            raw->engine.store(&engine);
            manifest::Manifest manifest;
            err = engine.resume_transfer(core::SessionId(transfer_id), destination,
                                         remote ? config_.source_token : std::string(), manifest);
            raw->engine.store(nullptr);
            if (err != ErrorCode::kOk) {
                // Ignored if the command already completed (the download started, then failed).
                set_command_state(command_id, "failed", contract::error_code_to_wire(err),
                                  engine.last_remote_error().empty() ? core::error_code_to_string(err)
                                                                     : engine.last_remote_error());
            }
        } else {
            set_command_state(command_id, "failed", contract::error_code_to_wire(err), "cannot open transfer state");
        }
        raw->done.store(true);
    });
    jobs_.push_back(std::move(job));
}

void CloudSync::reap_jobs() {
    for (auto it = jobs_.begin(); it != jobs_.end();) {
        if ((*it)->done.load()) {
            (*it)->thread.join();
            it = jobs_.erase(it);
        } else {
            ++it;
        }
    }
}

void CloudSync::stop_jobs() {
    std::lock_guard lock(jobs_mutex_);
    for (auto& job : jobs_) {
        if (auto* engine = job->engine.load()) {
            engine->request_pause();
        }
    }
    for (auto& job : jobs_) {
        job->thread.join();
    }
    jobs_.clear();
}

void CloudSync::wait_for_jobs() {
    std::lock_guard lock(jobs_mutex_);
    for (auto& job : jobs_) {
        job->thread.join();
    }
    jobs_.clear();
}

ErrorCode CloudSync::report_commands(std::string& error) {
    std::vector<std::pair<std::string, std::string>> records;
    {
        std::lock_guard lock(state_mutex_);
        if (auto err = db_.list_metadata(kCommandKey, records); err != ErrorCode::kOk) {
            return err;
        }
    }
    for (const auto& [key, text] : records) {
        const std::string id = key.substr(kCommandKey.size());
        json record = parse_object(text);
        std::string state = text_of(record, "state");

        // A pause or cancel handed to another process is done when the transfer gets there.
        if (state == "acknowledged") {
            const auto type = contract::command_type_from_string(text_of(record, "type"));
            std::filesystem::path destination;
            local::TransferView view;
            const core::SessionId transfer(text_of(record, "transfer_id"));
            if (type && local::find_destination(db_, transfer, destination) == ErrorCode::kOk &&
                local::load_transfer(destination, transfer, view) == ErrorCode::kOk &&
                (*type == contract::CommandType::kPause || *type == contract::CommandType::kCancel)) {
                const auto target = contract::command_target_state(*type);
                if (view.record.state == target) {
                    set_command_state(id, "completed", "", std::string(contract::to_string(target)));
                } else if (contract::is_terminal(view.record.state) ||
                           (*type == contract::CommandType::kPause &&
                            !contract::command_applies(*type, view.record.state))) {
                    set_command_state(id, "failed", "conflict",
                                      "transfer became " + std::string(contract::to_string(view.record.state)));
                }
                std::string updated;
                if (db_.get_metadata(key, updated) == ErrorCode::kOk) {
                    record = parse_object(updated);
                    state = text_of(record, "state");
                }
            }
        }

        std::string reported = text_of(record, "reported");
        if (reported == state) {
            if (is_final(state) && now_seconds() > number_of(record, "updated") + kKeepFinishedSeconds) {
                std::lock_guard lock(state_mutex_);
                (void)db_.delete_metadata(key);
            }
            continue;
        }
        // The cloud accepts one step at a time: delivered -> acknowledged -> completed/failed.
        std::vector<std::string> steps;
        if ((state == "completed" || state == "failed") && reported == "delivered") {
            steps.emplace_back("acknowledged");
        }
        steps.push_back(state);
        for (const auto& step : steps) {
            json body = {{"state", step}};
            if (step == state && !text_of(record, "code").empty()) body["result_code"] = text_of(record, "code");
            if (step == state && !text_of(record, "message").empty()) body["result_message"] = text_of(record, "message");
            int status = 0;
            std::string response;
            if (auto err = call("POST", "/agent/commands/" + id + "/state", body.dump(), 0, status, response, error);
                err != ErrorCode::kOk) {
                return err;
            }
            if (status != 200) {
                // The cloud no longer accepts this command (for example it expired there).
                log(observability::LogLevel::kWarn, "cloud_command_refused",
                    id + ": HTTP " + std::to_string(status) + " " + response);
                reported = state;
            } else {
                reported = step;
            }
            std::lock_guard lock(state_mutex_);
            std::string latest;
            if (db_.get_metadata(key, latest) == ErrorCode::kOk) {
                json current = parse_object(latest);
                current["reported"] = reported;
                (void)db_.set_metadata(key, current.dump());
            }
            if (reported == state) {
                break;
            }
        }
    }
    return ErrorCode::kOk;
}

// A resume or retry is done once its download starts in this process. If the agent
// stopped before that, nothing would ever finish the command, so say that it failed.
void CloudSync::fail_interrupted_commands() {
    std::vector<std::pair<std::string, std::string>> records;
    (void)db_.list_metadata(kCommandKey, records);
    for (const auto& [key, text] : records) {
        const json record = parse_object(text);
        const std::string type = text_of(record, "type");
        if (text_of(record, "state") == "acknowledged" && (type == "resume" || type == "retry")) {
            set_command_state(key.substr(kCommandKey.size()), "failed", "internal_error",
                              "the agent restarted before the download started; send the command again");
        }
    }
}

// ---- Rounds -------------------------------------------------------------------------

ErrorCode CloudSync::sync_once(uint32_t wait_seconds, std::string& error) {
    error.clear();
    // Collections and transfers first: they record local changes even when offline.
    auto err = heartbeat(error);
    if (const auto collections = push_collections(error); err == ErrorCode::kOk) err = collections;
    if (const auto transfers = push_transfers(error); err == ErrorCode::kOk) err = transfers;
    if (err == ErrorCode::kOk) err = report_commands(error);
    if (err == ErrorCode::kOk) err = flush_events(error);
    if (err == ErrorCode::kOk) err = poll_commands(wait_seconds, error);
    if (err == ErrorCode::kOk) err = report_commands(error);
    if (err == ErrorCode::kOk) err = flush_events(error);
    {
        std::lock_guard lock(jobs_mutex_);
        reap_jobs();
    }
    if (err == ErrorCode::kOk) {
        (void)db_.set_metadata(kLastSuccessKey, now_text());
        (void)db_.set_metadata(kLastErrorKey, "");
    } else {
        (void)db_.set_metadata(kLastErrorKey, error.empty() ? core::error_code_to_string(err) : error);
    }
    return err;
}

void CloudSync::run(const std::atomic<bool>& stop) {
    enqueue_event("device.online", "", "", "", json{{"agent_version", core::kProductVersion}}.dump());
    std::mt19937 rng(std::random_device{}());
    auto backoff = std::chrono::seconds(1);
    bool was_failing = false;
    while (!stop.load()) {
        std::string error;
        // While a transfer moves, poll briefly so that its progress is reported often.
        const uint32_t wait = std::min(config_.poll_wait_seconds, transfers_changed_ ? kActivePollSeconds
                                                                                     : config_.poll_wait_seconds);
        const auto err = sync_once(wait, error);
        if (err == ErrorCode::kUnauthorized) {
            log(observability::LogLevel::kError, "cloud_unauthorized", error);
            return;
        }
        if (err == ErrorCode::kOk) {
            if (was_failing) {
                log(observability::LogLevel::kInfo, "cloud_connected", "cloud reachable again");
            }
            was_failing = false;
            backoff = std::chrono::seconds(1);
            // The long poll paces the loop; without one, wait a second between rounds.
            for (int i = 0; config_.poll_wait_seconds == 0 && i < 10 && !stop.load(); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            continue;
        }
        if (!was_failing) {
            log(observability::LogLevel::kWarn, "cloud_unreachable", error); // once per outage
        }
        was_failing = true;
        // Random extra wait so many agents do not reconnect at the same moment.
        const auto jitter = std::chrono::milliseconds(std::uniform_int_distribution<int>(0, 500)(rng));
        const auto until = std::chrono::steady_clock::now() + backoff + jitter;
        while (!stop.load() && std::chrono::steady_clock::now() < until) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        backoff = std::min(backoff * 2, std::chrono::seconds(60));
    }
}

SyncStatus read_status(storage::Database& agent_db) {
    SyncStatus status;
    (void)agent_db.get_metadata(kLastSuccessKey, status.last_success);
    (void)agent_db.get_metadata(kLastErrorKey, status.last_error);
    std::vector<std::pair<std::string, std::string>> entries;
    if (agent_db.list_metadata(kOutboxKey, entries) == ErrorCode::kOk) {
        status.pending_events = entries.size();
    }
    if (agent_db.list_metadata(kCommandKey, entries) == ErrorCode::kOk) {
        status.open_commands = static_cast<size_t>(std::count_if(entries.begin(), entries.end(), [](const auto& e) {
            const auto record = parse_object(e.second);
            return text_of(record, "reported") != text_of(record, "state") || !is_final(text_of(record, "state"));
        }));
    }
    return status;
}

} // namespace dibyt::cloud
