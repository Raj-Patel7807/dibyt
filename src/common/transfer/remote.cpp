#include "common/transfer/remote.hpp"

#include <algorithm>
#include <cstring>
#include <set>

#include "common/networking/http_client.hpp"
#include "common/networking/tls.hpp"
#include "common/security/auth.hpp"
#include "common/transfer/staging.hpp"

namespace dibyt::transfer {

using core::ErrorCode;
using protocol::Frame;
using protocol::MessageType;

namespace {

constexpr uint32_t kMaxHandshakeResponseBytes = 4096;
// DATA_CHUNK payload: u64 offset + u32 length + body.
constexpr uint32_t kMaxChunkResponseBytes = protocol::kMaxChunkBytes + 12;

bool is_lower_hex(std::string_view s) {
    return s.size() == 64 && std::all_of(s.begin(), s.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

std::string ascii_lower(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(), [](char c) {
        return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    });
    return out;
}

bool is_safe_path(const std::string& path) {
    std::string normalized;
    if (manifest::sanitize_relative_path(path, normalized) != ErrorCode::kOk || normalized != path) {
        return false; // not canonical: empty, absolute, "..", ".", or doubled separators
    }
    const bool bad_char = std::any_of(path.begin(), path.end(), [](char c) {
        return c == '\\' || c == ':' || (static_cast<unsigned char>(c) < 0x20) || c == 0x7f;
    });
    const auto first = std::string_view(path).substr(0, path.find('/'));
    return !bad_char && ascii_lower(first) != kStagingDirName;
}

} // namespace

ErrorCode RemoteSession::open(const RemoteEndpoint& endpoint) {
    close();
    next_request_id_ = 1;
    last_error_.clear();
    peer_fingerprint_.clear();
    const bool loopback = networking::is_loopback_host(endpoint.host);
    if (!networking::data_plane_tls_supported() && !loopback) {
        last_error_ = "this build has no TLS; only 127.0.0.1 can be reached";
        return ErrorCode::kSecurityViolation;
    }
    if (networking::data_plane_tls_supported() && endpoint.fingerprint.empty() && !loopback) {
        last_error_ = "the server's TLS fingerprint is unknown (pass --fingerprint)";
        return ErrorCode::kSecurityViolation;
    }
    if (auto err = networking::TcpConnection::connect_to(endpoint.host, endpoint.port,
                                                         endpoint.connect_timeout, conn_);
        err != ErrorCode::kOk) {
        return err;
    }
    networking::SocketConfig socket_config;
    socket_config.timeout = endpoint.io_timeout;
    if (auto err = conn_.configure_options(socket_config); err != ErrorCode::kOk) {
        close();
        return err;
    }
    if (networking::data_plane_tls_supported()) {
        static const auto client_tls = networking::TlsContext::client();
        if (!client_tls || conn_.start_tls_client(*client_tls, peer_fingerprint_) != ErrorCode::kOk) {
            last_error_ = "TLS handshake with the server failed";
            close();
            return ErrorCode::kNetworkError;
        }
        // The pin is public, but a constant-time check costs nothing.
        if (!endpoint.fingerprint.empty() &&
            !security::constant_time_equals(peer_fingerprint_, endpoint.fingerprint)) {
            last_error_ = "the server's TLS certificate does not match the expected fingerprint";
            close();
            return ErrorCode::kSecurityViolation;
        }
    }

    protocol::HandshakeRequest req;
    req.client_name = "dibyt-cli";
    req.token = endpoint.token;
    Frame frame;
    if (auto err = exchange(MessageType::kHandshakeReq, protocol::encode(req), MessageType::kHandshakeResp,
                            kMaxHandshakeResponseBytes, frame);
        err != ErrorCode::kOk) {
        close();
        return err;
    }
    protocol::HandshakeResponse resp;
    if (protocol::decode(frame.payload, resp) != ErrorCode::kOk || resp.version != protocol::kProtocolVersion1) {
        close();
        return ErrorCode::kProtocolViolation;
    }
    return ErrorCode::kOk;
}

ErrorCode RemoteSession::fetch_manifest(std::string_view collection_id, protocol::ManifestResponse& out) {
    protocol::ManifestRequest req;
    req.collection_id = std::string(collection_id);
    Frame frame;
    if (auto err = exchange(MessageType::kManifestReq, protocol::encode(req), MessageType::kManifestResp,
                            protocol::kMaxPayloadSizeBytes, frame);
        err != ErrorCode::kOk) {
        return err;
    }
    return protocol::decode(frame.payload, out);
}

ErrorCode RemoteSession::read_chunk(std::string_view manifest_id, std::string_view relative_path,
                                    uint64_t offset, std::span<uint8_t> out, size_t& out_read) {
    out_read = 0;
    if (out.empty() || out.size() > protocol::kMaxChunkBytes) {
        return ErrorCode::kInvalidArgument;
    }
    protocol::ChunkRequest req;
    req.manifest_id = std::string(manifest_id);
    req.relative_path = std::string(relative_path);
    req.offset = offset;
    req.length = static_cast<uint32_t>(out.size());
    Frame frame;
    if (auto err = exchange(MessageType::kChunkReq, protocol::encode(req), MessageType::kDataChunk,
                            kMaxChunkResponseBytes, frame);
        err != ErrorCode::kOk) {
        return err;
    }
    uint64_t got_offset = 0;
    std::span<const uint8_t> data;
    if (protocol::decode_chunk(frame.payload, got_offset, data) != ErrorCode::kOk ||
        got_offset != offset || data.size() > out.size()) {
        close();
        return ErrorCode::kProtocolViolation;
    }
    if (!data.empty()) {
        std::memcpy(out.data(), data.data(), data.size());
    }
    out_read = data.size();
    return ErrorCode::kOk;
}

ErrorCode RemoteSession::exchange(MessageType type, std::vector<uint8_t> payload, MessageType expected,
                                  uint32_t max_response, Frame& out) {
    if (!conn_.is_open()) {
        return ErrorCode::kNetworkError;
    }
    const uint32_t request_id = next_request_id_++;
    auto err = conn_.send_frame(protocol::make_frame(type, request_id, std::move(payload)));
    if (err == ErrorCode::kOk) {
        err = conn_.recv_frame(out, max_response);
    }
    if (err != ErrorCode::kOk) {
        close();
        return err;
    }

    if (out.header.msg_type == MessageType::kErrorAbort) {
        protocol::ErrorInfo info;
        const auto code = out.header.status_code;
        const bool known = code >= static_cast<uint16_t>(ErrorCode::kInvalidArgument) &&
                           code <= static_cast<uint16_t>(ErrorCode::kRateLimited);
        if (protocol::decode_error(out, info) != ErrorCode::kOk || !known) {
            close();
            return ErrorCode::kProtocolViolation;
        }
        last_error_ = info.message;
        return info.code;
    }
    if (out.header.msg_type != expected || out.header.request_id != request_id) {
        close();
        return ErrorCode::kProtocolViolation;
    }
    return ErrorCode::kOk;
}

ErrorCode validate_remote_manifest(const protocol::ManifestResponse& in, const ManifestLimits& limits,
                                   manifest::Manifest& out) {
    if (in.files.size() > limits.max_files) {
        return ErrorCode::kInvalidArgument;
    }

    std::set<std::string> folded; // lower-cased paths, to find duplicates and file/folder clashes
    uint64_t total = 0;
    for (const auto& f : in.files) {
        if (!is_safe_path(f.relative_path)) {
            return ErrorCode::kSecurityViolation;
        }
        if (!is_lower_hex(f.sha256) || f.size_bytes > limits.max_total_bytes - total) {
            return ErrorCode::kInvalidArgument;
        }
        total += f.size_bytes;
        if (!folded.insert(ascii_lower(f.relative_path)).second) {
            return ErrorCode::kSecurityViolation;
        }
    }
    for (const auto& path : folded) {
        const std::string as_folder = path + "/";
        const auto next = folded.lower_bound(as_folder);
        if (next != folded.end() && next->compare(0, as_folder.size(), as_folder) == 0) {
            return ErrorCode::kSecurityViolation;
        }
    }
    if (total != in.total_size_bytes) {
        return ErrorCode::kInvalidArgument;
    }

    out = manifest::Manifest{};
    out.collection_id = core::CollectionId(in.collection_id);
    out.collection_name = in.name;
    out.version = in.version;
    out.total_size_bytes = total;
    for (const auto& f : in.files) {
        manifest::FileEntry entry;
        entry.id = core::FileId(f.file_id);
        entry.relative_path = f.relative_path;
        entry.size_bytes = f.size_bytes;
        entry.sha256_hex = f.sha256;
        out.files.push_back(std::move(entry));
    }
    return ErrorCode::kOk;
}

} // namespace dibyt::transfer
