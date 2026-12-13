#include <cassert>
#include <iostream>
#include <vector>
#include <string>
#include "cli_parser.hpp"

// Unit test suite for CLI argument parser, option validation, and exit codes
int main() {
    std::cout << "[TEST] Running CLI Parser & Product Experience Tests...\n";

    // 1. Version flag parsing
    {
        char* args[] = {const_cast<char*>("dibyt"), const_cast<char*>("--version")};
        dibyt::cli::CommandOptions opts;
        std::string err;
        assert(dibyt::cli::parse_arguments(2, args, opts, err) == dibyt::cli::ExitCode::kSuccess);
        assert(opts.show_version);
    }

    // 2. Publish command validation
    {
        char* args[] = {
            const_cast<char*>("dibyt"),
            const_cast<char*>("publish"),
            const_cast<char*>("--path"),
            const_cast<char*>("/tmp/data"),
            const_cast<char*>("--name"),
            const_cast<char*>("dataset_v1"),
            const_cast<char*>("--json")
        };
        dibyt::cli::CommandOptions opts;
        std::string err;
        assert(dibyt::cli::parse_arguments(7, args, opts, err) == dibyt::cli::ExitCode::kSuccess);
        assert(opts.command == "publish");
        assert(opts.path == "/tmp/data");
        assert(opts.name == "dataset_v1");
        assert(opts.json);
    }

    // 3. Publish missing required --path argument
    {
        char* args[] = {const_cast<char*>("dibyt"), const_cast<char*>("publish")};
        dibyt::cli::CommandOptions opts;
        std::string err;
        assert(dibyt::cli::parse_arguments(2, args, opts, err) == dibyt::cli::ExitCode::kUsageError);
        assert(!err.empty());
    }

    // 4. Unknown subcommand error
    {
        char* args[] = {const_cast<char*>("dibyt"), const_cast<char*>("magic_command")};
        dibyt::cli::CommandOptions opts;
        std::string err;
        assert(dibyt::cli::parse_arguments(2, args, opts, err) == dibyt::cli::ExitCode::kUsageError);
    }

    // 5. fetch needs exactly one source: --collection (remote) or --path (local)
    {
        const auto parse = [](std::vector<std::string> words, dibyt::cli::CommandOptions& opts) {
            std::vector<char*> argv;
            for (auto& w : words) {
                argv.push_back(w.data());
            }
            std::string err;
            return dibyt::cli::parse_arguments(static_cast<int>(argv.size()), argv.data(), opts, err);
        };
        dibyt::cli::CommandOptions remote;
        assert(parse({"dibyt", "fetch", "--collection", "col_X", "--dest", "out", "--host", "10.0.0.2",
                      "--port", "9090", "--token-file", "tok"},
                     remote) == dibyt::cli::ExitCode::kSuccess);
        assert(remote.collection_id == "col_X" && remote.host == "10.0.0.2" && remote.port == 9090);
        assert(remote.token_file == "tok");

        dibyt::cli::CommandOptions both;
        assert(parse({"dibyt", "fetch", "--collection", "col_X", "--path", "src", "--dest", "out"}, both) ==
               dibyt::cli::ExitCode::kUsageError);
        dibyt::cli::CommandOptions neither;
        assert(parse({"dibyt", "fetch", "--dest", "out"}, neither) == dibyt::cli::ExitCode::kUsageError);
        dibyt::cli::CommandOptions local;
        assert(parse({"dibyt", "fetch", "--path", "src", "--dest", "out"}, local) == dibyt::cli::ExitCode::kSuccess);

        // 5b. fetch --share with --cloud and a --files selection
        dibyt::cli::CommandOptions share;
        assert(parse({"dibyt", "fetch", "--share", "https://c.example/share#dsh_X", "--cloud", "https://c.example",
                      "--files", "docs/,,big.bin", "--dest", "out"},
                     share) == dibyt::cli::ExitCode::kSuccess);
        assert(share.share == "https://c.example/share#dsh_X" && share.cloud_url == "https://c.example");
        assert((share.files == std::vector<std::string>{"docs/", "big.bin"}));
        dibyt::cli::CommandOptions share_and_collection;
        assert(parse({"dibyt", "fetch", "--share", "dsh_X", "--collection", "col_X", "--dest", "out"},
                     share_and_collection) == dibyt::cli::ExitCode::kUsageError);
        // 5c. --fingerprint pins the server's TLS certificate (normalized to lowercase hex)
        const std::string hex(64, 'a');
        dibyt::cli::CommandOptions pinned;
        assert(parse({"dibyt", "fetch", "--collection", "col_X", "--fingerprint", "SHA256:" + std::string(64, 'A'),
                      "--dest", "out"},
                     pinned) == dibyt::cli::ExitCode::kSuccess);
        assert(pinned.fingerprint == hex);
        dibyt::cli::CommandOptions short_pin;
        assert(parse({"dibyt", "fetch", "--collection", "col_X", "--fingerprint", "abcd", "--dest", "out"},
                     short_pin) == dibyt::cli::ExitCode::kUsageError);
        dibyt::cli::CommandOptions pin_with_share;
        assert(parse({"dibyt", "fetch", "--share", "dsh_X", "--fingerprint", hex, "--dest", "out"},
                     pin_with_share) == dibyt::cli::ExitCode::kUsageError);
        dibyt::cli::CommandOptions files_with_path;
        assert(parse({"dibyt", "fetch", "--path", "src", "--files", "a", "--dest", "out"}, files_with_path) ==
               dibyt::cli::ExitCode::kUsageError);

        // 6. pause / resume / cancel / retry need --transfer; --dest is optional
        //    (the agent home remembers where each transfer lives)
        for (const char* command : {"pause", "resume", "cancel", "retry"}) {
            dibyt::cli::CommandOptions ok;
            assert(parse({"dibyt", command, "--transfer", "trf_X", "--dest", "out"}, ok) ==
                   dibyt::cli::ExitCode::kSuccess);
            assert(ok.command == command && ok.transfer_id == "trf_X" && ok.dest_dir == "out");
            dibyt::cli::CommandOptions no_dest;
            assert(parse({"dibyt", command, "--transfer", "trf_X"}, no_dest) == dibyt::cli::ExitCode::kSuccess);
            dibyt::cli::CommandOptions no_id;
            assert(parse({"dibyt", command, "--dest", "out"}, no_id) == dibyt::cli::ExitCode::kUsageError);
            dibyt::cli::CommandOptions extra_word;
            assert(parse({"dibyt", command, "--transfer", "trf_X", "now"}, extra_word) ==
                   dibyt::cli::ExitCode::kUsageError);
        }
        dibyt::cli::CommandOptions resume_opts;
        assert(parse({"dibyt", "resume", "--transfer", "trf_X", "--dest", "out", "--token-file", "tok", "--workers",
                      "2"},
                     resume_opts) == dibyt::cli::ExitCode::kSuccess);
        assert(resume_opts.token_file == "tok" && resume_opts.workers == 2);

        // 7. init / config / collections / transfers / status
        dibyt::cli::CommandOptions init;
        assert(parse({"dibyt", "init", "--home", "h"}, init) == dibyt::cli::ExitCode::kSuccess && init.home == "h");
        dibyt::cli::CommandOptions show;
        assert(parse({"dibyt", "config", "show"}, show) == dibyt::cli::ExitCode::kSuccess);
        dibyt::cli::CommandOptions set;
        assert(parse({"dibyt", "config", "set", "api_port", "9500"}, set) == dibyt::cli::ExitCode::kSuccess);
        assert(set.args.size() == 3 && set.args[1] == "api_port" && set.args[2] == "9500");
        dibyt::cli::CommandOptions set_missing;
        assert(parse({"dibyt", "config", "set", "api_port"}, set_missing) == dibyt::cli::ExitCode::kUsageError);
        dibyt::cli::CommandOptions config_none;
        assert(parse({"dibyt", "config"}, config_none) == dibyt::cli::ExitCode::kUsageError);
        for (const char* command : {"collections", "transfers"}) {
            dibyt::cli::CommandOptions list;
            assert(parse({"dibyt", command, "list", "--json"}, list) == dibyt::cli::ExitCode::kSuccess && list.json);
            dibyt::cli::CommandOptions one;
            assert(parse({"dibyt", command, "show", "x_1"}, one) == dibyt::cli::ExitCode::kSuccess);
            dibyt::cli::CommandOptions no_id;
            assert(parse({"dibyt", command, "show"}, no_id) == dibyt::cli::ExitCode::kUsageError);
            dibyt::cli::CommandOptions bad;
            assert(parse({"dibyt", command, "delete", "x_1"}, bad) == dibyt::cli::ExitCode::kUsageError);
        }
        dibyt::cli::CommandOptions status;
        assert(parse({"dibyt", "status", "--transfer", "trf_X"}, status) == dibyt::cli::ExitCode::kSuccess);
        dibyt::cli::CommandOptions publish_words;
        assert(parse({"dibyt", "publish", "--path", "p", "extra"}, publish_words) == dibyt::cli::ExitCode::kUsageError);
        dibyt::cli::CommandOptions publish_version;
        assert(parse({"dibyt", "publish", "--path", "p", "--collection", "col_X"}, publish_version) ==
               dibyt::cli::ExitCode::kSuccess);

        // 8. cloud link / status / unlink
        dibyt::cli::CommandOptions link;
        assert(parse({"dibyt", "cloud", "link", "--url", "https://c.example", "--device", "dev_X", "--credential-file",
                      "cred", "--ca-file", "ca.pem"}, link) == dibyt::cli::ExitCode::kSuccess);
        assert(link.cloud_url == "https://c.example" && link.device_id == "dev_X" && link.credential_file == "cred" &&
               link.ca_file == "ca.pem");
        dibyt::cli::CommandOptions no_url;
        assert(parse({"dibyt", "cloud", "link", "--device", "dev_X"}, no_url) == dibyt::cli::ExitCode::kUsageError);
        dibyt::cli::CommandOptions no_device;
        assert(parse({"dibyt", "cloud", "link", "--url", "https://c"}, no_device) == dibyt::cli::ExitCode::kUsageError);
        for (const char* word : {"status", "unlink"}) {
            dibyt::cli::CommandOptions ok;
            assert(parse({"dibyt", "cloud", word}, ok) == dibyt::cli::ExitCode::kSuccess);
        }
        dibyt::cli::CommandOptions bad;
        assert(parse({"dibyt", "cloud", "upload"}, bad) == dibyt::cli::ExitCode::kUsageError);
        dibyt::cli::CommandOptions none;
        assert(parse({"dibyt", "cloud"}, none) == dibyt::cli::ExitCode::kUsageError);
    }

    std::cout << "[SMOKE_TEST_PASSED] CLI parsing and validation logic verified successfully.\n";
    return 0;
}
