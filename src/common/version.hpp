#pragma once

#include <string_view>
#include <cstdint>

namespace dibyt::core {

// Product identity and version descriptors
inline constexpr std::string_view kProductName = "Dibyt";
// DIBYT_VERSION comes from CMake: the project version plus DIBYT_VERSION_SUFFIX.
#ifndef DIBYT_VERSION
#error "DIBYT_VERSION must be set by the build (see CMakeLists.txt)"
#endif
inline constexpr std::string_view kProductVersion = DIBYT_VERSION;
inline constexpr std::string_view kProductTagline = "Move data. Recover by design.";

// Default operational bounds
inline constexpr uint32_t kDefaultChunkSizeBytes = 65536;        // 64 KiB
inline constexpr uint32_t kDefaultCheckpointIntervalBytes = 1048576; // 1 MiB
inline constexpr uint32_t kDefaultLeaseTtlSeconds = 15;
inline constexpr uint32_t kMaxFramePayloadBytes = 16777216;      // 16 MiB

} // namespace dibyt::core
