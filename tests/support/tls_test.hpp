#pragma once

// TLS helpers for tests: a server identity in a temporary folder, and a client
// connection that runs TLS when the build has it (no pin check: tests on loopback).

#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

#include "common/networking/tcp.hpp"
#include "common/networking/tls.hpp"

namespace dibyt::test {

// nullptr when the build has no TLS (then servers may only bind to loopback).
inline std::shared_ptr<networking::TlsContext> server_tls(const std::filesystem::path& dir) {
    std::shared_ptr<networking::TlsContext> tls;
    std::string error;
    if (networking::data_plane_tls_supported()) {
        (void)networking::TlsContext::load_or_create_server(dir, tls, error);
    }
    return tls;
}

inline core::ErrorCode connect_client(std::string_view host, uint16_t port, std::chrono::milliseconds timeout,
                                      networking::TcpConnection& out) {
    if (auto err = networking::TcpConnection::connect_to(host, port, timeout, out); err != core::ErrorCode::kOk) {
        return err;
    }
    if (!networking::data_plane_tls_supported()) {
        return core::ErrorCode::kOk;
    }
    static const auto client = networking::TlsContext::client();
    std::string fingerprint;
    return out.start_tls_client(*client, fingerprint);
}

} // namespace dibyt::test
