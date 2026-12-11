#include "cli_parser.hpp"
#include <iostream>
#include <algorithm>
#include <charconv>
#include <iomanip>
#include "common/version.hpp"

namespace dibyt::cli {

namespace {

// Whole-string decimal parse within [min, max]; never throws.
bool parse_number(const std::string& text, uint32_t min, uint32_t max, uint32_t& out) {
    uint32_t value = 0;
    const char* last = text.data() + text.size();
    auto [ptr, ec] = std::from_chars(text.data(), last, value);
    if (text.empty() || ec != std::errc{} || ptr != last || value < min || value > max) {
        return false;
    }
    out = value;
    return true;
}

} // namespace

ExitCode parse_arguments(
    int argc, 
    char* argv[], 
    CommandOptions& out_opts, 
    std::string& out_error_msg
) {
    if (argc <= 1) {
        out_opts.show_help = true;
        return ExitCode::kSuccess;
    }

    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) {
        args.emplace_back(argv[i]);
    }

    // Top-level flags
    if (args[0] == "--version" || args[0] == "-v") {
        out_opts.show_version = true;
        return ExitCode::kSuccess;
    }

    if (args[0] == "--help" || args[0] == "-h" || args[0] == "help") {
        out_opts.show_help = true;
        if (args.size() > 1) {
            out_opts.command = args[1];
        }
        return ExitCode::kSuccess;
    }

    out_opts.command = args[0];

    for (size_t i = 1; i < args.size(); ++i) {
        const auto& arg = args[i];
        if (arg == "--json") {
            out_opts.json = true;
        } else if (arg == "--quiet" || arg == "-q") {
            out_opts.quiet = true;
        } else if (arg == "--verbose") {
            out_opts.verbose = true;
        } else if (arg == "--overwrite") {
            out_opts.overwrite = true;
        } else if (arg == "--path" && i + 1 < args.size()) {
            out_opts.path = args[++i];
        } else if (arg == "--name" && i + 1 < args.size()) {
            out_opts.name = args[++i];
        } else if (arg == "--dest" && i + 1 < args.size()) {
            out_opts.dest_dir = args[++i];
        } else if (arg == "--host" && i + 1 < args.size()) {
            out_opts.host = args[++i];
        } else if (arg == "--db" && i + 1 < args.size()) {
            out_opts.db_path = args[++i];
        } else if (arg == "--collection" && i + 1 < args.size()) {
            out_opts.collection_id = args[++i];
        } else if (arg == "--token-file" && i + 1 < args.size()) {
            out_opts.token_file = args[++i];
        } else if (arg == "--transfer" && i + 1 < args.size()) {
            out_opts.transfer_id = args[++i];
        } else if (arg == "--port" && i + 1 < args.size()) {
            uint32_t port = 0;
            if (!parse_number(args[++i], 1, 65535, port)) {
                out_error_msg = "--port must be a number between 1 and 65535";
                return ExitCode::kUsageError;
            }
            out_opts.port = static_cast<uint16_t>(port);
        } else if (arg == "--workers" && i + 1 < args.size()) {
            if (!parse_number(args[++i], 1, 32, out_opts.workers)) {
                out_error_msg = "--workers must be a number between 1 and 32";
                return ExitCode::kUsageError;
            }
        } else {
            out_error_msg = "Unknown option or missing argument: " + arg;
            return ExitCode::kUsageError;
        }
    }

    // Validate subcommand requirements
    if (out_opts.command == "publish") {
        if (out_opts.path.empty()) {
            out_error_msg = "--path <directory> is required for 'publish'";
            return ExitCode::kUsageError;
        }
        if (out_opts.name.empty()) {
            out_opts.name = "default_collection";
        }
        if (out_opts.name.size() > 128) {
            out_error_msg = "--name must be at most 128 bytes";
            return ExitCode::kUsageError;
        }
        if (!out_opts.collection_id.empty() && out_opts.db_path.empty()) {
            out_error_msg = "--collection requires --db";
            return ExitCode::kUsageError;
        }
    } else if (out_opts.command == "fetch") {
        if (out_opts.dest_dir.empty()) {
            out_error_msg = "--dest <directory> is required for 'fetch'";
            return ExitCode::kUsageError;
        }
        if (out_opts.path.empty() == out_opts.collection_id.empty()) {
            out_error_msg = "'fetch' needs exactly one source: --collection <id> (remote) or --path <dir> (local)";
            return ExitCode::kUsageError;
        }
    } else if (out_opts.command == "pause" || out_opts.command == "resume" || out_opts.command == "cancel") {
        if (out_opts.transfer_id.empty() || out_opts.dest_dir.empty()) {
            out_error_msg = "'" + out_opts.command + "' needs --transfer <trf_id> and --dest <directory>";
            return ExitCode::kUsageError;
        }
    } else if (out_opts.command == "status") {
        // Status does not require additional arguments
    } else {
        out_error_msg = "Unknown command: '" + out_opts.command + "'. Run 'dibyt --help' for available commands.";
        return ExitCode::kUsageError;
    }

