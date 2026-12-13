// Agent home: init creates config, token and keeps existing files; config values are
// validated; unknown keys and wildcard CORS origins are rejected.

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#include "common/home.hpp"

namespace fs = std::filesystem;
using dibyt::core::ErrorCode;
namespace home = dibyt::home;

namespace {

void check(bool condition, const char* what) {
    if (!condition) {
        std::cerr << "FAILED: " << what << "\n";
        std::abort();
    }
}

} // namespace

int main() {
    const fs::path root = fs::temp_directory_path() / "dibyt_home_test" / "agent";
    fs::remove_all(root.parent_path());

    check(home::resolve(root.string()) == root, "--home wins");

    bool created = false;
    std::string error;
    check(home::init(root, created, error) == ErrorCode::kOk && created, "init creates the home");
    const auto paths = home::paths_for(root);
    check(fs::is_regular_file(paths.config) && fs::is_regular_file(paths.token), "config and token written");
    std::string token;
    check(home::read_token(paths.token, token) == ErrorCode::kOk, "token readable");
    check(token.size() == 64 && token.find_first_not_of("0123456789abcdef") == std::string::npos,
          "token is 32 random bytes in hex");
#if !defined(_WIN32)
    const auto perms = fs::status(paths.token).permissions();
    check((perms & (fs::perms::group_all | fs::perms::others_all)) == fs::perms::none, "token is owner-only");
#endif

    check(home::init(root, created, error) == ErrorCode::kOk && !created, "second init changes nothing");
    std::string again;
    check(home::read_token(paths.token, again) == ErrorCode::kOk && again == token, "token kept");

    home::HomeConfig config;
    check(home::load_config(root, config, error) == ErrorCode::kOk, "load defaults");
    check(config.data_port == 9080 && config.api_port == 9081 && config.data_bind == "127.0.0.1", "defaults");

    check(home::set_value(config, "data_port", "9100", error) == ErrorCode::kOk, "set data_port");
    check(home::set_value(config, "api_port", "0", error) == ErrorCode::kInvalidArgument, "port 0 rejected");
    check(home::set_value(config, "api_port", "70000", error) == ErrorCode::kInvalidArgument, "port range");
    check(home::set_value(config, "api_port", "12x", error) == ErrorCode::kInvalidArgument, "port digits");
    check(home::set_value(config, "api_origins", "*", error) == ErrorCode::kInvalidArgument, "wildcard origin");
    check(home::set_value(config, "data_bind", "0.0.0.0", error) == ErrorCode::kOk, "set bind");
    check(home::set_value(config, "colour", "blue", error) == ErrorCode::kInvalidArgument, "unknown key");
    check(home::save_config(root, config) == ErrorCode::kOk, "save");

    home::HomeConfig loaded;
    check(home::load_config(root, loaded, error) == ErrorCode::kOk && loaded.data_port == 9100 &&
              loaded.data_bind == "0.0.0.0",
          "values survive a reload");

    { std::ofstream(paths.config, std::ios::app) << "nonsense line\n"; }
    check(home::load_config(root, loaded, error) == ErrorCode::kInvalidArgument &&
              error.find("line") != std::string::npos,
          "bad config line reported with its number");

    // A file where the home folder should be is refused.
    const fs::path not_a_folder = root.parent_path() / "file";
    { std::ofstream(not_a_folder) << "x"; }
    check(home::init(not_a_folder, created, error) == ErrorCode::kConflict, "home path is a file");

    fs::remove_all(root.parent_path());
    std::cout << "test_home: all passed\n";
    return 0;
}
