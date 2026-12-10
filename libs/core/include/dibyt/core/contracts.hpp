#pragma once

// Versioned cross-component contract (v1). The canonical definition is
// contracts/v1/contract.json; tests verify this file matches it.

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "dibyt/core/error.hpp"

namespace dibyt::core::contract {

inline constexpr uint32_t kContractVersion = 1;
inline constexpr std::string_view kApiBasePath = "/api/v1";
inline constexpr uint32_t kDefaultPageLimit = 50;
inline constexpr uint32_t kMaxPageLimit = 200;
inline constexpr uint32_t kDefaultCommandTtlSeconds = 600;

// ---- Identifiers: "<prefix>_<ULID>" ----

enum class IdKind { kAccount, kDevice, kCollection, kManifest, kShare, kTransfer, kEvent, kCommand };

inline constexpr size_t kUlidLength = 26;

[[nodiscard]] std::string_view id_prefix(IdKind kind) noexcept;
[[nodiscard]] bool is_valid_id(IdKind kind, std::string_view id) noexcept;
[[nodiscard]] std::string generate_id(IdKind kind);

// ---- Transfer lifecycle ----

enum class TransferState {
    kQueued,
    kConnecting,
    kTransferring,
    kVerifying,
    kPaused,
    kCompleted,
    kFailed,
    kCanceled
};

[[nodiscard]] std::string_view to_string(TransferState state) noexcept;
[[nodiscard]] std::optional<TransferState> transfer_state_from_string(std::string_view text) noexcept;
[[nodiscard]] bool can_transition(TransferState from, TransferState to) noexcept;
[[nodiscard]] bool is_terminal(TransferState state) noexcept;

// ---- Remote commands ----

enum class CommandType { kPause, kResume, kCancel, kRetry };

enum class CommandState { kPending, kDelivered, kAcknowledged, kCompleted, kFailed, kRejected, kExpired };

[[nodiscard]] std::string_view to_string(CommandType type) noexcept;
[[nodiscard]] std::optional<CommandType> command_type_from_string(std::string_view text) noexcept;
[[nodiscard]] std::string_view to_string(CommandState state) noexcept;
[[nodiscard]] std::optional<CommandState> command_state_from_string(std::string_view text) noexcept;
[[nodiscard]] bool can_transition(CommandState from, CommandState to) noexcept;
[[nodiscard]] bool is_terminal(CommandState state) noexcept;

// True when the command may be executed against a transfer in the given state.
[[nodiscard]] bool command_applies(CommandType type, TransferState state) noexcept;
// Transfer state the command moves a transfer into when executed.
[[nodiscard]] TransferState command_target_state(CommandType type) noexcept;

// ---- Errors and timestamps ----

// Stable snake_case code used in API error bodies and events. kOk maps to "".
[[nodiscard]] std::string_view error_code_to_wire(ErrorCode code) noexcept;

// RFC 3339 UTC with millisecond precision, e.g. "2026-12-10T08:30:00.000Z".
[[nodiscard]] std::string format_timestamp(std::chrono::system_clock::time_point tp);
[[nodiscard]] bool is_valid_timestamp(std::string_view text) noexcept;

} // namespace dibyt::core::contract
