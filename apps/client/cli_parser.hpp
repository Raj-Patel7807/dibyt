#pragma once

#include <string>
#include <vector>
#include <string_view>
#include <cstdint>

namespace dibyt::cli {

// Standardized, stable process exit codes
enum class ExitCode : int {
    kSuccess = 0,
    kUsageError = 1,
    kNetworkFailure = 2,
    kIntegrityFailure = 3,
    kStorageError = 4,
    kPaused = 5,        // fetch/resume stopped by a pause; continue with `dibyt resume`
    kCanceled = 6,      // fetch/resume stopped by a cancel
    kInterrupted = 130
};

struct CommandOptions {
    std::string command;
    std::string path;
    std::string name;
    std::string host{"127.0.0.1"};
    uint16_t port{9080};
    uint32_t workers{4};
    std::string dest_dir;
    std::string db_path;        // publish: SQLite state database to record the manifest in
    std::string collection_id;  // publish: collection to add a version to; fetch: collection to download
    std::string token_file;     // fetch/resume: file holding the access token (else DIBYT_ACCESS_TOKEN)
    std::string transfer_id;    // pause/resume/cancel/retry/status: transfer to act on
    std::string home;           // agent home folder (else DIBYT_HOME, else ~/.dibyt)
    std::string cloud_url;      // cloud link: https://... address of the cloud API
    std::string device_id;      // cloud link: dev_... created on the website
    std::string credential_file; // cloud link: file holding the device credential (else DIBYT_DEVICE_CREDENTIAL)
    std::string ca_file;        // cloud link: extra trusted CA certificate (PEM)
    std::string fingerprint;    // fetch --collection: pinned TLS fingerprint of the server
    std::string share;          // fetch: share link (https://.../share#dsh_...) or its token
    std::vector<std::string> files; // fetch: only these manifest paths ("dir/" = a folder)
    std::vector<std::string> args; // positional words after the command, e.g. "set data_port 9090"
    bool json{false};
    bool quiet{false};
    bool verbose{false};
    bool overwrite{false};
    bool show_version{false};
    bool show_help{false};
};

// Parse command line arguments into structured options
[[nodiscard]] ExitCode parse_arguments(
    int argc, 
    char* argv[], 
    CommandOptions& out_opts, 
    std::string& out_error_msg
);

// Display top-level and subcommand help screens
void print_help(std::string_view subcommand = "");

} // namespace dibyt::cli
