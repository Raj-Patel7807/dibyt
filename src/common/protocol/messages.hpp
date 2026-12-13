#pragma once

// Typed payloads for DFP/1 messages. Encoding: big-endian integers; strings are a
// u32 byte length followed by UTF-8 bytes. Decoders reject truncated input, oversize
// fields and trailing bytes with kProtocolViolation.

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "common/error.hpp"
#include "common/protocol/codec.hpp"

namespace dibyt::protocol {

inline constexpr size_t kMaxTokenBytes = 512;
inline constexpr size_t kMaxNameBytes = 128;
inline constexpr size_t kMaxIdBytes = 128;
inline constexpr size_t kMaxPathBytes = 4096;
inline constexpr size_t kMaxMessageBytes = 1024;
inline constexpr uint32_t kMaxChunkBytes = 1024 * 1024; // largest DATA_CHUNK body

class PayloadWriter {
public:
    void u16(uint16_t v);
    void u32(uint32_t v);
    void u64(uint64_t v);
    void str(std::string_view s);
    [[nodiscard]] std::vector<uint8_t> take() { return std::move(buf_); }

private:
    std::vector<uint8_t> buf_;
};

class PayloadReader {
public:
    explicit PayloadReader(std::span<const uint8_t> data) : data_(data) {}
    [[nodiscard]] bool u16(uint16_t& out);
    [[nodiscard]] bool u32(uint32_t& out);
    [[nodiscard]] bool u64(uint64_t& out);
    [[nodiscard]] bool str(std::string& out, size_t max_bytes);
    // Length-prefixed bytes, returned as a view into the payload (no copy).
    [[nodiscard]] bool bytes(std::span<const uint8_t>& out, size_t max_bytes);
    [[nodiscard]] bool at_end() const noexcept { return pos_ == data_.size(); }

private:
    [[nodiscard]] bool take(size_t n, const uint8_t*& out);
    std::span<const uint8_t> data_;
    size_t pos_{0};
};

struct HandshakeRequest {
    uint16_t min_version{kProtocolVersion1};
    uint16_t max_version{kProtocolVersion1};
    std::string client_name;
    std::string token; // secret: never log
};

struct HandshakeResponse {
    uint16_t version{kProtocolVersion1};
    std::string session_id;
    uint32_t max_request_bytes{0};
    uint32_t idle_timeout_ms{0};
};

struct ManifestRequest {
    std::string collection_id;
};

struct ManifestFileEntry {
    std::string file_id;
    std::string relative_path;
    uint64_t size_bytes{0};
    std::string sha256;
};

struct ManifestResponse {
    std::string collection_id;
    std::string manifest_id;
    std::string name;
    uint32_t version{0};
    uint64_t total_size_bytes{0};
    std::vector<ManifestFileEntry> files;
};

// Asks for `length` bytes of one file of a published manifest, starting at `offset`.
// The file is named by its exact manifest path; the server only uses it to look up
// the manifest row, never to open a file directly.
struct ChunkRequest {
    std::string manifest_id;
    std::string relative_path;
    uint64_t offset{0};
    uint32_t length{0}; // 1 .. kMaxChunkBytes
};

// Answer to CHUNK_REQ. `data` may be shorter than asked only at the end of the file.
struct DataChunk {
    uint64_t offset{0};
    std::vector<uint8_t> data;
};

struct ErrorInfo {
    core::ErrorCode code{core::ErrorCode::kInternalError};
    std::string wire_code;
    std::string message;
};

[[nodiscard]] std::vector<uint8_t> encode(const HandshakeRequest& msg);
[[nodiscard]] std::vector<uint8_t> encode(const HandshakeResponse& msg);
[[nodiscard]] std::vector<uint8_t> encode(const ManifestRequest& msg);
[[nodiscard]] std::vector<uint8_t> encode(const ManifestResponse& msg);
[[nodiscard]] std::vector<uint8_t> encode(const ChunkRequest& msg);
[[nodiscard]] std::vector<uint8_t> encode(const DataChunk& msg);

[[nodiscard]] core::ErrorCode decode(std::span<const uint8_t> payload, HandshakeRequest& out);
[[nodiscard]] core::ErrorCode decode(std::span<const uint8_t> payload, HandshakeResponse& out);
[[nodiscard]] core::ErrorCode decode(std::span<const uint8_t> payload, ManifestRequest& out);
[[nodiscard]] core::ErrorCode decode(std::span<const uint8_t> payload, ManifestResponse& out);
[[nodiscard]] core::ErrorCode decode(std::span<const uint8_t> payload, ChunkRequest& out);
// Decodes the offset and a view of the bytes; the view points into `payload`.
[[nodiscard]] core::ErrorCode decode_chunk(std::span<const uint8_t> payload, uint64_t& out_offset,
                                           std::span<const uint8_t>& out_data);

[[nodiscard]] Frame make_frame(MessageType type, uint32_t request_id, std::vector<uint8_t> payload);

// ERROR_ABORT frame: header status_code = numeric ErrorCode; payload = wire code + message.
[[nodiscard]] Frame make_error(uint32_t request_id, core::ErrorCode code, std::string_view message);
[[nodiscard]] core::ErrorCode decode_error(const Frame& frame, ErrorInfo& out);

} // namespace dibyt::protocol