    return ExitCode::kSuccess;
}

void print_help(std::string_view subcommand) {
    if (subcommand == "publish") {
        std::cout << "Usage: dibyt publish --path <dir> [--name <name>] [--db <file>] [--collection <col_id>] [--json]\n\n"
                  << "Scan a local directory and generate an authoritative, immutable manifest.\n\n"
                  << "Options:\n"
                  << "  --path <path>    Local filesystem path to publish (required)\n"
                  << "  --name <name>    Logical collection name (default: default_collection)\n"
                  << "  --db <file>      Record the collection and manifest in this state database\n"
                  << "                   (the file dibyt-server serves from)\n"
                  << "  --collection <id> Add a new manifest version to an existing collection\n"
                  << "  --json           Format output as machine-readable JSON\n";
        return;
    }

    if (subcommand == "fetch") {
        std::cout << "Usage: dibyt fetch --collection <col_id> --dest <dir> [--host <addr>] [--port <n>]\n"
                  << "                   [--token-file <file>] [--workers <N>] [--overwrite] [--json]\n"
                  << "       dibyt fetch --path <src_dir> --dest <dir> [--workers <N>] [--overwrite] [--json]\n\n"
                  << "Download a published collection from a dibyt-server, or copy a local folder.\n"
                  << "Every file is checked against its SHA-256 before it appears in --dest.\n\n"
                  << "Options:\n"
                  << "  --collection <id> Collection to download from the server\n"
                  << "  --host <addr>    Server address (default: 127.0.0.1)\n"
                  << "  --port <n>       Server port (default: 9080)\n"
                  << "  --token-file <f> File whose first line is the access token\n"
                  << "                   (default: the DIBYT_ACCESS_TOKEN environment variable)\n"
                  << "  --path <dir>     Local source folder (copy instead of download)\n"
                  << "  --dest <dir>     Destination folder for verified files (required)\n"
                  << "  --workers <N>    Parallel workers, each with its own connection (default: 4, max: 32)\n"
                  << "  --overwrite      Replace files that already exist in the destination\n"
                  << "  --json           Format output as machine-readable JSON\n";
        return;
    }

    if (subcommand == "pause" || subcommand == "resume" || subcommand == "cancel") {
        std::cout << "Usage: dibyt pause  --transfer <trf_id> --dest <dir>\n"
                  << "       dibyt resume --transfer <trf_id> --dest <dir> [--token-file <f>] [--workers <N>]\n"
                  << "                    [--overwrite] [--json]\n"
                  << "       dibyt cancel --transfer <trf_id> --dest <dir>\n\n"
                  << "pause   Stop a transfer after its current chunk, keeping verified progress.\n"
                  << "resume  Continue a paused, failed or interrupted transfer. Staged bytes are\n"
                  << "        checked again; only missing or damaged parts are downloaded.\n"
                  << "cancel  Stop a transfer and delete its partial files. Finished files stay.\n\n"
                  << "The transfer ID is printed when 'dibyt fetch' starts. Repeating a command is safe.\n"
                  << "Ctrl+C during fetch or resume pauses the transfer.\n";
        return;
    }

    std::cout << "Dibyt — " << core::kProductTagline << "\n\n"
              << "Usage: dibyt <command> [options]\n\n"
              << "Commands:\n"
              << "  publish          Scan and publish an immutable file collection manifest\n"
              << "  fetch            Download a collection from a dibyt-server (or copy a folder)\n"
              << "  pause            Pause a running transfer (keeps verified progress)\n"
              << "  resume           Continue a paused, failed or interrupted transfer\n"
              << "  cancel           Stop a transfer and delete its partial files\n"
              << "  status           Inspect active transfers and daemon health\n"
              << "  help             Display help for a specific command\n\n"
              << "Global Options:\n"
              << "  -v, --version    Show version descriptors\n"
              << "  -h, --help       Show help options\n"
              << "      --json       Output results in structured JSON\n"
              << "      --quiet      Suppress non-essential progress lines\n"
              << "      --verbose    Enable detailed operational diagnostics\n";
}

void print_json_status(std::string_view status, std::string_view message) {
    std::cout << "{\n"
              << "  \"status\": \"" << status << "\",\n"
              << "  \"message\": \"" << message << "\"\n"
              << "}\n";
}

} // namespace dibyt::cli
