#include "dibyt/core/contracts.hpp"

#include <array>
#include <cstdio>
#include <random>

namespace dibyt::core::contract {

namespace {

constexpr std::string_view kCrockford = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";

using TS = TransferState;
using CS = CommandState;

template <typename Enum, size_t N>
std::optional<Enum> parse_enum(const std::array<Enum, N>& values, std::string_view text) noexcept {
    for (Enum v : values) {
        if (to_string(v) == text) {
            return v;
        }
    }
    return std::nullopt;
}

constexpr std::array<TS, 8> kTransferStates{
    TS::kQueued, TS::kConnecting, TS::kTransferring, TS::kVerifying,
    TS::kPaused, TS::kCompleted, TS::kFailed, TS::kCanceled};
constexpr std::array<CommandType, 4> kCommandTypes{
    CommandType::kPause, CommandType::kResume, CommandType::kCancel, CommandType::kRetry};
constexpr std::array<CS, 7> kCommandStates{
    CS::kPending, CS::kDelivered, CS::kAcknowledged, CS::kCompleted,
    CS::kFailed, CS::kRejected, CS::kExpired};

bool parse_digits(std::string_view text, size_t pos, size_t count, int& out) noexcept {
    out = 0;
    for (size_t i = pos; i < pos + count; ++i) {
        if (text[i] < '0' || text[i] > '9') {
            return false;
        }
        out = out * 10 + (text[i] - '0');
    }
    return true;
}

} // namespace

std::string_view id_prefix(IdKind kind) noexcept {
    switch (kind) {
        case IdKind::kAccount: return "acc";
        case IdKind::kDevice: return "dev";
        case IdKind::kCollection: return "col";
        case IdKind::kManifest: return "man";
        case IdKind::kShare: return "shr";
        case IdKind::kTransfer: return "trf";
        case IdKind::kEvent: return "evt";
        case IdKind::kCommand: return "cmd";
    }
    return "";
}

bool is_valid_id(IdKind kind, std::string_view id) noexcept {
    const std::string_view prefix = id_prefix(kind);
    if (id.size() != prefix.size() + 1 + kUlidLength || !id.starts_with(prefix) ||
        id[prefix.size()] != '_') {
        return false;
    }
    const std::string_view ulid = id.substr(prefix.size() + 1);
    if (ulid[0] > '7') {
        return false; // 26 chars carry 130 bits; the top 2 must be zero
    }
    for (char c : ulid) {
        if (kCrockford.find(c) == std::string_view::npos) {
            return false;
        }
    }
    return true;
}

std::string generate_id(IdKind kind) {
    thread_local std::mt19937_64 rng{std::random_device{}()};

    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    // 128-bit value: 48-bit timestamp, then 80 random bits.
    uint64_t hi = (static_cast<uint64_t>(ms) << 16) | (rng() & 0xFFFFu);
    uint64_t lo = rng();

    std::string ulid(kUlidLength, '0');
    for (size_t i = kUlidLength; i-- > 0;) {
        ulid[i] = kCrockford[static_cast<size_t>(lo & 0x1Fu)];
        lo = (lo >> 5) | (hi << 59);
        hi >>= 5;
    }
    return std::string(id_prefix(kind)) + "_" + ulid;
}

std::string_view to_string(TransferState state) noexcept {
    switch (state) {
        case TS::kQueued: return "queued";
        case TS::kConnecting: return "connecting";
        case TS::kTransferring: return "transferring";
        case TS::kVerifying: return "verifying";
        case TS::kPaused: return "paused";
        case TS::kCompleted: return "completed";
        case TS::kFailed: return "failed";
        case TS::kCanceled: return "canceled";
    }
    return "";
}

std::optional<TransferState> transfer_state_from_string(std::string_view text) noexcept {
    return parse_enum(kTransferStates, text);
}

bool can_transition(TransferState from, TransferState to) noexcept {
    switch (from) {
        case TS::kQueued:
            return to == TS::kConnecting || to == TS::kPaused || to == TS::kCanceled;
        case TS::kConnecting:
            return to == TS::kTransferring || to == TS::kPaused || to == TS::kFailed ||
                   to == TS::kCanceled;
        case TS::kTransferring:
            return to == TS::kConnecting || to == TS::kVerifying || to == TS::kPaused ||
                   to == TS::kFailed || to == TS::kCanceled;
        case TS::kVerifying:
            return to == TS::kCompleted || to == TS::kFailed || to == TS::kCanceled;
        case TS::kPaused:
            return to == TS::kQueued || to == TS::kCanceled;
        case TS::kFailed:
            return to == TS::kQueued || to == TS::kCanceled;
        case TS::kCompleted:
        case TS::kCanceled:
            return false;
    }
    return false;
}

bool is_terminal(TransferState state) noexcept {
    return state == TS::kCompleted || state == TS::kCanceled;
}

std::string_view to_string(CommandType type) noexcept {
    switch (type) {
        case CommandType::kPause: return "pause";
        case CommandType::kResume: return "resume";
        case CommandType::kCancel: return "cancel";
        case CommandType::kRetry: return "retry";
    }
    return "";
}

std::optional<CommandType> command_type_from_string(std::string_view text) noexcept {
    return parse_enum(kCommandTypes, text);
}

std::string_view to_string(CommandState state) noexcept {
    switch (state) {
        case CS::kPending: return "pending";
        case CS::kDelivered: return "delivered";
        case CS::kAcknowledged: return "acknowledged";
        case CS::kCompleted: return "completed";
        case CS::kFailed: return "failed";
        case CS::kRejected: return "rejected";
        case CS::kExpired: return "expired";
    }
    return "";
}

std::optional<CommandState> command_state_from_string(std::string_view text) noexcept {
    return parse_enum(kCommandStates, text);
}

bool can_transition(CommandState from, CommandState to) noexcept {
    switch (from) {
        case CS::kPending:
            return to == CS::kDelivered || to == CS::kExpired;
        case CS::kDelivered:
            return to == CS::kAcknowledged || to == CS::kRejected || to == CS::kExpired;
        case CS::kAcknowledged:
            return to == CS::kCompleted || to == CS::kFailed;
        case CS::kCompleted:
        case CS::kFailed:
        case CS::kRejected:
        case CS::kExpired:
            return false;
    }
    return false;
}

bool is_terminal(CommandState state) noexcept {
    return state == CS::kCompleted || state == CS::kFailed || state == CS::kRejected ||
           state == CS::kExpired;
}

bool command_applies(CommandType type, TransferState state) noexcept {
    switch (type) {
        case CommandType::kPause:
            return state == TS::kQueued || state == TS::kConnecting || state == TS::kTransferring;
        case CommandType::kResume:
            return state == TS::kPaused;
        case CommandType::kCancel:
            return !is_terminal(state);
        case CommandType::kRetry:
            return state == TS::kFailed;
    }
    return false;
}

TransferState command_target_state(CommandType type) noexcept {
    switch (type) {
        case CommandType::kPause: return TS::kPaused;
        case CommandType::kResume: return TS::kQueued;
        case CommandType::kCancel: return TS::kCanceled;
        case CommandType::kRetry: return TS::kQueued;
    }
    return TS::kQueued;
}

std::string_view error_code_to_wire(ErrorCode code) noexcept {
    switch (code) {
        case ErrorCode::kOk: return "";
        case ErrorCode::kInvalidArgument: return "invalid_argument";
        case ErrorCode::kNetworkError: return "network_error";
        case ErrorCode::kProtocolViolation: return "protocol_violation";
        case ErrorCode::kIntegrityMismatch: return "integrity_mismatch";
        case ErrorCode::kStorageError: return "storage_error";
        case ErrorCode::kSecurityViolation: return "security_violation";
        case ErrorCode::kSourceMutated: return "source_mutated";
        case ErrorCode::kTaskLeaseExpired: return "lease_expired";
        case ErrorCode::kNotFound: return "not_found";
        case ErrorCode::kConflict: return "conflict";
        case ErrorCode::kInternalError: return "internal_error";
        case ErrorCode::kUnauthorized: return "unauthorized";
        case ErrorCode::kRateLimited: return "rate_limited";
    }
    return "internal_error";
}

std::string format_timestamp(std::chrono::system_clock::time_point tp) {
    using namespace std::chrono;
    const auto ms_total = time_point_cast<milliseconds>(tp);
    const auto day = floor<days>(ms_total);
    const year_month_day ymd{day};
    const hh_mm_ss hms{ms_total - day};

    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04d-%02u-%02uT%02d:%02d:%02d.%03dZ",
                  static_cast<int>(ymd.year()),
                  static_cast<unsigned>(ymd.month()),
                  static_cast<unsigned>(ymd.day()),
                  static_cast<int>(hms.hours().count()),
                  static_cast<int>(hms.minutes().count()),
                  static_cast<int>(hms.seconds().count()),
                  static_cast<int>(hms.subseconds().count()));
    return buf;
}

bool is_valid_timestamp(std::string_view text) noexcept {
    // YYYY-MM-DDTHH:MM:SS.mmmZ
    if (text.size() != 24 || text[4] != '-' || text[7] != '-' || text[10] != 'T' ||
        text[13] != ':' || text[16] != ':' || text[19] != '.' || text[23] != 'Z') {
        return false;
    }
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0, ms = 0;
    if (!parse_digits(text, 0, 4, y) || !parse_digits(text, 5, 2, mo) ||
        !parse_digits(text, 8, 2, d) || !parse_digits(text, 11, 2, h) ||
        !parse_digits(text, 14, 2, mi) || !parse_digits(text, 17, 2, s) ||
        !parse_digits(text, 20, 3, ms)) {
        return false;
    }
    const std::chrono::year_month_day ymd{std::chrono::year{y},
                                          std::chrono::month{static_cast<unsigned>(mo)},
                                          std::chrono::day{static_cast<unsigned>(d)}};
    return ymd.ok() && h < 24 && mi < 60 && s < 60;
}

} // namespace dibyt::core::contract
