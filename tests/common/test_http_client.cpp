// HTTP client used for agent -> cloud calls: URL rules (https only, except
// loopback), response framing and limits, host name resolution, and TLS
// certificate and host name checks against a local TLS server.
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>

#include "common/networking/http_client.hpp"
#include "common/networking/tcp.hpp"
#include "fake_http_server.hpp"

#if defined(DIBYT_WITH_TLS)
#include <openssl/ssl.h>
#endif

namespace net = dibyt::networking;
using dibyt::core::ErrorCode;

namespace {

void check(bool condition, const std::string& what) {
    if (!condition) {
        std::cerr << "FAIL: " << what << "\n";
        std::exit(1);
    }
}

void test_url_rules() {
    net::HttpUrl url;
    std::string error;
    check(net::parse_http_url("https://cloud.example.com", url, error) == ErrorCode::kOk, "https URL");
    check(url.tls && url.host == "cloud.example.com" && url.port == 443 && url.base_path.empty(), "https defaults");
    check(net::parse_http_url("https://cloud.example.com:8443/base/", url, error) == ErrorCode::kOk, "port and path");
    check(url.port == 8443 && url.base_path == "/base", "port and trimmed path");
    check(net::parse_http_url("http://127.0.0.1:8080", url, error) == ErrorCode::kOk, "loopback http allowed");
    check(net::parse_http_url("http://[::1]:8080", url, error) == ErrorCode::kOk && url.host == "::1", "IPv6 loopback");
    check(net::parse_http_url("http://cloud.example.com", url, error) == ErrorCode::kSecurityViolation,
          "plain http to a remote host is refused");
    check(net::parse_http_url("ftp://x", url, error) != ErrorCode::kOk, "other schemes refused");
    check(net::parse_http_url("https://user:pw@x.com", url, error) != ErrorCode::kOk, "user info refused");
    check(net::parse_http_url("https://x.com:99999", url, error) != ErrorCode::kOk, "bad port refused");
    check(net::parse_http_url("https://x.com/a?b=1", url, error) != ErrorCode::kOk, "query refused");
    check(net::parse_http_url("https://", url, error) != ErrorCode::kOk, "empty host refused");
}

void test_plain_requests() {
    std::string last_auth;
    std::string last_body;
    std::string mode = "ok";
    dibyt::test::FakeHttpServer server([&](const dibyt::test::FakeRequest& r) {
        last_auth = r.authorization;
        last_body = r.body;
        if (mode == "chunked") return std::string("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2\r\n{}\r\n0\r\n\r\n");
        if (mode == "huge") return std::string("HTTP/1.1 200 OK\r\nContent-Length: 99999999\r\n\r\n");
        if (mode == "eof") return std::string("HTTP/1.1 404 Not Found\r\n\r\n{\"closed\":true}");
        if (mode == "garbage") return std::string("SSH-2.0-nope\r\n\r\n");
        return dibyt::test::http_reply(201, "{\"path\":\"" + r.path + "\"}");
    });
    check(server.start(), "fake server starts");

    net::HttpUrl url;
    std::string error;
    // "localhost" goes through name resolution, not only IP parsing.
    check(net::parse_http_url("http://localhost:" + std::to_string(server.port()) + "/base", url, error) ==
              ErrorCode::kOk, "url");
    net::HttpResponse response;
    net::HttpRequest request{"POST", "/api/v1/x", "secret-credential", "{\"a\":1}"};
    check(net::http_request(url, request, {}, response, error) == ErrorCode::kOk, "request ok: " + error);
    check(response.status == 201 && response.body == "{\"path\":\"/base/api/v1/x\"}", "status, body and base path");
    check(last_auth == "Bearer secret-credential" && last_body == "{\"a\":1}", "bearer token and body sent");

    mode = "eof";
    check(net::http_request(url, request, {}, response, error) == ErrorCode::kOk, "body until close");
    check(response.status == 404 && response.body == "{\"closed\":true}", "non-2xx is returned, not hidden");
    mode = "chunked";
    check(net::http_request(url, request, {}, response, error) == ErrorCode::kProtocolViolation, "chunked refused");
    mode = "huge";
    check(net::http_request(url, request, {}, response, error) == ErrorCode::kProtocolViolation, "over 1 MiB refused");
    mode = "garbage";
    check(net::http_request(url, request, {}, response, error) == ErrorCode::kProtocolViolation, "non-HTTP refused");

    request.path = "/x\r\nInjected: 1";
    check(net::http_request(url, request, {}, response, error) == ErrorCode::kInvalidArgument, "header injection refused");
    server.stop();
    request.path = "/x";
    check(net::http_request(url, request, {}, response, error) == ErrorCode::kNetworkError, "closed port is a network error");
}

#if defined(DIBYT_WITH_TLS)
std::filesystem::path fixture(const char* name) {
    return std::filesystem::path(DIBYT_TEST_FIXTURES) / "tls" / name;
}

// TLS server that answers every request with 200 {"tls":true}.
void test_tls() {
    SSL_CTX* ctx = SSL_CTX_new(TLS_server_method());
    check(ctx != nullptr, "server ctx");
    check(SSL_CTX_use_certificate_chain_file(ctx, fixture("localhost_cert.pem").string().c_str()) == 1, "server cert");
    check(SSL_CTX_use_PrivateKey_file(ctx, fixture("localhost_key.pem").string().c_str(), SSL_FILETYPE_PEM) == 1,
          "server key");
    net::TcpServer listener;
    check(listener.start("127.0.0.1", 0, 4) == ErrorCode::kOk, "tls listener");
    std::atomic<bool> running{true};
    std::thread thread([&] {
        while (running.load()) {
            net::TcpConnection conn;
            if (listener.accept_connection(std::chrono::milliseconds(100), conn) != ErrorCode::kOk) continue;
            SSL* ssl = SSL_new(ctx);
            SSL_set_fd(ssl, static_cast<int>(conn.native_handle()));
            if (SSL_accept(ssl) == 1) {
                char buffer[4096];
                size_t got = 0;
                (void)SSL_read_ex(ssl, buffer, sizeof(buffer), &got);
                const std::string reply = dibyt::test::http_reply(200, "{\"tls\":true}");
                size_t written = 0;
                (void)SSL_write_ex(ssl, reply.data(), reply.size(), &written);
                (void)SSL_shutdown(ssl);
            }
            SSL_free(ssl);
        }
    });

    const std::string port = std::to_string(listener.bound_port());
    net::HttpUrl url;
    std::string error;
    net::HttpResponse response;
    net::HttpClientConfig trusted;
    trusted.ca_file = fixture("localhost_cert.pem").string();
    const net::HttpRequest request{"GET", "/health", "", ""};

    check(net::parse_http_url("https://localhost:" + port, url, error) == ErrorCode::kOk, "tls url");
    check(net::http_request(url, request, trusted, response, error) == ErrorCode::kOk, "trusted TLS works: " + error);
    check(response.status == 200 && response.body == "{\"tls\":true}", "TLS response");

    check(net::http_request(url, request, {}, response, error) == ErrorCode::kSecurityViolation,
          "self-signed certificate not in the system store is refused");
    check(error.find("certificate") != std::string::npos, "error names the certificate: " + error);

    check(net::parse_http_url("https://127.0.0.1:" + port, url, error) == ErrorCode::kOk, "ip url");
    check(net::http_request(url, request, trusted, response, error) == ErrorCode::kSecurityViolation,
          "certificate for another name is refused");

    running = false;
    thread.join();
    listener.stop();
    SSL_CTX_free(ctx);
}
#endif

} // namespace

int main() {
    check(net::init_network_subsystem(), "network init");
    test_url_rules();
    test_plain_requests();
#if defined(DIBYT_WITH_TLS)
    check(net::tls_supported(), "TLS build reports support");
    test_tls();
    std::cout << "TLS checks ran\n";
#else
    std::cout << "TLS checks skipped: built without OpenSSL\n";
#endif
    std::cout << "test_http_client: all checks passed\n";
    return 0;
}
