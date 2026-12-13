#include "router.hpp"

#include <algorithm>
#include <charconv>
#include "common/contracts.hpp"
#include "common/json.hpp"
#include "common/local_state.hpp"
#include "common/transfer/engine.hpp"
#include "common/version.hpp"

namespace dibyt::api {

namespace {

using core::ErrorCode;
namespace contract = core::contract;

constexpr std::string_view kV1 = "/api/v1";

int http_status_for(ErrorCode err) {
    switch (err) {
        case ErrorCode::kInvalidArgument: return 400;
        case ErrorCode::kUnauthorized: return 401;
        case ErrorCode::kSecurityViolation: return 403;
        case ErrorCode::kNotFound: return 404;
        case ErrorCode::kConflict: return 409;
        case ErrorCode::kIntegrityMismatch:
        case ErrorCode::kSourceMutated: return 422;
        case ErrorCode::kRateLimited: return 429;
        case ErrorCode::kNetworkError:
        case ErrorCode::kProtocolViolation:
        case ErrorCode::kTaskLeaseExpired: return 502;
        default: return 500;
    }
}

HttpResponse from_error(ErrorCode err, std::string_view message, std::string_view request_id) {
    return error_response(http_status_for(err), contract::error_code_to_wire(err), message, request_id);
}

HttpResponse ok_json(std::string body, int status = 200) {
    HttpResponse resp;
    resp.status_code = status;
    resp.body = std::move(body);
    return resp;
}

HttpResponse method_not_allowed(std::string_view allow, std::string_view request_id) {
    auto resp = error_response(405, "invalid_argument", "method not allowed", request_id);
    resp.headers["Allow"] = std::string(allow);
    return resp;
}

// Host header without its port: "127.0.0.1:9081" -> "127.0.0.1", "[::1]:9081" -> "::1".
std::string host_name(std::string_view host) {
    if (host.starts_with('[')) {
        const auto end = host.find(']');
        return end == std::string_view::npos ? std::string(host) : std::string(host.substr(1, end - 1));
    }
    return std::string(host.substr(0, host.find(':')));
}

std::string_view header(const HttpRequest& req, const std::string& name) {
    const auto it = req.headers.find(name);
    return it == req.headers.end() ? std::string_view{} : std::string_view(it->second);
}

std::string_view query_param(std::string_view query, std::string_view key) {
    while (!query.empty()) {
        const auto amp = query.find('&');
        const auto pair = query.substr(0, amp);
        const auto eq = pair.find('=');
        if (pair.substr(0, eq) == key) {
            return eq == std::string_view::npos ? std::string_view{} : pair.substr(eq + 1);
        }
        query = amp == std::string_view::npos ? std::string_view{} : query.substr(amp + 1);
    }
    return {};
}

struct Page {
    uint32_t limit{contract::kDefaultPageLimit};
    std::string cursor; // only items with a smaller ID (older) are returned
};

bool parse_page(const HttpRequest& req, Page& out, std::string& error) {
    const auto limit = query_param(req.query, "limit");
    if (!limit.empty()) {
        uint32_t value = 0;
        auto [ptr, ec] = std::from_chars(limit.data(), limit.data() + limit.size(), value);
        if (ec != std::errc{} || ptr != limit.data() + limit.size() || value < 1 || value > contract::kMaxPageLimit) {
            error = std::string("limit must be between 1 and ") + std::to_string(contract::kMaxPageLimit);
            return false;
        }
        out.limit = value;
    }
    out.cursor = std::string(query_param(req.query, "cursor"));
    if (out.cursor.size() > 64 || out.cursor.find_first_not_of(
                                      "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz_") !=
                                      std::string::npos) {
        error = "cursor is not valid";
        return false;
    }
    return true;
}

// Items must be sorted newest first (descending ID).
template <typename Item, typename IdOf, typename ToJson>
std::string paginate(const std::vector<Item>& items, const Page& page, IdOf id_of, ToJson to_json) {
    std::string out = "{\"items\":[";
    uint32_t count = 0;
    std::string last_id;
    bool more = false;
    for (const auto& item : items) {
        const std::string id = id_of(item);
        if (!page.cursor.empty() && id >= page.cursor) {
            continue;
        }
        if (count == page.limit) {
            more = true;
            break;
        }
        if (count != 0) {
            out.push_back(',');
        }
        out += to_json(item);
        last_id = id;
        ++count;
    }
    return out + "],\"next_cursor\":" + (more ? json::quote(last_id) : "null") + "}";
}

std::vector<std::string_view> split_path(std::string_view path) {
    std::vector<std::string_view> parts;
    while (!path.empty()) {
        if (path.front() == '/') {
            path.remove_prefix(1);
            continue;
        }
        const auto slash = path.find('/');
        parts.push_back(path.substr(0, slash));
        path = slash == std::string_view::npos ? std::string_view{} : path.substr(slash);
    }
    return parts;
}

} // namespace

HttpResponse error_response(int status, std::string_view code, std::string_view message,
                            std::string_view request_id) {
    HttpResponse resp;
    resp.status_code = status;
    resp.body = std::string("{\"error\":{\"code\":") + json::quote(code) + ",\"message\":" + json::quote(message) +
                ",\"request_id\":" + json::quote(request_id) + "}}";
    return resp;
}

RestApiRouter::RestApiRouter(storage::Database& agent_db, ApiConfig config)
    : db_(agent_db), config_(std::move(config)), started_(std::chrono::steady_clock::now()) {}

HttpResponse RestApiRouter::route_request(const HttpRequest& req) {
    const std::string request_id = std::string("req_") + std::to_string(next_request_.fetch_add(1));

    // 1. Only loopback host names: a web page that rebinds its own domain to
    //    127.0.0.1 still sends its domain in Host and is refused here.
    const auto host = header(req, "host");
    if (host.empty()) {
        return error_response(400, "invalid_argument", "Host header is required", request_id);
    }
    const auto name = host_name(host);
    if (name != "127.0.0.1" && name != "localhost" && name != "::1") {
        return error_response(403, "forbidden", "the local API only answers loopback host names", request_id);
    }

    // 2. Strict CORS: browsers may call from listed origins only.
    const auto origin = header(req, "origin");
    const bool origin_allowed =
        !origin.empty() && std::find(config_.allowed_origins.begin(), config_.allowed_origins.end(), origin) !=
                               config_.allowed_origins.end();
    if (!origin.empty() && !origin_allowed) {
        return error_response(403, "forbidden", "origin not allowed", request_id);
    }

    HttpResponse resp;
    if (req.method == HttpMethod::kOptions) {
        resp.status_code = 204;
        resp.headers.erase("Content-Type");
        resp.headers["Access-Control-Allow-Methods"] = "GET, POST";
        resp.headers["Access-Control-Allow-Headers"] = "Authorization, Content-Type";
        resp.headers["Access-Control-Max-Age"] = "600";
    } else if (req.path == "/health") {
        resp = req.method == HttpMethod::kGet
                   ? ok_json(std::string("{\"status\":\"ok\",\"product\":") + json::quote(core::kProductName) +
                             ",\"version\":" + json::quote(core::kProductVersion) + "}")
                   : method_not_allowed("GET", request_id);
    } else if (req.path == kV1 || req.path.starts_with(std::string(kV1) + "/")) {
        const auto auth = header(req, "authorization");
        const bool bearer = auth.size() > 7 && (auth.starts_with("Bearer ") || auth.starts_with("bearer "));
        if (!bearer || !config_.authenticate || !config_.authenticate(auth.substr(7))) {
            resp = error_response(401, "unauthorized", "missing or invalid bearer token", request_id);
            resp.headers["WWW-Authenticate"] = "Bearer";
        } else {
            resp = route_v1(req, request_id);
        }
    } else {
        resp = error_response(404, "not_found", "unknown endpoint", request_id);
    }

    if (origin_allowed) {
        resp.headers["Access-Control-Allow-Origin"] = std::string(origin);
        resp.headers["Vary"] = "Origin";
    }
    return resp;
}

HttpResponse RestApiRouter::route_v1(const HttpRequest& req, const std::string& request_id) {
    const auto parts = split_path(std::string_view(req.path).substr(kV1.size()));
    const bool get = req.method == HttpMethod::kGet;
    const bool post = req.method == HttpMethod::kPost;

    if (parts.size() == 1 && parts[0] == "status") {
        return get ? status() : method_not_allowed("GET", request_id);
    }
    if (!parts.empty() && parts[0] == "collections") {
        if (parts.size() == 1) {
            return get ? list_collections(req, request_id) : method_not_allowed("GET", request_id);
        }
        if (parts.size() == 2) {
            return get ? get_collection(parts[1], request_id) : method_not_allowed("GET", request_id);
        }
    }
    if (!parts.empty() && parts[0] == "transfers") {
        if (parts.size() == 1) {
            return get ? list_transfers(req, request_id) : method_not_allowed("GET", request_id);
        }
        if (parts.size() == 2) {
            return get ? get_transfer(parts[1], request_id) : method_not_allowed("GET", request_id);
        }
        if (parts.size() == 3 && (parts[2] == "pause" || parts[2] == "cancel")) {
            return post ? control_transfer(parts[1], parts[2], request_id) : method_not_allowed("POST", request_id);
        }
    }
    return error_response(404, "not_found", "unknown endpoint", request_id);
}

HttpResponse RestApiRouter::status() {
    std::vector<storage::CollectionRecord> cols;
    std::vector<local::TransferView> transfers;
    (void)db_.list_collections(cols);
    (void)local::list_transfers(db_, transfers);
    const auto active = std::count_if(transfers.begin(), transfers.end(), [](const local::TransferView& t) {
        const auto s = t.record.state;
        return s == contract::TransferState::kQueued || s == contract::TransferState::kConnecting ||
               s == contract::TransferState::kTransferring || s == contract::TransferState::kVerifying;
    });
    const auto uptime =
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - started_).count();
    return ok_json(std::string("{\"product\":") + json::quote(core::kProductName) + ",\"version\":" +
                   json::quote(core::kProductVersion) + ",\"contract_version\":" +
                   std::to_string(contract::kContractVersion) + ",\"uptime_seconds\":" + std::to_string(uptime) +
                   ",\"data_plane\":{\"bind\":" + json::quote(config_.data_bind) +
                   ",\"port\":" + std::to_string(config_.data_port) + "},\"collections\":" +
                   std::to_string(cols.size()) + ",\"transfers\":{\"total\":" + std::to_string(transfers.size()) +
                   ",\"active\":" + std::to_string(active) + "}}");
}

