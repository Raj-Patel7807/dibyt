#include <iostream>
#include <filesystem>
#include <fstream>
#include <vector>
#include "cli_parser.hpp"
#include "common/config.hpp"
#include "common/contracts.hpp"
#include "common/version.hpp"
#include "common/manifest/manifest.hpp"
#include "common/storage/database.hpp"
#include "common/transfer/engine.hpp"

namespace {

struct PublishResult {
    std::string collection_id;
    std::string manifest_id;
    uint32_t version{1};
};

// Records the scanned manifest in the local state database so dibyt-server can serve
// it. Without --collection a new collection is created; with it, the manifest becomes
// the next version of that collection. All writes commit atomically.
dibyt::core::ErrorCode persist_manifest(const std::string& db_path,
                                        const std::string& existing_collection,
                                        const std::string& root_path,
                                        const dibyt::manifest::Manifest& manifest,
                                        PublishResult& out, std::string& out_error) {
    using dibyt::core::ErrorCode;
    using dibyt::core::contract::IdKind;

    dibyt::storage::Database db;
    if (auto err = db.open(db_path); err != ErrorCode::kOk) {
        out_error = "cannot open state database " + db_path;
        return err;
    }

    dibyt::storage::Transaction tx(db);
    if (existing_collection.empty()) {
        dibyt::storage::CollectionRecord col;
        col.id = dibyt::core::CollectionId(dibyt::core::contract::generate_id(IdKind::kCollection));
        col.name = manifest.collection_name;
        col.root_path = root_path;
        col.total_size_bytes = manifest.total_size_bytes;
        col.file_count = manifest.files.size();
        col.created_at = manifest.created_epoch_sec;
        if (auto err = db.insert_collection(col); err != ErrorCode::kOk) {
            out_error = "cannot record collection";
            return err;
        }
        out.collection_id = col.id.value();
        out.version = 1;
    } else {
        if (!dibyt::core::contract::is_valid_id(IdKind::kCollection, existing_collection)) {
            out_error = "--collection is not a valid collection id";
            return ErrorCode::kInvalidArgument;
        }
        dibyt::storage::CollectionRecord col;
        if (auto err = db.get_collection(dibyt::core::CollectionId(existing_collection), col);
            err != ErrorCode::kOk) {
            out_error = "collection " + existing_collection + " not found";
            return err;
        }
        if (std::filesystem::path(col.root_path) != std::filesystem::path(root_path)) {
            out_error = "collection " + existing_collection + " is published from " + col.root_path;
            return ErrorCode::kConflict;
        }
        dibyt::storage::ManifestRecord latest;
        if (auto err = db.get_latest_manifest(col.id, latest); err == ErrorCode::kOk) {
            out.version = latest.version + 1;
        } else if (err == ErrorCode::kNotFound) {
            out.version = 1;
        } else {
            out_error = "cannot read latest manifest";
            return err;
        }
        out.collection_id = existing_collection;
    }

    dibyt::storage::ManifestRecord rec;
    rec.id = dibyt::core::contract::generate_id(IdKind::kManifest);
    rec.collection_id = dibyt::core::CollectionId(out.collection_id);
    rec.version = out.version;
    rec.total_size_bytes = manifest.total_size_bytes;
    rec.file_count = manifest.files.size();
    rec.created_at = manifest.created_epoch_sec;

    std::vector<dibyt::storage::ManifestFileRecord> files;
    files.reserve(manifest.files.size());
    for (const auto& f : manifest.files) {
        files.push_back({f.id, f.relative_path, f.size_bytes, f.sha256_hex});
    }
    if (auto err = db.insert_manifest(rec, files); err != ErrorCode::kOk) {
        out_error = "cannot record manifest";
        return err;
    }
    if (auto err = tx.commit(); err != ErrorCode::kOk) {
        out_error = "cannot commit manifest";
        return err;
    }
    out.manifest_id = rec.id;
    return ErrorCode::kOk;
}

// Reads the access token: first non-empty, non-comment line of --token-file, or the
// DIBYT_ACCESS_TOKEN environment variable. The token is never printed.
bool read_token(const std::string& token_file, std::string& out, std::string& error) {
    if (token_file.empty()) {
        out = dibyt::observability::get_env_var("DIBYT_ACCESS_TOKEN").value_or("");
    } else {
        std::ifstream in(token_file);
        if (!in) {
            error = "cannot read token file " + token_file;
            return false;
        }
        std::string line;
        while (out.empty() && std::getline(in, line)) {
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) {
                line.pop_back();
            }
            const auto start = line.find_first_not_of(" \t");
            if (start != std::string::npos && line[start] != '#') {
                out = line.substr(start);
            }
        }
    }
    if (out.empty()) {
        error = "no access token: use --token-file or set DIBYT_ACCESS_TOKEN";
        return false;
    }
    return true;
}

