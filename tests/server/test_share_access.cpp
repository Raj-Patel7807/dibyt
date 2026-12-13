// Share downloads on the data plane: a session opened with a download grant can read
// only its one collection (manifest and chunks), other tokens are refused, and a
// receiver can download selected files only, pause, and resume the same selection.
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "common/contracts.hpp"
#include "common/manifest/manifest.hpp"
#include "common/storage/database.hpp"
#include "common/transfer/engine.hpp"
#include "common/transfer/remote.hpp"
#include "server/server.hpp"
#include "tls_test.hpp"

namespace fs = std::filesystem;
namespace contract = dibyt::core::contract;
namespace storage = dibyt::storage;
namespace transfer = dibyt::transfer;
using dibyt::core::ErrorCode;

namespace {

const std::string kGrant = "dgr_test_grant_for_collection_a_only_0000000";

void check(bool condition, const std::string& what) {
    if (!condition) {
        std::cerr << "FAIL: " << what << "\n";
        std::exit(1);
    }
}

void write_random(const fs::path& path, size_t bytes, uint32_t seed) {
    fs::create_directories(path.parent_path());
    std::mt19937 rng(seed);
    std::vector<char> data(bytes);
    for (auto& c : data) c = static_cast<char>(rng());
    std::ofstream(path, std::ios::binary).write(data.data(), static_cast<std::streamsize>(data.size()));
}

struct Published {
    std::string collection_id;
    std::string manifest_id;
};

Published publish(storage::Database& db, const fs::path& root) {
    dibyt::manifest::Manifest m;
    check(dibyt::manifest::build_collection_manifest(root, "c", {}, m) == ErrorCode::kOk, "scan");
    storage::CollectionRecord col;
    col.id = dibyt::core::CollectionId(contract::generate_id(contract::IdKind::kCollection));
    col.name = root.filename().string();
    col.root_path = fs::weakly_canonical(root).string();
    col.total_size_bytes = m.total_size_bytes;
    col.file_count = m.files.size();
    check(db.insert_collection(col) == ErrorCode::kOk, "collection");
    storage::ManifestRecord rec;
    rec.id = contract::generate_id(contract::IdKind::kManifest);
    rec.collection_id = col.id;
    rec.version = 1;
    rec.total_size_bytes = m.total_size_bytes;
    rec.file_count = m.files.size();
    std::vector<storage::ManifestFileRecord> files;
    for (const auto& f : m.files) files.push_back({f.id, f.relative_path, f.size_bytes, f.sha256_hex});
    check(db.insert_manifest(rec, files) == ErrorCode::kOk, "manifest");
    return {col.id.value(), rec.id};
}

transfer::RemoteEndpoint endpoint(uint16_t port, const std::string& token) {
    transfer::RemoteEndpoint ep;
    ep.port = port;
    ep.token = token;
    return ep;
}

} // namespace

