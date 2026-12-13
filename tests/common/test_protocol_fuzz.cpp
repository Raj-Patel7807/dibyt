// Seeded fuzz test for DFP/1 (runs in every ctest, also under the sanitizers):
// random bytes and mutated valid messages go to every decoder (protocol_fuzz.hpp),
// and random byte streams go through TcpConnection::recv_frame on a socket pair.
// DIBYT_FUZZ_ITERATIONS raises the number of inputs; DIBYT_FUZZ_SEED changes them.

#include <cstdlib>
#include <iostream>
#include <random>
#include <string>
#include <vector>

#include "common/networking/tcp.hpp"
#include "protocol_fuzz.hpp"

#if !defined(_WIN32)
#include <sys/socket.h>
#endif

namespace proto = dibyt::protocol;

namespace {

unsigned long env_number(const char* name, unsigned long fallback) {
    const char* text = std::getenv(name);
    return text != nullptr && *text != '\0' ? std::strtoul(text, nullptr, 10) : fallback;
}

// Valid encodings to mutate, so the fuzzer gets past the first length check.
std::vector<std::vector<uint8_t>> seed_inputs() {
    proto::HandshakeRequest hello{1, 1, "dibyt-cli", "secret-token-for-the-fuzzer"};
    proto::HandshakeResponse welcome{1, "ses_0123", 65536, 30000};
    proto::ManifestRequest ask{"col_01JFUZZ"};
    proto::ManifestResponse manifest;
    manifest.collection_id = "col_01JFUZZ";
    manifest.manifest_id = "man_01JFUZZ";
    manifest.name = "fuzz";
    manifest.version = 2;
    manifest.total_size_bytes = 15;
    manifest.files = {{"f1", "a.txt", 10, std::string(64, 'a')}, {"f2", "dir/b.bin", 5, std::string(64, 'b')}};
    proto::ChunkRequest chunk_req{"man_01JFUZZ", "dir/b.bin", 4, 1024};
    proto::DataChunk chunk{4, {1, 2, 3, 4, 5}};

    std::vector<std::vector<uint8_t>> seeds = {proto::encode(hello),    proto::encode(welcome),
                                               proto::encode(ask),      proto::encode(manifest),
                                               proto::encode(chunk_req), proto::encode(chunk)};
    std::vector<uint8_t> frame;
    proto::encode_frame(proto::make_frame(proto::MessageType::kHandshakeReq, 1, proto::encode(hello)), frame);
    seeds.push_back(frame);
    seeds.push_back(proto::make_error(7, dibyt::core::ErrorCode::kNotFound, "not found").payload);
    return seeds;
}

std::vector<uint8_t> mutate(std::vector<uint8_t> data, std::mt19937& rng) {
    const auto pick = [&rng](size_t n) { return std::uniform_int_distribution<size_t>(0, n)(rng); };
    const size_t edits = 1 + pick(3);
    for (size_t e = 0; e < edits; ++e) {
        switch (pick(4)) {
            case 0: // flip one bit
                if (!data.empty()) data[pick(data.size() - 1)] ^= static_cast<uint8_t>(1u << pick(7));
                break;
            case 1: // cut the end off
                data.resize(pick(data.size()));
                break;
            case 2: // insert a random byte
                data.insert(data.begin() + static_cast<long>(pick(data.size())), static_cast<uint8_t>(pick(255)));
                break;
            case 3: // overwrite four bytes with a hostile length
                if (data.size() >= 4) {
                    const size_t at = pick(data.size() - 4);
                    const uint32_t value = pick(1) == 0 ? 0xFFFFFFFFu : static_cast<uint32_t>(pick(70000));
                    for (int i = 0; i < 4; ++i) data[at + static_cast<size_t>(i)] = static_cast<uint8_t>(value >> (24 - 8 * i));
                }
                break;
            default: // replace with random bytes
                data.assign(pick(300), 0);
                for (auto& b : data) b = static_cast<uint8_t>(pick(255));
                break;
        }
    }
    return data;
}

#if !defined(_WIN32)
// Random bytes on a real socket: recv_frame must return (error or a frame within the
// limit) and never wait for more bytes than the sender wrote.
void fuzz_stream(const std::vector<uint8_t>& bytes) {
    int fds[2];
    dibyt::test::fuzz_require(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0, "socketpair");
    dibyt::networking::TcpConnection reader{dibyt::networking::SocketHandle(fds[0])};
    {
        dibyt::networking::TcpConnection writer{dibyt::networking::SocketHandle(fds[1])};
        dibyt::test::fuzz_require(bytes.empty() || writer.send_all(bytes) == dibyt::core::ErrorCode::kOk, "send");
    } // writer closed: the reader sees EOF after the bytes
    for (int frames = 0; frames < 8; ++frames) {
        proto::Frame frame;
        if (reader.recv_frame(frame, 4096) != dibyt::core::ErrorCode::kOk) {
            return;
        }
        dibyt::test::fuzz_require(frame.payload.size() <= 4096, "frame within the limit");
    }
}
#endif

} // namespace