dibyt::cli::ExitCode exit_code_for(dibyt::core::ErrorCode err) {
    using dibyt::core::ErrorCode;
    switch (err) {
        case ErrorCode::kNetworkError:
        case ErrorCode::kRateLimited:
        case ErrorCode::kUnauthorized:
        case ErrorCode::kProtocolViolation:
        case ErrorCode::kNotFound:
            return dibyt::cli::ExitCode::kNetworkFailure;
        case ErrorCode::kIntegrityMismatch:
        case ErrorCode::kSourceMutated:
        case ErrorCode::kSecurityViolation:
            return dibyt::cli::ExitCode::kIntegrityFailure;
        default:
            return dibyt::cli::ExitCode::kStorageError;
    }
}

} // namespace

// Thin CLI main dispatcher: parses arguments and delegates execution to library subsystems
int main(int argc, char* argv[]) {
    dibyt::cli::CommandOptions opts;
    std::string err_msg;

    auto exit_code = dibyt::cli::parse_arguments(argc, argv, opts, err_msg);
    if (exit_code != dibyt::cli::ExitCode::kSuccess) {
        std::cerr << "Error: " << err_msg << "\n";
        return static_cast<int>(exit_code);
    }

    if (opts.show_version) {
        if (opts.json) {
            std::cout << "{\n"
                      << "  \"product\": \"" << dibyt::core::kProductName << "\",\n"
                      << "  \"version\": \"" << dibyt::core::kProductVersion << "\"\n"
                      << "}\n";
        } else {
            std::cout << dibyt::core::kProductName << " v" << dibyt::core::kProductVersion << " — "
                      << dibyt::core::kProductTagline << "\n";
        }
        return static_cast<int>(dibyt::cli::ExitCode::kSuccess);
    }

    if (opts.show_help) {
        dibyt::cli::print_help(opts.command);
        return static_cast<int>(dibyt::cli::ExitCode::kSuccess);
    }

    // Command Dispatcher
    if (opts.command == "publish") {
        dibyt::manifest::ScannerOptions scan_opts;
        dibyt::manifest::Manifest manifest;
        auto scan_err = dibyt::manifest::build_collection_manifest(
            opts.path, opts.name, scan_opts, manifest
        );

        if (scan_err != dibyt::core::ErrorCode::kOk) {
            std::cerr << "Publish failed: " << dibyt::core::error_code_to_string(scan_err) << "\n";
            return static_cast<int>(dibyt::cli::ExitCode::kStorageError);
        }

        PublishResult published;
        if (!opts.db_path.empty()) {
            std::error_code ec;
            const auto root = std::filesystem::weakly_canonical(opts.path, ec);
            std::string persist_error;
            auto persist_err = persist_manifest(opts.db_path, opts.collection_id,
                                                ec ? opts.path : root.string(), manifest,
                                                published, persist_error);
            if (persist_err != dibyt::core::ErrorCode::kOk) {
                std::cerr << "Publish failed: " << persist_error << " ("
                          << dibyt::core::error_code_to_string(persist_err) << ")\n";
                return static_cast<int>(persist_err == dibyt::core::ErrorCode::kStorageError
                                            ? dibyt::cli::ExitCode::kStorageError
                                            : dibyt::cli::ExitCode::kUsageError);
            }
        }

        if (opts.json) {
            std::cout << "{\n"
                      << "  \"collection\": \"" << manifest.collection_name << "\",\n";
            if (!published.manifest_id.empty()) {
                std::cout << "  \"collection_id\": \"" << published.collection_id << "\",\n"
                          << "  \"manifest_id\": \"" << published.manifest_id << "\",\n"
                          << "  \"version\": " << published.version << ",\n";
            }
            std::cout << "  \"files_count\": " << manifest.files.size() << ",\n"
                      << "  \"total_bytes\": " << manifest.total_size_bytes << "\n"
                      << "}\n";
        } else {
            std::cout << "Published collection '" << manifest.collection_name << "': "
                      << manifest.files.size() << " files ("
                      << manifest.total_size_bytes << " bytes)\n";
            if (!published.manifest_id.empty()) {
                std::cout << "Collection " << published.collection_id << " manifest "
                          << published.manifest_id << " (version " << published.version << ")\n";
            }
        }
        return static_cast<int>(dibyt::cli::ExitCode::kSuccess);
    }

    if (opts.command == "fetch") {
        const bool remote = !opts.collection_id.empty();
        std::string token;
        std::string token_error;
        if (remote && !read_token(opts.token_file, token, token_error)) {
            std::cerr << "Error: " << token_error << "\n";
            return static_cast<int>(dibyt::cli::ExitCode::kUsageError);
        }

        dibyt::manifest::Manifest manifest;
        if (!remote) {
            dibyt::manifest::ScannerOptions scan_opts;
            auto scan_err = dibyt::manifest::build_collection_manifest(
                opts.path, "fetch_job", scan_opts, manifest
            );
            if (scan_err != dibyt::core::ErrorCode::kOk) {
                std::cerr << "Scan failed: " << dibyt::core::error_code_to_string(scan_err) << "\n";
                return static_cast<int>(dibyt::cli::ExitCode::kStorageError);
            }
        }

        std::filesystem::path db_path = std::filesystem::path(opts.dest_dir) / ".dibyt-staging" / "meta.db";
        dibyt::storage::Database db;
        if (auto db_err = db.open(db_path); db_err != dibyt::core::ErrorCode::kOk) {
            std::cerr << "Cannot open state database " << db_path.string() << ": "
                      << dibyt::core::error_code_to_string(db_err) << "\n";
            return static_cast<int>(dibyt::cli::ExitCode::kStorageError);
        }

        dibyt::transfer::EngineConfig config;
        config.num_workers = opts.workers;
        config.overwrite_policy = opts.overwrite 
            ? dibyt::transfer::OverwritePolicy::kOverwrite 
            : dibyt::transfer::OverwritePolicy::kDisallow;

        dibyt::transfer::TransferEngine engine(db, config);
        dibyt::core::ErrorCode transfer_err;
        if (remote) {
            if (!dibyt::networking::init_network_subsystem()) {
                std::cerr << "Error: cannot initialise networking\n";
                return static_cast<int>(dibyt::cli::ExitCode::kNetworkFailure);
            }
            dibyt::transfer::RemoteEndpoint endpoint;
            endpoint.host = opts.host;
            endpoint.port = opts.port;
            endpoint.token = token;
            transfer_err = engine.execute_remote_transfer(endpoint, opts.collection_id, opts.dest_dir, manifest);
            dibyt::networking::shutdown_network_subsystem();
        } else {
            transfer_err = engine.execute_local_parallel_transfer(opts.path, opts.dest_dir, manifest);
        }

        db.close();

        if (transfer_err != dibyt::core::ErrorCode::kOk) {
            std::cerr << "Transfer failed: " << dibyt::core::error_code_to_string(transfer_err);
            if (!engine.last_remote_error().empty()) {
                std::cerr << " (" << engine.last_remote_error() << ")";
            }
            std::cerr << "\n";
            return static_cast<int>(exit_code_for(transfer_err));
        }

        if (opts.json) {
            std::cout << "{\n"
                      << "  \"status\": \"completed\",\n"
                      << "  \"transfer_id\": \"" << engine.last_transfer_id().value() << "\",\n"
                      << "  \"files_transferred\": " << manifest.files.size() << ",\n"
                      << "  \"bytes_transferred\": " << manifest.total_size_bytes << ",\n"
                      << "  \"destination\": \"" << opts.dest_dir << "\"\n"
                      << "}\n";
        } else {
            std::cout << "Transfer complete: " << manifest.files.size() << " files ("
                      << manifest.total_size_bytes << " bytes) written to " << opts.dest_dir << "\n";
        }
        return static_cast<int>(dibyt::cli::ExitCode::kSuccess);
    }

    if (opts.command == "status") {
        if (opts.json) {
            dibyt::cli::print_json_status("idle", "No active transfer running");
        } else {
            std::cout << "Dibyt Daemon Status: IDLE (No transfers running)\n";
        }
        return static_cast<int>(dibyt::cli::ExitCode::kSuccess);
    }

    return static_cast<int>(dibyt::cli::ExitCode::kSuccess);
}
