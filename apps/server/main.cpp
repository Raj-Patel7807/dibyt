#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "common/version.hpp"
#include "common/config.hpp"
#include "common/cloud_sync.hpp"
#include "common/home.hpp"
#include "http_server.hpp"
#include "common/security/auth.hpp"
#include "server/server.hpp"
#include "common/storage/database.hpp"

// Data-plane daemon: serves collections published with `dibyt publish` to
// authenticated peers, and the local HTTP API on loopback.
// Configuration precedence: flags > environment > agent home config > defaults.

namespace {

constexpr size_t kMinTokenLength = 16;

std::atomic<bool> g_stop{false};
static_assert(std::atomic<bool>::is_always_lock_free, "signal handler needs a lock-free flag");

extern "C" void on_signal(int /*signum*/) {
    g_stop.store(true);
}

struct Options {
    std::string bind;
    uint16_t port{0};
    bool port_set{false};
    std::string db_path;
    std::string token_file;
    uint32_t max_connections{16};
    std::string home;
    uint16_t api_port{0};
    bool api_port_set{false};
    bool no_api{false};
    bool help{false};
    bool version{false};
};

std::string env_or_empty(const char* name) {
    return dibyt::observability::get_env_var(name).value_or("");
}

bool parse_u32(const std::string& text, uint32_t min, uint32_t max, uint32_t& out) {
    uint32_t value = 0;
    const char* last = text.data() + text.size();
    auto [ptr, ec] = std::from_chars(text.data(), last, value);
    if (text.empty() || ec != std::errc{} || ptr != last || value < min || value > max) {
        return false;
    }
    out = value;
    return true;
}

void print_usage() {
    std::cout
        << "Usage: dibyt-server [options]\n\n"
        << "Serves published collection manifests over the DFP/1 data plane.\n\n"
        << "Options (environment variable in brackets):\n"
        << "  --home <dir>           Agent home from 'dibyt init' [DIBYT_HOME], default ~/.dibyt.\n"
        << "                         Supplies the database, token and ports unless set below.\n"
        << "  --bind <addr>          Data-plane address, default 127.0.0.1 [DIBYT_DATA_BIND_ADDRESS]\n"
        << "  --port <n>             Data-plane port, default 9080 [DIBYT_DATA_PORT]\n"
        << "  --db <file>            Use this database instead of the home one [DIBYT_DB_PATH]\n"
        << "  --token-file <file>    Access tokens, one per line [DIBYT_TOKEN_FILE]\n"
        << "                         A single token may instead be set in DIBYT_ACCESS_TOKEN.\n"
        << "  --api-port <n>         Local HTTP API port on 127.0.0.1, default 9081 with a home\n"
        << "  --no-api               Do not start the local HTTP API\n"
        << "  --max-connections <n>  Concurrent session limit, default 16\n"
        << "  -h, --help             Show this help\n"
        << "  -v, --version          Show version\n";
}

bool parse_args(int argc, char* argv[], Options& opts, std::string& error) {
    std::vector<std::string> args(argv + 1, argv + argc);
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& arg = args[i];
        const bool has_value = i + 1 < args.size();
        if (arg == "-h" || arg == "--help") {
            opts.help = true;
        } else if (arg == "-v" || arg == "--version") {
            opts.version = true;
        } else if (arg == "--bind" && has_value) {
            opts.bind = args[++i];
        } else if (arg == "--port" && has_value) {
            uint32_t port = 0;
            if (!parse_u32(args[++i], 1, 65535, port)) {
                error = "--port must be a number between 1 and 65535";
                return false;
            }
            opts.port = static_cast<uint16_t>(port);
            opts.port_set = true;
        } else if (arg == "--home" && has_value) {
            opts.home = args[++i];
        } else if (arg == "--no-api") {
            opts.no_api = true;
        } else if (arg == "--api-port" && has_value) {
            uint32_t port = 0;
            if (!parse_u32(args[++i], 1, 65535, port)) {
                error = "--api-port must be a number between 1 and 65535";
                return false;
            }
            opts.api_port = static_cast<uint16_t>(port);
            opts.api_port_set = true;
        } else if (arg == "--db" && has_value) {
            opts.db_path = args[++i];
        } else if (arg == "--token-file" && has_value) {
            opts.token_file = args[++i];
        } else if (arg == "--max-connections" && has_value) {
            if (!parse_u32(args[++i], 1, 1024, opts.max_connections)) {
                error = "--max-connections must be a number between 1 and 1024";
                return false;
            }
        } else {
            error = "Unknown option or missing argument: " + arg;
            return false;
        }
    }
    return true;
}

