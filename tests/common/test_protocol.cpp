#include <cassert>
#include <iostream>
#include <vector>
#include "common/protocol/codec.hpp"
#include "common/protocol/messages.hpp"

int main() {
    std::cout << "[TEST] Running Protocol Frame Codec Tests...\n";

    // 1. Valid Frame Round-Trip
    {
        dibyt::protocol::Frame original;
        original.header.msg_type = dibyt::protocol::MessageType::kHandshakeReq;
        original.header.request_id = 42;
        original.header.flags = 0x0001;
        std::string payload_str = "client_hello_v1";
        original.payload.assign(payload_str.begin(), payload_str.end());

        std::vector<uint8_t> wire_bytes;
        dibyt::protocol::encode_frame(original, wire_bytes);

        assert(wire_bytes.size() == dibyt::protocol::kHeaderSizeBytes + payload_str.size());

        // Decode Header
        std::span<const uint8_t, dibyt::protocol::kHeaderSizeBytes> header_span(
            wire_bytes.data(), dibyt::protocol::kHeaderSizeBytes
        );
        dibyt::protocol::FrameHeader decoded_hdr;
        // decode_header returns kOk on valid input; assert the decoded fields
        assert(dibyt::protocol::decode_header(header_span, decoded_hdr) == dibyt::core::ErrorCode::kOk);
        assert(decoded_hdr.magic == dibyt::protocol::kProtocolMagic);
        assert(decoded_hdr.version == dibyt::protocol::kProtocolVersion1);
        assert(decoded_hdr.msg_type == dibyt::protocol::MessageType::kHandshakeReq);
        assert(decoded_hdr.request_id == 42);
        assert(decoded_hdr.payload_length == payload_str.size());

        // Validate CRC32
        std::span<const uint8_t> payload_span(wire_bytes.data() + dibyt::protocol::kHeaderSizeBytes, decoded_hdr.payload_length);
        assert(dibyt::protocol::compute_crc32(payload_span) == decoded_hdr.crc32);
    }

    // 2. Reject Corrupted Magic Bytes
    {
        // Build a header buffer with a deliberately corrupted magic word
        uint8_t bad_magic[dibyt::protocol::kHeaderSizeBytes]{};
        bad_magic[0] = 'X'; // Corrupted magic
        bad_magic[1] = 'X';
        dibyt::protocol::FrameHeader hdr;
        assert(dibyt::protocol::decode_header(bad_magic, hdr) == dibyt::core::ErrorCode::kProtocolViolation);
        (void)bad_magic; // buffer is inspected by decode_header above; suppress unused warning
    }

    // 3. Reject Oversized Payload Length (Pre-allocation Dos Guard)
    {
        dibyt::protocol::FrameHeader fake_hdr;
        fake_hdr.payload_length = 32ULL * 1024ULL * 1024ULL; // 32 MiB (> 16 MiB max)
        uint8_t wire[dibyt::protocol::kHeaderSizeBytes]{};
        dibyt::protocol::encode_header(fake_hdr, wire);

        dibyt::protocol::FrameHeader decoded;
        assert(dibyt::protocol::decode_header(wire, decoded) == dibyt::core::ErrorCode::kProtocolViolation);
    }

    // 4. Reject Unknown Message Type
    {
        dibyt::protocol::FrameHeader fake_hdr;
        fake_hdr.msg_type = static_cast<dibyt::protocol::MessageType>(0x9999);
        uint8_t wire[dibyt::protocol::kHeaderSizeBytes]{};
        dibyt::protocol::encode_header(fake_hdr, wire);

        dibyt::protocol::FrameHeader decoded;
        assert(dibyt::protocol::decode_header(wire, decoded) == dibyt::core::ErrorCode::kProtocolViolation);
    }

    using dibyt::core::ErrorCode;
    namespace proto = dibyt::protocol;

    // 5. Handshake request/response round-trip
    {
        proto::HandshakeRequest req;
        req.min_version = 1;
        req.max_version = 3;
        req.client_name = "agent-a";
        req.token = "secret-token-value";
        proto::HandshakeRequest back;
        assert(proto::decode(proto::encode(req), back) == ErrorCode::kOk);
        assert(back.min_version == 1 && back.max_version == 3);
        assert(back.client_name == "agent-a" && back.token == req.token);

        proto::HandshakeResponse resp;
        resp.session_id = "ses_0123";
        resp.max_request_bytes = 65536;
        resp.idle_timeout_ms = 30000;
        proto::HandshakeResponse resp_back;
        assert(proto::decode(proto::encode(resp), resp_back) == ErrorCode::kOk);
        assert(resp_back.session_id == "ses_0123" && resp_back.max_request_bytes == 65536 &&
               resp_back.idle_timeout_ms == 30000 && resp_back.version == 1);
    }

    // 6. Manifest response round-trip, and every truncation is rejected
    {
        proto::ManifestResponse m;
        m.collection_id = "col_x";
        m.manifest_id = "man_y";
        m.name = "photos";
        m.version = 2;
        m.total_size_bytes = 15;
        m.files.push_back({"f_1", "a/b.txt", 10, std::string(64, 'a')});
        m.files.push_back({"f_2", "c.bin", 5, std::string(64, 'b')});
        const auto bytes = proto::encode(m);

        proto::ManifestResponse back;
        assert(proto::decode(bytes, back) == ErrorCode::kOk);
        assert(back.files.size() == 2 && back.files[0].relative_path == "a/b.txt");
        assert(back.files[1].size_bytes == 5 && back.version == 2 && back.name == "photos");

        for (size_t len = 0; len < bytes.size(); ++len) {
            proto::ManifestResponse partial;
            assert(proto::decode(std::span<const uint8_t>(bytes.data(), len), partial) ==
                   ErrorCode::kProtocolViolation);
        }
        auto trailing = bytes;
        trailing.push_back(0);
        assert(proto::decode(trailing, back) == ErrorCode::kProtocolViolation);

        // A sha256 that is not exactly 64 characters is rejected.
        m.files[0].sha256 = "abc";
        assert(proto::decode(proto::encode(m), back) == ErrorCode::kProtocolViolation);
    }

    // 7. Oversize string fields are rejected without trusting the declared length
    {
        proto::HandshakeRequest req;
        req.token = std::string(proto::kMaxTokenBytes + 1, 't');
        proto::HandshakeRequest back;
        assert(proto::decode(proto::encode(req), back) == ErrorCode::kProtocolViolation);

        // Declared string length of 4 GiB with no data behind it.
        const std::vector<uint8_t> huge{0, 1, 0, 1, 0xFF, 0xFF, 0xFF, 0xFF};
        assert(proto::decode(huge, back) == ErrorCode::kProtocolViolation);
    }

    // 8. Error frames carry the numeric code in the header and the wire code in the payload
    {
        const auto frame = proto::make_error(7, ErrorCode::kUnauthorized, "invalid access token");
        assert(frame.header.msg_type == proto::MessageType::kErrorAbort);
        assert(frame.header.request_id == 7);
        assert(frame.header.status_code == static_cast<uint16_t>(ErrorCode::kUnauthorized));
        proto::ErrorInfo info;
        assert(proto::decode_error(frame, info) == ErrorCode::kOk);
        assert(info.code == ErrorCode::kUnauthorized);
        assert(info.wire_code == "unauthorized" && info.message == "invalid access token");
    }

    // 9. Chunk request and data chunk round-trip; invalid lengths are rejected
    {
        proto::ChunkRequest req;
        req.manifest_id = "man_1";
        req.relative_path = "dir/ünïcode.bin";
        req.offset = (1ULL << 40) + 3;
        req.length = proto::kMaxChunkBytes;
        proto::ChunkRequest back;
        assert(proto::decode(proto::encode(req), back) == ErrorCode::kOk);
        assert(back.manifest_id == req.manifest_id && back.relative_path == req.relative_path);
        assert(back.offset == req.offset && back.length == req.length);

        req.length = 0;
        assert(proto::decode(proto::encode(req), back) == ErrorCode::kProtocolViolation);
        req.length = proto::kMaxChunkBytes + 1;
        assert(proto::decode(proto::encode(req), back) == ErrorCode::kProtocolViolation);
        req.length = 1;
        req.relative_path.clear();
        assert(proto::decode(proto::encode(req), back) == ErrorCode::kProtocolViolation);

        proto::DataChunk chunk;
        chunk.offset = 65536;
        chunk.data = {0, 1, 2, 0xFF, 0};
        const auto bytes = proto::encode(chunk);
        uint64_t offset = 0;
        std::span<const uint8_t> data;
        assert(proto::decode_chunk(bytes, offset, data) == ErrorCode::kOk);
        assert(offset == 65536);
        assert(std::vector<uint8_t>(data.begin(), data.end()) == chunk.data);

        auto truncated = bytes;
        truncated.pop_back();
        assert(proto::decode_chunk(truncated, offset, data) == ErrorCode::kProtocolViolation);

        // Declared body larger than the chunk limit is refused before reading it.
        proto::PayloadWriter w;
        w.u64(0);
        w.u32(proto::kMaxChunkBytes + 1);
        assert(proto::decode_chunk(w.take(), offset, data) == ErrorCode::kProtocolViolation);
    }

    std::cout << "[SMOKE_TEST_PASSED] Protocol codec round-trips and adversarial boundaries verified.\n";
    return 0;
}
