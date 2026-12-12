#include "common/home.hpp"

#include <charconv>
#include <fstream>
#include <random>
#include "common/config.hpp"
#include "common/contracts.hpp"
#include "common/networking/http_client.hpp"

namespace dibyt::home {

namespace {

using core::ErrorCode;

std::string trim(std::string_view text) {
    const auto first = text.find_first_not_of(" \t\r");
    if (first == std::string_view::npos) {
        return {};
    }
    const auto last = text.find_last_not_of(" \t\r");
    return std::string(text.substr(first, last - first + 1));
}

bool parse_port(std::string_view text, uint16_t& out) {
    uint32_t value = 0;
    const char* end = text.data() + text.size();
    auto [ptr, ec] = std::from_chars(text.data(), end, value);
    if (text.empty() || ec != std::errc{} || ptr != end || value < 1 || value > 65535) {
        return false;
    }
    out = static_cast<uint16_t>(value);
    return true;
}

std::string random_token() {
    static constexpr char kHex[] = "0123456789abcdef";
    std::random_device rd;
    std::string token;
    for (int i = 0; i < 32; ++i) {
        const auto byte = static_cast<unsigned>(rd()) & 0xFFu;
        token.push_back(kHex[byte >> 4]);
        token.push_back(kHex[byte & 0x0Fu]);
    }
    return token;
}

void owner_only(const std::filesystem::path& path) {
    std::error_code ec;
    std::filesystem::permissions(path, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::replace, ec);
}

// Writes to a temporary file, then renames it over the target.
ErrorCode write_file(const std::filesystem::path& path, const std::string& content, bool secret) {
    const auto tmp = std::filesystem::path(path.string() + ".tmp");
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) {
            return ErrorCode::kStorageError;
        }
        if (secret) {
            owner_only(tmp);
        }
        out << content;
        if (!out.flush()) {
            return ErrorCode::kStorageError;
        }
    }
    std::error_code ec;
    std::filesystem::rename(tmp, path, ec);
    return ec ? ErrorCode::kStorageError : ErrorCode::kOk;
}

} // namespace

std::filesystem::path resolve(std::string_view home_flag) {
    if (!home_flag.empty()) {
        return std::filesystem::path(home_flag);
    }
    if (auto env = observability::get_env_var("DIBYT_HOME"); env && !env->empty()) {
        return std::filesystem::path(*env);
    }
#if defined(_WIN32)
    const auto user = observability::get_env_var("USERPROFILE");
#else
    const auto user = observability::get_env_var("HOME");
#endif
    return std::filesystem::path(user.value_or(".")) / ".dibyt";
}

HomePaths paths_for(const std::filesystem::path& root) {
    return {root, root / "config", root / "token", root / "dibyt.db", root / "cloud_credential"};
}

ErrorCode init(const std::filesystem::path& root, bool& out_created, std::string& out_error) {
    out_created = false;
    const auto paths = paths_for(root);
    std::error_code ec;
    if (!std::filesystem::exists(root, ec)) {
        if (!std::filesystem::create_directories(root, ec) || ec) {
            out_error = "cannot create " + root.string();
            return ErrorCode::kStorageError;
        }
        std::filesystem::permissions(root, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace,
                                     ec);
        out_created = true;
    } else if (!std::filesystem::is_directory(root, ec)) {
        out_error = root.string() + " exists and is not a folder";
        return ErrorCode::kConflict;
    }
    if (!std::filesystem::exists(paths.config, ec)) {
        if (auto err = save_config(root, HomeConfig{}); err != ErrorCode::kOk) {
            out_error = "cannot write " + paths.config.string();
            return err;
        }
        out_created = true;
    }
    if (!std::filesystem::exists(paths.token, ec)) {
        if (auto err = write_file(paths.token, random_token() + "\n", true); err != ErrorCode::kOk) {
            out_error = "cannot write " + paths.token.string();
            return err;
        }
        out_created = true;
    }
    return ErrorCode::kOk;
}

ErrorCode load_config(const std::filesystem::path& root, HomeConfig& out, std::string& out_error) {
    out = HomeConfig{};
    std::ifstream in(paths_for(root).config);
    if (!in) {
        return ErrorCode::kOk; // defaults
    }
    std::string line;
    int line_no = 0;
    while (std::getline(in, line)) {
        ++line_no;
        const auto text = trim(line);
        if (text.empty() || text[0] == '#') {
            continue;
        }
        const auto eq = text.find('=');
        if (eq == std::string::npos) {
            out_error = "config line " + std::to_string(line_no) + ": expected key = value";
            return ErrorCode::kInvalidArgument;
        }
        if (auto err = set_value(out, trim(text.substr(0, eq)), trim(text.substr(eq + 1)), out_error);
            err != ErrorCode::kOk) {
            out_error = "config line " + std::to_string(line_no) + ": " + out_error;
            return err;
        }
    }
    return ErrorCode::kOk;
}

