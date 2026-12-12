#pragma once

// Receiver side of the DFP/1 data plane: an authenticated session to a publisher's
// dibyt-server, and the checks applied to a manifest received from it.

#include <chrono>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "common/error.hpp"
#include "common/manifest/manifest.hpp"
#include "common/networking/tcp.hpp"
#include "common/protocol/messages.hpp"

namespace dibyt::transfer {

struct RemoteEndpoint {
    std::string host{"127.0.0.1"};
    uint16_t port{9080};
    std::string token; // secret: never log
    // SHA-256 of the server's TLS certificate (lowercase hex). Required unless the host
    // is loopback; a server showing another certificate is refused before the token is sent.
    std::string fingerprint;
    std::chrono::milliseconds connect_timeout{5000};
    // Longest wait for one response; matches the server's default idle timeout.
    std::chrono::milliseconds io_timeout{30000};
};

// One DFP/1 session. Requests are sent one at a time, so at most one chunk is in
// flight per session (simple flow control, bounded memory). Not thread-safe: every
// transfer worker owns its own session.
class RemoteSession {
public:
    [[nodiscard]] core::ErrorCode open(const RemoteEndpoint& endpoint);
    void close() noexcept { conn_.close(); }
    [[nodiscard]] bool is_open() const noexcept { return conn_.is_open(); }

    [[nodiscard]] core::ErrorCode fetch_manifest(std::string_view collection_id,
                                                 protocol::ManifestResponse& out);

    // Reads up to out.size() (at most kMaxChunkBytes) bytes of a manifest file at
    // `offset`. out_read is smaller than out.size() only at the end of the file.
    [[nodiscard]] core::ErrorCode read_chunk(std::string_view manifest_id,
                                             std::string_view relative_path, uint64_t offset,
                                             std::span<uint8_t> out, size_t& out_read);

    // Message from the server's last ERROR_ABORT, for diagnostics.
    [[nodiscard]] const std::string& last_error_message() const noexcept { return last_error_; }
    // The server certificate's fingerprint seen by the last open() (empty without TLS).
    [[nodiscard]] const std::string& peer_fingerprint() const noexcept { return peer_fingerprint_; }

private:
    [[nodiscard]] core::ErrorCode exchange(protocol::MessageType type, std::vector<uint8_t> payload,
                                           protocol::MessageType expected, uint32_t max_response,
                                           protocol::Frame& out);

    networking::TcpConnection conn_;
    uint32_t next_request_id_{1};
    std::string last_error_;
    std::string peer_fingerprint_;
};

struct ManifestLimits {
    uint32_t max_files{100000};
    uint64_t max_total_bytes{1ULL << 40}; // 1 TiB
};

// Checks a manifest from an untrusted server and converts it. Rejects:
// paths that are not already in canonical form ("a//b", "./a", "../a", "/a"),
// backslashes, colons and control characters, paths inside the staging folder,
// duplicates (ignoring ASCII case, for case-insensitive filesystems), a file that is
// also used as a folder ("a" and "a/b"), bad SHA-256 values, and totals that do not
// add up or exceed `limits`.
[[nodiscard]] core::ErrorCode validate_remote_manifest(const protocol::ManifestResponse& in,
                                                       const ManifestLimits& limits,
                                                       manifest::Manifest& out);

} // namespace dibyt::transfer
