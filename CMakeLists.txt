cmake_minimum_required(VERSION 3.22)

project(Dibyt
    VERSION 0.1.0
    DESCRIPTION "Self-hosted, parallel, resumable and fault-tolerant file distribution system"
    LANGUAGES C CXX
)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(DIBYT_BUILD_TESTS "Build Dibyt tests and the benchmark" ON)
option(DIBYT_BUILD_FUZZERS "Build the libFuzzer targets (Clang only)" OFF)
option(DIBYT_REQUIRE_TLS "Stop with an error when OpenSSL 3 is missing (release builds)" OFF)
# Release packages set this to "" so the binaries report the plain version (e.g. 0.1.0).
set(DIBYT_VERSION_SUFFIX "-dev" CACHE STRING "Text added after the project version")
set(DIBYT_VERSION "${PROJECT_VERSION}${DIBYT_VERSION_SUFFIX}")
if(DIBYT_BUILD_FUZZERS)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR "DIBYT_BUILD_FUZZERS needs Clang (libFuzzer)")
    endif()
    # Instrument all code, so the fuzzer sees coverage inside the decoders.
    add_compile_options(-fsanitize=fuzzer-no-link,address,undefined)
    add_link_options(-fsanitize=address,undefined)
endif()

function(dibyt_apply_warnings target)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /WX)
    else()
        target_compile_options(${target} PRIVATE
            -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow -Wnon-virtual-dtor -Werror)
    endif()
endfunction()

# SQLite amalgamation, pinned and hash-verified (public domain). For offline builds set
# FETCHCONTENT_SOURCE_DIR_SQLITE3 to an extracted copy of the same archive.
include(FetchContent)
if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
endif()
FetchContent_Declare(sqlite3
    URL https://sqlite.org/2026/sqlite-amalgamation-3550000.zip
    URL_HASH SHA3_256=d1ae05ff834bde94ce8d795034d3727ea12fae09711b96703539ba580b824214
)
FetchContent_MakeAvailable(sqlite3)

# nlohmann/json (MIT), pinned and hash-verified: parses replies from the cloud API.
FetchContent_Declare(nlohmann_json
    URL https://github.com/nlohmann/json/releases/download/v3.11.3/json.tar.xz
    URL_HASH SHA256=d6c65aca6b1ed68e7a182f4757257b107ae403032760ed6ef121c9d55e81757d
)
FetchContent_MakeAvailable(nlohmann_json)
add_library(dibyt_json INTERFACE)
target_include_directories(dibyt_json SYSTEM INTERFACE ${nlohmann_json_SOURCE_DIR}/single_include)

# OpenSSL 3 is optional: with it the agent reaches a cloud over https:// and encrypts
# data-plane (DFP/1) connections with TLS 1.3. Without it only loopback connections
# work (local tests), and the tools say so.
if(DIBYT_REQUIRE_TLS)
    find_package(OpenSSL 3.0 REQUIRED)
else()
    find_package(OpenSSL 3.0)
endif()

find_package(Threads REQUIRED)
add_library(dibyt_sqlite3 STATIC ${sqlite3_SOURCE_DIR}/sqlite3.c)
target_include_directories(dibyt_sqlite3 SYSTEM PUBLIC ${sqlite3_SOURCE_DIR})
target_compile_definitions(dibyt_sqlite3 PRIVATE
    SQLITE_THREADSAFE=1
    SQLITE_DQS=0
    SQLITE_DEFAULT_FOREIGN_KEYS=1
    SQLITE_OMIT_LOAD_EXTENSION
    SQLITE_OMIT_DEPRECATED
)
target_link_libraries(dibyt_sqlite3 PUBLIC Threads::Threads)
if(NOT MSVC)
    target_compile_options(dibyt_sqlite3 PRIVATE -w)
endif()

