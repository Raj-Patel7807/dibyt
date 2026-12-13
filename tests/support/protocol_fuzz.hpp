#pragma once

// One fuzz step for DFP/1: feeds an untrusted input to every decoder that reads
// network data. Sanitizers catch memory errors; this code checks two rules:
//   1. A decoder never crashes, hangs or allocates from an untrusted length.
//   2. Every input a decoder accepts is canonical: encoding the result again gives
//      exactly the same bytes (no trailing data, no second way to write a value).
// Used by the seeded ctest (test_protocol_fuzz) and the libFuzzer target (fuzz_protocol).

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "common/manifest/manifest.hpp"
#include "common/protocol/codec.hpp"
#include "common/protocol/messages.hpp"
#include "common/transfer/remote.hpp"

namespace dibyt::test {

inline void fuzz_require(bool condition, const char* what) {
    if (!condition) {
        std::fprintf(stderr, "fuzz check failed: %s\n", what);
        std::abort();
    }
}

template <typename Message>
int fuzz_round_trip(std::span<const uint8_t> data, const char* what) {
    Message msg;
    if (protocol::decode(data, msg) != core::ErrorCode::kOk) {
        return 0;
    }
    const auto again = protocol::encode(msg);
    fuzz_require(again.size() == data.size() && std::equal(again.begin(), again.end(), data.begin()), what);
    return 1;
}

// Returns how many decoders accepted the input (the test checks that some do).
// True when a relative path can only name something inside the destination folder: not
// absolute and no empty, "." or ".." component. A name that merely contains dots, such as
// "..notes" or "a..b", is an ordinary file name.
inline bool stays_inside(const std::string& path) {
    if (path.empty() || path.front() == '/') {
        return false;
    }
    size_t start = 0;
    while (start <= path.size()) {
        const auto end = std::min(path.find('/', start), path.size());
        const auto part = std::string_view(path).substr(start, end - start);
        if (part.empty() || part == "." || part == "..") {
            return false;
        }
        start = end + 1;
    }
    return true;
}

inline int fuzz_protocol_input(std::span<const uint8_t> data) {
    using core::ErrorCode;
    namespace proto = protocol;
    int accepted = 0;

    if (data.size() >= proto::kHeaderSizeBytes) {
        proto::FrameHeader header;
        const std::span<const uint8_t, proto::kHeaderSizeBytes> raw(data.data(), proto::kHeaderSizeBytes);
        if (proto::decode_header(raw, header) == ErrorCode::kOk) {
            fuzz_require(header.payload_length <= proto::kMaxPayloadSizeBytes, "header length bounded");
            uint8_t again[proto::kHeaderSizeBytes];
            proto::encode_header(header, again);
            fuzz_require(std::memcmp(again, data.data(), proto::kHeaderSizeBytes) == 0, "header is canonical");
            ++accepted;
        }
    }

    accepted += fuzz_round_trip<proto::HandshakeRequest>(data, "HANDSHAKE_REQ is canonical");
    accepted += fuzz_round_trip<proto::HandshakeResponse>(data, "HANDSHAKE_RESP is canonical");
    accepted += fuzz_round_trip<proto::ManifestRequest>(data, "MANIFEST_REQ is canonical");
    accepted += fuzz_round_trip<proto::ChunkRequest>(data, "CHUNK_REQ is canonical");

    proto::ManifestResponse manifest;
    if (proto::decode(data, manifest) == ErrorCode::kOk) {
        const auto again = proto::encode(manifest);
        fuzz_require(again.size() == data.size() && std::equal(again.begin(), again.end(), data.begin()),
                     "MANIFEST_RESP is canonical");
        ++accepted;
        // The receiver's safety checks must hold for any manifest a server can send.
        manifest::Manifest checked;
        if (transfer::validate_remote_manifest(manifest, transfer::ManifestLimits{}, checked) == ErrorCode::kOk) {
            uint64_t total = 0;
            for (const auto& f : checked.files) {
                fuzz_require(stays_inside(f.relative_path), "accepted manifest paths stay inside the destination");
                total += f.size_bytes;
            }
            fuzz_require(total == checked.total_size_bytes, "accepted manifest totals add up");
        }
    }

    uint64_t offset = 0;
    std::span<const uint8_t> body;
    if (proto::decode_chunk(data, offset, body) == ErrorCode::kOk) {
        fuzz_require(body.size() <= proto::kMaxChunkBytes, "chunk body bounded");
        proto::DataChunk chunk{offset, std::vector<uint8_t>(body.begin(), body.end())};
        const auto again = proto::encode(chunk);
        fuzz_require(again.size() == data.size() && std::equal(again.begin(), again.end(), data.begin()),
                     "DATA_CHUNK is canonical");
        ++accepted;
    }

    proto::Frame error;
    error.header.msg_type = proto::MessageType::kErrorAbort;
    error.payload.assign(data.begin(), data.end());
    proto::ErrorInfo info;
    if (proto::decode_error(error, info) == ErrorCode::kOk) {
        fuzz_require(info.message.size() <= proto::kMaxMessageBytes, "error message bounded");
        ++accepted;
    }
    return accepted;
}

} // namespace dibyt::test