// Loads tokens from a file (one per line; blank lines and '#' comments ignored) or
// from DIBYT_ACCESS_TOKEN. Tokens are never printed.
bool load_tokens(const std::string& token_file, std::vector<std::string>& out, std::string& error) {
    auto accept = [&](std::string token) -> bool {
        while (!token.empty() && (token.back() == '\r' || token.back() == ' ' || token.back() == '\t')) {
            token.pop_back();
        }
        const auto start = token.find_first_not_of(" \t");
        if (start == std::string::npos || token[start] == '#') {
            return true;
        }
        token.erase(0, start);
        if (token.size() < kMinTokenLength) {
            error = "access tokens must be at least 16 characters";
            return false;
        }
        out.push_back(std::move(token));
        return true;
    };

    if (!token_file.empty()) {
        std::ifstream in(token_file);
        if (!in) {
            error = "cannot read token file " + token_file;
            return false;
        }
        std::string line;
        while (std::getline(in, line)) {
            if (!accept(line)) {
                return false;
            }
        }
    } else if (auto env = env_or_empty("DIBYT_ACCESS_TOKEN"); !env.empty()) {
        if (!accept(env)) {
            return false;
        }
    }
    if (out.empty()) {
        error = "no access token configured: use --token-file or DIBYT_ACCESS_TOKEN";
        return false;
    }
    return true;
}

bool is_loopback(const std::string& address) {
    return address == "127.0.0.1" || address == "localhost" || address == "::1" ||
           address.rfind("127.", 0) == 0;
}

bool start_cloud(const std::filesystem::path& home_root, const dibyt::home::HomeConfig& home_config,
                 const std::string& fingerprint, dibyt::storage::Database& db,
                 std::unique_ptr<dibyt::cloud::CloudSync>& out, std::string& error) {
    dibyt::cloud::SyncConfig sync;
    if (dibyt::networking::parse_http_url(home_config.cloud_url, sync.url, error) != dibyt::core::ErrorCode::kOk) {
        return false;
    }
    if (sync.url.tls && !dibyt::networking::tls_supported()) {
        error = "this build has no TLS support";
        return false;
    }
    if (dibyt::home::read_token(dibyt::home::paths_for(home_root).cloud_credential, sync.credential) !=
        dibyt::core::ErrorCode::kOk) {
        error = "no device credential; run 'dibyt cloud link'";
        return false;
    }
    if (!home_config.source_token_file.empty() &&
        dibyt::home::read_token(home_config.source_token_file, sync.source_token) != dibyt::core::ErrorCode::kOk) {
        error = "cannot read source_token_file " + home_config.source_token_file;
        return false;
    }
    sync.device_id = home_config.cloud_device_id;
    sync.advertise_endpoint = home_config.advertise_endpoint;
    sync.data_fingerprint = fingerprint;
    sync.http.ca_file = home_config.cloud_ca_file;
    // Shorter polls make shutdown faster (used by tests); the default suits normal use.
    if (const auto wait = env_or_empty("DIBYT_CLOUD_POLL_SECONDS"); !wait.empty() &&
        !parse_u32(wait, 0, 25, sync.poll_wait_seconds)) {
        error = "DIBYT_CLOUD_POLL_SECONDS must be 0..25";
        return false;
    }
    out = std::make_unique<dibyt::cloud::CloudSync>(db, std::move(sync));
    return true;
}

} // namespace

