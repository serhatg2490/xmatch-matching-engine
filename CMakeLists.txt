cmake_minimum_required(VERSION 3.20)
project(xmatch_matching_engine LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# ---------------------------------------------------------------------------
# Warnings + optimization flags
# ---------------------------------------------------------------------------
add_compile_options(-Wall -Wextra -Wpedantic)

set(CMAKE_CXX_FLAGS_RELEASE "-O3 -DNDEBUG")
option(ENGINE_NATIVE_ARCH "Build with -march=native" OFF)
if(ENGINE_NATIVE_ARCH)
  add_compile_options(-march=native)
endif()

option(ENGINE_WERROR "Treat warnings in xmatch's own targets as errors" OFF)

# Instruments every target, GoogleTest included (set before FetchContent).
# UB reports are fatal.
set(ENGINE_SANITIZER "" CACHE STRING "Sanitizer build: address, undefined, address,undefined or thread")
set_property(CACHE ENGINE_SANITIZER PROPERTY STRINGS "" address undefined "address,undefined" thread)
if(ENGINE_SANITIZER)
  if(NOT ENGINE_SANITIZER MATCHES "^(address|undefined|address,undefined|thread)$")
    message(FATAL_ERROR "ENGINE_SANITIZER must be address, undefined, address,undefined or thread")
  endif()
  set(_san_flags -fsanitize=${ENGINE_SANITIZER} -fno-omit-frame-pointer)
  if(ENGINE_SANITIZER MATCHES "undefined")
    list(APPEND _san_flags -fno-sanitize-recover=all)
  endif()
  add_compile_options(${_san_flags} -g -O1)
  add_link_options(${_san_flags})
  # Discover at ctest time so sanitizer failures are test failures.
  set(CMAKE_GTEST_DISCOVER_TESTS_DISCOVERY_MODE PRE_TEST)
endif()

# libFuzzer target (Clang only). Coverage-instruments every target; combine
# with ENGINE_SANITIZER=address,undefined.
option(ENGINE_BUILD_FUZZ "Build the libFuzzer target engine_fuzz (Clang only)" OFF)
if(ENGINE_BUILD_FUZZ)
  if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "ENGINE_BUILD_FUZZ needs Clang (libFuzzer)")
  endif()
  add_compile_options(-fsanitize=fuzzer-no-link)
endif()

# ---------------------------------------------------------------------------
# Engine core: all sources but engine_api.cpp (so no test binary can shadow
# the .so's xmatch_create). Linked into the .so and the internal tests.
# ---------------------------------------------------------------------------
add_library(matching_engine_core STATIC
  src/tick_table.cpp
  src/price_ladder.cpp
  src/order_book.cpp
  src/engine.cpp
)

target_include_directories(matching_engine_core
  PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

set_target_properties(matching_engine_core PROPERTIES
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON
)

# ---------------------------------------------------------------------------
# The engine shared library
# ---------------------------------------------------------------------------
add_library(matching_engine SHARED
  src/engine_api.cpp
)

target_link_libraries(matching_engine PRIVATE matching_engine_core)

target_include_directories(matching_engine
  PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

set_target_properties(matching_engine PROPERTIES
  OUTPUT_NAME "matching_engine"
  VERSION 1.0.0
  # Export only the XMATCH_EXPORT C entry points.
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON
  # Relink when the export map changes.
  LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/matching_engine.map
)
# Version script: exact exports even for out-of-line libstdc++ instantiations.
target_link_options(matching_engine PRIVATE
  "LINKER:--version-script=${CMAKE_CURRENT_SOURCE_DIR}/src/matching_engine.map")

# Exceptions stay enabled: configure() maps bad_alloc to kOutOfMemory instead
# of aborting. None crosses the C ABI.

# ---------------------------------------------------------------------------
# Tests (GoogleTest via FetchContent)
# ---------------------------------------------------------------------------
option(ENGINE_BUILD_TESTS "Build unit tests" ON)
option(ENGINE_BUILD_BENCH "Build the latency benchmark" ON)

if(ENGINE_BUILD_TESTS)
  include(FetchContent)
  FetchContent_Declare(
    googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG        v1.15.2
  )
  set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
  set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(googletest)

  enable_testing()
  include(GoogleTest)

  # Public header must stay C++20 for hosts (the library itself is C++23).
  add_library(api_header_cxx20 OBJECT tests/api_header_cxx20.cpp)
  target_include_directories(api_header_cxx20 PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
  set_target_properties(api_header_cxx20 PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)

  # Public-API tests: link only the .so.
  add_executable(engine_api_tests
    tests/test_session_scenario.cpp
    tests/test_validation.cpp
    tests/test_matching.cpp
    tests/test_cancel_replace.cpp
    tests/test_multi_instrument.cpp
    tests/test_configure.cpp
    tests/test_reentrancy.cpp
    tests/test_differential.cpp
  )
  target_link_libraries(engine_api_tests PRIVATE matching_engine gtest_main)
  gtest_discover_tests(engine_api_tests)

  # detail:: tests: link the core (the .so hides these symbols).
  add_executable(engine_internal_tests
    tests/test_internal_structures.cpp
    tests/test_internal_invariants.cpp
  )
  target_link_libraries(engine_internal_tests PRIVATE matching_engine_core gtest_main)
  gtest_discover_tests(engine_internal_tests)

  # Replaces global operator new: own binary; sanitizers replace it too.
  if(NOT ENGINE_SANITIZER)
    add_executable(engine_alloc_tests tests/test_no_allocation.cpp)
    target_link_libraries(engine_alloc_tests PRIVATE matching_engine gtest_main)
    gtest_discover_tests(engine_alloc_tests)
  endif()
endif()

# ---------------------------------------------------------------------------
# Standalone latency/throughput benchmark (custom chrono-based)
# ---------------------------------------------------------------------------
if(ENGINE_BUILD_BENCH)
  add_executable(engine_bench bench/benchmark_main.cpp)
  target_link_libraries(engine_bench PRIVATE matching_engine)
  target_include_directories(engine_bench PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
  )
  target_compile_options(engine_bench PRIVATE -O3)
endif()

# ---------------------------------------------------------------------------
# libFuzzer target: drives detail::Engine against the test RefModel
# ---------------------------------------------------------------------------
if(ENGINE_BUILD_FUZZ)
  add_executable(engine_fuzz fuzz/fuzz_engine.cpp)
  target_link_libraries(engine_fuzz PRIVATE matching_engine_core)
  target_include_directories(engine_fuzz PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
  target_link_options(engine_fuzz PRIVATE -fsanitize=fuzzer)
endif()

# -Werror on xmatch's own targets only, not GoogleTest.
if(ENGINE_WERROR)
  foreach(t matching_engine_core matching_engine engine_api_tests engine_internal_tests engine_alloc_tests engine_bench api_header_cxx20 engine_fuzz)
    if(TARGET ${t})
      target_compile_options(${t} PRIVATE -Werror)
    endif()
  endforeach()
endif()
