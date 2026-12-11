#include <cassert>
#include <cstdlib>
#include <iostream>
#include <sstream>
#include <string>
#include "dibyt/observability/config.hpp"
#include "dibyt/observability/logger.hpp"

namespace {

void set_env(const char* name, const char* value) {
#if defined(_WIN32)
    (void)_putenv_s(name, value);
#else
    (void)setenv(name, value, 1);
#endif
}

void unset_env(const char* name) {
#if defined(_WIN32)
    (void)_putenv_s(name, "");
#else
    (void)unsetenv(name);
#endif
}

} // namespace

// Test suite for runtime configuration validation, precedence, structured logging, and metrics
int main() {
    std::cout << "[TEST] Running Observability, Config & Metrics Tests...\n";

    // 1. Config Validation
    {
        dibyt::observability::RuntimeConfig invalid_cfg;
        invalid_cfg.data_port = 0;
        std::string err;
        assert(dibyt::observability::validate_config(invalid_cfg, err) == dibyt::core::ErrorCode::kInvalidArgument);
        assert(!err.empty());

        dibyt::observability::RuntimeConfig valid_cfg;
        valid_cfg.data_port = 9080;
        valid_cfg.management_port = 9081;
        valid_cfg.default_workers = 8;
        assert(dibyt::observability::validate_config(valid_cfg, err) == dibyt::core::ErrorCode::kOk);
    }

    // 2. Precedence (CLI flag overrides defaults)
    {
        auto loaded = dibyt::observability::load_config_with_env(
            std::nullopt, 9999, 12
        );
        assert(loaded.data_port == 9999);
        assert(loaded.default_workers == 12);
    }

    // 3. Metrics Registry Counter Invariants
    {
        auto& metrics = dibyt::observability::MetricsRegistry::instance();
        metrics.record_bytes_transferred(1024);
        metrics.record_files_completed(1);
        metrics.record_retries(2);
        metrics.record_checksum_failures(0);

        assert(metrics.total_bytes_transferred() >= 1024);
        assert(metrics.total_files_completed() >= 1);
        assert(metrics.total_retries() >= 2);

        std::string prom = metrics.export_prometheus_metrics();
        assert(prom.find("dibyt_bytes_transferred_total") != std::string::npos);
        assert(prom.find("dibyt_files_completed_total") != std::string::npos);
    }

    // 4. Structured Logger Redaction Check
    {
        auto& logger = dibyt::observability::StructuredLogger::instance();
        logger.set_format_json(true);
        // Ensure log_event handles secret strings safely
        logger.log_event(
            dibyt::observability::LogLevel::kInfo, 
            "AUTH_TEST", 
            "Worker authenticated with token=supersecretkey1234&mode=plain",
            "sess_01", 
            "task_01"
        );
    }

    // 5. Malformed numeric env values never throw: defaults are kept and reported
    {
        set_env("DIBYT_DATA_PORT", "not-a-port");
        set_env("DIBYT_DEFAULT_WORKERS", "-3");
        std::string err;
        auto loaded = dibyt::observability::load_config_with_env(std::nullopt, std::nullopt,
                                                                 std::nullopt, &err);
        assert(loaded.data_port == 9080 && loaded.default_workers == 4);
        assert(err.find("DIBYT_DATA_PORT") != std::string::npos);

        set_env("DIBYT_DATA_PORT", "70000"); // out of uint16 range
        err.clear();
        loaded = dibyt::observability::load_config_with_env(std::nullopt, std::nullopt,
                                                            std::nullopt, &err);
        assert(loaded.data_port == 9080 && !err.empty());

        set_env("DIBYT_DATA_PORT", "9500");
        unset_env("DIBYT_DEFAULT_WORKERS");
        err.clear();
        loaded = dibyt::observability::load_config_with_env(std::nullopt, std::nullopt,
                                                            std::nullopt, &err);
        assert(loaded.data_port == 9500 && err.empty());
        unset_env("DIBYT_DATA_PORT");
    }

    // 6. Redaction covers every occurrence and every secret key
    {
        using dibyt::observability::redact_secrets;
        const auto out = redact_secrets("token=abc token=def password=hunter2,secret=s3 Bearer xyz");
        assert(out.find("abc") == std::string::npos && out.find("def") == std::string::npos);
        assert(out.find("hunter2") == std::string::npos && out.find("s3") == std::string::npos);
        assert(out.find("xyz") == std::string::npos);
        assert(redact_secrets("no secrets here") == "no secrets here");
    }

    // 7. JSON log lines stay valid when fields contain quotes, backslashes and control bytes
    {
        auto& logger = dibyt::observability::StructuredLogger::instance();
        logger.set_format_json(true);
        std::ostringstream captured;
        auto* previous = std::cout.rdbuf(captured.rdbuf());
        logger.log_event(dibyt::observability::LogLevel::kWarn, "ev\"il",
                         "line1\nline2 \"quoted\" back\\slash \x01 token=leak", "s\"1");
        std::cout.rdbuf(previous);
        const std::string line = captured.str();
        assert(line.find("ev\\\"il") != std::string::npos);
        assert(line.find("line1\\nline2") != std::string::npos);
        assert(line.find("\\\"quoted\\\"") != std::string::npos);
        assert(line.find("back\\\\slash") != std::string::npos);
        assert(line.find('\x01') == std::string::npos);
        assert(line.find("leak") == std::string::npos);
        assert(line.find("s\\\"1") != std::string::npos);
        // Exactly one line: embedded newlines were escaped.
        assert(line.find('\n') == line.size() - 1);
    }

    std::cout << "[SMOKE_TEST_PASSED] Observability, configuration, and metrics verified.\n";
    return 0;
}