int main() {
    const auto iterations = env_number("DIBYT_FUZZ_ITERATIONS", 30000);
    const auto seed = env_number("DIBYT_FUZZ_SEED", 20261212);
    std::cout << "[TEST] DFP/1 fuzz: " << iterations << " inputs, seed " << seed << "\n";
    std::mt19937 rng(static_cast<std::mt19937::result_type>(seed));
    const auto seeds = seed_inputs();
    for (const auto& s : seeds) {
        dibyt::test::fuzz_require(dibyt::test::fuzz_protocol_input(s) > 0, "valid input accepted");
    }
    // Found by libFuzzer in CI: a manifest whose file name starts with ".." ("..f2eeeee1.ee"
    // plus three raw bytes). The name is ordinary and stays inside the destination.
    const std::vector<uint8_t> dotted_name = {
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x10, 0x2e, 0x2e, 0x66, 0x32, 0x65, 0x65, 0x65, 0x65, 0x65, 0x31, 0x2e, 0x65,
        0x65, 0xff, 0x40, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x40,
        0x35, 0x66, 0x32, 0x65, 0x35, 0x66, 0x32, 0x65, 0x65, 0x65, 0x65, 0x65, 0x32, 0x65, 0x65, 0x65,
        0x30, 0x66, 0x66, 0x65, 0x36, 0x35, 0x65, 0x65, 0x35, 0x66, 0x32, 0x65, 0x65, 0x65, 0x65, 0x65,
        0x32, 0x35, 0x65, 0x65, 0x32, 0x32, 0x65, 0x35, 0x65, 0x36, 0x35, 0x65, 0x65, 0x35, 0x66, 0x32,
        0x65, 0x65, 0x65, 0x65, 0x65, 0x32, 0x35, 0x65, 0x65, 0x32, 0x32, 0x65, 0x65, 0x30, 0x66, 0x66};
    dibyt::test::fuzz_require(dibyt::test::fuzz_protocol_input(dotted_name) > 0, "dotted file name accepted");
    using dibyt::test::stays_inside;
    dibyt::test::fuzz_require(stays_inside("..notes") && stays_inside("a/b..c/d") && stays_inside("x/..y"),
                              "names with dots are inside");
    dibyt::test::fuzz_require(!stays_inside("..") && !stays_inside("a/../b") && !stays_inside("a/..") &&
                                  !stays_inside("/a") && !stays_inside("a//b") && !stays_inside("./a") &&
                                  !stays_inside(""),
                              "escaping or empty components are caught");
    unsigned long accepted = 0;
    for (unsigned long i = 0; i < iterations; ++i) {
        const auto input = mutate(seeds[i % seeds.size()], rng);
        accepted += static_cast<unsigned long>(dibyt::test::fuzz_protocol_input(input));
#if !defined(_WIN32)
        if (i % 20 == 0) {
            fuzz_stream(input);
        }
#endif
    }
    // Some mutated inputs must still decode, or the canonical-form checks never ran.
    dibyt::test::fuzz_require(accepted > iterations / 100, "mutations reach the decoders' accept paths");
    std::cout << "[SMOKE_TEST_PASSED] DFP/1 decoders survived the fuzz inputs (" << accepted
              << " accepted decodes checked for canonical form).\n";
    return 0;
}
