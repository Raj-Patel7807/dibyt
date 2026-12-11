#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

#include "dibyt/core/error.hpp"
#include "dibyt/networking/tcp.hpp"
#include "dibyt/protocol/messages.hpp"
#include "dibyt/storage/database.hpp"

namespace dibyt::server {

// Frame size limits enforced before any payload allocation.
inline constexpr uint32_t kMaxHandshakeBytes = 4096;
inline constexpr uint32_t kMaxRequestBytes = 65536;

struct ServerConfig {
    std::string bind_address{"127.0.0.1"}; // loopback unless explicitly overridden
    uint16_t port{9080};                   // 0 = pick a free port (tests)
    uint32_t max_connections{16};
    std::chrono::milliseconds handshake_timeout{5000};
    std::chrono::milliseconds idle_timeout{30000};
    // Returns true for a valid access token. Required; the token is never logged.
    std::function<bool(std::string_view token)> authenticate;
};

// Data-plane TCP server: accepts bounded concurrent sessions, performs the DFP/1
// handshake and serves collection manifests from local storage.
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
        bool done{false};
    };

    void accept_loop();
    void run_session(uint64_t id, networking::TcpConnection conn);
    // On success, out_request_id is the handshake's id; later ids must exceed it.
    [[nodiscard]] bool handshake(networking::TcpConnection& conn, std::string& out_session_id,
                                 uint32_t& out_request_id);
    void serve(networking::TcpConnection& conn, const std::string& session_id,
               uint32_t last_request_id);
    [[nodiscard]] protocol::Frame manifest_response(const protocol::Frame& request);
    void reap_finished_sessions();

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
