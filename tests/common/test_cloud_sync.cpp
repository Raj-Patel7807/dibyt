// Agent <-> cloud sync against an in-memory fake cloud over loopback HTTP.
// Covers: totals-only collection reports, versioned transfer snapshots, events
// with increasing sequence numbers (also across a restart), commands (pause,
// cancel, resume that really restarts a download from a data-plane server),
// duplicate delivery, expired / misaddressed / unknown / not-applicable commands,
// an outage (state kept, sent later), a bounded event queue, and a revoked credential.
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "common/cloud_sync.hpp"
#include "common/contracts.hpp"
#include "common/local_state.hpp"
#include "common/manifest/manifest.hpp"
#include "common/transfer/engine.hpp"
#include "fake_http_server.hpp"
#include "server/server.hpp"
#include "tls_test.hpp"

namespace fs = std::filesystem;
namespace contract = dibyt::core::contract;
namespace storage = dibyt::storage;
using dibyt::core::ErrorCode;
using dibyt::core::SessionId;
using contract::TransferState;
using nlohmann::json;

namespace {

const std::string kCredential = "dcr_test_credential";
const std::string kSourceToken = "cloud-sync-test-token-0123456789";

void check(bool condition, const std::string& what) {
    if (!condition) {
        std::cerr << "FAIL: " << what << "\n";
        std::exit(1);
    }
}

// The agent side of the cloud API, in memory.
struct FakeCloud {
    std::mutex mutex;
    std::string credential = kCredential;
    bool down = false; // answer 503 to everything
    std::vector<json> collections, transfers, events, queued;
    std::vector<std::pair<std::string, json>> command_reports;

    std::string handle(const dibyt::test::FakeRequest& r) {
        std::lock_guard lock(mutex);
        if (down) return dibyt::test::http_reply(503, R"({"error":{"code":"unavailable"}})");
        if (r.authorization != "Bearer " + credential) return dibyt::test::http_reply(401, R"({"error":{}})");
        const json body = json::parse(r.body, nullptr, false);
        const std::string base = "/api/v1/agent/";
        if (r.path == base + "collections") {
            collections.push_back(body);
            return dibyt::test::http_reply(201, "{}");
        }
        if (r.path == base + "transfers") {
            transfers.push_back(body);
            return dibyt::test::http_reply(200, "{}");
        }
        if (r.path == base + "events") {
            for (const auto& e : body["events"]) events.push_back(e);
            return dibyt::test::http_reply(200, R"({"accepted":1,"duplicates":0})");
        }
        if (r.path == base + "commands/poll") {
            const json reply = {{"items", queued}};
            queued.clear();
            return dibyt::test::http_reply(200, reply.dump());
        }
        if (r.path.rfind(base + "commands/", 0) == 0) {
            const auto id = r.path.substr(base.size() + 9, 30);
            command_reports.emplace_back(id, body);
            return dibyt::test::http_reply(200, "{}");
        }
        return dibyt::test::http_reply(404, "{}");
    }

    std::vector<std::string> states_of(const std::string& command_id) {
        std::lock_guard lock(mutex);
        std::vector<std::string> out;
        for (const auto& [id, body] : command_reports) {
            if (id == command_id) out.push_back(body["state"].get<std::string>());
        }
        return out;
    }
};

struct Harness {
    fs::path work;
    FakeCloud cloud;
    dibyt::test::FakeHttpServer http{[this](const dibyt::test::FakeRequest& r) { return cloud.handle(r); }};
    storage::Database agent_db;
    std::string device_id = contract::generate_id(contract::IdKind::kDevice);

    dibyt::cloud::SyncConfig config(size_t max_outbox = 1000) {
        dibyt::cloud::SyncConfig c;
        std::string error;
        check(dibyt::networking::parse_http_url("http://127.0.0.1:" + std::to_string(http.port()), c.url, error) ==
                  ErrorCode::kOk, "url");
        c.device_id = device_id;
        c.credential = kCredential;
        c.max_outbox = max_outbox;
        return c;
    }

