#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>
#include <thread>
#include "common/error.hpp"
#include "common/networking/tcp.hpp"
#include "router.hpp"

namespace dibyt::api {

inline constexpr size_t kMaxHeaderBytes = 16 * 1024;
inline constexpr size_t kMaxBodyBytes = 64 * 1024;

// Parses the request line and headers (everything before the blank line).
// Returns 0 on success, otherwise the HTTP status to answer with.
[[nodiscard]] int parse_request_head(std::string_view head, HttpRequest& out);
[[nodiscard]] std::string serialize_response(const HttpResponse& resp);

// Minimal HTTP/1.1 server for the local API. Loopback only, one request per
// connection (Connection: close), requests handled one at a time with a 5 s
// socket timeout. Bodies need Content-Length and are capped at 64 KiB.
class LocalApiServer {
public:
    explicit LocalApiServer(RestApiRouter& router) : router_(router) {}
    ~LocalApiServer() { stop(); }

    LocalApiServer(const LocalApiServer&) = delete;
    LocalApiServer& operator=(const LocalApiServer&) = delete;

    // Refuses addresses other than 127.0.0.1 and ::1 (kSecurityViolation). Port 0 picks a free port.
    [[nodiscard]] core::ErrorCode start(std::string_view bind_address, uint16_t port);
    void stop() noexcept;
    [[nodiscard]] uint16_t port() const noexcept { return listener_.bound_port(); }

private:
    void accept_loop();
    void handle(networking::TcpConnection& conn);

    RestApiRouter& router_;
    networking::TcpServer listener_;
    std::thread thread_;
    std::atomic<bool> stopping_{false};
};

} // namespace dibyt::api
