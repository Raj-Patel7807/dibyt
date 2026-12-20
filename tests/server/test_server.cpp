// Loopback integration tests for the DFP/1 data-plane server: handshake, manifest
// serving, adversarial input, limits, timeouts and shutdown.

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "common/networking/tcp.hpp"
#include "common/protocol/codec.hpp"
#include "common/protocol/messages.hpp"
#include "server/server.hpp"
#include "common/storage/database.hpp"
#include "common/transfer/remote.hpp"
#include "tls_test.hpp"

namespace fs = std::filesystem;
using namespace std::chrono_literals;
using dibyt::core::ErrorCode;
using dibyt::networking::TcpConnection;
using dibyt::protocol::Frame;
using dibyt::protocol::MessageType;
namespace proto = dibyt::protocol;

namespace {

const std::string kToken = "integration-test-token-0123456789";
const std::string kCollection = "col_01JTESTCOLLECTION000000000";

void check(bool condition, const char* what) {
    if (!condition) {
        std::cerr << "FAILED: " << what << "\n";
        std::abort();
    }
}

void seed(dibyt::storage::Database& db) {
    dibyt::storage::CollectionRecord col;
    col.id = dibyt::core::CollectionId(kCollection);
    col.name = "photos";
    col.root_path = "/srv/photos";
    col.total_size_bytes = 15;
    col.file_count = 2;
    col.created_at = 1;
    check(db.insert_collection(col) == ErrorCode::kOk, "insert collection");

    for (uint32_t version = 1; version <= 2; ++version) {
        dibyt::storage::ManifestRecord man;
        man.id = "man_v" + std::to_string(version);
        man.collection_id = col.id;
        man.version = version;
        man.total_size_bytes = version == 1 ? 10 : 15;
        man.file_count = version;
        man.created_at = version;
        std::vector<dibyt::storage::ManifestFileRecord> files;
        files.push_back({dibyt::core::FileId("f_a"), "a.txt", 10, std::string(64, 'a')});
        if (version == 2) {
            files.push_back({dibyt::core::FileId("f_b"), "dir/b.bin", 5, std::string(64, 'b')});
        }
        check(db.insert_manifest(man, files) == ErrorCode::kOk, "insert manifest");
    }
}

TcpConnection connect(uint16_t port) {
    TcpConnection conn;
    check(dibyt::test::connect_client("127.0.0.1", port, 2000ms, conn) == ErrorCode::kOk, "connect");
    return conn;
}

Frame handshake_frame(uint32_t request_id, const std::string& token, uint16_t min_v = 1,
                      uint16_t max_v = 1) {
    proto::HandshakeRequest req;
    req.min_version = min_v;
    req.max_version = max_v;
    req.client_name = "test-client";
    req.token = token;
    return proto::make_frame(MessageType::kHandshakeReq, request_id, proto::encode(req));
}

// Receives one frame and expects ERROR_ABORT carrying `code`.
void expect_error(TcpConnection& conn, ErrorCode code, const char* what) {
    Frame f;
    check(conn.recv_frame(f) == ErrorCode::kOk, what);
    check(f.header.msg_type == MessageType::kErrorAbort, what);
    proto::ErrorInfo info;
    check(proto::decode_error(f, info) == ErrorCode::kOk, what);
    if (info.code != code) {
        std::cerr << what << ": got " << info.wire_code << " (" << info.message << ")\n";
    }
    check(info.code == code, what);
}

// The server must have closed the connection: the next read ends with EOF.
void expect_closed(TcpConnection& conn, const char* what) {
    Frame f;
    check(conn.recv_frame(f) == ErrorCode::kNetworkError, what);
}

TcpConnection open_session(uint16_t port, std::string* session_id = nullptr) {
    TcpConnection conn = connect(port);
    check(conn.send_frame(handshake_frame(1, kToken)) == ErrorCode::kOk, "send handshake");
    Frame f;
    check(conn.recv_frame(f) == ErrorCode::kOk, "recv handshake response");
    check(f.header.msg_type == MessageType::kHandshakeResp, "handshake accepted");
    check(f.header.request_id == 1, "handshake response echoes request id");
    proto::HandshakeResponse resp;
    check(proto::decode(f.payload, resp) == ErrorCode::kOk, "decode handshake response");
    check(resp.version == 1, "negotiated version 1");
    check(resp.session_id.rfind("ses_", 0) == 0 && resp.session_id.size() == 36, "session id format");
    check(resp.max_request_bytes == dibyt::server::kMaxRequestBytes, "advertised request limit");
    if (session_id != nullptr) {
        *session_id = resp.session_id;
    }
    return conn;
}

Frame manifest_request(uint32_t request_id, const std::string& collection) {
    proto::ManifestRequest req{collection};
    return proto::make_frame(MessageType::kManifestReq, request_id, proto::encode(req));
}

bool wait_until(const std::function<bool()>& pred, std::chrono::milliseconds limit = 3000ms) {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(10ms);
    }
    return pred();
}