HttpResponse RestApiRouter::list_collections(const HttpRequest& req, const std::string& request_id) {
    Page page;
    std::string error;
    if (!parse_page(req, page, error)) {
        return error_response(400, "invalid_argument", error, request_id);
    }
    std::vector<storage::CollectionRecord> cols;
    if (auto err = db_.list_collections(cols); err != ErrorCode::kOk) {
        return from_error(err, "cannot read collections", request_id);
    }
    return ok_json(paginate(
        cols, page, [](const storage::CollectionRecord& c) { return c.id.value(); },
        [this](const storage::CollectionRecord& c) {
            storage::ManifestRecord latest;
            const bool has = db_.get_latest_manifest(c.id, latest) == ErrorCode::kOk;
            return local::collection_json(c, has ? &latest : nullptr);
        }));
}

HttpResponse RestApiRouter::get_collection(std::string_view id, const std::string& request_id) {
    if (!contract::is_valid_id(contract::IdKind::kCollection, id)) {
        return error_response(400, "invalid_argument", "not a collection id", request_id);
    }
    storage::CollectionRecord col;
    if (auto err = db_.get_collection(core::CollectionId(std::string(id)), col); err != ErrorCode::kOk) {
        return from_error(err, err == ErrorCode::kNotFound ? "collection not found" : "cannot read collection",
                          request_id);
    }
    storage::ManifestRecord latest;
    if (db_.get_latest_manifest(col.id, latest) != ErrorCode::kOk) {
        return ok_json(std::string("{\"collection\":") + local::collection_json(col, nullptr) + ",\"manifest\":null}");
    }
    std::vector<storage::ManifestFileRecord> files;
    if (auto err = db_.list_manifest_files(latest.id, files); err != ErrorCode::kOk) {
        return from_error(err, "cannot read manifest", request_id);
    }
    return ok_json(std::string("{\"collection\":") + local::collection_json(col, &latest) +
                   ",\"manifest\":" + local::manifest_json(latest, files) + "}");
}