int main(int argc, char* argv[]) {
    Options opts;
    std::string error;
    if (!parse_args(argc, argv, opts, error)) {
        std::cerr << "Error: " << error << "\n";
        return 1;
    }
    if (opts.help) {
        print_usage();
        return 0;
    }
    if (opts.version) {
        std::cout << dibyt::core::kProductName << " server v" << dibyt::core::kProductVersion << "\n";
        return 0;
    }

    std::string config_error;
    const auto runtime = dibyt::observability::load_config_with_env(
        std::nullopt, std::nullopt, std::nullopt, &config_error);
    if (!config_error.empty()) {
        std::cerr << "Error: " << config_error << "\n";
        return 1;
    }

    // Without an explicit database the agent home is used (created by `dibyt init`).
    std::string db_path = opts.db_path.empty() ? env_or_empty("DIBYT_DB_PATH") : opts.db_path;
    const bool use_home = db_path.empty();
    const auto home_root = dibyt::home::resolve(opts.home);
    const auto home_paths = dibyt::home::paths_for(home_root);
    dibyt::home::HomeConfig home_config;
    if (use_home) {
        std::error_code ec;
        if (!std::filesystem::exists(home_paths.config, ec)) {
            std::cerr << "Error: no agent home at " << home_root.string()
                      << ". Run 'dibyt init' first, or pass --db.\n";
            return 1;
        }
        if (dibyt::home::load_config(home_root, home_config, error) != dibyt::core::ErrorCode::kOk) {
            std::cerr << "Error: " << error << "\n";
            return 1;
        }
        db_path = home_paths.db.string();
    }

    dibyt::server::ServerConfig config;
    const bool env_bind = !env_or_empty("DIBYT_DATA_BIND_ADDRESS").empty();
    const bool env_port = !env_or_empty("DIBYT_DATA_PORT").empty();
    config.bind_address = !opts.bind.empty() ? opts.bind
                          : (use_home && !env_bind) ? home_config.data_bind
                                                    : runtime.data_bind_address;
    config.port = opts.port_set ? opts.port : (use_home && !env_port) ? home_config.data_port : runtime.data_port;
    config.max_connections = opts.max_connections;
    if (config.port == 0) {
        std::cerr << "Error: data port cannot be 0\n";
        return 1;
    }
    const bool api_enabled = !opts.no_api && (use_home || opts.api_port_set);
    const uint16_t api_port = opts.api_port_set ? opts.api_port : home_config.api_port;

    std::string token_file = opts.token_file.empty() ? env_or_empty("DIBYT_TOKEN_FILE") : opts.token_file;
    if (token_file.empty() && use_home && env_or_empty("DIBYT_ACCESS_TOKEN").empty()) {
        token_file = home_paths.token.string();
    }
    std::vector<std::string> tokens;
    if (!load_tokens(token_file, tokens, error)) {
        std::cerr << "Error: " << error << "\n";
        return 1;
    }
    auto& auth = dibyt::security::AuthManager::instance();
    for (const auto& token : tokens) {
        auth.register_valid_token(token);
    }
    config.authenticate = [&auth](std::string_view token) { return auth.authenticate_worker(token); };

    // TLS identity: the home's tls/ folder, or a tls/ folder next to an explicit database.
    if (dibyt::networking::data_plane_tls_supported()) {
        const auto tls_dir = use_home ? home_root / "tls" : std::filesystem::path(db_path).parent_path() / "tls";
        if (dibyt::networking::TlsContext::load_or_create_server(tls_dir, config.tls, error) !=
            dibyt::core::ErrorCode::kOk) {
            std::cerr << "Error: " << error << "\n";
            return 1;
        }
    } else if (!is_loopback(config.bind_address)) {
        std::cerr << "Error: this build has no TLS (OpenSSL 3 was not found), so the data plane can only "
                     "listen on 127.0.0.1\n";
        return 1;
    }

    dibyt::storage::Database db;
    if (auto err = db.open(db_path); err != dibyt::core::ErrorCode::kOk) {
        std::cerr << "Error: cannot open state database " << db_path << ": "
                  << dibyt::core::error_code_to_string(err) << "\n";
        return 4;
    }

    if (!dibyt::networking::init_network_subsystem()) {
        std::cerr << "Error: cannot initialise networking\n";
        db.close();
        return 2;
    }
    // Optional cloud sync: outbound only. A broken link is reported, local mode keeps running.
    // Created before the data plane, which asks it to check download grants.
    std::unique_ptr<dibyt::cloud::CloudSync> cloud;
    if (use_home && !home_config.cloud_url.empty()) {
        if (start_cloud(home_root, home_config, config.tls ? config.tls->fingerprint() : "", db, cloud, error)) {
            config.authorize_grant = [&cloud](std::string_view token, std::string& out_collection) {
                return cloud->verify_grant(token, out_collection);
            };
        } else {
            std::cerr << "Warning: cloud sync disabled: " << error << "\n";
        }
    }
    dibyt::server::DataPlaneServer server(db, config);
    if (auto err = server.start(); err != dibyt::core::ErrorCode::kOk) {
        std::cerr << "Error: cannot listen on " << config.bind_address << ":" << config.port << ": "
                  << dibyt::core::error_code_to_string(err) << "\n";
        db.close();
        return 2;
    }

#if defined(SIGPIPE)
    std::signal(SIGPIPE, SIG_IGN); // a vanished peer is an error return, never a crash
#endif
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    std::cout << dibyt::core::kProductName << " server v" << dibyt::core::kProductVersion
              << " listening on " << config.bind_address << ":" << server.port()
              << " (db " << db_path << ")\n";
    if (config.tls) {
        std::cout << "TLS fingerprint sha256:" << config.tls->fingerprint()
                  << " (receivers pass it with --fingerprint)\n";
    }
    std::cout << std::flush;

    // Local HTTP API: loopback only, same tokens as the data plane.
    dibyt::api::ApiConfig api_config;
    api_config.authenticate = config.authenticate;
    api_config.data_bind = config.bind_address;
    api_config.data_port = server.port();
    for (size_t start = 0; start <= home_config.api_origins.size();) {
        const auto comma = std::min(home_config.api_origins.find(',', start), home_config.api_origins.size());
        auto origin = home_config.api_origins.substr(start, comma - start);
        if (!origin.empty()) {
            api_config.allowed_origins.push_back(std::move(origin));
        }
        start = comma + 1;
    }
    dibyt::api::RestApiRouter router(db, api_config);
    dibyt::api::LocalApiServer api(router);
    if (api_enabled) {
        if (auto err = api.start("127.0.0.1", api_port); err != dibyt::core::ErrorCode::kOk) {
            std::cerr << "Error: cannot start the local API on 127.0.0.1:" << api_port << ": "
                      << dibyt::core::error_code_to_string(err) << "\n";
            server.stop();
            db.close();
            return 2;
        }
        std::cout << "local API on http://127.0.0.1:" << api.port() << "/api/v1\n" << std::flush;
    }

    std::thread cloud_thread;
    if (cloud) {
        cloud_thread = std::thread([&cloud] { cloud->run(g_stop); });
        std::cout << "cloud sync with " << home_config.cloud_url << " as " << home_config.cloud_device_id << "\n"
                  << std::flush;
    }

    while (!g_stop.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    std::cout << "Shutting down...\n" << std::flush;
    if (cloud_thread.joinable()) {
        cloud_thread.join(); // returns within one command poll
    }
    api.stop();
    server.stop(); // no session can ask the cloud about a grant after this
    cloud.reset(); // pauses downloads started by cloud commands
    db.close();
    dibyt::networking::shutdown_network_subsystem();
    return 0;
}
