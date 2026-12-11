#include <atomic>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "dibyt/core/version.hpp"
#include "dibyt/observability/config.hpp"
#include "dibyt/security/auth.hpp"
#include "dibyt/server/server.hpp"
#include "dibyt/storage/database.hpp"

// Data-plane daemon: serves manifests recorded by `dibyt publish --db` to
// authenticated peers. Configuration precedence: flags > environment > defaults.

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
    bool help{false};
    bool version{false};
};

std::string env_or_empty(const char* name) {
#if defined(_MSC_VER)
    char* buf = nullptr;
    size_t len = 0;
    std::string out;
    if (_dupenv_s(&buf, &len, name) == 0 && buf != nullptr) {
        out = buf;
        free(buf);
    }
    return out;
#else
    const char* v = std::getenv(name);
    return v != nullptr ? std::string(v) : std::string();
#endif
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
        << "  --bind <addr>          Listen address, default 127.0.0.1 [DIBYT_DATA_BIND_ADDRESS]\n"
        << "  --port <n>             Listen port, default 9080 [DIBYT_DATA_PORT]\n"
        << "  --db <file>            State database written by 'dibyt publish --db' [DIBYT_DB_PATH]\n"
        << "  --token-file <file>    Access tokens, one per line [DIBYT_TOKEN_FILE]\n"
        << "                         A single token may instead be set in DIBYT_ACCESS_TOKEN.\n"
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

    dibyt::server::ServerConfig config;
    config.bind_address = opts.bind.empty() ? runtime.data_bind_address : opts.bind;
    config.port = opts.port_set ? opts.port : runtime.data_port;
    config.max_connections = opts.max_connections;
    if (config.port == 0) {
        std::cerr << "Error: data port cannot be 0\n";
        return 1;
    }

    std::string db_path = opts.db_path;
    if (db_path.empty()) {
        db_path = env_or_empty("DIBYT_DB_PATH");
    }
    if (db_path.empty()) {
        db_path = runtime.db_path.string();
    }

    std::string token_file = opts.token_file.empty() ? env_or_empty("DIBYT_TOKEN_FILE") : opts.token_file;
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

    if (!is_loopback(config.bind_address)) {
        std::cerr << "Warning: listening on " << config.bind_address
                  << "; DFP/1 traffic is not encrypted. Restrict access with a firewall or VPN.\n";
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
              << " (db " << db_path << ")\n"
              << std::flush;

    while (!g_stop.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    std::cout << "Shutting down...\n" << std::flush;
    server.stop();
    db.close();
    dibyt::networking::shutdown_network_subsystem();
    return 0;
}
