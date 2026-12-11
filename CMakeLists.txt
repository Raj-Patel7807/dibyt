cmake_minimum_required(VERSION 3.22)

project(Dibyt
    VERSION 0.1.0
    DESCRIPTION "Client-server file transfer with chunked, resumable, verified downloads"
    LANGUAGES C CXX
)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(DIBYT_BUILD_TESTS "Build Dibyt tests and the benchmark" ON)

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

# Shared by client and server: protocol, TCP, manifest/hashing, SQLite state, logging.
add_library(dibyt_common STATIC
    src/common/codec.cpp
    src/common/config.cpp
    src/common/contracts.cpp
    src/common/database.cpp
    src/common/file_sync.cpp
    src/common/logger.cpp
    src/common/manifest.cpp
    src/common/messages.cpp
    src/common/tcp.cpp
)
target_include_directories(dibyt_common PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(dibyt_common PUBLIC Threads::Threads PRIVATE dibyt_sqlite3)
if(WIN32)
    target_link_libraries(dibyt_common PUBLIC ws2_32)
endif()
dibyt_apply_warnings(dibyt_common)

# Client: CLI, transfer engine, task scheduling, staging and checkpoints.
add_library(dibyt_client STATIC
    src/client/checkpoint.cpp
    src/client/cli_parser.cpp
    src/client/engine.cpp
    src/client/scheduler.cpp
    src/client/staging.cpp
)
target_link_libraries(dibyt_client PUBLIC dibyt_common)
dibyt_apply_warnings(dibyt_client)

add_executable(dibyt src/client/main.cpp)
target_link_libraries(dibyt PRIVATE dibyt_client)
dibyt_apply_warnings(dibyt)

# Server: listener, sessions, authentication.
add_library(dibyt_server STATIC
    src/server/auth.cpp
    src/server/server.cpp
)
target_link_libraries(dibyt_server PUBLIC dibyt_common)
dibyt_apply_warnings(dibyt_server)

add_executable(dibyt-server src/server/main.cpp)
target_link_libraries(dibyt-server PRIVATE dibyt_server)
dibyt_apply_warnings(dibyt-server)

if(DIBYT_BUILD_TESTS)
    enable_testing()

    # One executable per test file; assertions stay active in Release builds.
    function(dibyt_add_test name source)
        add_executable(${name} ${source})
        target_link_libraries(${name} PRIVATE ${ARGN})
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
    dibyt_add_test(test_tcp tests/common/test_tcp.cpp dibyt_common)
    dibyt_add_test(test_database tests/common/test_database.cpp dibyt_common)
    dibyt_add_test(test_observability tests/common/test_observability.cpp dibyt_common)

    dibyt_add_test(test_cli_parser tests/client/test_cli_parser.cpp dibyt_client)
    dibyt_add_test(test_staging tests/client/test_staging.cpp dibyt_client)
    dibyt_add_test(test_checkpoint tests/client/test_checkpoint.cpp dibyt_client)
    dibyt_add_test(test_scheduler tests/client/test_scheduler.cpp dibyt_client)
    dibyt_add_test(test_restart_recovery tests/client/test_restart_recovery.cpp dibyt_client)
    dibyt_add_test(test_engine tests/client/test_engine.cpp dibyt_client)
    dibyt_add_test(test_recovery tests/client/test_recovery.cpp dibyt_client)
    dibyt_add_test(test_fault_injection tests/client/test_fault_injection.cpp dibyt_client)

    dibyt_add_test(test_security tests/server/test_security.cpp dibyt_server)
    dibyt_add_test(test_server tests/server/test_server.cpp dibyt_server)
    set_tests_properties(test_server PROPERTIES TIMEOUT 120)

    add_executable(benchmark_runner benchmarks/benchmark_runner.cpp)
    target_link_libraries(benchmark_runner PRIVATE dibyt_client)
    dibyt_apply_warnings(benchmark_runner)
endif()
