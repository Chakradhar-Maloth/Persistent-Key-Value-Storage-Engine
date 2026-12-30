cmake_minimum_required(VERSION 3.24)
project(kvstore VERSION 1.0.0 LANGUAGES CXX)

option(KV_BUILD_TESTS "Build the test suite (downloads GoogleTest if not installed)" ON)
option(KV_BUILD_BENCH "Build the benchmark program" ON)
option(KV_SANITIZE "Build with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

if(KV_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
endif()

set(KV_WARNINGS -Wall -Wextra -Wpedantic -Wshadow -Wno-missing-field-initializers)

set(KV_SOURCES
  src/crc32c.cpp
  src/db.cpp
  src/env_posix.cpp
  src/manifest.cpp
  src/record.cpp
  src/segment.cpp
  src/status.cpp)

add_library(kv STATIC ${KV_SOURCES})
target_include_directories(kv PUBLIC include PRIVATE src)
target_compile_options(kv PRIVATE ${KV_WARNINGS})

add_executable(kvcli tools/kvcli.cpp)
target_link_libraries(kvcli PRIVATE kv)
target_compile_options(kvcli PRIVATE ${KV_WARNINGS})

if(KV_BUILD_BENCH)
  add_executable(kvbench bench/kvbench.cpp)
  target_link_libraries(kvbench PRIVATE kv)
  target_compile_options(kvbench PRIVATE ${KV_WARNINGS})
endif()

if(KV_BUILD_TESTS)
  include(FetchContent)
  set(INSTALL_GTEST OFF)
  FetchContent_Declare(googletest
    URL https://github.com/google/googletest/archive/refs/tags/v1.17.0.tar.gz
    URL_HASH SHA256=65fab701d9829d38cb77c14acdc431d2108bfdbf8979e40eb8ae567edf10b27c
    FIND_PACKAGE_ARGS NAMES GTest)
  FetchContent_MakeAvailable(googletest)
  enable_testing()
  include(GoogleTest)

  function(kv_add_test name library)
    add_executable(${name} ${ARGN})
    target_link_libraries(${name} PRIVATE ${library} GTest::gtest_main)
    target_include_directories(${name} PRIVATE src tests)
    target_compile_options(${name} PRIVATE ${KV_WARNINGS})
    gtest_discover_tests(${name} NO_PRETTY_VALUES DISCOVERY_TIMEOUT 60 PROPERTIES TIMEOUT 600)
  endfunction()

  kv_add_test(format_test kv tests/format_test.cpp)
  kv_add_test(db_test kv tests/db_test.cpp tests/sim_env.cpp)
  kv_add_test(damage_test kv tests/damage_test.cpp tests/sim_env.cpp)
  kv_add_test(crash_test kv tests/crash_test.cpp tests/crash_checker.cpp tests/sim_env.cpp)
  kv_add_test(kill_test kv tests/kill_test.cpp)

  # The engine again, with syncs that can be switched off by name.
  add_library(kv_mutable STATIC ${KV_SOURCES})
  target_include_directories(kv_mutable PUBLIC include PRIVATE src)
  target_compile_definitions(kv_mutable PUBLIC KV_ENABLE_SYNC_MUTATION)
  target_compile_options(kv_mutable PRIVATE ${KV_WARNINGS})
  kv_add_test(mutation_test kv_mutable
    tests/mutation_test.cpp tests/crash_checker.cpp tests/sim_env.cpp)
endif()
