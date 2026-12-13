#include "common/security/auth.hpp"
#include "common/manifest/manifest.hpp"

namespace dibyt::security {

bool constant_time_equals(std::string_view a, std::string_view b) noexcept {
    if (a.length() != b.length()) {
        return false;
    }
    uint8_t diff = 0;
    for (size_t i = 0; i < a.length(); ++i) {
        diff |= static_cast<uint8_t>(a[i] ^ b[i]);
    }
    return diff == 0;
}

AuthManager& AuthManager::instance() {
    static AuthManager auth;
    return auth;
}

void AuthManager::register_valid_token(std::string_view token) {
    std::lock_guard<std::mutex> lock(mutex_);
    valid_tokens_.insert(std::string(token));
}

void AuthManager::revoke_token(std::string_view token) {
    std::lock_guard<std::mutex> lock(mutex_);
    valid_tokens_.erase(std::string(token));
}

bool AuthManager::authenticate_worker(std::string_view token) const {
    if (token.empty()) {
        return false; // Default deny
    }

    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& valid : valid_tokens_) {
        if (constant_time_equals(token, valid)) {
            return true;
        }
    }
    return false; // Default deny
}

bool AuthManager::authorize_action(std::string_view token, std::string_view action) const {
    if (!authenticate_worker(token)) {
        return false; // Unauthenticated -> unauthorized
    }
    if (action.empty()) {
        return false;
    }
    // Granular action policy: valid token authorizes fetch and publish
    if (action == "fetch" || action == "publish" || action == "status") {
        return true;
    }
    return false;
}

namespace {

// Drops a trailing separator ("/jail/" -> "/jail") so component comparison is exact.
std::filesystem::path without_trailing_separator(std::filesystem::path p) {
    if (!p.has_filename() && p.has_relative_path()) {
        p = p.parent_path();
    }
    return p;
}

// True when `candidate` lies strictly below `root`, compared component by component.
// A string prefix test is not enough: "/srv/jail_old/x" starts with "/srv/jail".
bool is_strictly_inside(const std::filesystem::path& root, const std::filesystem::path& candidate) {
    auto c = candidate.begin();
    for (const auto& part : root) {
        if (c == candidate.end() || *c != part) {
            return false;
        }
        ++c;
    }
    return c != candidate.end();
}

} // namespace

FilesystemJail::FilesystemJail(std::filesystem::path root_jail_path) {
    std::error_code ec;
    auto canonical = std::filesystem::weakly_canonical(root_jail_path, ec);
    // On failure the root stays empty and every resolve is refused.
    jail_root_ = ec ? std::filesystem::path{} : without_trailing_separator(canonical.lexically_normal());
}

core::ErrorCode FilesystemJail::resolve_safe_path(
    std::string_view relative_path,
    std::filesystem::path& out_safe_path
) const {
    if (jail_root_.empty()) {
        return core::ErrorCode::kSecurityViolation;
    }
    std::string sanitized;
    auto err = manifest::sanitize_relative_path(std::filesystem::path(relative_path), sanitized);
    if (err != core::ErrorCode::kOk) {
        return core::ErrorCode::kSecurityViolation;
    }

    // weakly_canonical resolves symlinks in the existing part of the path, so a link
    // inside the jail that points elsewhere is caught here.
    std::error_code ec;
    const auto resolved = std::filesystem::weakly_canonical(jail_root_ / sanitized, ec);
    if (ec) {
        return core::ErrorCode::kSecurityViolation;
    }
    const auto normalized = resolved.lexically_normal();
    if (!is_strictly_inside(jail_root_, normalized)) {
        return core::ErrorCode::kSecurityViolation;
    }

    out_safe_path = normalized;
    return core::ErrorCode::kOk;
}

} // namespace dibyt::security
