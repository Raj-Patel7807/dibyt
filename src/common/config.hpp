#pragma once

#include <string>
#include <string_view>
#include <cstdint>
#include <chrono>
#include <optional>
#include <filesystem>
#include "common/error.hpp"

namespace dibyt::observability {

struct RuntimeConfig {
    std::string data_bind_address{"127.0.0.1"};
    uint16_t data_port{9080};
    std::string management_bind_address{"127.0.0.1"};
    uint16_t management_port{9081};

    uint32_t default_workers{4};
    uint32_t max_peer_connections{64};
    uint32_t chunk_size_bytes{65536};            // 64 KiB
    uint32_t checkpoint_interval_bytes{1048576}; // 1 MiB
    uint32_t lease_ttl_seconds{15};
    uint32_t socket_timeout_seconds{30};

    std::filesystem::path db_path{"./dibyt.db"};
    std::filesystem::path staging_dir{"./.dibyt-staging"};

    std::string log_level{"info"};
    std::string log_format{"console"};
    bool tls_enabled{false};
};

// Value of an environment variable, or nullopt if it is not set.
[[nodiscard]] std::optional<std::string> get_env_var(const char* name);

// Strict validation of configuration parameters
[[nodiscard]] core::ErrorCode validate_config(
    const RuntimeConfig& cfg, 
    std::string& out_error_detail
);

// Load configuration respecting precedence: CLI > Env > Defaults.
// A malformed or out-of-range numeric env value keeps the default and, when
// out_error is given, the first such problem is described there.
[[nodiscard]] RuntimeConfig load_config_with_env(
    std::optional<std::string_view> data_bind = std::nullopt,
    std::optional<uint16_t> data_port = std::nullopt,
    std::optional<uint32_t> workers = std::nullopt,
    std::string* out_error = nullptr
);

} // namespace dibyt::observability
