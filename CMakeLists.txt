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
