#include "server/server.hpp"

#include <algorithm>
#include <random>
#include <vector>

#include "common/logger.hpp"
#include "common/networking/http_client.hpp"
#include "common/security/auth.hpp"

namespace dibyt::server {

using core::ErrorCode;
using observability::LogLevel;
using protocol::Frame;
using protocol::MessageType;

namespace {

void log(LogLevel level, std::string_view event, std::string_view message,
         std::string_view session = "") {
    observability::StructuredLogger::instance().log_event(level, event, message, session);
}

std::string random_session_id() {
    std::random_device rd;
    std::string id = "ses_";
    constexpr std::string_view kHex = "0123456789abcdef";
    for (int i = 0; i < 32; ++i) {
        id.push_back(kHex[rd() & 0xFu]);
    }
    return id;
}

// Client-supplied text is logged only after stripping control characters.
std::string printable(std::string_view text) {
    std::string out;
    for (char c : text.substr(0, 64)) {
        out.push_back(c >= 0x20 && c < 0x7f ? c : '?');
    }
    return out;
}

// Best effort: tell the peer why the session ends. Failure to send is ignored
// because the connection is being closed anyway.
void send_error(networking::TcpConnection& conn, uint32_t request_id, ErrorCode code,
                std::string_view message) {
    (void)conn.send_frame(protocol::make_error(request_id, code, message));
}

} // namespace

DataPlaneServer::DataPlaneServer(storage::Database& db, ServerConfig config)
    : db_(db), config_(std::move(config)) {}

DataPlaneServer::~DataPlaneServer() {
    stop();
}

ErrorCode DataPlaneServer::start() {
    if (!config_.authenticate || config_.max_connections == 0) {
        return ErrorCode::kInvalidArgument; // fail closed: no auth hook, no server
    }
    // Fail closed: never serve a reachable address without encryption.
    if (networking::data_plane_tls_supported() ? !config_.tls
                                               : !networking::is_loopback_host(config_.bind_address)) {
        log(LogLevel::kError, "server.start_failed",
            networking::data_plane_tls_supported() ? "no TLS identity configured"
                                                   : "this build has no TLS: bind to 127.0.0.1");
        return ErrorCode::kInvalidArgument;
    }
    stopping_ = false;
    if (auto err = listener_.start(config_.bind_address, config_.port, config_.max_connections);
        err != ErrorCode::kOk) {
        return err;
    }
    accept_thread_ = std::thread(&DataPlaneServer::accept_loop, this);
    log(LogLevel::kInfo, "server.started",
        config_.bind_address + ":" + std::to_string(listener_.bound_port()));
    return ErrorCode::kOk;
}

void DataPlaneServer::stop() noexcept {
    if (stopping_.exchange(true) || !listener_.is_running()) {
        return;
    }
    if (accept_thread_.joinable()) {
        accept_thread_.join(); // accept loop polls stopping_ every 100 ms
    }
    listener_.stop();

    std::vector<std::thread> threads;
    {
        std::lock_guard lock(mutex_);
        for (auto& [id, session] : sessions_) {
            networking::shutdown_socket(session.handle); // unblocks recv()
            threads.push_back(std::move(session.thread));
        }
        sessions_.clear();
    }
    for (auto& t : threads) {
        if (t.joinable()) {
            t.join();
        }
    }
    log(LogLevel::kInfo, "server.stopped", "all sessions closed");
}

size_t DataPlaneServer::active_sessions() const {
    std::lock_guard lock(mutex_);
    size_t active = 0;
    for (const auto& [id, session] : sessions_) {
        active += session.done ? 0 : 1;
    }
    return active;
}

void DataPlaneServer::reap_finished_sessions() {
    std::vector<std::thread> finished;
    {
        std::lock_guard lock(mutex_);
        for (auto it = sessions_.begin(); it != sessions_.end();) {
            if (it->second.done) {
                finished.push_back(std::move(it->second.thread));
                it = sessions_.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto& t : finished) {
        t.join();
    }
}

// Socket timeouts apply to each read, so a peer that sends a byte now and then would
// keep its connection slot without ever signing in.
void DataPlaneServer::close_late_handshakes() {
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard lock(mutex_);
    for (const auto& [id, session] : sessions_) {
        if (!session.done && !session.handshake_received && now > session.handshake_deadline) {
            networking::shutdown_socket(session.handle); // unblocks the session's recv()
        }
    }
}

void DataPlaneServer::accept_loop() {
    while (!stopping_) {
        reap_finished_sessions();
        close_late_handshakes();

        networking::TcpConnection conn;
        if (listener_.accept_connection(std::chrono::milliseconds(100), conn) != ErrorCode::kOk) {
            continue; // timeout: re-check stopping_
        }

        std::lock_guard lock(mutex_);
        size_t active = 0;
        for (const auto& [id, session] : sessions_) {
            active += session.done ? 0 : 1;
        }
        if (active >= config_.max_connections) {
            if (!config_.tls) {
                send_error(conn, 0, ErrorCode::kRateLimited, "server busy"); // with TLS: just close
            }
            log(LogLevel::kWarn, "session.rejected", "connection limit reached");
            continue; // conn closes here
        }
        const uint64_t id = next_session_++;
        Session& session = sessions_[id];
        session.handle = conn.native_handle();
        session.handshake_deadline = std::chrono::steady_clock::now() + config_.handshake_timeout;
        session.thread = std::thread(&DataPlaneServer::run_session, this, id, std::move(conn));
    }
}

void DataPlaneServer::run_session(uint64_t id, networking::TcpConnection conn) {
    std::string session_id;
    std::string scope;
    uint32_t handshake_request_id = 0;
    if (handshake(id, conn, session_id, handshake_request_id, scope)) {
        serve(conn, session_id, handshake_request_id, scope);
        log(LogLevel::kInfo, "session.closed", "", session_id);
    }
    {
        // Deregister before the descriptor closes so stop() never touches a reused fd.
        std::lock_guard lock(mutex_);
        auto it = sessions_.find(id);
        if (it != sessions_.end()) {
            it->second.handle = kInvalidSocketHandle;
            it->second.done = true;
        }
    }
    conn.close();
}

bool DataPlaneServer::handshake(uint64_t id, networking::TcpConnection& conn, std::string& out_session_id,
                                uint32_t& out_request_id, std::string& out_scope) {
    networking::SocketConfig socket_config;
    socket_config.timeout = config_.handshake_timeout;
    (void)conn.configure_options(socket_config);
    if (config_.tls && conn.start_tls_server(*config_.tls) != ErrorCode::kOk) {
        log(LogLevel::kWarn, "handshake.failed", "TLS handshake failed");
        return false;
    }

    Frame frame;
    auto err = conn.recv_frame(frame, kMaxHandshakeBytes);
    if (err != ErrorCode::kOk) {
        if (err != ErrorCode::kNetworkError) {
            send_error(conn, 0, err, "malformed handshake frame");
        }
        log(LogLevel::kWarn, "handshake.failed", core::error_code_to_string(err));
        return false;
    }
    {
        std::lock_guard lock(mutex_);
        if (auto it = sessions_.find(id); it != sessions_.end()) {
            it->second.handshake_received = true; // checking a grant below may take longer
        }
    }
    const uint32_t request_id = frame.header.request_id;
    if (frame.header.msg_type != MessageType::kHandshakeReq) {
        send_error(conn, request_id, ErrorCode::kProtocolViolation, "expected HANDSHAKE_REQ");
        log(LogLevel::kWarn, "handshake.failed", "first frame was not a handshake");
        return false;
    }

    protocol::HandshakeRequest req;
    if (protocol::decode(frame.payload, req) != ErrorCode::kOk) {
        send_error(conn, request_id, ErrorCode::kProtocolViolation, "malformed handshake payload");
        log(LogLevel::kWarn, "handshake.failed", "malformed payload");
        return false;
    }
    if (req.min_version > protocol::kProtocolVersion1 || req.max_version < protocol::kProtocolVersion1) {
        send_error(conn, request_id, ErrorCode::kProtocolViolation, "no common protocol version");
        log(LogLevel::kWarn, "handshake.failed", "unsupported protocol version");
        return false;
    }
    out_scope.clear();
    const bool allowed = config_.authenticate(req.token) ||
                         (config_.authorize_grant && config_.authorize_grant(req.token, out_scope) &&
                          !out_scope.empty());
    if (!allowed) {
        send_error(conn, request_id, ErrorCode::kUnauthorized, "invalid access token");
        log(LogLevel::kWarn, "handshake.unauthorized", "client=" + printable(req.client_name));
        return false;
    }

    out_session_id = random_session_id();
    protocol::HandshakeResponse resp;
    resp.version = protocol::kProtocolVersion1;
    resp.session_id = out_session_id;
    resp.max_request_bytes = kMaxRequestBytes;
    resp.idle_timeout_ms = static_cast<uint32_t>(config_.idle_timeout.count());
    if (conn.send_frame(protocol::make_frame(MessageType::kHandshakeResp, request_id,
                                             protocol::encode(resp))) != ErrorCode::kOk) {
        return false;
    }
    log(LogLevel::kInfo, "session.opened", "client=" + printable(req.client_name), out_session_id);
    out_request_id = request_id;
    return true;
}

void DataPlaneServer::serve(networking::TcpConnection& conn, const std::string& session_id,
                            uint32_t last_request_id, const std::string& scope) {
    networking::SocketConfig socket_config;
    socket_config.timeout = config_.idle_timeout;
    (void)conn.configure_options(socket_config);

    SourceFile source;
    while (!stopping_) {
        Frame frame;
        const auto err = conn.recv_frame(frame, kMaxRequestBytes);
        if (err == ErrorCode::kNetworkError) {
            return; // disconnect, idle timeout, or shutdown
        }
        if (err != ErrorCode::kOk) {
            send_error(conn, 0, err, "malformed frame");
            log(LogLevel::kWarn, "session.protocol_error", core::error_code_to_string(err), session_id);
            return;
        }

        const uint32_t request_id = frame.header.request_id;
        if (request_id <= last_request_id) {
            send_error(conn, request_id, ErrorCode::kProtocolViolation, "request ids must increase");
            return;
        }
        last_request_id = request_id;

        Frame response;
        switch (frame.header.msg_type) {
            case MessageType::kHeartbeat:
                response = protocol::make_frame(MessageType::kHeartbeat, request_id, {});
                break;
            case MessageType::kManifestReq:
                response = manifest_response(frame, scope);
                break;
            case MessageType::kChunkReq:
                response = chunk_response(frame, source, scope);
                break;
            case MessageType::kErrorAbort:
                return; // peer is closing
            default:
                send_error(conn, request_id, ErrorCode::kProtocolViolation,
                           "message type not supported in this state");
                return;
        }
        if (conn.send_frame(response) != ErrorCode::kOk) {
            return;
        }
    }
}

Frame DataPlaneServer::manifest_response(const Frame& request, const std::string& scope) {
    const uint32_t request_id = request.header.request_id;
    protocol::ManifestRequest req;
    if (protocol::decode(request.payload, req) != ErrorCode::kOk) {
        return protocol::make_error(request_id, ErrorCode::kInvalidArgument, "malformed manifest request");
    }

    storage::CollectionRecord collection;
    storage::ManifestRecord manifest;
    std::vector<storage::ManifestFileRecord> files;
    // A grant session sees only its collection; any other ID reads as "not found".
    auto err = !scope.empty() && req.collection_id != scope
                   ? ErrorCode::kNotFound
                   : db_.get_collection(core::CollectionId(req.collection_id), collection);
    if (err == ErrorCode::kOk) {
        err = db_.get_latest_manifest(collection.id, manifest);
    }
    if (err == ErrorCode::kOk) {
        err = db_.list_manifest_files(manifest.id, files);
    }
    if (err == ErrorCode::kNotFound) {
        return protocol::make_error(request_id, ErrorCode::kNotFound, "collection not found");
    }
    if (err != ErrorCode::kOk) {
        return protocol::make_error(request_id, ErrorCode::kStorageError, "storage error");
    }

    protocol::ManifestResponse resp;
    resp.collection_id = collection.id.value();
    resp.manifest_id = manifest.id;
    resp.name = collection.name;
    resp.version = manifest.version;
    resp.total_size_bytes = manifest.total_size_bytes;
    for (const auto& f : files) {
        resp.files.push_back({f.file_id.value(), f.relative_path, f.size_bytes, f.sha256});
    }
    auto payload = protocol::encode(resp);
    if (payload.size() > protocol::kMaxPayloadSizeBytes) {
        return protocol::make_error(request_id, ErrorCode::kInvalidArgument,
                                    "manifest exceeds the 16 MiB frame limit");
    }
    return protocol::make_frame(MessageType::kManifestResp, request_id, std::move(payload));
}

ErrorCode DataPlaneServer::open_source(const protocol::ChunkRequest& request, SourceFile& out,
                                      const std::string& scope) {
    storage::ManifestFileRecord file;
    storage::ManifestRecord manifest;
    storage::CollectionRecord collection;
    auto err = db_.get_manifest_file(request.manifest_id, request.relative_path, file);
    if (err == ErrorCode::kOk) {
        err = db_.get_manifest(request.manifest_id, manifest);
    }
    if (err == ErrorCode::kOk && !scope.empty() && manifest.collection_id.value() != scope) {
        err = ErrorCode::kNotFound;
    }
    if (err == ErrorCode::kOk) {
        err = db_.get_collection(manifest.collection_id, collection);
    }
    if (err != ErrorCode::kOk) {
        return err == ErrorCode::kNotFound ? ErrorCode::kNotFound : ErrorCode::kStorageError;
    }

    // The path comes from the manifest row, and must still resolve inside the
    // published folder (a symlink added later cannot point elsewhere).
    std::filesystem::path path;
    if (security::FilesystemJail(collection.root_path).resolve_safe_path(file.relative_path, path) !=
        ErrorCode::kOk) {
        return ErrorCode::kSecurityViolation;
    }

    std::ifstream in(path, std::ios::binary);
    std::error_code ec;
    if (!in.is_open() || !std::filesystem::is_regular_file(path, ec)) {
        return ErrorCode::kSourceMutated;
    }
    const auto modified = std::filesystem::last_write_time(path, ec);
    const auto size = ec ? 0 : std::filesystem::file_size(path, ec);
    if (ec || size != file.size_bytes) {
        return ErrorCode::kSourceMutated;
    }

    out.manifest_id = request.manifest_id;
    out.relative_path = request.relative_path;
    out.expected_sha256 = file.sha256;
    out.path = std::move(path);
    out.size = size;
    out.modified = modified;
    out.in = std::move(in);
    return ErrorCode::kOk;
}

Frame DataPlaneServer::chunk_response(const Frame& request, SourceFile& source, const std::string& scope) {
    const uint32_t request_id = request.header.request_id;
    protocol::ChunkRequest req;
    if (protocol::decode(request.payload, req) != ErrorCode::kOk) {
        return protocol::make_error(request_id, ErrorCode::kInvalidArgument, "malformed chunk request");
    }

    if (!source.in.is_open() || source.manifest_id != req.manifest_id ||
        source.relative_path != req.relative_path) {
        source = SourceFile{};
        switch (open_source(req, source, scope)) {
            case ErrorCode::kOk:
                break;
            case ErrorCode::kNotFound:
                return protocol::make_error(request_id, ErrorCode::kNotFound, "file is not in this manifest");
            case ErrorCode::kSecurityViolation:
                return protocol::make_error(request_id, ErrorCode::kSecurityViolation,
                                            "file resolves outside the published folder");
            case ErrorCode::kSourceMutated:
                return protocol::make_error(request_id, ErrorCode::kSourceMutated,
                                            "file changed since it was published");
            default:
                return protocol::make_error(request_id, ErrorCode::kStorageError, "storage error");
        }
    }

    if (req.offset > source.size) {
        return protocol::make_error(request_id, ErrorCode::kInvalidArgument, "offset is past the end of the file");
    }
    std::error_code size_ec;
    std::error_code time_ec;
    const bool unchanged = std::filesystem::file_size(source.path, size_ec) == source.size &&
                           std::filesystem::last_write_time(source.path, time_ec) == source.modified &&
                           !size_ec && !time_ec;
    if (!unchanged) {
        source = SourceFile{};
        return protocol::make_error(request_id, ErrorCode::kSourceMutated, "file changed since it was published");
    }

    protocol::DataChunk chunk;
    chunk.offset = req.offset;
    const auto length = static_cast<size_t>(std::min<uint64_t>(req.length, source.size - req.offset));
    chunk.data.resize(length);
    source.in.clear();
    source.in.seekg(static_cast<std::streamoff>(req.offset));
    source.in.read(reinterpret_cast<char*>(chunk.data.data()), static_cast<std::streamsize>(length));
    if (source.in.gcount() != static_cast<std::streamsize>(length)) {
        source = SourceFile{};
        return protocol::make_error(request_id, ErrorCode::kSourceMutated, "file is shorter than published");
    }

    if (source.hashing && req.offset == source.hashed_up_to) {
        source.hash.update(chunk.data);
        source.hashed_up_to += length;
        if (source.hashed_up_to == source.size) {
            source.hashing = false;
            if (source.hash.final_hex() != source.expected_sha256) {
                source = SourceFile{};
                return protocol::make_error(request_id, ErrorCode::kSourceMutated,
                                            "file changed since it was published");
            }
        }
    } else {
        source.hashing = false;
    }
    return protocol::make_frame(MessageType::kDataChunk, request_id, protocol::encode(chunk));
}

} // namespace dibyt::server
