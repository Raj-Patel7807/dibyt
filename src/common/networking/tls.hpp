#pragma once

// TLS 1.3 for the DFP/1 data plane (OpenSSL).
//
// Each publisher agent has its own key and a self-signed certificate. Receivers do
// not check a certificate authority. They pin the certificate's SHA-256 fingerprint,
// which they get from the cloud (share links) or from the publisher (--fingerprint).
// Builds without OpenSSL have no data-plane TLS and allow only loopback connections.

#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

#include "common/error.hpp"

namespace dibyt::networking {

[[nodiscard]] bool data_plane_tls_supported() noexcept;

// Accepts 64 hex digits, optionally with a "sha256:" prefix and ':' separators.
// out is the lowercase hex form without separators.
[[nodiscard]] bool parse_fingerprint(std::string_view text, std::string& out);

// A shared OpenSSL context. Thread-safe: many connections may use one context.
class TlsContext {
public:
    ~TlsContext();
    TlsContext(const TlsContext&) = delete;
    TlsContext& operator=(const TlsContext&) = delete;

    // Loads the server key and certificate from `dir` (server.key, server.crt), or
    // creates them on first use. The key file is owner-only.
    [[nodiscard]] static core::ErrorCode load_or_create_server(const std::filesystem::path& dir,
                                                               std::shared_ptr<TlsContext>& out,
                                                               std::string& error);
    // Client context for data-plane connections (TLS 1.3 only, identity checked by pin).
    [[nodiscard]] static std::shared_ptr<TlsContext> client();

    // Server contexts only: lowercase hex SHA-256 of the certificate.
    [[nodiscard]] const std::string& fingerprint() const noexcept { return fingerprint_; }
    [[nodiscard]] void* native() const noexcept { return ctx_; } // SSL_CTX*

private:
    TlsContext() = default;
    void* ctx_{nullptr};
    std::string fingerprint_;
};

} // namespace dibyt::networking
