#pragma once

#include <string_view>

namespace dibyt::core {

// Values travel in protocol frame headers (status_code); never renumber.
enum class ErrorCode : int {
    kOk = 0,
    kInvalidArgument = 1,
    kNetworkError = 2,
    kProtocolViolation = 3,
    kIntegrityMismatch = 4,
    kStorageError = 5,
    kSecurityViolation = 6,
    kSourceMutated = 7,
    kTaskLeaseExpired = 8,
    kNotFound = 9,
    kConflict = 10,
    kInternalError = 11,
    kUnauthorized = 12,
    kRateLimited = 13
};

[[nodiscard]] constexpr std::string_view error_code_to_string(ErrorCode code) noexcept {
    switch (code) {
        case ErrorCode::kOk: return "Success";
        case ErrorCode::kInvalidArgument: return "Invalid Argument";
        case ErrorCode::kNetworkError: return "Network I/O Error";
        case ErrorCode::kProtocolViolation: return "Protocol Wire Violation";
        case ErrorCode::kIntegrityMismatch: return "Cryptographic SHA-256 Digest Mismatch";
        case ErrorCode::kStorageError: return "Persistence Storage Error";
        case ErrorCode::kSecurityViolation: return "Filesystem Security Boundary Violation";
        case ErrorCode::kSourceMutated: return "Source File Mutated During Transfer";
        case ErrorCode::kTaskLeaseExpired: return "Task Worker Lease Expired";
        case ErrorCode::kNotFound: return "Record Not Found";
        case ErrorCode::kConflict: return "Record Already Exists Or State Conflict";
        case ErrorCode::kInternalError: return "Internal System Invariant Error";
        case ErrorCode::kUnauthorized: return "Authentication Failed";
        case ErrorCode::kRateLimited: return "Server Busy Or Rate Limited";
    }
    return "Unknown Error";
}

} // namespace dibyt::core
