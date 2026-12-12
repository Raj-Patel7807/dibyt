#include "common/networking/http_client.hpp"

#include <algorithm>
#include <charconv>
#include <memory>
#include <vector>

#include "common/networking/tcp.hpp"

#if defined(DIBYT_WITH_TLS)
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#endif

namespace dibyt::networking {
namespace {

using core::ErrorCode;

constexpr size_t kMaxHeaderBytes = 16 * 1024;

std::string lower(std::string_view text) {
    std::string out(text);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c); });
    return out;
}

bool is_ip_literal(std::string_view host) {
    return host.find(':') != std::string_view::npos ||
           std::all_of(host.begin(), host.end(), [](char c) { return (c >= '0' && c <= '9') || c == '.'; });
}

#if defined(DIBYT_WITH_TLS)
struct SslCtxFree {
    void operator()(SSL_CTX* ctx) const noexcept { SSL_CTX_free(ctx); }
};
struct SslFree {
    void operator()(SSL* ssl) const noexcept { SSL_free(ssl); }
};
#endif

// One connection, plain or TLS, with the same send/receive calls.
class Channel {
public:
    ErrorCode open(const HttpUrl& url, const HttpClientConfig& config, std::string& error) {
        if (auto err = TcpConnection::connect_to(url.host, url.port, config.timeout, conn_); err != ErrorCode::kOk) {
            error = "cannot connect to " + url.host + ":" + std::to_string(url.port);
            return ErrorCode::kNetworkError;
        }
        if (!url.tls) {
            return ErrorCode::kOk;
        }
#if defined(DIBYT_WITH_TLS)
        ctx_.reset(SSL_CTX_new(TLS_client_method()));
        if (!ctx_ || SSL_CTX_set_min_proto_version(ctx_.get(), TLS1_2_VERSION) != 1) {
            error = "cannot create a TLS context";
            return ErrorCode::kInternalError;
        }
        SSL_CTX_set_verify(ctx_.get(), SSL_VERIFY_PEER, nullptr);
        const bool trusted = config.ca_file.empty()
                                 ? SSL_CTX_set_default_verify_paths(ctx_.get()) == 1
                                 : SSL_CTX_load_verify_locations(ctx_.get(), config.ca_file.c_str(), nullptr) == 1;
        if (!trusted) {
            error = "cannot load trusted certificates" + (config.ca_file.empty() ? "" : " from " + config.ca_file);
            return ErrorCode::kInvalidArgument;
        }
        ssl_.reset(SSL_new(ctx_.get()));
        if (!ssl_ || SSL_set_fd(ssl_.get(), static_cast<int>(conn_.native_handle())) != 1) {
            error = "cannot create a TLS session";
            return ErrorCode::kInternalError;
        }
        // The certificate must name the host we asked for (DNS name or IP address).
        const bool name_set =
            is_ip_literal(url.host)
                ? X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(ssl_.get()), url.host.c_str()) == 1
                : SSL_set_tlsext_host_name(ssl_.get(), url.host.c_str()) == 1 &&
                      SSL_set1_host(ssl_.get(), url.host.c_str()) == 1;
        if (!name_set) {
            error = "invalid TLS host name";
            return ErrorCode::kInvalidArgument;
        }
        if (SSL_connect(ssl_.get()) != 1) {
            const long verify = SSL_get_verify_result(ssl_.get());
            error = verify != X509_V_OK ? std::string("TLS certificate rejected: ") +
                                              X509_verify_cert_error_string(verify)
                                        : "TLS handshake failed";
            ERR_clear_error();
            return ErrorCode::kSecurityViolation;
        }
        return ErrorCode::kOk;
#else
        error = "this build has no TLS support (OpenSSL was not found at build time)";
        return ErrorCode::kInvalidArgument;
#endif
    }

    ErrorCode send_all(std::string_view data) {
#if defined(DIBYT_WITH_TLS)
        if (ssl_) {
            size_t written = 0;
            return SSL_write_ex(ssl_.get(), data.data(), data.size(), &written) == 1 && written == data.size()
                       ? ErrorCode::kOk
                       : ErrorCode::kNetworkError;
        }
#endif
        return conn_.send_all({reinterpret_cast<const uint8_t*>(data.data()), data.size()});
    }

    // out_read == 0 with kOk means the peer closed the connection.
    ErrorCode recv_some(std::span<uint8_t> buffer, size_t& out_read) {
#if defined(DIBYT_WITH_TLS)
        if (ssl_) {
            out_read = 0;
            if (SSL_read_ex(ssl_.get(), buffer.data(), buffer.size(), &out_read) == 1) {
                return ErrorCode::kOk;
            }
            const int reason = SSL_get_error(ssl_.get(), 0);
            ERR_clear_error();
            return reason == SSL_ERROR_ZERO_RETURN ? ErrorCode::kOk : ErrorCode::kNetworkError;
        }
#endif
        return conn_.recv_some(buffer, out_read);
    }

