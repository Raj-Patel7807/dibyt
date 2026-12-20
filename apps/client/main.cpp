#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <iostream>
#include <filesystem>
#include <fstream>
#include <thread>
#include <vector>
#include <nlohmann/json.hpp>

#include "cli_parser.hpp"
#include "common/config.hpp"
#include "common/contracts.hpp"
#include "common/home.hpp"
#include "common/json.hpp"
#include "common/local_state.hpp"
#include "common/cloud_sync.hpp"
#include "common/networking/http_client.hpp"
#include "common/networking/tcp.hpp"
#include "common/networking/tls.hpp"
#include "common/version.hpp"
#include "common/manifest/manifest.hpp"
#include "common/storage/database.hpp"
#include "common/transfer/engine.hpp"

namespace {

struct PublishResult {
    std::string collection_id;
    std::string manifest_id;
    uint32_t version{1};
};

// Records the scanned manifest in the local state database so dibyt-server can serve
// it. Without --collection a new collection is created; with it, the manifest becomes
// the next version of that collection. All writes commit atomically.
dibyt::core::ErrorCode persist_manifest(const std::string& db_path,
                                        const std::string& existing_collection,
                                        const std::string& root_path,
                                        const dibyt::manifest::Manifest& manifest,
                                        PublishResult& out, std::string& out_error) {
    using dibyt::core::ErrorCode;
    using dibyt::core::contract::IdKind;

    dibyt::storage::Database db;
    if (auto err = db.open(db_path); err != ErrorCode::kOk) {
        out_error = "cannot open state database " + db_path;
        return err;
    }

    dibyt::storage::Transaction tx(db);
    if (existing_collection.empty()) {
        dibyt::storage::CollectionRecord col;
        col.id = dibyt::core::CollectionId(dibyt::core::contract::generate_id(IdKind::kCollection));
        col.name = manifest.collection_name;
        col.root_path = root_path;
        col.total_size_bytes = manifest.total_size_bytes;
        col.file_count = manifest.files.size();
        col.created_at = manifest.created_epoch_sec;
        if (auto err = db.insert_collection(col); err != ErrorCode::kOk) {
            out_error = "cannot record collection";
            return err;
        }
        out.collection_id = col.id.value();
        out.version = 1;
    } else {
        if (!dibyt::core::contract::is_valid_id(IdKind::kCollection, existing_collection)) {
            out_error = "--collection is not a valid collection id";
            return ErrorCode::kInvalidArgument;
        }
        dibyt::storage::CollectionRecord col;
        if (auto err = db.get_collection(dibyt::core::CollectionId(existing_collection), col);
            err != ErrorCode::kOk) {
            out_error = "collection " + existing_collection + " not found";
            return err;
        }
        if (std::filesystem::path(col.root_path) != std::filesystem::path(root_path)) {
            out_error = "collection " + existing_collection + " is published from " + col.root_path;
            return ErrorCode::kConflict;
        }
        dibyt::storage::ManifestRecord latest;
        if (auto err = db.get_latest_manifest(col.id, latest); err == ErrorCode::kOk) {
            out.version = latest.version + 1;
        } else if (err == ErrorCode::kNotFound) {
            out.version = 1;
        } else {
            out_error = "cannot read latest manifest";
            return err;
        }
        out.collection_id = existing_collection;
    }

    dibyt::storage::ManifestRecord rec;
    rec.id = dibyt::core::contract::generate_id(IdKind::kManifest);
    rec.collection_id = dibyt::core::CollectionId(out.collection_id);
    rec.version = out.version;
    rec.total_size_bytes = manifest.total_size_bytes;
    rec.file_count = manifest.files.size();
    rec.created_at = manifest.created_epoch_sec;

    std::vector<dibyt::storage::ManifestFileRecord> files;
    files.reserve(manifest.files.size());
    for (const auto& f : manifest.files) {
        files.push_back({f.id, f.relative_path, f.size_bytes, f.sha256_hex});
    }
    if (auto err = db.insert_manifest(rec, files); err != ErrorCode::kOk) {
        out_error = "cannot record manifest";
        return err;
    }
    if (auto err = tx.commit(); err != ErrorCode::kOk) {
        out_error = "cannot commit manifest";
        return err;
    }
    out.manifest_id = rec.id;
    return ErrorCode::kOk;
}

// Reads the access token: first non-empty, non-comment line of --token-file, or the
// DIBYT_ACCESS_TOKEN environment variable. The token is never printed.
bool read_token(const std::string& token_file, std::string& out, std::string& error) {
    if (token_file.empty()) {
        out = dibyt::observability::get_env_var("DIBYT_ACCESS_TOKEN").value_or("");
    } else {
        std::ifstream in(token_file);
        if (!in) {
            error = "cannot read token file " + token_file;
            return false;
        }
        std::string line;
        while (out.empty() && std::getline(in, line)) {
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) {
                line.pop_back();
            }
            const auto start = line.find_first_not_of(" \t");
            if (start != std::string::npos && line[start] != '#') {
                out = line.substr(start);
            }
        }
    }
    if (out.empty()) {
        error = "no access token: use --token-file or set DIBYT_ACCESS_TOKEN";
        return false;
    }
    return true;
}

dibyt::cli::ExitCode exit_code_for(dibyt::core::ErrorCode err) {
    using dibyt::core::ErrorCode;
    switch (err) {
        case ErrorCode::kNetworkError:
        case ErrorCode::kRateLimited:
        case ErrorCode::kUnauthorized:
        case ErrorCode::kProtocolViolation:
        case ErrorCode::kNotFound:
            return dibyt::cli::ExitCode::kNetworkFailure;
        case ErrorCode::kIntegrityMismatch:
        case ErrorCode::kSourceMutated:
        case ErrorCode::kSecurityViolation:
            return dibyt::cli::ExitCode::kIntegrityFailure;
        default:
            return dibyt::cli::ExitCode::kStorageError;
    }
}

std::atomic<bool> g_interrupted{false};
static_assert(std::atomic<bool>::is_always_lock_free, "signal handler needs a lock-free flag");

extern "C" void on_interrupt(int /*signum*/) {
    g_interrupted.store(true);
}

