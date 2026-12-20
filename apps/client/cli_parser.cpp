#include "cli_parser.hpp"
#include <iostream>
#include <algorithm>
#include <charconv>
#include <iomanip>
#include "common/networking/tls.hpp"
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
        } else if (arg == "--home" && i + 1 < args.size()) {
            out_opts.home = args[++i];
        } else if ((arg == "--url" || arg == "--cloud") && i + 1 < args.size()) {
            out_opts.cloud_url = args[++i];
        } else if (arg == "--fingerprint" && i + 1 < args.size()) {
            if (!networking::parse_fingerprint(args[++i], out_opts.fingerprint)) {
                out_error_msg = "--fingerprint must be the server's SHA-256 fingerprint (64 hex digits)";
                return ExitCode::kUsageError;
            }
        } else if (arg == "--share" && i + 1 < args.size()) {
            out_opts.share = args[++i];
        } else if (arg == "--files" && i + 1 < args.size()) {
            const std::string list = args[++i];
            for (size_t start = 0; start <= list.size();) {
                const auto comma = std::min(list.find(',', start), list.size());
                if (comma > start) {
                    out_opts.files.push_back(list.substr(start, comma - start));
                }
                start = comma + 1;
            }
        } else if (arg == "--device" && i + 1 < args.size()) {
            out_opts.device_id = args[++i];
        } else if (arg == "--credential-file" && i + 1 < args.size()) {
            out_opts.credential_file = args[++i];
        } else if (arg == "--ca-file" && i + 1 < args.size()) {
            out_opts.ca_file = args[++i];
        } else if (!arg.empty() && arg[0] != '-') {
            out_opts.args.push_back(arg);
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
    const auto& cmd = out_opts.command;
    const auto& pos = out_opts.args;
    const auto fail = [&](std::string message) {
        out_error_msg = std::move(message);
        return ExitCode::kUsageError;
    };
    const bool takes_words = cmd == "config" || cmd == "collections" || cmd == "transfers" || cmd == "cloud";
    if (!takes_words && !pos.empty()) {
        return fail("Unexpected argument: " + pos[0]);
    }
    if (cmd == "publish") {
        if (out_opts.path.empty()) {
            return fail("--path <directory> is required for 'publish'");
        }
        if (out_opts.name.empty()) {
            out_opts.name = "default_collection";
        }
        if (out_opts.name.size() > 128) {
            return fail("--name must be at most 128 bytes");
        }
    } else if (cmd == "fetch") {
        if (out_opts.dest_dir.empty()) {
            return fail("--dest <directory> is required for 'fetch'");
        }
        const int sources = int(!out_opts.path.empty()) + int(!out_opts.collection_id.empty()) +
                            int(!out_opts.share.empty());
        if (sources != 1) {
            return fail("'fetch' needs exactly one source: --share <link>, --collection <id> (remote) "
                        "or --path <dir> (local)");
        }
        if (!out_opts.files.empty() && !out_opts.path.empty()) {
            return fail("--files works with --share or --collection, not with --path");
        }
        if (!out_opts.fingerprint.empty() && out_opts.collection_id.empty()) {
            return fail("--fingerprint works with --collection (share links carry their own)");
        }
    } else if (cmd == "pause" || cmd == "resume" || cmd == "cancel" || cmd == "retry") {
        if (out_opts.transfer_id.empty()) {
            return fail("'" + cmd + "' needs --transfer <trf_id>");
        }
    } else if (cmd == "config") {
        const bool show = pos.size() == 1 && pos[0] == "show";
        const bool set = pos.size() == 3 && pos[0] == "set";
        if (!show && !set) {
            return fail("usage: dibyt config show | dibyt config set <key> <value>");
        }
    } else if (cmd == "collections" || cmd == "transfers") {
        const bool list = pos.size() == 1 && pos[0] == "list";
        const bool show = pos.size() == 2 && pos[0] == "show";
        if (!list && !show) {
            return fail("usage: dibyt " + cmd + " list | dibyt " + cmd + " show <id>");
        }
    } else if (cmd == "cloud") {
        const bool word = pos.size() == 1 && (pos[0] == "link" || pos[0] == "status" || pos[0] == "unlink");
        if (!word) {
            return fail("usage: dibyt cloud link --url <https://...> --device <dev_id> | status | unlink");
        }
        if (pos[0] == "link" && (out_opts.cloud_url.empty() || out_opts.device_id.empty())) {
            return fail("'cloud link' needs --url <https://...> and --device <dev_id>");
        }
    } else if (cmd != "init" && cmd != "status") {
        return fail("Unknown command: '" + cmd + "'. Run 'dibyt --help' for available commands.");
    }

    return ExitCode::kSuccess;
}

