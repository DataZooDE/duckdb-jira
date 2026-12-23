# Tests of the decoding into DuckDB vectors (src/ext/jira_decode.cpp): they need a built DuckDB, which the unit tests of
# the pure logic must not. A project of its own, linked against the libduckdb that `make release` leaves behind:
#   cmake -S test/cpp/decode -B build/decode -G Ninja -DCMAKE_PREFIX_PATH=<catch2> && cmake --build build/decode
#   build/decode/jira_decode_tests
cmake_minimum_required(VERSION 3.15)
project(jira_decode_tests CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(JIRA_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../../..)
set(JIRA_DUCKDB_BUILD ${JIRA_ROOT}/build/release CACHE PATH "a build of the duckdb submodule")
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release) # as libduckdb: DuckDB's headers differ with assertions
endif()

find_package(Catch2 3 CONFIG REQUIRED)
find_library(JIRA_LIBDUCKDB duckdb PATHS ${JIRA_DUCKDB_BUILD}/src NO_DEFAULT_PATH)
if(NOT JIRA_LIBDUCKDB)
  message(FATAL_ERROR "No libduckdb in ${JIRA_DUCKDB_BUILD}/src: run `make release` first")
endif()

set(JIRA_YYJSON ${JIRA_ROOT}/duckdb/third_party/yyjson)
add_executable(jira_decode_tests
  test_decode.cpp
  ${JIRA_ROOT}/src/ext/jira_decode.cpp
  ${JIRA_ROOT}/src/pure/jira_adf.cpp
  ${JIRA_ROOT}/src/pure/jira_columns.cpp
  ${JIRA_ROOT}/src/pure/jira_time.cpp
  ${JIRA_ROOT}/src/pure/jira_utf8.cpp
  ${JIRA_YYJSON}/yyjson.cpp)
target_include_directories(jira_decode_tests PRIVATE ${JIRA_ROOT}/src/include)
target_include_directories(jira_decode_tests SYSTEM PRIVATE
  ${JIRA_ROOT}/duckdb/src/include ${JIRA_ROOT}/duckdb-compat/include ${JIRA_YYJSON}/include
  ${JIRA_ROOT}/datazoo-http/src/include) # jira_register.hpp reaches jira_site.hpp
target_compile_options(jira_decode_tests PRIVATE -Wall)
target_link_libraries(jira_decode_tests PRIVATE ${JIRA_LIBDUCKDB} Catch2::Catch2WithMain)
