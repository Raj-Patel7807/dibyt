#include "common/protocol/messages.hpp"

#include "common/contracts.hpp"

namespace dibyt::protocol {

using core::ErrorCode;

void PayloadWriter::u16(uint16_t v) {
    buf_.push_back(static_cast<uint8_t>(v >> 8));
    buf_.push_back(static_cast<uint8_t>(v));
}

void PayloadWriter::u32(uint32_t v) {
    for (int shift = 24; shift >= 0; shift -= 8) {
        buf_.push_back(static_cast<uint8_t>(v >> shift));
    }
}

void PayloadWriter::u64(uint64_t v) {
    for (int shift = 56; shift >= 0; shift -= 8) {
        buf_.push_back(static_cast<uint8_t>(v >> shift));
    }
}

void PayloadWriter::str(std::string_view s) {
    u32(static_cast<uint32_t>(s.size()));
    buf_.insert(buf_.end(), s.begin(), s.end());
}

bool PayloadReader::take(size_t n, const uint8_t*& out) {
    if (n > data_.size() - pos_) {
        return false;
    }
    out = data_.data() + pos_;
    pos_ += n;
    return true;
}

bool PayloadReader::u16(uint16_t& out) {
    const uint8_t* p = nullptr;
    if (!take(2, p)) {
        return false;
    }
    out = static_cast<uint16_t>((p[0] << 8) | p[1]);
    return true;
}

bool PayloadReader::u32(uint32_t& out) {
    const uint8_t* p = nullptr;
    if (!take(4, p)) {
        return false;
    }
    out = 0;
    for (int i = 0; i < 4; ++i) {
        out = (out << 8) | p[i];
    }
    return true;
}

bool PayloadReader::u64(uint64_t& out) {
    const uint8_t* p = nullptr;
    if (!take(8, p)) {
        return false;
    }
    out = 0;
    for (int i = 0; i < 8; ++i) {
        out = (out << 8) | p[i];
    }
    return true;
}

bool PayloadReader::str(std::string& out, size_t max_bytes) {
    uint32_t len = 0;
    const uint8_t* p = nullptr;
    if (!u32(len) || len > max_bytes || !take(len, p)) {
        return false;
    }
    out.assign(reinterpret_cast<const char*>(p), len);
    return true;
}

bool PayloadReader::bytes(std::span<const uint8_t>& out, size_t max_bytes) {
    uint32_t len = 0;
    const uint8_t* p = nullptr;
    if (!u32(len) || len > max_bytes || !take(len, p)) {
        return false;
    }
    out = std::span<const uint8_t>(p, len);
    return true;
}

// ---- Encoders ------------------------------------------------------------------

std::vector<uint8_t> encode(const HandshakeRequest& msg) {
    PayloadWriter w;
    w.u16(msg.min_version);
    w.u16(msg.max_version);
    w.str(msg.client_name);
    w.str(msg.token);
    return w.take();
}

std::vector<uint8_t> encode(const HandshakeResponse& msg) {
    PayloadWriter w;
    w.u16(msg.version);
    w.str(msg.session_id);
    w.u32(msg.max_request_bytes);
    w.u32(msg.idle_timeout_ms);
    return w.take();
}

std::vector<uint8_t> encode(const ManifestRequest& msg) {
    PayloadWriter w;
    w.str(msg.collection_id);
    return w.take();
}

std::vector<uint8_t> encode(const ManifestResponse& msg) {
    PayloadWriter w;
    w.str(msg.collection_id);
    w.str(msg.manifest_id);
    w.str(msg.name);
    w.u32(msg.version);
    w.u64(msg.total_size_bytes);
    w.u32(static_cast<uint32_t>(msg.files.size()));
    for (const auto& f : msg.files) {
        w.str(f.file_id);
        w.str(f.relative_path);
        w.u64(f.size_bytes);
        w.str(f.sha256);
    }
    return w.take();
}

std::vector<uint8_t> encode(const ChunkRequest& msg) {
    PayloadWriter w;
    w.str(msg.manifest_id);
    w.str(msg.relative_path);
    w.u64(msg.offset);
    w.u32(msg.length);
    return w.take();
}

std::vector<uint8_t> encode(const DataChunk& msg) {
    PayloadWriter w;
    w.u64(msg.offset);
    w.str(std::string_view(reinterpret_cast<const char*>(msg.data.data()), msg.data.size()));
    return w.take();
}

// ---- Decoders ------------------------------------------------------------------

namespace {

ErrorCode finish(bool ok, const PayloadReader& r) {
    return ok && r.at_end() ? ErrorCode::kOk : ErrorCode::kProtocolViolation;
}

} // namespace

ErrorCode decode(std::span<const uint8_t> payload, HandshakeRequest& out) {
    PayloadReader r(payload);
    const bool ok = r.u16(out.min_version) && r.u16(out.max_version) &&
                    r.str(out.client_name, kMaxNameBytes) && r.str(out.token, kMaxTokenBytes);
    return finish(ok && out.min_version <= out.max_version, r);
}

ErrorCode decode(std::span<const uint8_t> payload, HandshakeResponse& out) {
    PayloadReader r(payload);
    const bool ok = r.u16(out.version) && r.str(out.session_id, kMaxIdBytes) &&
                    r.u32(out.max_request_bytes) && r.u32(out.idle_timeout_ms);
    return finish(ok, r);
}

ErrorCode decode(std::span<const uint8_t> payload, ManifestRequest& out) {
    PayloadReader r(payload);
    const bool ok = r.str(out.collection_id, kMaxIdBytes) && !out.collection_id.empty();
    return finish(ok, r);
}

ErrorCode decode(std::span<const uint8_t> payload, ManifestResponse& out) {
    PayloadReader r(payload);
    uint32_t count = 0;
    bool ok = r.str(out.collection_id, kMaxIdBytes) && r.str(out.manifest_id, kMaxIdBytes) &&
              r.str(out.name, kMaxNameBytes) && r.u32(out.version) &&
              r.u64(out.total_size_bytes) && r.u32(count);
    out.files.clear();
    // No reserve(count): count is untrusted; each entry must actually be present.
    for (uint32_t i = 0; ok && i < count; ++i) {
        ManifestFileEntry f;
        ok = r.str(f.file_id, kMaxIdBytes) && r.str(f.relative_path, kMaxPathBytes) &&
             r.u64(f.size_bytes) && r.str(f.sha256, 64) && f.sha256.size() == 64;
        if (ok) {
            out.files.push_back(std::move(f));
        }
    }
    return finish(ok, r);
}

ErrorCode decode(std::span<const uint8_t> payload, ChunkRequest& out) {
    PayloadReader r(payload);
    const bool ok = r.str(out.manifest_id, kMaxIdBytes) && r.str(out.relative_path, kMaxPathBytes) &&
                    r.u64(out.offset) && r.u32(out.length) && !out.manifest_id.empty() &&
                    !out.relative_path.empty() && out.length > 0 && out.length <= kMaxChunkBytes;
    return finish(ok, r);
}

ErrorCode decode_chunk(std::span<const uint8_t> payload, uint64_t& out_offset,
                       std::span<const uint8_t>& out_data) {
    PayloadReader r(payload);
    const bool ok = r.u64(out_offset) && r.bytes(out_data, kMaxChunkBytes);
    return finish(ok, r);
}

Frame make_frame(MessageType type, uint32_t request_id, std::vector<uint8_t> payload) {
    Frame f;
    f.header.msg_type = type;
    f.header.request_id = request_id;
    f.payload = std::move(payload);
    return f;
}

Frame make_error(uint32_t request_id, ErrorCode code, std::string_view message) {
    PayloadWriter w;
    w.str(core::contract::error_code_to_wire(code));
    w.str(message.substr(0, kMaxMessageBytes));
    Frame f = make_frame(MessageType::kErrorAbort, request_id, w.take());
    f.header.status_code = static_cast<uint16_t>(code);
    return f;
}

ErrorCode decode_error(const Frame& frame, ErrorInfo& out) {
    if (frame.header.msg_type != MessageType::kErrorAbort) {
        return ErrorCode::kInvalidArgument;
    }
    PayloadReader r(frame.payload);
    const bool ok = r.str(out.wire_code, kMaxNameBytes) && r.str(out.message, kMaxMessageBytes);
    out.code = static_cast<ErrorCode>(frame.header.status_code);
    return finish(ok, r);
}

} // namespace dibyt::protocol
