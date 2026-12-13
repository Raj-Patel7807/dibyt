#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>
#include "common/error.hpp"
#include "common/storage/database.hpp"

namespace dibyt::api {

enum class HttpMethod { kGet, kPost, kPut, kDelete, kOptions, kUnsupported };

struct HttpRequest {
    HttpMethod method{HttpMethod::kUnsupported};
    std::string path;  // without the query string
    std::string query; // text after '?', may be empty
    std::map<std::string, std::string> headers; // names in lowercase
    std::string body;
};

struct HttpResponse {
    int status_code{200};
    std::map<std::string, std::string> headers{{"Content-Type", "application/json"},
                                               {"Cache-Control", "no-store"}};
    std::string body;
};

struct ApiConfig {
    std::function<bool(std::string_view)> authenticate; // bearer token check
    std::vector<std::string> allowed_origins;           // exact browser origins for CORS
    std::string data_bind;                              // reported by /api/v1/status
    uint16_t data_port{0};
};

// Versioned local management API (/api/v1). Read-only views of collections and
// transfers plus pause/cancel controls. It never accepts file bytes and never
// publishes: publishing stays a local CLI action.
//
// Every request must name a loopback Host (blocks DNS-rebinding pages). A request
// with an Origin header is refused unless that origin is listed in allowed_origins.
// Everything under /api/v1 needs `Authorization: Bearer <token>`.
class RestApiRouter {
public:
    RestApiRouter(storage::Database& agent_db, ApiConfig config);

    [[nodiscard]] HttpResponse route_request(const HttpRequest& req);

private:
    [[nodiscard]] HttpResponse route_v1(const HttpRequest& req, const std::string& request_id);
    [[nodiscard]] HttpResponse status();
    [[nodiscard]] HttpResponse list_collections(const HttpRequest& req, const std::string& request_id);
    [[nodiscard]] HttpResponse get_collection(std::string_view id, const std::string& request_id);
    [[nodiscard]] HttpResponse list_transfers(const HttpRequest& req, const std::string& request_id);
    [[nodiscard]] HttpResponse get_transfer(std::string_view id, const std::string& request_id);
    [[nodiscard]] HttpResponse control_transfer(std::string_view id, std::string_view action,
                                                const std::string& request_id);

    storage::Database& db_;
    ApiConfig config_;
    std::chrono::steady_clock::time_point started_;
    std::atomic<uint64_t> next_request_{1};
};

// Response with the v1 error envelope: {"error":{"code","message","request_id"}}.
[[nodiscard]] HttpResponse error_response(int status, std::string_view code, std::string_view message,
                                          std::string_view request_id);

} // namespace dibyt::api
