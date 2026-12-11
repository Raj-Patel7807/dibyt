#include "dibyt/observability/config.hpp"
#include <charconv>
#include <cstdlib>
#include <limits>

namespace dibyt::observability {

namespace {

std::optional<std::string> get_env_var(const char* name) {
#if defined(_MSC_VER)
    char* buf = nullptr;
    size_t sz = 0;
    if (_dupenv_s(&buf, &sz, name) == 0 && buf != nullptr) {
        std::string res(buf);
        free(buf);
        return res;
    }
    return std::nullopt;
#else
    const char* val = std::getenv(name);
    if (val != nullptr) {
        return std::string(val);
    }
    return std::nullopt;
#endif
}

// Parses a whole decimal string into T. Rejects empty input, signs, trailing
// characters and values outside T's range, so a bad env value can never throw
// or silently wrap.
template <typename T>
bool parse_unsigned(const std::string& text, T& out) {
    unsigned long long value = 0;
    const char* first = text.data();
    const char* last = text.data() + text.size();
    auto [ptr, ec] = std::from_chars(first, last, value);
    if (text.empty() || ec != std::errc{} || ptr != last ||
        value > std::numeric_limits<T>::max()) {
        return false;
    }
    out = static_cast<T>(value);
    return true;
}

template <typename T>
void apply_env_number(const char* name, T& field, std::string* out_error) {
    auto raw = get_env_var(name);
    if (!raw) {
        return;
    }
    if (!parse_unsigned(*raw, field) && out_error != nullptr && out_error->empty()) {
        *out_error = std::string("Invalid numeric value for ") + name;
    }
}

} // namespace

core::ErrorCode validate_config(const RuntimeConfig& cfg, std::string& out_error_detail) {
    if (cfg.data_port == 0) {
        out_error_detail = "Data port cannot be 0";
        return core::ErrorCode::kInvalidArgument;
    }
    if (cfg.management_port == 0 || cfg.management_port == cfg.data_port) {
        out_error_detail = "Management port cannot be 0 and cannot equal data port";
        return core::ErrorCode::kInvalidArgument;
    }
    if (cfg.default_workers == 0 || cfg.default_workers > 32) {
        out_error_detail = "Workers must be between 1 and 32";
        return core::ErrorCode::kInvalidArgument;
    }
    if (cfg.chunk_size_bytes < 1024 || cfg.chunk_size_bytes > 16777216) {
        out_error_detail = "Chunk size must be between 1 KiB and 16 MiB";
        return core::ErrorCode::kInvalidArgument;
    }
    if (cfg.checkpoint_interval_bytes < cfg.chunk_size_bytes) {
        out_error_detail = "Checkpoint interval must be greater than or equal to chunk size";
        return core::ErrorCode::kInvalidArgument;
    }
    return core::ErrorCode::kOk;
}

RuntimeConfig load_config_with_env(
    std::optional<std::string_view> data_bind,
    std::optional<uint16_t> data_port,
    std::optional<uint32_t> workers,
    std::string* out_error
) {
    RuntimeConfig cfg;

    // 1. Environment variables
    if (auto env_bind = get_env_var("DIBYT_DATA_BIND_ADDRESS")) {
        cfg.data_bind_address = *env_bind;
    }
    apply_env_number("DIBYT_DATA_PORT", cfg.data_port, out_error);
    apply_env_number("DIBYT_DEFAULT_WORKERS", cfg.default_workers, out_error);
    apply_env_number("DIBYT_CHUNK_SIZE_BYTES", cfg.chunk_size_bytes, out_error);
    apply_env_number("DIBYT_CHECKPOINT_INTERVAL_BYTES", cfg.checkpoint_interval_bytes, out_error);

    // 2. Explicit CLI flags override environment variables
    if (data_bind.has_value()) {
        cfg.data_bind_address = std::string(*data_bind);
    }
    if (data_port.has_value()) {
        cfg.data_port = *data_port;
    }
    if (workers.has_value()) {
        cfg.default_workers = *workers;
    }

    return cfg;
}

} // namespace dibyt::observability