    // A transfer record in its own destination folder, registered with the agent.
    SessionId add_transfer(const std::string& name, TransferState state) {
        const fs::path dest = work / name;
        fs::create_directories(dest / ".dibyt-staging");
        storage::Database db;
        check(db.open(dibyt::local::transfer_db_path(dest)) == ErrorCode::kOk, "open transfer db");
        storage::TransferRecord rec;
        rec.id = SessionId(contract::generate_id(contract::IdKind::kTransfer));
        rec.collection_id = contract::generate_id(contract::IdKind::kCollection);
        rec.manifest_id = contract::generate_id(contract::IdKind::kManifest);
        rec.destination = dest.string();
        rec.state = TransferState::kQueued;
        rec.bytes_total = 1000;
        rec.files_total = 2;
        rec.source = "127.0.0.1:1";
        check(db.insert_transfer(rec) == ErrorCode::kOk, "insert transfer");
        if (state != TransferState::kQueued) {
            check(db.update_transfer_state(rec.id, state) == ErrorCode::kOk, "set transfer state");
        }
        check(dibyt::local::register_transfer(agent_db, rec.id, dest) == ErrorCode::kOk, "register transfer");
        return rec.id;
    }

    TransferState state_of(const SessionId& id) {
        fs::path dest;
        dibyt::local::TransferView view;
        check(dibyt::local::find_destination(agent_db, id, dest) == ErrorCode::kOk, "find destination");
        check(dibyt::local::load_transfer(dest, id, view) == ErrorCode::kOk, "load transfer");
        return view.record.state;
    }

    void set_state(const SessionId& id, TransferState state) {
        fs::path dest;
        check(dibyt::local::find_destination(agent_db, id, dest) == ErrorCode::kOk, "find destination");
        storage::Database db;
        check(db.open(dibyt::local::transfer_db_path(dest)) == ErrorCode::kOk, "open transfer db");
        check(db.update_transfer_state(id, state) == ErrorCode::kOk, "update state");
    }

