#pragma once

#include <filesystem>
#include <string>
#include <vector>
#include "common/error.hpp"
#include "common/storage/database.hpp"

// Read-only views of the agent's local state, shared by the CLI and the local API.
// Collections live in the agent database (home folder). Each transfer lives in its
// destination's `.dibyt-staging/meta.db`; the agent database remembers where
// (metadata key `transfer:<id>`), so transfers can be listed from one place.
namespace dibyt::local {

struct TransferView {
    storage::TransferRecord record;
    std::filesystem::path destination;
    storage::Database::TransferProgress progress;
};

[[nodiscard]] std::filesystem::path transfer_db_path(const std::filesystem::path& destination);

[[nodiscard]] core::ErrorCode register_transfer(storage::Database& agent_db, const core::SessionId& id,
                                                const std::filesystem::path& destination);
// kNotFound when the agent database does not know the transfer.
[[nodiscard]] core::ErrorCode find_destination(storage::Database& agent_db, const core::SessionId& id,
                                               std::filesystem::path& out_destination);
[[nodiscard]] core::ErrorCode load_transfer(const std::filesystem::path& destination, const core::SessionId& id,
                                            TransferView& out);
// Every known transfer, newest first. Destinations that were deleted are skipped.
[[nodiscard]] core::ErrorCode list_transfers(storage::Database& agent_db, std::vector<TransferView>& out);

// JSON objects following the v1 resource schemas (docs/architecture/CONTRACTS.md).
[[nodiscard]] std::string collection_json(const storage::CollectionRecord& col,
                                          const storage::ManifestRecord* latest);
[[nodiscard]] std::string manifest_json(const storage::ManifestRecord& manifest,
                                        const std::vector<storage::ManifestFileRecord>& files);
[[nodiscard]] std::string transfer_json(const TransferView& view);

} // namespace dibyt::local