int main() {
    const fs::path work = fs::temp_directory_path() / ("dibyt_share_" + std::to_string(std::random_device{}()));
    write_random(work / "a" / "big.bin", 6u << 20, 1);
    write_random(work / "a" / "docs" / "one.txt", 10000, 2);
    write_random(work / "a" / "docs" / "two.txt", 20000, 3);
    write_random(work / "a" / "other.txt", 3000, 4);
    write_random(work / "b" / "private.bin", 5000, 5);

    storage::Database server_db;
    check(server_db.open(work / "server.db") == ErrorCode::kOk, "server db");
    const auto a = publish(server_db, work / "a");
    const auto b = publish(server_db, work / "b");

    dibyt::server::ServerConfig config;
    config.port = 0;
    config.authenticate = [](std::string_view) { return false; }; // no local access tokens here
    config.authorize_grant = [&a](std::string_view token, std::string& out_collection) {
        if (token != kGrant) return false;
        out_collection = a.collection_id;
        return true;
    };
    config.tls = dibyt::test::server_tls(work / "tls");
    dibyt::server::DataPlaneServer server(server_db, config);
    check(server.start() == ErrorCode::kOk, "server start");

    // 1. The grant opens collection A only.
    {
        transfer::RemoteSession session;
        check(session.open(endpoint(server.port(), kGrant)) == ErrorCode::kOk, "grant opens a session");
        dibyt::protocol::ManifestResponse manifest;
        check(session.fetch_manifest(a.collection_id, manifest) == ErrorCode::kOk, "granted manifest");
        check(session.fetch_manifest(b.collection_id, manifest) == ErrorCode::kNotFound,
              "another collection reads as not found");
        std::vector<uint8_t> buffer(4096);
        size_t got = 0;
        check(session.read_chunk(b.manifest_id, "private.bin", 0, buffer, got) == ErrorCode::kNotFound,
              "chunks of another collection are refused");
        check(session.read_chunk(a.manifest_id, "../b/private.bin", 0, buffer, got) != ErrorCode::kOk,
              "paths outside the manifest are refused");
        check(session.read_chunk(a.manifest_id, "other.txt", 0, buffer, got) == ErrorCode::kOk && got > 0,
              "granted chunk is served");
    }
    {
        transfer::RemoteSession session;
        check(session.open(endpoint(server.port(), "dgr_wrong")) == ErrorCode::kUnauthorized, "unknown grant refused");
    }

    // 2. Selected files only; an unknown selection is refused before anything starts.
    {
        storage::Database db;
        check(db.open(work / "recv_bad.db") == ErrorCode::kOk, "db");
        transfer::EngineConfig ec;
        ec.only_paths = {"docs/one.txt", "nope.txt"};
        transfer::TransferEngine engine(db, ec);
        dibyt::manifest::Manifest m;
        check(engine.execute_remote_transfer(endpoint(server.port(), kGrant), a.collection_id, work / "bad", m) ==
                  ErrorCode::kInvalidArgument, "path outside the manifest refused");
        check(engine.last_remote_error().find("nope.txt") != std::string::npos, "error names the path");
    }
    {
        const fs::path dest = work / "sel";
        storage::Database db;
        check(db.open(work / "recv_sel.db") == ErrorCode::kOk, "db");
        transfer::EngineConfig ec;
        ec.only_paths = {"docs/", "big.bin"};
        ec.num_workers = 1;
        ec.chunk_size_bytes = 65536;
        transfer::TransferEngine engine(db, ec);
        std::thread pauser([&engine] {
            while (engine.bytes_transferred() < (1u << 20)) std::this_thread::sleep_for(std::chrono::microseconds(200));
            engine.request_pause();
        });
        dibyt::manifest::Manifest m;
        check(engine.execute_remote_transfer(endpoint(server.port(), kGrant), a.collection_id, dest, m) ==
                  ErrorCode::kOk, "selected download starts");
        pauser.join();
        check(engine.last_outcome() == transfer::TransferOutcome::kPaused, "paused");
        storage::TransferRecord rec;
        check(db.get_transfer(engine.last_transfer_id(), rec) == ErrorCode::kOk, "record");
        check(rec.files_total == 3 && rec.bytes_total == (6u << 20) + 30000, "totals cover the selection only");

        transfer::TransferEngine resumer(db, transfer::EngineConfig{});
        dibyt::manifest::Manifest resumed;
        check(resumer.resume_transfer(engine.last_transfer_id(), dest, kGrant, resumed) == ErrorCode::kOk,
              "resume of a selection");
        check(resumer.last_outcome() == transfer::TransferOutcome::kCompleted, "completed");
        check(fs::file_size(dest / "big.bin") == (6u << 20) && fs::exists(dest / "docs" / "two.txt"), "selected files");
        check(!fs::exists(dest / "other.txt"), "unselected file not downloaded");
    }

    server.stop();
    server_db.close();
    std::error_code ec;
    fs::remove_all(work, ec);
    std::cout << "test_share_access: all checks passed\n";
    return 0;
}