    std::string command(const std::string& type, const SessionId& transfer, int expires_in_seconds = 600,
                        const std::string& target = "") {
        const std::string id = contract::generate_id(contract::IdKind::kCommand);
        const auto expires = std::chrono::system_clock::now() + std::chrono::seconds(expires_in_seconds);
        std::lock_guard lock(cloud.mutex);
        cloud.queued.push_back({{"id", id},
                                {"type", type},
                                {"transfer_id", transfer.value()},
                                {"target_device_id", target.empty() ? device_id : target},
                                {"state", "delivered"},
                                {"expires_at", contract::format_timestamp(expires)}});
        return id;
    }
};

ErrorCode round(dibyt::cloud::CloudSync& sync) {
    std::string error;
    return sync.sync_once(0, error);
}

void test_reports(Harness& h) {
    // A published collection: only totals go to the cloud.
    storage::CollectionRecord col;
    col.id = dibyt::core::CollectionId(contract::generate_id(contract::IdKind::kCollection));
    col.name = "photos";
    col.root_path = (h.work / "photos").string();
    col.total_size_bytes = 4096;
    col.file_count = 2;
    check(h.agent_db.insert_collection(col) == ErrorCode::kOk, "insert collection");
    storage::ManifestRecord manifest;
    manifest.id = contract::generate_id(contract::IdKind::kManifest);
    manifest.collection_id = col.id;
    manifest.version = 1;
    manifest.total_size_bytes = 4096;
    manifest.file_count = 2;
    const std::vector<storage::ManifestFileRecord> files = {
        {dibyt::core::FileId("f1"), "secret/plan.txt", 2048, std::string(64, 'a')},
        {dibyt::core::FileId("f2"), "b.bin", 2048, std::string(64, 'b')}};
    check(h.agent_db.insert_manifest(manifest, files) == ErrorCode::kOk, "insert manifest");
    const auto transfer = h.add_transfer("t_reports", TransferState::kQueued);

    dibyt::cloud::CloudSync sync(h.agent_db, h.config());
    check(round(sync) == ErrorCode::kOk, "first round");
    {
        std::lock_guard lock(h.cloud.mutex);
        check(h.cloud.collections.size() == 1, "collection reported once");
        const auto& sent = h.cloud.collections[0];
        check(sent["manifest"]["total_bytes"] == 4096 && sent["manifest"]["file_count"] == 2, "totals sent");
        check(!sent.contains("files") && !sent["manifest"].contains("files") &&
                  sent.dump().find("plan.txt") == std::string::npos,
              "no file names leave the machine");
        check(h.cloud.transfers.size() == 1 && h.cloud.transfers[0]["version"] == 1 &&
                  h.cloud.transfers[0]["state"] == "queued" && h.cloud.transfers[0]["bytes_durable"] == 0,
              "transfer snapshot version 1");
    }
    check(round(sync) == ErrorCode::kOk, "second round");
    {
        std::lock_guard lock(h.cloud.mutex);
        check(h.cloud.collections.size() == 1 && h.cloud.transfers.size() == 1, "unchanged state is not resent");
    }
    h.set_state(transfer, TransferState::kPaused);
    check(round(sync) == ErrorCode::kOk, "third round");
    std::lock_guard lock(h.cloud.mutex);
    check(h.cloud.transfers.size() == 2 && h.cloud.transfers[1]["version"] == 2 &&
              h.cloud.transfers[1]["state"] == "paused",
          "changed state sent with a higher version");
    std::vector<std::string> types;
    for (const auto& e : h.cloud.events) types.push_back(e["type"]);
    for (const char* t : {"collection.published", "transfer.created", "transfer.state_changed"}) {
        check(std::find(types.begin(), types.end(), t) != types.end(), std::string("event ") + t);
    }
}

void test_commands(Harness& h) {
    dibyt::cloud::CloudSync sync(h.agent_db, h.config());
    const auto t = h.add_transfer("t_commands", TransferState::kQueued);

    const auto pause = h.command("pause", t);
    check(round(sync) == ErrorCode::kOk, "pause round");
    check(h.state_of(t) == TransferState::kPaused, "pause ran through the same code as the CLI");
    check(h.cloud.states_of(pause) == std::vector<std::string>{"acknowledged", "completed"}, "pause acknowledged, then completed");

    // Delivered again (our answer was lost): never run twice, resend the result.
    h.set_state(t, TransferState::kQueued);
    {
        std::lock_guard lock(h.cloud.mutex);
        auto again = json::parse(R"({"type":"pause","state":"delivered"})");
        again["id"] = pause;
        again["transfer_id"] = t.value();
        again["target_device_id"] = h.device_id;
        again["expires_at"] = contract::format_timestamp(std::chrono::system_clock::now() + std::chrono::minutes(5));
        h.cloud.queued.push_back(again);
    }
    check(round(sync) == ErrorCode::kOk, "duplicate round");
    check(h.state_of(t) == TransferState::kQueued, "a duplicate command is not executed again");
    check(h.cloud.states_of(pause).back() == "completed", "the stored result is reported again");

    const auto expired = h.command("pause", t, -5);
    const auto stranger = h.command("pause", t, 600, contract::generate_id(contract::IdKind::kDevice));
    const auto unknown = h.command("pause", SessionId(contract::generate_id(contract::IdKind::kTransfer)));
    const auto not_applicable = h.command("resume", t);
    check(round(sync) == ErrorCode::kOk, "rejections round");
    check(h.cloud.states_of(expired) == std::vector<std::string>{"expired"}, "expired command refused");
    check(h.cloud.states_of(stranger) == std::vector<std::string>{"rejected"}, "command for another device refused");
    check(h.cloud.states_of(unknown) == std::vector<std::string>{"rejected"}, "unknown transfer refused");
    check(h.cloud.states_of(not_applicable) == std::vector<std::string>{"rejected"}, "resume of a queued transfer refused");
    check(h.state_of(t) == TransferState::kQueued, "refused commands change nothing");

    // Resume of a server download needs the source token; without one it fails honestly.
    h.set_state(t, TransferState::kPaused);
    const auto no_token = h.command("resume", t);
    check(round(sync) == ErrorCode::kOk, "resume without token round");
    check(h.cloud.states_of(no_token) == std::vector<std::string>{"acknowledged", "failed"}, "resume without token fails");

    const auto cancel = h.command("cancel", t);
    check(round(sync) == ErrorCode::kOk, "cancel round");
    check(h.state_of(t) == TransferState::kCanceled, "cancel applied");
    check(h.cloud.states_of(cancel) == std::vector<std::string>{"acknowledged", "completed"}, "cancel completed");
}

// The agent stopped after it accepted a resume but before the download started.
void test_interrupted_resume(Harness& h) {
    const auto t = h.add_transfer("t_interrupted", TransferState::kPaused);
    const auto id = contract::generate_id(contract::IdKind::kCommand);
    const json record = {{"type", "resume"}, {"transfer_id", t.value()}, {"state", "acknowledged"},
                         {"reported", "acknowledged"}, {"code", ""}, {"message", ""}, {"updated", 0}};
    check(h.agent_db.set_metadata("cloud:command:" + id, record.dump()) == ErrorCode::kOk, "store command");
    dibyt::cloud::CloudSync restarted(h.agent_db, h.config());
    check(round(restarted) == ErrorCode::kOk, "round after the restart");
    check(h.cloud.states_of(id) == std::vector<std::string>{"failed"}, "an interrupted resume does not stay open");
}

// A real download from a data-plane server: paused, then resumed by a cloud command.
void test_resume_runs_download(Harness& h) {
    const fs::path src = h.work / "resume_src";
    fs::create_directories(src);
    {
        std::mt19937 rng(7);
        std::ofstream out(src / "big.bin", std::ios::binary);
        std::vector<char> block(1 << 20);
        for (int i = 0; i < 8; ++i) {
            for (auto& c : block) c = static_cast<char>(rng());
            out.write(block.data(), static_cast<std::streamsize>(block.size()));
        }
    }
    storage::Database server_db;
    check(server_db.open(h.work / "server.db") == ErrorCode::kOk, "server db");
    dibyt::manifest::Manifest m;
    check(dibyt::manifest::build_collection_manifest(src, "resume", {}, m) == ErrorCode::kOk, "scan");
    storage::CollectionRecord col;
    col.id = dibyt::core::CollectionId(contract::generate_id(contract::IdKind::kCollection));
    col.name = "resume";
    col.root_path = fs::weakly_canonical(src).string();
    col.total_size_bytes = m.total_size_bytes;
    col.file_count = m.files.size();
    check(server_db.insert_collection(col) == ErrorCode::kOk, "server collection");
    storage::ManifestRecord rec;
    rec.id = contract::generate_id(contract::IdKind::kManifest);
    rec.collection_id = col.id;
    rec.version = 1;
    rec.total_size_bytes = m.total_size_bytes;
    rec.file_count = m.files.size();
    std::vector<storage::ManifestFileRecord> files;
    for (const auto& f : m.files) files.push_back({f.id, f.relative_path, f.size_bytes, f.sha256_hex});
    check(server_db.insert_manifest(rec, files) == ErrorCode::kOk, "server manifest");
    dibyt::server::ServerConfig server_config;
    server_config.authenticate = [](std::string_view token) { return token == kSourceToken; };
    server_config.port = 0;
    server_config.tls = dibyt::test::server_tls(h.work / "tls");
    dibyt::server::DataPlaneServer server(server_db, server_config);
    check(server.start() == ErrorCode::kOk, "data-plane server");

    // Start the download and pause it part way.
    const fs::path dest = h.work / "resume_dest";
    SessionId id;
    {
        storage::Database db;
        fs::create_directories(dest / ".dibyt-staging");
        check(db.open(dibyt::local::transfer_db_path(dest)) == ErrorCode::kOk, "receiver db");
        dibyt::transfer::EngineConfig ec;
        ec.num_workers = 1;
        ec.chunk_size_bytes = 65536;
        dibyt::transfer::TransferEngine engine(db, ec);
        std::thread pauser([&] {
            while (engine.bytes_transferred() < (1u << 20)) std::this_thread::sleep_for(std::chrono::microseconds(200));
            engine.request_pause();
        });
        dibyt::transfer::RemoteEndpoint ep;
        ep.port = server.port();
        ep.token = kSourceToken;
        dibyt::manifest::Manifest got;
        check(engine.execute_remote_transfer(ep, col.id.value(), dest, got) == ErrorCode::kOk, "first part");
        pauser.join();
        id = engine.last_transfer_id();
        check(dibyt::local::register_transfer(h.agent_db, id, dest) == ErrorCode::kOk, "register");
    }
    check(h.state_of(id) == TransferState::kPaused, "download paused");

    auto config = h.config();
    config.source_token = kSourceToken;
    dibyt::cloud::CloudSync sync(h.agent_db, config);
    const auto resume = h.command("resume", id);
    check(round(sync) == ErrorCode::kOk, "resume round");
    sync.wait_for_jobs();
    check(h.state_of(id) == TransferState::kCompleted, "the resumed download finished");
    check(fs::file_size(dest / "big.bin") == 8u << 20, "file complete");
    check(round(sync) == ErrorCode::kOk, "report round");
    check(h.cloud.states_of(resume) == std::vector<std::string>{"acknowledged", "completed"}, "resume completed");
    {
        std::lock_guard lock(h.cloud.mutex);
        const auto& first = *std::find_if(h.cloud.transfers.begin(), h.cloud.transfers.end(),
                                          [&](const json& r) { return r["id"] == id.value(); });
        check(first["bytes_verified"] == 0 && first["bytes_durable"] >= 1u << 20,
              "progress inside an unfinished file is reported");
    }
    server.stop();
}

void test_outage_and_limits(Harness& h) {
    const auto t = h.add_transfer("t_outage", TransferState::kQueued);
    {
        dibyt::cloud::CloudSync sync(h.agent_db, h.config(3));
        check(round(sync) == ErrorCode::kOk, "online round");
        {
            std::lock_guard lock(h.cloud.mutex);
            h.cloud.down = true;
        }
        // Local activity while the cloud is down is recorded, with a bounded queue.
        for (auto s : {TransferState::kPaused, TransferState::kQueued, TransferState::kPaused, TransferState::kQueued,
                       TransferState::kCanceled}) {
            h.set_state(t, s);
            check(round(sync) == ErrorCode::kNetworkError, "round during the outage fails");
        }
        const auto status = dibyt::cloud::read_status(h.agent_db);
        check(!status.last_error.empty(), "status shows the error");
        check(status.pending_events <= 3, "event queue is bounded");
    }
    // A new process (restart) sends what was kept once the cloud is back.
    dibyt::cloud::CloudSync restarted(h.agent_db, h.config(3));
    size_t before = 0;
    {
        std::lock_guard lock(h.cloud.mutex);
        h.cloud.down = false;
        before = h.cloud.events.size();
    }
    check(round(restarted) == ErrorCode::kOk, "round after the outage");
    const auto status = dibyt::cloud::read_status(h.agent_db);
    check(status.last_error.empty() && !status.last_success.empty() && status.pending_events == 0, "status recovered");
    std::lock_guard lock(h.cloud.mutex);
    check(h.cloud.transfers.back()["state"] == "canceled", "latest snapshot sent after the outage");
    check(h.cloud.events.size() - before == 3, "the newest queued events were kept");
    check(h.cloud.events.back()["data"]["state"] == "canceled", "the newest event is last");

    // Sequence numbers keep going up across restarts; IDs are unique.
    std::set<std::string> ids;
    uint64_t last = 0;
    for (const auto& e : h.cloud.events) {
        check(e["sequence"].get<uint64_t>() > last, "sequence increases");
        last = e["sequence"].get<uint64_t>();
        ids.insert(e["id"].get<std::string>());
    }
    check(ids.size() == h.cloud.events.size(), "event ids are unique");
}

void test_unreachable_and_revoked(Harness& h) {
    auto config = h.config();
    {
        dibyt::test::FakeHttpServer closed([](const dibyt::test::FakeRequest&) { return std::string(); });
        check(closed.start(), "temp server");
        config.url.port = closed.port();
    } // stopped: nothing listens on that port now
    dibyt::cloud::CloudSync offline(h.agent_db, config);
    check(round(offline) == ErrorCode::kNetworkError, "unreachable cloud is a network error");

    {
        std::lock_guard lock(h.cloud.mutex);
        h.cloud.credential = "rotated";
    }
    dibyt::cloud::CloudSync revoked(h.agent_db, h.config());
    check(round(revoked) == ErrorCode::kUnauthorized, "revoked credential detected");
    std::atomic<bool> stop{false};
    const auto started = std::chrono::steady_clock::now();
    revoked.run(stop); // must return by itself
    check(std::chrono::steady_clock::now() - started < std::chrono::seconds(10), "run stops on a revoked credential");
}

} // namespace

int main() {
    check(dibyt::networking::init_network_subsystem(), "network init");
    Harness h;
    h.work = fs::temp_directory_path() / ("dibyt_cloud_sync_" + std::to_string(std::random_device{}()));
    fs::create_directories(h.work);
    check(h.http.start(), "fake cloud");
    check(h.agent_db.open(h.work / "agent.db") == ErrorCode::kOk, "agent db");

    test_reports(h);
    test_commands(h);
    test_interrupted_resume(h);
    test_resume_runs_download(h);
    test_outage_and_limits(h);
    test_unreachable_and_revoked(h);

    h.http.stop();
    h.agent_db.close();
    std::error_code ec;
    fs::remove_all(h.work, ec);
    std::cout << "test_cloud_sync: all checks passed\n";
    return 0;
}
