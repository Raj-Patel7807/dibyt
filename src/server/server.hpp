#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

#include "common/error.hpp"
#include "common/manifest/manifest.hpp"
#include "common/networking/tcp.hpp"
#include "common/networking/tls.hpp"
#include "common/protocol/messages.hpp"
#include "common/storage/database.hpp"

namespace dibyt::server {

// Frame size limits enforced before any payload allocation.
inline constexpr uint32_t kMaxHandshakeBytes = 4096;
inline constexpr uint32_t kMaxRequestBytes = 65536;

struct ServerConfig {
    std::string bind_address{"127.0.0.1"}; // loopback unless explicitly overridden
    uint16_t port{9080};                   // 0 = pick a free port (tests)
    uint32_t max_connections{16};
    std::chrono::milliseconds handshake_timeout{5000}; // from accept to the complete handshake request
    std::chrono::milliseconds idle_timeout{30000};
    // Returns true for a valid access token. Required; the token is never logged.
    std::function<bool(std::string_view token)> authenticate;
    // Optional: checks a token that is not a local access token (a cloud download grant).
    // On success it sets the one collection this session may read.
    std::function<bool(std::string_view token, std::string& out_collection_id)> authorize_grant;
    // TLS identity. Required when the build has TLS: every connection is encrypted, and
    // the token is sent only inside TLS. Builds without TLS may only bind to loopback.
    std::shared_ptr<networking::TlsContext> tls;
};

// Data-plane TCP server: accepts bounded concurrent sessions, runs TLS and then the
// DFP/1 handshake, serves collection manifests from local storage, and serves the bytes of
// files listed in a published manifest (CHUNK_REQ -> DATA_CHUNK).
class DataPlaneServer {
public:
    DataPlaneServer(storage::Database& db, ServerConfig config);
    ~DataPlaneServer();

    DataPlaneServer(const DataPlaneServer&) = delete;
    DataPlaneServer& operator=(const DataPlaneServer&) = delete;

    [[nodiscard]] core::ErrorCode start();
    // Stops accepting, unblocks and closes every session, and joins all threads.
    void stop() noexcept;

    [[nodiscard]] uint16_t port() const noexcept { return listener_.bound_port(); }
    [[nodiscard]] size_t active_sessions() const;

private:
    struct Session {
        std::thread thread;
        socket_handle_t handle{kInvalidSocketHandle};
        std::chrono::steady_clock::time_point handshake_deadline;
        bool handshake_received{false};
        bool done{false};
    };

    // The one source file a session reads from. Opening it checks the manifest size;
    // every read checks that size and modification time did not change. Bytes read in
    // order from offset 0 are hashed as they go out: if the finished hash does not
    // match the manifest, the last chunk is refused, so a changed file is never
    // delivered complete. (The receiver also checks SHA-256 before accepting a file.)
    struct SourceFile {
        std::string manifest_id;
        std::string relative_path;
        std::string expected_sha256;
        std::filesystem::path path;
        uint64_t size{0};
        std::filesystem::file_time_type modified{};
        std::ifstream in;
        manifest::Sha256 hash;
        uint64_t hashed_up_to{0};
        bool hashing{true}; // false after a read out of order (e.g. a resumed download)
    };

    void accept_loop();
    void run_session(uint64_t id, networking::TcpConnection conn);
    // On success, out_request_id is the handshake's id; later ids must exceed it.
    // out_scope: empty = every published collection; otherwise the only collection allowed.
    [[nodiscard]] bool handshake(uint64_t id, networking::TcpConnection& conn, std::string& out_session_id,
                                 uint32_t& out_request_id, std::string& out_scope);
    void serve(networking::TcpConnection& conn, const std::string& session_id,
               uint32_t last_request_id, const std::string& scope);
    [[nodiscard]] protocol::Frame manifest_response(const protocol::Frame& request, const std::string& scope);
    [[nodiscard]] protocol::Frame chunk_response(const protocol::Frame& request, SourceFile& source,
                                                 const std::string& scope);
    [[nodiscard]] core::ErrorCode open_source(const protocol::ChunkRequest& request, SourceFile& out,
                                              const std::string& scope);
    void reap_finished_sessions();
    void close_late_handshakes();

    storage::Database& db_;
    ServerConfig config_;
    networking::TcpServer listener_;
    std::thread accept_thread_;
    std::atomic<bool> stopping_{false};

    mutable std::mutex mutex_;
    std::map<uint64_t, Session> sessions_;
    uint64_t next_session_{1};
};

} // namespace dibyt::server