void print_help(std::string_view subcommand) {
    if (subcommand == "publish") {
        std::cout << "Usage: dibyt publish --path <dir> [--name <name>] [--collection <col_id>] [--home <dir>]\n"
                  << "                     [--db <file>] [--json]\n\n"
                  << "Scan a local folder and record an immutable manifest that dibyt-server serves.\n"
                  << "Publishing only happens here, on the machine that holds the files.\n\n"
                  << "Options:\n"
                  << "  --path <path>    Local folder to publish (required)\n"
                  << "  --name <name>    Collection name (default: default_collection)\n"
                  << "  --home <dir>     Agent home (default: DIBYT_HOME or ~/.dibyt); created if missing\n"
                  << "  --db <file>      Use this database instead of the agent home one\n"
                  << "  --collection <id> Add a new manifest version to an existing collection\n"
                  << "  --json           Format output as machine-readable JSON\n";
        return;
    }

    if (subcommand == "fetch") {
        std::cout << "Usage: dibyt fetch --collection <col_id> --dest <dir> [--host <addr>] [--port <n>]\n"
                  << "                   [--fingerprint <sha256>] [--token-file <file>] [--workers <N>] [--overwrite] [--json]\n"
                  << "       dibyt fetch --share <link> --dest <dir> [--cloud <https://...>] [--files <a,dir/>]\n"
                  << "       dibyt fetch --path <src_dir> --dest <dir> [--workers <N>] [--overwrite] [--json]\n\n"
                  << "Download a published collection from a dibyt-server, or copy a local folder.\n"
                  << "Every file is checked against its SHA-256 before it appears in --dest.\n\n"
                  << "Options:\n"
                  << "  --share <link>   Share link from the website (or just its dsh_... token). Downloads\n"
                  << "                   directly from the publisher's agent; resume works without a token\n"
                  << "  --cloud <url>    Cloud address for --share (default: cloud_url of this agent home)\n"
                  << "  --files <list>   Comma-separated paths from the collection; 'dir/' selects a folder\n"
                  << "  --collection <id> Collection to download from the server\n"
                  << "  --host <addr>    Server address (default: 127.0.0.1)\n"
                  << "  --port <n>       Server port (default: 9080)\n"
                  << "  --token-file <f> File whose first line is the access token\n"
                  << "                   (default: the DIBYT_ACCESS_TOKEN environment variable)\n"
                  << "  --fingerprint <sha256> The server's TLS fingerprint, printed by dibyt-server.\n"
                  << "                   Required unless --host is 127.0.0.1\n"
                  << "  --path <dir>     Local source folder (copy instead of download)\n"
                  << "  --dest <dir>     Destination folder for verified files (required)\n"
                  << "  --workers <N>    Parallel workers, each with its own connection (default: 4, max: 32)\n"
                  << "  --overwrite      Replace files that already exist in the destination\n"
                  << "  --json           Format output as machine-readable JSON\n";
        return;
    }

    if (subcommand == "pause" || subcommand == "resume" || subcommand == "cancel" || subcommand == "retry") {
        std::cout << "Usage: dibyt pause  --transfer <trf_id> [--dest <dir>]\n"
                  << "       dibyt resume --transfer <trf_id> [--dest <dir>] [--token-file <f>] [--workers <N>]\n"
                  << "                    [--overwrite] [--json]\n"
                  << "       dibyt retry  --transfer <trf_id> [--dest <dir>] [same options as resume]\n"
                  << "       dibyt cancel --transfer <trf_id> [--dest <dir>]\n\n"
                  << "pause   Stop a transfer after its current chunk, keeping verified progress.\n"
                  << "resume  Continue a paused, failed or interrupted transfer. Staged bytes are\n"
                  << "        checked again; only missing or damaged parts are downloaded.\n"
                  << "retry   Same as resume, but only for a failed transfer.\n"
                  << "cancel  Stop a transfer and delete its partial files. Finished files stay.\n\n"
                  << "--dest is needed only for transfers this agent home does not know.\n"
                  << "The transfer ID is printed when 'dibyt fetch' starts. Repeating a command is safe.\n"
                  << "Ctrl+C during fetch or resume pauses the transfer.\n";
        return;
    }

    if (subcommand == "init" || subcommand == "config") {
        std::cout << "Usage: dibyt init [--home <dir>] [--json]\n"
                  << "       dibyt config show [--home <dir>] [--json]\n"
                  << "       dibyt config set <key> <value> [--home <dir>]\n\n"
                  << "init creates the agent home (default: DIBYT_HOME or ~/.dibyt) with a config file,\n"
                  << "a random access token (owner-only file) and the agent database. Nothing existing\n"
                  << "is overwritten. No cloud account is needed.\n\n"
                  << "Settings: data_bind, data_port, api_port, api_origins (comma-separated), cloud_url,\n"
                  << "cloud_device_id, cloud_ca_file, source_token_file, advertise_endpoint.\n"
                  << "dibyt-server reads them at start; restart it after a change.\n";
        return;
    }

    if (subcommand == "cloud") {
        std::cout << "Usage: dibyt cloud link --url <https://...> --device <dev_id> [--credential-file <file>]\n"
                  << "                        [--ca-file <pem>] [--home <dir>]\n"
                  << "       dibyt cloud status [--home <dir>] [--json]\n"
                  << "       dibyt cloud unlink [--home <dir>]\n\n"
                  << "Optional. Links this agent to a Dibyt cloud account so the website can show its\n"
                  << "collections and transfers and send pause/resume/cancel/retry commands.\n"
                  << "Create the device on the website first; it shows the credential once. Pass it\n"
                  << "in a file (--credential-file) or in DIBYT_DEVICE_CREDENTIAL, never as an argument.\n"
                  << "The cloud gets metadata only (names, totals, states), never file names or bytes.\n"
                  << "dibyt-server does the syncing; restart it after linking.\n";
        return;
    }

    if (subcommand == "collections" || subcommand == "transfers" || subcommand == "status") {
        std::cout << "Usage: dibyt collections list | show <col_id> [--home <dir>] [--json]\n"
                  << "       dibyt transfers list | show <trf_id> [--home <dir>] [--json]\n"
                  << "       dibyt status [--transfer <trf_id>] [--home <dir>] [--json]\n\n"
                  << "collections  Collections published from this agent home.\n"
                  << "transfers    Downloads started from this agent home, with durable progress.\n"
                  << "status       Agent home, counts, and whether dibyt-server and its local API\n"
                  << "             answer on the configured ports. With --transfer, one transfer.\n";
        return;
    }

    std::cout << "Dibyt — " << core::kProductTagline << "\n\n"
              << "Usage: dibyt <command> [options]\n\n"
              << "Commands:\n"
              << "  init             Create the agent home: config, access token, database\n"
              << "  config           Show or change agent settings\n"
              << "  publish          Scan a local folder and publish an immutable manifest\n"
              << "  collections      List or show published collections\n"
              << "  fetch            Download a collection from a dibyt-server (or copy a folder)\n"
              << "  transfers        List or show transfers\n"
              << "  pause            Pause a running transfer (keeps verified progress)\n"
              << "  resume           Continue a paused, failed or interrupted transfer\n"
              << "  retry            Resume a failed transfer\n"
              << "  cancel           Stop a transfer and delete its partial files\n"
              << "  status           Agent status, or one transfer with --transfer\n"
              << "  cloud            Link this agent to a Dibyt cloud account (optional)\n"
              << "  help             Display help for a specific command\n\n"
              << "Run the server (data plane + local API) with: dibyt-server [--home <dir>]\n\n"
              << "Global Options:\n"
              << "  -v, --version    Show version descriptors\n"
              << "  -h, --help       Show help options\n"
              << "      --json       Output results in structured JSON\n"
              << "      --quiet      Suppress non-essential progress lines\n"
              << "      --verbose    Enable detailed operational diagnostics\n";
}

} // namespace dibyt::cli
