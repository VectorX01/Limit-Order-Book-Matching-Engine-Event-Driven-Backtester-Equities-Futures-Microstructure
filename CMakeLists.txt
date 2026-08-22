cmake_minimum_required(VERSION 3.20)
project(lob_engine VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

option(LOB_BUILD_TESTS   "Build the gtest suite"        ON)
option(LOB_BUILD_BENCH   "Build the Google Benchmark suite" ON)
option(LOB_BUILD_PYTHON  "Build the pybind11 module"    ON)
option(LOB_NATIVE_ARCH   "Compile with -march/-mcpu=native" ON)
option(LOB_ASAN          "Build with AddressSanitizer" OFF)
option(LOB_UBSAN         "Build with UndefinedBehaviorSanitizer" OFF)

# ---------------------------------------------------------------------------
# Core library
# ---------------------------------------------------------------------------
add_library(lob
  cpp/src/order_book.cpp
  cpp/src/generators.cpp
  cpp/src/analytics.cpp
  cpp/src/backtest.cpp
)
target_include_directories(lob PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/cpp/include)
target_compile_options(lob PRIVATE -Wall -Wextra -Wpedantic)

if(LOB_NATIVE_ARCH)
  include(CheckCXXCompilerFlag)
  check_cxx_compiler_flag("-mcpu=native" HAS_MCPU_NATIVE)
  check_cxx_compiler_flag("-march=native" HAS_MARCH_NATIVE)
  if(HAS_MCPU_NATIVE)
    target_compile_options(lob PUBLIC -mcpu=native)
  elseif(HAS_MARCH_NATIVE)
    target_compile_options(lob PUBLIC -march=native)
  endif()
endif()

# NOTE: on macOS 26 the AddressSanitizer runtime hangs inside its own
# initialiser, before main() is reached -- a toolchain problem, not a code one.
# UBSan works there, and both work on Linux, so they are separate options.
if(LOB_ASAN)
  target_compile_options(lob PUBLIC -fsanitize=address -fno-omit-frame-pointer -g)
  target_link_options(lob PUBLIC -fsanitize=address)
endif()

if(LOB_UBSAN)
  target_compile_options(lob PUBLIC
    -fsanitize=undefined,integer-divide-by-zero,float-cast-overflow
    -fno-sanitize-recover=all -fno-omit-frame-pointer -g)
  target_link_options(lob PUBLIC -fsanitize=undefined)
endif()

# ---------------------------------------------------------------------------
# Command line apps
# ---------------------------------------------------------------------------
add_executable(lob_bench_throughput cpp/apps/bench_throughput.cpp)
target_link_libraries(lob_bench_throughput PRIVATE lob)

add_executable(lob_backtest cpp/apps/run_backtest.cpp)
target_link_libraries(lob_backtest PRIVATE lob)

add_executable(lob_replay cpp/apps/replay.cpp)
target_link_libraries(lob_replay PRIVATE lob)

# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------
if(LOB_BUILD_TESTS)
  include(FetchContent)
  FetchContent_Declare(googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG        v1.15.2
    GIT_SHALLOW    TRUE
  )
  set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
  set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(googletest)

  enable_testing()
  add_executable(lob_tests
    cpp/tests/test_bitmap_index.cpp
    cpp/tests/test_order_book.cpp
    cpp/tests/test_matching_semantics.cpp
    cpp/tests/test_properties.cpp
    cpp/tests/test_analytics.cpp
    cpp/tests/test_backtest.cpp
  )
  target_link_libraries(lob_tests PRIVATE lob GTest::gtest_main)
  include(GoogleTest)
  # PRE_TEST defers enumeration to ctest time. Under a sanitizer build the
  # binary starts slowly enough that build-time discovery hits its timeout and
  # fails the whole build, which is a silly way to lose a green build.
  gtest_discover_tests(lob_tests
    DISCOVERY_TIMEOUT 300
    DISCOVERY_MODE PRE_TEST)
endif()

# ---------------------------------------------------------------------------
# Benchmarks
# ---------------------------------------------------------------------------
if(LOB_BUILD_BENCH)
  include(FetchContent)
  set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
  set(BENCHMARK_ENABLE_GTEST_TESTS OFF CACHE BOOL "" FORCE)
  set(BENCHMARK_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
  FetchContent_Declare(benchmark
    GIT_REPOSITORY https://github.com/google/benchmark.git
    GIT_TAG        v1.9.1
    GIT_SHALLOW    TRUE
  )
  FetchContent_MakeAvailable(benchmark)

  add_executable(lob_gbench cpp/bench/bench_order_book.cpp)
  target_link_libraries(lob_gbench PRIVATE lob benchmark::benchmark)
endif()

# ---------------------------------------------------------------------------
# Python bindings
# ---------------------------------------------------------------------------
if(LOB_BUILD_PYTHON)
  find_package(Python3 COMPONENTS Interpreter Development.Module QUIET)
  if(Python3_FOUND)
    execute_process(
      COMMAND ${Python3_EXECUTABLE} -c "import pybind11; print(pybind11.get_cmake_dir())"
      OUTPUT_VARIABLE PYBIND11_CMAKE_DIR OUTPUT_STRIP_TRAILING_WHITESPACE
      RESULT_VARIABLE PYBIND11_RC ERROR_QUIET)
    if(PYBIND11_RC EQUAL 0)
      list(APPEND CMAKE_PREFIX_PATH "${PYBIND11_CMAKE_DIR}")
      find_package(pybind11 CONFIG REQUIRED)
      pybind11_add_module(_lobcore python/bindings.cpp)
      target_link_libraries(_lobcore PRIVATE lob)
      set_target_properties(_lobcore PROPERTIES
        LIBRARY_OUTPUT_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/python/lobkit)
      message(STATUS "pybind11 module _lobcore -> python/lobkit")
    else()
      message(STATUS "pybind11 not importable; skipping Python module")
    endif()
  else()
    message(STATUS "Python3 development headers not found; skipping Python module")
  endif()
endif()