// Runs a transfer; Ctrl+C asks the engine to pause (checkpoint, then stop cleanly).
template <typename Work>
dibyt::core::ErrorCode run_pausable(dibyt::transfer::TransferEngine& engine, Work work) {
    g_interrupted = false;
    const auto previous = std::signal(SIGINT, on_interrupt);
    std::atomic<bool> done{false};
    std::thread watcher([&] {
        while (!done.load()) {
            if (g_interrupted.load()) {
                engine.request_pause();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    });
    const auto err = work();
    done = true;
    watcher.join();
    std::signal(SIGINT, previous);
    return err;
}

// Prints the result of fetch/resume and returns the process exit code.
int report_transfer(const dibyt::transfer::TransferEngine& engine, dibyt::core::ErrorCode err,
                    const dibyt::manifest::Manifest& manifest, const dibyt::cli::CommandOptions& opts) {
    using dibyt::transfer::TransferOutcome;
    const std::string id = engine.last_transfer_id().value();
    if (err != dibyt::core::ErrorCode::kOk) {
        std::cerr << "Transfer failed: " << dibyt::core::error_code_to_string(err);
        if (!engine.last_remote_error().empty()) {
            std::cerr << " (" << engine.last_remote_error() << ")";
        }
        std::cerr << "\n";
        if (!id.empty()) {
            std::cerr << "Verified progress is kept. Retry with: dibyt resume --transfer " << id
                      << " --dest " << opts.dest_dir << "\n";
        }
        return static_cast<int>(exit_code_for(err));
    }

    const auto outcome = engine.last_outcome();
    const char* status = outcome == TransferOutcome::kPaused     ? "paused"
                         : outcome == TransferOutcome::kCanceled ? "canceled"
                                                                 : "completed";
    if (opts.json) {
        std::cout << "{\n"
                  << "  \"status\": \"" << status << "\",\n"
                  << "  \"transfer_id\": \"" << id << "\",\n"
                  << "  \"files_transferred\": " << manifest.files.size() << ",\n"
                  << "  \"bytes_transferred\": " << manifest.total_size_bytes << ",\n"
                  << "  \"bytes_downloaded\": " << engine.bytes_transferred() << ",\n"
                  << "  \"destination\": " << dibyt::json::quote(opts.dest_dir) << "\n"
                  << "}\n";
    } else if (outcome == TransferOutcome::kCompleted) {
        std::cout << "Transfer complete: " << manifest.files.size() << " files ("
                  << manifest.total_size_bytes << " bytes) written to " << opts.dest_dir << "\n";
    } else if (outcome == TransferOutcome::kPaused) {
        std::cout << "Transfer " << id << " paused. Continue with: dibyt resume --transfer " << id
                  << " --dest " << opts.dest_dir << "\n";
    } else {
        std::cout << "Transfer " << id << " canceled; partial files deleted.\n";
    }
    if (outcome == TransferOutcome::kPaused) {
        return static_cast<int>(dibyt::cli::ExitCode::kPaused);
    }
    if (outcome == TransferOutcome::kCanceled) {
        return static_cast<int>(dibyt::cli::ExitCode::kCanceled);
    }
    return static_cast<int>(dibyt::cli::ExitCode::kSuccess);
}

// Records each started transfer in the agent database (when there is one) so that
// `dibyt transfers` and the local API can find it later, even after a crash.
dibyt::transfer::EngineConfig engine_config(const dibyt::cli::CommandOptions& opts,
                                            dibyt::storage::Database* agent_db) {
    dibyt::transfer::EngineConfig config;
    config.num_workers = opts.workers;
    config.overwrite_policy = opts.overwrite ? dibyt::transfer::OverwritePolicy::kOverwrite
                                             : dibyt::transfer::OverwritePolicy::kDisallow;
    const std::string dest = opts.dest_dir;
    config.only_paths = opts.files;
    config.on_started = [dest, agent_db](const dibyt::core::SessionId& id) {
        if (agent_db != nullptr && dibyt::local::register_transfer(*agent_db, id, dest) != dibyt::core::ErrorCode::kOk) {
            std::cerr << "Warning: could not record the transfer in the agent database\n";
        }
        std::cerr << "Transfer " << id.value() << " started (pause: dibyt pause --transfer " << id.value() << ")\n";
    };
    return config;
}

constexpr int kOk = 0;

int exit_with(dibyt::cli::ExitCode code) {
    return static_cast<int>(code);
}

// Opens the agent database: --db if given, else the agent home's. With `create`
// the home is initialised first (publish and fetch); otherwise it must exist.
int open_agent_db(const dibyt::cli::CommandOptions& opts, bool create, dibyt::storage::Database& db) {
    std::filesystem::path path = opts.db_path;
    if (path.empty()) {
        const auto root = dibyt::home::resolve(opts.home);
        if (create) {
            bool created = false;
            std::string error;
            if (dibyt::home::init(root, created, error) != dibyt::core::ErrorCode::kOk) {
                std::cerr << "Error: " << error << "\n";
                return exit_with(dibyt::cli::ExitCode::kStorageError);
            }
        } else if (std::error_code ec; !std::filesystem::exists(dibyt::home::paths_for(root).config, ec)) {
            std::cerr << "Error: no agent home at " << root.string() << ". Run 'dibyt init' first.\n";
            return exit_with(dibyt::cli::ExitCode::kUsageError);
        }
        path = dibyt::home::paths_for(root).db;
    }
    if (auto err = db.open(path); err != dibyt::core::ErrorCode::kOk) {
        std::cerr << "Error: cannot open database " << path.string() << ": "
                  << dibyt::core::error_code_to_string(err) << "\n";
        return exit_with(dibyt::cli::ExitCode::kStorageError);
    }
    return kOk;
}

// `dibyt cloud link|status|unlink`. Linking checks the credential with one heartbeat
// before anything is saved, so a typo never leaves a half-linked agent.
int run_cloud(const dibyt::cli::CommandOptions& opts) {
    namespace net = dibyt::networking;
    using dibyt::core::ErrorCode;
    const auto root = dibyt::home::resolve(opts.home);
    const auto paths = dibyt::home::paths_for(root);
    dibyt::home::HomeConfig config;
    std::string error;
    if (std::error_code ec; !std::filesystem::exists(paths.config, ec)) {
        std::cerr << "Error: no agent home at " << root.string() << ". Run 'dibyt init' first.\n";
        return exit_with(dibyt::cli::ExitCode::kUsageError);
    }
    if (dibyt::home::load_config(root, config, error) != ErrorCode::kOk) {
        std::cerr << "Error: " << error << "\n";
        return exit_with(dibyt::cli::ExitCode::kUsageError);
    }
    const std::string& word = opts.args[0];

    if (word == "unlink") {
        config.cloud_url.clear();
        config.cloud_device_id.clear();
        config.cloud_ca_file.clear();
        std::error_code ec;
        std::filesystem::remove(paths.cloud_credential, ec);
        if (dibyt::home::save_config(root, config) != ErrorCode::kOk) {
            std::cerr << "Error: cannot write the config file\n";
            return exit_with(dibyt::cli::ExitCode::kStorageError);
        }
        std::cout << "Cloud link removed. Local mode keeps working. Restart dibyt-server.\n";
        return exit_with(dibyt::cli::ExitCode::kSuccess);
    }

    if (word == "status") {
        dibyt::storage::Database db;
        if (int rc = open_agent_db(opts, false, db); rc != kOk) {
            return rc;
        }
        const auto status = dibyt::cloud::read_status(db);
        const bool linked = !config.cloud_url.empty();
        if (opts.json) {
            std::cout << "{\"linked\":" << (linked ? "true" : "false")
                      << ",\"url\":" << dibyt::json::quote(config.cloud_url)
                      << ",\"device_id\":" << dibyt::json::quote(config.cloud_device_id)
                      << ",\"last_success\":" << dibyt::json::quote(status.last_success)
                      << ",\"last_error\":" << dibyt::json::quote(status.last_error)
                      << ",\"pending_events\":" << status.pending_events
                      << ",\"open_commands\":" << status.open_commands << "}\n";
        } else if (!linked) {
            std::cout << "Not linked to a cloud (local mode). Use 'dibyt cloud link' to link.\n";
        } else {
            std::cout << "Cloud:          " << config.cloud_url << "\nDevice:         " << config.cloud_device_id
                      << "\nLast sync:      " << (status.last_success.empty() ? "never" : status.last_success)
                      << "\nLast error:     " << (status.last_error.empty() ? "none" : status.last_error)
                      << "\nQueued events:  " << status.pending_events
                      << "\nOpen commands:  " << status.open_commands << "\n";
        }
        return exit_with(dibyt::cli::ExitCode::kSuccess);
    }

    // link
    net::HttpUrl url;
    if (net::parse_http_url(opts.cloud_url, url, error) != ErrorCode::kOk) {
        std::cerr << "Error: " << error << "\n";
        return exit_with(dibyt::cli::ExitCode::kUsageError);
    }
    if (url.tls && !net::tls_supported()) {
        std::cerr << "Error: this build has no TLS support (OpenSSL was missing at build time)\n";
        return exit_with(dibyt::cli::ExitCode::kUsageError);
    }
    if (!dibyt::core::contract::is_valid_id(dibyt::core::contract::IdKind::kDevice, opts.device_id)) {
        std::cerr << "Error: --device must look like dev_<26 characters>\n";
        return exit_with(dibyt::cli::ExitCode::kUsageError);
    }
    std::string credential;
    if (!opts.credential_file.empty()) {
        if (dibyt::home::read_token(opts.credential_file, credential) != ErrorCode::kOk) {
            std::cerr << "Error: cannot read a credential from " << opts.credential_file << "\n";
            return exit_with(dibyt::cli::ExitCode::kUsageError);
        }
    } else {
        credential = dibyt::observability::get_env_var("DIBYT_DEVICE_CREDENTIAL").value_or("");
    }
    if (credential.empty()) {
        std::cerr << "Error: no device credential: use --credential-file or set DIBYT_DEVICE_CREDENTIAL\n";
        return exit_with(dibyt::cli::ExitCode::kUsageError);
    }
    if (!net::init_network_subsystem()) {
        std::cerr << "Error: cannot initialise networking\n";
        return exit_with(dibyt::cli::ExitCode::kNetworkFailure);
    }
    net::HttpClientConfig http;
    http.ca_file = opts.ca_file;
    http.timeout = std::chrono::milliseconds(15000);
    net::HttpResponse response;
    const std::string body = std::string("{\"agent_version\":") + dibyt::json::quote(dibyt::core::kProductVersion) + "}";
    const auto err = net::http_request(url, {"POST", "/api/v1/agent/heartbeat", credential, body}, http, response, error);
    net::shutdown_network_subsystem();
    if (err != ErrorCode::kOk) {
        std::cerr << "Error: cannot reach the cloud: " << error << "\n";
        return exit_with(dibyt::cli::ExitCode::kNetworkFailure);
    }
    if (response.status != 200) {
        std::cerr << "Error: the cloud refused the credential (HTTP " << response.status
                  << "). Check --device and the credential shown on the website.\n";
        return exit_with(dibyt::cli::ExitCode::kUsageError);
    }
    if (response.body.find(opts.device_id) == std::string::npos) {
        std::cerr << "Error: the credential belongs to a different device than " << opts.device_id << "\n";
        return exit_with(dibyt::cli::ExitCode::kUsageError);
    }
    config.cloud_url = opts.cloud_url;
    config.cloud_device_id = opts.device_id;
    config.cloud_ca_file = opts.ca_file;
    if (dibyt::home::write_secret(paths.cloud_credential, credential) != ErrorCode::kOk ||
        dibyt::home::save_config(root, config) != ErrorCode::kOk) {
        std::cerr << "Error: cannot save the cloud link in " << root.string() << "\n";
        return exit_with(dibyt::cli::ExitCode::kStorageError);
    }
    std::cout << "Linked to " << opts.cloud_url << " as " << opts.device_id << ".\n"
              << "Restart dibyt-server to start syncing. Only metadata is sent, never file names or contents.\n";
    return exit_with(dibyt::cli::ExitCode::kSuccess);
}

// A share download keeps its grant token next to its state, so `dibyt resume` works
// without any token option. The file is owner-only and removed with the staging folder.
std::filesystem::path grant_file(const std::filesystem::path& dest) {
    return dest / ".dibyt-staging" / "grant_token";
}

struct ShareGrant {
    std::string host;
    uint16_t port{0};
    std::string collection_id;
    std::string collection_name;
    std::string token;
    std::string fingerprint;
};

// Asks the cloud to turn a share link into a short-lived grant for a direct download
// from the publisher's agent. Prints the cloud's reason when the link cannot be used.
int redeem_share(const dibyt::cli::CommandOptions& opts, ShareGrant& out) {
    namespace net = dibyt::networking;
    using dibyt::core::ErrorCode;
    std::string share = opts.share;
    if (const auto hash = share.find('#'); hash != std::string::npos) {
        share = share.substr(hash + 1);
    }
    const auto root = dibyt::home::resolve(opts.home);
    dibyt::home::HomeConfig home;
    std::string error;
    (void)dibyt::home::load_config(root, home, error); // no home is fine: a receiver needs no account
    const std::string cloud_url = !opts.cloud_url.empty() ? opts.cloud_url : home.cloud_url;
    if (cloud_url.empty()) {
        std::cerr << "Error: which cloud? Pass --cloud <https://...> (shown on the share page)\n";
        return exit_with(dibyt::cli::ExitCode::kUsageError);
    }
    net::HttpUrl url;
    if (net::parse_http_url(cloud_url, url, error) != ErrorCode::kOk) {
        std::cerr << "Error: " << error << "\n";
        return exit_with(dibyt::cli::ExitCode::kUsageError);
    }
    // A linked agent identifies itself; links that need a signed-in receiver require it.
    std::string credential;
    if (!home.cloud_url.empty() && home.cloud_url == cloud_url) {
        (void)dibyt::home::read_token(dibyt::home::paths_for(root).cloud_credential, credential);
    }
    net::HttpClientConfig http;
    http.ca_file = !opts.ca_file.empty() ? opts.ca_file : home.cloud_ca_file;
    http.timeout = std::chrono::milliseconds(15000);
    net::HttpResponse response;
    const std::string body = nlohmann::json{{"token", share}}.dump();
    if (net::http_request(url, {"POST", "/api/v1/public/shares/redeem", credential, body}, http, response, error) !=
        ErrorCode::kOk) {
        std::cerr << "Error: cannot reach the cloud: " << error << "\n";
        return exit_with(dibyt::cli::ExitCode::kNetworkFailure);
    }
    const auto reply = nlohmann::json::parse(response.body, nullptr, false);
    const auto text = [&reply](const char* key) {
        return reply.is_object() && reply.contains(key) && reply[key].is_string() ? reply[key].get<std::string>()
                                                                                 : std::string();
    };
    if (response.status != 201) {
        std::string reason = "HTTP " + std::to_string(response.status);
        if (reply.is_object() && reply.contains("error") && reply["error"].is_object() &&
            reply["error"].contains("message") && reply["error"]["message"].is_string()) {
            reason = reply["error"]["message"].get<std::string>();
        }
        std::cerr << "Error: the share link cannot be used: " << reason << "\n";
        return exit_with(response.status == 409 ? dibyt::cli::ExitCode::kNetworkFailure
                                                : dibyt::cli::ExitCode::kUsageError);
    }
    const std::string endpoint = text("source_endpoint");
    out.collection_id = text("collection_id");
    out.collection_name = text("collection_name");
    out.token = text("grant_token");
    if (dibyt::networking::data_plane_tls_supported() &&
        !dibyt::networking::parse_fingerprint(text("source_fingerprint"), out.fingerprint)) {
        std::cerr << "Error: the publisher's agent has not reported a TLS fingerprint yet; ask the publisher "
                     "to update and restart dibyt-server\n";
        return exit_with(dibyt::cli::ExitCode::kNetworkFailure);
    }
    const auto colon = std::min(endpoint.rfind(':'), endpoint.size());
    uint32_t port = 0;
    const char* end = endpoint.data() + endpoint.size();
    const auto [ptr, ec] = std::from_chars(endpoint.data() + std::min(colon + 1, endpoint.size()), end, port);
    if (colon == endpoint.size() || ec != std::errc{} || ptr != end || port == 0 || port > 65535 || out.token.empty() ||
        !dibyt::core::contract::is_valid_id(dibyt::core::contract::IdKind::kCollection, out.collection_id)) {
        std::cerr << "Error: the cloud sent an incomplete grant\n";
        return exit_with(dibyt::cli::ExitCode::kNetworkFailure);
    }
    out.host = endpoint.substr(0, colon);
    if (out.host.size() > 2 && out.host.front() == '[' && out.host.back() == ']') {
        out.host = out.host.substr(1, out.host.size() - 2);
    }
    out.port = static_cast<uint16_t>(port);
    return kOk;
}

// True when something accepts TCP connections on host:port.
bool port_open(const std::string& host, uint16_t port) {
    dibyt::networking::TcpConnection conn;
    return dibyt::networking::TcpConnection::connect_to(host, port, std::chrono::milliseconds(500), conn) ==
           dibyt::core::ErrorCode::kOk;
}

// True when the local API answers GET /health with 200.
bool api_healthy(uint16_t port) {
    dibyt::networking::TcpConnection conn;
    if (dibyt::networking::TcpConnection::connect_to("127.0.0.1", port, std::chrono::milliseconds(500), conn) !=
        dibyt::core::ErrorCode::kOk) {
        return false;
    }
    const std::string request = "GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
    if (conn.send_all(std::span(reinterpret_cast<const uint8_t*>(request.data()), request.size())) !=
        dibyt::core::ErrorCode::kOk) {
        return false;
    }
    std::array<uint8_t, 64> buffer{};
    size_t got = 0;
    if (conn.recv_some(buffer, got) != dibyt::core::ErrorCode::kOk) {
        return false;
    }
    return std::string_view(reinterpret_cast<const char*>(buffer.data()), got).starts_with("HTTP/1.1 200");
}

std::string human_bytes(uint64_t bytes) {
    const char* units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    double value = static_cast<double>(bytes);
    size_t unit = 0;
    while (value >= 1024.0 && unit + 1 < std::size(units)) {
        value /= 1024.0;
        ++unit;
    }
    char text[32];
    std::snprintf(text, sizeof(text), unit == 0 ? "%.0f %s" : "%.1f %s", value, units[unit]);
    return text;
}

void print_transfer(const dibyt::local::TransferView& t) {
    const auto& r = t.record;
    std::cout << r.id.value() << "  " << dibyt::core::contract::to_string(r.state) << "  "
              << human_bytes(t.progress.durable_bytes) << " / " << human_bytes(r.bytes_total) << " durable, "
              << t.progress.files_completed << "/" << r.files_total << " files verified\n"
              << "    source " << r.source << " -> " << t.destination.string() << "\n";
    if (!r.error_code.empty()) {
        std::cout << "    last error: " << r.error_code << "\n";
    }
    if (!r.requested_action.empty()) {
        std::cout << "    pending request: " << r.requested_action << "\n";
    }
}

} // namespace

// Thin CLI main dispatcher: parses arguments and delegates execution to library subsystems
int main(int argc, char* argv[]) {
    dibyt::cli::CommandOptions opts;
    std::string err_msg;

    auto exit_code = dibyt::cli::parse_arguments(argc, argv, opts, err_msg);
    if (exit_code != dibyt::cli::ExitCode::kSuccess) {
        std::cerr << "Error: " << err_msg << "\n";
        return static_cast<int>(exit_code);
    }

    if (opts.show_version) {
        if (opts.json) {
            std::cout << "{\n"
                      << "  \"product\": \"" << dibyt::core::kProductName << "\",\n"
                      << "  \"version\": \"" << dibyt::core::kProductVersion << "\"\n"
                      << "}\n";
        } else {
            std::cout << dibyt::core::kProductName << " v" << dibyt::core::kProductVersion << " — "
                      << dibyt::core::kProductTagline << "\n";
        }
        return static_cast<int>(dibyt::cli::ExitCode::kSuccess);
    }

    if (opts.show_help) {
        dibyt::cli::print_help(opts.command);
        return static_cast<int>(dibyt::cli::ExitCode::kSuccess);
    }

    // Command Dispatcher
    if (opts.command == "publish") {
        dibyt::manifest::ScannerOptions scan_opts;
        dibyt::manifest::Manifest manifest;
        auto scan_err = dibyt::manifest::build_collection_manifest(
            opts.path, opts.name, scan_opts, manifest
        );

        if (scan_err != dibyt::core::ErrorCode::kOk) {
            std::cerr << "Publish failed: " << dibyt::core::error_code_to_string(scan_err) << "\n";
            return static_cast<int>(dibyt::cli::ExitCode::kStorageError);
        }

        PublishResult published;
        {
            std::string db_path = opts.db_path;
            if (db_path.empty()) {
                const auto home_root = dibyt::home::resolve(opts.home);
                bool created = false;
                std::string home_error;
                if (dibyt::home::init(home_root, created, home_error) != dibyt::core::ErrorCode::kOk) {
                    std::cerr << "Publish failed: " << home_error << "\n";
                    return exit_with(dibyt::cli::ExitCode::kStorageError);
                }
                db_path = dibyt::home::paths_for(home_root).db.string();
            }
            std::error_code ec;
            const auto root = std::filesystem::weakly_canonical(opts.path, ec);
            std::string persist_error;
            auto persist_err = persist_manifest(db_path, opts.collection_id,
                                                ec ? opts.path : root.string(), manifest,
                                                published, persist_error);
            if (persist_err != dibyt::core::ErrorCode::kOk) {
                std::cerr << "Publish failed: " << persist_error << " ("
                          << dibyt::core::error_code_to_string(persist_err) << ")\n";
                return static_cast<int>(persist_err == dibyt::core::ErrorCode::kStorageError
                                            ? dibyt::cli::ExitCode::kStorageError
                                            : dibyt::cli::ExitCode::kUsageError);
            }
        }

        if (opts.json) {
            std::cout << "{\n"
                      << "  \"collection\": " << dibyt::json::quote(manifest.collection_name) << ",\n"
                      << "  \"collection_id\": \"" << published.collection_id << "\",\n"
                      << "  \"manifest_id\": \"" << published.manifest_id << "\",\n"
                      << "  \"version\": " << published.version << ",\n";
            std::cout << "  \"files_count\": " << manifest.files.size() << ",\n"
                      << "  \"total_bytes\": " << manifest.total_size_bytes << "\n"
                      << "}\n";
        } else {
            std::cout << "Published collection '" << manifest.collection_name << "': "
                      << manifest.files.size() << " files ("
                      << manifest.total_size_bytes << " bytes)\n";
            std::cout << "Collection " << published.collection_id << " manifest "
                      << published.manifest_id << " (version " << published.version << ")\n";
        }
        return static_cast<int>(dibyt::cli::ExitCode::kSuccess);
    }

    if (opts.command == "fetch") {
        const bool shared = !opts.share.empty();
        const bool remote = !opts.collection_id.empty() || shared;
        std::string token;
        std::string token_error;
        ShareGrant grant;
        if (shared) {
            if (!dibyt::networking::init_network_subsystem()) {
                std::cerr << "Error: cannot initialise networking\n";
                return exit_with(dibyt::cli::ExitCode::kNetworkFailure);
            }
            if (int rc = redeem_share(opts, grant); rc != kOk) {
                return rc;
            }
            token = grant.token;
            if (!opts.quiet) {
                std::cerr << "Downloading \"" << grant.collection_name << "\" directly from the publisher\n";
            }
        } else if (remote && !read_token(opts.token_file, token, token_error)) {
            std::cerr << "Error: " << token_error << "\n";
            return static_cast<int>(dibyt::cli::ExitCode::kUsageError);
        }

        dibyt::manifest::Manifest manifest;
        if (!remote) {
            dibyt::manifest::ScannerOptions scan_opts;
            auto scan_err = dibyt::manifest::build_collection_manifest(
                opts.path, "fetch_job", scan_opts, manifest
            );
            if (scan_err != dibyt::core::ErrorCode::kOk) {
                std::cerr << "Scan failed: " << dibyt::core::error_code_to_string(scan_err) << "\n";
                return static_cast<int>(dibyt::cli::ExitCode::kStorageError);
            }
        }

        dibyt::storage::Database db;
        if (auto db_err = db.open(dibyt::local::transfer_db_path(opts.dest_dir)); db_err != dibyt::core::ErrorCode::kOk) {
            std::cerr << "Cannot open state database " << dibyt::local::transfer_db_path(opts.dest_dir).string() << ": "
                      << dibyt::core::error_code_to_string(db_err) << "\n";
            return static_cast<int>(dibyt::cli::ExitCode::kStorageError);
        }

        dibyt::storage::Database agent_db;
        if (int rc = open_agent_db(opts, true, agent_db); rc != kOk) {
            return rc;
        }
        dibyt::transfer::TransferEngine engine(db, engine_config(opts, &agent_db));
        dibyt::core::ErrorCode transfer_err;
        if (remote) {
            if (!dibyt::networking::init_network_subsystem()) {
                std::cerr << "Error: cannot initialise networking\n";
                return static_cast<int>(dibyt::cli::ExitCode::kNetworkFailure);
            }
            dibyt::transfer::RemoteEndpoint endpoint;
            endpoint.host = shared ? grant.host : opts.host;
            endpoint.port = shared ? grant.port : opts.port;
            endpoint.token = token;
            endpoint.fingerprint = shared ? grant.fingerprint : opts.fingerprint;
            if (shared && dibyt::home::write_secret(grant_file(opts.dest_dir), token) != dibyt::core::ErrorCode::kOk) {
                std::cerr << "Warning: could not save the grant; 'dibyt resume' will need --token-file\n";
            }
            const std::string collection = shared ? grant.collection_id : opts.collection_id;
            transfer_err = run_pausable(engine, [&] {
                return engine.execute_remote_transfer(endpoint, collection, opts.dest_dir, manifest);
            });
            dibyt::networking::shutdown_network_subsystem();
        } else {
            transfer_err = run_pausable(engine, [&] {
                return engine.execute_local_parallel_transfer(opts.path, opts.dest_dir, manifest);
            });
        }
        db.close();
        return report_transfer(engine, transfer_err, manifest, opts);
    }

    if (opts.command == "pause" || opts.command == "cancel" || opts.command == "resume" ||
        opts.command == "retry") {
        if (!dibyt::core::contract::is_valid_id(dibyt::core::contract::IdKind::kTransfer, opts.transfer_id)) {
            std::cerr << "Error: --transfer must be a transfer id (trf_...)\n";
            return exit_with(dibyt::cli::ExitCode::kUsageError);
        }
        const dibyt::core::SessionId id(opts.transfer_id);
        // The agent database knows where each transfer it started lives.
        dibyt::storage::Database agent_db;
        std::error_code ec;
        const bool home_exists =
            std::filesystem::exists(dibyt::home::paths_for(dibyt::home::resolve(opts.home)).config, ec);
        const bool have_agent_db =
            (home_exists || !opts.db_path.empty()) && open_agent_db(opts, false, agent_db) == kOk;
        if (opts.dest_dir.empty()) {
            std::filesystem::path known;
            if (!have_agent_db || dibyt::local::find_destination(agent_db, id, known) != dibyt::core::ErrorCode::kOk) {
                std::cerr << "Error: transfer " << opts.transfer_id
                          << " is not known to this agent home; pass --dest <folder>\n";
                return exit_with(dibyt::cli::ExitCode::kUsageError);
            }
            opts.dest_dir = known.string();
        }
        if (!std::filesystem::exists(dibyt::local::transfer_db_path(opts.dest_dir))) {
            std::cerr << "Error: no transfers are recorded in " << opts.dest_dir << "\n";
            return exit_with(dibyt::cli::ExitCode::kUsageError);
        }
        dibyt::storage::Database db;
        if (auto db_err = db.open(dibyt::local::transfer_db_path(opts.dest_dir)); db_err != dibyt::core::ErrorCode::kOk) {
            std::cerr << "Cannot open state database: " << dibyt::core::error_code_to_string(db_err) << "\n";
            return exit_with(dibyt::cli::ExitCode::kStorageError);
        }

        if (opts.command == "pause" || opts.command == "cancel") {
            std::string message;
            const auto err = dibyt::transfer::TransferEngine::request_control(db, id, opts.dest_dir,
                                                                             opts.command, message);
            std::cout << "Transfer " << opts.transfer_id << ": " << message << "\n";
            return err == dibyt::core::ErrorCode::kOk ? exit_with(dibyt::cli::ExitCode::kSuccess)
                                                      : exit_with(dibyt::cli::ExitCode::kUsageError);
        }

        dibyt::storage::TransferRecord record;
        if (db.get_transfer(id, record) != dibyt::core::ErrorCode::kOk) {
            std::cerr << "Error: transfer " << opts.transfer_id << " not found in " << opts.dest_dir << "\n";
            return exit_with(dibyt::cli::ExitCode::kUsageError);
        }
        if (opts.command == "retry" && record.state != dibyt::core::contract::TransferState::kFailed) {
            std::cerr << "Error: only a failed transfer can be retried; this one is "
                      << dibyt::core::contract::to_string(record.state) << " (use 'dibyt resume')\n";
            return exit_with(dibyt::cli::ExitCode::kUsageError);
        }
        if (have_agent_db) {
            (void)dibyt::local::register_transfer(agent_db, id, opts.dest_dir);
        }
        std::string token;
        std::string token_error;
        const bool remote = !record.manifest_id.empty();
        // A share download saved its grant; use it when no token is given.
        const bool have_grant = opts.token_file.empty() &&
                                dibyt::observability::get_env_var("DIBYT_ACCESS_TOKEN").value_or("").empty() &&
                                dibyt::home::read_token(grant_file(opts.dest_dir), token) == dibyt::core::ErrorCode::kOk;
        if (remote && !have_grant && !read_token(opts.token_file, token, token_error)) {
            std::cerr << "Error: " << token_error << "\n";
            return exit_with(dibyt::cli::ExitCode::kUsageError);
        }
        if (remote && !dibyt::networking::init_network_subsystem()) {
            std::cerr << "Error: cannot initialise networking\n";
            return exit_with(dibyt::cli::ExitCode::kNetworkFailure);
        }
        dibyt::transfer::TransferEngine engine(db, engine_config(opts, nullptr));
        dibyt::manifest::Manifest manifest;
        const auto err = run_pausable(engine, [&] {
            return engine.resume_transfer(id, opts.dest_dir, token, manifest);
        });
        if (remote) {
            dibyt::networking::shutdown_network_subsystem();
        }
        if (err == dibyt::core::ErrorCode::kConflict) {
            std::cerr << "Cannot resume " << opts.transfer_id << ": it is completed, canceled, "
                      << "or running in another process.\n";
            return exit_with(dibyt::cli::ExitCode::kUsageError);
        }
        db.close();
        return report_transfer(engine, err, manifest, opts);
    }

    if (opts.command == "init") {
        const auto root = dibyt::home::resolve(opts.home);
        bool created = false;
        std::string error;
        if (dibyt::home::init(root, created, error) != dibyt::core::ErrorCode::kOk) {
            std::cerr << "Error: " << error << "\n";
            return exit_with(dibyt::cli::ExitCode::kStorageError);
        }
        dibyt::storage::Database db;
        if (int rc = open_agent_db(opts, false, db); rc != kOk) {
            return rc;
        }
        const auto paths = dibyt::home::paths_for(root);
        if (opts.json) {
            std::cout << "{\"home\":" << dibyt::json::quote(paths.root.string())
                      << ",\"config\":" << dibyt::json::quote(paths.config.string())
                      << ",\"token_file\":" << dibyt::json::quote(paths.token.string())
                      << ",\"database\":" << dibyt::json::quote(paths.db.string())
                      << ",\"created\":" << (created ? "true" : "false") << "}\n";
        } else {
            std::cout << "Agent home " << (created ? "created" : "already set up") << " at " << paths.root.string()
                      << "\n  config:   " << paths.config.string()
                      << "\n  token:    " << paths.token.string() << " (secret: share it only with recipients)"
                      << "\n  database: " << paths.db.string()
                      << "\nNext: dibyt publish --path <folder>, then run dibyt-server.\n";
        }
        return exit_with(dibyt::cli::ExitCode::kSuccess);
    }

    if (opts.command == "config") {
        const auto root = dibyt::home::resolve(opts.home);
        if (!std::filesystem::exists(dibyt::home::paths_for(root).config)) {
            std::cerr << "Error: no agent home at " << root.string() << ". Run 'dibyt init' first.\n";
            return exit_with(dibyt::cli::ExitCode::kUsageError);
        }
        dibyt::home::HomeConfig config;
        std::string error;
        if (dibyt::home::load_config(root, config, error) != dibyt::core::ErrorCode::kOk) {
            std::cerr << "Error: " << error << "\n";
            return exit_with(dibyt::cli::ExitCode::kUsageError);
        }
        if (opts.args[0] == "set") {
            if (dibyt::home::set_value(config, opts.args[1], opts.args[2], error) != dibyt::core::ErrorCode::kOk) {
                std::cerr << "Error: " << error << "\n";
                return exit_with(dibyt::cli::ExitCode::kUsageError);
            }
            if (dibyt::home::save_config(root, config) != dibyt::core::ErrorCode::kOk) {
                std::cerr << "Error: cannot write the config file\n";
                return exit_with(dibyt::cli::ExitCode::kStorageError);
            }
        }
        const auto items = dibyt::home::entries(config);
        if (opts.json) {
            std::cout << "{";
            for (size_t i = 0; i < items.size(); ++i) {
                std::cout << (i ? "," : "") << dibyt::json::quote(items[i].first) << ":"
                          << dibyt::json::quote(items[i].second);
            }
            std::cout << "}\n";
        } else {
            for (const auto& [key, value] : items) {
                std::cout << key << " = " << value << "\n";
            }
        }
        return exit_with(dibyt::cli::ExitCode::kSuccess);
    }

    if (opts.command == "cloud") {
        return run_cloud(opts);
    }

    if (opts.command == "collections") {
        dibyt::storage::Database db;
        if (int rc = open_agent_db(opts, false, db); rc != kOk) {
            return rc;
        }
        if (opts.args[0] == "list") {
            std::vector<dibyt::storage::CollectionRecord> cols;
            if (db.list_collections(cols) != dibyt::core::ErrorCode::kOk) {
                std::cerr << "Error: cannot read collections\n";
                return exit_with(dibyt::cli::ExitCode::kStorageError);
            }
            if (opts.json) {
                std::cout << "[";
            } else if (cols.empty()) {
                std::cout << "No collections published yet. Use: dibyt publish --path <folder>\n";
            }
            for (size_t i = 0; i < cols.size(); ++i) {
                dibyt::storage::ManifestRecord latest;
                const bool has = db.get_latest_manifest(cols[i].id, latest) == dibyt::core::ErrorCode::kOk;
                if (opts.json) {
                    std::cout << (i ? "," : "") << dibyt::local::collection_json(cols[i], has ? &latest : nullptr);
                } else {
                    std::cout << cols[i].id.value() << "  " << cols[i].name << "  " << cols[i].file_count
                              << " files, " << human_bytes(cols[i].total_size_bytes)
                              << (has ? "  v" + std::to_string(latest.version) : "") << "  " << cols[i].root_path
                              << "\n";
                }
            }
            if (opts.json) {
                std::cout << "]\n";
            }
            return exit_with(dibyt::cli::ExitCode::kSuccess);
        }
        dibyt::storage::CollectionRecord col;
        const auto get_err = dibyt::core::contract::is_valid_id(dibyt::core::contract::IdKind::kCollection, opts.args[1])
                                 ? db.get_collection(dibyt::core::CollectionId(opts.args[1]), col)
                                 : dibyt::core::ErrorCode::kNotFound;
        if (get_err != dibyt::core::ErrorCode::kOk) {
            std::cerr << "Error: collection " << opts.args[1] << " not found\n";
            return exit_with(dibyt::cli::ExitCode::kUsageError);
        }
        dibyt::storage::ManifestRecord latest;
        std::vector<dibyt::storage::ManifestFileRecord> files;
        const bool has = db.get_latest_manifest(col.id, latest) == dibyt::core::ErrorCode::kOk &&
                         db.list_manifest_files(latest.id, files) == dibyt::core::ErrorCode::kOk;
        if (opts.json) {
            std::cout << "{\"collection\":" << dibyt::local::collection_json(col, has ? &latest : nullptr)
                      << ",\"manifest\":" << (has ? dibyt::local::manifest_json(latest, files) : "null") << "}\n";
        } else {
            std::cout << col.id.value() << "  " << col.name << "\n  root: " << col.root_path << "\n";
            if (has) {
                std::cout << "  manifest " << latest.id << " (version " << latest.version << "): "
                          << latest.file_count << " files, " << human_bytes(latest.total_size_bytes) << "\n";
                for (const auto& f : files) {
                    std::cout << "    " << f.relative_path << "  " << f.size_bytes << " bytes  " << f.sha256 << "\n";
                }
            }
        }
        return exit_with(dibyt::cli::ExitCode::kSuccess);
    }

    if (opts.command == "transfers" || (opts.command == "status" && !opts.transfer_id.empty())) {
        dibyt::storage::Database db;
        if (int rc = open_agent_db(opts, false, db); rc != kOk) {
            return rc;
        }
        const bool list = opts.command == "transfers" && opts.args[0] == "list";
        if (list) {
            std::vector<dibyt::local::TransferView> transfers;
            if (dibyt::local::list_transfers(db, transfers) != dibyt::core::ErrorCode::kOk) {
                std::cerr << "Error: cannot read transfers\n";
                return exit_with(dibyt::cli::ExitCode::kStorageError);
            }
            if (opts.json) {
                std::cout << "[";
                for (size_t i = 0; i < transfers.size(); ++i) {
                    std::cout << (i ? "," : "") << dibyt::local::transfer_json(transfers[i]);
                }
                std::cout << "]\n";
            } else if (transfers.empty()) {
                std::cout << "No transfers yet. Use: dibyt fetch --collection <id> --dest <folder>\n";
            } else {
                for (const auto& t : transfers) {
                    print_transfer(t);
                }
            }
            return exit_with(dibyt::cli::ExitCode::kSuccess);
        }
        const std::string wanted = opts.command == "status" ? opts.transfer_id : opts.args[1];
        const dibyt::core::SessionId id(wanted);
        std::filesystem::path dest;
        dibyt::local::TransferView view;
        if (!dibyt::core::contract::is_valid_id(dibyt::core::contract::IdKind::kTransfer, wanted) ||
            dibyt::local::find_destination(db, id, dest) != dibyt::core::ErrorCode::kOk ||
            dibyt::local::load_transfer(dest, id, view) != dibyt::core::ErrorCode::kOk) {
            std::cerr << "Error: transfer " << wanted << " not found\n";
            return exit_with(dibyt::cli::ExitCode::kUsageError);
        }
        if (opts.json) {
            std::cout << dibyt::local::transfer_json(view) << "\n";
        } else {
            print_transfer(view);
        }
        return exit_with(dibyt::cli::ExitCode::kSuccess);
    }

    if (opts.command == "status") {
        const auto root = dibyt::home::resolve(opts.home);
        const auto paths = dibyt::home::paths_for(root);
        dibyt::home::HomeConfig config;
        std::string error;
        const bool initialised = std::filesystem::exists(paths.config);
        if (initialised && dibyt::home::load_config(root, config, error) != dibyt::core::ErrorCode::kOk) {
            std::cerr << "Error: " << error << "\n";
            return exit_with(dibyt::cli::ExitCode::kUsageError);
        }
        size_t collections = 0;
        std::vector<dibyt::local::TransferView> transfers;
        if (initialised) {
            dibyt::storage::Database db;
            if (int rc = open_agent_db(opts, false, db); rc != kOk) {
                return rc;
            }
            std::vector<dibyt::storage::CollectionRecord> cols;
            (void)db.list_collections(cols);
            collections = cols.size();
            (void)dibyt::local::list_transfers(db, transfers);
        }
        const auto active = std::count_if(transfers.begin(), transfers.end(), [](const auto& t) {
            const auto st = t.record.state;
            using TS = dibyt::core::contract::TransferState;
            return st == TS::kQueued || st == TS::kConnecting || st == TS::kTransferring || st == TS::kVerifying;
        });
        (void)dibyt::networking::init_network_subsystem();
        const std::string probe_host = config.data_bind == "0.0.0.0" ? "127.0.0.1" : config.data_bind;
        const bool data_up = initialised && port_open(probe_host, config.data_port);
        const bool api_up = initialised && api_healthy(config.api_port);
        dibyt::networking::shutdown_network_subsystem();
        if (opts.json) {
            std::cout << "{\"home\":" << dibyt::json::quote(root.string())
                      << ",\"initialised\":" << (initialised ? "true" : "false")
                      << ",\"collections\":" << collections << ",\"transfers\":{\"total\":" << transfers.size()
                      << ",\"active\":" << active << "},\"server\":{\"data_plane\":{\"address\":"
                      << dibyt::json::quote(probe_host + ":" + std::to_string(config.data_port))
                      << ",\"reachable\":" << (data_up ? "true" : "false") << "},\"local_api\":{\"url\":"
                      << dibyt::json::quote("http://127.0.0.1:" + std::to_string(config.api_port) + "/api/v1")
                      << ",\"healthy\":" << (api_up ? "true" : "false") << "}}}\n";
        } else if (!initialised) {
            std::cout << "No agent home at " << root.string() << ". Run 'dibyt init' to create one.\n";
        } else {
            std::cout << "Agent home: " << root.string() << "\n"
                      << "Collections: " << collections << "\n"
                      << "Transfers: " << transfers.size() << " (" << active << " active)\n"
                      << "Data plane " << probe_host << ":" << config.data_port << ": "
                      << (data_up ? "accepting connections" : "not running") << "\n"
                      << "Local API http://127.0.0.1:" << config.api_port << "/api/v1: "
                      << (api_up ? "healthy" : "not running") << "\n";
        }
        return exit_with(dibyt::cli::ExitCode::kSuccess);
    }

    return static_cast<int>(dibyt::cli::ExitCode::kSuccess);
}
