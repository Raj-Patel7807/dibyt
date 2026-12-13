#include "common/local_state.hpp"

#include <algorithm>
#include <chrono>
#include "common/contracts.hpp"
#include "common/json.hpp"

namespace dibyt::local {

namespace {

using core::ErrorCode;
constexpr std::string_view kTransferKeyPrefix = "transfer:";

std::string timestamp(uint64_t epoch_sec) {
    return json::quote(core::contract::format_timestamp(
        std::chrono::system_clock::time_point(std::chrono::seconds(epoch_sec))));
}

} // namespace

std::filesystem::path transfer_db_path(const std::filesystem::path& destination) {
    return destination / ".dibyt-staging" / "meta.db";
}

ErrorCode register_transfer(storage::Database& agent_db, const core::SessionId& id,
                            const std::filesystem::path& destination) {
    std::error_code ec;
    const auto absolute = std::filesystem::absolute(destination, ec);
    return agent_db.set_metadata(std::string(kTransferKeyPrefix) + id.value(),
                                 (ec ? destination : absolute).string());
}

ErrorCode find_destination(storage::Database& agent_db, const core::SessionId& id,
                           std::filesystem::path& out_destination) {
    std::string value;
    if (auto err = agent_db.get_metadata(std::string(kTransferKeyPrefix) + id.value(), value);
        err != ErrorCode::kOk) {
        return err;
    }
    out_destination = value;
    return ErrorCode::kOk;
}

ErrorCode load_transfer(const std::filesystem::path& destination, const core::SessionId& id, TransferView& out) {
    std::error_code ec;
    if (!std::filesystem::exists(transfer_db_path(destination), ec)) {
        return ErrorCode::kNotFound; // never create a database just to look
    }
    storage::Database db;
    if (auto err = db.open(transfer_db_path(destination)); err != ErrorCode::kOk) {
        return err;
    }
    out.destination = destination;
    if (auto err = db.get_transfer(id, out.record); err != ErrorCode::kOk) {
        return err;
    }
    return db.transfer_progress(id, out.progress);
}

ErrorCode list_transfers(storage::Database& agent_db, std::vector<TransferView>& out) {
    out.clear();
    std::vector<std::pair<std::string, std::string>> entries;
    if (auto err = agent_db.list_metadata(kTransferKeyPrefix, entries); err != ErrorCode::kOk) {
        return err;
    }
    for (const auto& [key, dest] : entries) {
        TransferView view;
        const core::SessionId id(key.substr(kTransferKeyPrefix.size()));
        if (load_transfer(dest, id, view) == ErrorCode::kOk) {
            out.push_back(std::move(view));
        }
    }
    // IDs are time-ordered (ULID), so newest first is descending ID order.
    std::sort(out.begin(), out.end(),
              [](const TransferView& a, const TransferView& b) { return a.record.id.value() > b.record.id.value(); });
    return ErrorCode::kOk;
}

std::string collection_json(const storage::CollectionRecord& col, const storage::ManifestRecord* latest) {
    std::string out = "{\"id\":" + json::quote(col.id.value()) + ",\"name\":" + json::quote(col.name) +
                      ",\"root_path\":" + json::quote(col.root_path) +
                      ",\"file_count\":" + std::to_string(col.file_count) +
                      ",\"total_bytes\":" + std::to_string(col.total_size_bytes) +
                      ",\"published_at\":" + timestamp(col.created_at);
    if (latest != nullptr) {
        out += ",\"current_manifest_id\":" + json::quote(latest->id) +
               ",\"version\":" + std::to_string(latest->version);
    }
    return out + "}";
}

std::string manifest_json(const storage::ManifestRecord& manifest,
                          const std::vector<storage::ManifestFileRecord>& files) {
    std::string out = "{\"id\":" + json::quote(manifest.id) +
                      ",\"collection_id\":" + json::quote(manifest.collection_id.value()) +
                      ",\"version\":" + std::to_string(manifest.version) +
                      ",\"created_at\":" + timestamp(manifest.created_at) +
                      ",\"file_count\":" + std::to_string(manifest.file_count) +
                      ",\"total_bytes\":" + std::to_string(manifest.total_size_bytes) + ",\"files\":[";
    for (size_t i = 0; i < files.size(); ++i) {
        out += (i == 0 ? "" : ",");
        out += "{\"path\":" + json::quote(files[i].relative_path) +
               ",\"size_bytes\":" + std::to_string(files[i].size_bytes) +
               ",\"sha256\":" + json::quote(files[i].sha256) + "}";
    }
    return out + "]}";
}

std::string transfer_json(const TransferView& view) {
    const auto& r = view.record;
    std::string out = "{\"id\":" + json::quote(r.id.value()) +
                      ",\"collection_id\":" + json::quote(r.collection_id) +
                      ",\"manifest_id\":" + json::quote(r.manifest_id) +
                      ",\"state\":" + json::quote(core::contract::to_string(r.state)) +
                      ",\"bytes_total\":" + std::to_string(r.bytes_total) +
                      ",\"bytes_verified\":" + std::to_string(view.progress.verified_bytes) +
                      ",\"bytes_durable\":" + std::to_string(view.progress.durable_bytes) +
                      ",\"files_total\":" + std::to_string(r.files_total) +
                      ",\"files_verified\":" + std::to_string(view.progress.files_completed) +
                      ",\"source\":" + json::quote(r.source) +
                      ",\"destination\":" + json::quote(view.destination.string()) +
                      ",\"created_at\":" + timestamp(r.created_at) +
                      ",\"updated_at\":" + timestamp(r.updated_at);
    if (!r.requested_action.empty()) {
        out += ",\"requested_action\":" + json::quote(r.requested_action);
    }
    if (!r.error_code.empty()) {
        out += ",\"error\":{\"code\":" + json::quote(r.error_code) + "}";
    }
    return out + "}";
}

} // namespace dibyt::local
