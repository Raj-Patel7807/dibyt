#include <cassert>
#include <iostream>
#include <filesystem>
#include <fstream>
#include <span>
#include <vector>
#include "common/manifest/manifest.hpp"

// Test suite for generic manifest model and deterministic scanning
int main() {
    std::cout << "[TEST] Running Manifest and Path Normalization Tests...\n";

    // 1. Path normalization and traversal rejection
    {
        std::string norm;
        assert(dibyt::manifest::sanitize_relative_path("foo/bar.txt", norm) == dibyt::core::ErrorCode::kOk);
        assert(norm == "foo/bar.txt");

        assert(dibyt::manifest::sanitize_relative_path("a/b/../c", norm) == dibyt::core::ErrorCode::kSecurityViolation);
        assert(dibyt::manifest::sanitize_relative_path("../../secret.key", norm) == dibyt::core::ErrorCode::kSecurityViolation);
    }

    // 2. Setup temporary mock directory tree
    std::filesystem::path temp_dir = std::filesystem::temp_directory_path() / "dibyt_manifest_test";
    std::filesystem::remove_all(temp_dir);
    std::filesystem::create_directories(temp_dir / "subdir");
    std::filesystem::create_directories(temp_dir / "nested" / "deep");

    // Create test files
    {
        std::ofstream f1(temp_dir / "root.bin", std::ios::binary);
        f1 << "hello dibyt";
        std::ofstream f2(temp_dir / "subdir" / "data.txt");
        f2 << "sub directory contents";
        std::ofstream f3(temp_dir / "nested" / "deep" / "leaf.dat");
        f3 << "deep nested data";
    }

    // 3. Scan directory and generate manifest
    dibyt::manifest::ScannerOptions options;
    dibyt::manifest::Manifest manifest;
    assert(dibyt::manifest::build_collection_manifest(temp_dir, "test_collection", options, manifest) == dibyt::core::ErrorCode::kOk);
    assert(manifest.collection_name == "test_collection");
    assert(manifest.files.size() == 3);

    // Verify deterministic alphabetical ordering
    assert(manifest.files[0].relative_path == "nested/deep/leaf.dat");
    assert(manifest.files[1].relative_path == "root.bin");
    assert(manifest.files[2].relative_path == "subdir/data.txt");

    // Verify SHA-256 digests are non-empty and 64 characters
    for (const auto& file : manifest.files) {
        assert(file.sha256_hex.length() == 64);
        assert(!file.id.empty());
    }

    // 4. Test source mutation detection
    assert(dibyt::manifest::verify_source_integrity(temp_dir, manifest) == dibyt::core::ErrorCode::kOk);

    // Mutate one file
    {
        std::ofstream f1(temp_dir / "root.bin", std::ios::app);
        f1 << "tampered";
    }
    assert(dibyt::manifest::verify_source_integrity(temp_dir, manifest) == dibyt::core::ErrorCode::kSourceMutated);

    // 5. Incremental SHA-256: known answers, and split updates equal one update
    {
        const std::string abc = "abc";
        dibyt::manifest::Sha256 one;
        one.update(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(abc.data()), abc.size()));
        assert(one.final_hex() == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
        dibyt::manifest::Sha256 empty;
        assert(empty.final_hex() == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");

        std::vector<uint8_t> data(1000);
        for (size_t i = 0; i < data.size(); ++i) {
            data[i] = static_cast<uint8_t>(i * 7);
        }
        dibyt::manifest::Sha256 whole;
        whole.update(data);
        dibyt::manifest::Sha256 parts;
        const std::span<const uint8_t> all(data);
        parts.update(all.first(1));
        parts.update(all.subspan(1, 63));
        parts.update(all.subspan(64, 500));
        parts.update(all.subspan(564));
        assert(whole.final_hex() == parts.final_hex());
    }

    // Cleanup
    std::filesystem::remove_all(temp_dir);

    std::cout << "[SMOKE_TEST_PASSED] Manifest scanning, ordering, and SHA-256 verified successfully.\n";
    return 0;
}
