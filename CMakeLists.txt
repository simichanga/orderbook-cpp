cmake_minimum_required(VERSION 3.30)

project(
    lob
    VERSION 0.2.0
    DESCRIPTION "Limit order book matching engine and ITCH 5.0 replay"
    LANGUAGES CXX
)

option(LOB_BUILD_TESTS    "Build unit tests"            ${PROJECT_IS_TOP_LEVEL})
option(LOB_BUILD_BENCH    "Build benchmarks"            ${PROJECT_IS_TOP_LEVEL})
option(LOB_BUILD_TOOLS    "Build the ITCH replay tool"  ${PROJECT_IS_TOP_LEVEL})
option(LOB_BUILD_EXAMPLES "Build the demo"              ${PROJECT_IS_TOP_LEVEL})
option(LOB_BUILD_FUZZERS  "Build the libFuzzer targets (clang)" OFF)
set(LOB_SANITIZE "" CACHE STRING "Sanitizers for our own targets, e.g. address,undefined or thread")

if(PROJECT_IS_TOP_LEVEL AND NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

if(LOB_BUILD_TESTS)
    enable_testing()
endif()

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# the library: header only, C++26 (GCC 16 or clang 22 and newer)
add_library(lob INTERFACE)
add_library(lob::lob ALIAS lob)
target_include_directories(lob INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_compile_features(lob INTERFACE cxx_std_26)

# C++26 static reflection. GCC 16 has it behind -freflection; clang does not
# ship it yet, and meta.hpp falls back to a reflection-free path there.
include(CheckCXXSourceCompiles)
set(CMAKE_REQUIRED_FLAGS -freflection)
check_cxx_source_compiles("#include <meta>
constexpr bool same = ^^int == ^^int;
int main() { return same ? 0 : 1; }" LOB_COMPILER_HAS_REFLECTION)
unset(CMAKE_REQUIRED_FLAGS)
if(LOB_COMPILER_HAS_REFLECTION)
    target_compile_options(lob INTERFACE -freflection)
endif()

# warnings and sanitizers for targets in this repo only; consumers of the
# library don't inherit them
add_library(lob_dev INTERFACE)
if(MSVC)
    target_compile_options(lob_dev INTERFACE /W4 /permissive- /EHsc /utf-8 /Zc:preprocessor)
    target_compile_definitions(lob_dev INTERFACE NOMINMAX WIN32_LEAN_AND_MEAN)
else()
    target_compile_options(lob_dev INTERFACE
        -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow
        -Wnon-virtual-dtor -Wold-style-cast -Wcast-align
        -Wdouble-promotion -Wimplicit-fallthrough
        # designated initializers leave fields out on purpose; they are
        # value-initialized, which is the point
        -Wno-missing-field-initializers
    )
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        target_compile_options(lob_dev INTERFACE -Wduplicated-cond -Wlogical-op -Wuseless-cast)
    endif()
endif()

if(WIN32)
    # fopen and friends are fine; the CRT's "use fopen_s" advice is not portable
    target_compile_definitions(lob_dev INTERFACE _CRT_SECURE_NO_WARNINGS)
endif()

if(LOB_SANITIZE)
    target_compile_options(lob_dev INTERFACE -fsanitize=${LOB_SANITIZE} -fno-omit-frame-pointer -fno-sanitize-recover=all)
    target_link_options(lob_dev INTERFACE -fsanitize=${LOB_SANITIZE})
endif()

if(LOB_BUILD_EXAMPLES)
    add_executable(lob_demo examples/demo.cpp)
    target_link_libraries(lob_demo PRIVATE lob::lob lob_dev)
endif()

if(LOB_BUILD_TOOLS)
    add_executable(itch_replay tools/itch_replay.cpp)
    target_include_directories(itch_replay PRIVATE bench/support)
    target_link_libraries(itch_replay PRIVATE lob::lob lob_dev)

    add_executable(itch_gen tools/itch_gen.cpp)
    target_link_libraries(itch_gen PRIVATE lob::lob lob_dev)

    if(LOB_BUILD_TESTS)
        add_test(NAME itch_gen_replay
            COMMAND ${CMAKE_COMMAND}
                -DGEN=$<TARGET_FILE:itch_gen>
                -DREPLAY=$<TARGET_FILE:itch_replay>
                -DOUT=${CMAKE_CURRENT_BINARY_DIR}/gen_replay_test.itch
                -P ${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_replay_test.cmake)
    endif()
endif()

include(FetchContent)

if(LOB_BUILD_TESTS)
    FetchContent_Declare(
        googletest
        URL https://github.com/google/googletest/archive/refs/tags/v1.15.2.tar.gz
        URL_HASH SHA256=7b42b4d6ed48810c5362c265a17faebe90dc2373c885e5216439d37927f02926
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
        SYSTEM
    )
    set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
    set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(googletest)

    add_subdirectory(tests)
endif()

if(LOB_BUILD_TESTS OR LOB_BUILD_FUZZERS)
    add_subdirectory(fuzz)
endif()

if(LOB_BUILD_BENCH)
    FetchContent_Declare(
        benchmark
        URL https://github.com/google/benchmark/archive/refs/tags/v1.9.5.tar.gz
        URL_HASH SHA256=9631341c82bac4a288bef951f8b26b41f69021794184ece969f8473977eaa340
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
        SYSTEM
    )
    set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
    set(BENCHMARK_ENABLE_GTEST_TESTS OFF CACHE BOOL "" FORCE)
    set(BENCHMARK_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
    set(BENCHMARK_ENABLE_WERROR OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(benchmark)
    # benchmark builds itself with -pedantic-errors and uses __COUNTER__,
    # which clang 22 reports as a C2y extension
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        target_compile_options(benchmark PRIVATE -Wno-c2y-extensions)
        target_compile_options(benchmark_main PRIVATE -Wno-c2y-extensions)
    endif()

    add_subdirectory(bench)
endif()
