#include <cassert>
#include <iostream>
#include <filesystem>
#include <fstream>
#include "common/security/auth.hpp"

// Test suite for token authentication, constant-time comparison, and filesystem jail sandboxing
int main() {
    std::cout << "[TEST] Running Security Foundations & Filesystem Jail Tests...\n";

    // 1. Constant-Time String Comparison
    assert(dibyt::security::constant_time_equals("token_secret_123", "token_secret_123"));
    assert(!dibyt::security::constant_time_equals("token_secret_123", "token_secret_124"));
    assert(!dibyt::security::constant_time_equals("short", "longer_token"));

    // 2. AuthManager Default-Deny & Token Lifecycle
    auto& auth = dibyt::security::AuthManager::instance();
    std::string test_tok = "sec_auth_token_alpha";

    // Unregistered token must be denied
    assert(!auth.authenticate_worker(test_tok));
    assert(!auth.authorize_action(test_tok, "fetch"));

    // Register token
    auth.register_valid_token(test_tok);
    assert(auth.authenticate_worker(test_tok));
    assert(auth.authorize_action(test_tok, "fetch"));
    assert(auth.authorize_action(test_tok, "publish"));
    assert(!auth.authorize_action(test_tok, "unsupported_superadmin"));

    // Revoke token
    auth.revoke_token(test_tok);
    assert(!auth.authenticate_worker(test_tok));

    // 3. Filesystem jail: containment is decided per path component, after resolving links
    namespace fs = std::filesystem;
    using dibyt::core::ErrorCode;
    const fs::path base = fs::temp_directory_path() / "dibyt_sec_jail_test";
    fs::remove_all(base);
    const fs::path jail_dir = base / "jail";
    const fs::path sibling = base / "jail_sibling"; // shares the "jail" string prefix
    fs::create_directories(jail_dir / "safe_dir");
    fs::create_directories(sibling);

    dibyt::security::FilesystemJail jail(jail_dir);
    fs::path resolved;

    // Inside the jail, including files that do not exist yet
    assert(jail.resolve_safe_path("safe_dir/file.txt", resolved) == ErrorCode::kOk);
    assert(resolved == fs::weakly_canonical(jail_dir) / "safe_dir" / "file.txt");
    assert(jail.resolve_safe_path("new_dir/sub/file.txt", resolved) == ErrorCode::kOk);
    // Same result with a trailing separator on the root
    dibyt::security::FilesystemJail jail_slash(jail_dir.string() + "/");
    assert(jail_slash.resolve_safe_path("safe_dir/file.txt", resolved) == ErrorCode::kOk);

    // Traversal and absolute paths
    assert(jail.resolve_safe_path("../../Windows/System32/cmd.exe", resolved) == ErrorCode::kSecurityViolation);
    assert(jail.resolve_safe_path("../secret.key", resolved) == ErrorCode::kSecurityViolation);
    assert(jail.resolve_safe_path("../jail_sibling/secret.key", resolved) == ErrorCode::kSecurityViolation);
    assert(jail.resolve_safe_path("safe_dir/../../jail_sibling/x", resolved) == ErrorCode::kSecurityViolation);
    assert(jail.resolve_safe_path("", resolved) == ErrorCode::kSecurityViolation);
    assert(jail.resolve_safe_path(".", resolved) == ErrorCode::kSecurityViolation);

#if !defined(_WIN32)
    assert(jail.resolve_safe_path("/etc/passwd", resolved) == ErrorCode::kSecurityViolation);

    // Symlink to a sibling directory whose path merely starts with the jail path:
    // a string-prefix check would accept this.
    fs::create_directory_symlink(sibling, jail_dir / "to_sibling");
    assert(jail.resolve_safe_path("to_sibling/secret.key", resolved) == ErrorCode::kSecurityViolation);

    // Symlink escaping to an unrelated directory, and a file symlink pointing out
    fs::create_directory_symlink(fs::temp_directory_path(), jail_dir / "to_tmp");
    assert(jail.resolve_safe_path("to_tmp/anything", resolved) == ErrorCode::kSecurityViolation);
    { std::ofstream(sibling / "secret.key") << "x"; }
    fs::create_symlink(sibling / "secret.key", jail_dir / "file_link");
    assert(jail.resolve_safe_path("file_link", resolved) == ErrorCode::kSecurityViolation);

    // A symlink to the jail itself is not a file inside it
    fs::create_directory_symlink(jail_dir, jail_dir / "self");
    assert(jail.resolve_safe_path("self", resolved) == ErrorCode::kSecurityViolation);
    // ...but following it to a child is still inside
    assert(jail.resolve_safe_path("self/safe_dir/f", resolved) == ErrorCode::kOk);

    // Symlink that stays inside the jail is allowed
    fs::create_directory_symlink(jail_dir / "safe_dir", jail_dir / "alias");
    assert(jail.resolve_safe_path("alias/f.txt", resolved) == ErrorCode::kOk);
    assert(resolved == fs::weakly_canonical(jail_dir) / "safe_dir" / "f.txt");
#endif

    fs::remove_all(base);

    std::cout << "[SMOKE_TEST_PASSED] Security authentication and filesystem jail defenses verified.\n";
    return 0;
}
