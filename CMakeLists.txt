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
pkg_check_modules(SQLITE3 REQUIRED sqlite3)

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

# Direction A (userfaultfd) overhead anatomy probe suite (Exp A1-A5)
add_executable(uzswap_uffd_probe
  bench/uffd_probe.cc
)
target_include_directories(uzswap_uffd_probe PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/bench
  ${LZ4_INCLUDE_DIRS}
)
target_link_libraries(uzswap_uffd_probe PRIVATE
  uzswap_core
  Threads::Threads
  ${LZ4_LIBRARIES}
)

# Direction A Exp A6: same-trace same-budget kernel vs uffd chunk sweep
add_executable(uzswap_a6_bench
  bench/a6_trace_bench.cc
)
target_include_directories(uzswap_a6_bench PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/bench
  ${LZ4_INCLUDE_DIRS}
)
target_link_libraries(uzswap_a6_bench PRIVATE
  uzswap_core
  Threads::Threads
  ${LZ4_LIBRARIES}
)

# Direction A N-22: SQLite 16KB/32KB Page Cache extreme uffd benchmark
add_executable(uzswap_sqlite_limit
  bench/sqlite_limit_bench.cc
)
target_include_directories(uzswap_sqlite_limit PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/bench
  ${LZ4_INCLUDE_DIRS}
  ${ZSTD_INCLUDE_DIRS}
  ${SQLITE3_INCLUDE_DIRS}
)
target_link_libraries(uzswap_sqlite_limit PRIVATE
  uzswap_core
  Threads::Threads
  ${LZ4_LIBRARIES}
  ${ZSTD_LIBRARIES}
  ${SQLITE3_LIBRARIES}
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

add_executable(uzswap_uffd_test
  tests/uffd_probe_test.cc
)
target_include_directories(uzswap_uffd_test PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/bench
  ${LZ4_INCLUDE_DIRS}
)
target_link_libraries(uzswap_uffd_test PRIVATE
  uzswap_core
  GTest::gtest_main
  Threads::Threads
  ${LZ4_LIBRARIES}
)
gtest_discover_tests(uzswap_uffd_test)

find_package(Python3 COMPONENTS Interpreter REQUIRED)
add_test(
  NAME SummarizeValidationTest
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_summarize.py
)
add_test(
  NAME SummarizeUffdValidationTest
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_summarize_uffd.py
)
add_test(
  NAME A6UffdSmokeTest
  COMMAND uzswap_a6_bench --backend uffd --workload block_16k --working-set-mb 16 --budget-mb 10 --chunk-pages 4 --warmup-ops 1024 --ops 4096
)
