cmake_minimum_required(VERSION 3.16)
project(uzswap LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

add_compile_options(-Wall -Wextra -Wpedantic)

find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(LZ4 REQUIRED liblz4)
pkg_check_modules(ZSTD REQUIRED libzstd)
pkg_check_modules(URING REQUIRED liburing)
find_package(PkgConfig REQUIRED)
pkg_check_modules(LZ4 REQUIRED liblz4)

# Header-only core interface library (expanded as backends are added)
add_library(uzswap_core INTERFACE)
target_include_directories(uzswap_core INTERFACE
  ${CMAKE_CURRENT_SOURCE_DIR}/include
)

# Unified micro-benchmark executable
add_executable(uzswap_bench
  bench/uzswap_bench.cc
)
target_include_directories(uzswap_bench PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/bench
)
target_link_libraries(uzswap_bench PRIVATE
  uzswap_core
  Threads::Threads
)

# Controlled single-page resident vs fault-in latency probe
add_executable(uzswap_fault_probe
  bench/fault_probe.cc
)
target_include_directories(uzswap_fault_probe PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/bench
)
target_link_libraries(uzswap_fault_probe PRIVATE
  uzswap_core
)

# Direction C (ublk) userspace compressed swap block device
add_executable(uzswap_ublk_drv
  bench/ublk_swap_drv.cc
)
target_include_directories(uzswap_ublk_drv PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/bench
  ${LZ4_INCLUDE_DIRS}
  ${ZSTD_INCLUDE_DIRS}
  ${URING_INCLUDE_DIRS}
)
target_link_libraries(uzswap_ublk_drv PRIVATE
  uzswap_core
  Threads::Threads
  ${LZ4_LIBRARIES}
  ${ZSTD_LIBRARIES}
  ${URING_LIBRARIES}
)

# Direction C LLM BF16 Offloading Benchmark (KV-Cache & MoE Expert Streaming)
add_executable(uzswap_llm_bench
  bench/llm_offload_bench.cc
)
target_include_directories(uzswap_llm_bench PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/bench
  ${LZ4_INCLUDE_DIRS}
  ${ZSTD_INCLUDE_DIRS}
)
target_link_libraries(uzswap_llm_bench PRIVATE
  uzswap_core
  Threads::Threads
  ${LZ4_LIBRARIES}
  ${ZSTD_LIBRARIES}
)

# Direction C (N-30) LD_PRELOAD KV-Cache block-tiering hook for llama.cpp
add_library(uzswap_kv_tier SHARED
  bench/uzswap_kv_tier.cc
)
target_link_libraries(uzswap_kv_tier PRIVATE
  dl
)

# Unit tests
enable_testing()
find_package(GTest REQUIRED)

add_executable(uzswap_bench_test
  tests/bench_unit_test.cc
)
target_include_directories(uzswap_bench_test PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/bench
  ${LZ4_INCLUDE_DIRS}
)
target_link_libraries(uzswap_bench_test PRIVATE
  uzswap_core
  GTest::gtest_main
  Threads::Threads
  ${LZ4_LIBRARIES}
)

include(GoogleTest)
gtest_discover_tests(uzswap_bench_test)

find_package(Python3 COMPONENTS Interpreter REQUIRED)
add_test(
  NAME SummarizeValidationTest
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_summarize.py
)
