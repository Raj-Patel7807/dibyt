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

        // 6. pause / resume / cancel need both --transfer and --dest
        for (const char* command : {"pause", "resume", "cancel"}) {
            dibyt::cli::CommandOptions ok;
            assert(parse({"dibyt", command, "--transfer", "trf_X", "--dest", "out"}, ok) ==
                   dibyt::cli::ExitCode::kSuccess);
            assert(ok.command == command && ok.transfer_id == "trf_X" && ok.dest_dir == "out");
            dibyt::cli::CommandOptions no_dest;
            assert(parse({"dibyt", command, "--transfer", "trf_X"}, no_dest) == dibyt::cli::ExitCode::kUsageError);
            dibyt::cli::CommandOptions no_id;
            assert(parse({"dibyt", command, "--dest", "out"}, no_id) == dibyt::cli::ExitCode::kUsageError);
        }
        dibyt::cli::CommandOptions resume_opts;
        assert(parse({"dibyt", "resume", "--transfer", "trf_X", "--dest", "out", "--token-file", "tok", "--workers",
                      "2"},
                     resume_opts) == dibyt::cli::ExitCode::kSuccess);
        assert(resume_opts.token_file == "tok" && resume_opts.workers == 2);
    }

    std::cout << "[SMOKE_TEST_PASSED] CLI parsing and validation logic verified successfully.\n";
    return 0;
}