# Shared C++ functionality: contracts and types, protocol, networking, manifest,
# storage, security, transfer engine, logging and configuration.
add_library(dibyt_common STATIC
    src/common/cloud_sync.cpp
    src/common/config.cpp
    src/common/contracts.cpp
    src/common/home.cpp
    src/common/json.cpp
    src/common/local_state.cpp
    src/common/logger.cpp
    src/common/manifest/manifest.cpp
    src/common/networking/http_client.cpp
    src/common/networking/tcp.cpp
    src/common/networking/tls.cpp
    src/common/protocol/codec.cpp
    src/common/protocol/messages.cpp
    src/common/security/auth.cpp
    src/common/storage/database.cpp
    src/common/storage/file_sync.cpp
    src/common/transfer/checkpoint.cpp
    src/common/transfer/engine.cpp
    src/common/transfer/remote.cpp
    src/common/transfer/scheduler.cpp
    src/common/transfer/staging.cpp
    src/common/transfer/transfer_lock.cpp
)
target_include_directories(dibyt_common PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(dibyt_common PUBLIC DIBYT_VERSION="${DIBYT_VERSION}")
target_link_libraries(dibyt_common PUBLIC Threads::Threads PRIVATE dibyt_sqlite3 dibyt_json)
if(OPENSSL_FOUND)
    target_link_libraries(dibyt_common PRIVATE OpenSSL::SSL OpenSSL::Crypto)
    target_compile_definitions(dibyt_common PRIVATE DIBYT_WITH_TLS=1)
    message(STATUS "Dibyt: TLS for cloud and data-plane connections enabled (OpenSSL ${OPENSSL_VERSION})")
else()
    message(STATUS "Dibyt: OpenSSL 3 not found; cloud and data-plane connections limited to loopback")
endif()
if(WIN32)
    target_link_libraries(dibyt_common PUBLIC ws2_32)
endif()
dibyt_apply_warnings(dibyt_common)

# Data-plane server: listener, sessions, handshake, manifest serving.
add_library(dibyt_server STATIC src/server/server.cpp)
target_link_libraries(dibyt_server PUBLIC dibyt_common)
dibyt_apply_warnings(dibyt_server)

# Local HTTP API: router and loopback listener, run inside dibyt-server.
add_library(dibyt_api STATIC apps/api/router.cpp apps/api/http_server.cpp)
target_include_directories(dibyt_api PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/apps/api)
target_link_libraries(dibyt_api PUBLIC dibyt_common)
dibyt_apply_warnings(dibyt_api)

# CLI client: `dibyt`.
add_executable(dibyt apps/client/main.cpp apps/client/cli_parser.cpp)
target_link_libraries(dibyt PRIVATE dibyt_common dibyt_json)
dibyt_apply_warnings(dibyt)

# Server daemon: `dibyt-server`.
add_executable(dibyt-server apps/server/main.cpp)
target_link_libraries(dibyt-server PRIVATE dibyt_server dibyt_api)
dibyt_apply_warnings(dibyt-server)

# `cmake --install` layout, used by scripts/package-linux.sh for the release archives.
include(GNUInstallDirs)
install(TARGETS dibyt dibyt-server RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES LICENSE NOTICE THIRD_PARTY_NOTICES.md README.md
        DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/doc/dibyt)
install(FILES deploy/systemd/dibyt.service deploy/compose/config/dibyt.env
        DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/dibyt)

if(DIBYT_BUILD_TESTS)
    enable_testing()

    # One executable per test file; assertions stay active in Release builds.
    function(dibyt_add_test name source)
        add_executable(${name} ${source})
        target_link_libraries(${name} PRIVATE ${ARGN})
        target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests/support)
        dibyt_apply_warnings(${name})
        target_compile_options(${name} PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/UNDEBUG,-UNDEBUG>)
        add_test(NAME ${name} COMMAND ${name})
    endfunction()

    dibyt_add_test(test_contracts tests/common/test_contracts.cpp dibyt_common)
    target_include_directories(test_contracts PRIVATE tests/support)
    target_compile_definitions(test_contracts PRIVATE
        DIBYT_CONTRACT_JSON="${CMAKE_CURRENT_SOURCE_DIR}/contracts/v1/contract.json")
    dibyt_add_test(test_core_smoke tests/common/test_core_smoke.cpp dibyt_common)
    dibyt_add_test(test_manifest tests/common/test_manifest.cpp dibyt_common)
    dibyt_add_test(test_protocol tests/common/test_protocol.cpp dibyt_common)
    dibyt_add_test(test_protocol_fuzz tests/common/test_protocol_fuzz.cpp dibyt_common)
    dibyt_add_test(test_tcp tests/common/test_tcp.cpp dibyt_common)
    dibyt_add_test(test_database tests/common/test_database.cpp dibyt_common)
    dibyt_add_test(test_observability tests/common/test_observability.cpp dibyt_common)
    dibyt_add_test(test_security tests/common/test_security.cpp dibyt_common)
    dibyt_add_test(test_staging tests/common/test_staging.cpp dibyt_common)
    dibyt_add_test(test_checkpoint tests/common/test_checkpoint.cpp dibyt_common)
    dibyt_add_test(test_home tests/common/test_home.cpp dibyt_common)
    dibyt_add_test(test_scheduler tests/common/test_scheduler.cpp dibyt_common)
    dibyt_add_test(test_restart_recovery tests/common/test_restart_recovery.cpp dibyt_common)
    dibyt_add_test(test_engine tests/common/test_engine.cpp dibyt_common)
    dibyt_add_test(test_recovery tests/common/test_recovery.cpp dibyt_common)
    dibyt_add_test(test_fault_injection tests/common/test_fault_injection.cpp dibyt_common)

    dibyt_add_test(test_cli_parser tests/client/test_cli_parser.cpp dibyt_common)
    target_sources(test_cli_parser PRIVATE apps/client/cli_parser.cpp)
    target_include_directories(test_cli_parser PRIVATE apps/client)

    dibyt_add_test(test_server tests/server/test_server.cpp dibyt_server)
    set_tests_properties(test_server PROPERTIES TIMEOUT 120)

    dibyt_add_test(test_remote_transfer tests/server/test_remote_transfer.cpp dibyt_server)
    set_tests_properties(test_remote_transfer PROPERTIES TIMEOUT 120)
    dibyt_add_test(test_pause_resume tests/server/test_pause_resume.cpp dibyt_server)
    set_tests_properties(test_pause_resume PROPERTIES TIMEOUT 600)
    dibyt_add_test(test_share_access tests/server/test_share_access.cpp dibyt_server)
    set_tests_properties(test_share_access PROPERTIES TIMEOUT 120)

    # Two independent processes: `dibyt-server` serves a folder published with
    # `dibyt publish --db`, and `dibyt fetch` downloads it over TCP.
    if(UNIX)
        add_test(NAME test_two_process_transfer
                 COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/e2e/two_process_transfer.sh
                         $<TARGET_FILE:dibyt> $<TARGET_FILE:dibyt-server>)
        set_tests_properties(test_two_process_transfer PROPERTIES TIMEOUT 120)

        # Receiver and sender killed mid-transfer, Ctrl+C pause, cancel, disk full.
        add_test(NAME test_crash_resume
                 COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/e2e/crash_resume.sh
                         $<TARGET_FILE:dibyt> $<TARGET_FILE:dibyt-server>)
        set_tests_properties(test_crash_resume PROPERTIES TIMEOUT 300)

        # Local mode without a cloud account: init, config, publish, server + local API, fetch.
        add_test(NAME test_local_mode
                 COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/e2e/local_mode.sh
                         $<TARGET_FILE:dibyt> $<TARGET_FILE:dibyt-server>)
        set_tests_properties(test_local_mode PROPERTIES TIMEOUT 120)

        # Agent + real cloud service + PostgreSQL. Skipped (77) without Node.js and
        # DIBYT_CLOUD_E2E_DATABASE_URL; run `npm ci` in apps/cloud first.
        add_test(NAME test_cloud_sync_e2e
                 COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/e2e/cloud_sync.sh
                         $<TARGET_FILE:dibyt> $<TARGET_FILE:dibyt-server> ${CMAKE_CURRENT_SOURCE_DIR}/apps/cloud)
        set_tests_properties(test_cloud_sync_e2e PROPERTIES TIMEOUT 300 SKIP_RETURN_CODE 77)
    endif()

    dibyt_add_test(test_api tests/api/test_api.cpp dibyt_api)

    dibyt_add_test(test_http_client tests/common/test_http_client.cpp dibyt_common)
    if(OPENSSL_FOUND)
        target_link_libraries(test_http_client PRIVATE OpenSSL::SSL OpenSSL::Crypto)
        target_compile_definitions(test_http_client PRIVATE DIBYT_WITH_TLS=1
            DIBYT_TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    endif()
    dibyt_add_test(test_cloud_sync tests/common/test_cloud_sync.cpp dibyt_server dibyt_json)
    set_tests_properties(test_cloud_sync PROPERTIES TIMEOUT 120)

    add_executable(benchmark_runner benchmarks/benchmark_runner.cpp)
    target_link_libraries(benchmark_runner PRIVATE dibyt_common)
    dibyt_apply_warnings(benchmark_runner)
endif()

# libFuzzer target for the DFP/1 decoders. Run: ./fuzz_protocol -max_total_time=60
if(DIBYT_BUILD_FUZZERS)
    add_executable(fuzz_protocol tests/fuzz/fuzz_protocol.cpp)
    target_include_directories(fuzz_protocol PRIVATE tests/support)
    target_link_libraries(fuzz_protocol PRIVATE dibyt_common)
    target_link_options(fuzz_protocol PRIVATE -fsanitize=fuzzer)
    dibyt_apply_warnings(fuzz_protocol)
endif()