private:
#if defined(DIBYT_WITH_TLS)
    std::unique_ptr<SSL_CTX, SslCtxFree> ctx_;
    std::unique_ptr<SSL, SslFree> ssl_; // declared after ctx_, so it is freed first
#endif
    TcpConnection conn_;
};

bool parse_size(std::string_view text, size_t& out) {
    while (!text.empty() && text.front() == ' ') text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\r')) text.remove_suffix(1);
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), out);
    return !text.empty() && ec == std::errc{} && ptr == text.data() + text.size();
}

// Parses "HTTP/1.x NNN ..." and the headers we need. Returns false on a malformed head.
bool parse_head(std::string_view head, int& status, bool& has_length, size_t& length, bool& chunked) {
    if (head.size() < 12 || head.substr(0, 7) != "HTTP/1." || head[8] != ' ') {
        return false;
    }
    const auto code = head.substr(9, 3);
    if (std::from_chars(code.data(), code.data() + 3, status).ec != std::errc{} || status < 100 || status > 599) {
        return false;
    }
    has_length = false;
    chunked = false;
    size_t pos = head.find("\r\n");
    while (pos != std::string_view::npos && pos + 2 < head.size()) {
        const size_t start = pos + 2;
        const size_t end = std::min(head.find("\r\n", start), head.size());
        const auto line = head.substr(start, end - start);
        const auto colon = line.find(':');
        if (colon != std::string_view::npos) {
            const auto name = lower(line.substr(0, colon));
            const auto value = line.substr(colon + 1);
            if (name == "content-length") {
                if (has_length || !parse_size(value, length)) {
                    return false; // missing number or a second Content-Length
                }
                has_length = true;
            } else if (name == "transfer-encoding") {
                chunked = true;
            }
        }
        pos = end == head.size() ? std::string_view::npos : end;
    }
    return true;
}

} // namespace

bool tls_supported() noexcept {
#if defined(DIBYT_WITH_TLS)
    return true;
#else
    return false;
#endif
}

bool is_loopback_host(std::string_view host) noexcept {
    return host == "localhost" || host == "::1" || host.substr(0, 4) == "127.";
}

ErrorCode parse_http_url(std::string_view text, HttpUrl& out, std::string& error) {
    out = {};
    if (text.substr(0, 8) == "https://") {
        out.tls = true;
        text.remove_prefix(8);
    } else if (text.substr(0, 7) == "http://") {
        text.remove_prefix(7);
    } else {
        error = "the URL must start with https://";
        return ErrorCode::kInvalidArgument;
    }
    const auto slash = std::min(text.find('/'), text.size());
    auto authority = text.substr(0, slash);
    auto path = text.substr(slash);
    if (authority.empty() || authority.find('@') != std::string_view::npos ||
        path.find_first_of("?# ") != std::string_view::npos) {
        error = "the URL must be scheme://host[:port][/path] without user, query or fragment";
        return ErrorCode::kInvalidArgument;
    }
    std::string_view port_text;
    if (authority.front() == '[') { // IPv6 literal: [::1]:8080
        const auto close = authority.find(']');
        if (close == std::string_view::npos) {
            error = "invalid IPv6 address in URL";
            return ErrorCode::kInvalidArgument;
        }
        out.host = std::string(authority.substr(1, close - 1));
        const auto rest = authority.substr(close + 1);
        if (!rest.empty() && rest.front() != ':') {
            error = "invalid URL host";
            return ErrorCode::kInvalidArgument;
        }
        port_text = rest.empty() ? rest : rest.substr(1);
    } else {
        const auto colon = authority.find(':');
        out.host = std::string(authority.substr(0, colon));
        port_text = colon == std::string_view::npos ? std::string_view{} : authority.substr(colon + 1);
    }
    out.port = out.tls ? 443 : 80;
    if (!port_text.empty()) {
        unsigned value = 0;
        const auto [ptr, ec] = std::from_chars(port_text.data(), port_text.data() + port_text.size(), value);
        if (ec != std::errc{} || ptr != port_text.data() + port_text.size() || value == 0 || value > 65535) {
            error = "invalid port in URL";
            return ErrorCode::kInvalidArgument;
        }
        out.port = static_cast<uint16_t>(value);
    }
    if (out.host.empty() || out.host.find_first_of("/\\") != std::string::npos) {
        error = "invalid URL host";
        return ErrorCode::kInvalidArgument;
    }
    if (!out.tls && !is_loopback_host(out.host)) {
        error = "plain http:// is only allowed for localhost; use https://";
        return ErrorCode::kSecurityViolation;
    }
    while (!path.empty() && path.back() == '/') path.remove_suffix(1);
    out.base_path = std::string(path);
    return ErrorCode::kOk;
}

