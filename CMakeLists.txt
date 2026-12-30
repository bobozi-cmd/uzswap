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

# Direction B (mprotect + SIGSEGV) overhead & scaling probe (Exp B1-B4)
add_executable(uzswap_mprotect_probe
  bench/mprotect_probe.cc
)
target_include_directories(uzswap_mprotect_probe PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/bench
  ${LZ4_INCLUDE_DIRS}
)
target_link_libraries(uzswap_mprotect_probe PRIVATE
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

find_package(Python3 COMPONENTS Interpreter REQUIRED)
add_test(
  NAME SummarizeValidationTest
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_summarize.py
)
add_test(
  NAME MprotectSmokeTest
  COMMAND uzswap_mprotect_probe --exp b1 --mode lz4 --samples 256
)