ErrorCode save_config(const std::filesystem::path& root, const HomeConfig& config) {
    std::string content = "# Dibyt agent settings. Change with: dibyt config set <key> <value>\n";
    for (const auto& [key, value] : entries(config)) {
        content += key + " = " + value + "\n";
    }
    return write_file(paths_for(root).config, content, false);
}

ErrorCode set_value(HomeConfig& config, std::string_view key, std::string_view value, std::string& out_error) {
    if (key == "data_port" || key == "api_port") {
        uint16_t port = 0;
        if (!parse_port(value, port)) {
            out_error = std::string(key) + " must be a number between 1 and 65535";
            return ErrorCode::kInvalidArgument;
        }
        (key == "data_port" ? config.data_port : config.api_port) = port;
        return ErrorCode::kOk;
    }
    if (key == "data_bind") {
        if (value.empty() || value.find_first_of(" \t,") != std::string_view::npos) {
            out_error = "data_bind must be one IP address";
            return ErrorCode::kInvalidArgument;
        }
        config.data_bind = std::string(value);
        return ErrorCode::kOk;
    }
    if (key == "api_origins") {
        if (value.find('*') != std::string_view::npos) {
            out_error = "api_origins cannot contain '*'; list each origin";
            return ErrorCode::kInvalidArgument;
        }
        config.api_origins = std::string(value);
        return ErrorCode::kOk;
    }
    if (key == "cloud_url") {
        networking::HttpUrl url;
        if (!value.empty() && networking::parse_http_url(value, url, out_error) != ErrorCode::kOk) {
            return ErrorCode::kInvalidArgument;
        }
        config.cloud_url = std::string(value);
        return ErrorCode::kOk;
    }
    if (key == "cloud_device_id") {
        if (!value.empty() && !core::contract::is_valid_id(core::contract::IdKind::kDevice, value)) {
            out_error = "cloud_device_id must look like dev_<26 characters>";
            return ErrorCode::kInvalidArgument;
        }
        config.cloud_device_id = std::string(value);
        return ErrorCode::kOk;
    }
    if (key == "advertise_endpoint") {
        const auto colon = value.rfind(':');
        uint16_t port = 0;
        if (!value.empty() && (colon == std::string_view::npos || colon == 0 ||
                               value.find_first_of(" \t,/") != std::string_view::npos ||
                               !parse_port(value.substr(colon + 1), port))) {
            out_error = "advertise_endpoint must be host:port, for example 203.0.113.7:9080";
            return ErrorCode::kInvalidArgument;
        }
        config.advertise_endpoint = std::string(value);
        return ErrorCode::kOk;
    }
    if (key == "cloud_ca_file" || key == "source_token_file") {
        (key == "cloud_ca_file" ? config.cloud_ca_file : config.source_token_file) = std::string(value);
        return ErrorCode::kOk;
    }
    out_error = "unknown setting '" + std::string(key) +
                "' (data_bind, data_port, api_port, api_origins, cloud_url, cloud_device_id, cloud_ca_file, "
                "source_token_file, advertise_endpoint)";
    return ErrorCode::kInvalidArgument;
}

std::vector<std::pair<std::string, std::string>> entries(const HomeConfig& config) {
    return {{"data_bind", config.data_bind},
            {"data_port", std::to_string(config.data_port)},
            {"api_port", std::to_string(config.api_port)},
            {"api_origins", config.api_origins},
            {"cloud_url", config.cloud_url},
            {"cloud_device_id", config.cloud_device_id},
            {"cloud_ca_file", config.cloud_ca_file},
            {"source_token_file", config.source_token_file},
            {"advertise_endpoint", config.advertise_endpoint}};
}

ErrorCode write_secret(const std::filesystem::path& file, std::string_view value) {
    return write_file(file, std::string(value) + "\n", true);
}

ErrorCode read_token(const std::filesystem::path& token_file, std::string& out_token) {
    std::ifstream in(token_file);
    if (!in) {
        return ErrorCode::kNotFound;
    }
    std::string line;
    while (std::getline(in, line)) {
        auto text = trim(line);
        if (!text.empty() && text[0] != '#') {
            out_token = std::move(text);
            return ErrorCode::kOk;
        }
    }
    return ErrorCode::kNotFound;
}

} // namespace dibyt::home