ErrorCode http_request(const HttpUrl& url, const HttpRequest& request, const HttpClientConfig& config,
                       HttpResponse& out, std::string& error) {
    out = {};
    if (request.path.empty() || request.path.front() != '/' ||
        request.path.find_first_of("\r\n ") != std::string::npos ||
        request.bearer_token.find_first_of("\r\n") != std::string::npos) {
        error = "invalid request";
        return ErrorCode::kInvalidArgument;
    }
    Channel channel;
    if (auto err = channel.open(url, config, error); err != ErrorCode::kOk) {
        return err;
    }

    const bool ipv6 = url.host.find(':') != std::string::npos;
    std::string head = request.method + " " + url.base_path + request.path + " HTTP/1.1\r\nHost: " +
                       (ipv6 ? "[" + url.host + "]" : url.host) + ":" + std::to_string(url.port) +
                       "\r\nAccept: application/json\r\nConnection: close\r\n";
    if (!request.bearer_token.empty()) {
        head += "Authorization: Bearer " + request.bearer_token + "\r\n";
    }
    if (!request.body.empty()) {
        head += "Content-Type: application/json\r\n";
    }
    head += "Content-Length: " + std::to_string(request.body.size()) + "\r\n\r\n";
    if (channel.send_all(head) != ErrorCode::kOk ||
        (!request.body.empty() && channel.send_all(request.body) != ErrorCode::kOk)) {
        error = "cannot send the request";
        return ErrorCode::kNetworkError;
    }

    std::string data;
    std::vector<uint8_t> buffer(16 * 1024);
    size_t head_end = std::string::npos;
    bool has_length = false;
    size_t length = 0;
    for (;;) {
        if (head_end != std::string::npos && has_length && data.size() >= head_end + length) {
            break;
        }
        size_t got = 0;
        if (channel.recv_some(buffer, got) != ErrorCode::kOk) {
            error = "connection failed while reading the response";
            return ErrorCode::kNetworkError;
        }
        if (got == 0) {
            break; // peer closed
        }
        data.append(reinterpret_cast<const char*>(buffer.data()), got);
        if (head_end == std::string::npos) {
            const auto found = data.find("\r\n\r\n");
            if (found == std::string::npos) {
                if (data.size() > kMaxHeaderBytes) {
                    error = "response headers too large";
                    return ErrorCode::kProtocolViolation;
                }
                continue;
            }
            head_end = found + 4;
            bool chunked = false;
            if (!parse_head(std::string_view(data).substr(0, found), out.status, has_length, length, chunked) ||
                chunked) {
                error = "unsupported or malformed HTTP response";
                return ErrorCode::kProtocolViolation;
            }
            if (has_length && length > kMaxHttpResponseBytes) {
                error = "response too large";
                return ErrorCode::kProtocolViolation;
            }
        }
        if (data.size() > kMaxHeaderBytes + kMaxHttpResponseBytes) {
            error = "response too large";
            return ErrorCode::kProtocolViolation;
        }
    }
    if (head_end == std::string::npos || (has_length && data.size() < head_end + length)) {
        error = "incomplete HTTP response";
        return ErrorCode::kNetworkError;
    }
    out.body = data.substr(head_end, has_length ? length : std::string::npos);
    return ErrorCode::kOk;
}

} // namespace dibyt::networking