HttpResponse RestApiRouter::list_transfers(const HttpRequest& req, const std::string& request_id) {
    Page page;
    std::string error;
    if (!parse_page(req, page, error)) {
        return error_response(400, "invalid_argument", error, request_id);
    }
    std::vector<local::TransferView> transfers;
    if (auto err = local::list_transfers(db_, transfers); err != ErrorCode::kOk) {
        return from_error(err, "cannot read transfers", request_id);
    }
    return ok_json(paginate(
        transfers, page, [](const local::TransferView& t) { return t.record.id.value(); },
        [](const local::TransferView& t) { return local::transfer_json(t); }));
}

HttpResponse RestApiRouter::get_transfer(std::string_view id, const std::string& request_id) {
    if (!contract::is_valid_id(contract::IdKind::kTransfer, id)) {
        return error_response(400, "invalid_argument", "not a transfer id", request_id);
    }
    const core::SessionId sid{std::string(id)};
    std::filesystem::path dest;
    local::TransferView view;
    if (local::find_destination(db_, sid, dest) != ErrorCode::kOk ||
        local::load_transfer(dest, sid, view) != ErrorCode::kOk) {
        return error_response(404, "not_found", "transfer not found", request_id);
    }
    return ok_json(local::transfer_json(view));
}

HttpResponse RestApiRouter::control_transfer(std::string_view id, std::string_view action,
                                             const std::string& request_id) {
    if (!contract::is_valid_id(contract::IdKind::kTransfer, id)) {
        return error_response(400, "invalid_argument", "not a transfer id", request_id);
    }
    const core::SessionId sid{std::string(id)};
    std::filesystem::path dest;
    std::error_code ec;
    if (local::find_destination(db_, sid, dest) != ErrorCode::kOk ||
        !std::filesystem::exists(local::transfer_db_path(dest), ec)) {
        return error_response(404, "not_found", "transfer not found", request_id);
    }
    std::string message;
    {
        storage::Database transfer_db;
        if (auto err = transfer_db.open(local::transfer_db_path(dest)); err != ErrorCode::kOk) {
            return from_error(err, "cannot open the transfer database", request_id);
        }
        if (auto err = transfer::TransferEngine::request_control(transfer_db, sid, dest, action, message);
            err != ErrorCode::kOk) {
            return from_error(err, message, request_id);
        }
    }
    local::TransferView view;
    if (auto err = local::load_transfer(dest, sid, view); err != ErrorCode::kOk) {
        return from_error(err, "cannot read transfer", request_id);
    }
    // Applied: no process was running it, so the state changed now. Requested: the
    // running process acts on it within about 100 ms; poll the transfer to confirm.
    const auto target = action == "pause" ? contract::TransferState::kPaused : contract::TransferState::kCanceled;
    const bool applied = view.record.state == target;
    return ok_json(std::string("{\"result\":") + json::quote(applied ? "applied" : "requested") + ",\"message\":" +
                       json::quote(message) + ",\"transfer\":" + local::transfer_json(view) + "}",
                   applied ? 200 : 202);
}

} // namespace dibyt::api
