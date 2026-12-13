#pragma once

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>

#include "common/error.hpp"

// Small HTTP/1.1 client for the agent's outbound calls to the cloud.
// One request per connection ("Connection: close"). HTTPS uses OpenSSL when the
// build has it; plain HTTP is accepted only for loopback hosts (local tests).
namespace dibyt::networking {

struct HttpUrl {
    bool tls{false};
    std::string host;
    uint16_t port{0};
    std::string base_path; // without a trailing slash, e.g. "" or "/cloud"
};

struct HttpRequest {
    std::string method;
    std::string path; // appended to base_path, must start with '/'
    std::string bearer_token;
    std::string body; // sent as application/json when not empty
};

struct HttpResponse {
    int status{0};
    std::string body;
};

struct HttpClientConfig {
    std::chrono::milliseconds timeout{30000};
    std::string ca_file; // extra trusted CA (PEM); empty means the system store
};

constexpr size_t kMaxHttpResponseBytes = 1024 * 1024;

[[nodiscard]] bool tls_supported() noexcept;
[[nodiscard]] bool is_loopback_host(std::string_view host) noexcept;

// Accepts "https://host[:port][/path]" and, for loopback hosts only, "http://...".
[[nodiscard]] core::ErrorCode parse_http_url(std::string_view text, HttpUrl& out, std::string& error);

// Sends one request. A non-2xx status is still kOk: check out.status.
[[nodiscard]] core::ErrorCode http_request(const HttpUrl& url, const HttpRequest& request,
                                           const HttpClientConfig& config, HttpResponse& out,
                                           std::string& error);

} // namespace dibyt::networking
