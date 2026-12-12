// Remote transfer over a real loopback TCP connection: a DataPlaneServer serves a
// published folder and TransferEngine downloads it. Covers nested folders, empty,
// binary, large and Unicode-named files, wrong token, unknown collection, files not
// in the manifest, a source changed after publishing, unsafe manifests, and the
// destination overwrite policy.

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <string>
#include <vector>

#include "common/manifest/manifest.hpp"
#include "common/networking/tcp.hpp"
#include "common/protocol/messages.hpp"
#include "common/storage/database.hpp"
#include "common/transfer/engine.hpp"
#include "common/transfer/remote.hpp"
#include "server/server.hpp"
#include "tls_test.hpp"

namespace fs = std::filesystem;
using dibyt::core::ErrorCode;
namespace proto = dibyt::protocol;
namespace transfer = dibyt::transfer;

namespace {

const std::string kToken = "remote-transfer-test-token-0123456789";

void check(bool condition, const char* what) {
    if (!condition) {
        std::cerr << "FAILED: " << what << "\n";
        std::abort();
    }
}

void write_file(const fs::path& path, const std::vector<uint8_t>& bytes) {
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

std::vector<uint8_t> random_bytes(size_t n, uint32_t seed) {
    std::mt19937 rng(seed);
    std::vector<uint8_t> out(n);
    for (auto& b : out) {
        b = static_cast<uint8_t>(rng());
    }
    return out;
}

std::string sha256_of(const fs::path& path) {
    std::string hex;
    check(dibyt::manifest::compute_file_sha256(path, hex) == ErrorCode::kOk, "hash file");
    return hex;
}

// Scans `root` and records it in the server database, like `dibyt publish --db`.
std::string publish(dibyt::storage::Database& db, const fs::path& root, const std::string& collection_id,
                    std::string& out_manifest_id) {
    dibyt::manifest::Manifest m;
    check(dibyt::manifest::build_collection_manifest(root, "test", {}, m) == ErrorCode::kOk, "scan source");
    dibyt::storage::CollectionRecord col;
    col.id = dibyt::core::CollectionId(collection_id);
    col.name = "test";
    col.root_path = fs::weakly_canonical(root).string();
    col.total_size_bytes = m.total_size_bytes;
    col.file_count = m.files.size();
    check(db.insert_collection(col) == ErrorCode::kOk, "insert collection");
    dibyt::storage::ManifestRecord rec;
    rec.id = "man_" + collection_id;
    rec.collection_id = col.id;
    rec.version = 1;
    rec.total_size_bytes = m.total_size_bytes;
    rec.file_count = m.files.size();
    std::vector<dibyt::storage::ManifestFileRecord> files;
    for (const auto& f : m.files) {
        files.push_back({f.id, f.relative_path, f.size_bytes, f.sha256_hex});
    }
    check(db.insert_manifest(rec, files) == ErrorCode::kOk, "insert manifest");
    out_manifest_id = rec.id;
    return collection_id;
}

struct Receiver {
    dibyt::storage::Database db;
    explicit Receiver(const fs::path& db_path) {
        check(db.open(db_path) == ErrorCode::kOk, "open receiver db");
    }
};

transfer::RemoteEndpoint endpoint(uint16_t port, std::string token = kToken) {
    transfer::RemoteEndpoint ep;
    ep.port = port;
    ep.token = std::move(token);
    ep.io_timeout = std::chrono::milliseconds(10000);
    return ep;
}

ErrorCode download(const fs::path& work, const std::string& name, uint16_t port, const std::string& collection,
                   const fs::path& dest, transfer::OverwritePolicy policy = transfer::OverwritePolicy::kDisallow,
                   std::string token = kToken) {
    Receiver r(work / (name + ".db"));
    transfer::EngineConfig config;
    config.num_workers = 3;
    config.chunk_size_bytes = 65536;
    config.overwrite_policy = policy;
    transfer::TransferEngine engine(r.db, config);
    dibyt::manifest::Manifest m;
    return engine.execute_remote_transfer(endpoint(port, std::move(token)), collection, dest, m);
}

void test_manifest_validation() {
    proto::ManifestResponse good;
    good.collection_id = "col_x";
    good.manifest_id = "man_x";
    good.name = "x";
    good.version = 1;
    good.files = {{"f_1", "a/b.txt", 3, std::string(64, 'a')}, {"f_2", "c.bin", 4, std::string(64, 'b')}};
    good.total_size_bytes = 7;
    dibyt::manifest::Manifest out;
    check(transfer::validate_remote_manifest(good, {}, out) == ErrorCode::kOk, "valid manifest accepted");
    check(out.files.size() == 2 && out.files[0].relative_path == "a/b.txt", "manifest converted");

    for (const char* bad : {"../x", "/abs", "a//b", "./a", "a/./b", "a\\b", "c:x", "a\nb",
                            ".dibyt-staging/meta.db", ".DIBYT-STAGING/x", ".dibyt-staging"}) {
        auto m = good;
        m.files[0].relative_path = bad;
        check(transfer::validate_remote_manifest(m, {}, out) == ErrorCode::kSecurityViolation, bad);
    }
    {
        auto m = good;
        m.files[1].relative_path = "A/B.TXT"; // same file on a case-insensitive filesystem
        check(transfer::validate_remote_manifest(m, {}, out) == ErrorCode::kSecurityViolation, "case duplicate");
        m.files[1].relative_path = "a/b.txt/inner"; // file used as a folder
        check(transfer::validate_remote_manifest(m, {}, out) == ErrorCode::kSecurityViolation, "file/folder clash");
        m.files[1].relative_path = "a";
        check(transfer::validate_remote_manifest(m, {}, out) == ErrorCode::kSecurityViolation, "folder/file clash");
    }
    {
        auto m = good;
        m.files[0].sha256 = std::string(64, 'A'); // must be lowercase hex
        check(transfer::validate_remote_manifest(m, {}, out) == ErrorCode::kInvalidArgument, "uppercase sha");
        m = good;
        m.total_size_bytes = 8;
        check(transfer::validate_remote_manifest(m, {}, out) == ErrorCode::kInvalidArgument, "total mismatch");
        m = good;
        m.files[0].size_bytes = UINT64_MAX;
        check(transfer::validate_remote_manifest(m, {}, out) == ErrorCode::kInvalidArgument, "size overflow");
        transfer::ManifestLimits one_file;
        one_file.max_files = 1;
        check(transfer::validate_remote_manifest(good, one_file, out) == ErrorCode::kInvalidArgument, "file limit");
    }
}

} // namespace

int main() {
    check(dibyt::networking::init_network_subsystem(), "network init");
    test_manifest_validation();

    const fs::path work = fs::temp_directory_path() / "dibyt_remote_transfer_test";
    fs::remove_all(work);
    const fs::path src = work / "published";

    // Source folder: nested, empty, binary with every byte value, large, Unicode names.
    std::vector<uint8_t> all_bytes(256 * 64);
    for (size_t i = 0; i < all_bytes.size(); ++i) {
        all_bytes[i] = static_cast<uint8_t>(i);
    }
    write_file(src / "readme.txt", {'h', 'e', 'l', 'l', 'o', '\n'});
    write_file(src / "empty.dat", {});
    write_file(src / "deep" / "a" / "b" / "c" / "nested.bin", random_bytes(70001, 1));
    write_file(src / "binary.bin", all_bytes);
    write_file(src / "large" / "big.bin", random_bytes(5 * 1024 * 1024 + 7, 2));
    write_file(src / fs::path(u8"données") / fs::path(u8"日本語 file.txt"), {0xE2, 0x9C, 0x93});

    dibyt::storage::Database server_db;
    check(server_db.open(work / "server.db") == ErrorCode::kOk, "open server db");
    std::string manifest_id;
    const std::string collection = publish(server_db, src, "col_01JREMOTETEST00000000000", manifest_id);

    dibyt::server::ServerConfig config;
    config.port = 0;
    config.authenticate = [](std::string_view token) { return token == kToken; };
    config.tls = dibyt::test::server_tls(work / "tls");
    dibyt::server::DataPlaneServer server(server_db, config);
    check(server.start() == ErrorCode::kOk, "server start");
    const uint16_t port = server.port();

    // 1. Full download; every file matches its source byte for byte (SHA-256).
    {
        const fs::path dest = work / "dest";
        Receiver r(work / "receiver.db");
        transfer::EngineConfig engine_config;
        engine_config.num_workers = 4;
        engine_config.chunk_size_bytes = 65536;
        transfer::TransferEngine engine(r.db, engine_config);
        dibyt::manifest::Manifest m;
        check(engine.execute_remote_transfer(endpoint(port), collection, dest, m) == ErrorCode::kOk,
              "remote transfer succeeds");
        check(m.files.size() == 6, "six files in manifest");
        size_t compared = 0;
        for (const auto& entry : fs::recursive_directory_iterator(src)) {
            if (!entry.is_regular_file()) {
                continue;
            }
            const auto rel = fs::relative(entry.path(), src);
            check(fs::exists(dest / rel), "file downloaded");
            check(sha256_of(dest / rel) == sha256_of(entry.path()), "downloaded file matches source");
            ++compared;
        }
        check(compared == 6, "all source files compared");
        check(fs::file_size(dest / "empty.dat") == 0, "empty file created");
        check(!fs::exists(dest / ".dibyt-staging") || fs::is_empty(dest / ".dibyt-staging"),
              "no partial files left");

        dibyt::storage::TransferRecord record;
        check(r.db.get_transfer(engine.last_transfer_id(), record) == ErrorCode::kOk, "transfer recorded");
        check(record.state == dibyt::core::contract::TransferState::kCompleted, "transfer completed");
        check(record.manifest_id == manifest_id && record.files_verified == 6, "transfer details recorded");

        // 2. Downloading again into the same folder: existing files are not replaced...
        check(download(work, "again", port, collection, dest) == ErrorCode::kConflict, "no silent overwrite");
        // ...unless overwrite is asked for.
        write_file(dest / "readme.txt", {'o', 'l', 'd'});
        check(download(work, "overwrite", port, collection, dest, transfer::OverwritePolicy::kOverwrite) ==
                  ErrorCode::kOk,
              "overwrite policy replaces files");
        check(sha256_of(dest / "readme.txt") == sha256_of(src / "readme.txt"), "overwritten file verified");
    }

    // 3. Wrong token and unknown collection are refused before any file is written.
    check(download(work, "badtoken", port, collection, work / "d_badtoken", transfer::OverwritePolicy::kDisallow,
                   "wrong-token-wrong-token-0000") == ErrorCode::kUnauthorized,
          "wrong token refused");
    check(!fs::exists(work / "d_badtoken" / "readme.txt"), "nothing written without auth");
    check(download(work, "unknown", port, "col_01JUNKNOWN000000000000000", work / "d_unknown") ==
              ErrorCode::kNotFound,
          "unknown collection");

    // 4. Only manifest files are served: a file in the folder but not in the manifest,
    //    a traversal path and an offset past the end are refused; the session stays usable.
    write_file(src / "not-published.txt", {'s', 'e', 'c', 'r', 'e', 't'});
    {
        transfer::RemoteSession session;
        check(session.open(endpoint(port)) == ErrorCode::kOk, "open raw session");
        std::vector<uint8_t> buf(16);
        size_t got = 0;
        check(session.read_chunk(manifest_id, "not-published.txt", 0, buf, got) == ErrorCode::kNotFound,
              "unpublished file refused");
        check(session.read_chunk(manifest_id, "../server.db", 0, buf, got) == ErrorCode::kNotFound,
              "traversal path refused");
        check(session.read_chunk("man_other", "readme.txt", 0, buf, got) == ErrorCode::kNotFound,
              "unknown manifest refused");
        check(session.read_chunk(manifest_id, "readme.txt", 7, buf, got) == ErrorCode::kInvalidArgument,
              "offset past end refused");
        check(session.read_chunk(manifest_id, "readme.txt", 1, buf, got) == ErrorCode::kOk && got == 5,
              "valid read after errors");
        check(session.read_chunk(manifest_id, "readme.txt", 6, buf, got) == ErrorCode::kOk && got == 0,
              "read at end of file is empty");
    }

    // 5a. A file edited in place during a download, with size and modification time
    //     put back, is still caught: the server hashes what it sends and refuses the
    //     last chunk when the hash does not match the manifest.
    {
        const fs::path big = src / "large" / "big.bin";
        const auto original = fs::last_write_time(big);
        transfer::RemoteSession session;
        check(session.open(endpoint(port)) == ErrorCode::kOk, "open session");
        std::vector<uint8_t> buf(proto::kMaxChunkBytes);
        const uint64_t size = fs::file_size(big);
        uint64_t offset = 0;
        size_t got = 0;
        check(session.read_chunk(manifest_id, "large/big.bin", 0, buf, got) == ErrorCode::kOk, "first chunk");
        offset += got;
        {
            std::fstream f(big, std::ios::in | std::ios::out | std::ios::binary);
            f.seekp(static_cast<std::streamoff>(size - 10));
            f.write("XXXXXXXXXX", 10);
        }
        fs::last_write_time(big, original);
        ErrorCode err = ErrorCode::kOk;
        while (err == ErrorCode::kOk && offset < size) {
            err = session.read_chunk(manifest_id, "large/big.bin", offset, buf, got);
            offset += got;
        }
        check(err == ErrorCode::kSourceMutated && offset < size, "last chunk of a changed file refused");
        write_file(big, random_bytes(5 * 1024 * 1024 + 7, 2)); // restore the published bytes
    }

    // 5b. A file changed after publishing (same size, new content) is never served.
    write_file(src / "readme.txt", {'H', 'E', 'L', 'L', 'O', '\n'});
    check(download(work, "mutated", port, collection, work / "d_mutated") == ErrorCode::kSourceMutated,
          "changed source refused");
    check(!fs::exists(work / "d_mutated" / "readme.txt"), "changed file never finalized");
    write_file(src / "readme.txt", {'h', 'e', 'l', 'l', 'o', '\n'});

#if !defined(_WIN32)
    // 6. A published file replaced by a symlink to a file outside the folder is refused,
    //    even when the outside file has the right content.
    {
        const fs::path outside = work / "outside.txt";
        fs::copy_file(src / "binary.bin", outside);
        fs::remove(src / "binary.bin");
        fs::create_symlink(outside, src / "binary.bin");
        transfer::RemoteSession session;
        check(session.open(endpoint(port)) == ErrorCode::kOk, "open session");
        std::vector<uint8_t> buf(16);
        size_t got = 0;
        check(session.read_chunk(manifest_id, "binary.bin", 0, buf, got) == ErrorCode::kSecurityViolation,
              "symlink out of the published folder refused");
    }
#endif

    server.stop();
    server_db.close();
    dibyt::networking::shutdown_network_subsystem();
    fs::remove_all(work);
    std::cout << "[SMOKE_TEST_PASSED] Remote transfer over loopback TCP verified.\n";
    return 0;
}
