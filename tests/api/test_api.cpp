// Local HTTP API: router behaviour (loopback Host check, strict CORS, bearer auth,
// error envelope, real collection and transfer queries, pause/cancel controls,
// pagination) and the HTTP listener over a real loopback socket (parsing limits,
// one response per connection, loopback-only bind).

#include <array>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#include "common/contracts.hpp"
#include "common/local_state.hpp"
#include "common/networking/tcp.hpp"
#include "http_server.hpp"
#include "router.hpp"

namespace fs = std::filesystem;
using dibyt::core::ErrorCode;
using dibyt::core::contract::TransferState;
namespace api = dibyt::api;
namespace contract = dibyt::core::contract;

namespace {

const std::string kToken = "local-api-test-token-0123456789";

void check(bool condition, const char* what) {
    if (!condition) {
        std::cerr << "FAILED: " << what << "\n";
        std::abort();
    }
}

bool contains(const std::string& text, const std::string& part) {
    return text.find(part) != std::string::npos;
}

api::HttpRequest request(api::HttpMethod method, std::string path, bool auth = true) {
    api::HttpRequest req;
    req.method = method;
    const auto q = path.find('?');
    req.path = path.substr(0, q);
    req.query = q == std::string::npos ? "" : path.substr(q + 1);
    req.headers["host"] = "127.0.0.1:9081";
    if (auth) {
        req.headers["authorization"] = "Bearer " + kToken;
    }
    return req;
}

std::string add_collection(dibyt::storage::Database& db, const std::string& name) {
    dibyt::storage::CollectionRecord col;
    col.id = dibyt::core::CollectionId(contract::generate_id(contract::IdKind::kCollection));
    col.name = name;
    col.root_path = "/data/" + name;
    col.total_size_bytes = 5;
    col.file_count = 1;
    col.created_at = 1765000000;
    check(db.insert_collection(col) == ErrorCode::kOk, "insert collection");
    dibyt::storage::ManifestRecord man;
    man.id = contract::generate_id(contract::IdKind::kManifest);
    man.collection_id = col.id;
    man.total_size_bytes = 5;
    man.file_count = 1;
    man.created_at = 1765000000;
    std::vector<dibyt::storage::ManifestFileRecord> files{
        {dibyt::core::FileId("f_1"), "dir/a \"quoted\".txt", 5, std::string(64, 'a')}};
    check(db.insert_manifest(man, files) == ErrorCode::kOk, "insert manifest");
    return col.id.value();
}

// A transfer stored in its destination's database, as `dibyt fetch` leaves it.
std::string add_transfer(dibyt::storage::Database& agent_db, const fs::path& dest, TransferState state) {
    dibyt::storage::Database db;
    check(db.open(dibyt::local::transfer_db_path(dest)) == ErrorCode::kOk, "open transfer db");
    dibyt::storage::TransferRecord rec;
    rec.id = dibyt::core::SessionId(contract::generate_id(contract::IdKind::kTransfer));
    rec.collection_id = "col_x";
    rec.destination = dest.string();
    rec.state = state;
    rec.bytes_total = 100;
    rec.files_total = 1;
    rec.source = "127.0.0.1:9080";
    check(db.insert_transfer(rec) == ErrorCode::kOk, "insert transfer");
    check(dibyt::local::register_transfer(agent_db, rec.id, dest) == ErrorCode::kOk, "register transfer");
    return rec.id.value();
}

void test_router(const fs::path& work) {
    dibyt::storage::Database db;
    check(db.open(work / "agent.db") == ErrorCode::kOk, "open agent db");
    api::ApiConfig config;
    config.authenticate = [](std::string_view token) { return token == kToken; };
    config.allowed_origins = {"http://127.0.0.1:3000"};
    config.data_bind = "127.0.0.1";
    config.data_port = 9080;
    api::RestApiRouter router(db, config);

    // Health needs no token.
    auto resp = router.route_request(request(api::HttpMethod::kGet, "/health", false));
    check(resp.status_code == 200 && contains(resp.body, "\"status\":\"ok\""), "health");

    // Host must be a loopback name (DNS rebinding), and must be present.
    auto req = request(api::HttpMethod::kGet, "/api/v1/status");
    req.headers["host"] = "evil.example:9081";
    resp = router.route_request(req);
    check(resp.status_code == 403 && contains(resp.body, "\"code\":\"forbidden\""), "foreign Host refused");
    req.headers.erase("host");
    check(router.route_request(req).status_code == 400, "missing Host refused");
    req.headers["host"] = "[::1]:9081";
    check(router.route_request(req).status_code == 200, "IPv6 loopback Host accepted");
    req.headers["host"] = "localhost";
    check(router.route_request(req).status_code == 200, "localhost accepted");

    // Auth and the error envelope.
    resp = router.route_request(request(api::HttpMethod::kGet, "/api/v1/status", false));
    check(resp.status_code == 401 && contains(resp.body, "\"code\":\"unauthorized\"") &&
              contains(resp.body, "\"request_id\":\"req_"),
          "missing token -> 401 envelope");
    req = request(api::HttpMethod::kGet, "/api/v1/status", false);
    req.headers["authorization"] = "Bearer wrong-token-000000000000";
    check(router.route_request(req).status_code == 401, "wrong token -> 401");

    // CORS: listed origin is echoed (never "*"); others are refused outright.
    req = request(api::HttpMethod::kOptions, "/api/v1/status", false);
    req.headers["origin"] = "http://127.0.0.1:3000";
    resp = router.route_request(req);
    check(resp.status_code == 204 && resp.headers["Access-Control-Allow-Origin"] == "http://127.0.0.1:3000",
          "preflight from allowed origin");
    req.headers["origin"] = "https://attacker.example";
    check(router.route_request(req).status_code == 403, "preflight from other origin refused");
    req = request(api::HttpMethod::kGet, "/api/v1/status");
    req.headers["origin"] = "https://attacker.example";
    check(router.route_request(req).status_code == 403, "simple request from other origin refused");
    resp = router.route_request(request(api::HttpMethod::kGet, "/api/v1/status"));
    check(!resp.headers.contains("Access-Control-Allow-Origin"), "no CORS header without Origin");

    // Real data: collections.
    const auto first = add_collection(db, "alpha");
    const auto second = add_collection(db, "beta");
    resp = router.route_request(request(api::HttpMethod::kGet, "/api/v1/status"));
    check(resp.status_code == 200 && contains(resp.body, "\"collections\":2") &&
              contains(resp.body, "\"port\":9080"),
          "status counts real collections");
    resp = router.route_request(request(api::HttpMethod::kGet, "/api/v1/collections?limit=1"));
    check(resp.status_code == 200 && contains(resp.body, second) && !contains(resp.body, first) &&
              contains(resp.body, "\"next_cursor\":\"" + second + "\""),
          "first page has the newest collection");
    resp = router.route_request(request(api::HttpMethod::kGet, "/api/v1/collections?limit=1&cursor=" + second));
    check(contains(resp.body, first) && contains(resp.body, "\"next_cursor\":null"), "second page");
    check(router.route_request(request(api::HttpMethod::kGet, "/api/v1/collections?limit=0")).status_code == 400,
          "limit 0 rejected");
    check(router.route_request(request(api::HttpMethod::kGet, "/api/v1/collections?limit=201")).status_code == 400,
          "limit over 200 rejected");
    resp = router.route_request(request(api::HttpMethod::kGet, "/api/v1/collections/" + first));
    check(resp.status_code == 200 && contains(resp.body, "\"files\":[") &&
              contains(resp.body, "dir/a \\\"quoted\\\".txt") && contains(resp.body, "\"published_at\":\"20"),
          "collection detail with escaped file path");
    check(router.route_request(request(api::HttpMethod::kGet, "/api/v1/collections/col_nope")).status_code == 400,
          "malformed collection id");
    check(router.route_request(request(api::HttpMethod::kGet,
                                       "/api/v1/collections/" + contract::generate_id(contract::IdKind::kCollection)))
                  .status_code == 404,
          "unknown collection -> 404");

    // Publishing is local only: there is no write route for collections.
    resp = router.route_request(request(api::HttpMethod::kPost, "/api/v1/collections"));
    check(resp.status_code == 405 && resp.headers["Allow"] == "GET", "POST collections not allowed");

    // Transfers from their destination databases, and pause/cancel controls.
    const fs::path dest = work / "dest";
    fs::create_directories(dest / ".dibyt-staging");
    const auto running = add_transfer(db, dest, TransferState::kTransferring);
    resp = router.route_request(request(api::HttpMethod::kGet, "/api/v1/transfers"));
    check(resp.status_code == 200 && contains(resp.body, running) && contains(resp.body, "\"state\":\"transferring\""),
          "transfer list");
    resp = router.route_request(request(api::HttpMethod::kGet, "/api/v1/transfers/" + running));
    check(resp.status_code == 200 && contains(resp.body, "\"bytes_total\":100"), "transfer detail");
    check(router.route_request(request(api::HttpMethod::kGet, "/api/v1/transfers/" + running + "/pause"))
                  .status_code == 405,
          "GET on a control route not allowed");

    resp = router.route_request(request(api::HttpMethod::kPost, "/api/v1/transfers/" + running + "/pause"));
    check(resp.status_code == 200 && contains(resp.body, "\"result\":\"applied\"") &&
              contains(resp.body, "\"state\":\"paused\""),
          "pause applied when no process runs it");
    resp = router.route_request(request(api::HttpMethod::kPost, "/api/v1/transfers/" + running + "/pause"));
    check(resp.status_code == 200 && contains(resp.body, "already paused"), "duplicate pause is a no-op");
    resp = router.route_request(request(api::HttpMethod::kPost, "/api/v1/transfers/" + running + "/cancel"));
    check(resp.status_code == 200 && contains(resp.body, "\"state\":\"canceled\""), "cancel applied");
    resp = router.route_request(request(api::HttpMethod::kPost, "/api/v1/transfers/" + running + "/pause"));
    check(resp.status_code == 409 && contains(resp.body, "\"code\":\"conflict\""), "pause after cancel -> 409");
    check(router.route_request(request(api::HttpMethod::kPost,
                                       "/api/v1/transfers/" + contract::generate_id(contract::IdKind::kTransfer) +
                                           "/cancel"))
                  .status_code == 404,
          "unknown transfer -> 404");
    check(router.route_request(request(api::HttpMethod::kGet, "/api/v1/nothing")).status_code == 404, "unknown route");
}

std::string roundtrip(uint16_t port, const std::string& raw) {
    dibyt::networking::TcpConnection conn;
    check(dibyt::networking::TcpConnection::connect_to("127.0.0.1", port, std::chrono::milliseconds(2000), conn) ==
              ErrorCode::kOk,
          "connect to API");
    check(conn.send_all(std::span(reinterpret_cast<const uint8_t*>(raw.data()), raw.size())) == ErrorCode::kOk,
          "send request");
    std::string out;
    std::array<uint8_t, 4096> buffer{};
    size_t got = 0;
    while (conn.recv_some(buffer, got) == ErrorCode::kOk && got > 0) {
        out.append(reinterpret_cast<const char*>(buffer.data()), got);
    }
    return out;
}

void test_http(const fs::path& work) {
    // Parser checks.
    api::HttpRequest req;
    check(api::parse_request_head("GET /api/v1/status?limit=5 HTTP/1.1\r\nHost: 127.0.0.1\r\nX-A:  b \r\n", req) == 0 &&
              req.path == "/api/v1/status" && req.query == "limit=5" && req.headers["x-a"] == "b",
          "parse request head");
    api::HttpRequest bad;
    check(api::parse_request_head("GET /a HTTP/2\r\n", bad) == 400, "unsupported version");
    check(api::parse_request_head("BREW /a HTTP/1.1\r\n", bad) == 501, "unknown method");
    check(api::parse_request_head("GET /../etc HTTP/1.1\r\n", bad) == 400, "dot-dot path");
    check(api::parse_request_head("GET /a%2e HTTP/1.1\r\n", bad) == 400, "encoded path");
    api::HttpRequest dup;
    check(api::parse_request_head("GET / HTTP/1.1\r\nHost: a\r\nHost: b\r\n", dup) == 400, "duplicate Host");

    // Real listener.
    dibyt::storage::Database db;
    check(db.open(work / "http.db") == ErrorCode::kOk, "open http db");
    api::ApiConfig config;
    config.authenticate = [](std::string_view token) { return token == kToken; };
    api::RestApiRouter router(db, config);
    api::LocalApiServer refused(router);
    check(refused.start("0.0.0.0", 0) == ErrorCode::kSecurityViolation, "non-loopback bind refused");

    api::LocalApiServer server(router);
    check(server.start("127.0.0.1", 0) == ErrorCode::kOk, "API listens");
    const uint16_t port = server.port();

    auto resp = roundtrip(port, "GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
    check(resp.starts_with("HTTP/1.1 200 OK\r\n") && contains(resp, "Connection: close") &&
              contains(resp, "\"status\":\"ok\""),
          "health over HTTP");
    resp = roundtrip(port, "GET /api/v1/status HTTP/1.1\r\nHost: localhost\r\nAuthorization: Bearer " + kToken +
                               "\r\n\r\n");
    check(resp.starts_with("HTTP/1.1 200") && contains(resp, "\"uptime_seconds\":"), "status over HTTP");
    resp = roundtrip(port, "POST /api/v1/status HTTP/1.1\r\nHost: localhost\r\nContent-Length: 999999\r\n\r\n");
    check(resp.starts_with("HTTP/1.1 413"), "oversized body refused");
    resp = roundtrip(port, "POST /api/v1/status HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n");
    check(resp.starts_with("HTTP/1.1 411"), "chunked body refused");
    resp = roundtrip(port, "GET /health HTTP/1.1\r\nHost: localhost\r\nX: " + std::string(20000, 'a') + "\r\n\r\n");
    check(resp.starts_with("HTTP/1.1 431"), "oversized headers refused");
    resp = roundtrip(port, "nonsense\r\n\r\n");
    check(resp.starts_with("HTTP/1.1 400"), "malformed request refused");
    resp = roundtrip(port, "GET /health HTTP/1.1\r\nHost: rebind.example\r\n\r\n");
    check(resp.starts_with("HTTP/1.1 403"), "foreign Host refused over HTTP");

    server.stop();
}

} // namespace

int main() {
    check(dibyt::networking::init_network_subsystem(), "network init");
    const fs::path work = fs::temp_directory_path() / "dibyt_api_test";
    fs::remove_all(work);
    fs::create_directories(work);
    test_router(work);
    test_http(work);
    fs::remove_all(work);
    dibyt::networking::shutdown_network_subsystem();
    std::cout << "test_api: all passed\n";
    return 0;
}
