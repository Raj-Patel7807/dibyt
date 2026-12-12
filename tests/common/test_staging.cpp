#include <cassert>
#include <cstdint>
#include <iostream>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <span>
#include <string>
#include "common/transfer/staging.hpp"
#include "common/manifest/manifest.hpp"

// Test suite for SHA-256 integrity verification and safe staging finalization
int main() {
    std::cout << "[TEST] Running SHA-256 Integrity & Safe Finalization Tests...\n";

    std::filesystem::path test_dest_root = std::filesystem::temp_directory_path() / "dibyt_staging_test";
    std::filesystem::remove_all(test_dest_root);
    std::filesystem::create_directories(test_dest_root);

    std::string test_data = "Production grade file payload verifying SHA-256 integrity.";
    std::span<const uint8_t> data_span(reinterpret_cast<const uint8_t*>(test_data.data()), test_data.size());

    // 1. Calculate true hash of the payload
    std::filesystem::path truth_file = test_dest_root / "truth.tmp";
    {
        std::ofstream out(truth_file, std::ios::binary);
        out << test_data;
    }
    std::string expected_sha256;
    assert(dibyt::manifest::compute_file_sha256(truth_file, expected_sha256) == dibyt::core::ErrorCode::kOk);
    std::filesystem::remove(truth_file);

    // 2. Successful Staged Transfer and Atomic Finalization
    {
        dibyt::transfer::StagedFileWriter writer;
        auto err = writer.open(test_dest_root, "models/weights.bin", expected_sha256, test_data.size());
        assert(err == dibyt::core::ErrorCode::kOk);

        // Stream chunks
        assert(writer.append_chunk(data_span) == dibyt::core::ErrorCode::kOk);
        assert(writer.flush_to_disk() == dibyt::core::ErrorCode::kOk);

        // Prior to finalize, final file must NOT exist
        assert(!std::filesystem::exists(test_dest_root / "models/weights.bin"));
        assert(std::filesystem::exists(writer.staging_path()));

        // Finalize
        assert(writer.finalize() == dibyt::core::ErrorCode::kOk);

        // After finalize, final file exists, staging file is cleaned up
        assert(std::filesystem::exists(test_dest_root / "models/weights.bin"));
        assert(!std::filesystem::exists(writer.staging_path()));
    }

    // 3. Collision Rejection: Default policy refuses silent overwrite
    {
        dibyt::transfer::StagedFileWriter collision_writer;
        auto err = collision_writer.open(
            test_dest_root, "models/weights.bin", expected_sha256, test_data.size(), 
            dibyt::transfer::OverwritePolicy::kDisallow
        );
        assert(err == dibyt::core::ErrorCode::kConflict);
    }

    // 4. Integrity Mismatch Rejection & Auto-Quarantine Cleanup
    {
        dibyt::transfer::StagedFileWriter corrupt_writer;
        std::string forged_hash = "0000000000000000000000000000000000000000000000000000000000000000";
        auto err = corrupt_writer.open(test_dest_root, "corrupt/file.dat", forged_hash, test_data.size());
        assert(err == dibyt::core::ErrorCode::kOk);

        assert(corrupt_writer.append_chunk(data_span) == dibyt::core::ErrorCode::kOk);
        
        // Finalize must fail with integrity mismatch
        err = corrupt_writer.finalize();
        assert(err == dibyt::core::ErrorCode::kIntegrityMismatch);

        // Final destination path must NEVER be exposed
        assert(!std::filesystem::exists(test_dest_root / "corrupt/file.dat"));
        // Staged file must be aborted/unlinked
        assert(!std::filesystem::exists(corrupt_writer.staging_path()));
    }

    using dibyt::core::ErrorCode;
    using dibyt::transfer::OverwritePolicy;
    const auto read_all = [](const std::filesystem::path& p) {
        std::ifstream in(p, std::ios::binary);
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    };

    // 5. The staging folder is reserved: no manifest path may write into it
    {
        dibyt::transfer::StagedFileWriter w;
        assert(w.open(test_dest_root, ".dibyt-staging/meta.db", expected_sha256, test_data.size()) ==
               ErrorCode::kSecurityViolation);
        assert(w.open(test_dest_root, "./.dibyt-staging", expected_sha256, test_data.size()) ==
               ErrorCode::kSecurityViolation);
        assert(w.open(test_dest_root, ".Dibyt-Staging/x", expected_sha256, test_data.size()) ==
               ErrorCode::kSecurityViolation);
    }

    // 6. A target created by someone else after open() is never replaced (no overwrite)
    {
        dibyt::transfer::StagedFileWriter w;
        assert(w.open(test_dest_root, "race/target.txt", expected_sha256, test_data.size()) == ErrorCode::kOk);
        assert(w.append_chunk(data_span) == ErrorCode::kOk);
        std::filesystem::create_directories(test_dest_root / "race");
        { std::ofstream other(test_dest_root / "race" / "target.txt"); other << "someone else"; }
        assert(w.finalize() == ErrorCode::kConflict);
        assert(read_all(test_dest_root / "race" / "target.txt") == "someone else");
        assert(!std::filesystem::exists(w.staging_path()));
    }

    // 7. kOverwrite atomically replaces an existing file with the verified content
    {
        dibyt::transfer::StagedFileWriter w;
        assert(w.open(test_dest_root, "race/target.txt", expected_sha256, test_data.size(),
                      OverwritePolicy::kOverwrite) == ErrorCode::kOk);
        assert(w.append_chunk(data_span) == ErrorCode::kOk);
        assert(w.finalize() == ErrorCode::kOk);
        assert(read_all(test_dest_root / "race" / "target.txt") == test_data);
    }

#if !defined(_WIN32)
    // 8. A symlink inside the destination cannot redirect a write outside it
    {
        const auto outside = std::filesystem::temp_directory_path() / "dibyt_staging_outside";
        std::filesystem::remove_all(outside);
        std::filesystem::create_directories(outside);
        std::filesystem::create_directory_symlink(outside, test_dest_root / "linked");

        dibyt::transfer::StagedFileWriter w;
        assert(w.open(test_dest_root, "linked/evil.txt", expected_sha256, test_data.size()) ==
               ErrorCode::kSecurityViolation);

        // A link that appears after open() is caught again before the rename.
        dibyt::transfer::StagedFileWriter late;
        assert(late.open(test_dest_root, "later/evil.txt", expected_sha256, test_data.size()) == ErrorCode::kOk);
        assert(late.append_chunk(data_span) == ErrorCode::kOk);
        std::filesystem::create_directory_symlink(outside, test_dest_root / "later");
        assert(late.finalize() == ErrorCode::kSecurityViolation);
        assert(std::filesystem::is_empty(outside));
        std::filesystem::remove_all(outside);
    }
#endif

    // 9. Disk space is checked before a transfer starts.
    assert(dibyt::transfer::ensure_free_space(test_dest_root, 1) == dibyt::core::ErrorCode::kOk);
    assert(dibyt::transfer::ensure_free_space(test_dest_root, UINT64_MAX) == dibyt::core::ErrorCode::kStorageError);
    assert(dibyt::transfer::ensure_free_space(test_dest_root / "missing", 1) == dibyt::core::ErrorCode::kStorageError);

    // Cleanup
    std::filesystem::remove_all(test_dest_root);

    std::cout << "[SMOKE_TEST_PASSED] SHA-256 verification and atomic finalization verified.\n";
    return 0;
}
