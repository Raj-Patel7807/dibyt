#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "common/error.hpp"

// The agent home folder holds everything a local (cloud-free) Dibyt agent needs:
//   config     settings, one `key = value` per line
//   token      access token for the data plane and the local API (owner-only file)
//   dibyt.db   published collections and the list of known transfer folders
namespace dibyt::home {

struct HomeConfig {
    std::string data_bind{"127.0.0.1"};
    uint16_t data_port{9080};
    uint16_t api_port{9081};
    // Browser origins allowed to call the local API (comma-separated). Never "*".
    std::string api_origins{"http://127.0.0.1:3000,http://localhost:3000"};
};

struct HomePaths {
    std::filesystem::path root;
    std::filesystem::path config;
    std::filesystem::path token;
    std::filesystem::path db;
};

// Folder chosen by `--home`, else DIBYT_HOME, else ~/.dibyt (%USERPROFILE%\.dibyt).
[[nodiscard]] std::filesystem::path resolve(std::string_view home_flag);
[[nodiscard]] HomePaths paths_for(const std::filesystem::path& root);

// Creates the folder, a default config and a new random token when they are
// missing. Existing files are never changed. out_created is true if anything was new.
[[nodiscard]] core::ErrorCode init(const std::filesystem::path& root, bool& out_created, std::string& out_error);

// A missing config file means defaults. Unknown keys and bad values are errors.
[[nodiscard]] core::ErrorCode load_config(const std::filesystem::path& root, HomeConfig& out,
                                          std::string& out_error);
[[nodiscard]] core::ErrorCode save_config(const std::filesystem::path& root, const HomeConfig& config);
[[nodiscard]] core::ErrorCode set_value(HomeConfig& config, std::string_view key, std::string_view value,
                                        std::string& out_error);
[[nodiscard]] std::vector<std::pair<std::string, std::string>> entries(const HomeConfig& config);

// First non-empty, non-comment line of the token file.
[[nodiscard]] core::ErrorCode read_token(const std::filesystem::path& token_file, std::string& out_token);

} // namespace dibyt::home