std::shared_ptr<dibyt::networking::TlsContext> g_tls;
std::atomic<int> g_auth_calls{0};

dibyt::server::ServerConfig base_config() {
    dibyt::server::ServerConfig cfg;
    cfg.tls = g_tls;
    cfg.port = 0;
    cfg.max_connections = 8;
    cfg.handshake_timeout = 2000ms;
    cfg.idle_timeout = 5000ms;
    cfg.authenticate = [](std::string_view token) {
        g_auth_calls.fetch_add(1);
        return token == kToken;
    };
    return cfg;
}

} // namespace

int main() {
    std::cout << "[TEST] Running data-plane server integration tests...\n";
    check(dibyt::networking::init_network_subsystem(), "network init");

    const fs::path dir = fs::temp_directory_path() / "dibyt_test_server";
    fs::remove_all(dir);
    fs::create_directories(dir);
    dibyt::storage::Database db;
    check(db.open(dir / "state.db") == ErrorCode::kOk, "open db");
    seed(db);
    g_tls = dibyt::test::server_tls(dir / "tls");
    check(g_tls != nullptr || !dibyt::networking::data_plane_tls_supported(), "TLS identity created");

    // Fail closed: no auth hook, no server.
    {
        auto cfg = base_config();
        cfg.authenticate = nullptr;
        dibyt::server::DataPlaneServer server(db, cfg);
        check(server.start() == ErrorCode::kInvalidArgument, "start without auth hook is refused");
    }

    // Fail closed: a TLS build never serves without a TLS identity; a build without TLS
    // never serves a reachable address.
    {
        auto cfg = base_config();
        cfg.tls = nullptr;
        cfg.bind_address = dibyt::networking::data_plane_tls_supported() ? "127.0.0.1" : "0.0.0.0";
        dibyt::server::DataPlaneServer server(db, cfg);
        check(server.start() == ErrorCode::kInvalidArgument, "start without encryption is refused");
    }

    dibyt::server::DataPlaneServer server(db, base_config());
    check(server.start() == ErrorCode::kOk, "server start");
    const uint16_t port = server.port();
    check(port != 0, "bound port");

    // 0. TLS: plain DFP/1 never reaches the token check, and a client refuses a server
    //    whose certificate does not match its pin before it sends the token.
    if (g_tls) {
        const int calls_before = g_auth_calls.load();
        TcpConnection plain;
        check(TcpConnection::connect_to("127.0.0.1", port, 2000ms, plain) == ErrorCode::kOk, "plain connect");
        check(plain.send_frame(handshake_frame(1, kToken)) == ErrorCode::kOk, "send plain handshake");
        expect_closed(plain, "plain DFP/1 is closed by a TLS server");
        check(g_auth_calls.load() == calls_before, "a plain-text token is never checked");

        dibyt::transfer::RemoteEndpoint endpoint;
        endpoint.port = port;
        endpoint.token = kToken;
        endpoint.fingerprint = std::string(64, 'a');
        dibyt::transfer::RemoteSession session;
        check(session.open(endpoint) == ErrorCode::kSecurityViolation, "wrong pin refused");
        check(g_auth_calls.load() == calls_before, "token not sent to an unpinned server");
        endpoint.fingerprint = g_tls->fingerprint();
        check(session.open(endpoint) == ErrorCode::kOk, "matching pin accepted");
        check(session.peer_fingerprint() == g_tls->fingerprint(), "peer fingerprint reported");
        session.close();

        endpoint.host = "192.0.2.1"; // TEST-NET: never contacted
        endpoint.fingerprint.clear();
        check(session.open(endpoint) == ErrorCode::kSecurityViolation, "no pin for a remote host: refused");

        std::shared_ptr<dibyt::networking::TlsContext> again;
        std::string error;
        check(dibyt::networking::TlsContext::load_or_create_server(dir / "tls", again, error) == ErrorCode::kOk &&
                  again->fingerprint() == g_tls->fingerprint(),
              "the identity is kept across restarts");
#if !defined(_WIN32)
        const auto perms = fs::status(dir / "tls" / "server.key").permissions();
        check((perms & (fs::perms::group_all | fs::perms::others_all)) == fs::perms::none,
              "the private key is owner-only");
#endif
    }

    // 1. Valid handshake, latest manifest, heartbeat, and not_found keeps the session.
    {
        TcpConnection conn = open_session(port);
        check(conn.send_frame(manifest_request(2, kCollection)) == ErrorCode::kOk, "send manifest req");
        Frame f;
        check(conn.recv_frame(f) == ErrorCode::kOk, "recv manifest");
        check(f.header.msg_type == MessageType::kManifestResp && f.header.request_id == 2, "manifest resp");
        proto::ManifestResponse m;
        check(proto::decode(f.payload, m) == ErrorCode::kOk, "decode manifest");
        check(m.collection_id == kCollection && m.manifest_id == "man_v2" && m.version == 2,
              "latest manifest version served");
        check(m.name == "photos" && m.total_size_bytes == 15 && m.files.size() == 2, "manifest body");
        check(m.files[1].relative_path == "dir/b.bin" && m.files[1].size_bytes == 5, "file entry");

        check(conn.send_frame(manifest_request(3, "col_01JUNKNOWN0000000000000000")) == ErrorCode::kOk,
              "send unknown manifest req");
        expect_error(conn, ErrorCode::kNotFound, "unknown collection is not_found");

        check(conn.send_frame(proto::make_frame(MessageType::kHeartbeat, 4, {})) == ErrorCode::kOk,
              "send heartbeat");
        check(conn.recv_frame(f) == ErrorCode::kOk, "recv heartbeat");
        check(f.header.msg_type == MessageType::kHeartbeat && f.header.request_id == 4, "heartbeat echo");
    }

    // 2. Bad magic before the handshake.
    {
        TcpConnection conn = connect(port);
        std::vector<uint8_t> wire;
        proto::encode_frame(handshake_frame(1, kToken), wire);
        wire[0] = static_cast<uint8_t>(wire[0] ^ 0xFFu);
        check(conn.send_all(wire) == ErrorCode::kOk, "send bad magic");
        expect_error(conn, ErrorCode::kProtocolViolation, "bad magic rejected");
        expect_closed(conn, "closed after bad magic");
    }

    // 3. Payload CRC mismatch.
    {
        TcpConnection conn = connect(port);
        std::vector<uint8_t> wire;
        proto::encode_frame(handshake_frame(1, kToken), wire);
        wire.back() = static_cast<uint8_t>(wire.back() ^ 0x01u);
        check(conn.send_all(wire) == ErrorCode::kOk, "send corrupt payload");
        expect_error(conn, ErrorCode::kIntegrityMismatch, "crc mismatch rejected");
        expect_closed(conn, "closed after crc mismatch");
    }

    // 4. Oversize payload declared before the handshake is rejected without reading it.
    {
        TcpConnection conn = connect(port);
        proto::FrameHeader hdr;
        hdr.msg_type = MessageType::kHandshakeReq;
        hdr.request_id = 1;
        hdr.payload_length = 1024 * 1024; // within 16 MiB, above the 4 KiB handshake cap
        uint8_t raw[proto::kHeaderSizeBytes];
        proto::encode_header(hdr, raw);
        check(conn.send_all(raw) == ErrorCode::kOk, "send oversize header");
        expect_error(conn, ErrorCode::kProtocolViolation, "oversize handshake rejected");
        expect_closed(conn, "closed after oversize handshake");
    }

    // 5. Wrong first message.
    {
        TcpConnection conn = connect(port);
        check(conn.send_frame(manifest_request(1, kCollection)) == ErrorCode::kOk, "send early request");
        expect_error(conn, ErrorCode::kProtocolViolation, "request before handshake rejected");
        expect_closed(conn, "closed after early request");
    }

    // 6. Wrong token.
    {
        TcpConnection conn = connect(port);
        check(conn.send_frame(handshake_frame(1, "wrong-token-wrong-token")) == ErrorCode::kOk,
              "send bad token");
        expect_error(conn, ErrorCode::kUnauthorized, "bad token rejected");
        expect_closed(conn, "closed after bad token");
    }

    // 7. No common protocol version.
    {
        TcpConnection conn = connect(port);
        check(conn.send_frame(handshake_frame(1, kToken, 2, 3)) == ErrorCode::kOk, "send v2-only");
        expect_error(conn, ErrorCode::kProtocolViolation, "unsupported version rejected");
        expect_closed(conn, "closed after version mismatch");
    }

    // 8. Request ids must strictly increase.
    {
        TcpConnection conn = open_session(port);
        check(conn.send_frame(proto::make_frame(MessageType::kHeartbeat, 1, {})) == ErrorCode::kOk,
              "send reused id");
        expect_error(conn, ErrorCode::kProtocolViolation, "reused request id rejected");
        expect_closed(conn, "closed after reused id");
    }

    // 9. Malformed manifest payload inside a session.
    {
        TcpConnection conn = open_session(port);
        check(conn.send_frame(proto::make_frame(MessageType::kManifestReq, 2, {0, 0})) == ErrorCode::kOk,
              "send truncated manifest req");
        expect_error(conn, ErrorCode::kInvalidArgument, "truncated manifest request rejected");
    }

    // 10. Message types the server does not serve close the session.
    {
        TcpConnection conn = open_session(port);
        check(conn.send_frame(proto::make_frame(MessageType::kDataChunk, 2, {1, 2, 3})) == ErrorCode::kOk,
              "send data chunk");
        expect_error(conn, ErrorCode::kProtocolViolation, "unsupported message rejected");
        expect_closed(conn, "closed after unsupported message");
    }

    // 11. Disconnect mid-frame: the server survives and frees the session.
    {
        {
            TcpConnection conn = connect(port);
            const std::vector<uint8_t> partial{0x44, 0x42, 0x59, 0x54, 0x00, 0x01, 0x00};
            check(conn.send_all(partial) == ErrorCode::kOk, "send partial header");
        } // closed here
        {
            TcpConnection conn = open_session(port);
            std::vector<uint8_t> wire;
            proto::encode_frame(manifest_request(2, kCollection), wire);
            wire.resize(wire.size() - 3);
            check(conn.send_all(wire) == ErrorCode::kOk, "send partial payload");
        }
        check(wait_until([&] { return server.active_sessions() == 0; }), "sessions freed after disconnects");
        TcpConnection conn = open_session(port);
        check(conn.send_frame(proto::make_frame(MessageType::kHeartbeat, 2, {})) == ErrorCode::kOk,
              "heartbeat after disconnects");
        Frame f;
        check(conn.recv_frame(f) == ErrorCode::kOk && f.header.msg_type == MessageType::kHeartbeat,
              "server still serving");
    }

    // 12. Concurrent clients all get the manifest.
    {
        constexpr int kClients = 6;
        std::atomic<int> ok{0};
        std::vector<std::thread> clients;
        for (int i = 0; i < kClients; ++i) {
            clients.emplace_back([&] {
                TcpConnection conn = open_session(port);
                for (uint32_t id = 2; id < 12; ++id) {
                    if (conn.send_frame(manifest_request(id, kCollection)) != ErrorCode::kOk) {
                        return;
                    }
                    Frame f;
                    if (conn.recv_frame(f) != ErrorCode::kOk ||
                        f.header.msg_type != MessageType::kManifestResp || f.header.request_id != id) {
                        return;
                    }
                }
                ok.fetch_add(1);
            });
        }
        for (auto& t : clients) {
            t.join();
        }
        check(ok.load() == kClients, "all concurrent clients served");
    }

    check(wait_until([&] { return server.active_sessions() == 0; }), "sessions drained");
    server.stop();
    server.stop(); // idempotent

    // 13. Connection limit: the extra client is told rate_limited.
    {
        auto cfg = base_config();
        cfg.max_connections = 2;
        dibyt::server::DataPlaneServer limited(db, cfg);
        check(limited.start() == ErrorCode::kOk, "limited server start");
        TcpConnection a = open_session(limited.port());
        TcpConnection b = open_session(limited.port());
        if (g_tls) {
            TcpConnection c;
            check(dibyt::test::connect_client("127.0.0.1", limited.port(), 2000ms, c) != ErrorCode::kOk,
                  "connection over limit closed before TLS");
        } else {
            TcpConnection c = connect(limited.port());
            expect_error(c, ErrorCode::kRateLimited, "connection over limit rejected");
            expect_closed(c, "closed over limit");
        }
        a.close();
        check(wait_until([&] { return limited.active_sessions() == 1; }), "slot released");
        TcpConnection d = open_session(limited.port());
        limited.stop();
    }

    // 14. Handshake and idle timeouts close silent peers.
    {
        auto cfg = base_config();
        cfg.handshake_timeout = 300ms;
        cfg.idle_timeout = 300ms;
        dibyt::server::DataPlaneServer timed(db, cfg);
        check(timed.start() == ErrorCode::kOk, "timed server start");

        const auto t0 = std::chrono::steady_clock::now();
        TcpConnection silent = connect(timed.port());
        expect_closed(silent, "silent client closed by handshake timeout");
        TcpConnection raw; // never starts TLS either
        check(TcpConnection::connect_to("127.0.0.1", timed.port(), 2000ms, raw) == ErrorCode::kOk, "raw connect");
        expect_closed(raw, "client silent before TLS closed by handshake timeout");
        check(std::chrono::steady_clock::now() - t0 < 3000ms, "handshake timeout is prompt");

        // The limit covers the whole handshake: one byte at a time does not extend it.
        TcpConnection slow;
        check(TcpConnection::connect_to("127.0.0.1", timed.port(), 2000ms, slow) == ErrorCode::kOk, "slow connect");
        const std::vector<uint8_t> tls_record_start{0x16, 0x03, 0x01, 0x40, 0x00};
        (void)slow.send_all(tls_record_start);
        check(wait_until([&] { return timed.active_sessions() == 1; }), "slow session started");
        const auto t2 = std::chrono::steady_clock::now();
        while (timed.active_sessions() > 0 && std::chrono::steady_clock::now() - t2 < 3000ms) {
            (void)slow.send_all(std::span(tls_record_start).last(1));
            std::this_thread::sleep_for(50ms);
        }
        check(timed.active_sessions() == 0, "slow client closed by handshake timeout");

        TcpConnection idle = open_session(timed.port());
        const auto t1 = std::chrono::steady_clock::now();
        expect_closed(idle, "idle session closed");
        check(std::chrono::steady_clock::now() - t1 < 3000ms, "idle timeout is prompt");
        timed.stop();
    }

    // 15. Graceful shutdown with active sessions: stop() returns promptly and peers see EOF.
    {
        dibyt::server::DataPlaneServer busy(db, base_config());
        check(busy.start() == ErrorCode::kOk, "busy server start");
        std::vector<TcpConnection> sessions;
        for (int i = 0; i < 3; ++i) {
            sessions.push_back(open_session(busy.port()));
        }
        check(wait_until([&] { return busy.active_sessions() == 3; }), "three active sessions");
        const auto t0 = std::chrono::steady_clock::now();
        busy.stop();
        check(std::chrono::steady_clock::now() - t0 < 2000ms, "stop is prompt with active sessions");
        check(busy.active_sessions() == 0, "no sessions after stop");
        for (auto& s : sessions) {
            expect_closed(s, "peer sees close after stop");
        }
        TcpConnection after;
        check(TcpConnection::connect_to("127.0.0.1", busy.port(), 500ms, after) != ErrorCode::kOk,
              "no longer accepting");
    }

    db.close();
    fs::remove_all(dir);
    dibyt::networking::shutdown_network_subsystem();
    std::cout << "[SMOKE_TEST_PASSED] Data-plane server integration tests passed.\n";
    return 0;
}
